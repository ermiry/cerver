#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>

#include "cerver/events/internal.h"
#include "cerver/network/datagram.h"

#include "../handler.h"
#include "../test.h"
#include "events.h"

// the datagrams that a test keeps of what its socket received, and the bytes of each one
#define DATAGRAM_TEST_KEPT					64
#define DATAGRAM_TEST_BYTES					64

// the sizes of the socket of the tests of the batches
#define DATAGRAM_TEST_BATCH					4
#define DATAGRAM_TEST_READS					2
#define DATAGRAM_TEST_MANY					20

// the largest datagram of the socket of the test of the ones that do not fit, and one that does not
#define DATAGRAM_TEST_SIZE					64
#define DATAGRAM_TEST_LARGE					200

// more than what UDP carries: the kernel refuses it
#define DATAGRAM_TEST_REFUSED				70000

// what the test of the burst sends, more than what the kernel keeps for a socket
#define DATAGRAM_TEST_BURST					4000

// what is sent to a peer that never reads
#define DATAGRAM_TEST_UNREAD				2000

// the steps of the loop that a test waits for what its socket does, and the milliseconds of each one
#define DATAGRAM_TEST_STEPS					200
#define DATAGRAM_TEST_STEP					10

// a step that only looks
#define DATAGRAM_TEST_LOOK					0

// ECT(0) and ECT(1)
#define DATAGRAM_TEST_ECN_SENT				2
#define DATAGRAM_TEST_ECN_ANSWER			1

typedef struct DatagramKept {

	struct sockaddr_storage peer;
	struct sockaddr_storage local;
	u8 bytes[DATAGRAM_TEST_BYTES];
	size_t length;
	u8 ecn;

} DatagramKept;

typedef struct DatagramTest {

	EventLoop *loop;
	DatagramSocket *socket;

	int family;

	// a socket of the test, that is not of the loop, and its address
	int peer;
	struct sockaddr_storage peer_address;

	// what the socket received: how many, in how many calls, and the most of one call
	unsigned int received;
	unsigned int calls;
	size_t most;
	u64 now;
	bool in_loop;
	// the number in the first bytes of each one followed the one before it
	bool ordered;
	unsigned int next;

	DatagramKept kept[DATAGRAM_TEST_KEPT];

	// the method that receives answers each datagram to who sent it, from the address that received it
	bool echo;
	size_t echoed;
	// it closes its socket with the first one, and tells whether it had left its loop inside the method
	bool close;
	bool left_early;

	unsigned int writable;

} DatagramTest;

static DatagramTest datagram_test;

static const u8 datagram_test_message[] = { "datagram" };

static void datagram_test_keep (DatagramTest *test, const Datagram *datagram) {

	if (test->received < DATAGRAM_TEST_KEPT) {
		DatagramKept *kept = &test->kept[test->received];

		kept->peer = datagram->peer;
		kept->local = datagram->local;
		kept->length = datagram->length;
		kept->ecn = datagram->ecn;

		(void) memcpy (
			kept->bytes, datagram->data,
			(datagram->length < DATAGRAM_TEST_BYTES) ? datagram->length : DATAGRAM_TEST_BYTES
		);
	}

	if (datagram->length >= sizeof (unsigned int)) {
		unsigned int number = 0;
		(void) memcpy (&number, datagram->data, sizeof (unsigned int));

		if (number != test->next) test->ordered = false;
		test->next = number + 1;
	}

}

static void datagram_test_received (void *owner, Datagram *datagrams, const size_t count, const u64 now) {

	DatagramTest *test = (DatagramTest *) owner;

	if (!event_loop_is_current (test->loop)) test->in_loop = false;

	test->calls += 1;
	test->now = now;
	if (count > test->most) test->most = count;

	for (size_t idx = 0; idx < count; idx++) {
		datagram_test_keep (test, &datagrams[idx]);

		test->received += 1;

		// its bytes can be changed in their place
		if (test->echo && datagrams[idx].length) datagrams[idx].data[0] ^= 0xff;

		if (test->echo) datagrams[idx].ecn = DATAGRAM_TEST_ECN_ANSWER;
	}

	if (test->echo) test->echoed += datagram_socket_send (test->socket, datagrams, count);

	if (test->close) {
		datagram_socket_close (test->socket);

		if (datagram_socket_is_removed (test->socket)) test->left_early = true;
	}

}

