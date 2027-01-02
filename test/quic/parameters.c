#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define PARAMETERS_TEST_ROOM			512
#define PARAMETERS_TEST_BYTES			48

static void parameters_test_all (QuicParameters *parameters, const bool server) {

	quic_parameters_init (parameters);

	const u8 id[] = { 1, 2, 3, 4 };
	test_check_unsigned_eq (quic_connection_id_set (&parameters->original_id, id, 4), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&parameters->initial_id, id, 0), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&parameters->retry_id, id, 3), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&parameters->preferred_id, id, 2), 0, NULL);
	(void) memset (parameters->reset_token, 5, sizeof (parameters->reset_token));
	(void) memset (parameters->preferred_token, 6, sizeof (parameters->preferred_token));
	(void) memset (parameters->preferred_addresses, 7, sizeof (parameters->preferred_addresses));
	parameters->idle_timeout = 30000;
	parameters->udp_payload_size = QUIC_DATAGRAM_SIZE_MIN;
	parameters->data = QUIC_VARINT_MAX;
	parameters->stream_data_bidi_local = 1;
	parameters->stream_data_bidi_remote = 2;
	parameters->stream_data_uni = 3;
	parameters->streams_bidi = QUIC_STREAMS_MAX;
	parameters->streams_uni = 100;
	parameters->ack_delay_exponent = QUIC_ACK_DELAY_EXPONENT_MAX;
	parameters->ack_delay = QUIC_ACK_DELAY_LIMIT - 1;
	parameters->active_ids = 8;

	for (int i = 0; i < QUIC_PARAMETER_COUNT; i++) {
		const bool of_server = (i == QUIC_PARAMETER_ORIGINAL_ID) || (i == QUIC_PARAMETER_RESET_TOKEN)
			|| (i == QUIC_PARAMETER_PREFERRED_ADDRESS) || (i == QUIC_PARAMETER_RETRY_ID);

		if (server || !of_server) quic_parameters_mark (parameters, (QuicParameter) i);
	}

}

static size_t parameters_test_write (const QuicParameters *parameters, u8 *bytes) {

	QuicWriter writer;
	quic_writer_init (&writer, bytes, PARAMETERS_TEST_ROOM);
	test_check_unsigned_eq (quic_parameters_write (parameters, &writer), 0, NULL);

	return writer.length;

}

