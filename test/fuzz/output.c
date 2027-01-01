#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/events/backend.h"
#include "cerver/events/internal.h"

#include <cerver/http/websockets/codes.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/output.h"

// the queue of the frames that a WebSocket sends: the input is a list of operations over one connection,
// and the queue is checked after each one
// the first byte selects the role, the policy of the queue and whether on_drain () sends again,
// the second one the size of the queue; then each operation has one byte and a parameter of two
// the high bit of an operation runs it in the thread of the loop, without it in another thread
// there are no sockets: the backend only keeps what it was asked to send, and an operation says how much
// of it the kernel took. The loop is never run, its steps are taken by hand: a step is the only way to be
// its current thread, and it gives the connection back what the other threads asked

#define FUZZ_OUTPUT_HEADER_SIZE			2

#define FUZZ_OUTPUT_CLIENT_BIT			0x01
#define FUZZ_OUTPUT_CLOSE_BIT			0x02
#define FUZZ_OUTPUT_REFILL_BIT			0x04

// the sizes of the queue go from the least one to almost 64 KB
#define FUZZ_OUTPUT_QUEUE_STEP			240

#define FUZZ_OUTPUT_OPERATION_SIZE		3
#define FUZZ_OUTPUT_LOOP_BIT			0x80
#define FUZZ_OUTPUT_OPERATION_BITS		0x7F
#define FUZZ_OUTPUT_BYTE_SHIFT			8

// the header of a frame
#define FUZZ_OUTPUT_FIN_BIT				0x80
#define FUZZ_OUTPUT_MASK_BIT			0x80
#define FUZZ_OUTPUT_LENGTH_BITS			0x7F
#define FUZZ_OUTPUT_LENGTH_16			126
#define FUZZ_OUTPUT_LENGTH_64			127

// the parity of the size of a message is its type
#define FUZZ_OUTPUT_TEXT_BIT			0x01

// a big message takes time in each operation, so an input has a limit of them
#define FUZZ_OUTPUT_OPERATIONS_MAX		(1 << 10)

#define FUZZ_OUTPUT_PAYLOAD_SIZE		(1 << 16)
#define FUZZ_OUTPUT_REFILL_SIZE			(1 << 11)

// the clock does not move: no timer expires, but they are armed
#define FUZZ_OUTPUT_NOW					(1 << 20)
#define FUZZ_OUTPUT_SEND_TIMEOUT		1000

#define FUZZ_OUTPUT_SEND_ERROR			(-ECONNRESET)

// a pong that replaces a smaller one does not look at the reserve again: the one that the backend has and the
// newest one that waits can each have grown by a whole payload. The close is not limited by the reserve
#define FUZZ_OUTPUT_PONGS_GROWN			2
#define FUZZ_OUTPUT_CLOSE_SIZE			(													\
	CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE + CERVER_HTTP_WEB_SOCKET_MASK_SIZE				\
	+ CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE													\
)
#define FUZZ_OUTPUT_CONTROL_LIMIT		(													\
	CERVER_HTTP_WEB_SOCKET_CONTROL_RESERVE														\
	+ (FUZZ_OUTPUT_PONGS_GROWN * CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE)						\
	+ FUZZ_OUTPUT_CLOSE_SIZE																	\
)

struct FuzzOutput;

typedef void (*FuzzOutputOperation) (struct FuzzOutput *output, const size_t parameter);

typedef struct FuzzOutputEntry {

	FuzzOutputOperation operation;
	// only the thread of the loop does it
	bool loop_only;

} FuzzOutputEntry;

// what the peer reads
typedef struct FuzzOutputWire {

	CerverHttpWebSocketParser parser;

	// a data message began and its last frame has not arrived
	bool open;
	bool closed;

	u64 frames;
	u64 messages;
	u64 bytes;
	u64 message;

} FuzzOutputWire;

typedef struct FuzzOutput {

	CerverHttpWebSocket *web_socket;

	FuzzOutputOperation operation;
	size_t parameter;

	// what the backend was asked to send
	const char *data;
	size_t length;
	bool in_flight;
	// the backend does not take the next send
	bool refuse;

	// the data frames that the queue took: the payload of each one is filled with its number
	u64 frames;

	// a message that is sent in pieces
	bool stream;
	bool stream_started;
	u8 stream_type;
	size_t stream_size;

	bool refill;
	// a send told that on_drain () will follow
	bool pressured;
	// data that was taken can be dropped
	bool discarded;

	// the messages that left whole in the buffer that the backend sent in part, and their bytes: they are counted
	// with the rest of it, and never when the connection ends before
	u64 part_messages;
	u64 part_bytes;

	FuzzOutputWire wire;

} FuzzOutput;

