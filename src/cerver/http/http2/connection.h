/**
 * @file http/http2/connection.h
 * @internal
 * @brief A connection of HTTP/2 and its streams, for the files that run it: what its frames do (connection.c, that
 * also has the model of a thread for each connection) and its event loop (loop.c).
 *
 * This header is not installed.
 */

#ifndef _CERVER_HTTP_HTTP2_CONNECTION_H_
#define _CERVER_HTTP_HTTP2_CONNECTION_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/events/internal.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/queue.h"
#include "cerver/http/http2/request.h"
#include "cerver/http/http2/scheduler.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/websockets/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

// the pool of a request has no place for it
#define HTTP2_STATUS_UNAVAILABLE				503

// the streams that the connection reset whose late frames are ignored, at least: a connection remembers as many
// as the streams that it takes at once, because each one of them can be answered before its request ended
#define HTTP2_CONNECTION_RESET_MEMORY			(1 << 5)

// the streams that were closed that the connection remembers, to tell them from the ones that were never opened
#define HTTP2_CONNECTION_CLOSED_MEMORY			(1 << 6)

// the frames of a response that leave in one send, each one with its header and its payload
#define HTTP2_OUTPUT_FRAMES						(1 << 3)
#define HTTP2_OUTPUT_PARTS						(HTTP2_OUTPUT_FRAMES * 2)

// the milliseconds of a send of a connection whose cerver has no send timeout
#define HTTP2_CONNECTION_SEND_MILLISECONDS		(CERVER_DEFAULT_SEND_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND)

// how long the connection reads what its client sent after its last frame, and the bytes that it discards at once
#define HTTP2_CONNECTION_LINGER_MILLISECONDS	(1 << 7)

// a client that still had a part of a response to read when the writes ended has more time, while it goes on: this one
// after what it received last, to read it and to close its side, and at most all of these in an event loop
#define HTTP2_CONNECTION_TAIL_MILLISECONDS		(1 << 12)
#define HTTP2_CONNECTION_TAIL_LIMIT				(1 << 18)

// what a client can send in each one of those times, before its connection ends: much more than what it can have on its
// way, because the window of the connection is always the one of the protocol
#define HTTP2_CONNECTION_LINGER_RECEIVE			(1 << 20)

#define HTTP2_MILLISECONDS_PER_SECOND			1000.0

typedef struct Http2Connection Http2Connection;

typedef struct Http2Actions Http2Actions;

// where a connection of an event loop is
typedef enum Http2LoopState {

	// it reads and writes, also after the GOAWAY of a normal end
	HTTP2_LOOP_STATE_OPEN		= 0,
	// it takes nothing more: what it has to say is written, and then what its client still sends is discarded
	HTTP2_LOOP_STATE_LINGER		= 1,
	// its socket was shut down, it waits for the threads that use it
	HTTP2_LOOP_STATE_ENDED		= 2

} Http2LoopState;

// the frames of a response that wait to leave in one send, while the socket is locked for them
typedef struct Http2Output {

	Http2Connection *connection;

	// the write mutex of the socket is held
	bool locked;

	u8 headers[HTTP2_OUTPUT_FRAMES][HTTP2_FRAME_HEADER_SIZE];
	unsigned int n_frames;

	struct iovec parts[HTTP2_OUTPUT_PARTS];
	int n_parts;

	// the header of the last frame of the stream that waits: the one that can still carry the end of the stream
	u8 *last;

	const struct timespec *deadline;

	// the errno of the send that failed
	int error;

} Http2Output;

// the PRIORITY_UPDATE frames of streams that are not open yet that the connection remembers
#define HTTP2_CONNECTION_UPDATES_MEMORY			(1 << 5)

// what the application says of the priority of a response: it is over what its client asked for
typedef struct Http2PriorityOverride {

	Http2Priority priority;

	// the members that the application set
	bool urgency;
	bool incremental;

} Http2PriorityOverride;

// a PRIORITY_UPDATE of a stream that is not open yet
typedef struct Http2PriorityUpdate {

	u32 stream_id;
	Http2Priority priority;

} Http2PriorityUpdate;

