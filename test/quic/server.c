#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>
#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"
#include "cerver/events/internal.h"
#include "cerver/network/datagram.h"
#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "../handler.h"
#include "../test.h"
#include "quic.h"
#include "side.h"

// a server of QUIC over UDP, with its loops in their threads. A client asks for some bytes with "GET /<count>\r\n", as
// the ones of hq-interop do, and gets them

#define SERVER_TEST_LOOPS_MAX			4
#define SERVER_TEST_CLIENTS_MAX			32
#define SERVER_TEST_BYTES				300000
#define SERVER_TEST_REQUEST				64
#define SERVER_TEST_WAIT				10
#define SERVER_TEST_BURST				40
// so many clients are never all of the same loop
#define SERVER_TEST_SHARED				16
#define SERVER_TEST_TIME				30000000
#define SERVER_TEST_WINDOW				1048576
// what is on its way fits in the socket of a client that is slow
#define SERVER_TEST_WINDOW_SMALL		65536
#define SERVER_TEST_HOME				0x7f000001
#define SERVER_TEST_ELSEWHERE			0x7f000002

static CryptoTlsContext *server_test_context = NULL;
static CryptoTlsContext *server_test_client_context = NULL;

typedef struct ServerWork {

	QuicStream *stream;
	char request[SERVER_TEST_REQUEST];
	size_t length;
	bool asked;
	u64 sent;
	u64 count;
	struct ServerWork *next;

} ServerWork;

// the streams of a connection
typedef struct ServerOwner {

	struct ServerTest *test;
	ServerWork *works;

} ServerOwner;

typedef struct ServerTest {

	QuicServer *server;
	EventLoop *loops[SERVER_TEST_LOOPS_MAX];
	pthread_t threads[SERVER_TEST_LOOPS_MAX];
	void *owners[SERVER_TEST_LOOPS_MAX];
	unsigned int n_loops;
	struct sockaddr_storage address;

	// atomic
	unsigned int opened;
	unsigned int closed;

} ServerTest;

typedef struct ServerClient {

	QuicConnection *connection;
	QuicStream *stream;
	int fd;
	struct sockaddr_storage address;
	u64 asked;
	u64 received;
	// the bytes with which it goes to another port; 0 for never
	u64 moves;
	bool ended;

} ServerClient;

// the calls that find the socket full: the ones that are left, or one of each some; atomic
static unsigned int server_full_left = 0;
static unsigned int server_full_each = 0;
static unsigned int server_full_calls = 0;
// with one loop: what a call did not send is the first thing of the next one, once and in its order; atomic
static bool server_full_watch = false;
static unsigned int server_full_wrong = 0;
static u64 server_full_next = 0;

#ifdef SYS_sendmmsg

static u64 server_datagram_hash (const struct mmsghdr *message) {

	u64 hash = 14695981039346656037ULL;
	const struct iovec *bytes = message->msg_hdr.msg_iov;
	for (size_t i = 0; i < bytes->iov_len; i++) hash = (hash ^ ((const u8 *) bytes->iov_base)[i]) * 1099511628211ULL;

	return hash;

}

// the one of the library too: the kernel of a loopback is never full. A call that is not refused sends only a half
int sendmmsg (int fd, struct mmsghdr *messages, unsigned int count, int flags) {

	const unsigned int each = __atomic_load_n (&server_full_each, __ATOMIC_SEQ_CST);
	const unsigned int call = __atomic_add_fetch (&server_full_calls, 1, __ATOMIC_SEQ_CST);

	bool full = each && !(call % each);
	if (__atomic_load_n (&server_full_left, __ATOMIC_SEQ_CST)) {
		(void) __atomic_sub_fetch (&server_full_left, 1, __ATOMIC_SEQ_CST);
		full = true;
	}

	const bool watch = __atomic_load_n (&server_full_watch, __ATOMIC_SEQ_CST);
	if (watch && server_full_next && (server_datagram_hash (&messages[0]) != server_full_next)) {
		(void) __atomic_add_fetch (&server_full_wrong, 1, __ATOMIC_SEQ_CST);
	}

	int sent = -1;
	if (full) errno = EAGAIN;
	else sent = (int) syscall (SYS_sendmmsg, fd, messages, (each && (count > 1)) ? (count / 2) : count, flags);

	if (watch) {
		const int error = errno;
		const unsigned int left = (sent > 0) ? (unsigned int) sent : 0;
		server_full_next = (left < count) ? server_datagram_hash (&messages[left]) : 0;
		errno = error;
	}

	return sent;

}

