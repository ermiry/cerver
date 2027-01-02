#ifndef _CERVER_HTTP_HTTP3_INTERNAL_H_
#define _CERVER_HTTP_HTTP3_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/config.h"

#include "cerver/types/types.h"

#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/internal.h"

#include "cerver/http/parser/parser.h"

#include "cerver/quic/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief Its protocol in ALPN and in Alt-Svc (RFC 9114 section 3.1). */
#define HTTP3_ALPN								"h3"

#pragma region errors

/** @internal @brief The errors of HTTP/3 (RFC 9114 section 8.1) and of QPACK (RFC 9204 section 6). */
#define HTTP3_ERROR_MAP(XX)									\
	XX(0x0000,	NONE)										\
	XX(0x0100,	NO_ERROR)									\
	XX(0x0101,	GENERAL_PROTOCOL_ERROR)						\
	XX(0x0102,	INTERNAL_ERROR)								\
	XX(0x0103,	STREAM_CREATION_ERROR)						\
	XX(0x0104,	CLOSED_CRITICAL_STREAM)						\
	XX(0x0105,	FRAME_UNEXPECTED)							\
	XX(0x0106,	FRAME_ERROR)								\
	XX(0x0107,	EXCESSIVE_LOAD)								\
	XX(0x0108,	ID_ERROR)									\
	XX(0x0109,	SETTINGS_ERROR)								\
	XX(0x010a,	MISSING_SETTINGS)							\
	XX(0x010b,	REQUEST_REJECTED)							\
	XX(0x010c,	REQUEST_CANCELLED)							\
	XX(0x010d,	REQUEST_INCOMPLETE)							\
	XX(0x010e,	MESSAGE_ERROR)								\
	XX(0x010f,	CONNECT_ERROR)								\
	XX(0x0110,	VERSION_FALLBACK)							\
	XX(0x0200,	QPACK_DECOMPRESSION_FAILED)					\
	XX(0x0201,	QPACK_ENCODER_STREAM_ERROR)					\
	XX(0x0202,	QPACK_DECODER_STREAM_ERROR)

/** @internal @brief An error of HTTP/3; HTTP3_ERROR_NONE is not one, and never leaves. */
typedef enum Http3Error {

	#define XX(num, name) HTTP3_ERROR_##name = num,
	HTTP3_ERROR_MAP (XX)
	#undef XX

} Http3Error;

#pragma endregion

#pragma region qpack

/** @internal @brief The entries of the static table (RFC 9204 appendix A). */
#define HTTP3_QPACK_STATIC_ENTRIES				99

/** @internal @brief The bytes before the fields of a section that uses no dynamic table. */
#define HTTP3_QPACK_PREFIX_SIZE					2

/** @internal @brief How a section of fields was decoded. */
typedef enum Http3QpackResult {

	/** @internal @brief Whole. */
	HTTP3_QPACK_RESULT_NONE			= 0,
	/** @internal @brief It is not one: the connection ends with QPACK_DECOMPRESSION_FAILED. */
	HTTP3_QPACK_RESULT_FAILED		= 1,
	/** @internal @brief Its fields are larger than the limit: only its request is answered. */
	HTTP3_QPACK_RESULT_SIZE			= 2,
	/** @internal @brief Without memory. */
	HTTP3_QPACK_RESULT_MEMORY		= 3,
	/** @internal @brief The handler stopped it. */
	HTTP3_QPACK_RESULT_HANDLER		= 4

} Http3QpackResult;

/**
 * @internal
 * @brief The memory where the strings of the sections are decoded, used again by each one.
 *
 * cerver does not offer a dynamic table (SETTINGS_QPACK_MAX_TABLE_CAPACITY is 0): a section never waits for another
 * stream, and a client can not make cerver keep anything of it.
 */
typedef struct Http3Qpack {

	/** @internal @brief The bytes. */
	u8 *bytes;
	/** @internal @brief How many. */
	size_t size;

} Http3Qpack;

