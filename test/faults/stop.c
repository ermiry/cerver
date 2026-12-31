#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <errno.h>
#include <signal.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <linux/filter.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/poll.h>
#include <sys/socket.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include "../test.h"
#include "faults.h"
#include "stop.h"

#define FAULTS_STOP_CERVER			"faults-stop"
#define FAULTS_STOP_OTHER			"faults-stop-other"
#define FAULTS_STOP_PORT			7489
#define FAULTS_STOP_OTHER_PORT		7488
#define FAULTS_STOP_QUEUE			10

// the microseconds between two looks at something that another thread does
#define FAULTS_STOP_INTERVAL		(1 << 10)
// the microseconds that a thread takes in cerver_shutdown (), more than a teardown without connections
#define FAULTS_STOP_PAUSE			(1 << 19)
// the seconds of a teardown that waits for nobody, and of the one that stops waiting for a call
#define FAULTS_STOP_OTHER_SECONDS	(2 * test_time_scale ())
#define FAULTS_STOP_LIMIT_SECONDS	(CERVER_DRAIN_GRACE_TIMEOUT + (4 * test_time_scale ()))
// more than the calls that are told apart (CERVER_SHUTDOWN_CALLS)
#define FAULTS_STOP_THREADS			80
// the hops that no packet of the machine has left
#define FAULTS_STOP_HOPS			255
// the milliseconds until a connection that the kernel ignored tries again, and more
#define FAULTS_STOP_AGAIN			(8000 * test_time_scale ())

static void *faults_stop_start (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static bool faults_stop_connects (void) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (FAULTS_STOP_PORT);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	const bool connected = !connect (fd, (const struct sockaddr *) &address, sizeof (address));
	(void) close (fd);

	return connected;

}

// its thread waits in accept (), so the shutdown () of its socket ends cerver_start (); it is of who stops the cerver,
// that does not wait for the connections in the queue of the socket
static Cerver *faults_stop_cerver (pthread_t *starter) {

	Cerver *cerver = cerver_create_web (FAULTS_STOP_CERVER, FAULTS_STOP_PORT, FAULTS_STOP_QUEUE);
	test_check_ptr (cerver);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_thpool_n_threads (cerver, 2);
	cerver_set_stop_accept_timeout (cerver, 0);

	test_check_int_eq (pthread_create (starter, NULL, faults_stop_start, cerver), 0, NULL);

	while (!faults_stop_connects ()) (void) usleep (FAULTS_STOP_INTERVAL);

	return cerver;

}

static Cerver *faults_stopped = NULL;
static bool faults_stop_ended = false;

// a thread that stops the cerver takes a while between its shutdown () and the rest of its call
static void faults_stop_pause (void *data) {

	(void) data;

	(void) usleep ((useconds_t) (FAULTS_STOP_PAUSE * test_time_scale ()));

	__atomic_store_n (&faults_stop_ended, true, __ATOMIC_SEQ_CST);

}

static void faults_stop_handler (int signal_number) {

	(void) signal_number;

	(void) cerver_shutdown (faults_stopped);

}

static void *faults_stop_call (void *with_signal) {

	faults_set_shutdown_done (faults_stop_pause, NULL);

	if (*((const bool *) with_signal)) (void) raise (SIGUSR1);
	else (void) cerver_shutdown (faults_stopped);

	faults_set_shutdown_done (NULL, NULL);

	return NULL;

}

// cerver_start () returns while another thread is still in cerver_shutdown (), called by it or by its signal handler:
// the teardown waits for that thread, that still uses the cerver
static void faults_stop_teardown (bool with_signal) {

	struct sigaction action, previous;
	(void) sigemptyset (&action.sa_mask);
	action.sa_flags = 0;
	action.sa_handler = faults_stop_handler;
	test_check_int_eq (sigaction (SIGUSR1, &action, &previous), 0, NULL);

	__atomic_store_n (&faults_stop_ended, false, __ATOMIC_SEQ_CST);

	pthread_t starter;
	faults_stopped = faults_stop_cerver (&starter);

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, faults_stop_call, &with_signal), 0, NULL);

	test_check_int_eq (pthread_join (starter, NULL), 0, NULL);
	test_check_false (__atomic_load_n (&faults_stop_ended, __ATOMIC_SEQ_CST));

	test_check_unsigned_eq (cerver_teardown (faults_stopped), 0, NULL);
	test_check (
		__atomic_load_n (&faults_stop_ended, __ATOMIC_SEQ_CST),
		"the cerver was released while a thread was in cerver_shutdown ()"
	);

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);
	test_check_int_eq (sigaction (SIGUSR1, &previous, NULL), 0, NULL);

}

