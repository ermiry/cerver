#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/auth/auth.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/report.h>
#include <cerver/core/start.h>
#include <cerver/handler/events.h>
#include <cerver/network/network.h>

#include "../test.h"
#include <app/auth.h>

// a TCP cerver in the same process that listens in more than one address, with POLL and THREADS:
// - each connection has the id of its listener, also while it is on hold, and each listener counts its own
// - a port 0 gets a free one in every listener, that can be read when the cerver has started
// - the start is all or nothing, and it fails with the error of the listener that failed
// - a listener without fds rejects its own connections
// - a stop closes every listener, from another thread and from a signal handler

#define LISTENERS_NAME					"listeners-cerver"
#define LISTENERS_ADDRESS				"127.0.0.1"
#define LISTENERS_OTHER_ADDRESS			"127.0.0.2"
#define LISTENERS_MAPPED_ADDRESS		"::ffff:127.0.0.1"
#define LISTENERS_IPV6_ADDRESS			"::1"
#define LISTENERS_ANY_ADDRESS			"0.0.0.0"
#define LISTENERS_IPV6_ANY_ADDRESS		"::"
#define LISTENERS_INVALID_ADDRESS		"127.0.0.256"

#define LISTENERS_THREADS				16
#define LISTENERS_POLL_TIMEOUT			60000
#define LISTENERS_JOIN_SECONDS			8
#define LISTENERS_RECEIVE_SECONDS		8

#define LISTENERS_MAX					48
#define LISTENERS_MANY					40
#define LISTENERS_CONNECTIONS			12
#define LISTENERS_AUTH_TRIES			1
#define LISTENERS_STOP_SIGNAL			SIGUSR1

typedef struct ListenersCerver {

	Cerver *cerver;

	pthread_t thread;
	u8 start_result;

} ListenersCerver;

static unsigned int started = 0;
static unsigned int connected[LISTENERS_MAX] = { 0 };
static unsigned int on_hold[LISTENERS_MAX] = { 0 };

static Cerver *signal_cerver = NULL;

static void listeners_counters_reset (void) {

	started = 0;
	(void) memset (connected, 0, sizeof (connected));
	(void) memset (on_hold, 0, sizeof (on_hold));

}

#pragma region cerver

static void *listeners_started_event (void *event_data_ptr) {

	test_counter_add (&started);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

// counts the connection in the listener that accepted it
static void *listeners_connection_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	const u32 listener_id = connection_get_listener (event_data->connection);
	test_check (listener_id < LISTENERS_MAX, "an unknown listener");

	test_counter_add (&((unsigned int *) event_data->action_args)[listener_id]);

	cerver_event_data_delete (event_data);

	return NULL;

}

static Cerver *listeners_cerver_create (
	const u16 port, const CerverHandlerType handler_type
) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_CUSTOM, LISTENERS_NAME,
		port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	test_check_unsigned_eq (cerver_set_bind_address (cerver, LISTENERS_ADDRESS), 0, NULL);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, LISTENERS_THREADS);
	cerver_set_handler_type (cerver, handler_type);

	// a stop has to wake up the poll (), it does not wait for its timeout
	cerver_set_poll_time_out (cerver, LISTENERS_POLL_TIMEOUT);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_STARTED,
		listeners_started_event, NULL, NULL,
		false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED,
		listeners_connection_event, connected, NULL,
		false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_ON_HOLD_CONNECTED,
		listeners_connection_event, on_hold, NULL,
		false, false
	);

	return cerver;

}

static void *listeners_cerver_thread (void *listeners_ptr) {

	ListenersCerver *listeners = (ListenersCerver *) listeners_ptr;

	listeners->start_result = cerver_start (listeners->cerver);

	return NULL;

}

static void listeners_cerver_start (ListenersCerver *listeners, Cerver *cerver) {

	listeners->cerver = cerver;
	listeners->start_result = 0;

	test_check_int_eq (
		pthread_create (&listeners->thread, NULL, listeners_cerver_thread, listeners), 0, NULL
	);

	test_check_unsigned_eq (
		test_wait_counter (&started, 1, TEST_WAIT_SECONDS), 1, "the cerver did not start"
	);

}

static void listeners_cerver_join (ListenersCerver *listeners) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += LISTENERS_JOIN_SECONDS;

	test_check_int_eq (
		pthread_timedjoin_np (listeners->thread, NULL, &deadline), 0, "cerver_start () did not return"
	);

	test_check_unsigned_eq (listeners->start_result, 0, NULL);

}

