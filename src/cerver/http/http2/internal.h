/**
 * @file http/http2/internal.h
 * @internal
 * @brief What only cerver knows of HTTP/2: the settings and the stats of a cerver that serves it.
 *
 * This header is not installed, the ones of include/ only have the types and their API.
 */

#ifndef _CERVER_HTTP_HTTP2_INTERNAL_H_
#define _CERVER_HTTP_HTTP2_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/scheduler.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/parser/parser.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

/** @internal @brief What a cerver that serves HTTP/2 keeps: its settings and its stats. */
typedef struct Http2Server {

	/** @internal @brief The settings of its connections. */
	Http2Settings settings;

	/** @internal @brief Its stats, read with CERVER_STATS_GET and written with CERVER_STATS_ADD. */
	Http2Stats stats;

} Http2Server;

/**
 * @internal
 * @brief Releases what a cerver that serves HTTP/2 keeps.
 *
 * @param[in,out] http_cerver the HttpCerver; it stops serving HTTP/2
 */
CERVER_HIDDEN void http2_server_delete (struct _HttpCerver *http_cerver);

/** @internal @brief The WINDOW_UPDATE frames that a connection takes in each window without anything that asks for them. */
#define HTTP2_ABUSE_UPDATE_GRACE				(1 << 6)

/** @internal @brief The WINDOW_UPDATE frames that each stream that is opened pays for. */
#define HTTP2_ABUSE_UPDATE_PER_STREAM			2

/** @internal @brief The WINDOW_UPDATE frames that each DATA frame with bytes that is sent pays for: its stream and its connection. */
#define HTTP2_ABUSE_UPDATE_PER_FRAME			2

/** @internal @brief The bytes of DATA that are sent that pay for one more WINDOW_UPDATE frame. */
#define HTTP2_ABUSE_UPDATE_BYTES				(1 << 10)

/** @internal @brief The most WINDOW_UPDATE frames that a connection has paid for at once. */
#define HTTP2_ABUSE_UPDATE_MAX					(1 << 16)

/** @internal @brief The CONTINUATION frames that a header block can have. */
#define HTTP2_ABUSE_MAX_CONTINUATIONS			(1 << 5)

/** @internal @brief A CONTINUATION frame that does not end its block with less bytes than these asks for work and carries almost nothing. */
#define HTTP2_ABUSE_CONTINUATION_MIN_SIZE		(1 << 4)

/** @internal @brief The frames that answer the ones of a client (the ACKs, the resets) that can wait for it to take them. */
#define HTTP2_ABUSE_MAX_PENDING_ANSWERS			(1 << 8)

/**
 * @internal
 * @brief What a connection counts of its client against the known attacks of HTTP/2 (RFC 9113 section 10.5): the
 * streams that are reset and the frames that ask for work and carry nothing, in a window of time that starts again
 * when it ends. It belongs to the thread of the loop of its connection.
 */
typedef struct Http2Abuse {

	/** @internal @brief The milliseconds of a window, and the ones of the clock when the current one started. */
	u64 window;
	u64 started;

	/** @internal @brief The limits of a window, from the settings. */
	unsigned int max_resets;
	unsigned int max_control_frames;

	/** @internal @brief The resets and the control frames of the current window. */
	unsigned int n_resets;
	unsigned int n_control_frames;

	/** @internal @brief The WINDOW_UPDATE frames that are paid for and were not received yet. */
	unsigned int updates;

	/** @internal @brief The bytes of DATA that were sent and did not pay for a WINDOW_UPDATE frame yet. */
	size_t update_bytes;

	/** @internal @brief The CONTINUATION frames of the header block that is being received. */
	unsigned int n_continuations;

	/** @internal @brief Where the last answers to the frames of the client end in the output of the connection: a ring. */
	u64 answers[HTTP2_ABUSE_MAX_PENDING_ANSWERS];

	/** @internal @brief The place of the ring that the next answer takes: the one of the oldest when it is full. */
	unsigned int answers_next;

	/** @internal @brief The answers that the ring has. */
	unsigned int n_answers;

	/** @internal @brief Where the last answer ends in the output of the connection. */
	u64 answers_last;

	/** @internal @brief Where the last answer ended the last time that the output was given to its client. */
	u64 answers_settled;

} Http2Abuse;

/**
 * @internal
 * @brief Starts the counts of a connection.
 *
 * @param[out] abuse the counts
 * @param[in] settings the settings of the cerver, with the window and its limits
 * @param[in] now the milliseconds of the clock of the loop
 */
CERVER_PRIVATE void http2_abuse_init (Http2Abuse *abuse, const Http2Settings *settings, const u64 now);

/**
 * @internal
 * @brief Counts a stream that is reset: by its client, by the cerver because of an error of the client, or
 * refused (the rapid reset attack, and the ones that make the cerver reset).
 *
 * @param[in,out] abuse the counts
 * @param[in] now the milliseconds of the clock of the loop
 * @retval HTTP2_ERROR_NO_ERROR the connection goes on
 * @retval HTTP2_ERROR_ENHANCE_YOUR_CALM more resets than the limit of the window: the connection ends
 */
CERVER_PRIVATE Http2Error http2_abuse_reset (Http2Abuse *abuse, const u64 now);

/**
 * @internal
 * @brief Counts a frame that asks for work and carries nothing: a PING or a SETTINGS that is not an ACK, an ACK
 * that nothing asked for, a PRIORITY, a PRIORITY_UPDATE, a frame of a type that is not known and an empty DATA
 * frame that does not end its stream.
 *
 * @param[in,out] abuse the counts
 * @param[in] now the milliseconds of the clock of the loop
 * @retval HTTP2_ERROR_NO_ERROR the connection goes on
 * @retval HTTP2_ERROR_ENHANCE_YOUR_CALM more frames than the limit of the window: the connection ends
 */
CERVER_PRIVATE Http2Error http2_abuse_control (Http2Abuse *abuse, const u64 now);

/**
 * @internal
 * @brief A stream was opened: its client can update its window.
 *
 * @param[in,out] abuse the counts
 */
CERVER_PRIVATE void http2_abuse_stream_opened (Http2Abuse *abuse);

/**
 * @internal
 * @brief A DATA frame was sent: its client can give back its bytes to the window of the stream and to the one of
 * the connection. An empty frame pays for nothing, it takes nothing from a window.
 *
 * @param[in,out] abuse the counts
 * @param[in] length the bytes of the frame
 */
CERVER_PRIVATE void http2_abuse_data_sent (Http2Abuse *abuse, const size_t length);

/**
 * @internal
 * @brief Counts a WINDOW_UPDATE frame: one that was paid for is free, any other is a control frame of
 * http2_abuse_control ().
 *
 * @param[in,out] abuse the counts
 * @param[in] now the milliseconds of the clock of the loop
 * @retval HTTP2_ERROR_NO_ERROR the connection goes on
 * @retval HTTP2_ERROR_ENHANCE_YOUR_CALM more frames than the limit of the window: the connection ends
 */
CERVER_PRIVATE Http2Error http2_abuse_window_update (Http2Abuse *abuse, const u64 now);

/**
 * @internal
 * @brief A header block starts with its HEADERS frame: it has no CONTINUATION frames yet.
 *
 * @param[in,out] abuse the counts
 */
CERVER_PRIVATE void http2_abuse_block_started (Http2Abuse *abuse);

/**
 * @internal
 * @brief Counts a CONTINUATION frame of the header block that is being received (the CONTINUATION flood): a
 * block can have #HTTP2_ABUSE_MAX_CONTINUATIONS, and a frame that does not end the block with less than
 * #HTTP2_ABUSE_CONTINUATION_MIN_SIZE bytes is also a control frame of http2_abuse_control ().
 *
 * @param[in,out] abuse the counts
 * @param[in] length the bytes of the fragment of the frame
 * @param[in] end_headers whether the frame ends its block
 * @param[in] now the milliseconds of the clock of the loop
 * @retval HTTP2_ERROR_NO_ERROR the connection goes on
 * @retval HTTP2_ERROR_ENHANCE_YOUR_CALM too many frames in the block or in the window: the connection ends
 */