// what a walk of the list found
typedef struct FuzzOutputWalk {

	const CerverHttpWebSocketOutputFrame *last;
	const CerverHttpWebSocketOutputFrame *control;
	size_t size;
	size_t control_size;
	bool data_waits;

} FuzzOutputWalk;

static FuzzOutput fuzz_output;

static EventLoop fuzz_output_loop;
// the thread that takes a step of this one is not the one of the loop of the connection
static EventLoop fuzz_output_other_loop;
static bool fuzz_output_loops_ready = false;

static u8 fuzz_output_payload[FUZZ_OUTPUT_PAYLOAD_SIZE];

static void fuzz_output_require (const bool condition) {

	if (!condition) abort ();

}

#pragma region wire

static int fuzz_output_wire_data_begin (FuzzOutput *output, const CerverHttpWebSocketFrame *frame) {

	FuzzOutputWire *wire = &output->wire;

	// the frames of a message are together: only its continuations arrive until its last one
	fuzz_output_require (wire->open == (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION));

	wire->open = true;
	wire->frames += 1;

	fuzz_output_require (wire->frames <= output->frames);

	return 0;

}

static int fuzz_output_wire_on_begin (CerverHttpWebSocketParser *parser, const CerverHttpWebSocketFrame *frame) {

	FuzzOutput *output = (FuzzOutput *) parser->data;

	// nothing follows a close
	fuzz_output_require (!output->wire.closed);

	return cerver_http_web_socket_opcode_is_control (frame->opcode) ? 0 : fuzz_output_wire_data_begin (output, frame);

}

static int fuzz_output_wire_on_data (CerverHttpWebSocketParser *parser, u8 *data, size_t size) {

	const FuzzOutput *output = (const FuzzOutput *) parser->data;

	const u8 opcode = parser->frame.opcode;
	const u8 expected = cerver_http_web_socket_opcode_is_control (opcode) ? opcode : (u8) output->wire.frames;

	// the close that the policy of the queue sends has its own payload
	if (opcode != CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE) {
		for (size_t i = 0; i < size; i++) fuzz_output_require (data[i] == expected);
	}

	return 0;

}

static void fuzz_output_wire_data_end (FuzzOutputWire *wire, const CerverHttpWebSocketFrame *frame) {

	wire->message += frame->length;

	if (frame->fin) {
		wire->open = false;
		wire->messages += 1;
		wire->bytes += wire->message;
		wire->message = 0;
	}

}

static int fuzz_output_wire_on_end (CerverHttpWebSocketParser *parser, const CerverHttpWebSocketFrame *frame) {

	FuzzOutput *output = (FuzzOutput *) parser->data;

	if (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE) output->wire.closed = true;
	else if (!cerver_http_web_socket_opcode_is_control (frame->opcode)) fuzz_output_wire_data_end (&output->wire, frame);

	return 0;

}

static const CerverHttpWebSocketParserSettings fuzz_output_wire_settings = {
	fuzz_output_wire_on_begin, fuzz_output_wire_on_data, fuzz_output_wire_on_end
};

// the bytes are copied before the queue is told that they were sent: it releases the frame,
// and the parser unmasks them in place
static void fuzz_output_wire_read (FuzzOutput *output, const size_t length) {

	u8 *buffer = (u8 *) malloc (length);
	if (!buffer) abort ();
	(void) memcpy (buffer, output->data, length);

	const size_t parsed = cerver_http_web_socket_parser_execute (&output->wire.parser, buffer, length);

	free (buffer);

	fuzz_output_require (parsed == length);
	fuzz_output_require (output->wire.parser.state != CERVER_HTTP_WEB_SOCKET_PARSER_STATE_FAILED);

}

#pragma endregion

#pragma region checks

static bool fuzz_output_takes (const CerverHttpWebSocketOutput *queue) {

	return !queue->closed && !queue->close_queued;

}

static size_t fuzz_output_count (const CerverHttpWebSocketOutput *queue) {

	size_t count = 0;
	for (const CerverHttpWebSocketOutputFrame *frame = queue->first; frame; frame = frame->next) count += 1;

	return count;

}

