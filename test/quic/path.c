#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define PATH_TEST_TIMEOUT				1000000

static struct sockaddr_storage path_address (const char *text, const u16 port) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	struct sockaddr_in *four = (struct sockaddr_in *) &address;
	struct sockaddr_in6 *six = (struct sockaddr_in6 *) &address;

	if (inet_pton (AF_INET, text, &four->sin_addr) == 1) {
		four->sin_family = AF_INET;
		four->sin_port = htons (port);
	}

	else {
		test_check_int_eq (inet_pton (AF_INET6, text, &six->sin6_addr), 1, NULL);
		six->sin6_family = AF_INET6;
		six->sin6_port = htons (port);
	}

	return address;

}

static void test_path_addresses (void) {

	const struct sockaddr_storage four = path_address ("10.1.2.3", 7);
	const struct sockaddr_storage port = path_address ("10.1.2.3", 8);
	const struct sockaddr_storage other = path_address ("10.1.2.4", 7);
	const struct sockaddr_storage six = path_address ("2001:db8::1", 7);
	const struct sockaddr_storage six_other = path_address ("2001:db8::2", 7);
	struct sockaddr_storage scope = six;
	((struct sockaddr_in6 *) &scope)->sin6_scope_id = 4;

	test_check_true (quic_address_equal (&four, &four));
	test_check_false (quic_address_equal (&four, &port));
	test_check_false (quic_address_equal (&four, &other));
	test_check_false (quic_address_equal (&four, &six));
	test_check_true (quic_address_equal (&six, &six));
	test_check_false (quic_address_equal (&six, &six_other));
	test_check_false (quic_address_equal (&six, &scope));

	QuicPath path;
	quic_path_init (&path, &four, &six, false);
	test_check_true (quic_path_same_network (&path, &port));
	test_check_false (quic_path_same_network (&path, &other));

	// the clients of version 6 have many addresses, and the ones of version 4 one each
	const struct sockaddr_storage site = path_address ("2001:db8:0:1::1", 7);
	const struct sockaddr_storage mapped = path_address ("::ffff:10.1.2.3", 7);
	const struct sockaddr_storage mapped_other = path_address ("::ffff:10.1.2.4", 7);
	test_check_true (quic_address_same_site (&six, &six_other));
	test_check_false (quic_address_same_site (&six, &site));
	test_check_false (quic_address_same_site (&six, &four));
	test_check_true (quic_address_same_site (&four, &port));
	test_check_false (quic_address_same_site (&four, &other));
	test_check_true (quic_address_same_site (&mapped, &mapped));
	test_check_false (quic_address_same_site (&mapped, &mapped_other));

	test_check_unsigned_eq (quic_address_site (&six), quic_address_site (&six_other), NULL);
	test_check_unsigned_eq (quic_address_site (&four), quic_address_site (&port), NULL);
	test_check_true (quic_address_site (&six) != quic_address_site (&site));
	test_check_true (quic_address_site (&four) != quic_address_site (&other));
	test_check_true (quic_address_site (&mapped) != quic_address_site (&mapped_other));

	const char *inner[] = { "0.0.0.0", "::", "::ffff:0.0.0.0", "127.0.0.1", "127.9.9.9", "169.254.1.1", "::1", "fe80::1", "::ffff:127.0.0.1", "::ffff:169.254.7.7" };
	for (size_t i = 0; i < (sizeof (inner) / sizeof (inner[0])); i++) {
		const struct sockaddr_storage address = path_address (inner[i], 1);
		test_check (quic_address_is_inner (&address), inner[i]);
	}

	const char *outer[] = { "10.0.0.1", "192.168.1.1", "128.0.0.1", "169.255.0.1", "2001:db8::1", "::ffff:10.0.0.1" };
	for (size_t i = 0; i < (sizeof (outer) / sizeof (outer[0])); i++) {
		const struct sockaddr_storage address = path_address (outer[i], 1);
		test_check (!quic_address_is_inner (&address), outer[i]);
	}

}

static void path_create (QuicPath *path, const bool valid) {

	const struct sockaddr_storage peer = path_address ("10.1.2.3", 7);
	quic_path_init (path, &peer, &peer, valid);
	path->has_id = true;

}

static void test_path_room (void) {

	QuicPath path;
	path_create (&path, false);
	test_check_true (quic_path_room (&path, 1200) == 0);
	test_check_false (quic_path_has_room (&path, 1));

	path.received = 400;
	test_check_true (quic_path_has_room (&path, 1200));
	path.sent = 1;
	test_check_false (quic_path_has_room (&path, 1200));
	test_check_true (quic_path_room (&path, 1200) == 1199);
	path.sent = 1300;
	test_check_true (quic_path_room (&path, 1200) == 0);

	path.state = QUIC_PATH_STATE_VALID;
	test_check_true (quic_path_has_room (&path, 1200));
	path.has_id = false;
	test_check_false (quic_path_has_room (&path, 1200));

}