CERVER_PRIVATE Http2Error http2_abuse_continuation (
	Http2Abuse *abuse, const size_t length, const bool end_headers, const u64 now
);

/**
 * @internal
 * @brief Counts an answer to a frame of the client that was written to the output of its connection: a client
 * that asks and does not read can not make them pile up. The answers that are written between two times that
 * the output is given to its client are never too many, however many they are.
 *
 * @param[in,out] abuse the counts
 * @param[in] position where the answer ends in the output of the connection
 * @param[in] sent the bytes of that output that its client took
 * @retval HTTP2_ERROR_NO_ERROR the answer can wait
 * @retval HTTP2_ERROR_ENHANCE_YOUR_CALM the answer that was written #HTTP2_ABUSE_MAX_PENDING_ANSWERS before
 * this one was already given to its client, that did not take it: the connection ends
 */
CERVER_PRIVATE Http2Error http2_abuse_answer_queued (Http2Abuse *abuse, const u64 position, const u64 sent);

/**
 * @internal
 * @brief The output of the connection was given to its client: the answers that were written until now and that
 * it does not take count against it from now on.
 *
 * @param[in,out] abuse the counts
 */
CERVER_PRIVATE void http2_abuse_answers_settled (Http2Abuse *abuse);

/** @internal @brief The major and the minor version of the head of a request of HTTP/2. */
#define HTTP2_REQUEST_VERSION_MAJOR				2
#define HTTP2_REQUEST_VERSION_MINOR				0

/**
 * @internal
 * @brief Why the fields of a request can not be the head of a request: what its stream is answered.
 */
typedef enum Http2RequestError {

	/** @internal @brief The head is complete. */
	HTTP2_REQUEST_ERROR_NONE			= 0,

	/** @internal @brief The fields break a rule of RFC 9113 section 8, Http2RequestHead::fields_error says which: the stream is reset with PROTOCOL_ERROR. */
	HTTP2_REQUEST_ERROR_FIELDS			= 1,

	/** @internal @brief The method is not a token, the path is not one of a request, or the authority or the host have bytes that are not theirs: the stream is reset with PROTOCOL_ERROR. */
	HTTP2_REQUEST_ERROR_TARGET			= 2,

	/** @internal @brief The host is not the one of the authority: the stream is reset with PROTOCOL_ERROR. */
	HTTP2_REQUEST_ERROR_HOST			= 3,

	/** @internal @brief The method is a token that cerver does not implement, or a CONNECT that does not ask for a WebSocket: answered with 501. */
	HTTP2_REQUEST_ERROR_METHOD			= 4,

	/** @internal @brief The path is longer than the limit of the request target: answered with 414. */
	HTTP2_REQUEST_ERROR_TARGET_SIZE		= 5,

	/** @internal @brief More fields, or more bytes in them, than the limits of the headers: answered with 431. */
	HTTP2_REQUEST_ERROR_FIELDS_SIZE		= 6,

	/** @internal @brief Without memory: the stream is refused. */
	HTTP2_REQUEST_ERROR_MEMORY			= 7

} Http2RequestError;

/** @internal @brief Bytes of a head that grow when they are needed. */
typedef struct Http2RequestBytes {

	char *bytes;
	size_t size;
	size_t used;

} Http2RequestBytes;

/**
 * @internal
 * @brief The head of a request that is built from the fields of its header block, as the parser of HTTP/1.1
 * gives the one of its requests: the bytes of the target and of each name and value, each one followed by a
 * byte of its own, and the spans of the fields. The connections of a loop share one, used again for each block.
 */
typedef struct Http2RequestHead {

	/** @internal @brief The limits of the target and of the fields, the ones of the requests of HTTP/1.1. */
	CerverHttpParserLimits limits;

	/** @internal @brief A request without a host, or with an empty one, is malformed: the rule of HTTP/3 (RFC 9114 section 4.3.1). */
	bool needs_host;

	/** @internal @brief The peer was not told that it can use :protocol, so a request with it is malformed (RFC 8441 section 4). */
	bool no_tunnels;

	/** @internal @brief What the rules of RFC 9113 section 8 need of the fields, and the rule that was broken. */
	Http2RequestFields fields;
	Http2FieldsError fields_error;

	/** @internal @brief The first error of the head; the fields after it are checked and not kept. */
	Http2RequestError error;

	/** @internal @brief The bytes that the spans point to. */
	Http2RequestBytes bytes;

	/** @internal @brief The values of the cookie fields, joined (RFC 9113 section 8.2.3). */
	Http2RequestBytes cookie;

	/** @internal @brief The fields, with the host of the authority and the joined cookie at the end. */
	CerverHttpField *list;
	unsigned int count;
	unsigned int capacity;

	/** @internal @brief The regular fields that were received and the bytes of their names and their values, for the limits. */
	unsigned int received;
	size_t fields_size;

	/** @internal @brief A content-length was kept: one that says the same again is not a second field. */
	bool length_kept;

	/** @internal @brief The method, a value of #REQUEST_METHOD_MAP, and whether it was found. */
	unsigned int method;
	bool has_method;

	/** @internal @brief Its :protocol is websocket: its CONNECT asks for a tunnel (RFC 8441). */
	bool tunnel;

	/** @internal @brief The path, the authority and the host, in the bytes. */
	CerverHttpSpan path;
	CerverHttpSpan authority;
	bool has_authority;
	CerverHttpSpan host;
	bool has_host;

} Http2RequestHead;

/** @internal @brief The most bytes of a buffer for the header blocks that is kept without use. */
#define HTTP2_BUFFER_KEEP_SIZE					(1 << 14)

/** @internal @brief The bytes of a literal that is decoded, or of a block that is encoded: they grow with what they need. */
typedef struct Http2HpackBuffer {

	u8 *bytes;
	size_t size;
	size_t used;

	/** @internal @brief The most bytes that were used since the buffer was cleansed, without the ones of #used. */
	size_t written;

} Http2HpackBuffer;

/**
 * @internal
 * @brief Gives a decoder the buffer of its literals, that other decoders of its thread can also use: it is only used
 * inside of http2_hpack_decode (). Its owner cleanses it with http2_hpack_buffer_rest ().
 *
 * @param[in,out] decoder the decoder, before its first block
 * @param[in] buffer the buffer, that lives longer than the decoder
 */
CERVER_PRIVATE void http2_hpack_decoder_share (Http2HpackDecoder *decoder, Http2HpackBuffer *buffer);

/**
 * @internal
 * @brief Gives an encoder the buffer of its block, that other encoders of its thread can also use: it has the block
 * from http2_hpack_encoder_begin () until its owner cleanses it with http2_hpack_buffer_rest ().
 *
 * @param[in,out] encoder the encoder, before its first block
 * @param[in] buffer the buffer, that lives longer than the encoder
 */
CERVER_PRIVATE void http2_hpack_encoder_share (Http2HpackEncoder *encoder, Http2HpackBuffer *buffer);

/**
 * @internal
 * @brief Cleanses the bytes that a buffer had, for who uses it next.
 *
 * @param[in,out] buffer the buffer
 * @param[in] keep whether its memory is kept, never more than #HTTP2_BUFFER_KEEP_SIZE; without it, it is released
 */
CERVER_PRIVATE void http2_hpack_buffer_rest (Http2HpackBuffer *buffer, const bool keep);

/**
 * @internal
 * @brief Cleanses the bytes that a head had, for the block of another connection.
 *
 * @param[in,out] head the head; http2_request_head_begin () starts the next one
 * @param[in] keep whether its memory is kept, never more than #HTTP2_BUFFER_KEEP_SIZE for each buffer; without it,
 * it is released
 */
CERVER_PRIVATE void http2_request_head_rest (Http2RequestHead *head, const bool keep);