static bool fuzz_output_has (const CerverHttpWebSocketOutput *queue, const CerverHttpWebSocketOutputFrame *wanted) {

	const CerverHttpWebSocketOutputFrame *frame = queue->first;
	while (frame && (frame != wanted)) frame = frame->next;

	return frame != NULL;

}

// a pong that the backend does not have
static bool fuzz_output_pong_waits (const CerverHttpWebSocketOutput *queue) {

	const CerverHttpWebSocketOutputFrame *frame = queue->first;
	if (frame && queue->sending) frame = frame->next;

	while (frame && (frame->opcode != CERVER_HTTP_WEB_SOCKET_OPCODE_PONG)) frame = frame->next;

	return frame != NULL;

}

static void fuzz_output_walk_control (FuzzOutputWalk *walk, const CerverHttpWebSocketOutputFrame *frame) {

	walk->control_size += frame->length;

	// the close goes after everything, a ping and a pong before the data that waits
	if (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE) {
		fuzz_output_require (!frame->next);
	}

	else {
		fuzz_output_require (!walk->data_waits);

		walk->control = frame;
	}

}

static void fuzz_output_walk_frame (
	const CerverHttpWebSocketOutput *queue, FuzzOutputWalk *walk, const CerverHttpWebSocketOutputFrame *frame
) {

	const bool sending = !walk->last && queue->sending;

	fuzz_output_require (frame->control == cerver_http_web_socket_opcode_is_control (frame->opcode));

	// only the frame of the backend can be sent in part
	fuzz_output_require (frame->offset < frame->length);
	fuzz_output_require (!frame->offset || sending);

	if (frame->control) {
		fuzz_output_walk_control (walk, frame);
	}

	else {
		walk->size += frame->length;

		if (!sending) walk->data_waits = true;
	}

	walk->last = frame;

}

static void fuzz_output_check_list (const CerverHttpWebSocketOutput *queue) {

	FuzzOutputWalk walk;
	(void) memset (&walk, 0, sizeof (FuzzOutputWalk));

	for (const CerverHttpWebSocketOutputFrame *frame = queue->first; frame; frame = frame->next) {
		fuzz_output_walk_frame (queue, &walk, frame);
	}

	fuzz_output_require (queue->last == walk.last);
	fuzz_output_require (queue->size == walk.size);
	fuzz_output_require (queue->control_size == walk.control_size);
	fuzz_output_require (queue->control_size <= FUZZ_OUTPUT_CONTROL_LIMIT);

	// a connection that ended keeps at most the frame of the backend, and nothing is added after it
	if (queue->closed) fuzz_output_require (!queue->first || (queue->sending && !queue->first->next));
	else fuzz_output_require (queue->control_after == walk.control);

	if (walk.last && (walk.last->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE)) {
		fuzz_output_require (queue->close_queued);
	}

}

// the backend has what is left of the first frame, or nothing
static void fuzz_output_check_backend (const FuzzOutput *output, const CerverHttpWebSocketOutput *queue) {

	fuzz_output_require (queue->sending == output->in_flight);

	if (output->in_flight) {
		const CerverHttpWebSocketOutputFrame *frame = queue->first;

		fuzz_output_require (frame != NULL);
		fuzz_output_require (output->data == ((const char *) (frame + 1) + frame->offset));
		fuzz_output_require (output->length == (frame->length - frame->offset));
	}

}

static void fuzz_output_check_open (const FuzzOutput *output, const CerverHttpWebSocketOutput *queue) {

	const CerverHttpWebSocket *web_socket = output->web_socket;

	// a frame that waits always has who sends it: the backend, or the loop that was asked to
	if (queue->first && !queue->sending) {
		fuzz_output_require (web_socket->given && (web_socket->asked & CERVER_HTTP_WEB_SOCKET_ASK_OUTPUT));
	}

	// no time runs for an empty queue, and nobody waits for it to drain
	if (!queue->first) fuzz_output_require (!web_socket->output_until);
	if (!queue->size) fuzz_output_require (!queue->pressured);

	if (!output->discarded) fuzz_output_require (queue->pressured == output->pressured);

}

