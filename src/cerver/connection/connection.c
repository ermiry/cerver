#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"
#include "cerver/collections/htab.h"

#include "cerver/admin/admin.h"
#include "cerver/auth/auth.h"
#include "cerver/auth/sessions.h"
#include "cerver/client/client.h"
#include "cerver/client/handler.h"
#include "cerver/client/internal.h"
#include "cerver/connection/data.h"
#include "cerver/connection/end.h"
#include "cerver/connection/internal.h"
#include "cerver/connection/update.h"
#include "cerver/core/cerver.h"
#include "cerver/core/listener.h"
#include "cerver/core/report.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/receive.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"

#include "cerver/threads/bsem.h"
#include "cerver/threads/jobs.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region states

const char *connection_state_string (
	const ConnectionState state
) {

	switch (state) {
		#define XX(num, name, string, description) case CONNECTION_STATE_##name: return #string;
		CONNECTION_STATE_MAP(XX)
		#undef XX
	}

	return connection_state_string (CONNECTION_STATE_NONE);

}

const char *connection_state_description (
	const ConnectionState state
) {

	switch (state) {
		#define XX(num, name, string, description) case CONNECTION_STATE_##name: return #description;
		CONNECTION_STATE_MAP(XX)
		#undef XX
	}

	return connection_state_description (CONNECTION_STATE_NONE);

}

#pragma endregion

#pragma region main

Connection *connection_new (void) {

	Connection *connection = connection_allocate ();
	if (connection) {
		connection->client = NULL;

		(void) memset (connection->name, 0, CONNECTION_NAME_SIZE);

		connection->socket = NULL;
		connection->port = 0;
		connection->protocol = CONNECTION_DEFAULT_PROTOCOL;
		connection->use_ipv6 = CONNECTION_DEFAULT_USE_IPV6;

		(void) memset (connection->ip, 0, CONNECTION_IP_SIZE);
		(void) memset (&connection->address, 0, sizeof (struct sockaddr_storage));

		connection->state = CONNECTION_STATE_NONE;
		connection->state_mutex = NULL;

		connection->connected_timestamp = 0;

		connection->cerver_report = NULL;

		connection->max_sleep = CONNECTION_DEFAULT_MAX_SLEEP;
		connection->connect_timeout = CONNECTION_DEFAULT_CONNECT_TIMEOUT;
		connection->active = false;
		connection->updating = false;
		connection->update_closes = false;
		connection->started_again = false;
		connection->replaced = false;
		connection->restarted = false;
		connection->ending = false;
		connection->end_deferred = false;
		connection->delete_deferred = false;
		connection->tls_required = false;
		connection->shut_down = false;
		connection->received = false;
		connection->welcoming = false;

		connection->auth_tries = CONNECTION_DEFAULT_MAX_AUTH_TRIES;
		connection->bad_packets = 0;

		connection->receive_flags = CONNECTION_DEFAULT_RECEIVE_FLAGS;
		connection->receive_packet_buffer_size = CONNECTION_DEFAULT_RECEIVE_BUFFER_SIZE;

		connection->receive_handle = (ReceiveHandle) {
			.type = RECEIVE_TYPE_NONE,

			.cerver = NULL,

			.socket = NULL,
			.connection = NULL,
			.client = NULL,
			.admin = NULL,

			.lobby = NULL,

			.buffer = NULL,
			.buffer_size = 0,
			.received_size = 0,

			.state = RECEIVE_HANDLE_STATE_NONE,

			.header = { 0 },

			.header_end = NULL,
			.remaining_header = 0,

			.spare_packet = NULL,

			.trailing = NULL,
			.trailing_size = 0,
			.trailing_taken = 0
		};

		connection->update_thread_id = 0;
		connection->update_timeout = CONNECTION_DEFAULT_UPDATE_TIMEOUT;

		connection->received_data = NULL;
		connection->received_data_size = 0;
		connection->received_data_delete = NULL;

		connection->receive_packets = CONNECTION_DEFAULT_RECEIVE_PACKETS;

		connection->custom_receive = NULL;
		connection->custom_receive_args = NULL;
		connection->custom_receive_args_delete = NULL;

		connection->use_send_queue = CONNECTION_DEFAULT_USE_SEND_QUEUE;
		connection->send_flags = CONNECTION_DEFAULT_SEND_FLAGS;
		connection->send_timeout = CERVER_DEFAULT_SEND_TIMEOUT;
		connection->send_thread_running = false;
		connection->send_thread_id = 0;
		connection->send_queue = NULL;

		connection->authenticated = false;
		connection->auth_data = NULL;
		connection->auth_data_size = 0;
		connection->delete_auth_data = NULL;
		connection->admin_auth = false;
		connection->auth_serialized = false;
		connection->auth_token = false;
		connection->auth_packet = NULL;

		(void) memset (connection->datagram_token, 0, CONNECTION_DATAGRAM_TOKEN_SIZE);
		connection->datagram_token_set = false;

		connection->route_id = 0;

		connection->lobby = NULL;

		connection->attempt_reconnect = CONNECTION_DEFAULT_ATTEMPT_RECONNECT;
		connection->leaving = false;
		connection->reconnect_wait_time = CONNECTION_DEFAULT_RECONNECT_WAIT_TIME;
		connection->reconnect_attempts = 0;

		connection->stats = NULL;

		connection->cond = NULL;
		connection->mutex = NULL;

		connection->recycle_next = NULL;

		connection->listener = CERVER_LISTENER_MAIN;

		connection->references = 1;
		connection->ended = false;
		connection->held_client = NULL;
	}

	return connection;

}

