#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/message.h"
#include "cerver/http/websockets/text.h"

#define CERVER_HTTP_WEB_SOCKET_MESSAGE_BITS_PER_BYTE		8

// a method returned this to stop the parser
#define CERVER_HTTP_WEB_SOCKET_MESSAGE_STOP					1

// the payload of an empty message is never NULL, so a copy of its 0 bytes is valid
static const u8 cerver_http_web_socket_message_empty[1] = { 0 };

const char *cerver_http_web_socket_receive_result_to_string (
	const CerverHttpWebSocketReceiveResult result
) {

	switch (result) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_RECEIVE_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_RECEIVE_MAP(XX)
		#undef XX
	}

	return cerver_http_web_socket_receive_result_to_string (CERVER_HTTP_WEB_SOCKET_RECEIVE_CONTINUE);

}

// the end of the connection, nothing more is parsed
static int cerver_http_web_socket_receiver_finish (
	CerverHttpWebSocketReceiver *receiver,
	const CerverHttpWebSocketReceiveResult result, const u16 close_code
) {

	receiver->result = result;
	receiver->close_code = close_code;

	return CERVER_HTTP_WEB_SOCKET_MESSAGE_STOP;

}

static int cerver_http_web_socket_receiver_fail (
	CerverHttpWebSocketReceiver *receiver, const u16 close_code
) {

	return cerver_http_web_socket_receiver_finish (receiver, CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED, close_code);

}

// a method of the application asked to stop
static int cerver_http_web_socket_receiver_handled (
	CerverHttpWebSocketReceiver *receiver, const int stop
) {

	if (stop && (receiver->result == CERVER_HTTP_WEB_SOCKET_RECEIVE_CONTINUE)) {
		receiver->result = CERVER_HTTP_WEB_SOCKET_RECEIVE_STOPPED;
	}

	return stop ? CERVER_HTTP_WEB_SOCKET_MESSAGE_STOP : 0;

}

#pragma region data

// doubles the buffer of the message until it has room for size more bytes
static bool cerver_http_web_socket_receiver_reserve (
	CerverHttpWebSocketReceiver *receiver, const size_t size
) {

	bool reserved = true;

	const size_t needed = receiver->message_size + size;
	if (needed > receiver->message_capacity) {
		size_t capacity = receiver->message_capacity ?
			receiver->message_capacity : CERVER_HTTP_WEB_SOCKET_MESSAGE_BUFFER_SIZE;

		while (capacity < needed) capacity *= 2;
		if (receiver->max_message && (capacity > receiver->max_message)) capacity = receiver->max_message;

		u8 *message = (u8 *) realloc (receiver->message, capacity);
		if (message) {
			receiver->message = message;
			receiver->message_capacity = capacity;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

// the bytes of the message, already decompressed
static int cerver_http_web_socket_receiver_sink (void *receiver_ptr, const u8 *bytes, size_t size) {

	CerverHttpWebSocketReceiver *receiver = (CerverHttpWebSocketReceiver *) receiver_ptr;

	int stop = 0;

	receiver->message_received += size;
	if (receiver->max_message && (receiver->message_received > receiver->max_message)) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_MESSAGE_TOO_BIG);
	}

	else if (
		(receiver->type == CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT)
		&& !cerver_http_web_socket_text_validate (&receiver->text, bytes, size)
	) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_INVALID_PAYLOAD);
	}

	else if (receiver->handlers->on_fragment) {
		const bool first = receiver->first_piece;
		receiver->first_piece = false;

		stop = cerver_http_web_socket_receiver_handled (
			receiver,
			receiver->handlers->on_fragment (
				receiver->data, (CerverHttpWebSocketOpcode) receiver->type, bytes, size, first, false
			)
		);
	}

	else if (cerver_http_web_socket_receiver_reserve (receiver, size)) {
		(void) memcpy (receiver->message + receiver->message_size, bytes, size);
		receiver->message_size += size;

		if (receiver->message_size > receiver->message_written) receiver->message_written = receiver->message_size;
	}

	else {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_INTERNAL_ERROR);
	}

	return stop;

}