#endif

static u8 server_byte (const u64 offset) { return (u8) ((offset * 7) + (offset >> 8)); }

static u64 server_time (void) { return event_clock_nanoseconds () / 1000; }

#pragma region owner

static void *server_opened (void *owner, QuicConnection *connection) {

	(void) connection;

	ServerOwner *own = (ServerOwner *) calloc (1, sizeof (ServerOwner));
	test_check_ptr (own);
	own->test = (ServerTest *) owner;
	(void) __atomic_add_fetch (&own->test->opened, 1, __ATOMIC_SEQ_CST);

	return own;

}

static void server_answer (ServerWork *work) {

	size_t taken = 1;
	while (work->asked && taken && (work->sent < work->count)) {
		u8 bytes[4096];
		size_t length = sizeof (bytes);
		if (length > (work->count - work->sent)) length = (size_t) (work->count - work->sent);
		for (size_t i = 0; i < length; i++) bytes[i] = server_byte (work->sent + i);

		taken = quic_stream_write (work->stream, bytes, length, (work->sent + length) == work->count);
		work->sent += taken;
	}

}

static void server_read (ServerWork *work) {

	const u8 *data = NULL;
	size_t ready = 0;
	while ((ready = quic_stream_peek (work->stream, &data))) {
		for (size_t i = 0; (i < ready) && (work->length < (SERVER_TEST_REQUEST - 1)); i++) {
			work->request[work->length] = (char) data[i];
			work->length += 1;
		}
		quic_stream_read (work->stream, ready);
	}

	if (!work->asked && strchr (work->request, '\n') && !strncmp (work->request, "GET /", 5)) {
		work->count = strtoull (work->request + 5, NULL, 10);
		work->asked = (work->count > 0);
	}

}

static void server_all (ServerOwner *own) {

	for (ServerWork *work = own->works; work; work = work->next) {
		server_read (work);
		server_answer (work);
	}

}

static void server_readable (void *owner, QuicConnection *connection) {

	ServerOwner *own = (ServerOwner *) owner;

	QuicStream *stream = NULL;
	while ((stream = quic_streams_accept (&connection->streams))) {
		ServerWork *work = (ServerWork *) calloc (1, sizeof (ServerWork));
		test_check_ptr (work);
		work->stream = stream;
		work->next = own->works;
		own->works = work;
	}

	server_all (own);

}

static void server_writable (void *owner, QuicConnection *connection) {

	(void) connection;
	server_all ((ServerOwner *) owner);

}

static void server_closed (void *owner, const u64 error, const bool application) {

	(void) error;
	(void) application;

	ServerOwner *own = (ServerOwner *) owner;
	(void) __atomic_add_fetch (&own->test->closed, 1, __ATOMIC_SEQ_CST);

	ServerWork *work = own->works;
	while (work) {
		ServerWork *next = work->next;
		free (work);
		work = next;
	}
	free (own);

}

#pragma endregion

#pragma region base

static struct sockaddr_storage server_address (const u32 host, const u16 port) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	struct sockaddr_in *four = (struct sockaddr_in *) &address;
	four->sin_family = AF_INET;
	four->sin_addr.s_addr = htonl (host);
	four->sin_port = htons (port);

	return address;

}

static u64 server_test_window = SERVER_TEST_WINDOW;

static void server_parameters (QuicParameters *parameters) {

	quic_parameters_init (parameters);
	parameters->idle_timeout = 30000;
	parameters->data = server_test_window;
	parameters->stream_data_bidi_local = SERVER_TEST_WINDOW;
	parameters->stream_data_bidi_remote = SERVER_TEST_WINDOW;
	parameters->stream_data_uni = SERVER_TEST_WINDOW;
	parameters->streams_bidi = QUIC_TEST_STREAMS;
	parameters->streams_uni = QUIC_TEST_STREAMS;
	quic_parameters_mark (parameters, QUIC_PARAMETER_IDLE_TIMEOUT);
	quic_parameters_mark (parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_UNI);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAMS_BIDI);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAMS_UNI);

}