// a connection that was taken out of its client can still have its thread: it is woken up and it ends
// returns false in that thread, that can not wait for itself: it deletes the connection when it ends
static bool connection_delete_wait_update (Connection *connection) {

	// without a mutex it never had a thread
	if (!connection->mutex) return true;

	(void) pthread_mutex_lock (connection->mutex);

	const bool deferred = connection->updating && connection_is_update_thread (connection);
	if (connection->updating) {
		if (!connection->ending) {
			__atomic_store_n (&connection->ending, true, __ATOMIC_RELEASE);
			connection->end_deferred = deferred;
		}

		if (deferred) {
			connection->delete_deferred = true;

			// the packets that this thread already received are not handled
			connection->receive_handle.state = RECEIVE_HANDLE_STATE_LOST;
		}

		connection_wake_update (connection);

		while (!deferred && connection->updating) {
			(void) pthread_cond_wait (connection->cond, connection->mutex);
		}
	}

	(void) pthread_mutex_unlock (connection->mutex);

	return !deferred;

}

Connection *connection_reference (Connection *connection) {

	const unsigned int previous = __atomic_fetch_add (&connection->references, 1, __ATOMIC_RELAXED);

	#ifdef CERVER_DEBUG
	assert (previous);
	#else
	(void) previous;
	#endif

	return connection;

}

void connection_unreference (Connection *connection) {

	if (!__atomic_sub_fetch (&connection->references, 1, __ATOMIC_ACQ_REL)) {
		Client *held_client = connection->held_client;
		connection->held_client = NULL;

		// its thread was joined when the connection ended
		connection_stop_send (connection);

		// the thread of the send queue uses the socket until it ends, so it is joined before: a socket that is used
		// again could be the one of another connection; the shutdown wakes up a send whose peer does not read
		if (connection->send_thread_id) (void) socket_shutdown (connection->socket);
		connection_stop_send (connection);

		socket_delete (connection->socket);

		cerver_report_delete (connection->cerver_report);

		if (connection->received_data && connection->received_data_delete)
			connection->received_data_delete (connection->received_data);

		if (connection->custom_receive_args) {
			if (connection->custom_receive_args_delete) {
				connection->custom_receive_args_delete (connection->custom_receive_args);
			}
		}

		connection_remove_auth_data (connection);

		job_queue_delete (connection->send_queue);

		connection_stats_delete (connection, connection->stats);

		connection_synchronization_delete (connection);

		connection_recycle (connection);

		if (held_client) client_unreference (held_client);
	}

}

// the connection ends here, and the packets that wait for the thread of a handler can still have its memory
void connection_delete (void *connection_ptr) {

	if (connection_ptr && connection_delete_wait_update ((Connection *) connection_ptr)) {
		Connection *connection = (Connection *) connection_ptr;

		connection_receiving_deleted (connection);

		// connection_close () closes the socket, so it must run before releasing it
		if (connection_is_active (connection)) connection_close (connection);

		// a packet that was only partially received
		receive_handle_end (&connection->receive_handle);

		// before the queue is cleared: a packet that is pushed after it is deleted by the one that pushed it
		__atomic_store_n (&connection->ended, true, __ATOMIC_SEQ_CST);
		connection_stop_send (connection);

		connection_unreference (connection);
	}

}