// the bytes of a frame, its header included, from what its header says
static size_t fuzz_output_frame_size (const u8 *data) {

	size_t size = data[1] & FUZZ_OUTPUT_LENGTH_BITS;
	size_t header = CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE;

	const size_t extended = (size == FUZZ_OUTPUT_LENGTH_16) ? sizeof (u16) : ((size == FUZZ_OUTPUT_LENGTH_64) ? sizeof (u64) : 0);
	if (extended) {
		size = 0;
		for (size_t i = 0; i < extended; i++) size = (size << FUZZ_OUTPUT_BYTE_SHIFT) | data[header + i];

		header += extended;
	}

	if (data[1] & FUZZ_OUTPUT_MASK_BIT) header += CERVER_HTTP_WEB_SOCKET_MASK_SIZE;

	return header + size;

}

// the messages whose last frame is whole in the first bytes of a buffer: the small ones share it
static u64 fuzz_output_whole_messages (const CerverHttpWebSocketOutputFrame *frame, const size_t size) {

	u64 messages = 0;

	const u8 *data = (const u8 *) (frame + 1);

	size_t position = 0;
	while (position < size) {
		const u8 fin = data[position] & FUZZ_OUTPUT_FIN_BIT;

		position += fuzz_output_frame_size (data + position);

		if (fin && (position <= size)) messages += 1;
	}

	return messages;

}

// the peer read more bytes of the first buffer, and the queue was not told yet: when there are others left, what
// left whole is not counted until all of it does
static void fuzz_output_part_set (FuzzOutput *output, const size_t length) {

	const CerverHttpWebSocket *web_socket = output->web_socket;
	const CerverHttpWebSocketOutputFrame *frame = web_socket->output.first;

	const size_t size = frame->offset + length;

	output->part_messages = 0;
	output->part_bytes = 0;

	if (!frame->control && (size < frame->length)) {
		output->part_messages = fuzz_output_whole_messages (frame, size);
		if (output->part_messages) output->part_bytes = output->wire.bytes - web_socket->n_bytes_sent;

		fuzz_output_require (output->part_messages <= frame->messages);
		fuzz_output_require (output->part_bytes <= frame->message);

		if (output->part_messages == frame->messages) fuzz_output_require (output->part_bytes == frame->message);
	}

}

static void fuzz_output_check (const FuzzOutput *output) {

	CerverHttpWebSocket *web_socket = output->web_socket;
	const CerverHttpWebSocketOutput *queue = &web_socket->output;

	fuzz_output_check_list (queue);

	fuzz_output_check_backend (output, queue);

	if (!queue->closed) fuzz_output_check_open (output, queue);

	fuzz_output_require (cerver_http_web_socket_output_size (web_socket) == queue->size);

	// what the peer read is what was counted and what left whole in a buffer that did not: not one more
	fuzz_output_require (output->wire.messages == (web_socket->n_messages_sent + output->part_messages));
	fuzz_output_require (output->wire.bytes == (web_socket->n_bytes_sent + output->part_bytes));

}

#pragma endregion

#pragma region data

static CerverHttpWebSocketSendResult fuzz_output_admit_expected (const CerverHttpWebSocket *web_socket, const size_t size) {

	const CerverHttpWebSocketOutput *queue = &web_socket->output;

	CerverHttpWebSocketSendResult expected = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;

	if (!fuzz_output_takes (queue)) {
		expected = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
	}

	else if (queue->size && ((queue->size + size) > web_socket->settings.queue_size)) {
		expected = CERVER_HTTP_WEB_SOCKET_SEND_REJECTED;
	}

	return expected;

}

static bool fuzz_output_admit (FuzzOutput *output, const size_t payload_size) {

	CerverHttpWebSocket *web_socket = output->web_socket;

	const size_t size = payload_size + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE;

	const CerverHttpWebSocketSendResult expected = fuzz_output_admit_expected (web_socket, size);

	const CerverHttpWebSocketSendResult result = cerver_http_web_socket_output_admit (web_socket, size);

	fuzz_output_require (result == expected);

	if (result == CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) {
		output->pressured = true;

		// the data is dropped now in the loop, or when it takes what this thread asked
		if (web_socket->settings.overflow == CERVER_HTTP_WEB_SOCKET_OVERFLOW_CLOSE) output->discarded = true;
	}

	return result == CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;

}

static CerverHttpWebSocketSendResult fuzz_output_commit_expected (const CerverHttpWebSocket *web_socket, const size_t length) {

	const CerverHttpWebSocketOutput *queue = &web_socket->output;

	CerverHttpWebSocketSendResult expected = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;

	if (!fuzz_output_takes (queue)) {
		expected = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
	}

	else if ((queue->size + length) > (web_socket->settings.queue_size / CERVER_HTTP_WEB_SOCKET_QUEUE_PRESSURE_DIVISOR)) {
		expected = CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE;
	}

	return expected;

}

