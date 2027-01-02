#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

// the parameters that only a server can send (RFC 9000 section 18.2)
#define QUIC_PARAMETERS_OF_SERVER				(				\
	(1u << QUIC_PARAMETER_ORIGINAL_ID)							\
	| (1u << QUIC_PARAMETER_RESET_TOKEN)						\
	| (1u << QUIC_PARAMETER_PREFERRED_ADDRESS)					\
	| (1u << QUIC_PARAMETER_RETRY_ID)							\
)

void quic_parameters_init (QuicParameters *parameters) {

	(void) memset (parameters, 0, sizeof (QuicParameters));

	parameters->udp_payload_size = QUIC_UDP_PAYLOAD_SIZE_DEFAULT;
	parameters->ack_delay_exponent = QUIC_ACK_DELAY_EXPONENT_DEFAULT;
	parameters->ack_delay = QUIC_ACK_DELAY_DEFAULT;
	parameters->active_ids = QUIC_ACTIVE_IDS_DEFAULT;

}

bool quic_parameters_has (const QuicParameters *parameters, const QuicParameter parameter) {

	return (parameters->present & (1u << parameter)) != 0;

}

void quic_parameters_mark (QuicParameters *parameters, const QuicParameter parameter) {

	parameters->present |= (1u << parameter);

}

// the parameters that are only an integer, NULL for the other ones
static const u64 *quic_parameters_integer (const QuicParameters *parameters, const QuicParameter parameter) {

	const u64 *value = NULL;

	switch (parameter) {
		case QUIC_PARAMETER_IDLE_TIMEOUT: value = &parameters->idle_timeout; break;
		case QUIC_PARAMETER_UDP_PAYLOAD_SIZE: value = &parameters->udp_payload_size; break;
		case QUIC_PARAMETER_DATA: value = &parameters->data; break;
		case QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL: value = &parameters->stream_data_bidi_local; break;
		case QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE: value = &parameters->stream_data_bidi_remote; break;
		case QUIC_PARAMETER_STREAM_DATA_UNI: value = &parameters->stream_data_uni; break;
		case QUIC_PARAMETER_STREAMS_BIDI: value = &parameters->streams_bidi; break;
		case QUIC_PARAMETER_STREAMS_UNI: value = &parameters->streams_uni; break;
		case QUIC_PARAMETER_ACK_DELAY_EXPONENT: value = &parameters->ack_delay_exponent; break;
		case QUIC_PARAMETER_ACK_DELAY: value = &parameters->ack_delay; break;
		case QUIC_PARAMETER_ACTIVE_IDS: value = &parameters->active_ids; break;

		default: break;
	}

	return value;

}

#pragma region read

static bool quic_parameters_integer_is_valid (const QuicParameter parameter, const u64 value) {

	bool valid = true;

	switch (parameter) {
		case QUIC_PARAMETER_UDP_PAYLOAD_SIZE: valid = (value >= QUIC_DATAGRAM_SIZE_MIN); break;
		case QUIC_PARAMETER_ACK_DELAY_EXPONENT: valid = (value <= QUIC_ACK_DELAY_EXPONENT_MAX); break;
		case QUIC_PARAMETER_ACK_DELAY: valid = (value < QUIC_ACK_DELAY_LIMIT); break;
		case QUIC_PARAMETER_ACTIVE_IDS: valid = (value >= QUIC_ACTIVE_IDS_DEFAULT); break;

		case QUIC_PARAMETER_STREAMS_BIDI:
		case QUIC_PARAMETER_STREAMS_UNI:
			valid = (value <= QUIC_STREAMS_MAX);
			break;

		default: break;
	}

	return valid;

}

// the integer takes the whole value
static u8 quic_parameters_read_integer (QuicReader *reader, const QuicParameter parameter, u64 *value) {

	return !value
		|| quic_varint_read (reader, value)
		|| quic_reader_left (reader)
		|| !quic_parameters_integer_is_valid (parameter, *value);

}

static u8 quic_parameters_read_id (QuicReader *reader, const size_t length, QuicConnectionId *id) {

	const u8 *bytes = NULL;

	return quic_reader_take (reader, length, &bytes) || quic_connection_id_set (id, bytes, length);

}

static u8 quic_parameters_read_token (QuicReader *reader, u8 *token) {

	const u8 *bytes = NULL;
	const u8 retval = quic_reader_take (reader, QUIC_RESET_TOKEN_SIZE, &bytes) || quic_reader_left (reader);
	if (!retval) (void) memcpy (token, bytes, QUIC_RESET_TOKEN_SIZE);

	return retval;

}

// the two addresses, an id that is not empty and its token
static u8 quic_parameters_read_preferred (QuicReader *reader, QuicParameters *parameters) {

	const u8 *addresses = NULL;
	u8 length = 0;

	const u8 retval = quic_reader_take (reader, QUIC_PREFERRED_ADDRESSES_SIZE, &addresses)
		|| quic_reader_byte (reader, &length)
		|| !length
		|| quic_parameters_read_id (reader, length, &parameters->preferred_id)
		|| quic_parameters_read_token (reader, parameters->preferred_token);

	if (!retval) (void) memcpy (parameters->preferred_addresses, addresses, QUIC_PREFERRED_ADDRESSES_SIZE);

	return retval;

}