/** @internal @brief The name and the value of an entry of the static table. @return 1 when there is none */
CERVER_PRIVATE u8 http3_qpack_static (const u64 index, Http2HpackField *field);

/** @internal @brief Decodes a whole section. @param[in] max_size the most that its fields take (RFC 9114 section 4.2.2) */
CERVER_PRIVATE Http3QpackResult http3_qpack_decode (
	Http3Qpack *qpack, const u8 *section, const size_t length, const size_t max_size,
	Http2HpackFieldHandler handler, void *data
);

/** @internal @brief Releases the memory of the strings. */
CERVER_PRIVATE void http3_qpack_end (Http3Qpack *qpack);

/** @internal @brief The most bytes that a field takes in a section. */
CERVER_PRIVATE size_t http3_qpack_field_bound (const Http2HpackField *field);

/** @internal @brief Writes what goes before the fields of a section. @return 1 when it does not fit */
CERVER_PRIVATE u8 http3_qpack_prefix_write (QuicWriter *writer);

/** @internal @brief Writes a field, its name in lower case. @return 1 when it does not fit: nothing was written */
CERVER_PRIVATE u8 http3_qpack_field_write (QuicWriter *writer, const Http2HpackField *field);

/** @internal @brief What is read of the stream of the encoder or the decoder of a client, in pieces of any size. */
typedef struct Http3QpackStream {

	/** @internal @brief The integer that is being read. */
	u64 value;
	/** @internal @brief Its bits that were read. */
	unsigned int shift;
	/** @internal @brief It has not ended. */
	bool inside;

} Http3QpackStream;

/** @internal @brief Reads the stream of the encoder of a client, that has no table to change. */
CERVER_PRIVATE Http3Error http3_qpack_encoder_stream (Http3QpackStream *stream, const u8 *data, const size_t length);

/** @internal @brief Reads the stream of the decoder of a client, that only can say that it left a stream. */
CERVER_PRIVATE Http3Error http3_qpack_decoder_stream (Http3QpackStream *stream, const u8 *data, const size_t length);

#pragma endregion

#pragma region frames

/** @internal @brief The most bytes of the type and the length of a frame. */
#define HTTP3_FRAME_HEADER_MAX					16

/** @internal @brief The types of the frames (RFC 9114 section 7.2 and RFC 9218 section 7.2). */
typedef enum Http3FrameType {

	HTTP3_FRAME_TYPE_DATA					= 0x00,
	HTTP3_FRAME_TYPE_HEADERS				= 0x01,
	HTTP3_FRAME_TYPE_CANCEL_PUSH			= 0x03,
	HTTP3_FRAME_TYPE_SETTINGS				= 0x04,
	HTTP3_FRAME_TYPE_PUSH_PROMISE			= 0x05,
	HTTP3_FRAME_TYPE_GOAWAY					= 0x07,
	HTTP3_FRAME_TYPE_MAX_PUSH_ID			= 0x0d,
	HTTP3_FRAME_TYPE_PRIORITY_UPDATE		= 0xf0700,
	HTTP3_FRAME_TYPE_PRIORITY_UPDATE_PUSH	= 0xf0701

} Http3FrameType;

/** @internal @brief The types of the streams of one way (RFC 9114 section 6.2 and RFC 9204 section 4.2). */
typedef enum Http3StreamType {

	HTTP3_STREAM_TYPE_CONTROL				= 0x00,
	HTTP3_STREAM_TYPE_PUSH					= 0x01,
	HTTP3_STREAM_TYPE_QPACK_ENCODER			= 0x02,
	HTTP3_STREAM_TYPE_QPACK_DECODER			= 0x03

} Http3StreamType;