// the frame is of the queue once it is given: what is needed of it is read before
static bool fuzz_output_commit (FuzzOutput *output, CerverHttpWebSocketOutputFrame *frame) {

	CerverHttpWebSocket *web_socket = output->web_socket;

	const size_t length = frame->length;
	const size_t before = web_socket->output.size;

	const CerverHttpWebSocketSendResult expected = fuzz_output_commit_expected (web_socket, length);

	const CerverHttpWebSocketSendResult result = cerver_http_web_socket_output_commit (web_socket, frame);

	fuzz_output_require (result == expected);

	const bool taken = cerver_http_web_socket_send_result_taken (result);

	fuzz_output_require (web_socket->output.size == (taken ? (before + length) : before));

	if (taken) output->frames += 1;
	if (result == CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE) output->pressured = true;

	return taken;

}

static bool fuzz_output_data_send (
	FuzzOutput *output, const bool fin, const u8 opcode, const size_t size, const size_t message
) {

	(void) memset (fuzz_output_payload, (u8) (output->frames + 1), size);

	CerverHttpWebSocketOutputFrame *frame = cerver_http_web_socket_frame_create (
		output->web_socket, fin, false, opcode, fuzz_output_payload, size
	);

	if (!frame) abort ();

	frame->message = message;

	return fuzz_output_commit (output, frame);

}

// a message that was admitted goes over the queue only when nothing waited
static void fuzz_output_admitted_check (const FuzzOutput *output, const size_t before) {

	const CerverHttpWebSocket *web_socket = output->web_socket;

	fuzz_output_require (!before || (web_socket->output.size <= web_socket->settings.queue_size));

}

static u8 fuzz_output_type (const size_t parameter) {

	return (u8) ((parameter & FUZZ_OUTPUT_TEXT_BIT) ? CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT : CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY);

}

static void fuzz_output_message (FuzzOutput *output, const size_t size) {

	const size_t before = output->web_socket->output.size;

	// the messages wait for the end of the one that is sent in pieces, as the sends of the application do
	if (!output->stream && fuzz_output_admit (output, size)) {
		(void) fuzz_output_data_send (output, true, fuzz_output_type (size), size, size);

		fuzz_output_admitted_check (output, before);
	}

}

static void fuzz_output_piece (FuzzOutput *output, const size_t size) {

	const size_t before = output->web_socket->output.size;

	if (!output->stream) {
		output->stream = true;
		output->stream_started = false;
		output->stream_type = fuzz_output_type (size);
		output->stream_size = 0;
	}

	if (fuzz_output_admit (output, size) && size) {
		const u8 opcode = output->stream_started ? (u8) CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION : output->stream_type;

		if (fuzz_output_data_send (output, false, opcode, size, 0)) {
			output->stream_started = true;
			output->stream_size += size;
		}

		fuzz_output_admitted_check (output, before);
	}

}

// the end of a message is not admitted: a queue that is full takes it
static void fuzz_output_pieces_end (FuzzOutput *output, const size_t parameter) {

	(void) parameter;

	if (output->stream) {
		const u8 opcode = output->stream_started ? (u8) CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION : output->stream_type;

		(void) fuzz_output_data_send (output, true, opcode, 0, output->stream_size);

		output->stream = false;
	}

}

static void fuzz_output_on_drain (CerverHttpWebSocket *web_socket) {

	FuzzOutput *output = &fuzz_output;

	fuzz_output_require (!web_socket->output.size);
	fuzz_output_require (output->pressured);

	output->pressured = false;

	if (output->refill) fuzz_output_message (output, FUZZ_OUTPUT_REFILL_SIZE);

}

#pragma endregion

#pragma region control

static bool fuzz_output_control_fits (const CerverHttpWebSocketOutput *queue, const u8 opcode, const size_t length) {

	return (opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE)
		|| ((queue->control_size + length) <= CERVER_HTTP_WEB_SOCKET_CONTROL_RESERVE);

}