static void listeners_cerver_stop (ListenersCerver *listeners) {

	test_check_unsigned_eq (cerver_shutdown (listeners->cerver), 0, NULL);

	listeners_cerver_join (listeners);

	test_check_unsigned_eq (cerver_teardown (listeners->cerver), 0, NULL);

}

// a cerver that can not open one of its listeners does not start
static void listeners_cerver_start_failed (Cerver *cerver, const int error) {

	test_check_unsigned_eq (cerver_start (cerver), 1, "the cerver started without one of its listeners");
	test_check_int_eq (errno, error, "the start did not return with the error of the listener");
	test_check_unsigned_eq (started, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static u32 listeners_add (Cerver *cerver, const char *address, const u16 port) {

	u32 listener_id = 0;
	test_check_unsigned_eq (cerver_listener_add (cerver, address, port, &listener_id), 0, NULL);
	test_check_unsigned_eq (cerver_get_n_listeners (cerver), listener_id + 1, NULL);

	return listener_id;

}

#pragma endregion

#pragma region sockets

static int listeners_socket (const char *address, const u16 port, struct sockaddr_storage *parsed) {

	test_check_unsigned_eq (network_parse_address (address, port, parsed), 0, NULL);

	const int sock_fd = socket (parsed->ss_family, SOCK_STREAM, 0);
	test_check (sock_fd >= 0, "failed to create a socket");

	return sock_fd;

}

static void listeners_connect_socket (const int sock_fd, const struct sockaddr_storage *parsed) {

	test_check_int_eq (
		connect (sock_fd, (const struct sockaddr *) parsed, sock_address_size (parsed)), 0,
		"failed to connect to a listener"
	);

}

static int listeners_connect (const char *address, const u16 port) {

	struct sockaddr_storage parsed;
	const int sock_fd = listeners_socket (address, port, &parsed);

	listeners_connect_socket (sock_fd, &parsed);

	return sock_fd;

}

// returns 0 on success, or the errno
static int listeners_bind (const int sock_fd, const struct sockaddr_storage *parsed) {

	return bind (sock_fd, (const struct sockaddr *) parsed, sock_address_size (parsed)) ? errno : 0;

}

// takes a free port, returns its socket
static int listeners_take_port (u16 *port) {

	struct sockaddr_storage parsed;
	const int sock_fd = listeners_socket (LISTENERS_ADDRESS, 0, &parsed);

	test_check_int_eq (listeners_bind (sock_fd, &parsed), 0, NULL);
	test_check_int_eq (listen (sock_fd, 1), 0, NULL);

	struct sockaddr_in bound;
	socklen_t length = sizeof (struct sockaddr_in);
	test_check_int_eq (getsockname (sock_fd, (struct sockaddr *) &bound, &length), 0, NULL);
	*port = ntohs (bound.sin_port);

	return sock_fd;

}

static u16 listeners_free_port (void) {

	static u16 last_port = 0;

	// the kernel can give the same port again
	u16 port = 0;
	do {
		(void) close (listeners_take_port (&port));
	} while (port == last_port);

	last_port = port;

	return port;

}

// nothing listens in the port anymore
static void listeners_check_closed (const char *address, const u16 port) {

	struct sockaddr_storage parsed;
	const int sock_fd = listeners_socket (address, port, &parsed);

	test_check_int_eq (
		connect (sock_fd, (const struct sockaddr *) &parsed, sock_address_size (&parsed)), -1,
		"a listener is still open"
	);

	test_check_int_eq (errno, ECONNREFUSED, NULL);

	(void) close (sock_fd);

}

// connects and waits until the cerver registered the connection in its listener
static int listeners_connect_and_check (
	const Cerver *cerver, const char *address, const u32 listener_id
) {

	const u64 accepted = cerver_listener_get_accepted (cerver, listener_id);

	const int sock_fd = listeners_connect (address, cerver_listener_get_port (cerver, listener_id));

	const unsigned int expected = (unsigned int) accepted + 1;
	test_check_unsigned_eq (
		test_wait_counter (&connected[listener_id], expected, TEST_WAIT_SECONDS), expected,
		"the connection does not have the id of its listener"
	);

	test_check (cerver_listener_get_accepted (cerver, listener_id) == (accepted + 1), NULL);

	return sock_fd;

}

#pragma endregion

#pragma region tests

static void test_listeners_add (void) {

	listeners_counters_reset ();

	const u16 port = listeners_free_port ();
	Cerver *cerver = listeners_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	test_check_unsigned_eq (cerver_get_n_listeners (cerver), 1, NULL);
	test_check_unsigned_eq (cerver_listener_get_port (cerver, CERVER_LISTENER_MAIN), port, NULL);

	u32 listener_id = LISTENERS_MAX;
	test_check_unsigned_eq (cerver_listener_add (cerver, LISTENERS_INVALID_ADDRESS, 0, &listener_id), 1, NULL);
	test_check_unsigned_eq (cerver_listener_add (NULL, NULL, 0, &listener_id), 1, NULL);
	test_check_unsigned_eq (listener_id, LISTENERS_MAX, "a listener that failed set its id");
	test_check_unsigned_eq (cerver_get_n_listeners (cerver), 1, NULL);

	test_check_unsigned_eq (cerver_listener_add (cerver, NULL, port, NULL), 0, NULL);
	test_check_unsigned_eq (listeners_add (cerver, LISTENERS_OTHER_ADDRESS, 0), 2, NULL);

	// before the start they have the ports that were asked for
	test_check_unsigned_eq (cerver_listener_get_port (cerver, 1), port, NULL);
	test_check_unsigned_eq (cerver_listener_get_port (cerver, 2), 0, NULL);

	test_check_unsigned_eq (cerver_listener_get_port (cerver, LISTENERS_MAX), 0, NULL);
	test_check (!cerver_listener_get_accepted (cerver, LISTENERS_MAX), NULL);
	test_check_unsigned_eq (cerver_get_n_listeners (NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_get_port (NULL, CERVER_LISTENER_MAIN), 0, NULL);
	test_check (!cerver_listener_get_accepted (NULL, CERVER_LISTENER_MAIN), NULL);
	test_check_unsigned_eq (connection_get_listener (NULL), CERVER_LISTENER_MAIN, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void test_listeners_ports (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (listeners_free_port (), handler_type);
	const u16 port = listeners_free_port ();
	const u32 second = listeners_add (cerver, LISTENERS_ADDRESS, port);
	const u32 third = listeners_add (cerver, LISTENERS_OTHER_ADDRESS, port);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	test_check_unsigned_eq (cerver_listener_get_port (cerver, second), port, NULL);
	test_check_unsigned_eq (cerver_listener_add (cerver, NULL, 0, NULL), 1, "a listener was added after the start");

	int sockets[LISTENERS_CONNECTIONS] = { 0 };
	unsigned int count = 0;
	sockets[count++] = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, CERVER_LISTENER_MAIN);
	for (unsigned int i = 0; i < 2; i++) sockets[count++] = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, second);
	for (unsigned int i = 0; i < 3; i++) sockets[count++] = listeners_connect_and_check (cerver, LISTENERS_OTHER_ADDRESS, third);
	sockets[count++] = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, CERVER_LISTENER_MAIN);

	test_check (cerver_listener_get_accepted (cerver, CERVER_LISTENER_MAIN) == 2, NULL);
	test_check (cerver_listener_get_accepted (cerver, second) == 2, NULL);
	test_check (cerver_listener_get_accepted (cerver, third) == 3, NULL);

	// no accept () can block the thread that waits for every listener
	test_check (fcntl (cerver->sock, F_GETFL) & O_NONBLOCK, "the main listener is blocking");

	cerver_stats_print (cerver, false, false);

	const u16 main_port = cerver_listener_get_port (cerver, CERVER_LISTENER_MAIN);

	// with connections in every listener, none of them takes another one since the stop, before the teardown
	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	listeners_cerver_join (&listeners);

	listeners_check_closed (LISTENERS_ADDRESS, main_port);
	listeners_check_closed (LISTENERS_ADDRESS, port);
	listeners_check_closed (LISTENERS_OTHER_ADDRESS, port);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	for (unsigned int i = 0; i < count; i++) (void) close (sockets[i]);

}

// the main listener also counts without any other
static void test_listeners_single (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (0, handler_type);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	test_check (cerver_listener_get_port (cerver, CERVER_LISTENER_MAIN), "the port was not read");
	test_check_unsigned_eq (cerver->port, 0, "the port that was asked for changed");

	const int sock_fd = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, CERVER_LISTENER_MAIN);

	listeners_cerver_stop (&listeners);

	(void) close (sock_fd);

}

static void test_listeners_free_ports (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (0, handler_type);
	const u32 second = listeners_add (cerver, LISTENERS_ADDRESS, 0);
	const u32 third = listeners_add (cerver, LISTENERS_ADDRESS, 0);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	const u16 port = cerver_listener_get_port (cerver, second);
	test_check (port && (port != cerver_listener_get_port (cerver, third)), NULL);
	test_check (port != cerver_listener_get_port (cerver, CERVER_LISTENER_MAIN), NULL);

	int sockets[LISTENERS_CONNECTIONS] = { 0 };
	for (u32 id = CERVER_LISTENER_MAIN; id <= third; id++) {
		sockets[id] = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, id);
	}

	listeners_cerver_stop (&listeners);

	for (u32 id = CERVER_LISTENER_MAIN; id <= third; id++) (void) close (sockets[id]);

}