struct Http2Stream {

	Http2Connection *connection;

	u32 id;

	// the fields of a stream that the mutex of its connection protects
	Http2StreamState state;
	i64 send_window;
	i64 receive_window;
	u32 receive_pending;
	unsigned int references;
	bool in_table;
	bool counted;
	bool dispatched;

	// its request waits for its turn in the pool, or it is there
	struct Http2Stream *pending_next;
	bool running;

	// its place between the streams that send, and where its priority comes from
	Http2ScheduleEntry schedule;
	u32 turn_sent;
	Http2Priority client_priority;
	Http2PriorityOverride priority_override;

	// its client reset it or its connection ended, read with __atomic
	bool cancelled;

	// when its request started, for its timeout
	double started;

	// the request of the stream: its receive is filled by the thread of the connection until the request is
	// dispatched, and from then on it belongs to the thread that handles it, that deletes it
	HttpReceive *receive;
	Http2Request request;

	// what rejects the request, found by the thread of the connection and answered by the one that handles it
	HttpReceiveVerdict verdict;

	// the bytes that the body of the request can have, and the ones of the frames of the request so far
	size_t max_body_size;
	u64 received;

	// the body of a request with parts, as it arrived: the thread that handles the request parses it
	Http2RequestBuffer parts;
	bool has_parts;

	// the data of the stream is not kept anymore: its request was answered or it has no handler to read it
	bool discards;

	// the bytes of its body that the connection keeps, and the window that has to be given back to its client
	size_t kept;
	u32 window_due;

	// the handler of the request reads its body by pieces: the request is dispatched with its head, and the
	// thread of the connection leaves the data of the stream here for it; the mutex of the connection protects
	// it. The bytes that wait were not given back to the window of the stream, so its client sends no more than
	// that window while the handler does not read
	bool streaming;
	Http2RequestBuffer body;
	size_t body_offset;
	size_t buffered;
	u64 body_total;
	bool body_ended;
	int body_error;

	// the request is authenticated with its head, before its body: what arrives of it waits in body, and its client
	// gets no more window, until the thread that authenticates the request gives it to its receive. Then the request
	// waits for the rest without a thread; the mutex of the connection protects them
	bool authorizing;
	bool authorizing_ended;
	bool authorized;

	// the trailers of the request, with their own memory: the thread of the connection saves them here, never in
	// a request that a handler can be using, and the thread that handles the request gives them to it
	HttpHeaders trailers;
	bool has_trailers;

	// the response of the stream, used only by the thread that handles its request:
	// the frames that wait to leave, its final head, the length that the head said and what left of its body
	Http2Output batch;
	Http2Output *output;
	bool head_sent;
	bool ended;
	bool failed;
	bool response_has_length;
	u64 response_length;
	u64 response_sent;

	// with an event loop, what left the queue of the stream in frames: its thread adds to what was sent only
	// when a whole write is in the queue. With the mutex of the connection
	u64 response_framed;

	// where its last bytes are between the ones of the other streams of its connection
	HttpPressurePlaces places;

	// the request was the extended CONNECT of a WebSocket (RFC 8441): the data of the stream are its frames
	bool tunnel;

	// serializes the data that the WebSocket of the stream parses; taken before the mutex of the connection
	pthread_mutex_t tunnel_mutex;

	// the WebSocket once it started, with a reference of the stream, and the next one of the connection;
	// the mutex of the connection protects them, and only the thread of the connection ends the WebSocket
	HttpWebSocket *web_socket;
	struct Http2Stream *tunnel_next;

	// the data that arrived before the WebSocket started, and the client ended its side then
	u8 *tunnel_bytes;
	size_t tunnel_size;
	bool tunnel_ended;

	// the WebSocket ended in the thread of the request: the thread of the connection ends it; read with __atomic
	bool tunnel_finished;

	// its request was not given to a thread
	bool waiting;

	// the rest is of a connection of an event loop, protected by its mutex