static bool fuzz_output_control (FuzzOutput *output, const u8 opcode, const size_t size) {

	CerverHttpWebSocket *web_socket = output->web_socket;
	const CerverHttpWebSocketOutput *queue = &web_socket->output;

	(void) memset (fuzz_output_payload, opcode, size);

	CerverHttpWebSocketOutputFrame *frame = cerver_http_web_socket_frame_create (
		web_socket, true, false, opcode, fuzz_output_payload, size
	);

	if (!frame) abort ();

	const size_t before = fuzz_output_count (queue);
	const bool fits = fuzz_output_control_fits (queue, opcode, frame->length);
	const bool replaces = !fits && (opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PONG) && fuzz_output_pong_waits (queue);
	const bool expected = fuzz_output_takes (queue) && (fits || replaces);

	const bool taken = cerver_http_web_socket_output_control (web_socket, frame);

	fuzz_output_require (taken == expected);

	// a pong that replaces another one does not make the queue longer
	fuzz_output_require (fuzz_output_count (queue) == (before + ((taken && fits) ? 1 : 0)));

	if (taken) fuzz_output_require (fuzz_output_has (queue, frame));

	return taken;

}

static size_t fuzz_output_control_size (const size_t parameter) {

	return parameter % (CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE + 1);

}

static void fuzz_output_ping (FuzzOutput *output, const size_t parameter) {

	(void) fuzz_output_control (output, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, fuzz_output_control_size (parameter));

}

static void fuzz_output_pong (FuzzOutput *output, const size_t parameter) {

	(void) fuzz_output_control (output, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, fuzz_output_control_size (parameter));

}

// a connection sends one close: the loop does not ask the queue for another one
static void fuzz_output_close (FuzzOutput *output, const size_t parameter) {

	CerverHttpWebSocket *web_socket = output->web_socket;

	if (!web_socket->closing && !web_socket->output.closed) {
		fuzz_output_require (fuzz_output_control (
			output, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, fuzz_output_control_size (parameter)
		));

		web_socket->closing = true;
	}

}

#pragma endregion

#pragma region backend

static void fuzz_output_sent (FuzzOutput *output, const size_t length) {

	fuzz_output_wire_read (output, length);

	fuzz_output_part_set (output, length);

	// the queue asks for the next send inside this call
	output->in_flight = false;

	cerver_http_web_socket_output_sent (output->web_socket, (int) length);

}

// the operations of a connection that ended were stopped: their end is told, never their result.
// The backend could still read the bytes of its frame until now
static void fuzz_output_stopped (FuzzOutput *output) {

	u8 *buffer = (u8 *) malloc (output->length);
	if (!buffer) abort ();
	(void) memcpy (buffer, output->data, output->length);
	free (buffer);

	output->in_flight = false;

	cerver_http_web_socket_output_close (output->web_socket, false);

}

static void fuzz_output_kernel (FuzzOutput *output, const size_t length) {

	if (output->in_flight) {
		if (output->web_socket->output.closed) fuzz_output_stopped (output);
		else fuzz_output_sent (output, length);
	}

}

static void fuzz_output_part (FuzzOutput *output, const size_t parameter) {

	fuzz_output_kernel (output, output->in_flight ? ((parameter % output->length) + 1) : 0);

}

static void fuzz_output_whole (FuzzOutput *output, const size_t parameter) {

	(void) parameter;

	fuzz_output_kernel (output, output->length);

}

static void fuzz_output_error (FuzzOutput *output, const size_t parameter) {

	(void) parameter;

	if (output->in_flight && !output->web_socket->output.closed) {
		output->in_flight = false;

		cerver_http_web_socket_output_sent (output->web_socket, FUZZ_OUTPUT_SEND_ERROR);
	}

}

static void fuzz_output_refuse (FuzzOutput *output, const size_t parameter) {

	(void) parameter;

	output->refuse = true;

}

static unsigned int fuzz_output_backend_send (
	EventBackend *backend, EventHandle *handle, const char *data, const size_t length
) {

	(void) backend;

	FuzzOutput *output = &fuzz_output;

	unsigned int retval = 1;

	fuzz_output_require (handle == &output->web_socket->source.handle);
	fuzz_output_require (!output->in_flight && length);

	if (output->refuse) {
		output->refuse = false;
	}

	else {
		output->data = data;
		output->length = length;
		output->in_flight = true;

		retval = 0;
	}

	return retval;

}

#pragma endregion

#pragma region loop

static void fuzz_output_idle (FuzzOutput *output, const size_t parameter) {

	(void) output;
	(void) parameter;

}

static void fuzz_output_end (FuzzOutput *output, const size_t parameter) {

	(void) parameter;

	output->web_socket->ending = true;

}