// the rings that this process has open, as the kernel says it
static unsigned int server_rings (void) {

	unsigned int count = 0;
	for (int fd = 0; fd < 1024; fd++) {
		char path[64];
		char name[128] = { 0 };
		(void) snprintf (path, sizeof (path), "/proc/self/fd/%d", fd);
		if ((readlink (path, name, sizeof (name) - 1) > 0) && strstr (name, "io_uring")) count += 1;
	}

	return count;

}

// the loops that ended; atomic
static unsigned int server_ended = 0;

static void *server_thread (void *loop_ptr) {

	event_loop_run ((EventLoop *) loop_ptr);
	(void) __atomic_add_fetch (&server_ended, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

// the loops already run when the server is made
static bool server_test_early = false;

static void server_threads (ServerTest *test) {

	for (unsigned int i = 0; i < test->n_loops; i++) {
		test_check_int_eq (pthread_create (&test->threads[i], NULL, server_thread, test->loops[i]), 0, NULL);
	}

}

// returns false when the backend is not here, and nobody asked for it
static bool server_start (
	ServerTest *test, const CerverEventsBackend backend, const unsigned int n_loops, QuicServerSettings *settings
) {

	(void) memset (test, 0, sizeof (ServerTest));
	__atomic_store_n (&server_ended, 0, __ATOMIC_SEQ_CST);
	test->n_loops = n_loops;

	bool available = true;
	for (unsigned int i = 0; available && (i < n_loops); i++) {
		test->loops[i] = event_loop_create_alone (backend);
		test->owners[i] = test;
		available = (test->loops[i] != NULL);
		if (available && (backend != CERVER_EVENTS_BACKEND_AUTO)) test_check_unsigned_eq (test->loops[i]->backend->type, backend, NULL);
	}

	if (available) {
		if (backend == CERVER_EVENTS_BACKEND_URING) test_check_true (server_rings () >= n_loops);

		QuicParameters parameters;
		server_parameters (&parameters);

		const struct sockaddr_storage own = server_address (SERVER_TEST_HOME, 0);
		if (!settings->address) settings->address = &own;
		settings->context = server_test_context;
		settings->parameters = &parameters;
		settings->owner.opened = server_opened;
		settings->owner.readable = server_readable;
		settings->owner.writable = server_writable;
		settings->owner.closed = server_closed;
		settings->owners = test->owners;

		if (server_test_early) server_threads (test);
		test->server = quic_server_create (test->loops, n_loops, settings);
		test_check_ptr (test->server);
		test->address = *quic_server_address (test->server);
		if (settings->address == &own) settings->address = NULL;

		if (!server_test_early) server_threads (test);
	}

	else {
		test_check_true ((backend == CERVER_EVENTS_BACKEND_URING) && !test_backend_is (TEST_BACKEND_URING));
		for (unsigned int i = 0; i < n_loops; i++) if (test->loops[i]) event_loop_delete (test->loops[i]);
		(void) printf ("\t\tskipped: this kernel gives no ring\n");
	}

	return available;

}

static void server_end (ServerTest *test) {

	test_check_true (quic_server_is_removed (test->server));
	test_check_unsigned_eq (quic_server_delete (test->server), 0, NULL);
	for (unsigned int i = 0; i < test->n_loops; i++) event_loop_delete (test->loops[i]);
	test_check_unsigned_eq (test->opened, test->closed, "an owner was not told of the end of its connection");

}

static u64 server_count (const ServerTest *test, const size_t field) {

	u64 count = 0;
	for (unsigned int i = 0; i < test->n_loops; i++) {
		QuicServerStats stats;
		quic_server_stats (test->server, i, &stats);
		u64 value = 0;
		(void) memcpy (&value, (const u8 *) &stats + field, sizeof (value));
		count += value;
	}

	return count;

}

#define server_total(test, field) server_count (test, offsetof (QuicServerStats, field))

#pragma endregion

#pragma region client

static u8 server_client_id (void *owner, QuicConnectionId *id, u8 *token) {

	static u32 counter = 0;
	counter += 1;

	(void) owner;
	(void) memset (id, 0, sizeof (QuicConnectionId));
	id->length = QUIC_TEST_ID_LENGTH;
	id->bytes[0] = 6;
	(void) memcpy (id->bytes + 4, &counter, sizeof (counter));
	(void) memset (token, 0, QUIC_RESET_TOKEN_SIZE);
	(void) memcpy (token, &counter, sizeof (counter));

	return 0;

}

static void server_client_open (ServerClient *client, const u32 host) {

	const struct sockaddr_storage address = server_address (host, 0);

	client->fd = socket (AF_INET, SOCK_DGRAM, 0);
	test_check_true (client->fd >= 0);
	test_check_int_eq (fcntl (client->fd, F_SETFL, O_NONBLOCK), 0, NULL);
	test_check_int_eq (bind (client->fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);

	socklen_t size = sizeof (struct sockaddr_storage);
	(void) memset (&client->address, 0, sizeof (struct sockaddr_storage));
	test_check_int_eq (getsockname (client->fd, (struct sockaddr *) &client->address, &size), 0, NULL);

}

static void server_client_start (ServerClient *client, const ServerTest *test, const u64 asked) {

	static u32 counter = 0;
	counter += 1;

	(void) memset (client, 0, sizeof (ServerClient));
	client->asked = asked;
	server_client_open (client, SERVER_TEST_HOME);

	QuicParameters parameters;
	server_parameters (&parameters);

	u8 own[QUIC_TEST_ID_LENGTH] = { 5 };
	(void) memcpy (own + 4, &counter, sizeof (counter));
	// its bytes do not say a loop, as the ones of any client
	u8 original[QUIC_TEST_ID_LENGTH + 2];
	for (size_t i = 0; i < sizeof (original); i++) original[i] = (u8) (counter * (37 + i));

	const QuicIdsOwner ids = { NULL, server_client_id, NULL };
	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = server_test_client_context;
	options.parameters = &parameters;
	options.server_name = QUIC_TEST_SERVER_NAME;
	options.peer = test->address;
	options.local = client->address;
	options.ids = &ids;
	test_check_unsigned_eq (quic_connection_id_set (&options.own_id, own, sizeof (own)), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&options.original_id, original, sizeof (original)), 0, NULL);

	client->connection = quic_connection_create (&options);
	test_check_ptr (client->connection);

}

static void server_client_end (ServerClient *client) {

	quic_connection_delete (client->connection);
	(void) close (client->fd);

}

static void server_client_ask (ServerClient *client) {

	if (!client->stream && (client->connection->state >= QUIC_CONNECTION_STATE_COMPLETE) && quic_connection_is_open (client->connection)) {
		client->stream = quic_streams_open (&client->connection->streams, true);
		test_check_ptr (client->stream);

		char request[SERVER_TEST_REQUEST];
		const int length = snprintf (request, sizeof (request), "GET /%llu\r\n", (unsigned long long) client->asked);
		test_check_true (quic_stream_write (client->stream, (const u8 *) request, (size_t) length, true) == (size_t) length);
	}

}

static void server_client_take (ServerClient *client) {

	const u8 *data = NULL;
	size_t ready = 0;
	while (client->stream && !client->ended && (ready = quic_stream_peek (client->stream, &data))) {
		bool same = true;
		for (size_t i = 0; i < ready; i++) same = same && (data[i] == server_byte (client->received + i));
		test_check (same, "the bytes of the server are other ones");
		client->received += ready;
		quic_stream_read (client->stream, ready);
	}

	if (client->stream && !client->ended && (client->received == client->asked)) {
		quic_stream_release (client->stream);
		client->ended = true;
	}

}

static void server_client_send (ServerClient *client) {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));
	datagram.data = bytes;

	while (quic_connection_send (client->connection, &datagram, sizeof (bytes), server_time ())) {
		(void) sendto (
			client->fd, bytes, datagram.length, 0, (const struct sockaddr *) &datagram.peer, sizeof (struct sockaddr_in)
		);
	}

}