// the payload of a data frame, through the decompressor when the message is compressed
static int cerver_http_web_socket_receiver_data (
	CerverHttpWebSocketReceiver *receiver, const u8 *bytes, const size_t size, const bool end
) {

	int stop = 0;

	if (receiver->compressed) {
		const u8 result = cerver_http_web_socket_deflate_decompress (
			receiver->deflate, bytes, size, end, cerver_http_web_socket_receiver_sink, receiver
		);

		// the sink already set the result of its own stop, and a decompressor that failed
		// is not an error of the bytes of the peer
		if (result == CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID) {
			stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_INVALID_PAYLOAD);
		}

		else if (result == CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED) {
			stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_INTERNAL_ERROR);
		}

		else if (result) stop = CERVER_HTTP_WEB_SOCKET_MESSAGE_STOP;
	}

	else if (size) {
		stop = cerver_http_web_socket_receiver_sink (receiver, bytes, size);
	}

	return stop;

}

// the last frame of a message
static int cerver_http_web_socket_receiver_message_end (CerverHttpWebSocketReceiver *receiver) {

	int stop = cerver_http_web_socket_receiver_data (receiver, NULL, 0, true);

	if (
		!stop && (receiver->type == CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT)
		&& !cerver_http_web_socket_text_complete (&receiver->text)
	) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_INVALID_PAYLOAD);
	}

	receiver->in_message = false;

	if (!stop && receiver->handlers->on_fragment) {
		stop = cerver_http_web_socket_receiver_handled (
			receiver,
			receiver->handlers->on_fragment (
				receiver->data, (CerverHttpWebSocketOpcode) receiver->type,
				cerver_http_web_socket_message_empty, 0, receiver->first_piece, true
			)
		);
	}

	else if (!stop && receiver->handlers->on_message) {
		stop = cerver_http_web_socket_receiver_handled (
			receiver,
			receiver->handlers->on_message (
				receiver->data, (CerverHttpWebSocketOpcode) receiver->type,
				receiver->message_size ? receiver->message : cerver_http_web_socket_message_empty,
				receiver->message_size
			)
		);
	}

	receiver->message_size = 0;

	return stop;

}

// the first frame of a message
static int cerver_http_web_socket_receiver_message_begin (
	CerverHttpWebSocketReceiver *receiver, const CerverHttpWebSocketFrame *frame
) {

	int stop = 0;

	if (receiver->in_message) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);
	}

	else {
		receiver->in_message = true;
		receiver->type = frame->opcode;
		receiver->compressed = frame->rsv1;
		receiver->first_piece = true;
		receiver->message_received = 0;
		receiver->message_size = 0;
		cerver_http_web_socket_text_init (&receiver->text);
	}

	return stop;

}

static int cerver_http_web_socket_receiver_data_begin (
	CerverHttpWebSocketReceiver *receiver, const CerverHttpWebSocketFrame *frame
) {

	int stop = 0;

	if (frame->opcode != CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION) {
		stop = cerver_http_web_socket_receiver_message_begin (receiver, frame);
	}

	// a continuation needs a message, and only the first frame can be compressed
	else if (!receiver->in_message || frame->rsv1) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);
	}

	// a message without compression is known to be too big before its payload
	if (
		!stop && !receiver->compressed && receiver->max_message
		&& (frame->length > (u64) (receiver->max_message - receiver->message_received))
	) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_MESSAGE_TOO_BIG);
	}

	return stop;

}

#pragma endregion

#pragma region control