static void path_write (QuicPath *path, const u64 now, const bool small, QuicFrame frames[4], unsigned int *count) {

	u8 bytes[64];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_path_write (path, &writer, small, now, PATH_TEST_TIMEOUT), 0, NULL);

	QuicReader reader;
	quic_reader_init (&reader, bytes, writer.length);
	*count = 0;
	while (quic_reader_left (&reader)) {
		test_check_true (*count < 4);
		test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_SHORT, &frames[*count]), QUIC_ERROR_NONE, NULL);
		*count += 1;
	}

}

// each challenge is another one, waits more than the last one, and any of the last ones can be answered
static void test_path_challenge (void) {

	QuicPath path;
	path_create (&path, true);
	path.state = QUIC_PATH_STATE_UNKNOWN;
	path.received = 10000;
	test_check_false (quic_path_waits (&path));
	test_check_true (quic_path_deadline (&path) == QUIC_TIME_NEVER);

	quic_path_challenge (&path, 5, PATH_TEST_TIMEOUT);
	test_check_true (quic_path_waits (&path));
	test_check_true (quic_path_deadline (&path) == (5 + (3 * PATH_TEST_TIMEOUT)));

	QuicFrame frames[4];
	unsigned int count = 0;
	path_write (&path, 5, false, frames, &count);
	test_check_unsigned_eq (count, 1, NULL);
	test_check_int_eq (frames[0].type, QUIC_FRAME_TYPE_PATH_CHALLENGE, NULL);
	test_check_false (quic_path_waits (&path));
	test_check_true (quic_path_deadline (&path) == (5 + PATH_TEST_TIMEOUT));

	const QuicFrame first = frames[0];
	path.challenge_due = true;
	path_write (&path, 5 + PATH_TEST_TIMEOUT, false, frames, &count);
	test_check_true (memcmp (first.as.path, frames[0].as.path, QUIC_PATH_DATA_SIZE) != 0);
	test_check_true (path.challenge_time == (5 + (3 * PATH_TEST_TIMEOUT)));

	u8 other[QUIC_PATH_DATA_SIZE];
	(void) memcpy (other, first.as.path, sizeof (other));
	other[7] ^= 1;
	test_check_false (quic_path_answered (&path, other));
	test_check_int_eq (path.state, QUIC_PATH_STATE_UNKNOWN, NULL);

	test_check_true (quic_path_answered (&path, first.as.path));
	test_check_int_eq (path.state, QUIC_PATH_STATE_VALID, NULL);
	test_check_false (path.small);
	test_check_false (path.validating);

	// an answer that comes twice is nothing
	test_check_false (quic_path_answered (&path, first.as.path));

	quic_path_challenge (&path, 9, PATH_TEST_TIMEOUT);
	path_write (&path, 9, true, frames, &count);
	test_check_true (quic_path_answered (&path, frames[0].as.path));
	test_check_true (path.small);

	// a path that was not asked yet has no answer, also with the bytes of the last time
	quic_path_challenge (&path, 10, PATH_TEST_TIMEOUT);
	test_check_false (quic_path_answered (&path, frames[0].as.path));

}

// only the last three are answered, together: one datagram answers all the ones that asked
static void test_path_answers (void) {

	QuicPath path;
	path_create (&path, true);

	u8 data[QUIC_PATH_DATA_SIZE];
	for (u8 i = 1; i <= 5; i++) {
		(void) memset (data, i, sizeof (data));
		quic_path_asked (&path, data);
	}
	test_check_unsigned_eq (path.n_answers, 3, NULL);

	QuicFrame frames[4];
	unsigned int count = 0;
	test_check_true (quic_path_waits (&path));
	path_write (&path, 1, false, frames, &count);
	test_check_unsigned_eq (count, 3, NULL);
	for (u8 i = 0; i < 3; i++) {
		test_check_int_eq (frames[i].type, QUIC_FRAME_TYPE_PATH_RESPONSE, NULL);
		test_check_unsigned_eq (frames[i].as.path[0], i + 3, NULL);
	}
	test_check_false (quic_path_waits (&path));

}

// a path where nobody says whether the marks arrive is only tested with some datagrams
static void test_path_marks (void) {

	QuicPath path;
	path_create (&path, true);

	unsigned int count = 0;
	while (quic_path_marks (&path) && (count < 100)) {
		path.marked += 1;
		count += 1;
	}
	test_check_unsigned_eq (count, QUIC_PATH_ECN_TESTS, NULL);

	path.ecn = QUIC_PATH_ECN_CAPABLE;
	test_check_true (quic_path_marks (&path));
	path.ecn = QUIC_PATH_ECN_FAILED;
	path.marked = 0;
	test_check_false (quic_path_marks (&path));

}

void quic_tests_path (void) {

	(void) printf ("Testing QUIC paths...\n");

	test_run (test_path_addresses);
	test_run (test_path_room);
	test_run (test_path_challenge);
	test_run (test_path_answers);
	test_run (test_path_marks);

}