static void server_client_step (ServerClient *client) {

	u8 bytes[2048];
	Datagram datagram;
	(void) memset (&datagram, 0, sizeof (Datagram));

	// a few each time: the other clients also have their turn
	for (unsigned int i = 0; i < 32; i++) {
		socklen_t size = sizeof (struct sockaddr_storage);
		const ssize_t length = recvfrom (client->fd, bytes, sizeof (bytes), 0, (struct sockaddr *) &datagram.peer, &size);
		if (length <= 0) break;

		datagram.data = bytes;
		datagram.length = (size_t) length;
		datagram.local = client->address;
		quic_connection_receive (client->connection, &datagram, server_time ());
	}

	quic_connection_expire (client->connection, server_time ());
	server_client_ask (client);
	server_client_take (client);
	server_client_send (client);

}

// a client that moves on purpose, with another id of its server; it waits until the server has one more of its own
static void server_client_move (ServerClient *client, const u32 host) {

	QuicConnection *connection = client->connection;
	(void) close (client->fd);
	server_client_open (client, host);
	connection->path->local = client->address;

	const u64 last = connection->path->id_sequence;
	test_check_true (quic_ids_take (&connection->ids, &connection->path->id, &connection->path->id_sequence));
	connection->peer_id = connection->path->id;
	connection->peer_sequence = connection->path->id_sequence;
	test_check_unsigned_eq (quic_ids_leave (&connection->ids, last), 0, NULL);
	test_check_unsigned_eq (quic_connection_ping (connection), 0, NULL);

}