	// the bytes of the response that wait for a window, the trailers and the end that follow them
	Http2Bytes queued;
	HttpHeaders *queued_trailers;
	bool queued_end;

	// the last frame of the response was written in the queue of the connection, and the handler ended
	bool answered;
	bool handled;

	// no thread has its job anymore
	bool job_ended;

	// it is one of the streams that only have their end to send
	bool sending;
	struct Http2Stream *sending_next;

	// of the thread that handles the request: the deadline of its send and the errno that stopped it
	const struct timespec *send_until;
	int send_error;

	// something of its response was queued since its sends began
	bool send_queued;

	// when its request was ready, for the time that it waits for a thread
	double ready_at;
	u64 parked_since;
	unsigned int lane;
	struct HttpPool *pool;
	EventWaiter waiter;

	// when the response has to be out once its handler ended, and what the connection had sent when it was set
	double send_deadline;
	u64 send_framed;

	// when that time was set, what had left the stream then, and the first time that it was set for the response
	double send_since;
	u64 send_left;
	double send_first;
	// what its client had confirmed of the connection, if it is known, and when: its loop asks for it after it wrote,
	// only when the response is still there, and until then the response is one of the uncounted ones of the connection
	u64 send_acked;
	double send_acked_since;
	bool send_known;
	bool send_uncounted;
	// its handler gave it by pieces, so the most time of all its sends does not end what is left of it
	bool send_pieces;

	// the WebSocket of the stream, that its loop has: what its client sent and it did not read, a write that waits
	// for a place in the queue, and an abort of the WebSocket that resets the stream
	Http2Bytes tunnel_input;
	bool tunnel_blocked;
	bool tunnel_aborted;

	// it is answered with live events
	bool events;
	// they wait for a place in the queue, or for the window of the stream
	bool events_blocked;

	// the deferral of its response, the next one of the connection that waits, and its notice was asked for
	HttpDeferred deferred;
	struct Http2Stream *deferred_next;
	bool deferred_told;
	// its handler runs and the loop has the time of its endpoint: the rest of the deferral is of the thread of the handler
	bool guarding;

	// without an event loop, nobody completed its request in time: it keeps its place until its thread ends
	bool deferred_abandoned;

};

// how a connection without errors ends (RFC 9113 section 6.8)
typedef enum Http2Drain {

	HTTP2_DRAIN_NONE			= 0,

	// its client was told that the connection ends, and the streams that it opened before it knew are taken
	HTTP2_DRAIN_ANNOUNCED		= 1,

	// its client knows its last stream, and no more are taken
	HTTP2_DRAIN_LAST			= 2

} Http2Drain;

// a thread that waits for the turn of a stream, in the memory of its own stack
typedef struct Http2TurnWait {

	const Http2Stream *stream;
	struct Http2TurnWait *next;
	pthread_cond_t condition;

} Http2TurnWait;

struct Http2Connection {

	CerverReceive *cr;
	Cerver *cerver;
	HttpCerver *http_cerver;
	Http2Server *server;
	Socket *socket;

	Http2Settings settings;

	// protects the streams, the windows and the state of the connection; a thread that holds the write mutex
	// of the socket can take it, never the other way around
	pthread_mutex_t mutex;
	pthread_cond_t condition;

	// the threads that wait to send the data of a stream, each one in its own condition
	Http2TurnWait *turn_waits;

	Http2FrameParser parser;
	Http2HpackDecoder *decoder;

	// used with the write mutex of the socket, or with the mutex of the connection in an event loop: the blocks leave
	// in the order in which they are encoded
	Http2HpackEncoder *encoder;

	size_t preface_read;

	// what its client said in its settings
	u32 peer_max_frame_size;
	u32 peer_initial_window_size;
	bool settings_received;
	bool settings_acknowledged;
	double settings_deadline;

	i64 send_window;
	i64 receive_window;
	u32 receive_pending;

	// the bytes of DATA that it sent and that its client did not say that it read, by an update of the window or by the
	// answer to the PING of the drain, and the ones of them that were sent before that PING
	u64 unread;
	u64 unread_pinged;