/**
 * @internal
 * @brief What a connection of HTTP/2 uses only while it handles a header block, that its loop does without a stop:
 * the connections of a loop share them, and one that waits idle has none of it. Their bytes are cleansed before
 * another connection uses them; the ones that a buffer left when it grew went back to the allocator as they were.
 */
typedef struct Http2Buffers {

	/** @internal @brief The literal that is decoded. */
	Http2HpackBuffer literal;
	/** @internal @brief The block that is encoded. */
	Http2HpackBuffer block;
	/** @internal @brief The head of the request of the block that was decoded. */
	Http2RequestHead head;

	/** @internal @brief Their memory is kept between two blocks: not in a loop that does not recycle. */
	bool keep;

} Http2Buffers;

/**
 * @internal
 * @brief Deletes the buffers of a loop.
 *
 * @param[in] buffers the buffers; they can be NULL
 */
CERVER_PRIVATE void http2_buffers_delete (Http2Buffers *buffers);

/**
 * @internal
 * @brief Prepares a head for the blocks of a connection.
 *
 * @param[out] head the head
 * @param[in] limits the limits of the target and of the fields of a request; a limit of 0 does not limit
 */
CERVER_PRIVATE void http2_request_head_init (Http2RequestHead *head, const CerverHttpParserLimits *limits);

/**
 * @internal
 * @brief Releases the memory of a head.
 *
 * @param[in,out] head the head
 */
CERVER_PRIVATE void http2_request_head_end (Http2RequestHead *head);

/**
 * @internal
 * @brief Starts the head of the next request: it keeps its memory and forgets its fields.
 *
 * @param[in,out] head the head
 */
CERVER_PRIVATE void http2_request_head_begin (Http2RequestHead *head);

/**
 * @internal
 * @brief Adds the next field of the header block of a request, in its order: it is checked with
 * http2_request_fields_check () and kept. After the first error the fields are not kept, so the whole block can
 * still be decoded.
 *
 * @param[in,out] head the head
 * @param[in] field the field
 * @return the first error of the head, HTTP2_REQUEST_ERROR_NONE when there is none
 */
CERVER_PRIVATE Http2RequestError http2_request_head_add (Http2RequestHead *head, const Http2HpackField *field);

/**
 * @internal
 * @brief Ends the head of a request after the last field of its block: the rules of the whole request are
 * checked, the authority becomes its host and its cookies become one field.
 *
 * @param[in,out] head the head
 * @param[out] parsed the head as a parser gives it: its base, its method, its target, its fields, its
 * Content-Length and its version; it points to the memory of the head, that is valid until the next
 * http2_request_head_begin (). It is not changed on error
 * @return the first error of the head, HTTP2_REQUEST_ERROR_NONE when there is none
 */
CERVER_PRIVATE Http2RequestError http2_request_head_complete (Http2RequestHead *head, CerverHttpHead *parsed);

struct HttpConnection;
struct Http2Stream;

/** @internal @brief Whether the first bytes of a connection are the preface of a client of HTTP/2 (RFC 9113 section 3.4). */
typedef enum Http2PrefaceMatch {

	/** @internal @brief They are not: the connection is one of HTTP/1.1, that gets the bytes that matched and these ones. */
	HTTP2_PREFACE_MATCH_NO				= 0,

	/** @internal @brief They are the start of the preface, the rest of it did not arrive yet. */
	HTTP2_PREFACE_MATCH_MORE			= 1,

	/** @internal @brief The whole preface arrived: the connection is one of HTTP/2. */
	HTTP2_PREFACE_MATCH_YES				= 2

} Http2PrefaceMatch;

/**
 * @internal
 * @brief The bytes of the preface that a connection received, in any pieces. The ones that matched are not
 * kept: they are the first ones of #HTTP2_CLIENT_PREFACE. A zeroed one has received nothing.
 */
typedef struct Http2Preface {

	/** @internal @brief The bytes that matched. */
	size_t matched;

} Http2Preface;

/**
 * @internal
 * @brief Compares the next bytes of a connection with what is left of the preface.
 *
 * @param[in,out] preface what the connection received of the preface; it does not change when they do not match
 * @param[in] bytes the bytes
 * @param[in] length their size
 * @param[out] consumed the bytes that are part of the preface; with #HTTP2_PREFACE_MATCH_YES the ones after
 * them are the first frames of the client
 * @return whether they match
 */
CERVER_PRIVATE Http2PrefaceMatch http2_preface_match (
	Http2Preface *preface, const char *bytes, const size_t length, size_t *consumed
);

/** @internal @brief The bytes of frames that wait in the output of a carrier with which its streams stop giving it more. */
#define HTTP2_OUTPUT_CARRIER_LIMIT				(1 << 18)

/**
 * @internal
 * @brief The frames whose payload is a file that wait in the output of a carrier with which its streams stop
 * giving it more: each one keeps the file of its stream open, however few bytes it has.
 */
#define HTTP2_OUTPUT_CARRIER_FILES				(1 << 5)

/** @internal @brief The most bytes of a DATA frame that is sent, the size that every client takes, whatever the one that its settings allow. */
#define HTTP2_OUTPUT_FRAME_LIMIT				HTTP2_FRAME_DEFAULT_MAX_SIZE

/** @internal @brief The bytes of DATA that a stream has to put in frames while its deadline runs to get another one. */
#define HTTP2_OUTPUT_PROGRESS_BYTES				(1 << 14)

/** @internal @brief The window of a connection that a cerver announces when it starts, so it does not limit the uploads. */
#define HTTP2_CONNECTION_WINDOW					(1 << 20)

/** @internal @brief The PRIORITY_UPDATE frames of streams that are not open yet that a connection remembers, the last ones. */
#define HTTP2_CONNECTION_UPDATES				(1 << 5)

/** @internal @brief What the application says of the priority of a response: it is used instead of what its client asked for. */
typedef struct Http2PriorityOverride {

	/** @internal @brief The values of the members that were set. */
	Http2Priority priority;
	/** @internal @brief The members that were set. */
	bool urgency;
	bool incremental;

} Http2PriorityOverride;

/** @internal @brief The PRIORITY_UPDATE frame of a stream that is not open yet. */
typedef struct Http2PriorityUpdate {

	/** @internal @brief The stream. */
	u32 stream_id;
	/** @internal @brief The priority that its client asked for. */
	Http2Priority priority;

} Http2PriorityUpdate;

/** @internal @brief Streams in the order in which they entered; a zeroed one is empty. A stream is in one list at most. */
typedef struct Http2StreamList {

	/** @internal @brief The stream that entered first, NULL when the list is empty. */
	struct Http2Stream *first;
	/** @internal @brief The stream that entered last. */
	struct Http2Stream *last;
	/** @internal @brief The streams of the list. */
	unsigned int count;

} Http2StreamList;

/** @internal @brief What the body of a response can still have, from the Content-Length of its head; a zeroed one has no limit. */
typedef struct Http2ResponseLength {

	/** @internal @brief The head said how long the body is. */
	bool known;
	/** @internal @brief The bytes of the body that were not sent yet. */
	u64 left;

} Http2ResponseLength;

struct CerverHttpWebSocket;

/** @internal @brief What the WebSocket of a stream asked of it, only of its loop; a zeroed one has no WebSocket. */
typedef struct Http2Tunnel {

	/** @internal @brief The WebSocket, NULL before it starts and once it left its stream. */
	struct CerverHttpWebSocket *web_socket;

	/** @internal @brief It asked for a read. */
	bool reads;

	/** @internal @brief The bytes that it sends, that are of the WebSocket, NULL without them, and the ones that are in frames. */
	const char *data;
	size_t length;
	size_t taken;

} Http2Tunnel;

/**
 * @internal
 * @brief A stream of a connection of HTTP/2: its windows and what it sent. It belongs to the thread of the loop
 * of its connection; a thread of a pool only uses the HttpConnection that carries its request.
 */