// the data that the backend does not have is dropped, and the close always follows: a message that was cut
// can not be followed by another one
static void fuzz_output_discard (FuzzOutput *output, const size_t parameter) {

	(void) parameter;

	CerverHttpWebSocket *web_socket = output->web_socket;
	const CerverHttpWebSocketOutput *queue = &web_socket->output;

	if (!queue->closed) {
		output->discarded = true;

		cerver_http_web_socket_output_discard (web_socket);

		const bool kept = queue->sending && !queue->first->control;
		fuzz_output_require (queue->size == (kept ? queue->first->length : 0));
		fuzz_output_require (!queue->pressured);

		cerver_http_web_socket_loop_overflowed (web_socket);

		fuzz_output_require (queue->close_queued);
	}

}

// as the loop does when a method of the connection returns: one that fails ends out of the queue
static void fuzz_output_loop_leave (FuzzOutput *output) {

	CerverHttpWebSocket *web_socket = output->web_socket;

	if (web_socket->ending && !web_socket->output.closed) {
		web_socket->output_until = 0;
		event_loop_source_timer_clear (&web_socket->source);

		cerver_http_web_socket_output_close (web_socket, output->in_flight);
	}

	web_socket->depth -= 1;

}

// the loop takes what the other threads asked, in the same order as the one of the library
static void fuzz_output_source_given (EventSource *source) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) source;

	web_socket->depth += 1;

	web_socket->given = false;

	const unsigned int asked = web_socket->asked;
	web_socket->asked = 0;

	if (!web_socket->output.closed) {
		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_OVERFLOW) cerver_http_web_socket_loop_overflowed (web_socket);

		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_OUTPUT) cerver_http_web_socket_output_send (web_socket);
	}

	fuzz_output_loop_leave (&fuzz_output);

}

// the timers never expire and the loops never end
static const EventSourceMethods fuzz_output_source_methods = {
	NULL, NULL, fuzz_output_source_given, NULL
};

// an operation runs where the completions of a backend are given: the thread is the one of the loop of the step,
// and what the other threads asked is taken after it
static int fuzz_output_backend_wait (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) {

	(void) backend;
	(void) timeout;
	(void) handler;

	FuzzOutput *output = &fuzz_output;

	const bool in_loop = (args == (void *) &fuzz_output_loop);

	if (in_loop) output->web_socket->depth += 1;

	output->operation (output, output->parameter);

	if (in_loop) fuzz_output_loop_leave (output);

	return 0;

}

static EventBackend fuzz_output_backend = {
	.send = fuzz_output_backend_send,
	.wait = fuzz_output_backend_wait,
	.wake_fd = -1
};

static u64 fuzz_output_clock (void) {

	return FUZZ_OUTPUT_NOW;

}

static void fuzz_output_loop_prepare (EventLoop *loop) {

	loop->backend = &fuzz_output_backend;

	event_loop_set_clock (loop, fuzz_output_clock);

}

static void fuzz_output_loops_prepare (void) {

	if (!fuzz_output_loops_ready) {
		fuzz_output_loop_prepare (&fuzz_output_loop);
		fuzz_output_loop_prepare (&fuzz_output_other_loop);

		fuzz_output_loops_ready = true;
	}

}

static void fuzz_output_run (
	FuzzOutput *output, const FuzzOutputOperation operation, const size_t parameter, const bool in_loop
) {

	output->operation = operation;
	output->parameter = parameter;

	(void) event_loop_step (in_loop ? &fuzz_output_loop : &fuzz_output_other_loop, 0);

	fuzz_output_check (output);

}

#pragma endregion

#pragma region main

static const FuzzOutputEntry fuzz_output_entries[] = {
	{ fuzz_output_message, false },
	{ fuzz_output_piece, false },
	{ fuzz_output_pieces_end, false },
	{ fuzz_output_ping, false },
	{ fuzz_output_pong, false },
	{ fuzz_output_part, true },
	{ fuzz_output_whole, true },
	{ fuzz_output_close, true },
	{ fuzz_output_discard, true },
	{ fuzz_output_error, true },
	{ fuzz_output_refuse, true },
	{ fuzz_output_end, true }
};

#define FUZZ_OUTPUT_ENTRIES				(sizeof (fuzz_output_entries) / sizeof (fuzz_output_entries[0]))

