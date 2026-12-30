#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <pthread.h>
#include <sys/poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/filter.h>
#include <netinet/tcp.h>

#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/htab.h"

#include "cerver/config.h"

#include "cerver/admin/admin.h"
#include "cerver/admin/handler.h"
#include "cerver/admin/internal.h"
#include "cerver/admin/poll.h"
#include "cerver/auth/auth.h"
#include "cerver/auth/hold.h"
#include "cerver/client/client.h"
#include "cerver/client/internal.h"
#include "cerver/connection/connection.h"
#include "cerver/connection/data.h"
#include "cerver/connection/end.h"
#include "cerver/connection/internal.h"
#include "cerver/connection/registry.h"
#include "cerver/core/cerver.h"
#include "cerver/core/end.h"
#include "cerver/core/internal.h"
#include "cerver/core/listener.h"
#include "cerver/core/serialization.h"
#include "cerver/core/start.h"
#include "cerver/files/cerver.h"
#include "cerver/files/files.h"
#include "cerver/files/send.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/internal.h"
#include "cerver/handler/receive.h"
#include "cerver/load/balancer.h"
#include "cerver/load/route.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/game/game.h"
#include "cerver/game/internal.h"
#include "cerver/game/lobby.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/jobs.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the fd that is kept open to accept and close connections when the process runs out of fds
static const char *const HANDLER_RESERVE_FD_PATH = "/dev/null";

// the filter of a listener that takes no more connections: the byte of the flags of TCP, and a whole packet
#define HANDLER_TCP_FLAGS_OFFSET					13
#define HANDLER_FILTER_ACCEPT						UINT32_MAX

// how long accept () waits after the process ran out of fds (2^24 ns)
static const long HANDLER_ACCEPT_BACKOFF = 16777216L;

static const u32 HANDLER_POLL_FDS_GROWTH_FACTOR = 2;

// waits until a listener has something to report
static const int HANDLER_LISTENERS_POLL_TIMEOUT = -1;

#define HANDLER_MILLISECONDS_PER_SECOND				1000
#define HANDLER_NANOSECONDS_PER_MILLISECOND			1000000

// how long handler_stop () waits for the thread before waking it again (2^24 ns)
static const long HANDLER_STOP_WAKE_NANOSECONDS = 16777216L;

static const long HANDLER_NANOSECONDS_PER_SECOND = 1000000000L;

static const long long HANDLER_MICROSECONDS_PER_SECOND = 1000000LL;
static const long long HANDLER_NANOSECONDS_PER_MICROSECOND = 1000LL;

// the most holds that are kept to be reused
#define HANDLER_HOLD_RECYCLE_LIMIT		1024

// what a packet that already has a release, or of a client that is not of a cerver, has while it waits for a handler
typedef struct HandlerHold {

	Connection *connection;
	Client *client;

	// the release that the packet already had
	Action release;
	void *release_args;

	struct HandlerHold *recycle_next;

} HandlerHold;

static FreeList handler_hold_recycled = FREELIST_INITIALIZER (HandlerHold, recycle_next, HANDLER_HOLD_RECYCLE_LIMIT);

// the recycled holds are released when the library is unloaded
__attribute__ ((destructor)) static void handler_hold_recycled_drain (void) {

	freelist_drain (&handler_hold_recycled, free);

}

#pragma region handler

// handlers are created by every client and cerver, also from different threads at the same time
static int unique_handler_id = 0;

static HandlerData *handler_data_new (void) {

	HandlerData *handler_data = (HandlerData *) malloc (sizeof (HandlerData));
	if (handler_data) {
		handler_data->handler_id = 0;

		handler_data->data = NULL;
		handler_data->packet = NULL;
	}

	return handler_data;

}

static void handler_data_delete (HandlerData *handler_data) {

	if (handler_data) free (handler_data);

}

// the data is released once, by the thread of the handler when it ends,
// or with the handler when it never had a thread, like a direct handler
static void handler_data_release (Handler *handler) {

	if (handler->data && handler->data_delete) {
		handler->data_delete (handler->data);
	}

	handler->data = NULL;

}

static Handler *handler_new (void) {

	Handler *handler = (Handler *) malloc (sizeof (Handler));
	if (handler) {
		handler->type = HANDLER_TYPE_NONE;
		handler->unique_id = -1;

		handler->id = -1;
		handler->thread_id = 0;
		handler->joinable = false;
		handler->ending = false;
		handler->thread_releases = false;

		handler->data = NULL;
		handler->data_create = NULL;
		handler->data_create_args = NULL;
		handler->data_delete = NULL;

		handler->handler = NULL;
		handler->direct_handle = false;

		handler->job_queue = NULL;

		handler->cerver = NULL;
		handler->client = NULL;

		histogram_init (&handler->stats.durations);
		histogram_init (&handler->stats.sizes);
	}

	return handler;

}

// the packets that no thread handled are deleted, and they give their references back
static void handler_queue_clear (Handler *handler) {

	Job *job = NULL;
	while (handler->job_queue && (job = (Job *) job_queue_pull (handler->job_queue))) {
		packet_delete (job->args);
		job_return (handler->job_queue, job);
	}

}

// the thread of the handler of a client uses it until it ends
// returns false when it is the current one, that releases the handler and its reference of the client later
static bool handler_delete_stop (Handler *handler) {

	bool stopped = true;

	if (handler->joinable && (handler->type == HANDLER_TYPE_CLIENT)) {
		stopped = !pthread_equal (handler->thread_id, pthread_self ());
		if (stopped) handler_stop (handler);

		else {
			__atomic_store_n (&handler->ending, true, __ATOMIC_SEQ_CST);

			handler->thread_releases = true;
			(void) client_reference (handler->client);
		}
	}

	return stopped;

}

void handler_delete (void *handler_ptr) {

	if (handler_ptr && handler_delete_stop ((Handler *) handler_ptr)) {
		Handler *handler = (Handler *) handler_ptr;

		// a handler that was never stopped does not keep its thread resources,
		// and its thread still uses its data
		if (handler->joinable) {
			(void) pthread_detach (handler->thread_id);
		}

		else {
			handler_data_release (handler);
		}

		handler_queue_clear (handler);
		job_queue_delete (handler->job_queue);

		free (handler_ptr);
	}

}

// creates a new handler
// handler method is your actual app packet handler
Handler *handler_create (Action handler_method) {

	Handler *handler = handler_new ();
	if (handler) {
		handler->unique_id = __atomic_fetch_add (&unique_handler_id, 1, __ATOMIC_RELAXED);

		handler->handler = handler_method;

		// a handler without its queue can not take jobs
		handler->job_queue = job_queue_create (JOB_QUEUE_TYPE_JOBS);
		if (!handler->job_queue) {
			handler_delete (handler);
			handler = NULL;
		}
	}

	return handler;

}

// creates a new handler that will be used for cerver's multiple app handlers configuration
// it should be registered to the cerver before it starts
// the user is responsible for setting the unique id, which will be used to match
// incoming packets
// handler method is your actual app packet handler
Handler *handler_create_with_id (int id, Action handler_method) {

	Handler *handler = handler_create (handler_method);
	if (handler) {
		handler->id = id;
	}

	return handler;

}

// sets the handler's data directly
// this data will be passed to the handler method using a HandlerData structure
void handler_set_data (Handler *handler, void *data) {

	if (handler) handler->data = data;

}

// set a method to create the handler's data before it starts handling any packet
// this data will be passed to the handler method using a HandlerData structure
void handler_set_data_create (
	Handler *handler,
	void *(*data_create) (void *args), void *data_create_args
) {

	if (handler) {
		handler->data_create = data_create;
		handler->data_create_args = data_create_args;
	}

}

// set the method to be used to delete the handler's data
void handler_set_data_delete (Handler *handler, Action data_delete) {

	if (handler) handler->data_delete = data_delete;

}

// used to avoid pushing job to the queue and instead handle
// the packet directly in the same thread
void handler_set_direct_handle (Handler *handler, bool direct_handle) {

	if (handler) handler->direct_handle = direct_handle;

}

// copies the stats of the packets that the handler handled
void handler_get_stats (const Handler *handler, HandlerStats *stats) {

	if (handler && stats) {
		histogram_copy (&stats->durations, &handler->stats.durations);
		histogram_copy (&stats->sizes, &handler->stats.sizes);
	}

}

// prints the stats of the handler with the cerver log
void handler_stats_print (const Handler *handler) {

	if (handler) {
		HandlerStats stats;
		handler_get_stats (handler, &stats);

		cerver_log_msg ("Handler %d stats:", handler->id);
		histogram_print ("Durations", "us", &stats.durations);
		histogram_print ("Sizes", "bytes", &stats.sizes);
	}

}

// the owner of the handler stopped, read with the lock of the handler's queue
static bool handler_cerver_stopped (const void *handler_ptr) {

	return !cerver_is_running (((const Handler *) handler_ptr)->cerver);

}

// a client without connections can connect again, its handlers wait for it until its teardown
static bool handler_client_stopped (const void *handler_ptr) {

	const Handler *handler = (const Handler *) handler_ptr;

	return __atomic_load_n (&handler->ending, __ATOMIC_SEQ_CST) || client_teardown_is_requested (handler->client);

}

// a packet whose handler owns it is released after the handler returns
static void handler_packet_release (
	Packet *packet, const PacketType packet_type,
	const bool app_delete, const bool app_error_delete, const bool custom_delete
) {

	switch (packet_type) {
		case PACKET_TYPE_APP: if (app_delete) packet_delete (packet); break;
		case PACKET_TYPE_APP_ERROR: if (app_error_delete) packet_delete (packet); break;
		case PACKET_TYPE_CUSTOM: if (custom_delete) packet_delete (packet); break;

		default: packet_delete (packet); break;
	}

}

// the values of a packet for the stats, taken before its handler runs,
// because the handler can release the packet
typedef struct HandlerPacketValues {

	PacketType packet_type;
	u32 request_type;
	u64 size;

	struct timespec start;

} HandlerPacketValues;

static void handler_packet_values_start (
	HandlerPacketValues *values, const Packet *packet
) {

	values->packet_type = packet->header.packet_type;
	values->request_type = packet->header.request_type;
	values->size = packet->header.packet_size;

	(void) clock_gettime (CLOCK_MONOTONIC, &values->start);

}

static u64 handler_elapsed_microseconds (const struct timespec *start) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	const long long elapsed =
		((long long) (now.tv_sec - start->tv_sec) * HANDLER_MICROSECONDS_PER_SECOND)
		+ ((long long) (now.tv_nsec - start->tv_nsec) / HANDLER_NANOSECONDS_PER_MICROSECOND);

	return (elapsed > 0) ? (u64) elapsed : 0;

}

// adds the packet to the stats of the handler,
// and to the stats of its request type when the handler is of a cerver
static void handler_stats_add (Handler *handler, const HandlerPacketValues *values) {

	const u64 elapsed = handler_elapsed_microseconds (&values->start);

	histogram_add (&handler->stats.durations, elapsed);
	histogram_add (&handler->stats.sizes, values->size);

	if ((handler->type == HANDLER_TYPE_CERVER) && handler->cerver) {
		cerver_request_stats_add (
			handler->cerver,
			values->packet_type, values->request_type,
			values->size, elapsed
		);
	}

}

// runs the handler with the packet of the job, the job goes back to the pool of the queue
// and the time it ran goes to the stats of the queue and of the handler
// working counts the handlers that are handling a packet
// returns the type of the packet
static PacketType handler_job_run (
	Handler *handler, HandlerData *handler_data, Job *job,
	unsigned int *working
) {

	Packet *packet = (Packet *) job->args;

	(void) __atomic_add_fetch (working, 1, __ATOMIC_SEQ_CST);

	HandlerPacketValues values;
	handler_packet_values_start (&values, packet);

	handler_data->handler_id = handler->id;
	handler_data->data = handler->data;
	handler_data->packet = packet;

	handler->handler (handler_data);

	job_queue_record_run (handler->job_queue, &values.start);
	handler_stats_add (handler, &values);

	job_return (handler->job_queue, job);

	(void) __atomic_sub_fetch (working, 1, __ATOMIC_SEQ_CST);

	return values.packet_type;

}

// while cerver is running, check for new jobs and handle them
static void handler_do_while_cerver (Handler *handler) {

	HandlerData *handler_data = handler_data_new ();
	while (cerver_is_running (handler->cerver)) {
		Job *job = (Job *) job_queue_pull_interruptible (
			handler->job_queue, handler_cerver_stopped, handler
		);

		if (job) {
			Packet *packet = (Packet *) job->args;
			const PacketType packet_type = handler_job_run (
				handler, handler_data, job, &handler->cerver->num_handlers_working
			);

			handler_packet_release (
				packet, packet_type,
				handler->cerver->app_packet_handler_delete_packet,
				handler->cerver->app_error_packet_handler_delete_packet,
				handler->cerver->custom_packet_handler_delete_packet
			);
		}
	}

	handler_data_delete (handler_data);

}

// until the teardown of the client or the end of the handler, check for new jobs and handle them
static void handler_do_while_client (Handler *handler) {

	HandlerData *handler_data = handler_data_new ();
	while (!handler_client_stopped (handler)) {
		Job *job = (Job *) job_queue_pull_interruptible (
			handler->job_queue, handler_client_stopped, handler
		);

		if (job) {
			Packet *packet = (Packet *) job->args;
			(void) handler_job_run (
				handler, handler_data, job, &handler->client->num_handlers_working
			);

			packet_delete (packet);
		}
	}

	handler_data_delete (handler_data);

}

// while cerver is running, check for new jobs and handle them
static void handler_do_while_admin (Handler *handler) {

	HandlerData *handler_data = handler_data_new ();
	while (cerver_is_running (handler->cerver)) {
		Job *job = (Job *) job_queue_pull_interruptible (
			handler->job_queue, handler_cerver_stopped, handler
		);

		if (job) {
			Packet *packet = (Packet *) job->args;
			const PacketType packet_type = handler_job_run (
				handler, handler_data, job, &handler->cerver->admin->num_handlers_working
			);

			handler_packet_release (
				packet, packet_type,
				handler->cerver->admin->app_packet_handler_delete_packet,
				handler->cerver->admin->app_error_packet_handler_delete_packet,
				handler->cerver->admin->custom_packet_handler_delete_packet
			);
		}
	}

	handler_data_delete (handler_data);

}

// the lock of the cerver, the client or the admin that owns the handler, NULL for a handler without a type
static pthread_mutex_t *handler_owner_lock (const Handler *handler) {

	pthread_mutex_t *handlers_lock = NULL;

	switch (handler->type) {
		case HANDLER_TYPE_CERVER: handlers_lock = handler->cerver->handlers_lock; break;
		case HANDLER_TYPE_CLIENT: handlers_lock = handler->client->handlers_lock; break;
		case HANDLER_TYPE_ADMIN: handlers_lock = handler->cerver->admin->handlers_lock; break;
		default: break;
	}

	return handlers_lock;

}

// the thread of a handler that was deleted inside of its method
static void handler_release_own (Handler *handler) {

	Client *client = handler->client;

	(void) pthread_detach (handler->thread_id);
	handler->joinable = false;
	handler_delete (handler);

	client_unreference (client);

}

// handler_start () refuses a handler without a type, the only one without the lock of its owner
static void *handler_do (void *handler_ptr) {

	Handler *handler = (Handler *) handler_ptr;
	pthread_mutex_t *handlers_lock = handler ? handler_owner_lock (handler) : NULL;

	if (handlers_lock) {

		// set the thread name
		if (handler->id >= 0) {
			char thread_name[THREAD_NAME_BUFFER_SIZE] = { 0 };

			switch (handler->type) {
				case HANDLER_TYPE_CERVER:
					(void) snprintf (
						thread_name, THREAD_NAME_BUFFER_SIZE,
						"cerver-handler-%d", handler->unique_id
					);
					break;
				case HANDLER_TYPE_CLIENT:
					(void) snprintf (
						thread_name, THREAD_NAME_BUFFER_SIZE,
						"client-handler-%d", handler->unique_id
					);
					break;
				case HANDLER_TYPE_ADMIN:
					(void) snprintf (
						thread_name, THREAD_NAME_BUFFER_SIZE,
						"admin-handler-%d", handler->unique_id
					);
					break;
				default: break;
			}

			// printf ("%s\n", thread_name);
			(void) prctl (PR_SET_NAME, thread_name);
		}

		// the signals belong to the process, a handler is stopped with its cerver (cerver_stop_request ())
		if (handler->data_create)
			handler->data = handler->data_create (handler->data_create_args);

		// mark the handler as alive and ready, the cerver waits for it in its condition
		(void) pthread_mutex_lock (handlers_lock);
		switch (handler->type) {
			case HANDLER_TYPE_CERVER:
				handler->cerver->num_handlers_alive += 1;
				if (handler->cerver->handlers_alive_cond) {
					(void) pthread_cond_broadcast (handler->cerver->handlers_alive_cond);
				}
				break;
			case HANDLER_TYPE_CLIENT: handler->client->num_handlers_alive += 1; break;
			case HANDLER_TYPE_ADMIN: handler->cerver->admin->num_handlers_alive += 1; break;
			default: break;
		}
		(void) pthread_mutex_unlock (handlers_lock);

		// while cerver / client is running, check for new jobs and handle them
		switch (handler->type) {
			case HANDLER_TYPE_CERVER: handler_do_while_cerver (handler); break;
			case HANDLER_TYPE_CLIENT: handler_do_while_client (handler); break;
			case HANDLER_TYPE_ADMIN: handler_do_while_admin (handler); break;
			default: break;
		}

		handler_data_release (handler);

		(void) pthread_mutex_lock (handlers_lock);
		switch (handler->type) {
			case HANDLER_TYPE_CERVER: handler->cerver->num_handlers_alive -= 1; break;
			case HANDLER_TYPE_CLIENT: handler->client->num_handlers_alive -= 1; break;
			case HANDLER_TYPE_ADMIN: handler->cerver->admin->num_handlers_alive -= 1; break;
			default: break;
		}
		(void) pthread_mutex_unlock (handlers_lock);

		if (handler->thread_releases) handler_release_own (handler);
	}

	return NULL;

}

// starts the new handler by creating a dedicated thread for it
// called by internal cerver methods
int handler_start (Handler *handler) {

	int retval = 1;

	if (handler) {
		// the one of a client that starts again still has its thread
		if ((handler->type == HANDLER_TYPE_CLIENT) && handler->joinable) {
			retval = 0;
		}

		else if (handler->type != HANDLER_TYPE_NONE) {
			if (!thread_create_joinable (
				&handler->thread_id,
				(void *(*)(void *)) handler_do,
				(void *) handler
			)) {
				handler->joinable = true;

				#ifdef HANDLER_DEBUG
				cerver_log (
					LOG_TYPE_DEBUG, LOG_TYPE_HANDLER,
					"Created handler %d thread!",
					handler->unique_id
				);
				#endif

				retval = 0;
			}
		}

		else {
			cerver_log_error (
				"handler_start () - Handler %d is of invalid type!",
				handler->unique_id
			);
		}
	}

	return retval;

}