	Http2Stream **streams;
	unsigned int n_counted;
	unsigned int n_jobs;
	u32 last_stream_id;

	// the streams whose handlers deferred their responses, of a connection of an event loop: one that its client reset
	// is not in the table anymore
	Http2Stream *deferred;

	// the one of the last GOAWAY that was sent, that never grows
	u32 goaway_stream_id;

	// a stream has live events that wait
	bool events_blocked;

	// the streams that have a WebSocket (RFC 8441)
	Http2Stream *tunnels;

	// the streams that have data and a window, and the one whose frame is being written in the socket by its thread
	Http2Scheduler scheduler;
	const Http2Stream *turn;

	// how the WebSockets take turns with the responses that wait for the window of the connection, only with the
	// threads, where they are not in the scheduler: a WebSocket sent the last frame, one found the window closed,
	// and the window that just opened is first of the WebSockets
	bool tunnel_served;
	bool tunnel_waits;
	bool tunnel_first;

	// its client sent a priority: the streams of one that never does take turns
	bool prioritized;

	Http2PriorityUpdate updates[HTTP2_CONNECTION_UPDATES_MEMORY];
	unsigned int update_next;

	// the requests that wait for a thread of the pool, by their urgency, and the ones that are there
	Http2Stream *pending_first;
	Http2Stream *pending_last;
	unsigned int n_running;
	unsigned int max_running;

	u32 *reset_streams;
	unsigned int reset_size;
	unsigned int reset_next;

	// the last streams that were closed
	u32 closed_streams[HTTP2_CONNECTION_CLOSED_MEMORY];
	unsigned int closed_next;

	// the header block that is being received
	u8 *block;
	size_t block_size;
	size_t block_used;
	u32 block_stream;
	bool block_expected;

	// the bytes of the bodies that it keeps, the ones of them of the requests that are complete, the windows that
	// wait because of their limit, and the ones that have to be given back
	size_t kept;
	size_t kept_complete;
	bool windows_held;
	bool windows_due;

	// when the header block that is expected has to be complete, 0 without a limit
	double block_deadline;

	bool block_end_stream;
	bool block_invalid;

	// no more streams are taken, and the connection ends with the ones that it has
	bool closing;

	// the GOAWAY that its client has, when the last one leaves without the answer of the client, and that answer
	Http2Drain drain;
	double drain_deadline;
	bool drain_acknowledged;

	// the cerver that stops waits for the connection, and the requests that are on their way to the pool
	bool busy;
	unsigned int n_submitting;

	// the connection is over: its streams are cancelled; read with __atomic
	bool ended;

	// a send failed: the frames of the socket can not be trusted anymore; read with __atomic
	bool broken;

	// the encoder of the responses failed; read with __atomic
	bool encoder_failed;

	Http2Error error;

	// the frames of an attack, counted in a window
	double abuse_started;
	unsigned int n_resets;
	unsigned int n_control_frames;

	// the WINDOW_UPDATE frames that its client can still send, and the bytes of DATA that did not count for one yet
	unsigned int updates_left;
	u32 updates_bytes;

	double last_activity;

	// the end of the connection, since its writes ended: its client had something to receive, what it had left the last
	// time that it was looked at, the last wait after it has everything, and what it sent in the wait
	double linger_started;
	bool tail;
	int tail_queued;
	bool tail_received;
	size_t linger_received;

	// the bytes that its client had not acknowledged when its idle time ended, 0 before that
	int idle_queued;

	// the requests that its streams handled
	unsigned int n_requests;

	// how the responses of its streams reach its socket
	const Http2Transport *transport;

	// the receives of the streams that no thread handled, deleted by the thread of the connection without its mutex
	HttpReceive *detached;

	// the requests of the streams of the table that no thread has
	unsigned int n_waiting;

	// a window of its client changed since its loop looked at it
	bool windows_changed;

	// the rest is of a connection of an event loop, NULL for the one of a thread
	EventLoop *loop;

	// its receive is the one of the connection of HTTP/1.1 that it was, with a reference of its own to the socket
	CerverReceive receive;