typedef struct Http2Stream {

	/** @internal @brief Its id. */
	u32 id;
	/** @internal @brief Its state (RFC 9113 section 5.1). */
	Http2StreamState state;
	/** @internal @brief The connection without a socket that carries its request. */
	struct HttpConnection *connection;

	/** @internal @brief The bytes of DATA that its client takes, and the ones that the cerver takes from it. */
	i64 send_window;
	i64 receive_window;
	/** @internal @brief The bytes that were received and that its window did not get back yet. */
	size_t unacknowledged;

	/** @internal @brief A RST_STREAM frame came or left, and whether it came: its client knows that the stream ended. */
	bool reset;
	bool reset_received;
	/** @internal @brief The head of its response and its end were given to its carrier. */
	bool head_sent;
	bool end_sent;

	/** @internal @brief The bytes of DATA of its response that are in frames, and the ones that were when its deadline was armed. */
	u64 framed;
	u64 framed_armed;
	/** @internal @brief The ones that were when its whole send timeout started: its waits share it, and their progress. */
	u64 framed_started;
	/** @internal @brief The ones of the whole connection when its deadline was armed. */
	u64 framed_connection;
	/** @internal @brief The deadlines in a row that it got only because the other streams of its connection had the turns. */
	unsigned int yielded;

	/**
	 * @internal
	 * @brief Its place between the streams that send. A stream with something to send is in one place: between the
	 * ones that send, between the ones that wait for a file of its connection to leave, or in the list of the ones
	 * that wait for a window. http2_stream_output_remove () takes it from the one where it is.
	 */
	Http2ScheduleEntry schedule;
	/** @internal @brief It waits for a file of its connection to leave: its entry is in Http2Connection::files. */
	bool files_waits;
	/** @internal @brief The priority that its client asked for, and what the application says instead. */
	Http2Priority client_priority;
	Http2PriorityOverride priority_override;

	/** @internal @brief The list where it is, the one of the streams that wait for a window; NULL in none. */
	Http2StreamList *list;
	struct Http2Stream *list_next;
	struct Http2Stream *list_previous;

	/** @internal @brief Its client ended it: its request is complete. */
	bool request_ended;

	/** @internal @brief Its request asked for a WebSocket: its DATA frames are never the body of a request. */
	bool tunnels;
	/** @internal @brief It has one of the places of the WebSockets of its connection, until its memory goes back. */
	bool tunnel_counted;
	Http2Tunnel tunnel;

	/** @internal @brief Its request said the length of its body, and the bytes of it that did not arrive yet. */
	bool body_known;
	u64 body_left;

	/** @internal @brief What the body of its response can still have, from the head that was sent. */
	Http2ResponseLength length;

	/** @internal @brief Its output has nothing left: what waited for it goes on when its connection is settled. */
	bool flushed;
	/** @internal @brief Its request left its loop: its memory goes back when its connection is settled. */
	bool ended;

	/** @internal @brief The memory that the body of its request keeps, counted in its connection. */
	size_t buffered;
	/** @internal @brief Its window is held back: what it consumed is not given back until its connection keeps less memory. */
	bool held;

	/** @internal @brief The streams of its connection that are before and after it, in the order that they were opened. */
	struct Http2Stream *opened_next;
	struct Http2Stream *opened_previous;

} Http2Stream;

/**
 * @internal
 * @brief Adds a stream at the end of a list; it leaves the one where it was first, so a stream that is added
 * again to its list gets the last turn.
 *
 * @param[in,out] list the list
 * @param[in,out] stream the stream
 */
CERVER_PRIVATE void http2_stream_list_add (Http2StreamList *list, Http2Stream *stream);

/**
 * @internal
 * @brief Takes a stream from the list where it is; nothing happens when it is in none.
 *
 * @param[in,out] stream the stream
 */
CERVER_PRIVATE void http2_stream_list_remove (Http2Stream *stream);

/**
 * @internal
 * @brief The bytes of the next DATA frame of a stream: the most that its window, the one of its connection and
 * the frames of its client take. A stream sends one frame in each turn, so a big response does not leave the
 * others without theirs.
 *
 * @param[in] stream the stream
 * @param[in] connection_window the bytes of DATA that the client takes from all the streams
 * @param[in] max_frame_size the largest payload of a frame that the client takes
 * @param[in] available the bytes that the stream has to send
 * @return the bytes, 0 when there are none or a window is closed
 */
CERVER_PRIVATE u32 http2_output_data_size (
	const Http2Stream *stream, const i64 connection_window, const u32 max_frame_size, const size_t available
);

/**
 * @internal
 * @brief Whether a carrier takes more frames of its streams: what waits in their own outputs holds their
 * handlers back, and a RST_STREAM frame can still drop it.
 *
 * @param[in] queued the bytes that wait in the output of the carrier
 * @return true under #HTTP2_OUTPUT_CARRIER_LIMIT
 */
CERVER_PRIVATE bool http2_output_carrier_takes (const size_t queued);

/**
 * @internal
 * @brief The bytes of a header block with the headers of its frames; an empty block is still one frame.
 *
 * @param[in] size the bytes of the block
 * @param[in] max_frame_size the largest payload of a frame that the client takes
 * @return the bytes that http2_output_block_write () writes
 */
CERVER_PRIVATE size_t http2_output_block_size (const size_t size, const u32 max_frame_size);

/**
 * @internal
 * @brief Writes a header block as its HEADERS frame and the CONTINUATION ones that it needs, the last one with
 * END_HEADERS: they are written together, nothing of another stream can be between them (RFC 9113 section 4.3).
 *
 * @param[out] output where they are written, with room for http2_output_block_size () bytes
 * @param[in] stream_id the stream of the block
 * @param[in] flags the flags of its HEADERS frame, without END_HEADERS
 * @param[in] block the block
 * @param[in] size its size
 * @param[in] max_frame_size the largest payload of a frame that the client takes
 * @return the bytes that were written
 */
CERVER_PRIVATE size_t http2_output_block_write (
	u8 *output, const u32 stream_id, const u8 flags,
	const u8 *block, const size_t size, const u32 max_frame_size
);

/**
 * @internal
 * @brief Writes the header of a DATA frame; its payload follows it in the output of the carrier.
 *
 * @param[out] output where it is written, #HTTP2_FRAME_HEADER_SIZE bytes
 * @param[in] stream_id the stream
 * @param[in] length the bytes of its payload, 0 for a frame that only ends its stream
 * @param[in] end the frame ends the stream
 */
CERVER_PRIVATE void http2_output_data_write (u8 *output, const u32 stream_id, const u32 length, const bool end);

/**
 * @internal
 * @brief A DATA frame of a stream was given to its carrier: its bytes leave its window and count as its progress.
 *
 * @param[in,out] stream the stream
 * @param[in,out] connection_window the window of its connection
 * @param[in] length the bytes of the frame
 */
CERVER_PRIVATE void http2_output_data_framed (Http2Stream *stream, i64 *connection_window, const u32 length);

/**
 * @internal
 * @brief The increment of the WINDOW_UPDATE frame that a window is due: what was received and not given back,
 * once it is half of the window or the client has nothing left of it.
 *
 * @param[in] window the bytes that the client can still send
 * @param[in] unacknowledged the bytes that were consumed and that the window did not get back
 * @param[in] size the size of the whole window
 * @return the increment, 0 when no frame is due yet
 */
CERVER_PRIVATE u32 http2_output_window_update (const i64 window, const size_t unacknowledged, const u32 size);

/** @internal @brief What happens with a stream whose deadline to send ended. */
typedef enum Http2OutputExpired {

	/** @internal @brief Its client does not take its response: the stream is reset with CANCEL. */
	HTTP2_OUTPUT_EXPIRED_CANCEL			= 0,

	/** @internal @brief Its response moved while the deadline ran: it gets another one. */
	HTTP2_OUTPUT_EXPIRED_REARM			= 1

} Http2OutputExpired;