// the absolute time until handler_stop () waits for the thread to end
static void handler_stop_deadline (struct timespec *deadline) {

	(void) clock_gettime (CLOCK_REALTIME, deadline);

	deadline->tv_nsec += HANDLER_STOP_WAKE_NANOSECONDS;
	if (deadline->tv_nsec >= HANDLER_NANOSECONDS_PER_SECOND) {
		deadline->tv_sec += 1;
		deadline->tv_nsec -= HANDLER_NANOSECONDS_PER_SECOND;
	}

}

// the clock is the one of handler_stop_deadline ()
static bool handler_stop_expired (const struct timespec *limit) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &now);

	return (now.tv_sec > limit->tv_sec) || ((now.tv_sec == limit->tv_sec) && (now.tv_nsec >= limit->tv_nsec));

}

// the cerver whose packet a direct handler has in the current thread
static __thread const Cerver *handler_direct_cerver = NULL;

bool handler_direct_is_current (const Cerver *cerver) {

	return cerver && (handler_direct_cerver == cerver);

}

bool handler_is_current (const Handler *handler) {

	return handler && handler->joinable && pthread_equal (handler->thread_id, pthread_self ());

}

bool handler_detach_current (Handler *handler) {

	const bool current = handler_is_current (handler);
	if (current) {
		(void) pthread_detach (handler->thread_id);
		handler->joinable = false;
	}

	return current;

}

// wakes the handler's thread until it sees that its owner stopped and joins it,
// the thread checks its owner with the queue's lock, so a wake is never lost,
// it is repeated in case the thread was handling a job
bool handler_stop_until (Handler *handler, const struct timespec *limit) {

	bool stopped = true;

	// with a limit, the handler that stops itself is one that did not end: it uses its owner when its method returns
	if (limit && handler_is_current (handler)) {
		__atomic_store_n (&handler->ending, true, __ATOMIC_SEQ_CST);

		stopped = false;
	}

	else if (handler && handler->joinable) {
		__atomic_store_n (&handler->ending, true, __ATOMIC_SEQ_CST);

		struct timespec deadline = { 0, 0 };

		int joined = 0;
		do {
			job_queue_signal (handler->job_queue);

			handler_stop_deadline (&deadline);
			joined = pthread_timedjoin_np (handler->thread_id, NULL, &deadline);
		} while ((joined == ETIMEDOUT) && !(limit && handler_stop_expired (limit)));

		stopped = (joined != ETIMEDOUT);
		if (stopped) {
			handler->joinable = false;

			// while everything that its packets use is alive
			handler_queue_clear (handler);
		}
	}

	return stopped;

}

void handler_stop (Handler *handler) {

	(void) handler_stop_until (handler, NULL);

}

// the connection also gives back its client
static void handler_connection_release (void *connection_ptr) {

	connection_unreference ((Connection *) connection_ptr);

}

// only the thread that receives from the connection of a cerver uses it, and it can not be taken out of its client:
// its packets share one reference to the client, and each one only takes the one of the connection
static bool handler_packet_hold_connection (Packet *packet) {

	Connection *connection = packet->connection;
	if (!packet->cerver || !connection || !packet->client || packet->release) return false;

	if (!connection->held_client) connection->held_client = client_reference (packet->client);
	if (connection->held_client != packet->client) return false;

	packet->release = handler_connection_release;
	packet->release_args = connection_reference (connection);

	return true;

}

static HandlerHold *handler_hold_new (void) {

	HandlerHold *hold = (HandlerHold *) freelist_pop (&handler_hold_recycled);
	if (!hold) hold = (HandlerHold *) malloc (sizeof (HandlerHold));

	return hold;

}

// the thread that has the last references releases the connection and the client, without any lock
static void handler_hold_release (void *hold_ptr) {

	HandlerHold *hold = (HandlerHold *) hold_ptr;

	if (hold->release) hold->release (hold->release_args);

	if (hold->connection) connection_unreference (hold->connection);
	if (hold->client) client_unreference (hold->client);

	if (freelist_push (&handler_hold_recycled, hold)) free (hold);

}

// the thread that receives from the connection can end it, and its client, while the packet waits or is handled:
// that thread takes their references here, before the handler can see the packet, that gives them back when it is deleted
// returns 0 on success, 1 on error
static u8 handler_packet_hold (Packet *packet) {

	if (handler_packet_hold_connection (packet)) return 0;

	u8 retval = 1;

	HandlerHold *hold = handler_hold_new ();
	if (hold) {
		// the handler can change the ones of its packet
		hold->connection = packet->connection ? connection_reference (packet->connection) : NULL;
		hold->client = packet->client ? client_reference (packet->client) : NULL;

		// the lobby or the peer of the packet
		hold->release = packet->release;
		hold->release_args = packet->release_args;

		packet->release = handler_hold_release;
		packet->release_args = hold;

		retval = 0;
	}

	return retval;

}

// pushes the packet to the handler's queue in a job of the queue's pool,
// the job goes back to the pool if it could not be pushed
// returns 0 on success, 1 on error
static unsigned int handler_push_packet (Handler *handler, Packet *packet) {

	unsigned int retval = 1;

	Job *job = job_get (handler->job_queue);
	if (job) {
		job->args = packet;

		retval = handler_packet_hold (packet) || job_queue_push (handler->job_queue, job);
		if (retval) job_return (handler->job_queue, job);
	}

	return retval;

}

// passes the packet to the handler of its type, directly or by its job queue,
// a direct handler releases it after it returns only if delete_packet is set,
// and the packet is always released when there is no handler or it can not be queued
void handler_packet_dispatch (
	Handler *handler, Packet *packet, const bool delete_packet,
	const char *owner_name, const char *handler_name
) {

	if (handler) {
		if (handler->direct_handle) {
			HandlerPacketValues values;
			handler_packet_values_start (&values, packet);

			const Cerver *previous = handler_direct_cerver;
			if (packet->cerver) handler_direct_cerver = packet->cerver;

			handler->handler (packet);

			handler_direct_cerver = previous;

			handler_stats_add (handler, &values);

			if (delete_packet) packet_delete (packet);
		}

		// added to the handler's job queue to be handled as soon as the handler is available
		else if (handler_push_packet (handler, packet)) {
			cerver_log_error (
				"Failed to push a new job to %s %s!", owner_name, handler_name
			);

			packet_delete (packet);
		}
	}

	else {
		cerver_log_warning ("%s does not have a %s!", owner_name, handler_name);

		packet_delete (packet);
	}

}

#pragma endregion

#pragma region handlers

const char *cerver_handler_error_to_string (
	const CerverHandlerError error
) {

	switch (error) {
		#define XX(num, name, string, description) case CERVER_HANDLER_ERROR_##name: return #string;
		CERVER_HANDLER_ERROR_MAP(XX)
		#undef XX
	}

	return cerver_handler_error_to_string (CERVER_HANDLER_ERROR_NONE);

}

const char *cerver_handler_error_description (
	const CerverHandlerError error
) {

	switch (error) {
		#define XX(num, name, string, description) case CERVER_HANDLER_ERROR_##name: return #description;
		CERVER_HANDLER_ERROR_MAP(XX)
		#undef XX
	}

	return cerver_handler_error_description (CERVER_HANDLER_ERROR_NONE);

}

// removes the connection that asked to end
static ClientConnectionsStatus cerver_client_packet_remove (const Packet *packet) {

	// the player of the client leaves its lobby
	game_connection_end (packet->cerver, packet->client, packet->connection);

	// the leave method of the lobby can close it, and the one that receives from it removes it
	return (packet->connection->socket->sock_fd > -1) ?
		client_remove_connection (packet->cerver, packet->client, packet->connection) :
		CLIENT_CONNECTIONS_STATUS_DROPPED;

}

// handles a packet of type PACKET_TYPE_CLIENT
static CerverHandlerError cerver_client_packet_handler (
	Packet *packet
) {

	CerverHandlerError error = CERVER_HANDLER_ERROR_NONE;

	switch (packet->header.request_type) {
		// the client is going to close its current connection
		// but will remain in the cerver if it has another connection active
		// if not, it will be dropped
		case CLIENT_PACKET_TYPE_CLOSE_CONNECTION: {
			#ifdef HANDLER_DEBUG
			cerver_log_debug (
				"Client %lu requested to close the connection",
				packet->client->id
			);
			#endif

			if (cerver_client_packet_remove (packet) == CLIENT_CONNECTIONS_STATUS_DROPPED) {
				error = CERVER_HANDLER_ERROR_DROPPED;
			}
		} break;

		// the client is going to disconnect
		// and will close all of its active connections
		// so drop it from the server
		case CLIENT_PACKET_TYPE_DISCONNECT: {
			const bool first = client_disconnect_request (packet->cerver, packet->client, packet->connection);
			(void) cerver_client_packet_remove (packet);

			if (first) cerver_event_trigger (CERVER_EVENT_CLIENT_DISCONNECTED, packet->cerver, NULL, NULL);

			// the connection was deleted, so the rest of its buffer is not handled
			error = CERVER_HANDLER_ERROR_DROPPED;
		} break;

		default: {
			#ifdef HANDLER_DEBUG
			cerver_log (
				LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
				"Got an unknown client packet in cerver %s",
				packet->cerver->info->name
			);
			#endif
		} break;
	}

	return error;

}

// handles a packet of type PACKET_TYPE_CLIENT that was received outside the packet handler,
// like the ones that the load balancer receives
CerverHandlerError cerver_client_packet_handle (Packet *packet) {

	return packet ? cerver_client_packet_handler (packet) : CERVER_HANDLER_ERROR_PACKET;

}

#define CERVER_FILES_UNABLE_MESSAGE				"Unable to process request"

#define CERVER_FILES_ROUTED_MESSAGE				"Files are not available behind a load balancer"

// only the data of a files cerver is a FileCerver, the one of a custom cerver belongs to the application
static bool cerver_has_files (const Cerver *cerver) {

	return cerver->cerver_data && (
		(cerver->type == CERVER_TYPE_FILES)
		|| ((cerver->type == CERVER_TYPE_CUSTOM) && (cerver->delete_cerver_data == file_cerver_delete))
	);

}

// the bytes of a file go in the socket behind its packet, and the connection of a load balancer is of all its clients:
// the request is refused before any of them, and the error goes back to its client
static bool cerver_request_files_routed (
	const Packet *packet, const CerverErrorType type, const char *error_message
) {

	const bool routed = (packet->header.route_id != 0);

	if (routed) {
		Packet *error_packet = error_packet_generate (type, error_message);
		if (error_packet) {
			packet_set_route_id (error_packet, packet->header.route_id);
			packet_set_network_values (error_packet, packet->cerver, packet->client, packet->connection, NULL);
			(void) packet_send (error_packet, 0, NULL, false);
			packet_delete (error_packet);
		}
	}

	return routed;

}

// answers a request for a file to a cerver that does not have them
static void cerver_request_files_unable (const Packet *packet, const CerverErrorType type) {

	#ifdef HANDLER_DEBUG
	cerver_log_warning (
		"Cerver %s is not able to handle requests for files",
		packet->cerver->info->name
	);
	#endif

	(void) error_packet_generate_and_send (
		type, CERVER_FILES_UNABLE_MESSAGE,
		packet->cerver, packet->client, packet->connection
	);

}

static inline void cerver_request_get_file_actual (Packet *packet) {

	FileCerver *file_cerver = (FileCerver *) packet->cerver->cerver_data;

	// the threads of every connection update the stats of the files cerver
	CERVER_STATS_ADD (file_cerver->stats->n_files_requests, 1);

	if (cerver_request_files_routed (packet, CERVER_ERROR_GET_FILE, CERVER_FILES_ROUTED_MESSAGE)) {
		CERVER_STATS_ADD (file_cerver->stats->n_bad_files_requests, 1);
		return;
	}

	// get the necessary information to fulfil the request
	FileHeader requested = { { 0 }, 0 };
	if (file_header_get (packet, &requested)) {
		const FileHeader *file_header = &requested;

		// search for the requested file in the configured paths
		String *actual_filename = file_cerver_search_file (
			file_cerver, file_header->filename
		);

		if (actual_filename) {
			#ifdef HANDLER_DEBUG
			cerver_log_debug (
				"cerver_request_get_file () - Sending %s...\n",
				actual_filename->str
			);
			#endif

			// if found, pipe the file contents to the client's socket fd
			// the socket should be blocked during the entire operation
			ssize_t sent = file_cerver_send_file (
				packet->cerver, packet->client, packet->connection,
				actual_filename->str
			);

			if (sent > 0) {
				CERVER_STATS_ADD (file_cerver->stats->n_success_files_requests, 1);
				CERVER_STATS_ADD (file_cerver->stats->n_files_sent, 1);
				CERVER_STATS_ADD (file_cerver->stats->n_bytes_sent, (u64) sent);

				#ifdef HANDLER_DEBUG
				cerver_log_success (
					"Sent file %s", actual_filename->str
				);
				#endif
			}

			else {
				cerver_log_error (
					"Failed to send file %s", actual_filename->str
				);

				CERVER_STATS_ADD (file_cerver->stats->n_bad_files_sent, 1);
			}

			str_delete (actual_filename);
		}

		else {
			#ifdef HANDLER_DEBUG
			cerver_log_warning ("cerver_request_get_file () - file not found");
			#endif

			// if not found, return an error to the client
			(void) error_packet_generate_and_send (
				CERVER_ERROR_FILE_NOT_FOUND, "File not found",
				packet->cerver, packet->client, packet->connection
			);

			CERVER_STATS_ADD (file_cerver->stats->n_bad_files_requests, 1);
		}

	}

	else {
		#ifdef HANDLER_DEBUG
		cerver_log_warning ("cerver_request_get_file () - missing file header");
		#endif

		// return a bad request error packet
		(void) error_packet_generate_and_send (
			CERVER_ERROR_GET_FILE, "Missing or invalid file header",
			packet->cerver, packet->client, packet->connection
		);

		CERVER_STATS_ADD (file_cerver->stats->n_bad_files_requests, 1);
	}

}

// handles a request from a client to get a file
void cerver_request_get_file (Packet *packet) {

	if (cerver_has_files (packet->cerver)) cerver_request_get_file_actual (packet);
	else if (!cerver_request_files_routed (packet, CERVER_ERROR_GET_FILE, CERVER_FILES_UNABLE_MESSAGE)) {
		cerver_request_files_unable (packet, CERVER_ERROR_GET_FILE);
	}

}

// the client sends the bytes of the file after its packet, where they would be read as packets:
// its connection is ended, and what it already received is discarded
static void cerver_request_send_file_end (const Packet *packet) {

	if (packet->connection) {
		packet->connection->receive_handle.state = RECEIVE_HANDLE_STATE_LOST;

		(void) connection_drop_request (packet->connection);
	}

}

static inline void cerver_request_send_file_actual (Packet *packet) {

	FileCerver *file_cerver = (FileCerver *) packet->cerver->cerver_data;

	CERVER_STATS_ADD (file_cerver->stats->n_files_upload_requests, 1);

	if (cerver_request_files_routed (packet, CERVER_ERROR_SEND_FILE, CERVER_FILES_ROUTED_MESSAGE)) {
		CERVER_STATS_ADD (file_cerver->stats->n_bad_files_upload_requests, 1);
		return;
	}

	// get the necessary information to fulfil the request
	FileHeader received = { { 0 }, 0 };
	if (file_header_get (packet, &received)) {
		FileHeader *file_header = &received;

		const char *file_data = NULL;
		size_t file_data_len = 0;

		// the file is sent after its packet, so its first bytes can be in the same buffer
		if (packet->connection) {
			file_data_len = receive_handle_take_trailing (
				&packet->connection->receive_handle, &file_data, (size_t) file_header->len
			);
		}

		char *saved_filename = NULL;
		if (!file_cerver->file_upload_handler (
			packet->cerver, packet->client, packet->connection,
			file_header,
			file_data, file_data_len,
			&saved_filename
		)) {
			CERVER_STATS_ADD (file_cerver->stats->n_success_files_uploaded, 1);

			CERVER_STATS_ADD (file_cerver->stats->n_bytes_received, file_header->len);

			if (file_cerver->file_upload_cb) {
				file_cerver->file_upload_cb (
					packet->cerver, packet->client, packet->connection,
					saved_filename
				);
			}
			
			if (saved_filename) free (saved_filename);
		}

		else {
			cerver_log_error ("Failed to receive file");

			CERVER_STATS_ADD (file_cerver->stats->n_bad_files_received, 1);
		}
	}

	else {
		// return a bad request error packet
		(void) error_packet_generate_and_send (
			CERVER_ERROR_SEND_FILE, "Missing or invalid file header",
			packet->cerver, packet->client, packet->connection
		);

		CERVER_STATS_ADD (file_cerver->stats->n_bad_files_upload_requests, 1);

		cerver_request_send_file_end (packet);
	}

}

// handles a request from a client to upload a file
void cerver_request_send_file (Packet *packet) {

	if (cerver_has_files (packet->cerver)) cerver_request_send_file_actual (packet);
	else if (!cerver_request_files_routed (packet, CERVER_ERROR_SEND_FILE, CERVER_FILES_UNABLE_MESSAGE)) {
		cerver_request_files_unable (packet, CERVER_ERROR_SEND_FILE);

		cerver_request_send_file_end (packet);
	}

}

// handles a request made from the client
static void cerver_request_packet_handler (Packet *packet) {

	switch (packet->header.request_type) {
		// request from a client to get a file
		case REQUEST_PACKET_TYPE_GET_FILE:
			cerver_request_get_file (packet);
			break;

		// request from a client to upload a file
		case REQUEST_PACKET_TYPE_SEND_FILE:
			cerver_request_send_file (packet);
			break;

		default: {
			#ifdef HANDLER_DEBUG
			cerver_log (
				LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
				"Got an unknown request packet in cerver %s",
				packet->cerver->info->name
			);
			#endif
		} break;
	}

}