static void datagram_test_writable (void *owner) {

	((DatagramTest *) owner)->writable += 1;

}

// the settings of the tests, that change what they need
static DatagramSettings datagram_test_settings (void) {

	DatagramSettings settings;
	(void) memset (&settings, 0, sizeof (DatagramSettings));

	settings.received = datagram_test_received;

	return settings;

}

static socklen_t datagram_test_address_size (const int family) {

	return (family == AF_INET6) ? (socklen_t) sizeof (struct sockaddr_in6) : (socklen_t) sizeof (struct sockaddr_in);

}

// the loopback of a family, with any port
static void datagram_test_loopback (const int family, struct sockaddr_storage *address) {

	(void) memset (address, 0, sizeof (struct sockaddr_storage));

	if (family == AF_INET6) {
		struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *) address;

		ipv6->sin6_family = AF_INET6;
		ipv6->sin6_addr = in6addr_loopback;
	}

	else {
		struct sockaddr_in *ipv4 = (struct sockaddr_in *) address;

		ipv4->sin_family = AF_INET;
		ipv4->sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	}

}

static u16 datagram_test_port (const struct sockaddr_storage *address) {

	return (address->ss_family == AF_INET6) ?
		((const struct sockaddr_in6 *) address)->sin6_port : ((const struct sockaddr_in *) address)->sin_port;

}

static bool datagram_test_is_loopback (const struct sockaddr_storage *address) {

	return (address->ss_family == AF_INET6) ?
		(IN6_IS_ADDR_LOOPBACK (&((const struct sockaddr_in6 *) address)->sin6_addr) != 0) :
		(((const struct sockaddr_in *) address)->sin_addr.s_addr == htonl (INADDR_LOOPBACK));

}

