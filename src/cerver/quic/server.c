#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <poll.h>
#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/network/datagram.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

// the position of a loop is one byte, and 255 is of none
#define QUIC_SERVER_LOOPS_MAX				255

// a short packet has its id after its first byte, a long one after its version and the length of its id
#define QUIC_SERVER_LONG_BIT				0x80
#define QUIC_SERVER_SHORT_POSITION			1
#define QUIC_SERVER_LONG_LENGTH_POSITION	5
#define QUIC_SERVER_LONG_POSITION			6

// the datagrams of a call to the kernel, and the calls before the other sockets of the loop have their turn
#define QUIC_SERVER_BATCH					64
#define QUIC_SERVER_BATCHES					4

// the nanoseconds that a step of a loop gives to the hellos
#define QUIC_SERVER_GREET_TIME				2000000

// the milliseconds that the last datagrams wait for a socket that is full, when the loop ends
#define QUIC_SERVER_END_WAIT				100

#define QUIC_SERVER_MICROSECOND				1000
#define QUIC_SERVER_MILLISECOND				1000000

typedef struct QuicServerLoop {

	// first: the loop gives it back as its source. It is of the loop from its first datagram
	EventSource source;
	bool attached;

	struct QuicServer *server;
	EventLoop *loop;
	unsigned int id;

	QuicEndpoint *endpoint;
	EventPrecise clock;

	// the datagrams that the socket did not take: their numbers were already used, so they are the next ones
	Datagram *datagrams;
	u8 *bytes;
	size_t start;
	size_t count;
	bool blocked;

	// it is working: what its owner asks for is seen at the end
	bool working;

	// atomic
	u64 clocks_failed;
	// what the endpoint counted, that ends before the server
	u64 hellos_dropped;
	u64 hellos_unopened;

} QuicServerLoop;

struct QuicServer {

	// the sockets, NULL until all of them are made; atomic
	DatagramGroup *group;

	QuicServerLoop *loops;
	unsigned int n_loops;

	QuicSecrets secrets;

	// the loops that have it as their source; atomic
	unsigned int n_attached;

};

#pragma region work

static DatagramSocket *quic_server_socket (const QuicServerLoop *own) {

	return datagram_group_socket (__atomic_load_n (&own->server->group, __ATOMIC_ACQUIRE), own->id);

}

// an endpoint counts in microseconds: the time never goes past the one of the clock
static u64 quic_server_now (void) {

	return event_clock_nanoseconds () / QUIC_SERVER_MICROSECOND;

}

// returns true when there can be more to send
static bool quic_server_flush (QuicServerLoop *own, const u64 now) {

	DatagramSocket *socket = quic_server_socket (own);

	bool more = !own->blocked;
	for (unsigned int i = 0; more && (i < QUIC_SERVER_BATCHES); i++) {
		while (!own->start && (own->count < QUIC_SERVER_BATCH) && quic_endpoint_send (
			own->endpoint, &own->datagrams[own->count], QUIC_DATAGRAM_SIZE_MIN, now
		)) own->count += 1;

		const size_t left = own->count - own->start;
		more = (left > 0);
		if (more) {
			const size_t sent = datagram_socket_send (socket, own->datagrams + own->start, left);

			own->blocked = (sent < left);
			own->start = own->blocked ? (own->start + sent) : 0;
			own->count = own->blocked ? own->count : 0;
			more = !own->blocked;
		}
	}

	return more;

}

// without its precise clock it has the one of its source, that needs no memory and is less exact
static void quic_server_arm (QuicServerLoop *own, const u64 deadline) {

	event_loop_source_timer_clear (&own->source);

	if (deadline == QUIC_TIME_NEVER) event_loop_precise_clear (own->loop, &own->clock);

	else if (event_loop_precise_set (own->loop, &own->clock, deadline * QUIC_SERVER_MICROSECOND)) {
		(void) __atomic_add_fetch (&own->clocks_failed, 1, __ATOMIC_RELAXED);

		const u64 now = quic_server_now ();
		const u64 left = (deadline > now) ? ((deadline - now) * QUIC_SERVER_MICROSECOND) : 0;
		event_loop_source_timer_set (&own->source, (left / QUIC_SERVER_MILLISECOND) + 1);
	}

}