// sends back a test packet to the client!
void cerver_test_packet_handler (Packet *packet) {

	#ifdef HANDLER_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_PACKET,
		"Got a test packet in cerver %s.",
		packet->cerver->info->name
	);
	#endif

	Packet request = {
		.cerver = packet->cerver,
		.client = packet->client,
		.connection = packet->connection,
		.lobby = packet->lobby,

		.packet_type = PACKET_TYPE_NONE,
		.req_type = 0,

		.data_size = 0,
		.data = NULL,
		.data_ptr = NULL,
		.data_end = NULL,
		.data_ref = false,

		.remaining_data = 0,

		.header = packet->header,
		.encoded_header = { 0 },

		.version = CERVER_ZERO_INITIALIZER,

		// the header of the test packet is encoded again from here when it is sent
		.packet_size = PACKET_HEADER_SIZE,
		.packet = (void *) request.encoded_header,
		.packet_ref = true,

		.release = NULL,
		.release_args = NULL,

		.data_class = 0,
		.recycle_next = NULL
	};

	// only the header goes back, a test packet with data must not announce it
	request.header.packet_size = PACKET_HEADER_SIZE;

	(void) packet_send (&request, 0, NULL, false);

}

// passes the packet to the handler selected by its id, directly or by its job queue
// a packet without a handler, or that could not be pushed, is released here
static void cerver_multiple_app_packet_handler (Packet *packet, const bool delete_packet) {

	const u8 handler_id = packet->header.handler_id;

	Handler *handler = (handler_id < packet->cerver->n_handlers) ?
		packet->cerver->handlers[handler_id] : NULL;

	if (!handler) {
		cerver_log_warning (
			"Cerver %s does not have an app handler with id %u!",
			packet->cerver->info->name, (unsigned int) handler_id
		);

		packet_delete (packet);
	}

	else {
		handler_packet_dispatch (
			handler, packet, delete_packet,
			packet->cerver->info->name, "multiple app handler"
		);
	}

}

// passes the packet to the handler of its request type, set with cerver_set_request_handler ()
// returns true if the request type has a handler, false to use the one of its packet type
static bool cerver_request_type_packet_handler (Packet *packet, const bool delete_packet) {

	Handler *handler = cerver_get_request_handler (
		packet->cerver, packet->header.packet_type, packet->header.request_type
	);

	if (handler) {
		handler_packet_dispatch (
			handler, packet, delete_packet,
			packet->cerver->info->name, "request_handler"
		);
	}

	return (handler != NULL);

}

// handles an PACKET_TYPE_APP packet type
static void cerver_app_packet_handler (Packet *packet) {

	const bool delete_packet = packet->cerver->app_packet_handler_delete_packet;

	if (cerver_request_type_packet_handler (packet, delete_packet)) {
		// the handler of its request type has the packet
	}

	else if (packet->cerver->multiple_handlers) {
		cerver_multiple_app_packet_handler (packet, delete_packet);
	}

	else {
		handler_packet_dispatch (
			packet->cerver->app_packet_handler, packet, delete_packet,
			packet->cerver->info->name, "app_packet_handler"
		);
	}

}

// handles an PACKET_TYPE_APP_ERROR packet type
static void cerver_app_error_packet_handler (Packet *packet) {

	const bool delete_packet = packet->cerver->app_error_packet_handler_delete_packet;

	if (!cerver_request_type_packet_handler (packet, delete_packet)) {
		handler_packet_dispatch (
			packet->cerver->app_error_packet_handler, packet, delete_packet,
			packet->cerver->info->name, "app_error_packet_handler"
		);
	}

}

// handles a PACKET_TYPE_CUSTOM packet type
static void cerver_custom_packet_handler (Packet *packet) {

	const bool delete_packet = packet->cerver->custom_packet_handler_delete_packet;

	if (!cerver_request_type_packet_handler (packet, delete_packet)) {
		handler_packet_dispatch (
			packet->cerver->custom_packet_handler, packet, delete_packet,
			packet->cerver->info->name, "custom_packet_handler"
		);
	}

}

static const char *const cerver_bad_packet_version = { "The packet has an incompatible version" };
static const char *const cerver_bad_packet_type = { "The packet has an unknown type" };
static const char *const cerver_already_authenticated = { "The connection is already authenticated" };
static const char *const cerver_bad_stats_request = { "The stats request is not a valid CerverStatsRequest" };

// a bad packet of an authenticated connection: its sender gets an error,
// and the connection is dropped when it reaches the cerver limit
// returns CERVER_HANDLER_ERROR_DROPPED when the connection is being dropped
// the address of an UDP peer that did not authenticate can be forged,
// so it is not answered, the answer could flood someone else
static bool cerver_bad_packet_answer_allowed (const Connection *connection) {

	return (connection->protocol != PROTOCOL_UDP) || connection_has_datagram_token (connection);

}

// an UDP peer does not have a socket, its peers remove it (udp.c)
static void cerver_bad_packet_drop (const Packet *packet) {

	if (packet->connection->protocol == PROTOCOL_UDP) {
		cerver_log_warning (
			"Cerver %s UDP peer %s:%u sent %u bad packets - dropping...",
			packet->cerver->info->name,
			packet->connection->ip, (unsigned int) packet->connection->port,
			(unsigned int) packet->connection->bad_packets
		);
	}

	else {
		cerver_log_warning (
			"Cerver %s connection <%d> sent %u bad packets - dropping...",
			packet->cerver->info->name, packet->connection->socket->sock_fd,
			(unsigned int) packet->connection->bad_packets
		);

		// the receive loop removes it, like when the client closes it
		(void) connection_drop_request (packet->connection);
	}

}

static CerverHandlerError cerver_bad_packet (const Packet *packet, const char *reason) {

	CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_bad_packets, 1);

	if (cerver_bad_packet_answer_allowed (packet->connection)) {
		(void) error_packet_generate_and_send (
			CERVER_ERROR_PACKET_ERROR, reason,
			packet->cerver, packet->client, packet->connection
		);
	}

	packet->connection->bad_packets += 1;

	const u8 max_bad_packets = packet->cerver->max_bad_packets;
	if (!max_bad_packets || (packet->connection->bad_packets < max_bad_packets)) {
		return CERVER_HANDLER_ERROR_NONE;
	}

	cerver_bad_packet_drop (packet);

	return CERVER_HANDLER_ERROR_DROPPED;

}

static CerverHandlerError cerver_packet_handler_check_version (
	Packet *packet
) {

	// the version came in the header, it used to be expected in the data,
	// and the check was inverted, so every valid packet was rejected
	// a rejected packet is handled by cerver_bad_packet ()
	return packet_check (packet) ? CERVER_HANDLER_ERROR_NONE : CERVER_HANDLER_ERROR_PACKET;

}

// a request without data asks for every field (the requests of the 1.9.3),
// one with a CerverStatsRequest for the fields of its bits
// returns 0 with the fields, 1 for data that is not a CerverStatsRequest
static u8 cerver_stats_request_fields (const Packet *request, u64 *fields) {

	u8 retval = 0;

	*fields = CERVER_STATS_FIELD_ALL;

	if (request->data_size) {
		CerverStatsRequest stats_request;
		const SerializerResult result = packet_get_object (
			request, &cerver_stats_request_schema, NULL, &stats_request
		);

		if (result == SERIALIZER_RESULT_NONE) *fields = stats_request.fields;
		else retval = 1;
	}

	return retval;

}

static void cerver_stats_send_bad_request (const Packet *request) {

	(void) error_packet_generate_and_send (
		CERVER_ERROR_PACKET_ERROR, cerver_bad_stats_request,
		request->cerver, request->client, request->connection
	);

}

static void cerver_stats_send_fields (const Packet *request, const u64 fields) {

	Packet *stats = cerver_stats_packet_generate_with_fields (request->cerver, fields);
	if (stats) {
		packet_set_network_values (stats, request->cerver, request->client, request->connection, NULL);
		(void) packet_send (stats, 0, NULL, false);

		packet_delete (stats);
	}

}

// the stats of the cerver go to the connection that asked for them, a bad request is answered with an error
static void cerver_stats_send (const Packet *request) {

	u64 fields = 0;
	if (cerver_stats_request_fields (request, &fields)) cerver_stats_send_bad_request (request);
	else cerver_stats_send_fields (request, fields);

}

// a cerver only answers the stats requests of its clients, when they are enabled (cerver_set_stats_requests ()),
// any other cerver packet from a client is not handled
static void cerver_packet_handler_cerver (Packet *packet) {

	const bool answered = (packet->header.request_type == CERVER_PACKET_TYPE_STATS)
		&& packet->cerver->stats_requests;

	if (answered) cerver_stats_send (packet);

	packet_delete (packet);

}

static CerverHandlerError cerver_packet_handler_actual (
	Packet *packet
) {

	CerverHandlerError error = CERVER_HANDLER_ERROR_NONE;

	switch (packet->header.packet_type) {
		// a cerver does not handle these packets from a client, they were leaked
		case PACKET_TYPE_NONE:
			packet_delete (packet);
			break;

		case PACKET_TYPE_CERVER:
			cerver_packet_handler_cerver (packet);
			break;

		case PACKET_TYPE_CLIENT: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_client_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_client_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_client_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_client_packets, 1);
			error = cerver_client_packet_handler (packet);
			packet_delete (packet);
		} break;

		// handles an error from the client
		case PACKET_TYPE_ERROR: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_error_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_error_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_error_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_error_packets, 1);
			cerver_error_packet_handler (packet);
			packet_delete (packet);
		} break;

		// handles a request made from the client
		case PACKET_TYPE_REQUEST: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_request_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_request_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_request_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_request_packets, 1);
			cerver_request_packet_handler (packet);
			packet_delete (packet);
		} break;

		// handles authentication packets
		case PACKET_TYPE_AUTH: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_auth_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_auth_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_auth_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_auth_packets, 1);

			// the connection is already authenticated, the packet is answered and discarded
			(void) error_packet_generate_and_send (
				CERVER_ERROR_PACKET_ERROR, cerver_already_authenticated,
				packet->cerver, packet->client, packet->connection
			);

			packet_delete (packet);
		} break;

		// handles a game packet sent from the client
		case PACKET_TYPE_GAME: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_game_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_game_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_game_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_game_packets, 1);
			game_packet_handler (packet);
			// the game handlers only read it, it was leaked
			packet_delete (packet);
		} break;

		// user set handler to handle app specific packets
		case PACKET_TYPE_APP: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_app_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_app_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_app_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_app_packets, 1);

			// the lobby of a player takes its app packets while it runs
			if (!game_lobby_app_packet (packet)) cerver_app_packet_handler (packet);
		} break;

		// user set handler to handle app specific errors
		case PACKET_TYPE_APP_ERROR: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_app_error_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_app_error_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_app_error_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_app_error_packets, 1);
			cerver_app_error_packet_handler (packet);
		} break;

		// custom packet hanlder
		case PACKET_TYPE_CUSTOM: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_custom_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_custom_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_custom_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_custom_packets, 1);
			cerver_custom_packet_handler (packet);
		} break;

		// acknowledge the client we have received his test packet
		case PACKET_TYPE_TEST: {
			CERVER_STATS_ADD (packet->cerver->stats->received_packets->n_test_packets, 1);
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_test_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_test_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_test_packets, 1);
			cerver_test_packet_handler (packet);
			packet_delete (packet);
		} break;

		default: {
			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->received_packets->n_bad_packets, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->received_packets->n_bad_packets, 1);
			#endif
			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->received_packets->n_bad_packets, 1);

			error = cerver_bad_packet (packet, cerver_bad_packet_type);
			packet_delete (packet);
		} break;
	}

	return error;

}

// handle packet based on type
static u8 cerver_packet_handler (Packet *packet) {

	u8 retval = 1;

	CerverHandlerError error = CERVER_HANDLER_ERROR_NONE;
	if (packet->cerver->check_packets) {
		if (!cerver_packet_handler_check_version (packet)) {
			error = cerver_packet_handler_actual (packet);
		}

		// a rejected packet is a bad one, it used to be leaked
		else {
			error = cerver_bad_packet (packet, cerver_bad_packet_version);
			packet_delete (packet);
		}
	}

	else {
		error = cerver_packet_handler_actual (packet);
	}

	switch (error) {
		case CERVER_HANDLER_ERROR_NONE:
			retval = 0;
			break;

		default: break;
	}

	return retval;

}

// handles the packet of a datagram of an UDP cerver, like the packets of a TCP connection
// returns 0 on success, 1 if the packet was bad or its peer must be removed
u8 cerver_udp_packet_handle (Packet *packet) {

	CERVER_STATS_ADD (packet->cerver->stats->client_n_packets_received, 1);
	CERVER_STATS_ADD (packet->cerver->stats->total_n_packets_received, 1);

	#ifdef CLIENT_STATS
	CERVER_STATS_ADD (packet->client->stats->n_packets_received, 1);
	#endif
	#ifdef CONNECTION_STATS
	CERVER_STATS_ADD (packet->connection->stats->n_packets_received, 1);
	#endif

	return cerver_packet_handler (packet);

}

static u8 cerver_packet_select_handler (
	ReceiveHandle *receive_handle, Packet *packet
) {

	u8 retval = 1;

	switch (receive_handle->type) {
		case RECEIVE_TYPE_NONE: break;

		case RECEIVE_TYPE_NORMAL: {
			packet->cerver = receive_handle->cerver;
			packet->client = receive_handle->client;
			packet->connection = receive_handle->connection;

			CERVER_STATS_ADD (packet->cerver->stats->client_n_packets_received, 1);
			CERVER_STATS_ADD (packet->cerver->stats->total_n_packets_received, 1);

			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (packet->client->stats->n_packets_received, 1);
			#endif
			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (packet->connection->stats->n_packets_received, 1);
			#endif

			if (packet->lobby) CERVER_STATS_ADD (packet->lobby->stats->n_packets_received, 1);

			retval = cerver_packet_handler (packet);
		} break;

		case RECEIVE_TYPE_ON_HOLD: {
			packet->cerver = receive_handle->cerver;
			packet->connection = receive_handle->connection;

			CERVER_STATS_ADD (packet->cerver->stats->on_hold_n_packets_received, 1);
			CERVER_STATS_ADD (packet->connection->stats->n_packets_received, 1);

			retval = on_hold_packet_handler (packet);
		} break;

		case RECEIVE_TYPE_ADMIN: {
			packet->cerver = receive_handle->cerver;
			packet->connection = receive_handle->connection;
			packet->client = receive_handle->admin->client;

			CERVER_STATS_ADD (packet->cerver->admin->stats->total_n_packets_received, 1);

			CERVER_STATS_ADD (receive_handle->admin->client->stats->n_packets_received, 1);

			CERVER_STATS_ADD (packet->connection->stats->n_packets_received, 1);

			retval = admin_packet_handler (packet);
		} break;

		default: break;
	}

	return retval;

}

#pragma endregion

#pragma region receive

u8 cerver_poll_unregister_sock_fd (Cerver *cerver, const i32 sock_fd);

static FreeList cerver_receive_recycled = FREELIST_INITIALIZER (
	CerverReceive, recycle_next, CERVER_RECEIVE_RECYCLE_LIMIT
);

// the recycled receives are released when the library is unloaded
__attribute__ ((destructor)) static void cerver_receive_recycled_drain (void) {

	freelist_drain (&cerver_receive_recycled, free);

}

CerverReceive *cerver_receive_new (void) {

	CerverReceive *cr = (CerverReceive *) freelist_pop (&cerver_receive_recycled);
	if (!cr) cr = (CerverReceive *) malloc (sizeof (CerverReceive));

	if (cr) {
		cr->type = RECEIVE_TYPE_NONE;

		cr->cerver = NULL;

		cr->socket = NULL;
		cr->connection = NULL;
		cr->client = NULL;
		cr->admin = NULL;

		cr->lobby = NULL;

		cr->n_requests = 0;
		cr->idle_deadline = 0;

		cr->recycle_next = NULL;
	}

	return cr;

}

// releases the reference that the receive holds to its socket
// and keeps the receive to be reused
void cerver_receive_delete (void *ptr) {

	if (ptr) {
		CerverReceive *cr = (CerverReceive *) ptr;

		socket_delete (cr->socket);

		if (freelist_push (&cerver_receive_recycled, cr)) free (cr);
	}

}

static inline void cerver_receive_create_normal (
	CerverReceive *cr,
	Cerver *cerver, const i32 sock_fd
) {

	cr->client = client_get_with_sock_fd (cerver, sock_fd);
	if (cr->client) {
		cr->connection = connection_get_with_sock_fd_from_client (cr->client, sock_fd);
	}

	if (cr->connection) cr->socket = socket_reference (cr->connection->socket);

	// its connection was removed by another thread, the fd is not of this one anymore
	else {
		// #ifdef CERVER_DEBUG
		cerver_log_error (
			"cerver_receive_create () - RECEIVE_TYPE_NORMAL - no connection with sock fd <%d>",
			sock_fd
		);
		// #endif

		// remove the sock fd from the cerver's main poll array
		cerver_poll_unregister_sock_fd (cerver, sock_fd);

		// try to remove the sock fd from the cerver's map
		const void *key = &sock_fd;
		htab_remove (cerver->client_sock_fd_map, key, sizeof (i32));
	}

}

static inline void cerver_receive_create_on_hold (
	CerverReceive *cr,
	Cerver *cerver, const i32 sock_fd
) {

	cr->connection = connection_get_with_sock_fd_from_on_hold (cerver, sock_fd);
	if (cr->connection) {
		cr->socket = socket_reference (cr->connection->socket);
	}

	// its connection was removed by another thread, the fd is not of this one anymore
	else {
		// #ifdef CERVER_DEBUG
		cerver_log_error (
			"cerver_receive_create () - RECEIVE_TYPE_ON_HOLD - no connection with sock fd <%d>",
			sock_fd
		);
		// #endif

		// remove the sock fd from the cerver's on hold poll array
		on_hold_poll_unregister_sock_fd (cerver, sock_fd);
	}

}

static inline void cerver_receive_create_admin (
	CerverReceive *cr,
	Cerver *cerver, const i32 sock_fd
) {

	cr->admin = admin_get_with_sock_fd (cerver->admin, sock_fd);
	if (cr->admin) {
		cr->client = cr->admin->client;
		cr->connection = connection_get_with_sock_fd_from_client (cr->client, sock_fd);
	}

	if (cr->connection) cr->socket = socket_reference (cr->connection->socket);

	// its connection was removed by another thread, the fd is not of this one anymore
	else {
		// #ifdef ADMIN_DEBUG
		cerver_log_error (
			"cerver_receive_create () - RECEIVE_TYPE_ADMIN - no connection with sock fd <%d>",
			sock_fd
		);
		// #endif

		// remove the sock fd from the cerver's admin poll array
		admin_cerver_poll_unregister_sock_fd (cerver->admin, sock_fd);
	}

}