// IPv4 and IPv6 in the same port, and every address of the family of the cerver
static void test_listeners_families (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	const u16 port = listeners_free_port ();
	Cerver *cerver = listeners_cerver_create (port, handler_type);
	const u32 ipv6 = listeners_add (cerver, LISTENERS_IPV6_ADDRESS, port);
	const u32 any = listeners_add (cerver, NULL, 0);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	const int first = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, CERVER_LISTENER_MAIN);
	const int second = listeners_connect_and_check (cerver, LISTENERS_IPV6_ADDRESS, ipv6);
	const int third = listeners_connect_and_check (cerver, LISTENERS_OTHER_ADDRESS, any);

	listeners_check_closed (LISTENERS_IPV6_ADDRESS, cerver_listener_get_port (cerver, any));

	listeners_cerver_stop (&listeners);

	(void) close (first);
	(void) close (second);
	(void) close (third);

}

// a dual stack listener takes the IPv4 connections of its port, so it needs the ipv6 only of the cerver
static void test_listeners_dual_stack (void) {

	for (unsigned int ipv6_only = 0; ipv6_only < 2; ipv6_only++) {
		listeners_counters_reset ();

		const u16 port = listeners_free_port ();
		Cerver *cerver = listeners_cerver_create (port, CERVER_HANDLER_TYPE_THREADS);
		test_check_unsigned_eq (cerver_set_bind_address (cerver, LISTENERS_ANY_ADDRESS), 0, NULL);
		cerver_set_ipv6_only (cerver, ipv6_only);
		const u32 ipv6 = listeners_add (cerver, LISTENERS_IPV6_ANY_ADDRESS, port);

		if (ipv6_only) {
			ListenersCerver listeners;
			listeners_cerver_start (&listeners, cerver);

			const int first = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, CERVER_LISTENER_MAIN);
			const int second = listeners_connect_and_check (cerver, LISTENERS_IPV6_ADDRESS, ipv6);

			listeners_cerver_stop (&listeners);

			(void) close (first);
			(void) close (second);
		}

		else {
			listeners_cerver_start_failed (cerver, EADDRINUSE);
		}
	}

}