// until each client has some bytes, or its end when it is 0
static void server_run (ServerClient *clients, const size_t count, const u64 wanted) {

	const u64 end = server_time () + ((u64) SERVER_TEST_TIME * test_time_scale ());

	bool done = false;
	while (!done) {
		struct pollfd fds[SERVER_TEST_CLIENTS_MAX];
		for (size_t i = 0; i < count; i++) {
			fds[i].fd = clients[i].fd;
			fds[i].events = POLLIN;
		}

		u64 next = server_time () + (SERVER_TEST_WAIT * 1000);
		for (size_t i = 0; i < count; i++) {
			const u64 deadline = quic_connection_deadline (clients[i].connection);
			if (deadline < next) next = deadline;
		}
		const u64 now = server_time ();
		(void) poll (fds, (nfds_t) count, (next > now) ? (int) ((next - now + 999) / 1000) : 0);

		done = true;
		for (size_t i = 0; i < count; i++) {
			server_client_step (&clients[i]);

			if (clients[i].moves && (clients[i].received >= clients[i].moves)) {
				clients[i].moves = 0;
				server_client_move (&clients[i], SERVER_TEST_HOME);
			}

			done = done && (wanted ? (clients[i].received >= wanted) : !quic_connection_is_open (clients[i].connection));
		}

		if (!done && (server_time () > end)) {
			for (size_t i = 0; i < count; i++) (void) fprintf (
				stderr, "client %zu: state %d, error %llu, %llu of %llu\n", i, (int) clients[i].connection->state,
				(unsigned long long) clients[i].connection->error, (unsigned long long) clients[i].received,
				(unsigned long long) clients[i].asked
			);
			test_check (false, "the clients did not end");
		}
	}

}

// the clients read until every loop ended: a socket of theirs that is full would lose the close
static void server_finish (ServerTest *test, ServerClient *clients, const size_t count) {

	for (unsigned int i = 0; i < test->n_loops; i++) event_loop_finish (test->loops[i]);

	while (count && (__atomic_load_n (&server_ended, __ATOMIC_SEQ_CST) < test->n_loops)) {
		for (size_t i = 0; i < count; i++) server_client_step (&clients[i]);
	}

	for (unsigned int i = 0; i < test->n_loops; i++) test_check_int_eq (pthread_join (test->threads[i], NULL), 0, NULL);

}

#pragma endregion

#pragma region tests

static void test_server_route (void) {

	u8 data[32] = { 0x40, 2 };
	test_check_int_eq (quic_server_route (data, sizeof (data), 4), 2, NULL);
	test_check_int_eq (quic_server_route (data, sizeof (data), 2), DATAGRAM_ROUTE_NONE, NULL);
	test_check_int_eq (quic_server_route (data, 6, 4), DATAGRAM_ROUTE_NONE, NULL);
	test_check_int_eq (quic_server_route (data, 0, 4), DATAGRAM_ROUTE_NONE, NULL);

	data[0] = 0xe0;
	data[5] = QUIC_ENDPOINT_ID_SIZE;
	data[6] = 3;
	test_check_int_eq (quic_server_route (data, sizeof (data), 4), 3, NULL);

	// an id that the client chose
	data[5] = 8;
	test_check_int_eq (quic_server_route (data, sizeof (data), 4), DATAGRAM_ROUTE_NONE, NULL);

}