CerverReceive *cerver_receive_create (
	ReceiveType receive_type,
	Cerver *cerver, const i32 sock_fd
) {

	CerverReceive *cr = cerver_receive_new ();
	if (cr) {
		cr->type = receive_type;

		cr->cerver = cerver;

		switch (cr->type) {
			case RECEIVE_TYPE_NONE: break;

			case RECEIVE_TYPE_NORMAL:
				cerver_receive_create_normal (cr, cerver, sock_fd);
				break;

			case RECEIVE_TYPE_ON_HOLD:
				cerver_receive_create_on_hold (cr, cerver, sock_fd);
				break;

			case RECEIVE_TYPE_ADMIN:
				cerver_receive_create_admin (cr, cerver, sock_fd);
				break;

			default: break;
		}
	}

	return cr;

}

CerverReceive *cerver_receive_create_full (
	ReceiveType receive_type,
	Cerver *cerver,
	Client *client, Connection *connection
) {

	CerverReceive *cr = cerver_receive_new ();
	if (cr) {
		cr->type = receive_type;

		cr->cerver = cerver;

		cr->socket = connection ? socket_reference (connection->socket) : NULL;
		cr->connection = connection;
		cr->client = client;
	}

	return cr;

}

// default cerver receive handler
// assembles packets from the received buffers, no matter where the buffers are split
void cerver_receive_handle_buffer (
	void *receive_handle_ptr
) {

	ReceiveHandle *receive_handle = (ReceiveHandle *) receive_handle_ptr;

	receive_handle_buffer (
		receive_handle,
		receive_handle->cerver->max_received_packet_size,
		cerver_packet_select_handler
	);

}

// handles a failed receive from a connection associatd with a client
// ends the connection to prevent seg faults or signals for bad sock fd
void cerver_receive_handle_failed (CerverReceive *cr) {

	if (cr->socket) {
		// the player of the client leaves its lobby before the socket is locked,
		// a lobby that ends waits for its threads, that can receive from this socket
		if (cr->type == RECEIVE_TYPE_NORMAL) {
			game_connection_end (cr->cerver, cr->client, cr->connection);
		}

		(void) pthread_mutex_lock (cr->socket->read_mutex);

		// 0 is a valid fd, a closed socket has -1
		if (cr->socket->sock_fd > -1) {
			switch (cr->type) {
				case RECEIVE_TYPE_NORMAL: {
					(void) client_remove_connection (cr->cerver, cr->client, cr->connection);
				} break;

				case RECEIVE_TYPE_ON_HOLD: {
					on_hold_connection_disconnected (cr->cerver, cr->connection);
				} break;

				case RECEIVE_TYPE_ADMIN: {
					(void) admin_remove_connection_with_sock_fd (
						cr->cerver->admin, cr->admin, cr->socket->sock_fd
					);
				} break;

				default: break;
			}
		}

		(void) pthread_mutex_unlock (cr->socket->read_mutex);
	}

}

static inline void cerver_receive_success_receive_handle (
	CerverReceive *cr,
	const size_t received,
	char *packet_buffer, const size_t packet_buffer_size
) {

	ReceiveHandle *receive_handle = &cr->connection->receive_handle;
	receive_handle->type = cr->type;

	receive_handle->cerver = cr->cerver;

	receive_handle->socket = cr->socket;
	receive_handle->connection = cr->connection;
	receive_handle->client = cr->client;
	receive_handle->admin = cr->admin;

	receive_handle->lobby = cr->lobby;

	receive_handle->buffer = packet_buffer;
	receive_handle->buffer_size = packet_buffer_size;
	receive_handle->received_size = received;

	if (receive_handle->state == RECEIVE_HANDLE_STATE_NONE) {
		receive_handle->state = RECEIVE_HANDLE_STATE_NORMAL;
	}

	// the one that authenticates gives the connection to another thread, so it is never closed by its methods
	const Connection *previous = connection_receiving_start (
		(cr->type == RECEIVE_TYPE_ON_HOLD) ? NULL : cr->connection
	);
	cr->cerver->handle_received_buffer (receive_handle);
	connection_receiving_end (previous);

}

static void cerver_receive_success (
	CerverReceive *cr,
	const size_t received,
	char *packet_buffer, const size_t packet_buffer_size
) {

	cr->socket->packet_buffer_size = received;

	CERVER_STATS_ADD (cr->cerver->stats->total_n_receives_done, 1);
	CERVER_STATS_ADD (cr->cerver->stats->total_bytes_received, received);

	if (cr->lobby) {
		CERVER_STATS_ADD (cr->lobby->stats->n_receives_done, 1);
		CERVER_STATS_ADD (cr->lobby->stats->bytes_received, received);
	}

	switch (cr->type) {
		case RECEIVE_TYPE_NORMAL: {
			CERVER_STATS_ADD (cr->cerver->stats->client_receives_done, 1);
			CERVER_STATS_ADD (cr->cerver->stats->client_bytes_received, received);

			// read by the inactive clients thread
			__atomic_store_n (&cr->client->last_activity, time (NULL), __ATOMIC_RELAXED);

			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (cr->client->stats->n_receives_done, 1);
			CERVER_STATS_ADD (cr->client->stats->total_bytes_received, received);
			#endif

			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (cr->connection->stats->n_receives_done, 1);
			CERVER_STATS_ADD (cr->connection->stats->total_bytes_received, received);
			#endif
		} break;

		case RECEIVE_TYPE_ON_HOLD: {
			CERVER_STATS_ADD (cr->cerver->stats->on_hold_receives_done, 1);
			CERVER_STATS_ADD (cr->cerver->stats->on_hold_bytes_received, received);

			CERVER_STATS_ADD (cr->connection->stats->n_receives_done, 1);
			CERVER_STATS_ADD (cr->connection->stats->total_bytes_received, received);
		} break;

		case RECEIVE_TYPE_ADMIN: {
			CERVER_STATS_ADD (cr->cerver->admin->stats->total_n_receives_done, 1);
			CERVER_STATS_ADD (cr->cerver->admin->stats->total_bytes_received, received);

			#ifdef CLIENT_STATS
			CERVER_STATS_ADD (cr->client->stats->n_receives_done, 1);
			CERVER_STATS_ADD (cr->client->stats->total_bytes_received, received);
			#endif

			#ifdef CONNECTION_STATS
			CERVER_STATS_ADD (cr->connection->stats->n_receives_done, 1);
			CERVER_STATS_ADD (cr->connection->stats->total_bytes_received, received);
			#endif
		} break;

		default: break;
	}

	cerver_receive_success_receive_handle (
		cr,
		received,
		packet_buffer, packet_buffer_size
	);

}

// what is left in the socket of a connection that was asked to end is not handled
static inline bool cerver_receive_is_ending (const CerverReceive *cr) {

	return (cr->type != RECEIVE_TYPE_ON_HOLD) && cr->connection
		&& __atomic_load_n (&cr->connection->shut_down, __ATOMIC_ACQUIRE);

}

// a handler of the application can close the connection that is received,
// it leaves the cerver here because nothing else is received from it
void cerver_receive_remove_closed (CerverReceive *cr, const i32 sock_fd) {

	if ((cr->type == RECEIVE_TYPE_NORMAL) && cr->client && cr->socket && (cr->socket->sock_fd < 0)) {
		client_remove_closed_connection (cr->cerver, cr->client, cr->connection, cr->socket, sock_fd, true);
	}

	else if ((cr->type == RECEIVE_TYPE_ADMIN) && cr->admin && cr->socket && (cr->socket->sock_fd < 0)) {
		admin_remove_closed_connection (cr->cerver->admin, cr->admin, cr->connection, cr->socket, sock_fd);
	}

}

// a receive that timed out, that had no data or that a signal interrupted
// keeps the connection, the next receive tries again
static inline bool cerver_receive_should_retry (const int error) {

	return (error == EAGAIN) || (error == EWOULDBLOCK) || (error == EINTR);

}

// a connection that is on hold is read up to the end of its packet: what follows an authentication
// stays in the socket, for the one that receives from the connection next
static size_t cerver_receive_size (const CerverReceive *cr, const size_t packet_buffer_size) {

	size_t size = packet_buffer_size;

	if (
		(cr->type == RECEIVE_TYPE_ON_HOLD)
		&& (cr->cerver->handle_received_buffer == cerver_receive_handle_buffer)
	) {
		const size_t missing = receive_handle_missing (&cr->connection->receive_handle);
		if (missing < size) size = missing;
	}

	return size;

}

static ssize_t cerver_receive_internal_once (
	CerverReceive *cr,
	char *packet_buffer, const size_t packet_buffer_size
) {

	// only the polls receive here, and they never wait for data, nor for the rest of a record of TLS:
	// the next poll () reports it
	ssize_t rc = socket_receive (
		cr->socket,
		packet_buffer, cerver_receive_size (cr, packet_buffer_size),
		MSG_DONTWAIT
	);

	switch (rc) {
		case -1: {
			// no more data to read
			if (!cerver_receive_should_retry (errno)) {
				#ifdef HANDLER_DEBUG
				cerver_log (
					LOG_TYPE_ERROR, LOG_TYPE_CERVER,
					"cerver_receive () - rc < 0 - sock fd: %d",
					cr->socket->sock_fd
				);

				perror ("Error ");
				#endif

				cerver_receive_handle_failed (cr);
			}
		} break;

		case 0: {
			// man recv -> steam socket perfomed an orderly shutdown
			// but in dgram it might mean something?
			#ifdef HANDLER_DEBUG
			cerver_log (
				LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
				"cerver_recieve () - rc == 0 - sock fd: %d",
				cr->socket->sock_fd
			);

			// perror ("Error ");
			#endif

			cerver_receive_handle_failed (cr);
		} break;

		default: {
			#ifdef RECEIVE_DEBUG
			cerver_log_debug (
				"recv () - %ld bytes from %d sock fd",
				rc, cr->socket->sock_fd
			);
			#endif

			if (cerver_receive_is_ending (cr)) cerver_receive_handle_failed (cr);
			else cerver_receive_success (cr, rc, packet_buffer, packet_buffer_size);
		} break;
	}

	return rc;

}

// a connection that authenticated is received by another thread, that can delete it
static bool cerver_receive_is_owner (const CerverReceive *cr, const i32 sock_fd) {

	if (
		(cr->type == RECEIVE_TYPE_ON_HOLD)
		&& (connection_get_with_sock_fd_from_on_hold (cr->cerver, sock_fd) != cr->connection)
	) return false;

	return (cr->socket->sock_fd > -1);

}

// with TLS the records that were decrypted already never wake the poll () again, they are received now
void cerver_receive_internal (
	CerverReceive *cr,
	char *packet_buffer, const size_t packet_buffer_size
) {

	// a fd without its client or its connection (another thread removed them, or a rogue fd that the receive
	// already closed) has no socket to read: the polls called it anyway, and it read from a NULL socket
	if (!cr->socket) return;

	const i32 sock_fd = cr->socket->sock_fd;
	ssize_t rc = cerver_receive_internal_once (cr, packet_buffer, packet_buffer_size);

	while ((rc > 0) && cerver_receive_is_owner (cr, sock_fd) && socket_pending (cr->socket)) {
		rc = cerver_receive_internal_once (cr, packet_buffer, packet_buffer_size);
	}

}

// packet buffer only gets deleted if cerver_receive_handle_buffer () is used
static inline u8 cerver_receive_threads_actual (
	CerverReceive *cr,
	char *buffer, const size_t buffer_size
) {

	u8 retval = 1;

	ssize_t rc = socket_receive (cr->socket, buffer, buffer_size, 0);
	switch (rc) {
		case -1: {
			if (cerver_receive_should_retry (errno)) {
				#ifdef SOCKET_DEBUG
				cerver_log_debug (
					"cerver_receive_threads () - sock fd: %d timed out",
					cr->socket->sock_fd
				);
				#endif

				retval = 0;
			}

			else {
				#ifdef HANDLER_DEBUG
				cerver_log (
					LOG_TYPE_ERROR, LOG_TYPE_CERVER,
					"cerver_receive_threads () - rc < 0 - sock fd: %d",
					cr->socket->sock_fd
				);

				perror ("Error ");
				#endif
			}
		} break;

		case 0: {
			#ifdef HANDLER_DEBUG
			cerver_log (
				LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
				"cerver_receive_threads () - rc == 0 - sock fd: %d",
				cr->socket->sock_fd
			);

			// perror ("Error ");
			#endif
		} break;

		default: {
			if (!cerver_receive_is_ending (cr)) {
				cerver_receive_success (cr, (size_t) rc, buffer, buffer_size);

				retval = 0;
			}
		} break;
	}

	return retval;

}

// the load balancer receives complete packets and routes them to its services,
// the route of the connection lives while it is received, a connection without one is not received
// a packet can end the connection, so it is never used after the receive loop
static void cerver_receive_threads_balancer (CerverReceive *cr) {

	Balancer *balancer = cr->cerver->balancer;

	const u32 route_id = balancer_connection_start (balancer, cr->socket);
	if (cr->connection) cr->connection->route_id = route_id;

	while (
		route_id
		&& (cr->socket->sock_fd > -1)
		&& cerver_is_running (cr->cerver)
		&& !cerver_receive_is_ending (cr)
		&& !balancer_receive (cr)
	);

	balancer_connection_end (balancer, route_id);

}

static void *cerver_receive_threads (void *cerver_receive_ptr) {

	CerverReceive *cr = (CerverReceive *) cerver_receive_ptr;

	i32 sock_fd = cr->socket->sock_fd;

	#ifdef HANDLER_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_HANDLER,
		"cerver_receive_threads () - sock fd <%d> connection thread has started",
		sock_fd
	);
	#endif

	// set the socket's timeout to prevent thread from getting stuck if no more data to read
	(void) sock_set_timeout (sock_fd, CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT);

	const size_t buffer_size = cr->cerver->receive_buffer_size;
	char *buffer = (char *) calloc (buffer_size, sizeof (char));
	if (cr->cerver->type == CERVER_TYPE_BALANCER) {
		free (buffer);
		cerver_receive_threads_balancer (cr);
	}

	else if (buffer) {
		while (
			(cr->socket->sock_fd > -1)
			&& cerver_is_running (cr->cerver)
			&& !cerver_receive_threads_actual (cr, buffer, buffer_size)
		);

		free (buffer);
	}

	else {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_HANDLER,
			"cerver_receive_threads () - "
			"Failed to allocate packet buffer for sock fd <%d> connection!",
			cr->connection->socket->sock_fd
		);
	}

	// the player of the client leaves its lobby, if the connection has not already ended
	if (cr->socket->sock_fd > -1) game_connection_end (cr->cerver, cr->client, cr->connection);

	if (cr->socket->sock_fd > -1) (void) client_remove_connection (cr->cerver, cr->client, cr->connection);

	else cerver_receive_remove_closed (cr, sock_fd);

	cerver_receive_delete (cr);

	#ifdef HANDLER_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_HANDLER,
		"cerver_receive_threads () - loop has ended - "
		"dropping sock fd <%d> connection...",
		sock_fd
	);
	#endif

	return NULL;

}

static void cerver_receive_threads_work (void *cerver_receive_ptr) {

	(void) cerver_receive_threads (cerver_receive_ptr);

}

// a client connection that the cerver can not handle
// (the thpool is full or the cerver is being drained)
static void cerver_receive_threads_reject (void *cerver_receive_ptr) {

	CerverReceive *cr = (CerverReceive *) cerver_receive_ptr;

	CERVER_STATS_ADD (cr->cerver->stats->total_rejected_connections, 1);

	if (cr->socket->sock_fd > -1) {
		// the action of an event could join its client to a lobby
		game_connection_reject (cr->cerver, cr->client, cr->connection);

		(void) client_remove_connection (cr->cerver, cr->client, cr->connection);
	}

	cerver_receive_delete (cr);

}

// the timeouts of the recv () calls of a HTTP connection,
// the deadlines of each one of its requests are in its receive
typedef struct HttpConnectionTimeouts {

	// the most milliseconds that a recv () waits, the idle timeout of the cerver
	unsigned int idle_timeout;

	// the SO_RCVTIMEO in milliseconds that the socket currently has
	unsigned int applied_timeout;

	// while the cerver is ending, when the idle timeout ends: its recv () waits less than it; 0 before it
	double idle;

} HttpConnectionTimeouts;

// the most milliseconds that a recv () waits while the cerver is ending, so its thread sees the end of the drain
#define HANDLER_DRAIN_RECEIVE_TIMEOUT				256

#define HANDLER_MILLISECONDS_PER_SECOND				1000
#define HANDLER_MICROSECONDS_PER_MILLISECOND		1000

// the most milliseconds that a thread waits for the next request of its connection
// before it checks again whether its cerver stops or another connection waits for a thread
#define HANDLER_KEEP_ALIVE_POLL						(1 << 6)

// the milliseconds that a thread waits for the next request of its connection while another one waits for a thread:
// then it gives its idle connection back to the thpool and takes the next one, so the threads take turns
// with the connections that wait for a request without spinning
#define HANDLER_KEEP_ALIVE_YIELD_POLL				(1 << 2)

// what the wait for the next request of a connection that is kept ended with
typedef enum HandlerIdle {

	// the first bytes of its next request arrived
	HANDLER_IDLE_ARRIVED		= 0,
	// the connection was closed: its client left, its time ended or the cerver stops
	HANDLER_IDLE_CLOSED			= 1,
	// another connection waits for a thread: the idle one goes back to the thpool as it is
	HANDLER_IDLE_YIELDED		= 2

} HandlerIdle;

// sets the socket's recv timeout in milliseconds
static void cerver_receive_http_set_timeout (const int sock_fd, const unsigned int timeout) {

	struct timeval tv = { 0, 0 };
	tv.tv_sec = (time_t) (timeout / HANDLER_MILLISECONDS_PER_SECOND);
	tv.tv_usec = (suseconds_t) ((timeout % HANDLER_MILLISECONDS_PER_SECOND) * HANDLER_MICROSECONDS_PER_MILLISECOND);

	(void) setsockopt (sock_fd, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof (struct timeval));

}

static double cerver_receive_monotonic_time (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / (double) HANDLER_NANOSECONDS_PER_SECOND);

}

static void cerver_receive_http_timeouts_init (
	const HttpCerver *http_cerver, HttpConnectionTimeouts *timeouts
) {

	timeouts->idle_timeout = http_cerver->idle_timeout ?
		http_cerver->idle_timeout : HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS;

	timeouts->applied_timeout = 0;
	timeouts->idle = 0;

}