// what was received or expired is sent, and the clock has what comes next
static void quic_server_work (QuicServerLoop *own, const u64 now) {

	own->working = true;
	quic_endpoint_expire (own->endpoint, now);
	const bool more = quic_server_flush (own, now);
	own->working = false;

	__atomic_store_n (&own->hellos_dropped, own->endpoint->hellos_dropped, __ATOMIC_RELAXED);
	__atomic_store_n (&own->hellos_unopened, own->endpoint->hellos_unopened, __ATOMIC_RELAXED);

	// the hellos & what is left to send go in the next step, after the other sockets. The hellos that wait for the answers
	// go on when the socket can be written
	quic_server_arm (own, (more || quic_endpoint_can_greet (own->endpoint)) ? now : quic_endpoint_deadline (own->endpoint));

}

static void quic_server_expire (QuicServerLoop *own) {

	const u64 start = event_clock_nanoseconds ();

	// at least one: a slow machine also goes on
	own->working = true;
	bool found = quic_endpoint_greet (own->endpoint, start / QUIC_SERVER_MICROSECOND);
	while (found) {
		const u64 now = event_clock_nanoseconds ();
		found = ((now - start) < QUIC_SERVER_GREET_TIME)
			&& quic_endpoint_greet (own->endpoint, now / QUIC_SERVER_MICROSECOND);
	}
	own->working = false;

	quic_server_work (own, quic_server_now ());

}

#pragma endregion

#pragma region source

static void quic_server_expired (EventSource *source) {

	QuicServerLoop *own = (QuicServerLoop *) source;
	if (own->endpoint) quic_server_expire (own);

}

static void quic_server_clock_expired (EventPrecise *precise, const u64 now) {

	(void) now;

	QuicServerLoop *own = (QuicServerLoop *) precise->owner;
	if (own->endpoint) quic_server_expire (own);

}

// the loop ends: each client is told once, before the socket is closed, and the owners of the connections here, in
// their thread
static void quic_server_stopped (EventSource *source) {

	QuicServerLoop *own = (QuicServerLoop *) source;

	quic_endpoint_close (own->endpoint);

	own->working = true;
	bool more = true;
	for (unsigned int waited = 0; more;) {
		while (more) more = quic_server_flush (own, quic_server_now ());

		// its socket is closed next: nobody tells when it can be written
		if (own->blocked && (waited < QUIC_SERVER_END_WAIT)) {
			(void) poll (NULL, 0, 1);
			waited += 1;
			own->blocked = false;
			more = true;
		}
	}

	QuicEndpoint *endpoint = own->endpoint;
	own->endpoint = NULL;
	quic_endpoint_delete (endpoint);
	own->working = false;

	event_loop_precise_clear (own->loop, &own->clock);
	event_loop_source_remove (&own->source);

	// the last thing: the server can be released from here on
	(void) __atomic_sub_fetch (&own->server->n_attached, 1, __ATOMIC_SEQ_CST);

}

static const EventSourceMethods quic_server_methods = {
	.completed = NULL,
	.expired = quic_server_expired,
	.given = NULL,
	.stopped = quic_server_stopped
};

// with the first datagram, and not before: the last source that is attached is the first one that is told of the end, so it
// goes before its socket. Without a datagram there is nobody to tell
static bool quic_server_attach (QuicServerLoop *own) {

	if (!own->attached && !event_loop_source_add (own->loop, &own->source)) {
		(void) __atomic_add_fetch (&own->server->n_attached, 1, __ATOMIC_SEQ_CST);
		event_loop_source_attach (&own->source);
		own->attached = true;
	}

	return own->attached;

}