/**
 * @internal
 * @brief The deadline of the output of a carrier is the one of what it had when it was armed, never the one of
 * an empty output: with streams that keep writing it is never empty. A zeroed one is not armed.
 */
typedef struct Http2OutputProgress {

	/** @internal @brief The bytes that the carrier sent. */
	u64 sent;
	/** @internal @brief The bytes that it has to have sent for another deadline. */
	u64 mark;
	/** @internal @brief A deadline runs. */
	bool armed;

} Http2OutputProgress;

/**
 * @internal
 * @brief Arms the deadline of what waits in the output of a carrier; one that runs is not moved.
 *
 * @param[in,out] progress the progress of the carrier
 * @param[in] queued the bytes that wait in its output
 * @return true when a deadline has to be set: one was armed here
 */
CERVER_PRIVATE bool http2_output_progress_arm (Http2OutputProgress *progress, const size_t queued);

/**
 * @internal
 * @brief A carrier sent bytes of its output: once it sent the ones that it had when its deadline was armed, the
 * deadline ends, and http2_output_progress_arm () arms the one of what waits now.
 *
 * @param[in,out] progress the progress of the carrier
 * @param[in] bytes the bytes that were sent
 * @return true when the deadline ended
 */
CERVER_PRIVATE bool http2_output_progress_sent (Http2OutputProgress *progress, const size_t bytes);

/** @internal @brief The milliseconds that a connection that ends waits for its client to answer its PING, before it takes no more streams. */
#define HTTP2_CONNECTION_GOAWAY_TIMEOUT			(1 << 10)

/** @internal @brief The milliseconds that a client has to read #SOCKET_RECEIVES_MIN_SIZE bytes of a connection that ends. */
#define HTTP2_CONNECTION_TAIL_TIMEOUT			(1 << 12)

/** @internal @brief The most milliseconds that a connection that ends waits for its client to read its last responses. */
#define HTTP2_CONNECTION_TAIL_LIMIT				(1 << 18)

/** @internal @brief The bytes that a client can still send in each wait of a connection that ends: they are read and dropped. */
#define HTTP2_CONNECTION_TAIL_RECEIVE			(1 << 20)

/**
 * @internal
 * @brief How far a connection that ends without an error is (RFC 9113 section 6.8): its client is told first,
 * and the streams that it had already sent are still taken until it answers.
 */
typedef enum Http2Drain {

	/** @internal @brief It does not end. */
	HTTP2_DRAIN_NONE					= 0,

	/** @internal @brief Its client was told that it ends, with a GOAWAY frame that refuses no stream and a PING: its streams are still taken. */
	HTTP2_DRAIN_ANNOUNCED				= 1,

	/** @internal @brief Its client answered the PING, or its time ended: the GOAWAY frame with its last stream left, and no more are taken. It ends with its last stream. */
	HTTP2_DRAIN_LAST					= 2

} Http2Drain;

/**
 * @internal
 * @brief How a stream that is remembered ended: what a frame of it that comes later is (RFC 9113 section 5.1).
 */
typedef enum Http2Closed {

	/** @internal @brief It is not one of the streams that are remembered. */
	HTTP2_CLOSED_UNKNOWN				= 0,

	/** @internal @brief Its request and its response ended: its client knows, a frame of it is an error. */
	HTTP2_CLOSED_ENDED					= 1,

	/** @internal @brief Its client reset it: it knows, a frame of it is an error of the stream. */
	HTTP2_CLOSED_RESET_RECEIVED			= 2,

	/** @internal @brief The cerver reset or refused it: its client can have sent frames before it knew, they are dropped. */
	HTTP2_CLOSED_RESET_SENT				= 3

} Http2Closed;

/** @internal @brief The header block that a connection is receiving: the fragments of its HEADERS frame and of its CONTINUATION ones. */
typedef struct Http2Block {

	/** @internal @brief Its fragments, together, only of a block with CONTINUATION frames: one that came whole is decoded from its frame. */
	u8 *bytes;
	size_t size;
	size_t used;

	/** @internal @brief The stream of the block. */
	u32 stream_id;
	/** @internal @brief The block did not end: only a CONTINUATION frame of its stream can follow. */
	bool expected;
	/** @internal @brief Its HEADERS frame ended its stream. */
	bool end_stream;
	/** @internal @brief Its HEADERS frame opened its stream: the block is the head of a request. */
	bool opens;
	/** @internal @brief The bytes of its client that came before its HEADERS frame. */
	u64 start;

} Http2Block;

/**
 * @internal
 * @brief A connection of HTTP/2 of a cerver: what the connection that has its socket (its carrier) keeps of its
 * frames, its settings, its windows and its streams. Only the thread of the loop of its carrier uses it.
 */
typedef struct Http2Connection {

	/** @internal @brief The connection that has its socket. */
	struct HttpConnection *carrier;
	/** @internal @brief The settings and the stats of its cerver. */
	Http2Server *server;

	/** @internal @brief The parser of the frames of its client. */
	Http2FrameParser parser;
	/** @internal @brief The bytes of its preface and of the frames that were handled. */
	u64 received;
	/** @internal @brief The HPACK of the requests and the one of the responses. */
	Http2HpackDecoder *decoder;
	Http2HpackEncoder *encoder;

	/** @internal @brief The settings that its client was told. */
	Http2Settings local;
	/** @internal @brief The first frame of its client, its settings, arrived. */
	bool settings_received;
	/** @internal @brief Its client acknowledged the settings of the cerver, and the milliseconds of the loop when it has to; 0 without a timeout. */
	bool settings_acknowledged;
	u64 settings_deadline;

	/** @internal @brief The milliseconds of the loop when the header block that is being received has to end; 0 without a timeout. */
	u64 block_deadline;
	/** @internal @brief The same for a frame that did not arrive whole, that is not one of a body that is being received; 0 without one. */
	u64 frame_deadline;

	/** @internal @brief The window of the streams of its client and the largest payload of a frame that it takes. */
	u32 peer_initial_window_size;
	u32 peer_max_frame_size;

	/** @internal @brief The bytes of DATA that its client takes from all the streams, and the ones that the cerver takes. */
	i64 send_window;
	i64 receive_window;
	/** @internal @brief The bytes that were received and that its window did not get back yet. */
	size_t unacknowledged;

	/** @internal @brief The highest stream that its client opened. */
	u32 last_stream_id;
	/** @internal @brief The streams that count against the limit of concurrent ones. */
	unsigned int n_streams;
	/** @internal @brief The ones that asked for a WebSocket and got one of its places. */
	unsigned int n_tunnels;
	/** @internal @brief The streams that it opened since it started: each one is a request of the connection. */
	size_t n_requests;

	/** @internal @brief Its streams, in the order that they were opened, until their memory goes back. */
	Http2Stream *opened_first;
	Http2Stream *opened_last;

	/** @internal @brief The memory that the bodies of the requests of its streams keep, and the streams whose windows are held back because of it. */
	size_t buffered;
	unsigned int n_held;

	/** @internal @brief The last streams that ended and how each one did (a Http2Closed), to answer their late frames. */
	u32 *closed;
	u8 *closed_how;
	/** @internal @brief The end of its response was given to the connection. */
	bool *closed_end_sent;
	unsigned int closed_size;
	unsigned int closed_next;

	/** @internal @brief The header block that is being received. */
	Http2Block block;
	/** @internal @brief The buffers of its loop for the blocks, that are only its own ones while it handles one. */
	Http2Buffers *buffers;

	/** @internal @brief The bytes of DATA of all its streams that are in frames. */
	u64 framed;
	/** @internal @brief The streams that have something to send, by their priorities. */
	Http2Scheduler ready;
	/** @internal @brief The ones whose next part is a file, while the output of the carrier has all the files that it takes. */
	Http2Scheduler files;
	/** @internal @brief The ones that wait for a window. */
	Http2StreamList blocked;
	/** @internal @brief All that its client added to the windows of the connection and of its streams. */
	u64 granted;

	/**
	 * @internal
	 * @brief The turns of its streams for a place in each pool, only of a cerver whose connections of HTTP/2 have a
	 * part of it (Http2Settings::pool_share).
	 */
	EventTurn turns[EVENT_LOOP_LANES_SIZE];

	/** @internal @brief Its client sent a priority: the streams of one that never does take turns. */
	bool prioritized;
	/** @internal @brief The priority of the header block that is being decoded, and whether the block has one. */
	Http2Priority block_priority;
	bool block_prioritized;
	/** @internal @brief The last priorities of streams that are not open yet, in the order in which they came. */
	Http2PriorityUpdate updates[HTTP2_CONNECTION_UPDATES];
	unsigned int n_updates;

	/** @internal @brief What is counted of its client against the known attacks. */
	Http2Abuse abuse;

	/** @internal @brief The deadline of what waits in the output of its carrier, and the milliseconds of the loop when it ends while it runs. */
	Http2OutputProgress progress;
	u64 output_deadline;

	/** @internal @brief The milliseconds of the loop when it is closed if it has no streams, set each time that it is settled. */
	u64 idle_deadline;

	/** @internal @brief Its client sent a GOAWAY frame: it opens no more streams. */
	bool closing;

	/** @internal @brief How far it is when it ends without an error, and the milliseconds of the loop when it stops waiting for the answer to its PING. */
	Http2Drain drain;
	u64 drain_deadline;

	/** @internal @brief The error that ended it, and whether it ended: its carrier closes once what it has was sent. */
	Http2Error error;
	bool failed;

	/** @internal @brief The bytes of #framed that its client read, as its windows and its answer to the PING tell, and the ones before that PING. */
	u64 read;
	u64 pinged;
	/** @internal @brief The milliseconds of the loop when its client sent something for the last time. */
	u64 heard;

	/** @internal @brief The milliseconds of the loop when it started to wait for its client to read the end of its responses. */
	u64 tail_started;
	/** @internal @brief What its socket had in the last wait, and whether its client already acknowledged all of it. */
	int tail_queued;
	bool tail_received;

} Http2Connection;

