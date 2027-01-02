#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"

#include "../quic/datagram.h"

// what a peer that ended the handshake can do: its packets are authentic, and their frames are any ones
// the input is a list of steps, the first byte of each one says what happens; after each one the counts of the
// connection are done again from its streams and its packets

#define FUZZ_STREAMS_SERVER_BIT			0x01
#define FUZZ_STREAMS_STEPS				8

#define FUZZ_STREAMS_ID_LENGTH			8
#define FUZZ_STREAMS_DATAGRAM			1200
#define FUZZ_STREAMS_FRAMES				1100
#define FUZZ_STREAMS_SENDS				512
#define FUZZ_STREAMS_HELD				16

#define FUZZ_STREAMS_WINDOW				5000
#define FUZZ_STREAMS_DATA				12000
#define FUZZ_STREAMS_COUNT				6
#define FUZZ_STREAMS_TIME_UNIT			500

static CryptoTlsContext *fuzz_streams_context = NULL;

typedef struct FuzzStreams {

	const u8 *input;
	size_t left;

	QuicConnection *connection;
	QuicKeys keys;
	u64 number;
	u64 now;

	QuicStream *held[FUZZ_STREAMS_HELD];
	// the frames of the input are written as they are: the bytes of the streams can be any ones
	bool raw;

} FuzzStreams;

static void fuzz_streams_check (const bool right) {

	if (!right) abort ();

}

static u8 fuzz_streams_take (FuzzStreams *fuzz) {

	u8 value = 0;

	if (fuzz->left) {
		value = *fuzz->input;
		fuzz->input += 1;
		fuzz->left -= 1;
	}

	return value;

}

static u16 fuzz_streams_take_pair (FuzzStreams *fuzz) {

	const u8 high = fuzz_streams_take (fuzz);

	return (u16) ((high << 8) | fuzz_streams_take (fuzz));

}

static u8 fuzz_streams_byte (const u64 id, const u64 offset) {

	return (u8) ((id * 31) + (offset * 7) + (offset >> 8));

}

static void fuzz_streams_parameters (QuicParameters *parameters) {

	quic_parameters_init (parameters);
	parameters->data = FUZZ_STREAMS_DATA;
	parameters->stream_data_bidi_local = FUZZ_STREAMS_WINDOW;
	parameters->stream_data_bidi_remote = FUZZ_STREAMS_WINDOW;
	parameters->stream_data_uni = FUZZ_STREAMS_WINDOW;
	parameters->streams_bidi = FUZZ_STREAMS_COUNT;
	parameters->streams_uni = FUZZ_STREAMS_COUNT;

}

// a connection that is confirmed without a handshake, with secrets that this side also has
static void fuzz_streams_start (FuzzStreams *fuzz, const bool server) {

	if (!fuzz_streams_context) {
		char error[TLS_ERROR_SIZE] = { 0 };
		TlsSettings *settings = tls_settings_create ();
		fuzz_streams_check (settings && !tls_settings_set_alpn (settings, "h3"));
		fuzz_streams_context = cerver_crypto_provider_tls_context_create (settings, false, false, error, sizeof (error));
		tls_settings_delete (settings);
		fuzz_streams_check (fuzz_streams_context != NULL);
	}

	QuicParameters parameters;
	fuzz_streams_parameters (&parameters);

	const u8 bytes[FUZZ_STREAMS_ID_LENGTH] = { 1 };

	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = fuzz_streams_context;
	options.server_name = "localhost";
	options.parameters = &parameters;
	options.skip_seed = 1;
	(void) quic_connection_id_set (&options.own_id, bytes, sizeof (bytes));
	(void) quic_connection_id_set (&options.original_id, bytes, sizeof (bytes));

	fuzz->connection = quic_connection_create (&options);
	fuzz_streams_check (fuzz->connection != NULL);

	QuicConnection *connection = fuzz->connection;

	u8 read[QUIC_SECRET_SIZE_MAX] = { 1 };
	u8 write[QUIC_SECRET_SIZE_MAX] = { 2 };
	fuzz_streams_check (
		!quic_connection_secret (connection, QUIC_LEVEL_APPLICATION, false, QUIC_CIPHER_AES_128_GCM, read)
		&& !quic_connection_secret (connection, QUIC_LEVEL_APPLICATION, true, QUIC_CIPHER_AES_128_GCM, write)
		&& !quic_keys_create (&fuzz->keys, QUIC_CIPHER_AES_128_GCM, read, true, true, NULL)
	);

	quic_connection_discard (connection, QUIC_LEVEL_INITIAL);
	quic_connection_discard (connection, QUIC_LEVEL_HANDSHAKE);

	// the streams do not know TLS: a side is a server only for its ids
	quic_streams_end (&connection->streams);
	quic_streams_init (&connection->streams, server, &parameters);
	quic_streams_start (&connection->streams, &parameters);
	connection->server = server;
	connection->heard = true;
	connection->state = QUIC_CONNECTION_STATE_CONFIRMED;

}