#pragma endregion

#pragma region socket

static void quic_server_received (void *owner, Datagram *datagrams, const size_t count, const u64 now) {

	QuicServerLoop *own = (QuicServerLoop *) owner;

	// a loop can receive before the other sockets are ready, and also while it ends
	if (own->endpoint && quic_server_socket (own) && quic_server_attach (own)) {
		const u64 time = now / QUIC_SERVER_MICROSECOND;

		// the ones of another loop were already given to it
		own->working = true;
		for (size_t i = 0; i < count; i++) (void) quic_endpoint_receive (own->endpoint, &datagrams[i], time);
		own->working = false;

		quic_server_work (own, time);
	}

}

static void quic_server_writable (void *owner) {

	QuicServerLoop *own = (QuicServerLoop *) owner;

	own->blocked = false;
	if (own->endpoint && own->attached) quic_server_work (own, quic_server_now ());

}

int quic_server_route (const u8 *data, const size_t length, const unsigned int n_loops) {

	int route = DATAGRAM_ROUTE_NONE;

	if (length > QUIC_SERVER_LONG_POSITION) {
		const bool is_long = (data[0] & QUIC_SERVER_LONG_BIT) != 0;
		const u8 loop = data[is_long ? QUIC_SERVER_LONG_POSITION : QUIC_SERVER_SHORT_POSITION];

		// the id that a client chose has another length: it stays where the kernel said
		const bool own = !is_long || (data[QUIC_SERVER_LONG_LENGTH_POSITION] == QUIC_ENDPOINT_ID_SIZE);
		if (own && (loop < n_loops)) route = loop;
	}

	return route;

}

#pragma endregion

#pragma region main

static void quic_server_free (QuicServer *server) {

	if (server->loops) {
		for (unsigned int i = 0; i < server->n_loops; i++) {
			quic_endpoint_delete (server->loops[i].endpoint);
			free (server->loops[i].datagrams);
			free (server->loops[i].bytes);
		}
	}

	free (server->loops);
	quic_secrets_end (&server->secrets);
	free (server);

}

static u8 quic_server_loop_init (QuicServer *server, const unsigned int id, EventLoop *loop, const QuicServerSettings *settings) {

	QuicServerLoop *own = &server->loops[id];

	event_source_init (&own->source, &quic_server_methods);
	own->server = server;
	own->loop = loop;
	own->id = id;
	own->clock.owner = own;
	own->clock.expired = quic_server_clock_expired;

	QuicEndpointSettings endpoint;
	(void) memset (&endpoint, 0, sizeof (QuicEndpointSettings));
	endpoint.context = settings->context;
	endpoint.context_get = settings->context_get;
	endpoint.context_owner = settings->context_owner;
	endpoint.protocol = settings->protocol;
	endpoint.parameters = settings->parameters;
	endpoint.secrets = &server->secrets;
	endpoint.owner = settings->owner;
	endpoint.endpoint_owner = settings->owners ? settings->owners[id] : NULL;
	endpoint.loop = (u8) id;
	endpoint.n_loops = (u8) server->n_loops;
	endpoint.connections_max = settings->connections_max;
	endpoint.greets = true;
	endpoint.retries = settings->retries;

	own->endpoint = quic_endpoint_create (&endpoint);
	own->datagrams = (Datagram *) calloc (QUIC_SERVER_BATCH, sizeof (Datagram));
	own->bytes = (u8 *) malloc (QUIC_SERVER_BATCH * QUIC_DATAGRAM_SIZE_MIN);

	const bool made = own->endpoint && own->datagrams && own->bytes;
	for (size_t i = 0; made && (i < QUIC_SERVER_BATCH); i++) own->datagrams[i].data = own->bytes + (i * QUIC_DATAGRAM_SIZE_MIN);

	return made ? 0 : 1;

}