/**
 * @internal
 * @brief The deadline to send of a stream starts: the turns of the other ones count from here, and so does its own
 * progress when it has its whole send timeout again.
 *
 * @param[in] connection the connection
 * @param[in,out] stream the stream
 * @param[in] whole it has its whole send timeout, and not what the waits before left of it
 */
CERVER_PRIVATE void http2_output_deadline_armed (
	const Http2Connection *connection, Http2Stream *stream, const bool whole
);

/** @internal @brief The most deadlines in a row that a stream gets while the other ones of its connection have the turns. */
#define HTTP2_OUTPUT_YIELDED_LIMIT				4

/** @internal @brief The ones that it gets in its whole response while a thread writes it: its client never keeps it longer. */
#define HTTP2_OUTPUT_YIELDED_THREAD_LIMIT		1

/**
 * @internal
 * @brief Decides what happens with a stream whose deadline to send ended. It gets another one only with
 * #HTTP2_OUTPUT_PROGRESS_BYTES of DATA in frames: its own ones since its whole send timeout started, also when a window
 * is closed now, because the one of a client that is slow is closed most of the time; or the ones of the other streams
 * of its connection since it was armed, with both windows open, while it waits for its turn, a few times in a row.
 *
 * @param[in] connection the connection
 * @param[in,out] stream the stream, that counts the deadlines that it got without a turn
 * @param[in] thread a thread can wait for the stream: its own bytes do not give it another deadline
 * @return what happens with the stream
 */
CERVER_PRIVATE Http2OutputExpired http2_output_deadline_expired (
	const Http2Connection *connection, Http2Stream *stream, const bool thread
);

/**
 * @internal
 * @brief Makes a connection one of HTTP/2 after the preface of its client (or once a negotiation chose it, with
 * no bytes): creates what it keeps, sends the settings of the cerver and handles the frames that came with the
 * preface.
 *
 * @param[in,out] carrier the connection, in the thread of its loop
 * @param[in] bytes the bytes after the preface; it can be NULL when the length is 0
 * @param[in] length their size
 * @retval 0 on success, HttpConnection::http2 is set
 * @retval 1 without memory: the connection has no HTTP/2
 */
CERVER_HIDDEN u8 http2_connection_start (struct HttpConnection *carrier, const char *bytes, const size_t length);

/**
 * @internal
 * @brief Handles the bytes that the client of a connection of HTTP/2 sent: its frames, in any pieces.
 *
 * @param[in,out] carrier the connection, in the thread of its loop
 * @param[in] bytes the bytes
 * @param[in] length their size
 */
CERVER_HIDDEN void http2_connection_received (struct HttpConnection *carrier, const char *bytes, const size_t length);

/**
 * @internal
 * @brief Whether a connection of HTTP/2 ended with an error of its client or of a send: its carrier closes.
 *
 * @param[in] connection the connection
 * @return true when it ended
 */
CERVER_HIDDEN bool http2_connection_is_failed (const Http2Connection *connection);

/**
 * @internal
 * @brief The deadline of the carrier of a connection of HTTP/2: the first one of the ones that it has.
 *
 * @param[in,out] connection the connection, that keeps when it is idle
 * @param[in] idle the milliseconds of the loop when a connection without streams is closed
 * @return the milliseconds of the loop of its deadline, 0 when it has none: its streams have their own
 */
CERVER_HIDDEN u64 http2_connection_deadline (Http2Connection *connection, const u64 idle);

/**
 * @internal
 * @brief The output of the carrier of a connection of HTTP/2 waits for its client: a deadline starts for the
 * bytes that wait now, when none runs. One that runs is not moved, so a client that takes nothing has the time
 * to send of one response, whatever its streams go on writing.
 *
 * @param[in,out] connection the connection
 * @param[in] queued the bytes that wait in the output of its carrier
 * @param[in] deadline the milliseconds of the loop when a deadline that starts now ends
 * @return true when one started
 */
CERVER_HIDDEN bool http2_connection_output_waits (
	Http2Connection *connection, const size_t queued, const u64 deadline
);

/** @internal @brief The deadline of the output that runs ends later: its client took enough of what its connection sent. */
CERVER_HIDDEN void http2_connection_output_extend (Http2Connection *connection, const u64 deadline);

/**
 * @internal
 * @brief The carrier of a connection of HTTP/2 sent bytes of its output: once it sent the ones that waited when
 * its deadline started, the deadline ends; what waits then gets its own when its connection is settled.
 *
 * @param[in,out] connection the connection
 * @param[in] bytes the bytes that were sent
 */
CERVER_HIDDEN void http2_connection_output_sent (Http2Connection *connection, const size_t bytes);

/**
 * @internal
 * @brief The carrier of a connection of HTTP/2 gave its output to its client: the answers to its frames that it
 * does not take from now on are counted.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_connection_answers_settled (Http2Connection *connection);

/**
 * @internal
 * @brief Whether the deadline of the output of the carrier of a connection of HTTP/2 ended: its client did not
 * take in time what waited for it.
 *
 * @param[in] connection the connection
 * @param[in] now the milliseconds of the clock of the loop
 * @return true when it ended: the output of its carrier fails
 */
CERVER_HIDDEN bool http2_connection_output_expired (const Http2Connection *connection, const u64 now);

/**
 * @internal
 * @brief Whether a stream of a connection of HTTP/2 waits for its client to open a window.
 *
 * @param[in] connection the connection
 * @return true when one has something to send without a window
 */
CERVER_HIDDEN bool http2_connection_output_blocked (const Http2Connection *connection);

/**
 * @internal
 * @brief Starts the wait of a connection that ends, whose output already left, for a client that is still reading its
 * last responses: a close before that can lose their end.
 *
 * @param[in,out] connection the connection
 * @param[in] sock_fd the socket of its carrier
 * @param[in] limit the most milliseconds of the whole wait
 * @return the milliseconds of the loop when http2_connection_tail_next () is called, 0 when its client has nothing to
 * read, when it is not reading or when the connection ended because of an error
 */