static void fuzz_streams_packet (FuzzStreams *fuzz, const u8 *frames, const size_t length) {

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = QUIC_PACKET_TYPE_SHORT;
	packet.destination = fuzz->connection->own_id;

	u8 datagram[FUZZ_STREAMS_DATAGRAM] = { 0 };
	const size_t header = quic_packet_header_size (&packet, QUIC_NUMBER_SIZE_MAX);

	QuicWriter writer;
	quic_writer_init (&writer, datagram, sizeof (datagram));
	fuzz_streams_check (!quic_packet_header_write (&writer, &packet, false, fuzz->number, QUIC_NUMBER_SIZE_MAX, length));
	(void) memcpy (datagram + header, frames, length);
	fuzz_streams_check (!quic_protection_seal (
		&fuzz->keys, datagram, header - QUIC_NUMBER_SIZE_MAX, QUIC_NUMBER_SIZE_MAX, length, fuzz->number
	));
	fuzz->number += 1;

	quic_test_receive (fuzz->connection, datagram, header + length + QUIC_TAG_SIZE, fuzz->now);

}

// a STREAM with the bytes that its place says
static void fuzz_streams_data (FuzzStreams *fuzz) {

	u8 bytes[FUZZ_STREAMS_FRAMES];
	const u8 flags = fuzz_streams_take (fuzz);

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	frame.type = QUIC_FRAME_TYPE_STREAM;
	frame.as.data.stream = flags & 0x1f;
	frame.as.data.end = (flags & 0x20) != 0;
	frame.as.data.offset = fuzz_streams_take_pair (fuzz) % (FUZZ_STREAMS_WINDOW * 3);
	frame.as.data.length = fuzz_streams_take_pair (fuzz) % (FUZZ_STREAMS_FRAMES - 32);
	for (size_t i = 0; i < frame.as.data.length; i++) {
		bytes[i] = fuzz_streams_byte (frame.as.data.stream, frame.as.data.offset + i);
	}
	frame.as.data.data = bytes;

	u8 payload[FUZZ_STREAMS_FRAMES];
	QuicWriter writer;
	quic_writer_init (&writer, payload, sizeof (payload));
	fuzz_streams_check (!quic_frame_write (&writer, &frame));
	while (writer.length < QUIC_NUMBER_SIZE_MAX) (void) quic_writer_byte (&writer, QUIC_FRAME_TYPE_PADDING);

	fuzz_streams_packet (fuzz, payload, writer.length);

}

static void fuzz_streams_raw (FuzzStreams *fuzz) {

	size_t length = fuzz_streams_take_pair (fuzz) % FUZZ_STREAMS_FRAMES;
	if (length > fuzz->left) length = fuzz->left;

	fuzz->raw = true;
	if (length) fuzz_streams_packet (fuzz, fuzz->input, length);

	fuzz->input += length;
	fuzz->left -= length;

}

// everything that the connection sends can be read
static void fuzz_streams_send (FuzzStreams *fuzz) {

	u8 datagram[FUZZ_STREAMS_DATAGRAM];
	unsigned int count = 0;
	while (quic_test_send (fuzz->connection, datagram, sizeof (datagram), fuzz->now)) {
		count += 1;
		fuzz_streams_check (count < FUZZ_STREAMS_SENDS);
	}

}

static void fuzz_streams_application (FuzzStreams *fuzz) {

	const u8 what = fuzz_streams_take (fuzz);
	const u8 index = fuzz_streams_take (fuzz) % FUZZ_STREAMS_HELD;
	QuicStream *stream = fuzz->held[index];

	if (!stream) {
		fuzz->held[index] = (what & 1)
			? quic_streams_accept (&fuzz->connection->streams) : quic_streams_open (&fuzz->connection->streams, (what & 2) != 0);
	}

	else switch (what % 6) {
		case 0: {
			const u8 bytes[FUZZ_STREAMS_DATAGRAM] = { 0 };
			(void) quic_stream_write (stream, bytes, fuzz_streams_take_pair (fuzz) % sizeof (bytes), (what & 0x80) != 0);
		} break;

		case 1:
		case 2: {
			const u8 *data = NULL;
			const size_t ready = quic_stream_peek (stream, &data);
			if (!fuzz->raw) for (size_t i = 0; i < ready; i++) {
				fuzz_streams_check (data[i] == fuzz_streams_byte (stream->id, stream->input.read + i));
			}
			quic_stream_read (stream, (what & 0x80) ? (ready / 2) : ready);
		} break;

		case 3: quic_stream_reset (stream, what); break;
		case 4: quic_stream_stop (stream, what); break;

		default:
			quic_stream_release (stream);
			fuzz->held[index] = NULL;
			break;
	}

}