static u8 quic_parameters_read_value (QuicParameters *parameters, const QuicParameter parameter, QuicReader *reader) {

	u8 retval = 0;

	const size_t length = quic_reader_left (reader);

	switch (parameter) {
		case QUIC_PARAMETER_ORIGINAL_ID: retval = quic_parameters_read_id (reader, length, &parameters->original_id); break;
		case QUIC_PARAMETER_INITIAL_ID: retval = quic_parameters_read_id (reader, length, &parameters->initial_id); break;
		case QUIC_PARAMETER_RETRY_ID: retval = quic_parameters_read_id (reader, length, &parameters->retry_id); break;

		case QUIC_PARAMETER_RESET_TOKEN: retval = quic_parameters_read_token (reader, parameters->reset_token); break;
		case QUIC_PARAMETER_PREFERRED_ADDRESS: retval = quic_parameters_read_preferred (reader, parameters); break;

		// it says something only by being there
		case QUIC_PARAMETER_NO_MIGRATION: retval = length ? 1 : 0; break;

		default:
			retval = quic_parameters_read_integer (
				reader, parameter, (u64 *) quic_parameters_integer (parameters, parameter)
			);
			break;
	}

	return retval;

}

QuicError quic_parameters_read (
	QuicParameters *parameters, const u8 *data, const size_t length, const bool server
) {

	quic_parameters_init (parameters);

	QuicReader reader;
	quic_reader_init (&reader, data, length);

	u8 failed = 0;
	while (!failed && quic_reader_left (&reader)) {
		u64 id = 0;
		u64 size = 0;
		const u8 *bytes = NULL;

		failed = quic_varint_read (&reader, &id)
			|| quic_varint_read (&reader, &size)
			|| quic_reader_take (&reader, size, &bytes);

		if (!failed && (id < QUIC_PARAMETER_COUNT)) {
			const QuicParameter parameter = (QuicParameter) id;

			QuicReader value;
			quic_reader_init (&value, bytes, (size_t) size);

			failed = quic_parameters_has (parameters, parameter)
				|| (!server && (QUIC_PARAMETERS_OF_SERVER & (1u << parameter)))
				|| quic_parameters_read_value (parameters, parameter, &value);

			quic_parameters_mark (parameters, parameter);
		}
	}

	return failed ? QUIC_ERROR_TRANSPORT_PARAMETER : QUIC_ERROR_NONE;

}

#pragma endregion

#pragma region write

static u8 quic_parameters_write_bytes (
	QuicWriter *writer, const QuicParameter parameter, const u8 *bytes, const size_t length
) {

	return quic_varint_write (writer, parameter)
		|| quic_varint_write (writer, length)
		|| quic_writer_put (writer, bytes, length);

}

static u8 quic_parameters_write_preferred (const QuicParameters *parameters, QuicWriter *writer) {

	const QuicConnectionId *id = &parameters->preferred_id;

	return quic_varint_write (writer, QUIC_PARAMETER_PREFERRED_ADDRESS)
		|| quic_varint_write (writer, QUIC_PREFERRED_ADDRESSES_SIZE + sizeof (u8) + id->length + QUIC_RESET_TOKEN_SIZE)
		|| quic_writer_put (writer, parameters->preferred_addresses, QUIC_PREFERRED_ADDRESSES_SIZE)
		|| quic_writer_byte (writer, id->length)
		|| quic_writer_put (writer, id->bytes, id->length)
		|| quic_writer_put (writer, parameters->preferred_token, QUIC_RESET_TOKEN_SIZE);

}

static u8 quic_parameters_write_integer (QuicWriter *writer, const QuicParameter parameter, const u64 *value) {

	return !value
		|| quic_varint_write (writer, parameter)
		|| quic_varint_write (writer, quic_varint_size (*value))
		|| quic_varint_write (writer, *value);

}

static u8 quic_parameters_write_one (
	const QuicParameters *parameters, const QuicParameter parameter, QuicWriter *writer
) {

	u8 retval = 0;

	const QuicConnectionId *id = NULL;

	switch (parameter) {
		case QUIC_PARAMETER_ORIGINAL_ID: id = &parameters->original_id; break;
		case QUIC_PARAMETER_INITIAL_ID: id = &parameters->initial_id; break;
		case QUIC_PARAMETER_RETRY_ID: id = &parameters->retry_id; break;

		case QUIC_PARAMETER_RESET_TOKEN:
			retval = quic_parameters_write_bytes (writer, parameter, parameters->reset_token, QUIC_RESET_TOKEN_SIZE);
			break;

		case QUIC_PARAMETER_PREFERRED_ADDRESS: retval = quic_parameters_write_preferred (parameters, writer); break;
		case QUIC_PARAMETER_NO_MIGRATION: retval = quic_parameters_write_bytes (writer, parameter, NULL, 0); break;

		default:
			retval = quic_parameters_write_integer (writer, parameter, quic_parameters_integer (parameters, parameter));
			break;
	}

	if (id) retval = quic_parameters_write_bytes (writer, parameter, id->bytes, id->length);

	return retval;

}

u8 quic_parameters_write (const QuicParameters *parameters, QuicWriter *writer) {

	u8 retval = 0;

	for (int i = 0; !retval && (i < QUIC_PARAMETER_COUNT); i++) {
		const QuicParameter parameter = (QuicParameter) i;
		if (quic_parameters_has (parameters, parameter)) retval = quic_parameters_write_one (parameters, parameter, writer);
	}

	return retval;

}

#pragma endregion