/** @internal @brief The settings that cerver knows (RFC 9114 section 7.2.4.1, RFC 9204 section 5 and RFC 9220). */
typedef enum Http3SettingId {

	HTTP3_SETTING_ID_QPACK_MAX_TABLE_CAPACITY	= 0x01,
	HTTP3_SETTING_ID_MAX_FIELD_SECTION_SIZE		= 0x06,
	HTTP3_SETTING_ID_QPACK_BLOCKED_STREAMS		= 0x07,
	HTTP3_SETTING_ID_ENABLE_CONNECT_PROTOCOL	= 0x08

} Http3SettingId;

/** @internal @brief Reads integers that arrive in pieces: the type of a stream, and the header of a frame. */
typedef struct Http3Header {

	/** @internal @brief The bytes that arrived. */
	u8 bytes[HTTP3_FRAME_HEADER_MAX];
	/** @internal @brief How many. */
	size_t length;

} Http3Header;

/**
 * @internal
 * @brief Takes the bytes of the next integers, and no more than them.
 *
 * @param[in] count how many integers, 2 at most @param[out] values them, only when all of them arrived
 * @param[out] taken the bytes that were used
 * @return true when all of them arrived: the header is empty again
 */
CERVER_PRIVATE bool http3_header_read (
	Http3Header *header, const u8 *data, const size_t length, const unsigned int count, u64 *values, size_t *taken
);

/** @internal @brief Writes the type and the length of a frame. @return 1 when they do not fit */
CERVER_PRIVATE u8 http3_frame_header_write (QuicWriter *writer, const u64 type, const u64 length);

/** @internal @brief Whether a type is one of HTTP/2 that HTTP/3 forbids (RFC 9114 section 7.2.8). */
CERVER_PRIVATE bool http3_frame_type_is_reserved (const u64 type);

/** @internal @brief What a client said in its SETTINGS. */
typedef struct Http3PeerSettings {

	/** @internal @brief The most that the fields of a response take, QUIC_VARINT_MAX without a limit. */
	u64 max_field_section_size;

} Http3PeerSettings;

/** @internal @brief Reads the whole payload of a SETTINGS. */
CERVER_PRIVATE Http3Error http3_settings_read (Http3PeerSettings *settings, const u8 *payload, const size_t length);

#pragma endregion

#pragma region connection

/** @internal @brief The largest id that a GOAWAY can say: the client can still open streams. */
#define HTTP3_GOAWAY_ID_MAX						(QUIC_VARINT_MAX - 3)

/** @internal @brief The major version of the head of a request. */
#define HTTP3_REQUEST_VERSION_MAJOR				3

/** @internal @brief What a stream of the client is. */
typedef enum Http3StreamKind {

	/** @internal @brief One of one way whose type did not arrive yet. */
	HTTP3_STREAM_KIND_NEW			= 0,
	/** @internal @brief The one of control. */
	HTTP3_STREAM_KIND_CONTROL		= 1,
	/** @internal @brief The one of the encoder of QPACK. */
	HTTP3_STREAM_KIND_ENCODER		= 2,
	/** @internal @brief The one of the decoder of QPACK. */
	HTTP3_STREAM_KIND_DECODER		= 3,
	/** @internal @brief A request. */
	HTTP3_STREAM_KIND_REQUEST		= 4

} Http3StreamKind;

/** @internal @brief The kinds of streams. */
#define HTTP3_STREAM_KINDS						5

/** @internal @brief What part of a request comes next. */
typedef enum Http3RequestPart {

	/** @internal @brief Its head. */
	HTTP3_REQUEST_PART_HEAD			= 0,
	/** @internal @brief Its body, or its trailers. */
	HTTP3_REQUEST_PART_BODY			= 1,
	/** @internal @brief Its end: the trailers arrived. */
	HTTP3_REQUEST_PART_END			= 2,
	/** @internal @brief Nothing, it ended. */
	HTTP3_REQUEST_PART_NONE			= 3

} Http3RequestPart;

struct Http3Connection;