static void test_parameters_both (void) {

	QuicParameters parameters;
	parameters_test_all (&parameters, true);

	u8 bytes[PARAMETERS_TEST_ROOM];
	const size_t length = parameters_test_write (&parameters, bytes);

	QuicParameters read;
	test_check_int_eq (quic_parameters_read (&read, bytes, length, true), QUIC_ERROR_NONE, NULL);

	test_check_unsigned_eq (read.present, parameters.present, NULL);
	test_check_true (quic_connection_id_equal (&read.original_id, &parameters.original_id));
	test_check_true (quic_connection_id_equal (&read.initial_id, &parameters.initial_id));
	test_check_true (quic_connection_id_equal (&read.retry_id, &parameters.retry_id));
	test_check_true (quic_connection_id_equal (&read.preferred_id, &parameters.preferred_id));
	test_check_int_eq (memcmp (read.reset_token, parameters.reset_token, sizeof (read.reset_token)), 0, NULL);
	test_check_int_eq (memcmp (read.preferred_token, parameters.preferred_token, sizeof (read.preferred_token)), 0, NULL);
	test_check_int_eq (
		memcmp (read.preferred_addresses, parameters.preferred_addresses, sizeof (read.preferred_addresses)), 0, NULL
	);
	test_check_true (read.idle_timeout == parameters.idle_timeout);
	test_check_true (read.udp_payload_size == parameters.udp_payload_size);
	test_check_true (read.data == parameters.data);
	test_check_true (read.stream_data_bidi_local == parameters.stream_data_bidi_local);
	test_check_true (read.stream_data_bidi_remote == parameters.stream_data_bidi_remote);
	test_check_true (read.stream_data_uni == parameters.stream_data_uni);
	test_check_true (read.streams_bidi == parameters.streams_bidi);
	test_check_true (read.streams_uni == parameters.streams_uni);
	test_check_true (read.ack_delay_exponent == parameters.ack_delay_exponent);
	test_check_true (read.ack_delay == parameters.ack_delay);
	test_check_true (read.active_ids == parameters.active_ids);

	// a client can send the ones that are not only of a server
	parameters_test_all (&parameters, false);
	const size_t client = parameters_test_write (&parameters, bytes);
	test_check_int_eq (quic_parameters_read (&read, bytes, client, false), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq (read.present, parameters.present, NULL);

	// without room
	QuicWriter writer;
	for (size_t size = 0; size < client; size++) {
		quic_writer_init (&writer, bytes, size);
		test_check_unsigned_eq (quic_parameters_write (&parameters, &writer), 1, NULL);
	}

}

// a cut is only right between two parameters
static void test_parameters_cut (void) {

	QuicParameters parameters;
	parameters_test_all (&parameters, true);

	u8 whole[PARAMETERS_TEST_ROOM];
	const size_t length = parameters_test_write (&parameters, whole);

	size_t taken = 0;
	for (size_t cut = 0; cut <= length; cut++) {
		u8 *bytes = (u8 *) malloc (cut ? cut : 1);
		test_check_ptr (bytes);
		(void) memcpy (bytes, whole, cut);

		QuicParameters read;
		if (quic_parameters_read (&read, bytes, cut, true) == QUIC_ERROR_NONE) taken += 1;

		free (bytes);
	}

	test_check_unsigned_eq ((unsigned int) taken, QUIC_PARAMETER_COUNT + 1, NULL);

}

static void test_parameters_default (void) {

	// nothing, and one that is not known with some bytes
	const u8 unknown[] = { 0x40, 0x52, 0x02, 0xff, 0xff };

	QuicParameters read;
	test_check_int_eq (quic_parameters_read (&read, NULL, 0, false), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (quic_parameters_read (&read, unknown, sizeof (unknown), false), QUIC_ERROR_NONE, NULL);

	test_check_unsigned_eq (read.present, 0, NULL);
	test_check_true (read.udp_payload_size == QUIC_UDP_PAYLOAD_SIZE_DEFAULT);
	test_check_true (read.ack_delay_exponent == QUIC_ACK_DELAY_EXPONENT_DEFAULT);
	test_check_true (read.ack_delay == QUIC_ACK_DELAY_DEFAULT);
	test_check_true (read.active_ids == QUIC_ACTIVE_IDS_DEFAULT);
	test_check_true (read.data == 0);

}

typedef struct ParametersWrong {

	size_t length;
	u8 bytes[PARAMETERS_TEST_BYTES];

} ParametersWrong;

static const ParametersWrong parameters_wrongs[] = {
	// twice the same
	{ 6, { 0x01, 0x01, 0x05, 0x01, 0x01, 0x05 } },
	// an integer with bytes after it, one that is cut by its length, and none
	{ 4, { 0x01, 0x02, 0x05, 0x05 } },
	{ 3, { 0x01, 0x01, 0x40 } },
	{ 2, { 0x01, 0x00 } },
	// a length after the end
	{ 3, { 0x01, 0x02, 0x05 } },
	// the limits of RFC 9000 section 18.2: 1199, 21, 2^14, 1 and 2^60 + 1
	{ 4, { 0x03, 0x02, 0x44, 0xaf } },
	{ 3, { 0x0a, 0x01, 0x15 } },
	{ 6, { 0x0b, 0x04, 0x80, 0x00, 0x40, 0x00 } },
	{ 3, { 0x0e, 0x01, 0x01 } },
	{ 10, { 0x08, 0x08, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } },
	{ 10, { 0x09, 0x08, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } },
	// a flag with a value, an id that is too long, and a token of 15 and of 17
	{ 3, { 0x0c, 0x01, 0x00 } },
	{ 23, { 0x0f, 0x15 } },
	{ 17, { 0x02, 0x0f } },
	{ 19, { 0x02, 0x11 } },
	// a preferred address without an id, and one with a byte after it
	{ 43, { 0x0d, 0x29 } },
	{ 45, { 0x0d, 0x2b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01 } }
};

static void test_parameters_wrong (void) {

	for (size_t i = 0; i < (sizeof (parameters_wrongs) / sizeof (parameters_wrongs[0])); i++) {
		QuicParameters read;
		test_check_int_eq (
			quic_parameters_read (&read, parameters_wrongs[i].bytes, parameters_wrongs[i].length, true),
			QUIC_ERROR_TRANSPORT_PARAMETER, NULL
		);
	}

}

// the ones that only a server can send, each one right
static void test_parameters_of_server (void) {

	const QuicParameter only[] = {
		QUIC_PARAMETER_ORIGINAL_ID, QUIC_PARAMETER_RESET_TOKEN, QUIC_PARAMETER_PREFERRED_ADDRESS, QUIC_PARAMETER_RETRY_ID
	};

	for (size_t i = 0; i < (sizeof (only) / sizeof (only[0])); i++) {
		QuicParameters parameters;
		parameters_test_all (&parameters, true);
		parameters.present = 0;
		quic_parameters_mark (&parameters, only[i]);

		u8 bytes[PARAMETERS_TEST_ROOM];
		const size_t length = parameters_test_write (&parameters, bytes);

		QuicParameters read;
		test_check_int_eq (quic_parameters_read (&read, bytes, length, true), QUIC_ERROR_NONE, NULL);
		test_check_int_eq (quic_parameters_read (&read, bytes, length, false), QUIC_ERROR_TRANSPORT_PARAMETER, NULL);
	}

}

void quic_tests_parameters (void) {

	(void) printf ("Testing QUIC parameters...\n");

	test_run (test_parameters_both);
	test_run (test_parameters_cut);
	test_run (test_parameters_default);
	test_run (test_parameters_wrong);
	test_run (test_parameters_of_server);

}