Connection *connection_create_empty (void) {

	Connection *connection = connection_new ();
	if (connection) {
		(void) c_string_copy_bounded (connection->name, CONNECTION_DEFAULT_NAME, CONNECTION_NAME_SIZE);

		connection->socket = (Socket *) socket_create_empty ();

		connection->state_mutex = &connection->state_mutex_storage;

		connection_stats_init (&connection->stats_storage);
		connection->stats = &connection->stats_storage;

		// the socket of a connection is used without a check
		if (!connection->socket) {
			connection_delete (connection);
			connection = NULL;
		}
	}

	return connection;

}

// sets the cond and the mutex that a connection uses to connect to a cerver
void connection_set_synchronization (Connection *connection) {

	if (connection) {
		connection->cond = &connection->cond_storage;
		connection->mutex = &connection->mutex_storage;
	}

}

// creates an empty connection with its synchronization values,
// ready to connect to a cerver
Connection *connection_create_complete (void) {

	Connection *connection = connection_create_empty ();
	connection_set_synchronization (connection);

	return connection;

}

Connection *connection_create (
	const i32 sock_fd, const struct sockaddr_storage *address,
	const Protocol protocol
) {

	Connection *connection = connection_create_empty ();
	if (connection) {
		connection->socket->sock_fd = sock_fd;
		(void) memcpy (&connection->address, address, sizeof (struct sockaddr_storage));
		connection->protocol = protocol;

		connection_get_values (connection);
	}

	return connection;

}

// compare two connections by their socket fds
int connection_comparator (const void *a, const void *b) {

	if (a && b) {
		Connection *con_a = (Connection *) a;
		Connection *con_b = (Connection *) b;

		if (con_a->socket && con_b->socket) {
			if (con_a->socket->sock_fd < con_b->socket->sock_fd) return -1;
			else if (con_a->socket->sock_fd == con_b->socket->sock_fd) return 0;
			else return 1;
		}
	}

	return -1;

}

// sets the connection's name, a NULL name keeps the current one
void connection_set_name (
	Connection *connection, const char *name
) {

	if (connection && name) {
		(void) c_string_copy_bounded (connection->name, name, CONNECTION_NAME_SIZE);
	}

}

// get from where the client is connecting
void connection_get_values (Connection *connection) {

	if (connection) {
		(void) sock_ip_to_string_actual (
			(const struct sockaddr *) &connection->address,
			connection->ip
		);

		connection->port = sock_ip_port (
			(const struct sockaddr *) &connection->address
		);
	}

}

// sets the connection's newtwork values, a NULL ip keeps the current one
void connection_set_values (
	Connection *connection,
	const char *ip_address, u16 port, Protocol protocol, bool use_ipv6
) {

	if (connection) {
		if (ip_address) (void) c_string_copy_bounded (connection->ip, ip_address, CONNECTION_IP_SIZE);

		connection->port = port;
		connection->protocol = protocol;
		connection->use_ipv6 = use_ipv6;

		connection_set_active (connection, false);
	}

}

ConnectionState connection_get_state (Connection *connection) {

	ConnectionState state = CONNECTION_STATE_NONE;

	if (connection && connection->state_mutex) {
		(void) pthread_mutex_lock (connection->state_mutex);

		state = connection->state;

		(void) pthread_mutex_unlock (connection->state_mutex);
	}

	return state;

}

void connection_set_state (
	Connection *connection, const ConnectionState state
) {

	if (connection && connection->state_mutex) {
		(void) pthread_mutex_lock (connection->state_mutex);

		connection->state = state;

		(void) pthread_mutex_unlock (connection->state_mutex);
	}

}

// the client teardown and the reconnection thread read and end the same connection
bool connection_is_active (const Connection *connection) {

	return __atomic_load_n (&connection->active, __ATOMIC_ACQUIRE);

}

void connection_set_active (Connection *connection, const bool active) {

	__atomic_store_n (&connection->active, active, __ATOMIC_RELEASE);

}

// only the thread that finds the connection active ends it
bool connection_take_end (Connection *connection) {

	return __atomic_exchange_n (&connection->active, false, __ATOMIC_ACQ_REL);

}