static DatagramGroup *quic_server_open (QuicServer *server, EventLoop *const *loops, const QuicServerSettings *settings) {

	DatagramGroup *group = NULL;

	const DatagramFilter filter = {
		.mask = QUIC_SERVER_LONG_BIT, .value = 0,
		.position_match = QUIC_SERVER_SHORT_POSITION, .position_other = QUIC_SERVER_LONG_POSITION
	};

	DatagramSettings sockets;
	(void) memset (&sockets, 0, sizeof (DatagramSettings));
	sockets.received = quic_server_received;
	sockets.writable = quic_server_writable;
	sockets.route = quic_server_route;
	sockets.filter = settings->unfiltered ? NULL : &filter;
	sockets.forwarded = settings->forwarded;

	void **owners = (void **) calloc (server->n_loops, sizeof (void *));
	if (owners) {
		for (unsigned int i = 0; i < server->n_loops; i++) owners[i] = &server->loops[i];
		group = datagram_group_create (loops, server->n_loops, settings->address, &sockets, owners);
	}
	free (owners);

	return group;

}

QuicServer *quic_server_create (
	EventLoop *const *loops, const unsigned int n_loops, const QuicServerSettings *settings
) {

	QuicServer *server = (n_loops && (n_loops <= QUIC_SERVER_LOOPS_MAX)) ? (QuicServer *) calloc (1, sizeof (QuicServer)) : NULL;

	if (server) {
		server->n_loops = n_loops;
		server->loops = (QuicServerLoop *) calloc (n_loops, sizeof (QuicServerLoop));

		u8 failed = quic_secrets_init (&server->secrets) || !server->loops;
		for (unsigned int i = 0; !failed && (i < n_loops); i++) failed = quic_server_loop_init (server, i, loops[i], settings);

		// from here on the loops can receive
		DatagramGroup *group = failed ? NULL : quic_server_open (server, loops, settings);
		if (group) __atomic_store_n (&server->group, group, __ATOMIC_RELEASE);

		else {
			quic_server_free (server);
			server = NULL;
		}
	}

	return server;

}

const struct sockaddr_storage *quic_server_address (const QuicServer *server) {

	return datagram_socket_address (datagram_group_socket (server->group, 0));

}

bool quic_server_is_filtered (const QuicServer *server) {

	return datagram_group_is_filtered (server->group);

}

void quic_server_wake (QuicServer *server, const unsigned int loop, const QuicConnection *connection) {

	QuicServerLoop *own = (loop < server->n_loops) ? &server->loops[loop] : NULL;
	if (own && own->endpoint && own->attached) {
		quic_endpoint_wake (own->endpoint, connection);

		// not here: a connection that ends is released, and who calls still has it
		if (!own->working) quic_server_arm (own, quic_server_now ());
	}

}

void quic_server_stats (const QuicServer *server, const unsigned int loop, QuicServerStats *stats) {

	(void) memset (stats, 0, sizeof (QuicServerStats));

	if (loop < server->n_loops) {
		const QuicServerLoop *own = &server->loops[loop];

		datagram_socket_stats (datagram_group_socket (server->group, loop), &stats->socket);
		stats->clocks_failed = __atomic_load_n (&own->clocks_failed, __ATOMIC_RELAXED);
		stats->hellos_dropped = __atomic_load_n (&own->hellos_dropped, __ATOMIC_RELAXED);
		stats->hellos_unopened = __atomic_load_n (&own->hellos_unopened, __ATOMIC_RELAXED);
	}

}

bool quic_server_is_removed (const QuicServer *server) {

	// the sockets go first: only one that receives can attach its loop
	return datagram_group_is_removed (server->group) && !__atomic_load_n (&server->n_attached, __ATOMIC_SEQ_CST);

}

u8 quic_server_delete (QuicServer *server) {

	u8 retval = 1;

	if (server && quic_server_is_removed (server) && !datagram_group_delete (server->group)) {
		quic_server_free (server);
		retval = 0;
	}

	return retval;

}

#pragma endregion