/** @internal @brief A stream of a client. */
typedef struct Http3Stream {

	/** @internal @brief Its connection. */
	struct Http3Connection *connection;
	/** @internal @brief Its stream of QUIC. */
	QuicStream *quic;
	/** @internal @brief What it is. */
	Http3StreamKind kind;

	/** @internal @brief The type of the stream or the header of a frame, while it arrives. */
	Http3Header header;
	/** @internal @brief A frame is being read, with its type and the bytes of its payload that did not arrive. */
	bool framed;
	u64 type;
	u64 left;
	/** @internal @brief The payload of the frame is dropped. */
	bool skipped;

	/** @internal @brief The payload of a frame that is needed whole, while it arrives. */
	u8 *payload;
	size_t payload_size;
	size_t payload_length;

	/** @internal @brief What was read of an instruction of QPACK. */
	Http3QpackStream qpack;

	/** @internal @brief Of a request: the part that comes next, and since when its head is waited for. */
	Http3RequestPart part;
	u64 head_since;
	/** @internal @brief Its fields are more than the limit. */
	bool oversized;
	/** @internal @brief It is a tunnel: only DATA follows its head. */
	bool tunnel;
	/** @internal @brief It said the length of its body, and the bytes that did not arrive. */
	bool body_known;
	u64 body_left;
	/** @internal @brief Its body, or what follows it, is not valid: its owner can look at it when it is told that it left. */
	bool malformed;
	/** @internal @brief The owner knows it, until it is told that it ended or it says that it finished. */
	bool owned;
	/** @internal @brief What the owner gave for it. */
	void *data;
	/** @internal @brief Nothing else is done with it. */
	bool done;

	/** @internal @brief The priority that its client asked for, and what the application says instead. */
	Http2Priority priority;
	Http2PriorityOverride override;
	/** @internal @brief A PRIORITY_UPDATE said it: the header of its request does not change it. */
	bool updated;

	/** @internal @brief The next one of its connection. */
	struct Http3Stream *next;

} Http3Stream;

/** @internal @brief Who answers the requests of a connection. None of its functions can release the connection. */
typedef struct Http3Owner {

	/**
	 * @internal
	 * @brief A request started.
	 *
	 * @param[in] head its head, valid only here; NULL when it has to be answered with an error
	 * @param[in] error that error: the method, the size of the target or the size of the fields
	 * @param[in] ended it has no body
	 * @return 0 when it takes it, 1 when it is refused: nothing else is said of it
	 */
	u8 (*request) (void *owner, Http3Stream *stream, const CerverHttpHead *head, const Http2RequestError error, const bool ended);

	/** @internal @brief Bytes of its body. @return the ones that it takes: the others wait for http3_connection_receive () */
	size_t (*body) (void *owner, Http3Stream *stream, const u8 *bytes, const size_t length);

	/** @internal @brief Its body ended; not called when the request started without one. */
	void (*ended) (void *owner, Http3Stream *stream);

	/** @internal @brief The client left it, or it was not valid: the owner can not use it after this. */
	void (*left) (void *owner, Http3Stream *stream);

} Http3Owner;

/** @internal @brief What a connection needs. */
typedef struct Http3Options {

	/** @internal @brief The limits of the requests, the ones of HTTP/1.1. */
	CerverHttpParserLimits limits;
	/** @internal @brief The most that the fields of a request take (RFC 9114 section 4.2.2). */
	size_t max_field_section_size;
	/** @internal @brief WebSockets are taken (RFC 9220). */
	bool websockets;
	/** @internal @brief Who answers, and what it is given. */
	Http3Owner owner;
	void *owner_data;

} Http3Options;

/** @internal @brief The priorities of requests that did not arrive yet that a connection remembers. */
#define HTTP3_PRIORITY_UPDATES					(1 << 5)

/** @internal @brief The PRIORITY_UPDATE frame of a request that did not arrive yet. */
typedef struct Http3PriorityUpdate {

	/** @internal @brief The stream of the request. */
	u64 id;
	/** @internal @brief What its client said. */
	Http2Priority priority;

} Http3PriorityUpdate;