static bool faults_stop_held = false;
static bool faults_stop_leaves = false;

static void faults_stop_hold (void *data) {

	(void) data;

	__atomic_store_n (&faults_stop_held, true, __ATOMIC_SEQ_CST);

	while (!__atomic_load_n (&faults_stop_leaves, __ATOMIC_SEQ_CST)) (void) usleep (FAULTS_STOP_INTERVAL);

}

static void *faults_stop_held_call (void *cerver_ptr) {

	faults_set_shutdown_done (faults_stop_hold, NULL);
	(void) cerver_shutdown ((Cerver *) cerver_ptr);
	faults_set_shutdown_done (NULL, NULL);

	return NULL;

}

// a call that does not return only holds the teardown of its own cerver, for a limited time, and it can still use it
static void faults_stop_others (void) {

	// it is never released, a leak check still finds it here
	static Cerver *held = NULL;

	pthread_t starter;
	held = faults_stop_cerver (&starter);

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, faults_stop_held_call, held), 0, NULL);
	while (!__atomic_load_n (&faults_stop_held, __ATOMIC_SEQ_CST)) (void) usleep (FAULTS_STOP_INTERVAL);
	test_check_int_eq (pthread_join (starter, NULL), 0, NULL);

	// another one of the process
	Cerver *other = cerver_create_web (FAULTS_STOP_OTHER, FAULTS_STOP_OTHER_PORT, FAULTS_STOP_QUEUE);
	test_check_ptr (other);
	test_check_unsigned_eq (cerver_shutdown (other), 0, NULL);

	double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (other), 0, NULL);
	test_check ((test_wait_now () - start) < FAULTS_STOP_OTHER_SECONDS, "a call of another cerver held the teardown");

	// its memory is not released, the call goes on with it
	start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (held), 0, NULL);
	const double waited = test_wait_now () - start;
	test_check_false (held->drained);
	test_check ((waited >= CERVER_DRAIN_GRACE_TIMEOUT) && (waited < FAULTS_STOP_LIMIT_SECONDS), "the wait has no limit");

	__atomic_store_n (&faults_stop_leaves, true, __ATOMIC_SEQ_CST);
	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

}

static bool faults_stop_repeats = false;

static void *faults_stop_repeat (void *cerver_ptr) {

	while (__atomic_load_n (&faults_stop_repeats, __ATOMIC_SEQ_CST)) (void) cerver_shutdown ((Cerver *) cerver_ptr);

	return NULL;

}

// more threads than the calls that are told apart stop the cerver again and again: no place is left taken
static void faults_stop_many (void) {

	pthread_t starter;
	Cerver *cerver = faults_stop_cerver (&starter);

	__atomic_store_n (&faults_stop_repeats, true, __ATOMIC_SEQ_CST);
	pthread_t stoppers[FAULTS_STOP_THREADS];
	for (unsigned int idx = 0; idx < FAULTS_STOP_THREADS; idx++) {
		test_check_int_eq (pthread_create (&stoppers[idx], NULL, faults_stop_repeat, cerver), 0, NULL);
	}

	test_check_int_eq (pthread_join (starter, NULL), 0, NULL);
	(void) usleep (FAULTS_STOP_PAUSE);

	__atomic_store_n (&faults_stop_repeats, false, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; idx < FAULTS_STOP_THREADS; idx++) {
		test_check_int_eq (pthread_join (stoppers[idx], NULL), 0, NULL);
	}

	const double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	test_check ((test_wait_now () - start) < FAULTS_STOP_OTHER_SECONDS, "a call that returned held the teardown");

}

static int faults_stop_waits = -1;
static int faults_stop_late = -1;

// the clients connect with IPv6
static bool faults_stop_ipv6 = false;

// connects without waiting, to the cerver in the local address of the family of the clients
static void faults_stop_connect_start (const int fd) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (FAULTS_STOP_PORT);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	struct sockaddr_in6 address6;
	(void) memset (&address6, 0, sizeof (struct sockaddr_in6));
	address6.sin6_family = AF_INET6;
	address6.sin6_port = htons (FAULTS_STOP_PORT);
	address6.sin6_addr = in6addr_loopback;

	if (faults_stop_ipv6) (void) connect (fd, (const struct sockaddr *) &address6, sizeof (address6));
	else (void) connect (fd, (const struct sockaddr *) &address, sizeof (address));

}