// returns the deadline of the request that applies right now, 0 if there is none
static double cerver_receive_http_deadline_current (
	const HttpReceive *http_receive
) {

	double deadline = http_receive->request_deadline;

	if ((http_receive->headers_deadline > 0) && http_receive_is_receiving_headers (http_receive)) {
		if ((deadline <= 0) || (http_receive->headers_deadline < deadline)) {
			deadline = http_receive->headers_deadline;
		}
	}

	return deadline;

}

// a cerver that is ending waits for the requests in progress, but not for the ones that are not complete
// when its drain expired; returns the most milliseconds that a recv () can wait
static unsigned int cerver_receive_http_drain_timeout (
	const Cerver *cerver, HttpConnectionTimeouts *timeouts
) {

	unsigned int timeout = timeouts->idle_timeout;

	if (cerver_is_stopping (cerver)) {
		if (timeouts->idle <= 0) {
			timeouts->idle = cerver_receive_monotonic_time ()
				+ ((double) timeouts->idle_timeout / (double) HANDLER_MILLISECONDS_PER_SECOND);
		}

		if (timeout > HANDLER_DRAIN_RECEIVE_TIMEOUT) timeout = HANDLER_DRAIN_RECEIVE_TIMEOUT;
	}

	return timeout;

}

// a recv () that waited less than the idle timeout, because the cerver is ending, is done again
static bool cerver_receive_http_is_waiting (
	const HttpConnectionTimeouts *timeouts, HttpReceiveDiagnostics *diagnostics
) {

	const bool waiting = diagnostics->timed_out && (timeouts->idle > cerver_receive_monotonic_time ());

	if (waiting) diagnostics->timed_out = false;

	return waiting;

}

// sets the socket's recv timeout to the time that is left
// returns false if the current deadline, or the drain of the cerver, has expired
static bool cerver_receive_http_deadline_check (
	const CerverReceive *cr, const HttpReceive *http_receive,
	HttpConnectionTimeouts *timeouts
) {

	bool retval = !__atomic_load_n (&cr->cerver->drain_expired, __ATOMIC_ACQUIRE);

	unsigned int timeout = cerver_receive_http_drain_timeout (cr->cerver, timeouts);

	const double deadline = cerver_receive_http_deadline_current (http_receive);
	if (deadline > 0) {
		const double remaining = (deadline - cerver_receive_monotonic_time ()) * (double) HANDLER_MILLISECONDS_PER_SECOND;
		if (remaining <= 0) retval = false;

		// rounded up, so the last recv () ends after the deadline
		else if (remaining < (double) timeout) timeout = (unsigned int) remaining + 1;
	}

	if (retval && (timeout != timeouts->applied_timeout)) {
		cerver_receive_http_set_timeout (cr->socket->sock_fd, timeout);
		timeouts->applied_timeout = timeout;
	}

	return retval;

}

// a recv () error ends the request, for example when the client resets the connection
static void cerver_receive_http_failed (
	const CerverReceive *cr, HttpReceive *http_receive
) {

	const HttpReceiveDiagnostics *diagnostics = &http_receive->diagnostics;

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
		"cerver_receive_http () - recv () failed - fd %d - errno %d (%s) - received %zu - recv #%u",
		cr->socket->sock_fd, diagnostics->last_errno,
		strerror_r (diagnostics->last_errno, error_description, sizeof (error_description)),
		http_receive->received, diagnostics->n_recvs
	);

	http_receive_client_left (http_receive, diagnostics->last_errno);

}

// the request of a connection that is kept ended: it is logged and counted, its data is released
// and the next request of the connection starts; a connection whose next request can not be created is closed
// returns true when the connection takes its next request, false when it was not kept
static bool cerver_receive_http_next (HttpReceive *http_receive) {

	bool next = false;

	if (http_receive->keep_alive) {
		http_access_request (http_receive);

		next = !http_receive_reset (http_receive);

		if (!next) http_receive_close (http_receive, false);
	}

	return next;

}

// handles what the connection received: a request that keeps its connection is followed by the next one,
// that starts with the bytes that arrived behind it (a pipelined request)
static void cerver_receive_http_handle (
	HttpReceive *http_receive, char *buffer, const size_t length
) {

	char *data = buffer;
	size_t remaining = length;

	while (remaining) {
		http_receive->received += remaining;

		http_receive->handler (http_receive, (ssize_t) remaining, data);

		// what the request that ended did not use, read before its receive starts again
		const size_t unparsed = http_receive->unparsed;

		// a handler that read the body of its request by pieces can have received more bytes into the buffer:
		// what is left of them starts where its parser stopped
		if (http_receive->source.refilled) data = http_receive->source.buffer + http_receive->source.position;
		else data += (remaining - unparsed);

		remaining = cerver_receive_http_next (http_receive) ? unparsed : 0;
	}

}

// waits for the socket of an idle connection until its deadline, a part of the time at most
// returns what poll () found: 0 when nothing arrived, a negative value on error
static int cerver_receive_http_idle_poll (
	const int sock_fd, const double deadline, const int part
) {

	const double remaining = (deadline - cerver_receive_monotonic_time ()) * (double) HANDLER_MILLISECONDS_PER_SECOND;

	// rounded up, so the last wait ends after the deadline
	const int timeout = (remaining < (double) part) ? (int) remaining + 1 : part;

	struct pollfd descriptor;
	(void) memset (&descriptor, 0, sizeof (struct pollfd));
	descriptor.fd = sock_fd;
	descriptor.events = POLLIN;

	const int ready = poll (&descriptor, 1, timeout);

	// a signal interrupted the wait, the client is still there
	return ((ready < 0) && (errno == EINTR)) ? 0 : ready;

}

// the client of an idle connection sent the first bytes of its next request, or it left
static bool cerver_receive_http_idle_arrived (Socket *socket) {

	return socket_peek (socket) > 0;

}

// another connection waits in the queue of the pool for a thread: the ones that keep an idle connection are needed
static bool cerver_receive_http_thread_is_needed (const CerverReceive *cr) {

	return thpool_get_queued (cr->cerver->thpool) > 0;

}

// an idle connection can go back to the thpool when another one waits for a thread, also with a full queue:
// if it needed a free place, the threads could all keep their idle connections while nobody else is answered
static bool cerver_receive_http_can_yield (const CerverReceive *cr) {

	return cerver_receive_http_thread_is_needed (cr) && thpool_is_accepting (cr->cerver->thpool);

}

// a thread that is needed only waits a moment for its idle connection
static int cerver_receive_http_idle_part (const CerverReceive *cr) {

	return cerver_receive_http_thread_is_needed (cr) ? HANDLER_KEEP_ALIVE_YIELD_POLL : HANDLER_KEEP_ALIVE_POLL;

}

// the wait of a connection for its next request ends once, also when it moves between threads
static double cerver_receive_http_idle_deadline (CerverReceive *cr, const HttpReceive *http_receive) {

	if (cr->idle_deadline <= 0) {
		cr->idle_deadline = cerver_receive_monotonic_time () + (
			(double) http_receive->http_cerver->keep_alive_timeout / (double) HANDLER_MILLISECONDS_PER_SECOND
		);
	}

	return cr->idle_deadline;

}

// waits for the next request of a connection that is kept, up to the keep alive timeout of its cerver:
// the thread stays with the connection, and it checks every few milliseconds whether the cerver stops
// or whether another connection waits for a thread
// an idle connection is never closed for the one that waits: its client can be sending its next request,
// and a proxy that reuses a connection that was closed answers 502. The idle one goes back to the queue
// of the thpool instead, after one short wait (so the threads never spin), and its thread takes the next one
// a client that left is only closed; one that is still there when its time ends or when the cerver stops
// can be sending its next request, so its end is waited for a moment and the close does not answer it with a reset
static HandlerIdle cerver_receive_http_idle (CerverReceive *cr, HttpReceive *http_receive) {

	const int sock_fd = cr->socket->sock_fd;

	const double deadline = cerver_receive_http_idle_deadline (cr, http_receive);

	int ready = 0;
	bool yield = false;
	while (
		!ready && !yield && !cerver_is_stopping (cr->cerver)
		&& (cerver_receive_monotonic_time () < deadline)
	) {
		// with TLS a request that was decrypted already never makes the fd readable
		ready = socket_pending (cr->socket) ?
			1 : cerver_receive_http_idle_poll (sock_fd, deadline, cerver_receive_http_idle_part (cr));

		yield = !ready && cerver_receive_http_can_yield (cr);
	}

	HandlerIdle idle = HANDLER_IDLE_YIELDED;

	if ((ready > 0) && cerver_receive_http_idle_arrived (cr->socket)) {
		cr->idle_deadline = 0;

		http_receive_request_arrived (http_receive);

		idle = HANDLER_IDLE_ARRIVED;
	}

	else if (ready || !yield) {
		http_receive_close (http_receive, !ready);

		idle = HANDLER_IDLE_CLOSED;
	}

	return idle;

}

// with TLS some bytes can bring no data (a part of a record, a key update), and they can arrive without an end: a read
// that waits for data would never let its thread check the deadlines of the request. The thread waits here for the
// bytes instead, as long as a recv () would, and the ones without data end the read as a signal does: with EINTR
static ssize_t cerver_receive_http_read (
	CerverReceive *cr, const HttpConnectionTimeouts *timeouts, char *buffer, const size_t buffer_size
) {

	ssize_t received = socket_receive (cr->socket, buffer, buffer_size, cr->socket->tls ? MSG_DONTWAIT : 0);

	if (cr->socket->tls && (received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK))) {
		struct pollfd descriptor = { cr->socket->sock_fd, POLLIN, 0 };

		errno = poll (&descriptor, 1, (int) timeouts->applied_timeout) ? EINTR : EAGAIN;
	}

	return received;

}

static inline u8 cerver_receive_http_actual (
	CerverReceive *cr, HttpReceive *http_receive, const HttpConnectionTimeouts *timeouts,
	char *buffer, const size_t buffer_size
) {

	u8 retval = 1;

	HttpReceiveDiagnostics *diagnostics = &http_receive->diagnostics;

	ssize_t rc = cerver_receive_http_read (cr, timeouts, buffer, buffer_size);

	diagnostics->last_rc = rc;
	diagnostics->last_errno = (rc < 0) ? errno : 0;
	diagnostics->n_recvs += 1;

	switch (rc) {
		case -1: {
			if (errno == EAGAIN) {
				#ifdef HANDLER_DEBUG
				cerver_log_debug (
					"cerver_receive_http () - sock fd: %d timed out",
					cr->socket->sock_fd
				);
				#endif

				diagnostics->timed_out = true;
			}

			// a signal interrupted the recv (), the client is still there
			else if (errno == EINTR) {
				retval = 0;
			}

			else {
				cerver_receive_http_failed (cr, http_receive);
			}
		} break;

		case 0: {
			http_receive_client_left (http_receive, 0);

			#ifdef HANDLER_DEBUG
			cerver_log (
				LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
				"cerver_receive_http () - rc == 0 - sock fd: %d",
				cr->socket->sock_fd
			);

			// perror ("Error ");
			#endif
		} break;

		default: {
			#ifdef RECEIVE_DEBUG
			cerver_log (
				LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
				"Cerver %s rc: %ld for sock fd: %d",
			    cr->cerver->info->name, rc, cr->socket->sock_fd
			);
			#endif

			#ifdef HTTP_RECEIVE_DEBUG
			(void) printf ("\n\n");
			for (int i = 0; i < rc; i++) {
				(void) printf ("%c", buffer[i]);
			}

			(void) printf ("\n\n");
			#endif

			// update cerver stats
			cr->socket->packet_buffer_size = rc;

			CERVER_STATS_ADD (cr->cerver->stats->total_n_receives_done, 1);
			CERVER_STATS_ADD (cr->cerver->stats->total_bytes_received, (u64) rc);

			// the handler of a request can read its body by pieces from this buffer, and receive into it
			http_receive->source.buffer = buffer;
			http_receive->source.size = buffer_size;

			const Connection *previous = connection_receiving_start (cr->connection);
			cerver_receive_http_handle (http_receive, buffer, (size_t) rc);
			connection_receiving_end (previous);

			// an upgraded connection is read by its WebSocket from now on
			retval = http_receive->upgraded ? 1 : 0;
		} break;
	}

	return retval;

}

// the receive of the connection: the one of the thread, with its arena and its buffers,
// or one that allocates its own memory when the thread has no context
static HttpReceive *cerver_receive_http_create (
	CerverReceive *cr, HandlerThreadContext **context
) {

	HttpReceive *http_receive = NULL;

	if (*context) {
		const HttpReceiveResources resources = {
			(*context)->arena,
			(*context)->url_buffer, (*context)->field_buffer, (*context)->value_buffer
		};

		if (!http_receive_prepare ((*context)->http_receive, cr, &resources)) {
			http_receive = (*context)->http_receive;
		}
	}

	if (!http_receive) {
		*context = NULL;
		http_receive = http_receive_create (cr);
	}

	return http_receive;

}

// a connection that was kept waits for its next request
// returns how its wait ended, HANDLER_IDLE_ARRIVED for a connection that does not wait
static HandlerIdle cerver_receive_http_wait (CerverReceive *cr, HttpReceive *http_receive) {

	return http_receive_is_between_requests (http_receive) ?
		cerver_receive_http_idle (cr, http_receive) : HANDLER_IDLE_ARRIVED;

}

// receives the data of the connection until its request ends,
// and the requests that follow it in a connection that is kept
// returns true when the connection goes back to the thpool between two requests: it is not ended
static bool cerver_receive_http_requests (
	CerverReceive *cr, HttpReceive *http_receive,
	char *buffer, const size_t buffer_size
) {

	// the socket's timeout is set by the first deadline check,
	// so the thread never waits for data longer than the idle timeout
	HttpConnectionTimeouts timeouts = { 0, 0, 0 };
	cerver_receive_http_timeouts_init (http_receive->http_cerver, &timeouts);

	HandlerIdle idle = HANDLER_IDLE_ARRIVED;

	// a request in progress is completed even if the cerver is being drained
	while (cr->socket->sock_fd > -1) {
		idle = cerver_receive_http_wait (cr, http_receive);
		if (idle != HANDLER_IDLE_ARRIVED) break;

		if (!cerver_receive_http_deadline_check (cr, http_receive, &timeouts)) {
			http_receive->diagnostics.timed_out = true;
			break;
		}

		if (cerver_receive_http_actual (cr, http_receive, &timeouts, buffer, buffer_size)) {
			if (!cerver_receive_http_is_waiting (&timeouts, &http_receive->diagnostics)) break;
		}

		// something was received
		else timeouts.idle = 0;
	}

	// an idle connection or an expired deadline
	if (http_receive->diagnostics.timed_out && (cr->socket->sock_fd > -1)) {
		http_receive_handle_timeout (http_receive, (http_receive->received > 0));
	}

	return idle == HANDLER_IDLE_YIELDED;

}

// the connection of a thread ended: its request is logged and counted before its data is released
// (a connection that ended between two requests has none), and it is dropped or handed to its WebSocket
static void cerver_receive_http_end (CerverReceive *cr, HttpReceive *http_receive) {

	if (!http_receive_is_between_requests (http_receive)) http_access_request (http_receive);

	http_cerver_connection_ended (http_receive->http_cerver, http_receive->n_requests);

	// the connection has ended, or it belongs to its WebSocket now, that runs in its own thread
	if (!http_web_socket_start (cr, http_receive, NULL)) {
		connection_drop (cr->cerver, cr->connection);
	}

}

static void cerver_receive_http_work (void *cerver_receive_ptr);

// an idle connection that waited in the queue of the thpool while the cerver was drained
// with the reject policy or its timeout expired: it has no request to be answered, it is only closed
static void cerver_receive_http_idle_reject (void *cerver_receive_ptr) {

	CerverReceive *cr = (CerverReceive *) cerver_receive_ptr;

	// it ends with the requests that it handled before it went back to the thpool
	http_cerver_connection_ended ((HttpCerver *) cr->cerver->cerver_data, cr->n_requests);

	connection_drop (cr->cerver, cr->connection);

	cerver_receive_delete (cr);

}

// gives an idle connection back to the thpool, where a thread takes it again to wait for its next request;
// its thread does not use it anymore, so this is the last thing that it does with it
// a thpool that stopped before that does not take it: the connection is closed
static void cerver_receive_http_yield (CerverReceive *cr) {

	if (thpool_return_work (
		cr->cerver->thpool,
		cerver_receive_http_work, cerver_receive_http_idle_reject,
		cr
	)) {
		cerver_receive_http_idle_reject (cr);
	}

}

// a connection whose handshake of TLS failed (counted by its reason) is closed without an answer
static void cerver_receive_http_handshake_failed (CerverReceive *cr) {

	http_cerver_connection_ended ((HttpCerver *) cr->cerver->cerver_data, cr->n_requests);

	connection_drop (cr->cerver, cr->connection);

	cerver_receive_delete (cr);

}

// the connection of a client that could not get the memory of its receive is closed
static void cerver_receive_http_unavailable (CerverReceive *cr) {

	cerver_log (
		LOG_TYPE_ERROR, LOG_TYPE_HANDLER,
		"cerver_receive_http () - "
		"Failed to create the receive of the connection with sock fd <%d>!",
		cr->connection->socket->sock_fd
	);

	http_cerver_connection_ended ((HttpCerver *) cr->cerver->cerver_data, cr->n_requests);

	connection_drop (cr->cerver, cr->connection);

	cerver_receive_delete (cr);

}

// a connection of a cerver that serves HTTP/2 speaks it when its handshake of TLS chose it in its ALPN,
// and without TLS when its first bytes are the preface of HTTP/2; only before its first request:
// a connection that came back from the thpool already speaks HTTP/1.1
static bool cerver_receive_http_is_http2 (const CerverReceive *cr) {

	const HttpCerver *http_cerver = (const HttpCerver *) cr->cerver->cerver_data;

	bool http2 = false;

	if (http_cerver->http2 && !cr->n_requests) {
		const unsigned int timeout = http_cerver->headers_timeout ?
			http_cerver->headers_timeout : HTTP_CERVER_DEFAULT_HEADERS_TIMEOUT_MILLISECONDS;

		http2 = cr->socket->tls ?
			tls_connection_alpn_is (cr->socket->tls, HTTP2_ALPN_PROTOCOL) :
			http2_preface_peek (cr->socket->sock_fd, timeout);
	}

	return http2;

}