/** @internal @brief The side of HTTP/3 of a server in a connection of QUIC. */
typedef struct Http3Connection {

	/** @internal @brief The streams of the connection of QUIC. */
	QuicStreams *quic;
	/** @internal @brief What it was created with. */
	Http3Options options;
	/** @internal @brief Its own stream of control. */
	QuicStream *control;
	/** @internal @brief The error that ends the connection, for quic_connection_close (). */
	Http3Error error;

	/** @internal @brief The streams of the client. */
	Http3Stream *streams;
	/** @internal @brief How many requests its owner has. */
	size_t requests;
	/** @internal @brief The kinds that the client already opened: each one, once. */
	bool opened[HTTP3_STREAM_KINDS];

	/** @internal @brief What the client said. */
	bool settled;
	Http3PeerSettings peer;
	/** @internal @brief The largest push that the client lets, and whether it said one. */
	bool has_max_push;
	u64 max_push;
	/** @internal @brief The last GOAWAY of the client, QUIC_VARINT_MAX without one. */
	u64 peer_goaway;

	/** @internal @brief The id after the last request that was seen. */
	u64 next_request;
	/** @internal @brief The requests from this id are not taken: the last GOAWAY that was sent, QUIC_VARINT_MAX without one. */
	u64 goaway;

	/** @internal @brief The frames of its stream of control. */
	u64 control_frames;

	/** @internal @brief The client said a priority: without it the responses take turns. */
	bool prioritized;
	/** @internal @brief The priorities of requests that did not arrive yet, the last ones. */
	Http3PriorityUpdate updates[HTTP3_PRIORITY_UPDATES];
	unsigned int n_updates;
	/** @internal @brief The one of the header of the head that is being decoded, and whether it has one. */
	Http2Priority head_priority;
	bool head_prioritized;

	/** @internal @brief The memory where the fields are decoded, and the head that is built with them. */
	Http3Qpack qpack;
	Http2RequestHead head;

} Http3Connection;

/** @internal @brief Creates the side of a server and gives its SETTINGS to the client. @return NULL on error */
CERVER_PRIVATE Http3Connection *http3_connection_create (QuicStreams *quic, const Http3Options *options);

/** @internal @brief Releases a connection: its owner is told of each request that it has. The streams of QUIC go on. */
CERVER_PRIVATE void http3_connection_delete (Http3Connection *connection);

/**
 * @internal
 * @brief Reads what arrived in all the streams.
 *
 * It is called when the connection of QUIC has news, and when the owner can take more of a body or finished a request.
 *
 * @return #HTTP3_ERROR_NONE, or the error that ends the connection
 */
CERVER_PRIVATE Http3Error http3_connection_receive (Http3Connection *connection);

/**
 * @internal
 * @brief Tells the client that the server ends.
 *
 * @param[in] last no more requests are taken; false only says that the end is near
 * @return 0 on success, 1 on error
 */
CERVER_PRIVATE u8 http3_connection_goaway (Http3Connection *connection, const bool last);

/**
 * @internal
 * @brief Sends some fields: a head, or the trailers.
 *
 * @param[in] end they are the last thing of the response
 * @return 0 on success, 1 when they do not fit or without memory: nothing was sent, or the stream was reset
 */
CERVER_PRIVATE u8 http3_stream_fields_send (
	Http3Stream *stream, const Http2HpackField *fields, const size_t count, const bool end
);

/**
 * @internal
 * @brief Sends bytes of a body.
 *
 * @param[in] end they are the last ones; it only counts when all of them fit
 * @return the ones that fit
 */
CERVER_PRIVATE size_t http3_stream_data_send (Http3Stream *stream, const u8 *bytes, const size_t length, const bool end);

/**
 * @internal
 * @brief Ends the requests whose head is not whole after a timeout, in the units of the times that are given.
 * @return how many
 */