static void server_check_download (
	const CerverEventsBackend backend, const unsigned int n_loops, const size_t count, QuicServerSettings *settings
) {

	ServerTest test;
	if (server_start (&test, backend, n_loops, settings)) {
		ServerClient clients[SERVER_TEST_CLIENTS_MAX];
		for (size_t i = 0; i < count; i++) server_client_start (&clients[i], &test, SERVER_TEST_BYTES);

		// the kernel gives a client to the same loop until its port changes: then its datagrams go through the mailboxes
		if (settings->unfiltered) for (size_t i = 0; i < count; i++) clients[i].moves = SERVER_TEST_BYTES / 4;

		server_run (clients, count, SERVER_TEST_BYTES);
		test_check_unsigned_eq (__atomic_load_n (&test.opened, __ATOMIC_SEQ_CST), count, NULL);

		for (size_t i = 0; i < count; i++) test_check_true (clients[i].connection->retried == settings->retries);

		const u64 forwarded = server_total (&test, socket.forwarded);
		if (n_loops == 1) test_check_true (!forwarded);

		else if (settings->unfiltered) {
			test_check_false (quic_server_is_filtered (test.server));
			test_check_true (forwarded > 0);
		}

		// each datagram goes to its loop, without the mailboxes
		else {
			test_check_true (quic_server_is_filtered (test.server));
			test_check_true (!forwarded);

			// the ids of the clients say no loop: the kernel shares them
			unsigned int busy = 0;
			for (unsigned int i = 0; i < n_loops; i++) {
				QuicServerStats stats;
				quic_server_stats (test.server, i, &stats);
				if (stats.socket.received) busy += 1;
			}
			if (count >= SERVER_TEST_SHARED) test_check_true (busy > 1);
		}
		test_check_true (!server_total (&test, clocks_failed));

		server_finish (&test, clients, count);
		server_run (clients, count, 0);
		for (size_t i = 0; i < count; i++) {
			test_check_true (clients[i].connection->closed_by_peer);
			test_check_true (clients[i].connection->error == QUIC_ERROR_NONE);
			server_client_end (&clients[i]);
		}
		server_end (&test);
	}

}

static void test_server_download (const CerverEventsBackend backend) {

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	server_check_download (backend, 1, 1, &settings);
	server_check_download (backend, 2, 8, &settings);
	server_check_download (backend, 4, 16, &settings);

	server_test_early = true;
	server_check_download (backend, 4, 16, &settings);
	server_test_early = false;

}

// without the filter of the kernel the datagrams go through the mailboxes, also when they are full
static void test_server_mailbox (const CerverEventsBackend backend) {

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	settings.unfiltered = true;

	// with a small window the server can not send all of it before it knows & proves the new port of a client: its close
	// would go to the last one, or would not fit in what an address that is not proved can get
	server_test_window = SERVER_TEST_WINDOW_SMALL;
	server_check_download (backend, 4, 16, &settings);

	settings.forwarded = 1;
	server_check_download (backend, 4, 16, &settings);
	server_test_window = SERVER_TEST_WINDOW;

}