CERVER_HIDDEN u64 http2_connection_tail_start (Http2Connection *connection, const int sock_fd, const u64 limit);

/**
 * @internal
 * @brief A wait of http2_connection_tail_start () ended: it goes on while its client reads.
 *
 * @param[in,out] connection the connection
 * @param[in] sock_fd the socket of its carrier
 * @param[in] limit the most milliseconds of the whole wait, that can be shorter than before
 * @return the milliseconds of the loop when it is called again, 0 when the connection is not waited for anymore
 */
CERVER_HIDDEN u64 http2_connection_tail_next (Http2Connection *connection, const int sock_fd, const u64 limit);

/**
 * @internal
 * @brief Ends a connection of HTTP/2 without an error, in two steps: its client is told with a GOAWAY frame
 * that refuses no stream and a PING, and once it answers (or after #HTTP2_CONNECTION_GOAWAY_TIMEOUT) the GOAWAY
 * frame with its last stream leaves and no more are taken. Its streams end by themselves, and its carrier
 * closes after the last one. Calling it again changes nothing.
 *
 * @param[in,out] connection the connection
 * @param[in] now there is no time for the first step (its cerver rejects): only the last GOAWAY frame is sent
 */
CERVER_HIDDEN void http2_connection_shutdown (Http2Connection *connection, const bool now);

/**
 * @internal
 * @brief Calls a method with the request of each stream of a connection that did not end; the method can end
 * the stream that it gets.
 *
 * @param[in,out] connection the connection
 * @param[in] method the method
 */
CERVER_HIDDEN void http2_connection_streams_each (
	Http2Connection *connection, void (*method) (struct HttpConnection *stream)
);

/**
 * @internal
 * @brief Answers a stream with a head that only has a status and ends it, written by its loop and not by its
 * handler: the one of a deferred request that nobody completed.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream, that has sent no head
 * @param[in] status the status
 */
CERVER_HIDDEN void http2_output_status_send (Http2Connection *connection, Http2Stream *stream, const unsigned int status);

/**
 * @internal
 * @brief The deadline of the carrier of a connection of HTTP/2 ended: a client that did not acknowledge the
 * settings of the cerver in time has a SETTINGS_TIMEOUT, one that was idle is told that the connection ends.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_connection_expired (Http2Connection *connection);

/**
 * @internal
 * @brief Releases what a connection of HTTP/2 keeps.
 *
 * @param[in,out] connection the connection; it can be NULL
 */
CERVER_HIDDEN void http2_connection_delete (Http2Connection *connection);

/**
 * @internal
 * @brief Whether a connection of HTTP/2 still has streams whose memory did not go back: its carrier is not
 * released before them.
 *
 * @param[in] connection the connection
 * @return true with streams
 */
CERVER_HIDDEN bool http2_connection_has_streams (const Http2Connection *connection);

/**
 * @internal
 * @brief Whether a connection of HTTP/2 had streams and has none now: it only waits for the next one of its client.
 *
 * @param[in] connection the connection
 * @return true when it waits idle
 */
CERVER_HIDDEN bool http2_connection_is_idle (const Http2Connection *connection);

/**
 * @internal
 * @brief Whether an idle connection of HTTP/2 can be closed without losing the end of a response that its client reads.
 *
 * @param[in] connection the connection
 * @param[in] sock_fd its socket
 * @return true when it can be closed at once
 */
CERVER_HIDDEN bool http2_connection_gives_place (const Http2Connection *connection, const int sock_fd);

/**
 * @internal
 * @brief The requests that a connection of HTTP/2 took since it started, one for each stream that it opened: the
 * requests of a connection are counted with it, when it ends.
 *
 * @param[in] connection the connection
 * @return the requests
 */
CERVER_HIDDEN size_t http2_connection_requests (const Http2Connection *connection);

/**
 * @internal
 * @brief The carrier of a connection of HTTP/2 ended: nothing more is sent, the requests of its streams that
 * its loop has end, and the outputs of the ones that a thread handles fail.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_connection_carrier_ended (Http2Connection *connection);

/**
 * @internal
 * @brief Settles the streams of a connection at the end of an entry of its loop, until nothing is left to
 * settle: the ones that can send give frames to the carrier, the ones that sent everything go on, and the ones
 * that ended give their memory back.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_connection_settle (Http2Connection *connection);

/**
 * @internal
 * @brief Whether the frame that ends the response of a stream was given to its carrier, also when the memory of
 * the stream went back; false for one that was reset.
 *
 * @param[in] connection the connection
 * @param[in] stream_id the stream
 * @return true when its end was given
 */
CERVER_HIDDEN bool http2_connection_end_given (const Http2Connection *connection, const u32 stream_id);

/**
 * @internal
 * @brief A file ended before the length of a frame of a stream that its carrier was sending: the stream is reset,
 * because its response can not be completed, and the other ones go on.
 *
 * @param[in,out] connection the connection
 * @param[in] stream_id the stream of the frame
 * @param[in] dropped the bytes of DATA of its next frames that were taken from the output of its carrier
 */
CERVER_HIDDEN void http2_connection_file_short (Http2Connection *connection, const u32 stream_id, const size_t dropped);

/**
 * @internal
 * @brief Sends a frame of a connection through the output of its carrier, whole and after the ones that wait
 * there; a send that fails ends the connection.
 *
 * @param[in,out] connection the connection
 * @param[in] frame the header of the frame
 * @param[in] payload its payload, that can be in two parts; NULL parts have no bytes
 * @param[in] n_parts the parts of the payload
 */
CERVER_HIDDEN void http2_connection_frame_send (
	Http2Connection *connection, const Http2Frame *frame, const struct iovec *payload, const int n_parts
);

/**
 * @internal
 * @brief Sends bytes that are whole frames of a connection (a header block with its frames) through the output
 * of its carrier; a send that fails ends the connection.
 *
 * @param[in,out] connection the connection
 * @param[in] bytes the frames
 * @param[in] length their size
 */
CERVER_HIDDEN void http2_connection_bytes_send (Http2Connection *connection, const u8 *bytes, const size_t length);

/**
 * @internal
 * @brief Ends a connection with an error that is not of a frame of its client: it is told with a GOAWAY frame.
 *
 * @param[in,out] connection the connection
 * @param[in] error the error
 */
CERVER_HIDDEN void http2_connection_error (Http2Connection *connection, const Http2Error error);

/**
 * @internal
 * @brief Resets a stream because of its response, not of its client: its client is told with a RST_STREAM
 * frame, and nothing more of it is sent.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 * @param[in] error the error of the frame
 */
CERVER_HIDDEN void http2_stream_reset_send (Http2Connection *connection, Http2Stream *stream, const Http2Error error);

/**
 * @internal
 * @brief Cancels a stream whose response was not taken in its send timeout: it is not an error of the cerver.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_timeout_send (Http2Connection *connection, Http2Stream *stream);

/**
 * @internal
 * @brief Bytes of the body of the request of a stream left the buffers of its connection (its receive took
 * them): its client can send as many again, with a WINDOW_UPDATE frame once they are enough.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 * @param[in] bytes the bytes
 */
CERVER_HIDDEN void http2_stream_consumed (Http2Connection *connection, Http2Stream *stream, const size_t bytes);

/**
 * @internal
 * @brief Counts again the memory that the body of the request of a stream keeps, after its loop gave it bytes
 * or released it. The bodies of a connection have a limit together (Http2Settings::max_buffered_size): over it
 * only the oldest stream that still reads its body gets its window back, so its client can not make the cerver
 * keep the bodies of all its streams at once.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_buffered_refresh (Http2Connection *connection, Http2Stream *stream);

/** @internal @brief The milliseconds that a stream whose window is held back waits for it when its request has no deadline: the ones that a request has by default. */
#define HTTP2_BUFFERED_HOLD						CERVER_HTTP_DEFAULT_REQUEST_TIMEOUT_MILLISECONDS