static void fuzz_streams_counts (const FuzzStreams *fuzz) {

	const QuicConnection *connection = fuzz->connection;
	const QuicStreams *streams = &connection->streams;

	fuzz_streams_check (streams->consumed <= streams->received);
	fuzz_streams_check (streams->received <= streams->receive_limit);
	fuzz_streams_check (streams->sent <= streams->send_limit);

	size_t count = 0;
	for (size_t i = 0; i < streams->size; i++) {
		for (const QuicStream *stream = streams->table[i]; stream; stream = stream->next) {
			count += 1;

			fuzz_streams_check (stream->input.read <= stream->highest);
			fuzz_streams_check (stream->consumed <= stream->highest);
			fuzz_streams_check (stream->highest <= stream->receive_limit);
			fuzz_streams_check (stream->output.sent <= stream->send_limit);
			fuzz_streams_check ((stream->output.base <= stream->output.sent) && (stream->output.sent <= stream->output.end));
			fuzz_streams_check (stream->input.received.count <= (QUIC_INPUT_SPANS_MAX + 1));
		}
	}
	fuzz_streams_check (count == streams->count);
	for (int kind = 0; kind < QUIC_STREAM_KINDS; kind++) {
		fuzz_streams_check (streams->peer[kind].opened <= streams->peer[kind].limit);
		fuzz_streams_check (streams->own[kind].opened <= streams->own[kind].limit);
	}

	u64 in_flight = 0;
	size_t waiting = 0;
	const QuicSent *sent = &connection->spaces[QUIC_LEVEL_APPLICATION].sent;
	for (size_t i = 0; i < sent->count; i++) {
		const QuicSentPacket *packet = &sent->packets[(sent->start + i) & (sent->size - 1)];
		if (packet->state == QUIC_SENT_STATE_SENT) {
			// the ones of a path are not of the window
			if (packet->generation == connection->recovery.generation) in_flight += packet->size;
			waiting += packet->eliciting;
		}
	}
	fuzz_streams_check (in_flight == connection->recovery.congestion.in_flight);
	fuzz_streams_check (waiting == sent->waiting);
	fuzz_streams_check (sent->count <= QUIC_SENT_PACKETS_MAX);

	size_t states = 0;
	for (int i = 0; i < QUIC_SENT_STATES; i++) states += sent->states[i];
	fuzz_streams_check (states == sent->count);
	fuzz_streams_check (connection->recovery.congestion.window >= (QUIC_WINDOW_PACKETS_MIN * QUIC_DATAGRAM_SIZE_MIN));

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size > 1) {
		FuzzStreams fuzz;
		(void) memset (&fuzz, 0, sizeof (FuzzStreams));
		fuzz.input = data + 1;
		fuzz.left = size - 1;
		fuzz.now = 1;

		fuzz_streams_start (&fuzz, (data[0] & FUZZ_STREAMS_SERVER_BIT) != 0);

		while (fuzz.left && quic_connection_is_open (fuzz.connection)) {
			switch (fuzz_streams_take (&fuzz) % FUZZ_STREAMS_STEPS) {
				case 0:
				case 1: fuzz_streams_data (&fuzz); break;
				case 2: fuzz_streams_raw (&fuzz); break;
				case 3:
				case 4: fuzz_streams_application (&fuzz); break;
				case 5: fuzz_streams_send (&fuzz); break;
				case 6: fuzz.now += ((u64) fuzz_streams_take_pair (&fuzz)) * FUZZ_STREAMS_TIME_UNIT; break;

				// to the next thing that its clock has
				default: {
					const u64 deadline = quic_connection_deadline (fuzz.connection);
					if (deadline > fuzz.now) fuzz.now = deadline;
					quic_connection_expire (fuzz.connection, fuzz.now);
					fuzz_streams_send (&fuzz);
					fuzz_streams_check (
						!quic_connection_is_open (fuzz.connection) || (quic_connection_deadline (fuzz.connection) > fuzz.now)
					);
				} break;
			}

			if (quic_connection_is_open (fuzz.connection)) fuzz_streams_counts (&fuzz);
		}

		quic_keys_end (&fuzz.keys);
		quic_connection_delete (fuzz.connection);
	}

	return 0;

}