// a cerver closes the connection after its request, so one request is expected:
// the socket is read until the request ends, then the request is logged and counted,
// and the connection is dropped or handed to its WebSocket
// a connection that is kept handles more requests, and it can come back here after it waited in the thpool
static void *cerver_receive_http (void *cerver_receive_ptr) {

	CerverReceive *cr = (CerverReceive *) cerver_receive_ptr;

	// the handshake of TLS runs once, in the first thread that takes the connection
	CerverTls *tls = cerver_connection_tls (cr->cerver, cr->connection);
	if (tls && !cerver_tls_accept (tls, cr->socket)) {
		cerver_receive_http_handshake_failed (cr);
		return NULL;
	}

	// a connection of HTTP/2 is read by a thread of its own from now on, that owns it
	if (cerver_receive_http_is_http2 (cr)) {
		if (!http2_connection_start (cr)) cerver_receive_http_unavailable (cr);
		return NULL;
	}

	// the receive and the data of its request use the memory of the thread, if it is available
	HandlerThreadContext *context = handler_context_get (cr->cerver->receive_buffer_size);
	HttpReceive *http_receive = cerver_receive_http_create (cr, &context);
	if (!http_receive) {
		cerver_receive_http_unavailable (cr);
		return NULL;
	}

	// the requests that the connection handled with another thread
	http_receive->n_requests = cr->n_requests;

	#ifdef HANDLER_DEBUG
	const i32 sock_fd = cr->socket->sock_fd;
	#endif

	// check that the fd still belongs to the accepted connection
	// before reading from it (another thread may have closed it)
	#ifdef HANDLER_DEBUG
	struct sockaddr_storage peer_address = CERVER_ZERO_INITIALIZER;
	socklen_t peer_address_length = sizeof (struct sockaddr_storage);
	if (getpeername (sock_fd, (struct sockaddr *) &peer_address, &peer_address_length)) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
			"cerver_receive_http () - fd %d - %s:%u - getpeername () failed - errno %d",
			sock_fd, cr->connection->ip, (unsigned int) cr->connection->port, errno
		);
	}

	else {
		in_port_t peer_port = sock_ip_port ((const struct sockaddr *) &peer_address);
		if (peer_port != cr->connection->port) {
			cerver_log_with_date (
				LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
				"cerver_receive_http () - fd %d - %s - expected port %u - found port %u",
				sock_fd, cr->connection->ip,
				(unsigned int) cr->connection->port, (unsigned int) peer_port
			);
		}
	}
	#endif

	bool yielded = false;

	const size_t buffer_size = cr->cerver->receive_buffer_size;
	char *buffer = context ? context->buffer : (char *) calloc (buffer_size, sizeof (char));
	if (buffer) {
		yielded = cerver_receive_http_requests (cr, http_receive, buffer, buffer_size);

		if (!context) free (buffer);
	}

	else {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_HANDLER,
			"cerver_receive_http () - "
			"Failed to allocate packet buffer for connection with sock fd <%d>!",
			cr->connection->socket->sock_fd
		);
	}

	#ifdef HANDLER_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
		"cerver_receive_http () - "
		"loop has ended - dropping sock fd <%d> connection...",
		sock_fd
	);
	#endif

	// a connection that goes back to the thpool keeps its requests for the thread that takes it
	if (yielded) cr->n_requests = http_receive->n_requests;
	else cerver_receive_http_end (cr, http_receive);

	#if defined (HANDLER_DEBUG) && defined (HTTP_DEBUG)
	cerver_log_debug (
		"cerver_receive_http () ended in %f seconds",
		timer_get_current_time () - http_receive->start_time
	);
	#endif

	http_receive_delete (http_receive);

	// the request data is released all at once
	if (context) arena_reset (context->arena);

	if (yielded) cerver_receive_http_yield (cr);
	else cerver_receive_delete (cr);

	return NULL;

}

static void cerver_receive_http_work (void *cerver_receive_ptr) {

	(void) cerver_receive_http (cerver_receive_ptr);

}

#pragma region context

static pthread_key_t handler_context_key;
static pthread_once_t handler_context_once = PTHREAD_ONCE_INIT;
static bool handler_context_available = false;

static void handler_context_delete (void *context_ptr) {

	if (context_ptr) {
		HandlerThreadContext *context = (HandlerThreadContext *) context_ptr;

		arena_delete (context->arena);

		free (context->buffer);

		str_delete (context->url_buffer);
		str_delete (context->field_buffer);
		str_delete (context->value_buffer);

		free (context->http_receive);

		free (context);
	}

}

static void handler_context_key_create (void) {

	handler_context_available = !pthread_key_create (&handler_context_key, handler_context_delete);

}

static HandlerThreadContext *handler_context_create (void) {

	HandlerThreadContext *context = (HandlerThreadContext *) calloc (1, sizeof (HandlerThreadContext));
	if (context) {
		context->arena = arena_create (ARENA_DEFAULT_CHUNK_SIZE);

		context->url_buffer = str_new (NULL);
		context->field_buffer = str_new (NULL);
		context->value_buffer = str_new (NULL);

		context->http_receive = (HttpReceive *) calloc (1, sizeof (HttpReceive));

		if (
			!context->arena
			|| !context->url_buffer || !context->field_buffer || !context->value_buffer
			|| !context->http_receive
			|| pthread_setspecific (handler_context_key, context)
		) {
			handler_context_delete (context);
			context = NULL;
		}
	}

	return context;

}

// the receive buffer grows to the biggest buffer size that the thread has used
static bool handler_context_buffer_reserve (
	HandlerThreadContext *context, const size_t buffer_size
) {

	if (context->buffer_size < buffer_size) {
		char *buffer = (char *) realloc (context->buffer, buffer_size);
		if (buffer) {
			context->buffer = buffer;
			context->buffer_size = buffer_size;
		}
	}

	return (context->buffer_size >= buffer_size);

}

// returns the context of the current thread, it is created the first time
// and it is released when the thread exits
// returns NULL if it can not be used, then every request allocates its own memory
HandlerThreadContext *handler_context_get (const size_t buffer_size) {

	(void) pthread_once (&handler_context_once, handler_context_key_create);

	HandlerThreadContext *context = NULL;
	if (handler_context_available) {
		context = (HandlerThreadContext *) pthread_getspecific (handler_context_key);
		if (!context) context = handler_context_create ();

		if (context && !handler_context_buffer_reserve (context, buffer_size)) context = NULL;
	}

	return context;

}

#pragma endregion

// answers 503 to a web connection that the cerver can not handle,
// the data that the client already sent is read before the close,
// otherwise the close answers with a RST that can destroy the response
// with TLS the connection is closed without its handshake: a full cerver never spends one on it
static void cerver_reject_web_connection (
	Cerver *cerver, Connection *connection
) {

	const int sock_fd = connection->socket->sock_fd;

	CERVER_STATS_ADD (cerver->stats->total_rejected_connections, 1);

	CerverTls *tls = cerver_connection_tls (cerver, connection);
	if (tls) {
		cerver_tls_reject (tls);
	}

	else if (sock_fd > -1) {
		(void) http_response_send_service_unavailable (sock_fd);

		(void) shutdown (sock_fd, SHUT_WR);
		(void) http_receive_drain_available (sock_fd);
	}

	connection_drop (cerver, connection);

}

// a web connection that waited in the thpool queue
// while the cerver was drained with the reject policy or its timeout expired
static void cerver_receive_http_reject (void *cerver_receive_ptr) {

	CerverReceive *cr = (CerverReceive *) cerver_receive_ptr;

	cerver_reject_web_connection (cr->cerver, cr->connection);

	cerver_receive_delete (cr);

}

#pragma endregion

#pragma region accept

// every connection owns its socket, they are never reused,
// so a thread that keeps an old socket can never use the fd of a new connection
static Connection *cerver_connection_create (
	Cerver *cerver, const u32 listener_id,
	const i32 new_fd, const struct sockaddr_storage *client_address
) {

	Connection *connection = connection_create (
		new_fd, client_address, cerver->protocol
	);

	connection_set_send_timeout (connection, cerver->send_timeout);

	if (connection) {
		connection->listener = listener_id;
		connection->socket->accepted = true;

		// before any other thread or method of the application can get it
		connection->received = (cerver->handler_type != CERVER_HANDLER_TYPE_NONE);
	}

	return connection;

}

// if the cerver requires auth, we put the connection on hold
static u8 cerver_register_new_connection_auth_required (
	Cerver *cerver, Connection *connection
) {

	u8 retval = 1;

	// the on hold poll owns the connection as soon as it is registered,
	// it can drop it at any time, so it is prepared before
	connection_set_active (connection, true);

	cerver_info_send_info_packet (cerver, NULL, connection);

	cerver_event_trigger (
		CERVER_EVENT_ON_HOLD_CONNECTED,
		cerver,
		NULL, connection
	);

	if (!on_hold_connection (cerver, connection)) {
		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
			"Connection is on hold on cerver %s!",
			cerver->info->name
		);
		#endif

		CERVER_STATS_ADD (cerver->stats->total_on_hold_connections, 1);

		retval = 0;
	}

	else {
		cerver_log_error (
			"Failed to put connection on hold in cerver %s",
			cerver->info->name
		);
	}

	return retval;

}

#ifdef HANDLER_DEBUG
// takes the sock fd and not the connection, a worker can delete it as soon as it is queued
static void cerver_register_new_connection_log_queued (
	const Cerver *cerver, const i32 sock_fd
) {

	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_HANDLER,
		"Cerver %s queued sock fd <%d> connection - %u working - %u queued",
		cerver->info->name, sock_fd,
		thpool_get_num_threads_working (cerver->thpool),
		thpool_get_queued (cerver->thpool)
	);

}
#endif

// the connection is queued in the thpool,
// when the queue is full (the reject policy, or the space was taken
// after cerver_accept_wait_space ()), the connection is answered with 503
// web cervers always need a thpool
static u8 cerver_register_new_connection_normal_web (
	Cerver *cerver, Connection *connection
) {

	u8 retval = 1;

	CerverReceive *cr = cerver_receive_create_full (
		RECEIVE_TYPE_NORMAL,
		cerver,
		NULL, connection
	);

	if (cr) {
		#ifdef HANDLER_DEBUG
		const i32 sock_fd = connection->socket->sock_fd;
		#endif

		if (!thpool_add_work_with_reject (
			cerver->thpool,
			cerver_receive_http_work, cerver_receive_http_reject,
			cr
		)) {
			#ifdef HANDLER_DEBUG
			cerver_register_new_connection_log_queued (cerver, sock_fd);
			#endif
		}

		else {
			cerver_receive_delete (cr);
			cerver_reject_web_connection (cerver, connection);
		}

		// the connection was handled either way
		retval = 0;
	}

	return retval;

}

static u8 cerver_register_new_connection_normal_default_create_detachable (
	CerverReceive *cr
) {

	u8 retval = 1;

	#ifdef HANDLER_DEBUG
	// the thread can delete the connection as soon as it starts
	const i32 sock_fd = cr->connection->socket->sock_fd;
	#endif

	// counted in the cerver, so its drain waits for the thread
	if (!thread_group_create (
		&cr->cerver->connection_threads,
		cerver_receive_threads,
		cr
	)) {
		#ifdef HANDLER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_HANDLER,
			"Created detachable thread for sock fd <%d> connection",
			sock_fd
		);
		#endif

		retval = 0;     // success
	}

	else {
		cerver_log_error (
			"cerver_register_new_connection_normal_default () - "
			"Failed to create detachable thread for sock fd <%d> connection!",
			cr->connection->socket->sock_fd
		);

		cerver_receive_delete (cr);
	}

	return retval;

}

// a client connection is queued in the thpool,
// when the queue is full, the connection is removed from its client
static u8 cerver_register_new_connection_normal_default_thpool (
	Cerver *cerver, CerverReceive *cr
) {

	#ifdef HANDLER_DEBUG
	const i32 sock_fd = cr->connection->socket->sock_fd;
	#endif

	if (!thpool_add_work_with_reject (
		cerver->thpool,
		cerver_receive_threads_work, cerver_receive_threads_reject,
		cr
	)) {
		#ifdef HANDLER_DEBUG
		cerver_register_new_connection_log_queued (cerver, sock_fd);
		#endif
	}

	else {
		cerver_log_warning (
			"Cerver %s thpool is full - rejected sock fd <%d> connection",
			cerver->info->name, cr->connection->socket->sock_fd
		);

		cerver_receive_threads_reject (cr);
	}

	// the connection was handled either way
	return 0;

}

static u8 cerver_register_new_connection_normal_default_select_handler_threads (
	Cerver *cerver, Client *client, Connection *connection
) {

	u8 retval = 1;

	CerverReceive *cr = cerver_receive_create_full (
		RECEIVE_TYPE_NORMAL,
		cerver,
		client, connection
	);

	if (cr) {
		// create a new detachable thread directly
		if (cerver->handle_detachable_threads || !cerver->thpool) {
			retval = cerver_register_new_connection_normal_default_create_detachable (cr);
		}

		else {
			retval = cerver_register_new_connection_normal_default_thpool (cerver, cr);
		}
	}

	return retval;

}

// a new connection that no handler could take is taken out of the cerver with its new client,
// the client is unregistered while it still has the connection, so its sock fd leaves the maps,
// and the connection is left for its caller to drop
void cerver_new_connection_release (
	Cerver *cerver, Client *client, Connection *connection
) {

	cerver_log_error (
		"Cerver %s failed to start the handler of the connection with sock fd <%d>",
		cerver->info->name, connection->socket->sock_fd
	);

	// the actions of its events do not delete it again
	(void) pthread_mutex_lock (client->connections->mutex);
	(void) client_take_end (client);
	(void) pthread_mutex_unlock (client->connections->mutex);

	// the action of an event could join its client to a lobby
	game_connection_end (cerver, client, connection);

	(void) client_unregister_from_cerver (cerver, client);
	(void) client_connection_remove_owned (client, connection);
	client_delete (client);

}

// select how client connection will be handled based on cerver's handler type
u8 cerver_register_new_connection_normal_default_select_handler (
	Cerver *cerver, Client *client, Connection *connection
) {

	u8 retval = 1;

	switch (cerver->handler_type) {
		case CERVER_HANDLER_TYPE_NONE: break;

		// the connection has its place since it was registered, now the poll starts to receive from it
		case CERVER_HANDLER_TYPE_POLL: {
			retval = cerver_handler_register_connection (cerver, client, connection);
		} break;

		// handle connection in dedicated thread
		case CERVER_HANDLER_TYPE_THREADS: {
			retval = cerver_register_new_connection_normal_default_select_handler_threads (
				cerver, client, connection
			);
		} break;

		default: break;
	}

	return retval;

}

// the event runs before the handler owns the connection, the thread that receives can delete it as soon as it starts
static u8 cerver_register_new_connection_normal_default_start (
	Cerver *cerver, Client *client, Connection *connection
) {

	u8 retval = 0;

	Socket *socket = socket_reference (connection->socket);
	const i32 sock_fd = socket->sock_fd;

	ClientStart start;
	client_start_begin (&start, cerver, client, connection);

	cerver_event_trigger (CERVER_EVENT_CLIENT_CONNECTED, cerver, client, connection);

	const bool has = client_start_end (&start, connection, sock_fd);

	// the action can end a connection that no handler receives from yet, its socket is only shut down
	const bool open = has && (socket->sock_fd > -1) && !__atomic_load_n (&connection->shut_down, __ATOMIC_ACQUIRE);

	if (open) {
		// a connection that no handler took is dropped by the caller, without its client
		retval = cerver_register_new_connection_normal_default_select_handler (cerver, client, connection);
		if (retval) cerver_new_connection_release (cerver, client, connection);
	}

	// the action of the event ended the connection, or dropped its client
	else if (has) client_remove_closed_connection (cerver, client, connection, socket, sock_fd, false);

	socket_delete (socket);

	return retval;

}

static u8 cerver_register_new_connection_normal_default (
	Cerver *cerver, Connection *connection
) {

	u8 retval = 1;

	Client *client = client_create ();
	if (client) {
		(void) connection_register_to_client (client, connection);

		// with TLS it runs in a thread of its handshakes, that is not the one of the poll
		if (!client_register_to_cerver_reserved (cerver, client)) {
			connection_set_active (connection, true);

			(void) cerver_info_send_info_packet (cerver, client, connection);

			retval = cerver_register_new_connection_normal_default_start (cerver, client, connection);
		}

		// the poll is full or it failed, the caller drops the connection
		else {
			(void) client_connection_remove_owned (client, connection);
			client_delete (client);
		}
	}

	else {
		cerver_log_error (
			"cerver_register_new_connection_normal_default () - "
			"Failed to create new client for new connection with sock fd <%d>!",
			connection->socket->sock_fd
		);
	}

	return retval;

}

static u8 cerver_register_new_connection_normal (
	Cerver *cerver, Connection *connection
) {

	u8 retval = 1;

	switch (cerver->type) {
		case CERVER_TYPE_WEB: {
			retval = cerver_register_new_connection_normal_web (
				cerver, connection
			);
		} break;

		default: {
			retval = cerver_register_new_connection_normal_default (
				cerver, connection
			);
		} break;
	}

	return retval;

}

static inline u8 cerver_register_new_connection_select (
	Cerver *cerver, Connection *connection
) {

	return cerver->auth_required ?
		cerver_register_new_connection_auth_required (cerver, connection) :
		cerver_register_new_connection_normal (cerver, connection);

}

void cerver_register_new_connection_ready (Cerver *cerver, Connection *connection) {

	if (!cerver_register_new_connection_select (cerver, connection)) {
		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_SUCCESS, LOG_TYPE_CERVER,
			"New connection to cerver %s!", cerver->info->name
		);
		#endif
	}

	// internal server error - failed to handle the new connection
	else {
		cerver_log_error (
			"cerver_register_new_connection () "
			"- internal error - dropping sock fd <%d> connection...",
			connection->socket->sock_fd
		);

		connection_drop (cerver, connection);
	}

}

// a connection with TLS of a cerver that is not a web one is registered after its handshake, in the pool of its TLS,
// so its info packet is the first thing that goes encrypted; a web one runs it in the thread that receives
static void cerver_register_new_connection_dispatch (Cerver *cerver, Connection *connection) {

	CerverTls *tls = (cerver->type != CERVER_TYPE_WEB) ? cerver_connection_tls (cerver, connection) : NULL;
	if (tls) {
		if (cerver_tls_dispatch (cerver, tls, connection)) connection_drop (cerver, connection);
	}

	else {
		cerver_register_new_connection_ready (cerver, connection);
	}

}