/**
 * @internal
 * @brief Whether the window of a stream is held back: its client can not send its body, so it is not late.
 *
 * @param[in] stream the stream
 * @return true while it is
 */
CERVER_HIDDEN bool http2_stream_is_held (const Http2Stream *stream);

/**
 * @internal
 * @brief Something changed in what a connection keeps of the bodies of its streams, or in which of them reads:
 * the streams whose windows are held back are checked again when the connection is settled.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_connection_windows_resume (Http2Connection *connection);

/**
 * @internal
 * @brief The output of a stream has something to send: its connection moves it to its carrier when it is settled.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_output_ready (Http2Connection *connection, Http2Stream *stream);

/**
 * @internal
 * @brief Puts a stream between the ones that send, from wherever it waited; one that is already there keeps its turn.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_output_schedule (Http2Connection *connection, Http2Stream *stream);

/**
 * @internal
 * @brief Takes a stream from the only place where its output waits; nothing happens when it is in none.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_output_remove (Http2Connection *connection, Http2Stream *stream);

/**
 * @internal
 * @brief The transport of a WebSocket that is a stream of a connection of HTTP/2: CerverHttpWebSocket::tunnel is its
 * stream. It has no operation in a backend: what its connection reads and sends is told in the next turn of the WebSocket.
 *
 * @return the transport, never NULL
 */
CERVER_HIDDEN const struct CerverHttpWebSocketTransport *http2_tunnel_transport (void);

/**
 * @internal
 * @brief The bytes that the WebSocket of a stream sends and that are not in frames yet.
 *
 * @param[in] stream the stream, with its WebSocket
 * @param[out] available how many
 * @return the bytes, NULL without them
 */
CERVER_HIDDEN const char *http2_tunnel_bytes (const Http2Stream *stream, size_t *available);

/**
 * @internal
 * @brief Some of those bytes are in a frame of the connection. The WebSocket is told in its next turn when they all are.
 *
 * @param[in,out] stream the stream
 * @param[in] bytes how many
 */
CERVER_HIDDEN void http2_tunnel_taken (Http2Stream *stream, const size_t bytes);

/**
 * @internal
 * @brief Something came for the WebSocket of a stream: bytes, the end of its client or a reset. It sees it in its
 * next turn, never while its connection reads its frames; nothing is done before the WebSocket starts.
 *
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_tunnel_received (Http2Stream *stream);

/**
 * @internal
 * @brief The turn that the streams of a connection share for a place in a pool.
 *
 * @param[in,out] connection the connection
 * @param[in] lane the lane of the pool in its loop
 * @return the turn, NULL when each stream has its own
 */
CERVER_HIDDEN EventTurn *http2_connection_turn (Http2Connection *connection, const unsigned int lane);

/**
 * @internal
 * @brief The frame of a file left the output of the carrier: the streams that waited for its place go on when their
 * connection is settled.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_connection_file_left (Http2Connection *connection);

/**
 * @internal
 * @brief Decides the priority of a stream again: each member is the one that the application set, then the one that
 * its client asked for. The streams of a client that never sent a priority take turns.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_priority_apply (Http2Connection *connection, Http2Stream *stream);

/**
 * @internal
 * @brief The request of a stream has its endpoint: the priority that its responses have is used from now on.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 * @param[in] priority the priority of the endpoint
 */
CERVER_HIDDEN void http2_stream_priority_route (
	Http2Connection *connection, Http2Stream *stream, const Http2Priority *priority
);

/**
 * @internal
 * @brief Keeps the members that a value of the header of the priority of a response has.
 */
CERVER_HIDDEN void http2_priority_override (Http2PriorityOverride *override, const char *value, const size_t length);

/**
 * @internal
 * @brief Whether the response of a stream can end as a whole one: its head left, and all the bytes that it said.
 *
 * @param[in] stream the stream
 * @return false for a response that ends with a RST_STREAM frame
 */
CERVER_HIDDEN bool http2_stream_response_is_whole (const Http2Stream *stream);

/**
 * @internal
 * @brief The response of a stream ended and all of it was given to the carrier: the stream is ended as
 * http2_response_end () says, and a client that still sends its request is told to stop (RFC 9113 section 8.1.1).
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 */
CERVER_HIDDEN void http2_stream_response_ended (Http2Connection *connection, Http2Stream *stream);

/**
 * @internal
 * @brief The request of a stream left its loop: a client that did not see the end of its stream is told with
 * a RST_STREAM frame, and the memory of the stream goes back when its connection is settled.
 *
 * @param[in,out] connection the connection
 * @param[in,out] stream the stream
 * @param[in] failed its output failed: the cerver could not send its response
 */
CERVER_HIDDEN void http2_stream_left (Http2Connection *connection, Http2Stream *stream, const bool failed);

/**
 * @internal
 * @brief Moves what the streams of a connection can send to the output of its carrier, as frames: one frame
 * of each stream in its turn, while the carrier takes more.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http2_output_run (Http2Connection *connection);

/** @internal @brief What a stream whose response ended still has to send to its client. */
typedef enum Http2ResponseEnd {

	/** @internal @brief Nothing: the end of the stream already left. */
	HTTP2_RESPONSE_END_NONE				= 0,

	/** @internal @brief An empty DATA frame with END_STREAM: the response is whole and nothing ended its stream. */
	HTTP2_RESPONSE_END_DATA				= 1,

	/** @internal @brief A RST_STREAM frame with INTERNAL_ERROR: the response has no head, or less bytes than its head said. */
	HTTP2_RESPONSE_END_RESET			= 2

} Http2ResponseEnd;

/**
 * @internal
 * @brief Whether the head of a response ends its stream, because no body can follow it: the response to a HEAD,
 * a 204, a 304, a Content-Length of 0, or a response without a body that is not sent in parts. An interim
 * response (1xx) never ends its stream.
 *
 * @param[in] head_request the request is a HEAD
 * @param[in] status the status of the response
 * @param[in] length what its head says of the length of its body
 * @param[in] body_size the bytes of the body that are sent with the head
 * @param[in] more the response goes on after this send: only its head is sent, or it is a stream
 * @return true when its HEADERS frame has END_STREAM
 */
CERVER_PRIVATE bool http2_response_head_ends (
	const bool head_request, const unsigned int status,
	const Http2ResponseLength *length, const size_t body_size, const bool more
);

/**
 * @internal
 * @brief Counts bytes of the body of a response against the length that its head said.
 *
 * @param[in,out] length the length of the response
 * @param[in] bytes the bytes that are going to be sent
 * @retval 0 they fit, and were counted
 * @retval 1 they are more than what is left: nothing was counted and nothing of them is sent
 */
CERVER_PRIVATE u8 http2_response_length_take (Http2ResponseLength *length, const size_t bytes);

/**
 * @internal
 * @brief Decides what a stream whose response ended has to send.
 *
 * @param[in] stream the stream
 * @param[in] length the length of its response
 * @return what it sends
 */
CERVER_PRIVATE Http2ResponseEnd http2_response_end (const Http2Stream *stream, const Http2ResponseLength *length);

/**
 * @internal
 * @brief Reads the head of a response that is only known as the bytes of HTTP/1.1 (a header that was set as
 * bytes, the 304 of a file): its status and each of its headers, added to a list in their order.
 *
 * @param[in] head the bytes of the head: its status line and its header lines, with or without its empty line
 * @param[in] size their size
 * @param[out] status the status of its first line
 * @param[in,out] headers the list that gets the headers
 * @retval 0 on success
 * @retval 1 the bytes are not a head, or the list did not take one of its headers
 */
CERVER_PRIVATE u8 http2_response_text_fields (
	const char *head, const size_t size, unsigned int *status, HttpHeaders *headers
);

#ifdef __cplusplus
}
#endif

#endif