static int faults_stop_socket (void) {

	return socket (faults_stop_ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);

}

static int faults_stop_connect (void) {

	const int fd = faults_stop_socket ();
	faults_stop_connect_start (fd);

	return fd;

}

// the cerver already accepted what waited in its listener, and it is about to ignore the new connections
static void faults_stop_connect_waits (void) {

	static const char request[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";

	const int fd = faults_stop_connect ();
	(void) send (fd, request, sizeof (request) - 1, MSG_NOSIGNAL);

	__atomic_store_n (&faults_stop_waits, fd, __ATOMIC_SEQ_CST);

}

// the last moment: the cerver is about to close its listener
static void faults_stop_connect_late (void) {

	__atomic_store_n (&faults_stop_late, faults_stop_connect (), __ATOMIC_SEQ_CST);

}

static int faults_stop_half = -1;

static void faults_stop_half_hops (const int hops) {

	const int level = faults_stop_ipv6 ? IPPROTO_IPV6 : IPPROTO_IP;
	const int name = faults_stop_ipv6 ? IPV6_MINHOPCOUNT : IP_MINTTL;
	test_check_int_eq (setsockopt (faults_stop_half, level, name, &hops, sizeof (hops)), 0, NULL);

}

// its handshake starts before the cerver ignores the new connections: it does not see the answer (SYN-ACK) yet
static void faults_stop_connect_half (void) {

	faults_stop_half = faults_stop_socket ();
	faults_stop_half_hops (FAULTS_STOP_HOPS);
	faults_stop_connect_start (faults_stop_half);

}

// it ends when the cerver already ignores them, with the answer that the kernel sends again
static void faults_stop_connect_ends (void) {

	static const char request[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";

	faults_stop_half_hops (0);

	struct pollfd client;
	client.fd = faults_stop_half;
	client.events = POLLOUT;
	client.revents = 0;
	test_check_int_eq (poll (&client, 1, (int) FAULTS_STOP_AGAIN), 1, NULL);

	test_check_true (send (faults_stop_half, request, sizeof (request) - 1, MSG_NOSIGNAL) > 0);

}

static void faults_stop_wait (const int fd) {

	struct pollfd client;
	client.fd = fd;
	client.events = POLLIN;
	client.revents = 0;

	test_check_int_gt (fd, -1);
	test_check_int_eq (poll (&client, 1, (int) FAULTS_STOP_AGAIN), 1, NULL);

}

static void faults_stop_response (const int fd, const char *message) {

	static const char expected[] = "HTTP/1.1 ";

	char response[sizeof (expected)] = { 0 };
	faults_stop_wait (fd);
	test_check_true (recv (fd, response, sizeof (response) - 1, 0) == (ssize_t) (sizeof (response) - 1));
	test_check_str_eq (response, expected, message);
	(void) close (fd);

}

// without the filter, a handshake that ends after the listener ignores the new connections is a whole connection: what
// its client sends arrives, and it gets its response
static void faults_stop_handshake (const CerverHandlerType type, const bool listeners, const bool ipv6) {

	Cerver *cerver = cerver_create_web (FAULTS_STOP_CERVER, FAULTS_STOP_PORT, FAULTS_STOP_QUEUE);
	test_check_ptr (cerver);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_handler_type (cerver, type);
	cerver->use_ipv6 = ipv6;
	cerver_set_thpool_n_threads (cerver, 2);
	cerver_set_stop_accept_timeout (cerver, FAULTS_STOP_AGAIN);
	if (listeners) test_check_unsigned_eq (cerver_listener_add (cerver, NULL, FAULTS_STOP_OTHER_PORT, NULL), 0, NULL);

	pthread_t starter;
	test_check_int_eq (pthread_create (&starter, NULL, faults_stop_start, cerver), 0, NULL);
	while (!faults_stop_connects ()) (void) usleep (FAULTS_STOP_INTERVAL);
	(void) usleep (FAULTS_STOP_PAUSE);

	faults_set_listener_filter (faults_stop_connect_half);
	faults_set_listener_hops (faults_stop_connect_ends);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (starter, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	faults_set_listener_filter (NULL);
	faults_set_listener_hops (NULL);

	faults_stop_response (faults_stop_half, "a handshake that was going on did not get its response");

}

// a connection that arrives before the last look at a listener gets its response, and one that arrives after it is
// refused, so its client knows that nothing was handled: the kernel never accepts it to reset it later
static void faults_stop_arrives (const CerverHandlerType type, const bool listeners, const bool ipv6) {

	Cerver *cerver = cerver_create_web (FAULTS_STOP_CERVER, FAULTS_STOP_PORT, FAULTS_STOP_QUEUE);
	test_check_ptr (cerver);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_handler_type (cerver, type);
	cerver->use_ipv6 = ipv6;
	cerver_set_thpool_n_threads (cerver, 2);
	if (listeners) test_check_unsigned_eq (cerver_listener_add (cerver, NULL, FAULTS_STOP_OTHER_PORT, NULL), 0, NULL);

	pthread_t starter;
	test_check_int_eq (pthread_create (&starter, NULL, faults_stop_start, cerver), 0, NULL);
	while (!faults_stop_connects ()) (void) usleep (FAULTS_STOP_INTERVAL);

	// the thread that accepts waits again
	(void) usleep (FAULTS_STOP_PAUSE);

	__atomic_store_n (&faults_stop_waits, -1, __ATOMIC_SEQ_CST);
	__atomic_store_n (&faults_stop_late, -1, __ATOMIC_SEQ_CST);
	faults_set_listener_filter (faults_stop_connect_waits);
	faults_set_listener_shutdown (faults_stop_connect_late);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (starter, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	faults_set_listener_filter (NULL);
	faults_set_listener_shutdown (NULL);

	const int late = __atomic_load_n (&faults_stop_late, __ATOMIC_SEQ_CST);
	faults_stop_wait (late);
	int error = 0;
	socklen_t length = sizeof (error);
	test_check_int_eq (getsockopt (late, SOL_SOCKET, SO_ERROR, &error, &length), 0, NULL);
	test_check_int_eq (error, ECONNREFUSED, "a connection that arrived last was reset");
	(void) close (late);

	faults_stop_response (
		__atomic_load_n (&faults_stop_waits, __ATOMIC_SEQ_CST), "a connection that waited did not get its response"
	);

}

static bool faults_stop_has_ipv6 (void) {

	struct sockaddr_in6 address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in6));
	address.sin6_family = AF_INET6;
	address.sin6_addr = in6addr_loopback;

	const int fd = socket (AF_INET6, SOCK_STREAM, 0);
	const bool has = (fd > -1) && !bind (fd, (const struct sockaddr *) &address, sizeof (address));
	if (fd > -1) (void) close (fd);

	return has;

}

// a listener of IPv6 takes the clients of the two families
static void faults_stop_dual (void) {

	for (unsigned int family = 0; family < 2; family++) {
		faults_stop_ipv6 = (family != 0);

		faults_stop_arrives (CERVER_HANDLER_TYPE_EVENTS, false, true);
		faults_stop_handshake (CERVER_HANDLER_TYPE_EVENTS, false, true);
	}

	faults_stop_ipv6 = false;

}

// tells which of the two ways the first turn has in this system
static void faults_stop_filter_print (void) {

	struct sock_filter code[] = { BPF_STMT (BPF_RET | BPF_K, UINT32_MAX) };
	const struct sock_fprog filter = { 1, code };

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);
	const int error = setsockopt (fd, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof (filter)) ? errno : 0;
	(void) close (fd);

	(void) printf ("\tfilter of a TCP socket: errno %d\n", error);

}

void faults_tests_stop (void) {

	(void) printf ("Testing FAULTS stop...\n");

	faults_stop_teardown (false);
	faults_stop_teardown (true);

	faults_stop_others ();

	faults_stop_many ();

	faults_stop_filter_print ();

	// with the filter of the listener where the system allows it, and without it
	for (unsigned int refused = 0; refused < 2; refused++) {
		faults_set_filter_refused (refused != 0);

		// the thread sleeps in accept (), it waits for its listeners in a poll (), and an event loop
		faults_stop_arrives (CERVER_HANDLER_TYPE_THREADS, false, false);
		faults_stop_arrives (CERVER_HANDLER_TYPE_THREADS, true, false);
		faults_stop_arrives (CERVER_HANDLER_TYPE_EVENTS, false, false);
	}

	faults_stop_handshake (CERVER_HANDLER_TYPE_THREADS, false, false);
	faults_stop_handshake (CERVER_HANDLER_TYPE_THREADS, true, false);
	faults_stop_handshake (CERVER_HANDLER_TYPE_EVENTS, false, false);

	if (faults_stop_has_ipv6 ()) faults_stop_dual ();
	else (void) printf ("\tthe machine has no IPv6\n");

	faults_set_filter_refused (false);

	(void) printf ("Done!\n");

}