	Http2LoopState loop_state;
	EventSource source;
	EventTimer timer;

	// what other threads asked the loop for, with __atomic; the first one gives the task to the loop
	unsigned int requests;
	EventTask task;

	// protected by the mutex: what waits to be written, the bytes of the streams of each urgency, the streams that only
	// have their end to send, the bytes of data that were framed, and the threads that wait for a place in the queue
	Http2Queue queue;
	size_t queued[HTTP2_PRIORITY_URGENCIES];
	Http2Stream *sending_first;
	Http2Stream *sending_last;
	u64 framed;
	unsigned int n_senders;

	// the responses whose handler ended and whose loop did not ask yet what their client confirmed
	unsigned int n_uncounted;

	// when their count starts, if no write that starts it came before; 0 when none of them waits for the next write
	double count_deadline;

	// a write of a WebSocket waits for a place in the queue
	bool tunnels_blocked;

	// the requests that the threads of each pool have, a part of them at most
	unsigned int lanes_running[EVENT_LOOP_LANES_SIZE];

	// the soonest of the times of the connection, 0 without one; protected by the mutex
	double next_deadline;

	// the timer of the loop has that deadline
	bool timer_set;

	// the bytes that left the streams and that the socket did not take in the last write of the loop, or all the ones
	// of the output since it was filled: never less than what waits above the socket
	size_t output_kept;

	// what left all the streams, of the bodies of their responses: with atomic operations, a thread that writes its
	// stream has not the mutex. And how many of them had their time taken, and until when they pay for the silence of
	// their client from the moment that each one left
	u64 responses_left;
	u64 responses_timed;
	u64 responses_paid;

	// what its client took of them that already paid for its silence, until when it did, and when it was looked at
	// last: with the mutex of the relief
	u64 pressure_taken;
	u64 pressure_paid;
	u64 pressure_looked;

	// only of the loop: when the output has to be written, and the end of the linger
	double output_deadline;
	double linger_deadline;

	// only of the loop: when the count of that deadline started, 0 if what its client confirmed is not known; what
	// its client had confirmed of the connection then; and the last time that data of a response went to the output
	double output_since;
	u64 output_acked;
	double output_data;

	// it is in the list of its loop of the ones that wait for their client to receive the end, with the links of idle
	bool lingers;

	bool writes_ended;
	bool writes_more;

	// it counts as a pending one of its loop, and as an idle one
	bool pending;
	bool idle;
	double idle_since;

	struct Http2Connection *loop_previous;
	struct Http2Connection *loop_next;
	struct Http2Connection *idle_previous;
	struct Http2Connection *idle_next;

};

// what the thread of the connection does after a frame, without the mutex of the connection
struct Http2Actions {

	// an error of the connection
	Http2Error error;

	bool reset;
	u32 reset_stream;
	Http2Error reset_error;

	// a response that the connection sends by itself
	unsigned int respond_status;
	u32 respond_stream;

	u32 connection_increment;

	// some streams have a window to give back
	bool windows;

	Http2Stream *dispatch;

	bool acknowledge_settings;
	u32 peer_table_size;
	bool peer_table_size_set;

	// the last and the largest initial windows of a SETTINGS frame
	u32 peer_window;
	u32 peer_window_largest;
	bool peer_window_set;

	const u8 *ping;

	// the data of a stream that goes to its WebSocket, with a reference of the stream, and its client ended it
	Http2Stream *tunnel;
	const u8 *tunnel_data;
	size_t tunnel_length;
	bool tunnel_end;

	// a window grew: the WebSockets write what waits in their queues
	bool window_grew;

};

CERVER_HIDDEN double http2_time (void);

CERVER_HIDDEN bool http2_connection_is_ended (const Http2Connection *connection);

CERVER_HIDDEN bool http2_connection_is_broken (const Http2Connection *connection);

// waits for the condition of the connection a part of the time that is left, so that a cerver whose time to end
// is over is seen: nothing signals the condition for it
// called with the mutex of the connection; returns the errno of what ended the wait, 0 to look again at what
// was waited for
CERVER_HIDDEN int http2_connection_wait_part (
	Http2Connection *connection, pthread_cond_t *condition, const struct timespec *deadline
);