// a close frame has nothing, or a code and a reason in UTF-8
static int cerver_http_web_socket_receiver_close (CerverHttpWebSocketReceiver *receiver) {

	int stop = CERVER_HTTP_WEB_SOCKET_MESSAGE_STOP;

	u16 code = CERVER_HTTP_WEB_SOCKET_CLOSE_NO_STATUS;
	const char *reason = NULL;
	size_t reason_length = 0;

	if (receiver->control_size == 1) {
		stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);
	}

	else if (receiver->control_size >= CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE) {
		code = (u16) ((receiver->control[0] << CERVER_HTTP_WEB_SOCKET_MESSAGE_BITS_PER_BYTE) | receiver->control[1]);
		reason = (const char *) receiver->control + CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE;
		reason_length = receiver->control_size - CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE;

		if (!cerver_http_web_socket_close_code_is_valid (code)) {
			stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);
		}

		else if (!cerver_http_web_socket_text_check (reason, reason_length)) {
			stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_INVALID_PAYLOAD);
		}
	}

	if (receiver->result != CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED) {
		(void) cerver_http_web_socket_receiver_finish (receiver, CERVER_HTTP_WEB_SOCKET_RECEIVE_CLOSED, code);
		if (receiver->handlers->on_close) {
			(void) receiver->handlers->on_close (receiver->data, code, reason, reason_length);
		}
	}

	return stop;

}

static int cerver_http_web_socket_receiver_control_end (
	CerverHttpWebSocketReceiver *receiver, const CerverHttpWebSocketFrame *frame
) {

	int stop = 0;

	switch (frame->opcode) {
		case CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE:
			stop = cerver_http_web_socket_receiver_close (receiver);
			break;

		case CERVER_HTTP_WEB_SOCKET_OPCODE_PING:
			if (receiver->handlers->on_ping) {
				stop = cerver_http_web_socket_receiver_handled (
					receiver,
					receiver->handlers->on_ping (receiver->data, receiver->control, receiver->control_size)
				);
			}
			break;

		case CERVER_HTTP_WEB_SOCKET_OPCODE_PONG:
			if (receiver->handlers->on_pong) {
				stop = cerver_http_web_socket_receiver_handled (
					receiver,
					receiver->handlers->on_pong (receiver->data, receiver->control, receiver->control_size)
				);
			}
			break;

		default: break;
	}

	return stop;

}

#pragma endregion

#pragma region parser

static int cerver_http_web_socket_receiver_on_frame_begin (
	CerverHttpWebSocketParser *parser, const CerverHttpWebSocketFrame *frame
) {

	CerverHttpWebSocketReceiver *receiver = (CerverHttpWebSocketReceiver *) parser->data;

	int stop = 0;

	if (cerver_http_web_socket_opcode_is_control (frame->opcode)) {
		// a control frame is never compressed
		if (frame->rsv1) stop = cerver_http_web_socket_receiver_fail (receiver, CERVER_HTTP_WEB_SOCKET_CLOSE_PROTOCOL_ERROR);
		else receiver->control_size = 0;
	}

	else {
		stop = cerver_http_web_socket_receiver_data_begin (receiver, frame);
	}

	return stop;

}

static int cerver_http_web_socket_receiver_on_frame_data (
	CerverHttpWebSocketParser *parser, u8 *data, size_t size
) {

	CerverHttpWebSocketReceiver *receiver = (CerverHttpWebSocketReceiver *) parser->data;

	int stop = 0;

	if (cerver_http_web_socket_opcode_is_control (parser->frame.opcode)) {
		// the parser already checked that it has 125 bytes or less
		(void) memcpy (receiver->control + receiver->control_size, data, size);
		receiver->control_size += size;
	}

	else {
		stop = cerver_http_web_socket_receiver_data (receiver, data, size, false);
	}

	return stop;

}

static int cerver_http_web_socket_receiver_on_frame_end (
	CerverHttpWebSocketParser *parser, const CerverHttpWebSocketFrame *frame
) {

	CerverHttpWebSocketReceiver *receiver = (CerverHttpWebSocketReceiver *) parser->data;

	int stop = 0;

	if (cerver_http_web_socket_opcode_is_control (frame->opcode)) {
		stop = cerver_http_web_socket_receiver_control_end (receiver, frame);
	}

	else if (frame->fin) {
		stop = cerver_http_web_socket_receiver_message_end (receiver);
	}

	// the frame is whole: its owner goes on with the bytes that follow it
	if (!stop && receiver->yield) {
		stop = cerver_http_web_socket_receiver_handled (receiver, CERVER_HTTP_WEB_SOCKET_MESSAGE_STOP);
	}

	receiver->yield = false;

	return stop;

}