// a mailbox that is full loses what does not fit, and the loop goes on: the loops run here, one step at a time
static void test_server_mailbox_full (void) {

	EventLoop *loops[2] = { NULL, NULL };
	for (unsigned int i = 0; i < 2; i++) {
		loops[i] = event_loop_create_alone (CERVER_EVENTS_BACKEND_EPOLL);
		test_check_ptr (loops[i]);
	}

	QuicParameters parameters;
	server_parameters (&parameters);
	const struct sockaddr_storage address = server_address (SERVER_TEST_HOME, 0);

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	settings.address = &address;
	settings.context = server_test_context;
	settings.parameters = &parameters;
	settings.owner.opened = server_opened;
	settings.owner.closed = server_closed;
	settings.unfiltered = true;
	settings.forwarded = 1;

	QuicServer *server = quic_server_create (loops, 2, &settings);
	test_check_ptr (server);
	for (unsigned int i = 0; i < 2; i++) (void) event_loop_step (loops[i], 0);

	// the kernel gives all of them to one loop, and half are of the other one
	const struct sockaddr_storage to = *quic_server_address (server);
	const int fd = socket (AF_INET, SOCK_DGRAM, 0);
	test_check_true (fd >= 0);
	for (unsigned int i = 0; i < SERVER_TEST_BURST; i++) {
		u8 bytes[40] = { 0x40, (u8) (i % 2), 1, 2, 3 };
		test_check_true (sendto (
			fd, bytes, sizeof (bytes), 0, (const struct sockaddr *) &to, sizeof (struct sockaddr_in)
		) == (ssize_t) sizeof (bytes));
	}

	u64 received = 0, forwarded = 0, dropped = 0;
	for (unsigned int step = 0; step < 8; step++) (void) event_loop_step (loops[step % 2], 10);
	for (unsigned int i = 0; i < 2; i++) {
		QuicServerStats stats;
		quic_server_stats (server, i, &stats);
		received += stats.socket.received;
		forwarded += stats.socket.forwarded;
		dropped += stats.socket.dropped;
	}
	test_check_true (forwarded > 0);
	test_check_true (dropped > 0);
	test_check_true ((forwarded + dropped) == (SERVER_TEST_BURST / 2));
	test_check_true (received == ((SERVER_TEST_BURST / 2) + forwarded));

	(void) close (fd);
	for (unsigned int i = 0; i < 2; i++) event_loop_finish (loops[i]);
	for (unsigned int i = 0; i < 2; i++) event_loop_run (loops[i]);
	test_check_unsigned_eq (quic_server_delete (server), 0, NULL);
	for (unsigned int i = 0; i < 2; i++) event_loop_delete (loops[i]);

}

static void test_server_retry (const CerverEventsBackend backend) {

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	settings.retries = true;
	server_check_download (backend, 2, 4, &settings);

}

// a new port, and then a new address, in the middle of a download
static void test_server_moves (const CerverEventsBackend backend) {

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	const struct sockaddr_storage address = server_address (INADDR_ANY, 0);
	settings.address = &address;

	ServerTest test;
	if (server_start (&test, backend, 4, &settings)) {
		((struct sockaddr_in *) &test.address)->sin_addr.s_addr = htonl (SERVER_TEST_HOME);

		ServerClient client;
		server_client_start (&client, &test, SERVER_TEST_BYTES * 10);
		server_run (&client, 1, SERVER_TEST_BYTES);
		server_client_move (&client, SERVER_TEST_HOME);
		server_run (&client, 1, SERVER_TEST_BYTES * 4);
		server_client_move (&client, SERVER_TEST_ELSEWHERE);
		server_run (&client, 1, SERVER_TEST_BYTES * 10);
		test_check_unsigned_eq (__atomic_load_n (&test.opened, __ATOMIC_SEQ_CST), 1, NULL);

		server_finish (&test, &client, 1);
		server_run (&client, 1, 0);
		server_client_end (&client);
		server_end (&test);
	}

}

// a socket that is full many times: nothing of what waits is lost or sent twice, and the closes also leave
static void test_server_blocked (const CerverEventsBackend backend) {

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));

	ServerTest test;
	if (server_start (&test, backend, 1, &settings)) {
		server_full_next = 0;
		__atomic_store_n (&server_full_watch, true, __ATOMIC_SEQ_CST);
		__atomic_store_n (&server_full_each, 3, __ATOMIC_SEQ_CST);

		ServerClient clients[2];
		for (size_t i = 0; i < 2; i++) server_client_start (&clients[i], &test, SERVER_TEST_BYTES * 4);
		server_run (clients, 2, SERVER_TEST_BYTES * 4);
		test_check_true (server_total (&test, socket.blocked) > 0);

		__atomic_store_n (&server_full_each, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n (&server_full_left, 5, __ATOMIC_SEQ_CST);
		server_finish (&test, clients, 2);
		test_check_unsigned_eq (__atomic_load_n (&server_full_left, __ATOMIC_SEQ_CST), 0, NULL);

		server_run (clients, 2, 0);
		for (size_t i = 0; i < 2; i++) {
			test_check_true (clients[i].connection->closed_by_peer);
			server_client_end (&clients[i]);
		}
		server_end (&test);

		__atomic_store_n (&server_full_watch, false, __ATOMIC_SEQ_CST);
		test_check_unsigned_eq (server_full_wrong, 0, "a datagram was lost, or sent twice, when the socket was full");

		// a socket that never is written does not stop the end
		if (server_start (&test, backend, 1, &settings)) {
			ServerClient client;
			server_client_start (&client, &test, SERVER_TEST_BYTES);
			server_run (&client, 1, SERVER_TEST_BYTES);
			__atomic_store_n (&server_full_each, 1, __ATOMIC_SEQ_CST);
			server_finish (&test, NULL, 0);
			__atomic_store_n (&server_full_each, 0, __ATOMIC_SEQ_CST);
			server_client_end (&client);
			server_end (&test);
		}
	}

}