CERVER_HIDDEN void http2_connection_encoder_failed (Http2Connection *connection);

CERVER_HIDDEN void http2_stream_release (Http2Stream *stream);

CERVER_HIDDEN void http2_connection_remember_reset (Http2Connection *connection, const u32 id);

CERVER_HIDDEN void http2_stream_cancel (Http2Connection *connection, Http2Stream *stream);

CERVER_HIDDEN void http2_connection_pending_push (Http2Connection *connection, Http2Stream *stream);

// returns true when the stream was waiting
CERVER_HIDDEN bool http2_connection_pending_remove (Http2Connection *connection, Http2Stream *stream);

CERVER_HIDDEN void http2_connection_pending_return (Http2Connection *connection, Http2Stream *stream);

CERVER_HIDDEN Http2Stream *http2_connection_pending_pop (Http2Connection *connection);

CERVER_HIDDEN bool http2_connection_is_authorizing (const Http2Connection *connection);

CERVER_HIDDEN void http2_stream_stopped (Http2Stream *stream);

CERVER_HIDDEN void http2_connection_delete (Http2Connection *connection);

CERVER_HIDDEN void http2_connection_received (Http2Connection *connection, const char *bytes, const size_t length);

CERVER_HIDDEN void http2_stream_consumed (Http2Stream *stream, const size_t bytes);

CERVER_HIDDEN u32 http2_connection_window_next (Http2Connection *connection, u32 *stream_id);

CERVER_HIDDEN bool http2_connection_block_expired (const Http2Connection *connection, const double now);

CERVER_HIDDEN u32 http2_connection_expired_stream (Http2Connection *connection, const double now);

CERVER_HIDDEN bool http2_connection_is_idle (const Http2Connection *connection);

// a connection is idle since its last request ended, or since its client sent something after it
CERVER_HIDDEN double http2_connection_idle_start (const Http2Connection *connection);

// the idle time ended, with the mutex of the connection or in its loop: returns true, and the time starts again, while
// its client still receives what the socket has of its last responses
CERVER_HIDDEN bool http2_connection_idle_receives (Http2Connection *connection, const double now);

// the wait after the last frame of a connection: it starts before its writes end, whose FIN is not a part of a response
// returns the time when the wait ends, if the client does not close its side before
CERVER_HIDDEN double http2_connection_linger_start (Http2Connection *connection);

// that time came: returns the next one while the client goes on with what it had to receive, 0 when the wait is over
CERVER_HIDDEN double http2_connection_linger_next (Http2Connection *connection);

// counts what the client sent in the wait, returns false when it is too much
CERVER_HIDDEN bool http2_connection_linger_takes (Http2Connection *connection, const size_t received);

// the small responses do not wait for the client to acknowledge the ones before them
CERVER_HIDDEN void http2_connection_send_now (const Http2Connection *connection);

CERVER_HIDDEN void http2_connection_count_error (Http2Connection *connection);

CERVER_HIDDEN u32 http2_connection_send_timeout (const Http2Connection *connection);

CERVER_HIDDEN Http2Connection *http2_connection_create (CerverReceive *cr);

CERVER_HIDDEN void http2_connection_remove (
	Http2Connection *connection, Http2Stream *stream, const bool finished
);

CERVER_HIDDEN void http2_stream_given (Http2Stream *stream);

CERVER_HIDDEN void http2_stream_uncount (Http2Stream *stream);

// what a thread did with the request of a stream
typedef enum Http2Handled {

	// it ended
	HTTP2_HANDLED_ENDED		= 0,
	// it was only authenticated and waits for its body: its job ended, it can already be with another thread, and the
	// stream must not be used
	HTTP2_HANDLED_WAITS		= 1,
	// its response was deferred: who completes it ends it, with http2_stream_handle_end ()
	HTTP2_HANDLED_DEFERRED	= 2

} Http2Handled;