// sets the connection max sleep (wait time) to try to connect to the cerver
void connection_set_max_sleep (Connection *connection, u32 max_sleep) {

	if (connection) connection->max_sleep = max_sleep;

}

// sets how long a connect () to each address of the cerver can take, in milliseconds,
// after it the next resolved address is tried (default CONNECTION_DEFAULT_CONNECT_TIMEOUT)
void connection_set_connect_timeout (Connection *connection, u32 timeout) {

	if (connection) connection->connect_timeout = timeout;

}

// sets if the connection will receive packets or not (default true)
// if true, a new thread is created that handled incoming packets
void connection_set_receive (Connection *connection, bool receive) {

	if (connection) connection->receive_packets = receive;

}

// sets the flags to be passed to recv () when handling packets
void connection_set_receive_flags (Connection *connection, int flags) {

	if (connection) connection->receive_flags = flags;

}

// read packets into a buffer of this size in client_receive ()
// by default the value RECEIVE_PACKET_BUFFER_SIZE is used
void connection_set_receive_buffer_size (Connection *connection, u32 size) {

	if (connection && size) connection->receive_packet_buffer_size = size;

}

// sets the timeout (in secs) the connection's socket will have
// this refers to the time the socket will block waiting for new data to araive
// note that this only has effect in connection_update ()
void connection_set_update_timeout (Connection *connection, u32 timeout) {

	if (connection) connection->update_timeout = timeout;

}

// returns the id of the listener that accepted the connection
u32 connection_get_listener (const Connection *connection) {

	return connection ? connection->listener : CERVER_LISTENER_MAIN;

}

// sets how many secs a send waits for space in a full non blocking socket
void connection_set_send_timeout (Connection *connection, u32 timeout) {

	if (connection) connection->send_timeout = timeout;

}

// sets the connection received data
// 01/01/2020 - a place to safely store the request response, like when using client_connection_request_to_cerver ()
void connection_set_received_data (
	Connection *connection,
	void *data, size_t data_size, Action data_delete
) {

	if (connection) {
		// the data that is replaced is released with its own delete, the same data again is kept
		if (connection->received_data && (connection->received_data != data) && connection->received_data_delete) {
			connection->received_data_delete (connection->received_data);
		}

		connection->received_data = data;
		connection->received_data_size = data_size;
		connection->received_data_delete = data_delete;
	}

}

// sets a custom receive method to handle incomming packets in the connection
// a reference to the client and connection will be passed to the action as a ConnectionCustomReceiveData structure
// alongside the arguments passed to this method
// the method must return 0 on success & 1 on error
void connection_set_custom_receive (
	Connection *connection, 
	u8 (*custom_receive) (
		void *custom_data_ptr,
		char *buffer, const size_t buffer_size
	),
	void *args, void (*args_delete)(void *)
) {

	if (connection) {
		connection->custom_receive = custom_receive;
		connection->custom_receive_args = args;
		connection->custom_receive_args_delete = args_delete;
		if (connection->custom_receive) connection->receive_packets = true;
	}

}

// enables the ability to send packets using the connection's queue
// a dedicated thread will be created to send queued packets
// when the connection starts, and it is joined when it is destroyed
void connection_set_send_queue (
	Connection *connection, int flags
) {

	if (connection) {
		// two handlers can set it at once: only the first one creates it
		if (connection->state_mutex) (void) pthread_mutex_lock (connection->state_mutex);

		if (!__atomic_load_n (&connection->send_queue, __ATOMIC_SEQ_CST)) {
			JobQueue *send_queue = job_queue_create (JOB_QUEUE_TYPE_JOBS);
			if (send_queue) {
				connection->use_send_queue = true;
				connection->send_flags = flags;

				// a handler can set it while another thread ends the connection
				__atomic_store_n (&connection->send_queue, send_queue, __ATOMIC_SEQ_CST);
			}
		}

		if (connection->state_mutex) (void) pthread_mutex_unlock (connection->state_mutex);
	}

}

// sets the ability to attempt a reconnection when the cerver ends the connection
// the update thread waits wait_time secs before each attempt,
// until it connects again or the connection is ended by the client
void connection_set_attempt_reconnect (
	Connection *connection, unsigned int wait_time
) {

	if (connection) {
		connection->attempt_reconnect = true;
		connection->reconnect_wait_time = wait_time;
	}

}

#pragma endregion