static void cerver_register_new_connection (
	Cerver *cerver, const u32 listener_id,
	const i32 new_fd, const struct sockaddr_storage *client_address
) {

	Connection *connection = cerver_connection_create (
		cerver, listener_id, new_fd, client_address
	);

	if (connection) {
		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CLIENT,
			"New connection from IP address: %s -- Port: %d",
			connection->ip, connection->port
		);
		#endif

		// before the dispatch, the worker may delete the connection right after it
		#ifdef HANDLER_DEBUG
		cerver_log_with_date (
			LOG_TYPE_DEBUG, LOG_TYPE_HANDLER,
			"cerver_register_new_connection () - accepted fd %d - %s:%u",
			new_fd, connection->ip, (unsigned int) connection->port
		);
		#endif

		connection_set_active (connection, true);

		cerver_register_new_connection_dispatch (cerver, connection);
	}

	else {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_CLIENT,
			"cerver_register_new_connection () - failed to create a new connection for fd %d!",
			new_fd
		);

		(void) close (new_fd);
	}

}

// the connections that the thpool handles
// wait for space when the overload policy is CERVER_OVERLOAD_POLICY_WAIT
static bool cerver_accept_uses_thpool (const Cerver *cerver) {

	bool retval = false;

	if (cerver->thpool) {
		retval = (cerver->type == CERVER_TYPE_WEB) || (
			(cerver->handler_type == CERVER_HANDLER_TYPE_THREADS)
			&& !cerver->handle_detachable_threads
			&& !cerver->auth_required
		);
	}

	return retval;

}

// sleeps for the interval, returns false if a signal interrupted it
static bool cerver_accept_sleep (const long nanoseconds) {

	struct timespec interval = { 0, nanoseconds };

	return !(nanosleep (&interval, NULL) && (errno == EINTR));

}

// with CERVER_OVERLOAD_POLICY_WAIT, new connections are not accepted
// until the thpool has space for them, so they wait in the listen backlog
// the thpool wakes up the wait as soon as a job is taken,
// and a signal that interrupts it stops the cerver, like an interrupted accept ()
static void cerver_accept_wait_space (Cerver *cerver) {

	if (
		(cerver->overload_policy == CERVER_OVERLOAD_POLICY_WAIT)
		&& cerver_accept_uses_thpool (cerver)
	) {
		__atomic_store_n (&cerver->accept_thread_space, true, __ATOMIC_SEQ_CST);

		int result = 1;
		while (cerver_is_running (cerver) && result) {
			result = thpool_wait_space (cerver->thpool, CERVER_OVERLOAD_WAIT_TIMEOUT);

			// with a stop delay the signal does not stop the cerver yet: it is leaving
			if ((result == -1) && (errno == EINTR) && !cerver_stop_delay_interrupted (cerver)) {
				cerver_log_warning (
					"Cerver %s was interrupted by a signal - stopping...",
					cerver->info->name
				);

				cerver_stop_request (cerver);
			}
		}

		__atomic_store_n (&cerver->accept_thread_space, false, __ATOMIC_SEQ_CST);
	}

}

static pthread_mutex_t handler_reserve_fd_mutex = PTHREAD_MUTEX_INITIALIZER;
static int handler_reserve_fd = -1;

// keeps a fd open, so a connection can still be accepted and closed
// when the process runs out of fds, instead of leaving it in the backlog
void cerver_accept_reserve_fd_open (void) {

	(void) pthread_mutex_lock (&handler_reserve_fd_mutex);

	if (handler_reserve_fd < 0) {
		handler_reserve_fd = open (HANDLER_RESERVE_FD_PATH, O_RDONLY | O_CLOEXEC);
	}

	(void) pthread_mutex_unlock (&handler_reserve_fd_mutex);

}

// the pending connection of a listening socket is accepted with the reserve fd and closed
// returns true when a connection waited: a process without fds gets EMFILE from accept () also when none does
static bool cerver_accept_reserve_fd_use (const int listen_fd) {

	bool rejected = false;

	(void) pthread_mutex_lock (&handler_reserve_fd_mutex);

	if (handler_reserve_fd > -1) {
		(void) close (handler_reserve_fd);
		handler_reserve_fd = -1;

		int fd = accept (listen_fd, NULL, NULL);
		if (fd > -1) {
			(void) close (fd);
			rejected = true;
		}
	}

	(void) pthread_mutex_unlock (&handler_reserve_fd_mutex);

	return rejected;

}

bool cerver_accept_reserve_fd_reject (const int listen_fd) {

	const bool rejected = cerver_accept_reserve_fd_use (listen_fd);

	cerver_accept_reserve_fd_open ();

	return rejected;

}

// without fds, the pending connection is accepted with the reserve fd and closed,
// then the cerver waits a bit, otherwise the listening socket is always readable
// and accept () fails in a busy loop
static void cerver_accept_out_of_fds (
	Cerver *cerver, const i32 sock, const int error
) {

	(void) cerver_accept_reserve_fd_use (sock);

	CERVER_STATS_ADD (cerver->stats->total_rejected_connections, 1);

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_ERROR, LOG_TYPE_CERVER,
		"cerver_accept () - cerver %s is out of fds - errno %d (%s) - rejected a connection",
		cerver->info->name, error,
		strerror_r (error, error_description, sizeof (error_description))
	);

	(void) cerver_accept_sleep (HANDLER_ACCEPT_BACKOFF);

	cerver_accept_reserve_fd_open ();

}

static void cerver_accept_failed_unknown (Cerver *cerver, const int error) {

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_ERROR, LOG_TYPE_CERVER,
		"cerver_accept () - accept () failed in cerver %s - errno %d (%s)",
		cerver->info->name, error,
		strerror_r (error, error_description, sizeof (error_description))
	);

	(void) cerver_accept_sleep (HANDLER_ACCEPT_BACKOFF);

}

static void cerver_accept_failed (
	Cerver *cerver, const i32 sock, const int error
) {

	switch (error) {
		// a signal stops the cerver,
		// so its handler can run when cerver_start () returns
		// with a stop delay it does not stop it yet: the cerver still accepts while it leaves
		case EINTR: {
			if (!cerver_stop_delay_interrupted (cerver)) {
				cerver_log_warning (
					"Cerver %s accept () was interrupted by a signal - stopping...",
					cerver->info->name
				);

				cerver_stop_request (cerver);
			}
		} break;

		// the listening sockets are non blocking in CERVER_HANDLER_TYPE_POLL and with more than one
		case EAGAIN:
		#if EAGAIN != EWOULDBLOCK
		case EWOULDBLOCK:
		#endif
			break;

		// the client went away before its connection was accepted
		case ECONNABORTED:
		case EPROTO:
			break;

		case EMFILE:
		case ENFILE:
		case ENOBUFS:
		case ENOMEM:
			cerver_accept_out_of_fds (cerver, sock, error);
			break;

		default: {
			// the listening socket was shutdown by cerver_stop_request ()
			if (cerver_is_running (cerver)) {
				cerver_accept_failed_unknown (cerver, error);
			}
		} break;
	}

}

// every accepted connection is blocking, it has a send timeout
// and its fd is not inherited by child processes
static void cerver_accept_configure_fd (const Cerver *cerver, const i32 new_fd) {

	(void) sock_set_blocking (new_fd, true);

	(void) fcntl (new_fd, F_SETFD, FD_CLOEXEC);

	if (cerver->send_timeout) {
		(void) sock_set_send_timeout (new_fd, (time_t) cerver->send_timeout);
	}

}

// accepts the next connection of a listener
// returns 0 when it got one, the error of accept () when it did not
static int cerver_accept_next (
	Cerver *cerver, const i32 sock, const u32 listener_id
) {

	int error = 0;

	struct sockaddr_storage client_address;
	(void) memset (&client_address, 0, sizeof (struct sockaddr_storage));
	socklen_t socklen = sizeof (struct sockaddr_storage);

	// accept the new connection
	i32 new_fd = accept (sock, (struct sockaddr *) &client_address, &socklen);
	if (new_fd > -1) {
		#ifdef HANDLER_DEBUG
		cerver_log_debug ("Accepted fd: %d", new_fd);
		#endif

		cerver_listener_accepted_add (cerver, listener_id);

		cerver_accept_configure_fd (cerver, new_fd);

		cerver_register_new_connection (cerver, listener_id, new_fd, &client_address);
	}

	else {
		error = errno;

		cerver_accept_failed (cerver, sock, error);
	}

	return error;

}

// accepts a new connection from one of the listeners of the cerver
// returns the result of cerver_accept_next (), 0 when the cerver stopped
static int cerver_accept (
	Cerver *cerver, const i32 sock, const u32 listener_id
) {

	cerver_accept_wait_space (cerver);

	return cerver_is_running (cerver) ? cerver_accept_next (cerver, sock, listener_id) : 0;

}

static bool cerver_accept_is_empty (const int error) {

	return (error == EAGAIN) || (error == EWOULDBLOCK);

}

// another connection can wait behind one that was accepted, that went away or that was rejected without fds
static bool cerver_accept_has_more (const int error) {

	return !error || (error == ECONNABORTED) || (error == EPROTO)
		|| (error == EMFILE) || (error == ENFILE);

}

#pragma endregion

#pragma region register

// select how a connection will be handled
// based on cerver's handler type
// returns 0 on success, 1 on error
u8 cerver_handler_register_connection (
	Cerver *cerver, Client *client, Connection *connection
) {

	u8 retval = 1;

	if (cerver && connection) {
		switch (cerver->handler_type) {
			case CERVER_HANDLER_TYPE_NONE: break;

			// handle connection using the cerver's poll
			case CERVER_HANDLER_TYPE_POLL: {
				retval = (cerver->type == CERVER_TYPE_GAME) ?
					lobby_connection_added (cerver, client, connection) :
					cerver_poll_register_connection (cerver, connection);
			} break;

			// handle connection in dedicated thread
			case CERVER_HANDLER_TYPE_THREADS: {
				if (cerver->type == CERVER_TYPE_GAME) (void) lobby_connection_added (cerver, client, connection);

				retval = cerver_register_new_connection_normal_default_select_handler_threads (
					cerver, client, connection
				);
			} break;

			default: break;
		}
	}

	return retval;

}

#pragma endregion

#pragma region poll

// the address with its zone and the port where the cerver accepts connections
static void cerver_log_ready_listener (
	const Cerver *cerver, const u32 listener_id
) {

	char ip[NETWORK_ADDRESS_STRING_SIZE] = { 0 };
	(void) sock_ip_to_string_actual (
		(const struct sockaddr *) cerver_listener_get_address (cerver, listener_id), ip
	);

	cerver_log (
		LOG_TYPE_SUCCESS, LOG_TYPE_CERVER,
		"Cerver %s is ready in %s port %d!",
		cerver->info->name, ip, cerver_listener_get_port (cerver, listener_id)
	);

}

static void cerver_log_ready (const Cerver *cerver) {

	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		cerver_log_ready_listener (cerver, id);
	}

}

// reallocs main cerver poll fds
// returns 0 on success, 1 on error
u8 cerver_realloc_main_poll_fds (Cerver *cerver) {

	u8 retval = 1;

	if (cerver) {
		const u32 current_max = cerver->max_n_fds;
		const u32 new_max = current_max * HANDLER_POLL_FDS_GROWTH_FACTOR;

		// the current array is kept if the realloc fails
		struct pollfd *fds = (struct pollfd *) realloc (
			cerver->fds, new_max * sizeof (struct pollfd)
		);

		if (fds) {
			for (u32 i = current_max; i < new_max; i++) {
				fds[i].fd = -1;
				fds[i].events = 0;
				fds[i].revents = 0;
			}

			cerver->fds = fds;
			cerver->max_n_fds = new_max;

			retval = 0;
		}
	}

	return retval;

}

// get a free index in the main cerver poll array
i32 cerver_poll_get_free_idx (Cerver *cerver) {

	if (cerver) {
		for (u32 i = 0; i < cerver->max_n_fds; i++)
			if (cerver->fds[i].fd == -1) return i;
	}

	return -1;

}

// get the idx of the connection sock fd in the cerver poll fds
i32 cerver_poll_get_idx_with_sock_fd (Cerver *cerver, i32 sock_fd) {

	if (cerver) {
		for (u32 i = 0; i < cerver->max_n_fds; i++)
			if (cerver->fds[i].fd == sock_fd) return i;
	}

	return -1;

}

// the smallest fd is 0, and its reserved slot can not have the -1 of a free one
#define CERVER_POLL_RESERVED_OFFSET					2

// a slot that is reserved has the fd as a negative that poll () ignores, and that is not the -1 of a free one
static inline i32 cerver_poll_reserved_fd (const i32 sock_fd) {

	return -sock_fd - CERVER_POLL_RESERVED_OFFSET;

}

// the slot of the sock fd, also when it is only reserved, -1 without one
static i32 cerver_poll_get_slot (Cerver *cerver, const i32 sock_fd) {

	i32 idx = -1;

	// only a cerver that polls its connections has the fds, and a closed socket has the fd of the free slots
	if (cerver->fds && (sock_fd > -1)) {
		idx = cerver_poll_get_idx_with_sock_fd (cerver, sock_fd);
		if (idx < 0) idx = cerver_poll_get_idx_with_sock_fd (cerver, cerver_poll_reserved_fd (sock_fd));
	}

	return idx;

}

void cerver_poll_fd_start (struct pollfd *fd, Socket *socket) {

	fd->fd = socket->sock_fd;
	fd->events = POLLIN;
	fd->revents = socket_pending (socket) ? POLLIN : 0;

}

int cerver_poll_fds_take_marks (struct pollfd *fds, const u32 count) {

	int marks = 0;

	for (u32 idx = 0; idx < count; idx++) {
		if (fds[idx].revents) {
			fds[idx].revents = 0;
			marks += 1;
		}
	}

	return marks;

}

static bool cerver_poll_slot_is_reserved (const Cerver *cerver, const i32 idx) {

	return (idx > -1) && (cerver->fds[idx].fd < 0);

}

static u8 cerver_poll_register_fd (Cerver *cerver, const i32 fd) {

	u8 retval = 1;

	i32 idx = cerver_poll_get_free_idx (cerver);
	if (idx > -1) {
		cerver->fds[idx].fd = fd;
		cerver->fds[idx].events = POLLIN;
		cerver->fds[idx].revents = 0;
		cerver->current_n_fds++;

		CERVER_STATS_ADD (cerver->stats->current_active_client_connections, 1);

		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
			"Added sock fd <%d> to cerver %s MAIN poll, idx: %i",
			fd, cerver->info->name, idx
		);
		#endif

		#ifdef CERVER_STATS
		cerver_log (
			LOG_TYPE_CERVER, LOG_TYPE_NONE,
			"Cerver %s current active connections: %lu",
			cerver->info->name,
			cerver->stats->current_active_client_connections
		);
		#endif

		retval = 0;
	}

	return retval;

}

// a connection beyond the max of cerver_set_poll_fds () is rejected,
// called with the poll lock
static bool cerver_poll_reached_max (Cerver *cerver) {

	bool reached = false;

	if (
		cerver->poll_max_connections
		&& (CERVER_STATS_GET (cerver->stats->current_active_client_connections) >= cerver->poll_max_connections)
	) {
		CERVER_STATS_ADD (cerver->stats->total_rejected_connections, 1);

		cerver_log_warning (
			"Cerver %s main poll has its max of %u connections - rejected a connection",
			cerver->info->name, cerver->poll_max_connections
		);

		reached = true;
	}

	return reached;

}

// takes a new slot for the fd, called with the poll lock
// a new connection is limited by the max of the poll
static u8 cerver_poll_add (Cerver *cerver, const i32 fd, const bool limited) {

	u8 retval = 1;

	if (!limited || !cerver_poll_reached_max (cerver)) {
		retval = cerver_poll_register_fd (cerver, fd);

		if (retval) {
			#ifdef CERVER_DEBUG
			cerver_log (
				LOG_TYPE_WARNING, LOG_TYPE_NONE,
				"Cerver %s main poll is full -- we need to realloc...",
				cerver->info->name
			);
			#endif

			if (cerver_realloc_main_poll_fds (cerver)) {
				cerver_log (
					LOG_TYPE_ERROR, LOG_TYPE_NONE,
					"Failed to realloc cerver %s main poll fds!",
					cerver->info->name
				);
			}

			// try again to register the connection
			else retval = cerver_poll_register_fd (cerver, fd);
		}
	}

	return retval;

}

// a connection that has a reserved slot starts to be polled in it
// returns 0 on success, 1 on error
static u8 cerver_poll_add_connection (
	Cerver *cerver, Connection *connection, const bool limited
) {

	u8 retval = 1;

	if (cerver && connection) {
		const i32 sock_fd = connection->socket->sock_fd;

		(void) pthread_mutex_lock (cerver->poll_lock);

		retval = cerver_poll_slot_is_reserved (cerver, cerver_poll_get_slot (cerver, sock_fd)) ?
			0 : cerver_poll_add (cerver, sock_fd, limited);

		const i32 idx = retval ? -1 : cerver_poll_get_slot (cerver, sock_fd);
		if (idx > -1) cerver_poll_fd_start (&cerver->fds[idx], connection->socket);

		(void) pthread_mutex_unlock (cerver->poll_lock);
	}

	return retval;

}

// regsiters a client connection to the cerver's mains poll structure
// and maps the sock fd to the client
// returns 0 on success, 1 on error
u8 cerver_poll_register_connection (
	Cerver *cerver, Connection *connection
) {

	return cerver_poll_add_connection (cerver, connection, true);

}

u8 cerver_poll_return_connection (Cerver *cerver, Connection *connection) {

	return cerver_poll_add_connection (cerver, connection, false);

}

u8 cerver_poll_reserve_connection (Cerver *cerver, Connection *connection) {

	(void) pthread_mutex_lock (cerver->poll_lock);

	const u8 retval = cerver_poll_add (cerver, cerver_poll_reserved_fd (connection->socket->sock_fd), true);

	(void) pthread_mutex_unlock (cerver->poll_lock);

	return retval;

}

bool cerver_poll_is_reserved (Cerver *cerver, const i32 sock_fd) {

	(void) pthread_mutex_lock (cerver->poll_lock);

	const bool reserved = cerver_poll_slot_is_reserved (cerver, cerver_poll_get_slot (cerver, sock_fd));

	(void) pthread_mutex_unlock (cerver->poll_lock);

	return reserved;

}

void cerver_poll_release_reserved (Cerver *cerver, const i32 sock_fd) {

	if (cerver_poll_is_reserved (cerver, sock_fd)) (void) cerver_poll_unregister_sock_fd (cerver, sock_fd);

}