// the listeners that were already bound are closed when the last one can not bind
static void test_listeners_busy (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	u16 busy = 0;
	const int busy_fd = listeners_take_port (&busy);

	const u16 ports[] = { listeners_free_port (), listeners_free_port () };

	Cerver *cerver = listeners_cerver_create (ports[0], handler_type);
	(void) listeners_add (cerver, LISTENERS_OTHER_ADDRESS, ports[1]);
	(void) listeners_add (cerver, LISTENERS_ADDRESS, busy);

	test_check_unsigned_eq (cerver_start (cerver), 1, "the cerver started without one of its listeners");
	test_check_int_eq (errno, EADDRINUSE, NULL);

	// before the teardown
	struct sockaddr_storage parsed;
	const int first = listeners_socket (LISTENERS_ADDRESS, ports[0], &parsed);
	test_check_int_eq (listeners_bind (first, &parsed), 0, "the main listener was not closed");
	const int second = listeners_socket (LISTENERS_OTHER_ADDRESS, ports[1], &parsed);
	test_check_int_eq (listeners_bind (second, &parsed), 0, "a listener was not closed");

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	(void) close (first);
	(void) close (second);
	(void) close (busy_fd);

}

// with SO_REUSEPORT the kernel would share the connections between two ids
static void test_listeners_repeated (void) {

	listeners_counters_reset ();

	const u16 port = listeners_free_port ();

	Cerver *cerver = listeners_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	cerver_set_reusable_port (cerver, true);
	(void) listeners_add (cerver, LISTENERS_ADDRESS, port);
	listeners_cerver_start_failed (cerver, EADDRINUSE);

	cerver = listeners_cerver_create (listeners_free_port (), CERVER_HANDLER_TYPE_POLL);
	cerver_set_reusable_port (cerver, true);
	(void) listeners_add (cerver, LISTENERS_OTHER_ADDRESS, port);
	(void) listeners_add (cerver, LISTENERS_OTHER_ADDRESS, port);
	listeners_cerver_start_failed (cerver, EADDRINUSE);

	// the same address as an IPv4 inside IPv6
	cerver = listeners_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	cerver_set_reusable_port (cerver, true);
	(void) listeners_add (cerver, LISTENERS_MAPPED_ADDRESS, port);
	listeners_cerver_start_failed (cerver, EADDRINUSE);

	// every IPv4 address, and every IPv6 one that also takes the IPv4 connections
	cerver = listeners_cerver_create (listeners_free_port (), CERVER_HANDLER_TYPE_POLL);
	cerver_set_reusable_port (cerver, true);
	(void) listeners_add (cerver, LISTENERS_ANY_ADDRESS, port);
	(void) listeners_add (cerver, LISTENERS_IPV6_ANY_ADDRESS, port);
	listeners_cerver_start_failed (cerver, EADDRINUSE);

}