// the end in the middle of a download: the client knows it at once
static void test_server_stop (const CerverEventsBackend backend) {

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));

	server_test_window = SERVER_TEST_WINDOW_SMALL;

	ServerTest test;
	if (server_start (&test, backend, 2, &settings)) {
		ServerClient clients[4];
		for (size_t i = 0; i < 4; i++) server_client_start (&clients[i], &test, SERVER_TEST_BYTES * 1000);
		server_run (clients, 4, SERVER_TEST_BYTES);
		server_finish (&test, clients, 4);

		const u64 start = server_time ();
		server_run (clients, 4, 0);
		test_check_true ((server_time () - start) < (2000000 * (u64) test_time_scale ()));
		for (size_t i = 0; i < 4; i++) {
			test_check_true (clients[i].connection->closed_by_peer);
			test_check_true (clients[i].received < clients[i].asked);
			server_client_end (&clients[i]);
		}
		server_end (&test);
	}

	server_test_window = SERVER_TEST_WINDOW;

	// one that never received anything
	if (server_start (&test, backend, 2, &settings)) {
		server_finish (&test, NULL, 0);
		server_end (&test);
	}

}

#pragma endregion

static void server_contexts (const TestCertificates *certificates, const char *alpn) {

	TlsSettings *server = quic_test_server_settings (certificates);
	TlsSettings *client = quic_test_client_settings (certificates);
	if (alpn) test_check_unsigned_eq (tls_settings_set_alpn (server, alpn), 0, NULL);
	server_test_context = quic_test_context (server, true);
	server_test_client_context = quic_test_context (client, false);
	tls_settings_delete (server);
	tls_settings_delete (client);

}

static void server_contexts_end (void) {

	cerver_crypto_provider_tls_context_release (server_test_context);
	cerver_crypto_provider_tls_context_release (server_test_client_context);

}

void quic_test_serve (const TestCertificates *certificates, const char *port) {

	sigset_t signals;
	(void) sigemptyset (&signals);
	(void) sigaddset (&signals, SIGTERM);
	(void) sigaddset (&signals, SIGINT);
	(void) pthread_sigmask (SIG_BLOCK, &signals, NULL);

	server_contexts (certificates, "hq-interop");

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	const struct sockaddr_storage address = server_address (INADDR_ANY, (u16) atoi (port));
	settings.address = &address;
	settings.retries = (getenv ("QUIC_SERVE_RETRY") != NULL);

	ServerTest test;
	test_check_true (server_start (&test, CERVER_EVENTS_BACKEND_AUTO, SERVER_TEST_LOOPS_MAX, &settings));
	(void) printf ("serving %s\n", certificates->authority);
	(void) fflush (stdout);

	int received = 0;
	(void) sigwait (&signals, &received);
	server_finish (&test, NULL, 0);
	(void) printf (
		"%u connections, %llu datagrams, %llu forwarded\n", test.opened,
		(unsigned long long) server_total (&test, socket.received), (unsigned long long) server_total (&test, socket.forwarded)
	);
	server_end (&test);
	server_contexts_end ();

}

void quic_tests_server (const TestCertificates *certificates) {

	(void) printf ("Testing QUIC server...\n");

	if (quic_provider_available ()) {
		server_contexts (certificates, NULL);

		test_run (test_server_route);
		test_run (test_server_mailbox_full);

		const CerverEventsBackend backends[] = { CERVER_EVENTS_BACKEND_EPOLL, CERVER_EVENTS_BACKEND_URING };
		for (size_t i = 0; i < (sizeof (backends) / sizeof (backends[0])); i++) {
			(void) printf ("\t%s\n", i ? "io_uring" : "epoll");
			test_server_download (backends[i]);
			test_server_mailbox (backends[i]);
			test_server_retry (backends[i]);
			test_server_moves (backends[i]);
			test_server_blocked (backends[i]);
			test_server_stop (backends[i]);
		}

		server_contexts_end ();
	}

}