CERVER_HIDDEN Http2Handled http2_stream_handle (Http2Stream *stream);

CERVER_HIDDEN void http2_stream_handle_end (Http2Stream *stream);

CERVER_HIDDEN void http2_stream_failed (Http2Stream *stream);

// the status codes below it are the ones of interim responses (RFC 9110 section 15.2), the final response follows
#define HTTP2_STATUS_FINAL_MIN					200

// the statuses that the head of a response can carry: three digits
#define HTTP2_STATUS_MIN						100
#define HTTP2_STATUS_MAX						999

static inline bool http2_response_status_is_valid (const unsigned int status) {

	return (status >= HTTP2_STATUS_MIN) && (status <= HTTP2_STATUS_MAX);

}

// the length that the head of a response says, for the end of its stream
CERVER_HIDDEN void http2_stream_response_length (Http2Stream *stream, const HttpHeaders *fields);

// a frame of DATA was sent: its client can give back its window
// called with the mutex of the connection
CERVER_HIDDEN void http2_connection_updates_sent (Http2Connection *connection, const u32 length);

// deletes the receives that were detached; called without the mutex of the connection
CERVER_HIDDEN void http2_connection_detached_delete (Http2Connection *connection);

// sends one frame of the connection by itself
// returns 0 on success, 1 on error
CERVER_HIDDEN u8 http2_connection_send (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
);

CERVER_HIDDEN u8 http2_connection_send_word (
	Http2Connection *connection, const u8 type, const u32 stream_id, const u32 value
);

// the GOAWAY after which no stream is taken
CERVER_HIDDEN void http2_connection_send_last_goaway (Http2Connection *connection, const Http2Error error);

// a connection that ends takes the streams that its client opened before it knew: until it answers the PING, or
// until the time of the settings
CERVER_HIDDEN void http2_connection_drain (Http2Connection *connection, const double now);

CERVER_HIDDEN u8 http2_connection_send_settings (Http2Connection *connection);

// the bytes that a stream of a loop has in the queue have another urgency: the ones that wait for a place look again
// called with the mutex of the connection
CERVER_HIDDEN void http2_loop_stream_urgency (Http2Stream *stream, const u8 previous);

// the pool of the request is full and nothing waits for a place in it: the request is answered with its head, like one
// of HTTP/1.1, and its body is not taken. It counts the request
// called with the mutex of the connection
CERVER_HIDDEN bool http2_loop_refuse_head (Http2Stream *stream);

// a stream of a connection of a loop leaves the table: nothing of it waits in the queues of the connection anymore
// called with the mutex of the connection
CERVER_HIDDEN void http2_loop_stream_left (Http2Connection *connection, Http2Stream *stream);

// the stream is answered with live events, that never end: it takes turns with the other ones of its urgency
CERVER_HIDDEN void http2_stream_events_start (Http2Stream *stream);

// the data of a stream is not kept anymore: its window goes back to its client, when the limit of the connection lets it
// called with the mutex of the connection
CERVER_HIDDEN void http2_stream_window_received (Http2Stream *stream, const u32 length);

// the data of the stream of a WebSocket of a loop wait until the WebSocket reads them, its window bounds them
// called with the mutex of the connection; returns 0 on success, 1 without memory
CERVER_HIDDEN u8 http2_loop_tunnel_data (Http2Stream *stream, const u8 *data, const size_t length, const bool end);

// the 101 of the WebSocket of a stream was sent: the loop of its connection adopts it
// called by the thread that handles the request; returns true when the stream goes on after its request
CERVER_HIDDEN bool http2_loop_tunnel_start (Http2Stream *stream, HttpReceive *http_receive);

// a stream has no file descriptor, and none of its bytes wait in a transport
CERVER_HIDDEN int http2_tunnel_fd (const HttpWebSocket *web_socket);

CERVER_HIDDEN size_t http2_tunnel_waiting (const HttpWebSocket *web_socket);

CERVER_HIDDEN ssize_t http2_tunnel_flush (HttpWebSocket *web_socket);

#ifdef __cplusplus
}
#endif

#endif