static void test_listeners_udp (void) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (0, CERVER_HANDLER_TYPE_POLL);
	cerver_set_network_values (cerver, 0, PROTOCOL_UDP, false, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_unsigned_eq (cerver_listener_add (cerver, LISTENERS_ADDRESS, 0, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	// the protocol changes after the listener was added
	cerver = listeners_cerver_create (0, CERVER_HANDLER_TYPE_POLL);
	(void) listeners_add (cerver, LISTENERS_ADDRESS, 0);
	cerver_set_network_values (cerver, 0, PROTOCOL_UDP, false, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_unsigned_eq (cerver_start (cerver), 1, "an UDP cerver started with more listeners");
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// the poll array has room for more listeners than its initial size
static void test_listeners_many (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (0, handler_type);
	test_check_unsigned_eq (cerver_set_poll_fds (cerver, CERVER_POLL_MIN_FDS, 0), 0, NULL);

	u32 last = CERVER_LISTENER_MAIN;
	while (last < LISTENERS_MANY) last = listeners_add (cerver, LISTENERS_ADDRESS, 0);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	for (u32 id = CERVER_LISTENER_MAIN; id <= last; id++) {
		(void) close (listeners_connect_and_check (cerver, LISTENERS_ADDRESS, id));
	}

	listeners_cerver_stop (&listeners);

}

static void listeners_set_max_fds (const rlim_t max_fds) {

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);
	limit.rlim_cur = max_fds;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

}

// without fds, the pending connection is rejected from the listener that got it
static void test_listeners_out_of_fds (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (0, handler_type);
	const u32 second = listeners_add (cerver, LISTENERS_ADDRESS, 0);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	// the cerver already has its reserve fd after it accepted a connection
	const int accepted = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, second);

	struct sockaddr_storage parsed;
	const int rejected = listeners_socket (
		LISTENERS_ADDRESS, cerver_listener_get_port (cerver, second), &parsed
	);

	const struct timeval timeout = { LISTENERS_RECEIVE_SECONDS, 0 };
	test_check_int_eq (setsockopt (rejected, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);
	const int next_fd = dup (rejected);
	(void) close (next_fd);
	listeners_set_max_fds ((rlim_t) next_fd);

	listeners_connect_socket (rejected, &parsed);

	char byte = 0;
	test_check_int_eq ((int) recv (rejected, &byte, sizeof (byte), 0), 0, "the connection was not rejected");

	// valgrind closes the connection before accept () fails, and then the cerver would reject the next one
	test_check (
		test_wait_counter_64 (&cerver->stats->total_rejected_connections, 1, TEST_WAIT_SECONDS) == 1,
		"the cerver did not finish the rejection"
	);

	listeners_set_max_fds (limit.rlim_cur);

	test_check (cerver_listener_get_accepted (cerver, second) == 1, NULL);

	const int after = listeners_connect_and_check (cerver, LISTENERS_ADDRESS, second);

	listeners_cerver_stop (&listeners);

	(void) close (accepted);
	(void) close (rejected);
	(void) close (after);

}

static void listeners_stop_signal (int signal_number) {

	(void) signal_number;

	(void) cerver_shutdown (signal_cerver);

}

// the handler runs in the thread of the test, so nothing interrupts the poll () of the cerver
static void test_listeners_signal (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	signal_cerver = listeners_cerver_create (0, handler_type);
	const u32 second = listeners_add (signal_cerver, LISTENERS_ADDRESS, 0);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, signal_cerver);

	const int first_fd = listeners_connect_and_check (signal_cerver, LISTENERS_ADDRESS, CERVER_LISTENER_MAIN);
	const int second_fd = listeners_connect_and_check (signal_cerver, LISTENERS_ADDRESS, second);

	struct sigaction action, previous;
	(void) memset (&action, 0, sizeof (struct sigaction));
	action.sa_handler = listeners_stop_signal;
	test_check_int_eq (sigaction (LISTENERS_STOP_SIGNAL, &action, &previous), 0, NULL);

	test_check_int_eq (pthread_kill (pthread_self (), LISTENERS_STOP_SIGNAL), 0, NULL);

	listeners_cerver_join (&listeners);
	test_check_unsigned_eq (cerver_teardown (signal_cerver), 0, NULL);

	test_check_int_eq (sigaction (LISTENERS_STOP_SIGNAL, &previous, NULL), 0, NULL);

	(void) close (first_fd);
	(void) close (second_fd);

}

// a connection that waits for its authentication already has its listener
static void test_listeners_on_hold (const CerverHandlerType handler_type) {

	listeners_counters_reset ();

	Cerver *cerver = listeners_cerver_create (0, handler_type);
	const u32 second = listeners_add (cerver, LISTENERS_ADDRESS, 0);
	test_check_unsigned_eq (cerver_set_auth (cerver, LISTENERS_AUTH_TRIES, app_auth_method), 0, NULL);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	const int sock_fd = listeners_connect (LISTENERS_ADDRESS, cerver_listener_get_port (cerver, second));
	test_check_unsigned_eq (test_wait_counter (&on_hold[second], 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (on_hold[CERVER_LISTENER_MAIN], 0, NULL);

	listeners_cerver_stop (&listeners);

	(void) close (sock_fd);

}

// the report describes the cerver, with the port that was set in it
static void test_listeners_report (void) {

	listeners_counters_reset ();

	const u16 port = listeners_free_port ();
	Cerver *cerver = listeners_cerver_create (port, CERVER_HANDLER_TYPE_THREADS);
	const u32 second = listeners_add (cerver, LISTENERS_ADDRESS, 0);

	ListenersCerver listeners;
	listeners_cerver_start (&listeners, cerver);

	Client *client = client_create ();
	test_check_ptr (client);
	Connection *connection = client_connection_create (
		client, LISTENERS_ADDRESS, cerver_listener_get_port (cerver, second), PROTOCOL_TCP, false
	);
	test_check_ptr (connection);

	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);
	const CerverReport *report = __atomic_load_n (&connection->cerver_report, __ATOMIC_ACQUIRE);
	test_check_ptr (report);
	test_check_unsigned_eq (report->port, port, NULL);

	test_check_unsigned_eq (test_wait_counter (&connected[second], 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (connection_get_listener (connection), CERVER_LISTENER_MAIN, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	listeners_cerver_stop (&listeners);

}

#pragma endregion

static void listeners_tests_handler (const CerverHandlerType handler_type) {

	test_listeners_single (handler_type);
	test_listeners_ports (handler_type);
	test_listeners_free_ports (handler_type);
	test_listeners_families (handler_type);
	test_listeners_busy (handler_type);
	test_listeners_many (handler_type);
	test_listeners_out_of_fds (handler_type);
	test_listeners_signal (handler_type);
	test_listeners_on_hold (handler_type);

}

int main (int argc, char **argv) {

	test_output_init ();

	(void) argc;
	(void) argv;

	cerver_init ();

	(void) printf ("Testing CERVER listeners...\n");

	test_listeners_add ();
	listeners_tests_handler (CERVER_HANDLER_TYPE_POLL);
	listeners_tests_handler (CERVER_HANDLER_TYPE_THREADS);
	test_listeners_dual_stack ();
	test_listeners_repeated ();
	test_listeners_udp ();
	test_listeners_report ();

	(void) printf ("\nDone with CERVER listeners tests!\n\n");

	cerver_end ();

	return 0;

}