static void fuzz_output_create (FuzzOutput *output, const u8 selector, const u8 queue_size) {

	const CerverHttpWebSocketRole role = (selector & FUZZ_OUTPUT_CLIENT_BIT) ?
		CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT : CERVER_HTTP_WEB_SOCKET_ROLE_SERVER;
	const CerverHttpWebSocketRole peer = (selector & FUZZ_OUTPUT_CLIENT_BIT) ?
		CERVER_HTTP_WEB_SOCKET_ROLE_SERVER : CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT;

	(void) memset (output, 0, sizeof (FuzzOutput));
	output->refill = (selector & FUZZ_OUTPUT_REFILL_BIT) != 0;

	CerverHttpWebSocketSettings settings;
	cerver_http_web_socket_settings_init (&settings);
	settings.queue_size = CERVER_HTTP_WEB_SOCKET_MIN_QUEUE_SIZE + ((size_t) queue_size * FUZZ_OUTPUT_QUEUE_STEP);
	settings.overflow = (selector & FUZZ_OUTPUT_CLOSE_BIT) ?
		CERVER_HTTP_WEB_SOCKET_OVERFLOW_CLOSE : CERVER_HTTP_WEB_SOCKET_OVERFLOW_REJECT;
	settings.send_timeout = FUZZ_OUTPUT_SEND_TIMEOUT;
	settings.handlers.on_drain = fuzz_output_on_drain;

	output->web_socket = cerver_http_web_socket_create (role, &settings);
	if (!output->web_socket) abort ();

	event_source_init (&output->web_socket->source, &fuzz_output_source_methods);
	if (event_loop_source_add (&fuzz_output_loop, &output->web_socket->source)) abort ();

	cerver_http_web_socket_parser_init (
		&output->wire.parser, peer, FUZZ_OUTPUT_PAYLOAD_SIZE, &fuzz_output_wire_settings, output
	);

}

static void fuzz_output_operations (FuzzOutput *output, const uint8_t *data, const size_t size) {

	size_t position = 0;
	for (
		size_t count = 0;
		((size - position) >= FUZZ_OUTPUT_OPERATION_SIZE) && (count < FUZZ_OUTPUT_OPERATIONS_MAX);
		count++
	) {
		const uint8_t *bytes = data + position;

		const FuzzOutputEntry *entry = &fuzz_output_entries[(bytes[0] & FUZZ_OUTPUT_OPERATION_BITS) % FUZZ_OUTPUT_ENTRIES];
		const size_t parameter = ((size_t) bytes[1] << FUZZ_OUTPUT_BYTE_SHIFT) | bytes[2];

		fuzz_output_run (
			output, entry->operation, parameter, entry->loop_only || ((bytes[0] & FUZZ_OUTPUT_LOOP_BIT) != 0)
		);

		position += FUZZ_OUTPUT_OPERATION_SIZE;
	}

}

// the kernel takes everything that is left: what the queue took and did not drop reached the peer
static void fuzz_output_drain (FuzzOutput *output) {

	const CerverHttpWebSocketOutput *queue = &output->web_socket->output;

	output->refill = false;
	output->refuse = false;

	fuzz_output_run (output, fuzz_output_idle, 0, true);

	while (output->in_flight) fuzz_output_run (output, fuzz_output_whole, 0, true);

	fuzz_output_require (!queue->first);

	if (!queue->closed) {
		if (!output->discarded) fuzz_output_require (output->wire.frames == output->frames);

		fuzz_output_require (output->wire.closed == queue->close_queued);
	}

}

static void fuzz_output_delete (FuzzOutput *output) {

	CerverHttpWebSocket *web_socket = output->web_socket;

	fuzz_output_run (output, fuzz_output_end, 0, true);

	fuzz_output_require (web_socket->output.closed && !web_socket->output.first);

	// a source that waits in the queue of its loop can not be released
	fuzz_output_require (!web_socket->given);

	event_loop_source_remove (&web_socket->source);

	cerver_http_web_socket_release (web_socket);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_OUTPUT_HEADER_SIZE) return 0;

	fuzz_output_loops_prepare ();

	fuzz_output_create (&fuzz_output, data[0], data[1]);

	fuzz_output_operations (&fuzz_output, data + FUZZ_OUTPUT_HEADER_SIZE, size - FUZZ_OUTPUT_HEADER_SIZE);

	fuzz_output_drain (&fuzz_output);

	fuzz_output_delete (&fuzz_output);

	return 0;

}

#pragma endregion