// removes a sock fd from the cerver's main poll array
// returns 0 on success, 1 on error
u8 cerver_poll_unregister_sock_fd (Cerver *cerver, const i32 sock_fd) {

	u8 retval = 1;

	if (cerver) {
		pthread_mutex_lock (cerver->poll_lock);

		const i32 idx = cerver_poll_get_slot (cerver, sock_fd);
		if (idx > -1) {
			cerver->fds[idx].fd = -1;
			cerver->fds[idx].events = 0;
			cerver->fds[idx].revents = 0;
			cerver->current_n_fds--;

			CERVER_STATS_SUBTRACT (cerver->stats->current_active_client_connections, 1);

			#ifdef CERVER_DEBUG
			cerver_log (
				LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
				"Removed sock fd <%d> from cerver %s MAIN poll, idx: %d",
				sock_fd, cerver->info->name, idx
			);
			#endif

			#ifdef CERVER_STATS
			cerver_log (
				LOG_TYPE_CERVER, LOG_TYPE_NONE,
				"Cerver %s current active connections: %lu",
				cerver->info->name,
				cerver->stats->current_active_client_connections
			);
			#endif

			retval = 0;     // removed the sock fd form the cerver poll
		}

		else if (cerver->fds) {
			// #ifdef CERVER_DEBUG
			cerver_log (
				LOG_TYPE_WARNING, LOG_TYPE_CERVER,
				"Sock fd <%d> was NOT found in cerver %s MAIN poll!",
				sock_fd, cerver->info->name
			);
			// #endif
		}

		pthread_mutex_unlock (cerver->poll_lock);
	}

	return retval;

}

// unregsiters a client connection from the cerver's main poll structure
// returns 0 on success, 1 on error
u8 cerver_poll_unregister_connection (Cerver *cerver, Connection *connection) {

	return (cerver && connection) ?
		cerver_poll_unregister_sock_fd (cerver, connection->socket->sock_fd) : 1;

}

// the poll thread accepts the connection itself,
// so it is the only thread that adds fds to the poll array
static inline void cerver_poll_handle_actual_accept (
	Cerver *cerver,
	const i32 sock_fd, const u32 listener_id, const short revents
) {

	if (revents & POLLIN) {
		(void) cerver_accept (cerver, sock_fd, listener_id);
	}

}

static inline void cerver_poll_receive (
	Cerver *cerver, CerverReceive *cr,
	const short revents, char *packet_buffer
) {

	// the data that arrived is read first, even if the connection was also closed
	if (revents & POLLIN) {
		cerver_receive_internal (
			cr,
			packet_buffer, cerver->receive_buffer_size
		);
	}

	// the other end closed the connection, or an error occurred
	else if (revents & (POLLHUP | POLLERR | POLLNVAL)) {
		cerver_receive_handle_failed (cr);
	}

}

// checks that the polled fd is still registered in the same slot
static bool cerver_poll_is_registered (
	Cerver *cerver, const u32 idx, const i32 sock_fd
) {

	(void) pthread_mutex_lock (cerver->poll_lock);

	const bool registered = (idx < cerver->max_n_fds) && (cerver->fds[idx].fd == sock_fd);

	(void) pthread_mutex_unlock (cerver->poll_lock);

	return registered;

}

// the poll of a lobby can also have the connections of the clients of a game cerver
static void cerver_poll_handle_game_receive (
	Cerver *cerver,
	const u32 idx, const i32 sock_fd, const short revents,
	char *packet_buffer
) {

	LobbyReceive receive;
	bool started = false;

	// the connection does not change of poll until it is received
	game_cerver_lock (cerver);

	CerverReceive *cr = cerver_poll_is_registered (cerver, idx, sock_fd) ?
		cerver_receive_create (RECEIVE_TYPE_NORMAL, cerver, sock_fd) : NULL;
	if (cr && cr->socket) started = lobby_receive_start (&receive, cerver, cr->client, cr->connection, NULL);

	game_cerver_unlock (cerver);

	if (started) {
		cerver_poll_receive (cerver, cr, revents, packet_buffer);
		cerver_receive_remove_closed (cr, sock_fd);
		lobby_receive_end (&receive);
	}

	if (cr) cerver_receive_delete (cr);

}

static inline void cerver_poll_handle_actual_receive (
	Cerver *cerver,
	const i32 sock_fd, const short revents,
	char *packet_buffer
) {

	CerverReceive *cr = cerver_receive_create (
		RECEIVE_TYPE_NORMAL, cerver, sock_fd
	);

	if (cr) {
		cerver_poll_receive (cerver, cr, revents, packet_buffer);
		cerver_receive_remove_closed (cr, sock_fd);

		cerver_receive_delete (cr);
	}

}

// the poll thread polls its own copy of the registered fds,
// because other threads register connections (and realloc the array) while it polls
// returns the copy, that grows with the registered fds, or NULL on error
static struct pollfd *cerver_poll_copy_fds (
	Cerver *cerver, struct pollfd *polled_fds, u32 *polled_size, int *ready
) {

	(void) pthread_mutex_lock (cerver->poll_lock);

	if (cerver->max_n_fds > *polled_size) {
		struct pollfd *bigger = (struct pollfd *) realloc (
			polled_fds, sizeof (struct pollfd) * cerver->max_n_fds
		);

		if (bigger) {
			polled_fds = bigger;
			*polled_size = cerver->max_n_fds;
		}
	}

	const u32 count = (cerver->max_n_fds < *polled_size) ? cerver->max_n_fds : *polled_size;
	// a first copy that could not be allocated has nothing to copy into
	if (polled_fds) (void) memcpy (polled_fds, cerver->fds, sizeof (struct pollfd) * count);
	*ready = polled_fds ? cerver_poll_fds_take_marks (cerver->fds, count) : 0;

	for (u32 idx = count; idx < *polled_size; idx++) {
		polled_fds[idx].fd = -1;
		polled_fds[idx].revents = 0;
	}

	(void) pthread_mutex_unlock (cerver->poll_lock);

	return polled_fds;

}

static inline void cerver_poll_handle_fd (
	Cerver *cerver, char *packet_buffer,
	const u32 idx, const i32 sock_fd, const short revents
) {

	const CerverListener *listener = cerver_listener_with_sock (cerver, sock_fd);

	if (listener) {
		cerver_poll_handle_actual_accept (cerver, sock_fd, listener->id, revents);
	}

	else if (cerver->type == CERVER_TYPE_GAME) {
		cerver_poll_handle_game_receive (
			cerver, idx, sock_fd, revents, packet_buffer
		);
	}

	else {
		cerver_poll_handle_actual_receive (
			cerver, sock_fd, revents, packet_buffer
		);
	}

}

static inline void cerver_poll_handle (
	Cerver *cerver, char *packet_buffer,
	const struct pollfd *polled_fds, const u32 polled_size
) {

	// one or more fd(s) are readable, need to determine which ones they are
	for (u32 idx = 0; idx < polled_size; idx++) {
		const i32 sock_fd = polled_fds[idx].fd;
		const short revents = polled_fds[idx].revents;

		if ((sock_fd > -1) && revents && cerver_poll_is_registered (cerver, idx, sock_fd)) {
			if (sock_fd == cerver->sock) {
				cerver_poll_handle_actual_accept (cerver, sock_fd, CERVER_LISTENER_MAIN, revents);
			}

			else {
				cerver_poll_handle_fd (cerver, packet_buffer, idx, sock_fd, revents);
			}
		}
	}

}

static void cerver_poll_failed (Cerver *cerver, const int error) {

	// with a stop delay the signal does not stop the cerver yet: it is leaving
	if ((error == EINTR) && cerver_stop_delay_interrupted (cerver)) return;

	// a signal stops the cerver, so its handler can run when cerver_start () returns
	if (error == EINTR) {
		cerver_log_warning (
			"Cerver %s poll () was interrupted by a signal - stopping...",
			cerver->info->name
		);
	}

	else {
		char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_CERVER,
			"Cerver %s main poll has failed - errno %d (%s)",
			cerver->info->name, error,
			strerror_r (error, error_description, sizeof (error_description))
		);
	}

	cerver_stop_request (cerver);

}

// cerver poll loop to handle events in the registered socket's fds
u8 cerver_poll (Cerver *cerver) {

	u8 retval = 1;

	if (cerver) {
		cerver_log_ready (cerver);

		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
			"Waiting for connections..."
		);
		#endif

		char *packet_buffer = (char *) calloc (
			cerver->receive_buffer_size, sizeof (char)
		);

		struct pollfd *polled_fds = NULL;
		u32 polled_size = 0;

		if (packet_buffer) {
			cerver_accept_reserve_fd_open ();

			// a client that does not read delays all of them
			socket_send_set_limit (cerver->poll_send_timeout);
			socket_send_set_stop (&cerver->stop_requested, cerver->drain_timeout);

			int poll_retval = 0;
			while (cerver_is_running (cerver)) {
				polled_fds = cerver_poll_copy_fds (cerver, polled_fds, &polled_size, &poll_retval);

				if (!poll_retval) poll_retval = poll (polled_fds, polled_size, cerver->poll_timeout);

				switch (poll_retval) {
					case -1: {
						cerver_poll_failed (cerver, errno);
					} break;

					case 0: {
						// #ifdef CERVER_DEBUG
						// cerver_log_debug (
						// 	"Cerver %s MAIN poll timeout",
						// 	cerver->info->name
						// );
						// #endif
					} break;

					default: {
						cerver_poll_handle (cerver, packet_buffer, polled_fds, polled_size);
					} break;
				}
			}

			socket_send_set_limit (0);
			socket_send_set_stop (NULL, 0);

			#ifdef CERVER_DEBUG
			cerver_log (
				LOG_TYPE_CERVER, LOG_TYPE_NONE,
				"Cerver %s main poll has stopped!",
				cerver->info->name
			);
			#endif

			free (polled_fds);
			free (packet_buffer);

			retval = 0;
		}

		else {
			cerver_log_error (
				"Failed to allocate cerver poll's packet buffer!"
			);
		}
	}

	else {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_CERVER,
			"Can't listen for connections on a NULL cerver!"
		);
	}

	return retval;

}

#pragma endregion

#pragma region threads

// accepts one connection from each listener that has something to report,
// an error also goes to accept (), that waits a bit after it fails
static void cerver_threads_accept (
	Cerver *cerver, const struct pollfd *listeners, const u32 n_listeners
) {

	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		if (listeners[id].revents) (void) cerver_accept (cerver, listeners[id].fd, id);
	}

}

static u64 cerver_threads_now (void) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HANDLER_MILLISECONDS_PER_SECOND)
		+ ((u64) now.tv_nsec / HANDLER_NANOSECONDS_PER_MILLISECOND);

}

// the thread that accepts ends the listeners of the cerver, the teardown waits for it
// returns false when the cerver closes its port as soon as it stops
static bool cerver_threads_stop_accept_start (Cerver *cerver) {

	// the teardown reads them after the stop, that can already see the listeners in this thread
	cerver->accept_thread_id = pthread_self ();
	__atomic_store_n (&cerver->accept_thread_running, true, __ATOMIC_SEQ_CST);

	const bool accepts = cerver_stop_accept_start (cerver);
	if (!accepts) __atomic_store_n (&cerver->accept_thread_running, false, __ATOMIC_SEQ_CST);

	return accepts;

}

// the milliseconds that the cerver still accepts after its stop, 0 when they ended
static int cerver_threads_stop_accept_left (const Cerver *cerver, const u64 start) {

	const u64 time = cerver_stop_accept_time (cerver);
	const u64 elapsed = cerver_threads_now () - start;

	return (elapsed < time) ? (int) (time - elapsed) : 0;

}

// the wait can end before its time without a place: a stop ends the one that was going on
static void cerver_threads_stop_accept_space (Cerver *cerver, const int milliseconds) {

	if ((cerver->overload_policy == CERVER_OVERLOAD_POLICY_WAIT) && cerver_accept_uses_thpool (cerver)) {
		const u64 deadline = cerver_threads_now () + (u64) milliseconds;

		u64 now = deadline - (u64) milliseconds;
		while (
			(now < deadline) && cerver_stop_accept_time (cerver)
			&& thpool_wait_space (cerver->thpool, (int) (deadline - now))
		) {
			now = cerver_threads_now ();
		}
	}

}

// one connection of each listener, that waits for a place in the thpool like before the stop, but only for that time
// a process without fds gets EMFILE from accept () also when no connection waits, so it looks for one first
// returns true when more of them can wait
static bool cerver_threads_stop_accept_pass (
	Cerver *cerver, const struct pollfd *listeners, const u32 n_listeners, const int wait
) {

	bool more = false;

	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		if (cerver_stop_listener_is_empty (listeners[id].fd)) continue;

		cerver_threads_stop_accept_space (cerver, wait);

		if (cerver_accept_has_more (cerver_accept_next (cerver, listeners[id].fd, id))) more = true;
	}

	return more;

}

// connections that never stop coming would keep the listeners with a full queue: the kernel drops the first packet (SYN)
// of the new ones, that send it again later and find the port closed, and what is left can be accepted
// a backlog of 0 is not the same: the kernel can answer them with SYN cookies
static void cerver_threads_stop_arrivals (const struct pollfd *listeners, const u32 n_listeners) {

	struct sock_filter code[] = {
		BPF_STMT (BPF_LD | BPF_B | BPF_ABS, HANDLER_TCP_FLAGS_OFFSET),
		BPF_STMT (BPF_ALU | BPF_AND | BPF_K, TH_SYN | TH_ACK),
		BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, TH_SYN, 0, 1),
		BPF_STMT (BPF_RET | BPF_K, 0),
		BPF_STMT (BPF_RET | BPF_K, HANDLER_FILTER_ACCEPT)
	};

	const struct sock_fprog filter = { sizeof (code) / sizeof (struct sock_filter), code };

	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		(void) setsockopt (listeners[id].fd, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof (struct sock_fprog));
	}

}

// the cerver stopped: what already waits in its listeners is accepted before they are shut down, for a limited time.
// What is left then has that time again, without new arrivals: it gets a 503 when the thpool has no place for it
static void cerver_threads_stop_accept (
	Cerver *cerver, const struct pollfd *listeners, const u32 n_listeners
) {

	bool more = true;
	int left = 0;

	const u64 start = cerver_threads_now ();
	while (more && (left = cerver_threads_stop_accept_left (cerver, start))) {
		more = cerver_threads_stop_accept_pass (cerver, listeners, n_listeners, left);
	}

	if (more) {
		cerver_threads_stop_arrivals (listeners, n_listeners);

		const u64 last = cerver_threads_now ();
		while (more && cerver_threads_stop_accept_left (cerver, last)) {
			more = cerver_threads_stop_accept_pass (cerver, listeners, n_listeners, 0);
		}
	}

	cerver_stop_accept_end (cerver);

}

// the stop pipe goes after the listeners
static void cerver_threads_poll (
	Cerver *cerver, struct pollfd *listeners, const u32 n_listeners
) {

	while (cerver_is_running (cerver)) {
		// the stop pipe wakes it up, or the shutdown () of the listeners
		if (poll (listeners, n_listeners + 1, HANDLER_LISTENERS_POLL_TIMEOUT) >= 0) {
			cerver_threads_accept (cerver, listeners, n_listeners);
		}

		else cerver_poll_failed (cerver, errno);
	}

}

// with more than one listener the thread waits for all of them in a poll (), indexed by their ids,
// and no accept () can block it: a connection can go away before it is accepted
// returns 0 when the cerver was stopped, 1 on error
static u8 cerver_threads_listeners (Cerver *cerver) {

	u8 retval = 1;

	const u32 n_listeners = cerver_get_n_listeners (cerver);

	struct pollfd *listeners = (struct pollfd *) calloc (n_listeners + 1, sizeof (struct pollfd));
	if (listeners && sock_set_blocking (cerver->sock, false)) {
		for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
			listeners[id].fd = cerver_listener_get_sock (cerver, id);
			listeners[id].events = POLLIN;
		}

		listeners[n_listeners].fd = cerver->stop_pipe[CERVER_STOP_PIPE_READ];
		listeners[n_listeners].events = POLLIN;

		const bool stop_accepts = cerver_threads_stop_accept_start (cerver);

		cerver_threads_poll (cerver, listeners, n_listeners);

		if (stop_accepts) cerver_threads_stop_accept (cerver, listeners, n_listeners);

		retval = 0;
	}

	else {
		cerver_log_error (
			"Failed to wait for the listeners of cerver %s!",
			cerver->info->name
		);
	}

	free (listeners);

	return retval;

}

// no connection waits: the thread sleeps in accept (), that a signal with SA_RESTART does not end, until the next one
static void cerver_threads_single_wait (Cerver *cerver) {

	(void) sock_set_blocking (cerver->sock, true);
	__atomic_store_n (&cerver->accept_thread_waits, true, __ATOMIC_SEQ_CST);

	if (cerver_is_running (cerver)) (void) cerver_accept_next (cerver, cerver->sock, CERVER_LISTENER_MAIN);

	__atomic_store_n (&cerver->accept_thread_waits, false, __ATOMIC_SEQ_CST);
	(void) sock_set_blocking (cerver->sock, false);

}

static void cerver_threads_single_accept (Cerver *cerver) {

	while (cerver_is_running (cerver)) {
		if (cerver_accept_is_empty (cerver_accept (cerver, cerver->sock, CERVER_LISTENER_MAIN))) {
			cerver_threads_single_wait (cerver);
		}
	}

	struct pollfd listener = CERVER_ZERO_INITIALIZER;
	listener.fd = cerver->sock;
	cerver_threads_stop_accept (cerver, &listener, 1);

}

// a single listener waits in its accept ()
static u8 cerver_threads_single (Cerver *cerver) {

	if (cerver_threads_stop_accept_start (cerver) && sock_set_blocking (cerver->sock, false)) {
		cerver_threads_single_accept (cerver);
	}

	else {
		// a stop that saw the listener in this thread did not shut it down
		if (__atomic_exchange_n (&cerver->stop_accepts, false, __ATOMIC_SEQ_CST) && !cerver_is_running (cerver)) {
			cerver_stop_accept_end (cerver);
		}

		while (cerver_is_running (cerver)) {
			(void) cerver_accept (cerver, cerver->sock, CERVER_LISTENER_MAIN);
		}
	}

	return 0;

}

// handle new connections in dedicated threads
u8 cerver_threads (Cerver *cerver) {

	u8 retval = 1;

	if (cerver) {
		cerver_log_ready (cerver);

		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
			"Waiting for connections..."
		);
		#endif

		cerver_accept_reserve_fd_open ();

		retval = cerver->n_listeners ?
			cerver_threads_listeners (cerver) : cerver_threads_single (cerver);

		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_CERVER, LOG_TYPE_NONE,
			"Cerver %s accept thread has stopped!",
			cerver->info->name
		);
		#endif
	}

	else {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_CERVER,
			"Can't listen for connections on a NULL cerver!"
		);
	}

	return retval;

}

#pragma endregion