static const CerverHttpWebSocketParserSettings cerver_http_web_socket_receiver_settings = {
	cerver_http_web_socket_receiver_on_frame_begin,
	cerver_http_web_socket_receiver_on_frame_data,
	cerver_http_web_socket_receiver_on_frame_end
};

#pragma endregion

#pragma region public

void cerver_http_web_socket_receiver_init (
	CerverHttpWebSocketReceiver *receiver,
	const CerverHttpWebSocketRole role,
	const u64 max_frame, const size_t max_message,
	CerverHttpWebSocketDeflate *deflate,
	const CerverHttpWebSocketReceiverHandlers *handlers, void *data
) {

	if (receiver) {
		(void) memset (receiver, 0, sizeof (CerverHttpWebSocketReceiver));

		cerver_http_web_socket_parser_init (
			&receiver->parser, role, max_frame,
			&cerver_http_web_socket_receiver_settings, receiver
		);

		receiver->parser.allow_rsv1 = (deflate != NULL);

		receiver->handlers = handlers;
		receiver->data = data;

		receiver->max_message = max_message;
		receiver->deflate = deflate;

		cerver_http_web_socket_text_init (&receiver->text);

		receiver->close_code = CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL;
		receiver->result = CERVER_HTTP_WEB_SOCKET_RECEIVE_CONTINUE;
	}

}

void cerver_http_web_socket_receiver_end (CerverHttpWebSocketReceiver *receiver) {

	if (receiver) {
		free (receiver->message);
		receiver->message = NULL;
		receiver->message_size = 0;
		receiver->message_capacity = 0;
		receiver->message_written = 0;
	}

}

void cerver_http_web_socket_receiver_lend (CerverHttpWebSocketReceiver *receiver, u8 *buffer) {

	receiver->message = buffer;
	receiver->message_size = 0;
	receiver->message_capacity = CERVER_HTTP_WEB_SOCKET_MESSAGE_BUFFER_SIZE;
	receiver->message_written = 0;

}

u8 *cerver_http_web_socket_receiver_rest (CerverHttpWebSocketReceiver *receiver) {

	if (receiver->in_message || (receiver->message_capacity != CERVER_HTTP_WEB_SOCKET_MESSAGE_BUFFER_SIZE)) return NULL;

	u8 *buffer = receiver->message;

	if (receiver->message_written) cerver_crypto_cleanse (buffer, receiver->message_written);

	receiver->message = NULL;
	receiver->message_size = 0;
	receiver->message_capacity = 0;
	receiver->message_written = 0;

	return buffer;

}

CerverHttpWebSocketReceiveResult cerver_http_web_socket_receiver_execute (
	CerverHttpWebSocketReceiver *receiver,
	u8 *data, const size_t size, size_t *parsed
) {

	CerverHttpWebSocketReceiveResult result = CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED;
	size_t taken = 0;

	if (receiver && receiver->handlers) {
		// a stop is only for the bytes of its call
		if (receiver->result == CERVER_HTTP_WEB_SOCKET_RECEIVE_STOPPED) {
			receiver->result = CERVER_HTTP_WEB_SOCKET_RECEIVE_CONTINUE;
		}

		receiver->yield = false;

		if (receiver->result == CERVER_HTTP_WEB_SOCKET_RECEIVE_CONTINUE) {
			taken = cerver_http_web_socket_parser_execute (&receiver->parser, data, size);

			if (receiver->parser.state == CERVER_HTTP_WEB_SOCKET_PARSER_STATE_FAILED) {
				(void) cerver_http_web_socket_receiver_fail (
					receiver, cerver_http_web_socket_frame_error_close_code (receiver->parser.error)
				);
			}
		}

		result = receiver->result;
	}

	if (parsed) *parsed = taken;

	return result;

}

#pragma endregion