CERVER_PRIVATE size_t http3_connection_heads_cut (Http3Connection *connection, const u64 now, const u64 timeout);

/** @internal @brief The bytes that a stream of QUIC still takes. */
CERVER_HIDDEN size_t http3_stream_room (const QuicStream *quic);

/** @internal @brief The owner ends a request with an error, and does not use it after this. */
CERVER_PRIVATE void http3_stream_reset (Http3Stream *stream, const Http3Error error);

/** @internal @brief The owner gave the whole response, and does not use the request after this: what is left of it is dropped. */
CERVER_PRIVATE void http3_stream_finish (Http3Stream *stream);

#pragma endregion

#pragma region priorities

/** @internal @brief A request arrived: it takes the priority that came before it, or the default one. */
CERVER_HIDDEN void http3_stream_priority_begin (Http3Stream *stream);

/** @internal @brief Reads the header of the priority of the head that is being decoded, any other field is nothing. */
CERVER_HIDDEN void http3_priority_field (Http3Connection *connection, const Http2HpackField *field);

/** @internal @brief The head was decoded: its request takes the priority of its header, except after a PRIORITY_UPDATE. */
CERVER_HIDDEN void http3_stream_priority_head (Http3Stream *stream);

/** @internal @brief A PRIORITY_UPDATE of a request arrived (RFC 9218 section 7.2). Returns the error of the connection. */
CERVER_HIDDEN Http3Error http3_connection_priority_update (
	Http3Connection *connection, const u64 id, const char *value, const size_t length
);

/** @internal @brief The priority of the endpoint of a request is used instead of the one of its client. */
CERVER_PRIVATE void http3_stream_priority_route (Http3Stream *stream, const Http2Priority *priority);

/** @internal @brief The header of a response changes its priority (RFC 9218 section 8). */
CERVER_PRIVATE void http3_stream_priority_response (Http3Stream *stream, const char *value, const size_t length);

/** @internal @brief The urgency of the response of a request, from 0 to 7. */
CERVER_HIDDEN u8 http3_stream_urgency (const Http3Stream *stream);

#pragma endregion

#pragma region response

/** @internal @brief How a part of a response was sent. */
typedef enum Http3ResponseResult {

	/** @internal @brief It was. */
	HTTP3_RESPONSE_RESULT_SENT		= 0,
	/** @internal @brief Its stream has no place for it until its client takes what it has. */
	HTTP3_RESPONSE_RESULT_WAITS		= 1,
	/** @internal @brief It can not be sent: the request has to be reset. */
	HTTP3_RESPONSE_RESULT_FAILED	= 2

} Http3ResponseResult;

/** @internal @brief The response of a request; a zeroed one did not start. */
typedef struct Http3Response {

	/** @internal @brief Its head was sent, and not only an interim one. */
	bool head_sent;
	/** @internal @brief Its end was sent. */
	bool end_sent;
	/** @internal @brief The length that its head said. */
	Http2ResponseLength length;

} Http3Response;

/**
 * @internal
 * @brief Sends the head of a response, as a stream of the server has it (#HTTP_CONNECTION_OUTPUT_KIND_HEAD).
 *
 * The fields of a connection of HTTP/1.1 are left out. In a tunnel, only its handshake answers with success.
 */
CERVER_PRIVATE Http3ResponseResult http3_response_head_send (
	Http3Response *response, Http3Stream *stream, const char *head, const size_t size
);

/**
 * @internal
 * @brief Sends bytes of the body; the ones that complete the length that the head said end the stream.
 *
 * @param[out] sent how many of them, also when the others wait
 */
CERVER_PRIVATE Http3ResponseResult http3_response_body_send (
	Http3Response *response, Http3Stream *stream, const u8 *bytes, const size_t length, size_t *sent
);

/** @internal @brief The response has nothing else. @return 0 on success, 1 when it is not whole: the request has to be reset */
CERVER_PRIVATE u8 http3_response_end (Http3Response *response, Http3Stream *stream);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