// a socket that is not of the loop, bound to the loopback: it is told the traffic class of what it receives
// returns -1 when the family is not available
static int datagram_test_peer (const int family, struct sockaddr_storage *address) {

	const int enabled = 1;

	int fd = socket (family, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (fd >= 0) {
		socklen_t size = sizeof (struct sockaddr_storage);

		datagram_test_loopback (family, address);

		if (
			bind (fd, (const struct sockaddr *) address, datagram_test_address_size (family))
			|| getsockname (fd, (struct sockaddr *) address, &size)
		) {
			(void) close (fd);

			fd = -1;
		}

		else if (family == AF_INET6) {
			(void) setsockopt (fd, IPPROTO_IPV6, IPV6_RECVTCLASS, &enabled, sizeof (int));
		}

		else {
			(void) setsockopt (fd, IPPROTO_IP, IP_RECVTOS, &enabled, sizeof (int));
		}
	}

	return fd;

}

static void datagram_test_peer_ecn (const DatagramTest *test, const int ecn) {

	if (test->family == AF_INET6) {
		test_check_int_eq (setsockopt (test->peer, IPPROTO_IPV6, IPV6_TCLASS, &ecn, sizeof (int)), 0, NULL);
	}

	else {
		test_check_int_eq (setsockopt (test->peer, IPPROTO_IP, IP_TOS, &ecn, sizeof (int)), 0, NULL);
	}

}

// io_uring is not available where its system calls are not allowed, and IPv6 where the machine has none: their
// tests are skipped there, unless the backend of the tests was asked to be that one
static bool datagram_test_start (
	const CerverEventsBackend backend, const int family, const DatagramSettings *settings
) {

	DatagramTest *test = &datagram_test;
	struct sockaddr_storage address;

	(void) memset (test, 0, sizeof (DatagramTest));

	test->family = family;
	test->in_loop = true;
	test->ordered = true;

	test->peer = datagram_test_peer (family, &test->peer_address);

	if (test->peer < 0) {
		(void) printf ("\nIPv6 is not available, a test of the datagrams with it is skipped\n");
	}

	else {
		test->loop = event_loop_create_alone (backend);

		if (!test->loop && (backend == CERVER_EVENTS_BACKEND_URING) && !test_backend_is (TEST_BACKEND_URING)) {
			(void) printf ("\nio_uring is not available, a test of the datagrams with it is skipped\n");

			(void) close (test->peer);
		}

		else {
			test_check_ptr (test->loop);
		}
	}

	if (test->loop) {
		// the backend that was asked is the one that the loop has
		test_check_unsigned_eq (test->loop->backend->type, backend, NULL);

		datagram_test_loopback (family, &address);

		test->socket = datagram_socket_create (test->loop, &address, settings, test);

		test_check_ptr (test->socket);
		test_check_false (datagram_socket_is_removed (test->socket));
		test_check_unsigned_eq (event_loop_sources (test->loop), 1, NULL);
	}

	return test->loop != NULL;

}

static void datagram_test_send (const void *bytes, const size_t length) {

	const DatagramTest *test = &datagram_test;

	test_check_long_int_eq (
		(long) sendto (
			test->peer, bytes, length, 0,
			(const struct sockaddr *) datagram_socket_address (test->socket),
			datagram_test_address_size (test->family)
		),
		(long) length, NULL
	);

}

// each one starts with its number
static void datagram_test_send_numbered (const unsigned int number) {

	u8 bytes[DATAGRAM_TEST_BYTES] = { 0 };

	(void) memcpy (bytes, &number, sizeof (unsigned int));

	datagram_test_send (bytes, sizeof (bytes));

}

static void datagram_test_step (const int timeout) {

	test_check_int_gt (event_loop_step (datagram_test.loop, timeout), -1);

}

// steps the loop until the socket received that many, or for the time of the test
static void datagram_test_wait (const unsigned int expected) {

	for (unsigned int left = DATAGRAM_TEST_STEPS * test_time_scale (); left && (datagram_test.received < expected); left--) {
		datagram_test_step (DATAGRAM_TEST_STEP);
	}

	test_check_unsigned_eq (datagram_test.received, expected, NULL);

}

// the loop ends in this thread, and its socket with it
static void datagram_test_end (void) {

	DatagramTest *test = &datagram_test;

	// while it counts for its loop it is not released
	if (!datagram_socket_is_removed (test->socket)) {
		test_check_unsigned_eq (datagram_socket_delete (test->socket), 1, NULL);
	}

	event_loop_finish (test->loop);
	event_loop_run (test->loop);

	test_check_true (datagram_socket_is_removed (test->socket));
	test_check_unsigned_eq (event_loop_sources (test->loop), 0, NULL);
	test_check_unsigned_eq (datagram_socket_delete (test->socket), 0, NULL);

	event_loop_delete (test->loop);

	(void) close (test->peer);

	test_check_true (test->in_loop);

}

// what the peer of the test gets: its bytes, who sent them and the ECN bits of its traffic class
static ssize_t datagram_test_peer_receive (u8 *bytes, const size_t size, struct sockaddr_storage *from, int *ecn) {

	const DatagramTest *test = &datagram_test;

	u8 control[CMSG_SPACE (sizeof (int)) * 2] = { 0 };
	struct iovec vector = { .iov_base = bytes, .iov_len = size };
	struct msghdr message;

	(void) memset (&message, 0, sizeof (struct msghdr));
	(void) memset (from, 0, sizeof (struct sockaddr_storage));

	message.msg_name = from;
	message.msg_namelen = sizeof (struct sockaddr_storage);
	message.msg_iov = &vector;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof (control);

	const ssize_t received = recvmsg (test->peer, &message, 0);

	*ecn = -1;

	for (
		struct cmsghdr *header = (received >= 0) ? CMSG_FIRSTHDR (&message) : NULL;
		header; header = CMSG_NXTHDR (&message, header)
	) {
		if ((header->cmsg_level == IPPROTO_IP) && (header->cmsg_type == IP_TOS)) {
			u8 service = 0;
			(void) memcpy (&service, CMSG_DATA (header), sizeof (u8));

			*ecn = service & DATAGRAM_ECN_MASK;
		}

		else if ((header->cmsg_level == IPPROTO_IPV6) && (header->cmsg_type == IPV6_TCLASS)) {
			int traffic = 0;
			(void) memcpy (&traffic, CMSG_DATA (header), sizeof (int));

			*ecn = traffic & DATAGRAM_ECN_MASK;
		}
	}

	return received;

}

// what cannot be a socket is not created, and the methods take a NULL one
static void test_datagram_null (void) {

	const DatagramSettings settings = datagram_test_settings ();
	DatagramSettings nobody = datagram_test_settings ();
	nobody.received = NULL;

	struct sockaddr_storage address;
	struct sockaddr_storage other;
	DatagramStats stats;
	Datagram datagram;

	datagram_test_loopback (AF_INET, &address);

	(void) memset (&other, 0, sizeof (struct sockaddr_storage));
	other.ss_family = AF_UNIX;

	(void) memset (&datagram, 0, sizeof (Datagram));

	EventLoop *loop = event_loop_create_alone (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (loop);

	test_check_null_ptr (datagram_socket_create (NULL, &address, &settings, NULL));
	test_check_null_ptr (datagram_socket_create (loop, NULL, &settings, NULL));
	test_check_null_ptr (datagram_socket_create (loop, &address, NULL, NULL));
	test_check_null_ptr (datagram_socket_create (loop, &address, &nobody, NULL));
	test_check_null_ptr (datagram_socket_create (loop, &other, &settings, NULL));

	test_check_unsigned_eq (event_loop_sources (loop), 0, NULL);

	// a loop that ends takes no socket
	event_loop_finish (loop);
	test_check_null_ptr (datagram_socket_create (loop, &address, &settings, NULL));

	event_loop_run (loop);
	event_loop_delete (loop);

	test_check_null_ptr (datagram_socket_address (NULL));
	test_check_true (datagram_socket_send (NULL, &datagram, 1) == 0);
	test_check_true (datagram_socket_is_removed (NULL));
	test_check_unsigned_eq (datagram_socket_delete (NULL), 1, NULL);

	datagram_socket_close (NULL);

	(void) memset (&stats, 0xff, sizeof (DatagramStats));
	datagram_socket_stats (NULL, &stats);
	test_check_true (!stats.received && !stats.sent);

	datagram_socket_stats (NULL, NULL);

}

// what a peer sends arrives in one batch, each one with its bytes, who sent it, the local address that received
// it, its ECN bits and the time; the answer leaves from that address with its own ECN bits
static void test_datagram_echo (const CerverEventsBackend backend, const int family) {

	DatagramTest *test = &datagram_test;
	DatagramSettings settings = datagram_test_settings ();
	settings.writable = datagram_test_writable;

	struct sockaddr_storage from;
	DatagramStats stats;
	u8 bytes[DATAGRAM_TEST_BYTES];
	int ecn = 0;

	if (datagram_test_start (backend, family, &settings)) {
		const struct sockaddr_storage *address = datagram_socket_address (test->socket);

		test_check_int_eq (address->ss_family, family, NULL);
		test_check_unsigned_ne (datagram_test_port (address), 0);

		test->echo = true;

		datagram_test_peer_ecn (test, DATAGRAM_TEST_ECN_SENT);

		const u64 before = event_clock_nanoseconds ();

		// its loop puts it in its list and asks for what it receives
		datagram_test_step (DATAGRAM_TEST_LOOK);

		datagram_test_send (datagram_test_message, sizeof (datagram_test_message));
		datagram_test_send (datagram_test_message, sizeof (datagram_test_message));
		datagram_test_send (datagram_test_message, 0);

		datagram_test_wait (3);

		test_check_unsigned_eq (test->calls, 1, NULL);
		test_check_true (test->most == 3);
		test_check_true (test->now >= before);
		test_check_true (test->echoed == 3);

		for (unsigned int idx = 0; idx < 3; idx++) {
			const DatagramKept *kept = &test->kept[idx];

			test_check_true (kept->length == ((idx < 2) ? sizeof (datagram_test_message) : 0));
			test_check_int_eq (memcmp (kept->bytes, datagram_test_message, kept->length), 0, NULL);

			test_check_int_eq (kept->peer.ss_family, family, NULL);
			test_check_unsigned_eq (datagram_test_port (&kept->peer), datagram_test_port (&test->peer_address), NULL);

			test_check_int_eq (kept->local.ss_family, family, NULL);
			test_check_true (datagram_test_is_loopback (&kept->local));
			test_check_unsigned_eq (datagram_test_port (&kept->local), datagram_test_port (address), NULL);

			test_check_unsigned_eq (kept->ecn, DATAGRAM_TEST_ECN_SENT, NULL);
		}

		for (unsigned int idx = 0; idx < 3; idx++) {
			const ssize_t received = datagram_test_peer_receive (bytes, sizeof (bytes), &from, &ecn);

			test_check_long_int_eq ((long) received, (idx < 2) ? (long) sizeof (datagram_test_message) : 0, NULL);
			test_check_unsigned_eq (datagram_test_port (&from), datagram_test_port (address), NULL);
			test_check_true (datagram_test_is_loopback (&from));
			test_check_int_eq (ecn, DATAGRAM_TEST_ECN_ANSWER, NULL);

			// the first byte was changed in its place
			if (received > 0) test_check_unsigned_eq (bytes[0], (u8) (datagram_test_message[0] ^ 0xff), NULL);
		}

		datagram_socket_stats (test->socket, &stats);
		test_check_true (stats.received == 3);
		test_check_true (stats.sent == 3);
		test_check_true (!stats.truncated && !stats.errors && !stats.refused && !stats.blocked);

		test_check_unsigned_eq (test->writable, 0, NULL);

		datagram_test_end ();
	}

}

// more datagrams than a batch arrive in several, and more than the ones of a turn in several steps of the loop,
// all in their order
static void test_datagram_batches (const CerverEventsBackend backend) {

	DatagramTest *test = &datagram_test;
	DatagramSettings settings = datagram_test_settings ();
	settings.batch = DATAGRAM_TEST_BATCH;
	settings.reads = DATAGRAM_TEST_READS;

	if (datagram_test_start (backend, AF_INET, &settings)) {
		datagram_test_step (DATAGRAM_TEST_LOOK);

		for (unsigned int number = 0; number < DATAGRAM_TEST_MANY; number++) datagram_test_send_numbered (number);

		// one turn: the batches of the socket and no more
		for (unsigned int left = DATAGRAM_TEST_STEPS * test_time_scale (); left && !test->received; left--) {
			datagram_test_step (DATAGRAM_TEST_STEP);
		}

		test_check_unsigned_eq (test->received, DATAGRAM_TEST_BATCH * DATAGRAM_TEST_READS, NULL);
		test_check_unsigned_eq (test->calls, DATAGRAM_TEST_READS, NULL);

		datagram_test_wait (DATAGRAM_TEST_MANY);

		test_check_true (test->most == DATAGRAM_TEST_BATCH);
		test_check_unsigned_eq (test->calls, DATAGRAM_TEST_MANY / DATAGRAM_TEST_BATCH, NULL);
		test_check_true (test->ordered);
		test_check_unsigned_eq (test->next, DATAGRAM_TEST_MANY, NULL);

		// with nothing more it waits: the ones that arrive later are received too
		datagram_test_step (DATAGRAM_TEST_LOOK);
		datagram_test_send_numbered (DATAGRAM_TEST_MANY);
		datagram_test_wait (DATAGRAM_TEST_MANY + 1);

		test_check_true (test->ordered);

		datagram_test_end ();
	}

}

// a datagram that is larger than what the socket reads is dropped whole and counted, never cut; the ones around
// it arrive
static void test_datagram_truncated (const CerverEventsBackend backend) {

	DatagramTest *test = &datagram_test;
	DatagramSettings settings = datagram_test_settings ();
	settings.size = DATAGRAM_TEST_SIZE;

	DatagramStats stats;
	u8 large[DATAGRAM_TEST_LARGE] = { 0 };

	if (datagram_test_start (backend, AF_INET, &settings)) {
		datagram_test_step (DATAGRAM_TEST_LOOK);

		datagram_test_send_numbered (0);
		datagram_test_send (large, sizeof (large));
		datagram_test_send (large, DATAGRAM_TEST_SIZE + 1);
		datagram_test_send_numbered (1);

		datagram_test_wait (2);

		// one that has the size is whole
		test_check_true (test->kept[0].length == DATAGRAM_TEST_SIZE);
		test_check_true (test->kept[1].length == DATAGRAM_TEST_SIZE);
		test_check_true (test->ordered);
		test_check_unsigned_eq (test->next, 2, NULL);
		test_check_unsigned_eq (datagram_test_port (&test->kept[1].peer), datagram_test_port (&test->peer_address), NULL);

		datagram_socket_stats (test->socket, &stats);
		test_check_true (stats.received == 2);
		test_check_true (stats.truncated == 2);

		datagram_test_end ();
	}

}

// the method that receives closes its socket: it leaves its loop when the method returned, and receives no more
static void test_datagram_close_inside (const CerverEventsBackend backend) {

	DatagramTest *test = &datagram_test;
	DatagramSettings settings = datagram_test_settings ();
	settings.batch = 1;

	if (datagram_test_start (backend, AF_INET, &settings)) {
		test->close = true;

		datagram_test_step (DATAGRAM_TEST_LOOK);

		for (unsigned int number = 0; number < DATAGRAM_TEST_BATCH; number++) datagram_test_send_numbered (number);

		datagram_test_wait (1);

		for (unsigned int left = DATAGRAM_TEST_STEPS; left && !datagram_socket_is_removed (test->socket); left--) {
			datagram_test_step (DATAGRAM_TEST_STEP);
		}

		test_check_true (datagram_socket_is_removed (test->socket));
		test_check_false (test->left_early);
		test_check_unsigned_eq (event_loop_sources (test->loop), 0, NULL);

		datagram_test_step (DATAGRAM_TEST_STEP);

		test_check_unsigned_eq (test->received, 1, NULL);
		test_check_unsigned_eq (test->calls, 1, NULL);

		// closed, it sends nothing
		Datagram datagram;
		(void) memset (&datagram, 0, sizeof (Datagram));
		datagram.peer = test->peer_address;

		test_check_true (datagram_socket_send (test->socket, &datagram, 1) == 0);

		datagram_test_end ();
	}

}

// a datagram that the kernel refuses is dropped and counted, and the ones after it leave
static void test_datagram_refused (const CerverEventsBackend backend) {

	DatagramTest *test = &datagram_test;
	const DatagramSettings settings = datagram_test_settings ();

	struct sockaddr_storage from;
	DatagramStats stats;
	Datagram datagrams[3];
	u8 bytes[DATAGRAM_TEST_BYTES];
	int ecn = 0;

	u8 *refused = (u8 *) calloc (1, DATAGRAM_TEST_REFUSED);
	test_check_ptr (refused);

	if (datagram_test_start (backend, AF_INET, &settings)) {
		datagram_test_step (DATAGRAM_TEST_LOOK);

		(void) memset (datagrams, 0, sizeof (datagrams));

		for (unsigned int idx = 0; idx < 3; idx++) {
			datagrams[idx].peer = test->peer_address;
			datagrams[idx].data = (u8 *) (uintptr_t) datagram_test_message;
			datagrams[idx].length = sizeof (datagram_test_message);
		}

		datagrams[1].data = refused;
		datagrams[1].length = DATAGRAM_TEST_REFUSED;

		test_check_true (datagram_socket_send (test->socket, datagrams, 3) == 3);

		datagram_socket_stats (test->socket, &stats);
		test_check_true (stats.sent == 2);
		test_check_true (stats.refused == 1);
		test_check_true (!stats.blocked);

		// without a local address the kernel chose it, and without ECN bits there are none
		for (unsigned int idx = 0; idx < 2; idx++) {
			test_check_long_int_eq (
				(long) datagram_test_peer_receive (bytes, sizeof (bytes), &from, &ecn),
				(long) sizeof (datagram_test_message), NULL
			);
			test_check_int_eq (ecn, 0, NULL);
		}

		test_check_long_int_eq ((long) datagram_test_peer_receive (bytes, sizeof (bytes), &from, &ecn), -1, NULL);

		test_check_true (datagram_socket_send (test->socket, datagrams, 0) == 0);
		test_check_true (datagram_socket_send (test->socket, NULL, 1) == 0);

		datagram_test_end ();
	}

	free (refused);

}

// a burst that is larger than what the kernel keeps for the socket: what arrives is received or dropped for its
// size, each one once, and the socket keeps nothing of it
static void test_datagram_burst (const CerverEventsBackend backend) {

	DatagramTest *test = &datagram_test;
	DatagramSettings settings = datagram_test_settings ();
	settings.size = DATAGRAM_TEST_SIZE;

	DatagramStats stats;
	u8 large[DATAGRAM_TEST_LARGE] = { 0 };

	if (datagram_test_start (backend, AF_INET, &settings)) {
		datagram_test_step (DATAGRAM_TEST_LOOK);

		for (unsigned int number = 0; number < DATAGRAM_TEST_BURST; number++) {
			if (number % 3) datagram_test_send_numbered (number);
			else datagram_test_send (large, 1 + (number % DATAGRAM_TEST_LARGE));
		}

		for (unsigned int left = DATAGRAM_TEST_STEPS; left; left--) datagram_test_step (DATAGRAM_TEST_LOOK);

		datagram_socket_stats (test->socket, &stats);

		test_check_true (stats.received > 0);
		test_check_true (stats.received == test->received);
		test_check_true ((stats.received + stats.truncated) <= DATAGRAM_TEST_BURST);
		test_check_true (!stats.errors);

		// it still receives
		const unsigned int received = test->received;

		datagram_test_send_numbered (0);
		datagram_test_wait (received + 1);

		datagram_test_end ();
	}

}

// a peer that never reads: what is sent to it leaves or is refused, the socket keeps none of it and it still
// receives
static void test_datagram_unread (const CerverEventsBackend backend) {

	DatagramTest *test = &datagram_test;
	DatagramSettings settings = datagram_test_settings ();
	settings.writable = datagram_test_writable;

	DatagramStats stats;
	Datagram datagrams[DATAGRAM_TEST_KEPT];
	u8 bytes[DATAGRAM_TEST_BYTES] = { 0 };

	if (datagram_test_start (backend, AF_INET, &settings)) {
		datagram_test_step (DATAGRAM_TEST_LOOK);

		(void) memset (datagrams, 0, sizeof (datagrams));

		for (unsigned int idx = 0; idx < DATAGRAM_TEST_KEPT; idx++) {
			datagrams[idx].peer = test->peer_address;
			datagrams[idx].data = bytes;
			datagrams[idx].length = sizeof (bytes);
		}

		size_t left = 0;
		for (unsigned int idx = 0; idx < (DATAGRAM_TEST_UNREAD / DATAGRAM_TEST_KEPT); idx++) {
			const size_t sent = datagram_socket_send (test->socket, datagrams, DATAGRAM_TEST_KEPT);

			test_check_true (sent <= DATAGRAM_TEST_KEPT);

			left += sent;

			datagram_test_step (DATAGRAM_TEST_LOOK);
		}

		datagram_socket_stats (test->socket, &stats);

		test_check_true (left > 0);
		test_check_true ((stats.sent + stats.refused) == left);

		// each time that it was full it is told once that it can be written again
		for (unsigned int steps = DATAGRAM_TEST_STEPS; steps && stats.blocked && !test->writable; steps--) {
			datagram_test_step (DATAGRAM_TEST_STEP);
		}

		test_check_true (!stats.blocked || (test->writable > 0));

		datagram_test_send_numbered (0);
		datagram_test_wait (1);

		datagram_test_end ();
	}

}

static void datagram_tests_backend (const CerverEventsBackend backend) {

	test_datagram_echo (backend, AF_INET);
	test_datagram_echo (backend, AF_INET6);
	test_datagram_batches (backend);
	test_datagram_truncated (backend);
	test_datagram_close_inside (backend);
	test_datagram_refused (backend);
	test_datagram_burst (backend);
	test_datagram_unread (backend);

}

void events_tests_datagram (void) {

	(void) printf ("\nTesting DATAGRAM...\n");

	test_datagram_null ();

	if (!test_backend_is (TEST_BACKEND_EPOLL)) datagram_tests_backend (CERVER_EVENTS_BACKEND_URING);

	if (!test_backend_is (TEST_BACKEND_URING)) datagram_tests_backend (CERVER_EVENTS_BACKEND_EPOLL);

	(void) printf ("Done!\n");

}
