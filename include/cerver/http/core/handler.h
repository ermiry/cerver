/**
 * @file cerver/http/core/handler.h
 * @brief The HttpReceive: the state of an HTTP connection and of the request that it is receiving.
 */

#ifndef _CERVER_HTTP_CORE_HANDLER_H_
#define _CERVER_HTTP_CORE_HANDLER_H_

#include "cerver/config.h"

#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_receive Receive
 * @ingroup http_core
 * @brief How a request is received and what a handler can ask about it.
 * @{
 */

/**
 * @brief The X-macro table of the status of a receive: the number, the name and the string of each one.
 */
#define HTTP_RECEIVE_STATUS_MAP(XX)			\
	XX(0,  NONE,			Undefined)		\
	XX(1,  HEADERS,			Headers)		\
	XX(2,  BODY,			Body)			\
	XX(3,  COMPLETED,		Completed)		\
	XX(4,  INCOMPLETED,		Incompleted)	\
	XX(5,  UNHANDLED,		Unhandled)		\
	XX(6,  TIMEOUT,			Timeout)		\
	XX(7,  CLOSED,			Closed)			\
	XX(8,  PARSER_ERROR,	Parser Error)	\
	XX(9,  LIMIT,			Limit)			\
	XX(10, REJECTED,		Rejected)		\
	XX(11, UPLOAD_ERROR,	Upload Error)	\
	XX(12, RESPONSE_FAILED,	Response Failed)

/**
 * @brief The status of a receive, one `HTTP_RECEIVE_STATUS_<name>` for each row of #HTTP_RECEIVE_STATUS_MAP.
 */
typedef enum HttpReceiveStatus {

	#define XX(num, name, string) HTTP_RECEIVE_STATUS_##name = num,
	HTTP_RECEIVE_STATUS_MAP(XX)
	#undef XX

} HttpReceiveStatus;

/**
 * @brief Returns the string of the status of a receive.
 *
 * @param[in] status the status
 * @return the string of its row in #HTTP_RECEIVE_STATUS_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 2.1b-21 (it was http_receive_status_str ())
 */
CERVER_PUBLIC const char *http_receive_status_to_string (
	const HttpReceiveStatus status
);

/**
 * @brief What a request found: a static file or a route.
 */
typedef enum HttpReceiveType {

	/** @brief Nothing was found yet. */
	HTTP_RECEIVE_TYPE_NONE		= 0,
	/** @brief A file of a static path. */
	HTTP_RECEIVE_TYPE_FILE		= 1,
	/** @brief A route. */
	HTTP_RECEIVE_TYPE_ROUTE		= 2

} HttpReceiveType;

/**
 * @brief How a request that matched a path of the routes tree is answered.
 */
typedef enum HttpReceiveDispatch {

	/** @brief It was not dispatched yet. */
	HTTP_RECEIVE_DISPATCH_NONE					= 0,
	/** @brief The handler of its endpoint. */
	HTTP_RECEIVE_DISPATCH_ENDPOINT				= 1,
	/** @brief The automatic answer of an OPTIONS request. */
	HTTP_RECEIVE_DISPATCH_OPTIONS				= 2,
	/** @brief The path has no handler for its method: 405. */
	HTTP_RECEIVE_DISPATCH_METHOD_NOT_ALLOWED	= 3,
	/** @brief The catch all handler. */
	HTTP_RECEIVE_DISPATCH_CATCH_ALL				= 4,
	/** @brief A redirect of its trailing slash. */
	HTTP_RECEIVE_DISPATCH_REDIRECT				= 5,
	/**
	 * @brief The health route of the cerver (http_cerver_set_health_route ()).
	 *
	 * @since 2.1b-17
	 */
	HTTP_RECEIVE_DISPATCH_HEALTH				= 6,
	/**
	 * @brief The ready route of the cerver (http_cerver_set_ready_route ()).
	 *
	 * @since 2.1b-17
	 */
	HTTP_RECEIVE_DISPATCH_READY					= 7,

	/** @brief The 404 of a route that is only served in other listeners. */
	HTTP_RECEIVE_DISPATCH_NOT_FOUND				= 8,

	/** @brief The number of dispatches, the first value that is not valid. */
	HTTP_RECEIVE_DISPATCH_MAX					= 9

} HttpReceiveDispatch;

/**
 * @brief What the owner of a receive lends to it: the arena where the data of each request lives and the buffers
 * of the tokens that the parser gives in pieces.
 *
 * They are used by one request at a time and they are never released by the receive.
 */
struct _HttpReceiveResources {

	/** @brief The arena of the data of each request. */
	struct Arena *arena;

	/** @brief The buffer of the pieces of the url. */
	String *url_buffer;
	/** @brief The buffer of the pieces of the name of a header. */
	String *field_buffer;
	/** @brief The buffer of the pieces of the value of a header. */
	String *value_buffer;

};

/** @brief What the owner of a receive lends to it, see struct _HttpReceiveResources. */
typedef struct _HttpReceiveResources HttpReceiveResources;

/**
 * @brief The recv () calls of a request, to explain why it ended before being completed.
 */
struct _HttpReceiveDiagnostics {

	/** @brief What the last recv () returned. */
	ssize_t last_rc;
	/** @brief The errno of the last recv (). */
	int last_errno;
	/** @brief The calls to recv (). */
	unsigned int n_recvs;

	/** @brief The last recv () timed out or a deadline expired. */
	bool timed_out;

};

/** @brief The recv () calls of a request, see struct _HttpReceiveDiagnostics. */
typedef struct _HttpReceiveDiagnostics HttpReceiveDiagnostics;

/**
 * @brief Where the parser of a request of an event loop stopped to give the request to a thread of the pool.
 *
 * @since 2.1b-15
 */
typedef enum HttpReceivePause {

	/** @brief The parser is not paused for the pool. */
	HTTP_RECEIVE_PAUSE_NONE				= 0,
	/** @brief The headers are complete: the request is authorized before its body is received. */
	HTTP_RECEIVE_PAUSE_HEADERS			= 1,
	/** @brief The request is complete: it is handled. */
	HTTP_RECEIVE_PAUSE_MESSAGE			= 2

} HttpReceivePause;

/**
 * @brief Where the bytes of a connection of HTTP/1.1 are, for the handler that reads the body of its request by
 * pieces: the thread that reads the connection gives its buffer, and the handler parses what the buffer has and
 * receives more into it while the body lasts.
 *
 * @since 2.1b-31
 */
typedef struct HttpReceiveSource {

	/** @brief The buffer of the thread that reads the connection, NULL when the receive has none to read into. */
	char *buffer;
	/** @brief The bytes that the buffer takes. */
	size_t size;
	/** @brief The bytes that the buffer has. */
	size_t length;
	/** @brief The bytes of the buffer that were parsed. */
	size_t position;

	/** @brief The request was given to its handler with its headers, before its body. */
	bool dispatched;
	/** @brief The handler received more bytes into the buffer: what is left in it starts at the position. */
	bool refilled;
	/** @brief The parser stopped inside the body because the buffer of the reader was full. */
	bool paused;
	/** @brief The body ended. */
	bool ended;

	/** @brief The part of a piece of the body that did not fit in the buffer of the reader, inside the buffer. */
	const char *carry;
	/** @brief The bytes of the carry. */
	size_t carry_length;

	/** @brief Where the piece that is being read is copied. */
	char *target;
	/** @brief The bytes that the target takes. */
	size_t target_size;
	/** @brief The bytes that were copied to the target. */
	size_t target_length;

} HttpReceiveSource;

/**
 * @brief What the parts of HTTP need to know of a request to handle it, set by the parser of its protocol when
 * its head is complete, so they do not read that parser.
 *
 * @since 2.1b-31
 */
typedef struct HttpReceiveMessage {

	/** @brief The version of the protocol of the request. */
	HttpProtocolVersion version;

	/** @brief The request has a Content-Length. */
	bool has_length;
	/** @brief The Content-Length of the request, 0 without one. */
	u64 length;

	/**
	 * @brief The body of the request has no length: it is chunked in HTTP/1.1, and in HTTP/2 it is the data of
	 * its stream until its end.
	 */
	bool unbounded;

	/** @brief The request has a Transfer-Encoding that does not end with chunked, so its body has no end. */
	bool endless;

	/**
	 * @brief The request asks for another protocol: an Upgrade in HTTP/1.1, the extended CONNECT in HTTP/2.
	 */
	bool upgrade;

	/** @brief What the client asked for its connection after the request, only in HTTP/1.x. */
	bool keep_alive;

} HttpReceiveMessage;

/** @brief The most limiters of a request: the one of the cerver and the one of its route. */
#define HTTP_RECEIVE_LIMITERS				2

struct _HttpLimiter;

/**
 * @brief The state of an HTTP connection and of the request that it is receiving.
 *
 * What belongs to the connection (its cerver receive, the parser, the resources of its owner, the state of its
 * client) stays for all its requests, and what belongs to a request is started again by http_receive_reset ().
 * The fields are read by the parts of HTTP; a handler uses the getters.
 */
struct _HttpReceive {

	/** @brief The status of the receive. */
	HttpReceiveStatus receive_status;

	/** @brief The cerver receive of the connection. */
	CerverReceive *cr;

	/**
	 * @brief The connection is kept after the response of the request, for the next one of its client.
	 *
	 * A value of each request: false until the request is complete, when the cerver decides it before the response
	 * is sent (so the response says it in its Connection header); a response whose end the client can not find,
	 * one that failed, one with its own "Connection: close" or a cerver that stops close the connection anyway.
	 */
	bool keep_alive;

	/** @brief Handles each buffer that the connection receives. */
	void (*handler)(
		struct _HttpReceive *, ssize_t, char *
	);

	/** @brief The HttpCerver of the connection. */
	HttpCerver *http_cerver;

	/** @brief The state of the parser of the request, embedded in the receive with its own settings, so the body callback can change for each request; opaque since 2.1b-21, only cerver reads it. */
	HttpParserState parser;
	/** @brief The callbacks of the parser; opaque since 2.1b-21, only cerver reads them. */
	HttpParserSettings settings;

	/** @brief What the client asked when its request was completed: HTTP/1.1 without "Connection: close" or HTTP/1.0 with "Connection: keep-alive". */
	bool keep_alive_requested;

	/** @brief The bytes of the last buffer that were not parsed after the request was completed (a pipelined request). */
	size_t unparsed;

	/** @brief The bytes of the protocol of the request line that are the ones of HTTP; the protocol arrives in pieces. */
	size_t protocol_length;
	/** @brief The request line had another protocol (llhttp also parses the request lines of RTSP and ICE). */
	bool protocol_other;

	/** @brief The parser of a multipart body. */
	multipart_parser *mpart_parser;
	/** @brief The callbacks of the multipart parser. */
	multipart_parser_settings mpart_settings;

	/** @brief The request that is being received. */
	HttpRequest *request;

	/** @brief What the request found. */
	HttpReceiveType type;
	/** @brief How the request is answered. */
	HttpReceiveDispatch dispatch;
	/** @brief The node of the routes tree that matched the path. */
	const HttpRouteNode *node;
	/** @brief The endpoint that handles the request. */
	HttpEndpoint *endpoint;

	/** @brief The route of the first routes API of the endpoint, NULL for the new endpoints. */
	HttpRoute *route;

	/** @brief The static file that was served. */
	const char *served_file;

	/** @brief A HEAD request handled by the GET handler, its responses are sent without their body. */
	bool head;

	/** @brief The body limit of the request, the one of its endpoint or the one of its cerver. */
	size_t max_body_size;

	/** @brief The status of the response. */
	http_status status;
	/** @brief The bytes of the response that were sent. */
	size_t sent;

	/** @brief The request has a multipart body. */
	bool is_multi_part;
	/** @brief The stats of the files of the request. */
	struct _HttpRouteFileStats *file_stats;

	/** @brief The number of the request in the default uploads generators, 0 until one asks for it. */
	size_t upload_sequence;

	/** @brief The request created the directory of its uploads, it is removed if it ends empty. */
	bool upload_directory_created;

	/** @brief The pieces of the url that are being received, closed by its complete callback of the parser. */
	String *url_buffer;
	/** @brief The pieces of the name of a header that are being received. */
	String *field_buffer;
	/** @brief The pieces of the value of a header that are being received. */
	String *value_buffer;

	/** @brief The bytes of the headers, for the limits. */
	size_t header_size;
	/** @brief The headers, for the limits. */
	unsigned int n_headers;
	/** @brief The bytes of the body, for the limits. */
	size_t body_size;
	/** @brief The parts of a multipart body, for the limits. */
	unsigned int n_parts;

	/**
	 * @brief cerver already tried to send a response, even if it failed.
	 *
	 * Before the request was completed, the rest of the request is not handled; after its handler, a request
	 * without one is answered with 500.
	 */
	bool responded;

	/**
	 * @brief The response that was sent has an end that its client can find without the close of the connection.
	 *
	 * It has a Content-Length, its status has no body (1xx, 204, 304), it answers a HEAD or it is a chunked stream
	 * that sent its last chunk; a connection can only take another request after a response like that.
	 */
	bool framed;

	/** @brief The response that the handler sends in pieces. */
	HttpStream stream;

	/**
	 * @brief The arena that the owner of the receive lends to it: the data of its request lives there and it is
	 * released all at once when the request ends; NULL in a receive that allocates the memory of its request.
	 */
	struct Arena *arena;

	/** @brief The token buffers belong to the owner of the receive and they are reused between requests. */
	bool borrowed_buffers;

	/** @brief The fd of the connection when the receive was created, for the log after it is closed. */
	int sock_fd;

	/** @brief When the request started, to know the time that it took. */
	double start_time;

	/** @brief The bytes of the request that were received. */
	size_t received;

	/** @brief The recv () calls of the request, to explain why it ended before being completed. */
	HttpReceiveDiagnostics diagnostics;

	/** @brief The deadline of the headers, in monotonic seconds, 0 when disabled. */
	double headers_deadline;
	/** @brief The deadline of the whole request, in monotonic seconds, 0 when disabled. */
	double request_deadline;

	/** @brief The stage that the request has reached. */
	HttpStage stage;

	/** @brief How the client left, when a recv () or a send () found that it was gone. */
	HttpAbortReason abort_reason;

	/** @brief A send () of the response failed. */
	bool response_failed;
	/** @brief The errno of the send () that failed. */
	int response_error;

	/** @brief The deadline of all the sends of the response, set by its first send; each piece of a stream sets its own. */
	struct timespec send_deadline;
	/** @brief #send_deadline was set. */
	bool send_deadline_set;

	/** @brief The request of an upgrade to a WebSocket endpoint, until its connection starts. */
	struct HttpWebSocketHandshake *web_socket;

	/** @brief The 101 was sent, the connection belongs to its WebSocket now. */
	bool upgraded;

	/** @brief The last state of the client that was found, a gone client never comes back. */
	HttpClientState client_state;

	/**
	 * @brief The connection of the event loop that owns the receive, NULL with the other handler types.
	 *
	 * With it the parser does not handle the request: it pauses, and the loop answers it or gives it to the pool.
	 *
	 * @since 2.1b-15
	 */
	struct HttpConnection *connection;

	/**
	 * @brief Where the parser was paused for the pool, a value of a request.
	 *
	 * @since 2.1b-15
	 */
	HttpReceivePause pause;

	/**
	 * @brief The second part of the headers (the authentication, the upgrade, the uploads, the static path) has not
	 * run: a thread of the pool runs it before the body is received or before the request is handled.
	 *
	 * @since 2.1b-15
	 */
	bool authorize_pending;

	/**
	 * @brief The requests that were completed in the connection, with the one that is being handled; a value of
	 * the connection.
	 *
	 * @since 2.1b-16
	 */
	unsigned int n_requests;

	/**
	 * @brief The stream of HTTP/2 that carries the request, NULL for a request of HTTP/1.x; its response leaves
	 * through it, and the connection of the receive is not its own to close. Only cerver reads it.
	 *
	 * @since 2.1b-26
	 */
	struct Http2Stream *http2;

	/** @brief The bytes of the headers of the current part of a multipart body, for the limits. */
	size_t part_header_size;

	/**
	 * @brief The next receive of the ones that a connection of HTTP/2 deletes later, the ones of the streams that
	 * no thread handled. Only cerver reads it.
	 *
	 * @since 2.1b-31
	 */
	struct _HttpReceive *detached_next;

	/**
	 * @brief The trailers of the chunked body of a request of HTTP/1.1, the ones that its request gives to its
	 * handler; a value of each request. The ones of a request of HTTP/2 belong to its stream.
	 *
	 * @since 2.1b-31
	 */
	HttpHeaders trailers;
	/**
	 * @brief A trailer did not fit or is not valid: the request has none of its trailers.
	 *
	 * @since 2.1b-31
	 */
	bool trailers_dropped;

	/**
	 * @brief The handler of the request reads its body by pieces, with http_request_body_read (): the body is
	 * not kept in the request. A value of each request.
	 *
	 * @since 2.1b-31
	 */
	bool body_streaming;
	/**
	 * @brief The errno of what ended the read of a streamed body without its end, 0 when nothing did; a handler
	 * that does not answer after it is answered by cerver with the status of that error.
	 *
	 * @since 2.1b-31
	 */
	int body_error;
	/**
	 * @brief Where the handler of a request of HTTP/1.1 reads the body that it asked for by pieces; its buffer is
	 * a value of the connection, the rest is of each request.
	 *
	 * @since 2.1b-31
	 */
	HttpReceiveSource source;

	/**
	 * @brief What the request says of itself, set when its head is complete; a value of each request.
	 *
	 * @since 2.1b-31
	 */
	HttpReceiveMessage message;

	/**
	 * @brief The connection is reset instead of closed, so its client does not take a cut response as a complete one.
	 *
	 * @since 2.1b-40
	 */
	bool reset_connection;

	/**
	 * @brief The limiters where the request has a place, the one of the cerver and the one of its route.
	 *
	 * @since 2.1b-40
	 */
	struct _HttpLimiter *limiters_taken[HTTP_RECEIVE_LIMITERS];

	/**
	 * @brief The connection of a rejected request is closed without waiting for its client.
	 *
	 * @since 2.1b-40
	 */
	bool close_without_wait;

	/**
	 * @brief Where the response of the request is deferred (http_receive_defer ()), of the owner of the receive; NULL
	 * when its requests can not be deferred. Only cerver reads it.
	 *
	 * @since 2.2
	 */
	struct HttpDeferred *deferred;

	/**
	 * @brief The works that run after the response of the request (http_receive_after ()), NULL without any; a value
	 * of each request. Only cerver reads it.
	 *
	 * @since 2.2
	 */
	struct HttpAfterJob *after;
	/**
	 * @brief The request reached its middlewares, or the handler of a request without an endpoint: it can ask for
	 * works that run after its response.
	 *
	 * @since 2.2
	 */
	bool after_allowed;

	/**
	 * @brief When the request was complete, in the milliseconds of the monotonic clock; 0 when it was not taken: a
	 * request without a time, that did not wait for a thread. Only cerver reads it.
	 *
	 * @since 2.3
	 */
	u64 completed;
	/**
	 * @brief When the time of the request ends (http_endpoint_set_timeout ()), in the milliseconds of the monotonic
	 * clock; 0 without a time. Use http_receive_get_time_left ().
	 *
	 * @since 2.3
	 */
	u64 deadline;

	/**
	 * @brief What the request keeps of the cache of its endpoint while its handler computes an answer that can be
	 * kept, NULL without it; a value of each request. Only cerver reads it.
	 *
	 * @since 2.4
	 */
	struct HttpCacheRequest *cache;

	/**
	 * @brief How #send_deadline is renewed while the client takes the response, see http_cerver_set_send_progress ().
	 * It is kept with the response and not with a thread, because another one can write a deferred response.
	 *
	 * @since 2.5
	 */
	struct {
		/** @brief The deadline of this response is renewed. */
		bool armed;
		/** @brief It is not renewed anymore: its client did not take enough, its time ended or its thread was freed. */
		bool ended;
		/** @brief #base was taken, by the first wait of its sends. */
		bool based;
		/** @brief The bytes that the client had confirmed when the wait, or the time that was given last, started. */
		u64 base;
		/** @brief When #base was taken, in monotonic milliseconds. */
		u64 base_time;
		/** @brief When the sends started, in monotonic milliseconds. */
		u64 started;
		/** @brief The bytes per second that the client has to take. */
		u64 min_rate;
		/** @brief The milliseconds that it is given each time, the send timeout. */
		u32 timeout;
		/** @brief The most milliseconds that all its sends take. */
		u32 max;
		/** @brief In HTTP/2, its stream waits now with its window closed: only what left the stream counts. */
		bool own;
		/** @brief In HTTP/2, what left its stream when it waited last, before or after the wait. */
		u64 sent;
		/** @brief In HTTP/2, what had left its stream when #base was taken. */
		u64 base_sent;
	} send_progress;

};

/** @brief The state of an HTTP connection, see struct _HttpReceive. */
typedef struct _HttpReceive HttpReceive;

/**
 * @brief Allocates an empty receive.
 *
 * @return the new receive, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpReceive *http_receive_new (void);

/**
 * @brief Prepares a receive that lives in the memory of its owner (a worker thread, a connection) with the
 * resources that it lends.
 *
 * The data of each request lives in the arena and the token buffers are reused: they are emptied but never deleted.
 * The receive is ended with http_receive_delete (), that does not release it nor its resources.
 *
 * @param[out] http_receive the receive
 * @param[in] cerver_receive the cerver receive of the connection
 * @param[in] resources the resources, all of them are required
 * @retval 0 the receive is ready for its first request
 * @retval 1 a NULL argument, incomplete resources, or its request could not be created
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_receive_prepare (
	HttpReceive *http_receive,
	CerverReceive *cerver_receive, const HttpReceiveResources *resources
);

/**
 * @brief Creates a receive that allocates its own memory and the one of its request.
 *
 * @param[in] cerver_receive the cerver receive of the connection
 * @return the new receive, released with http_receive_delete (); NULL on error
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpReceive *http_receive_create (
	CerverReceive *cerver_receive
);

/**
 * @brief Ends the request of the receive and starts a new one in the same connection.
 *
 * Its uploads, its data and the arena that was lent are released; the parser, the clock, the deadlines, the stage
 * and the counters of the request start again, and what belongs to the connection is kept.
 *
 * @param[in,out] http_receive the receive
 * @retval 0 the new request started
 * @retval 1 a NULL receive or the new request could not be created
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_receive_reset (
	HttpReceive *http_receive
);

/**
 * @brief Ends the request of the receive; a receive that was created is released, a prepared one is not.
 *
 * @param[in] http_receive the receive, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_receive_delete (
	HttpReceive *http_receive
);

/**
 * @brief Reads, without waiting, the data that the client already sent, up to #HTTP_RECEIVE_DRAIN_SIZE bytes, so a
 * close () does not answer with a RST.
 *
 * @param[in] sock_fd the socket
 * @retval 0 the data was read
 * @retval 1 an invalid socket
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_receive_drain_available (const int sock_fd);

/**
 * @brief Returns whether the headers of the request have not been completed.
 *
 * @param[in] http_receive the receive
 * @return true while the headers are being received
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_receive_is_receiving_headers (
	const HttpReceive *http_receive
);

/**
 * @brief Ends a request that did not arrive in time: it is answered with 408 and closed.
 *
 * @param[in,out] http_receive the receive
 * @param[in] received false if the client did not send anything, then it is only closed
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_receive_handle_timeout (
	HttpReceive *http_receive, const bool received
);

/**
 * @brief Returns the cerver receive of the connection of a request.
 *
 * @param[in] http_receive the receive
 * @return the cerver receive, NULL for a NULL receive
 */
CERVER_EXPORT const CerverReceive *http_receive_get_cerver_receive (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the socket of the connection of a request.
 *
 * @param[in] http_receive the receive
 * @return the fd, -1 for a NULL receive
 */
CERVER_EXPORT int http_receive_get_sock_fd (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the HttpCerver that received a request.
 *
 * @param[in] http_receive the receive
 * @return the HttpCerver, NULL for a NULL receive
 */
CERVER_EXPORT const HttpCerver *http_receive_get_cerver (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the endpoint that handles a request.
 *
 * @param[in] http_receive the receive
 * @return the endpoint, NULL if no endpoint matched or for a NULL receive
 */
CERVER_EXPORT const HttpEndpoint *http_receive_get_endpoint (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the custom data of the endpoint that handles a request: its own, the one that it inherits from its
 * groups, or the one of its route of the first routes API.
 *
 * @param[in] http_receive the receive
 * @return the data, NULL if it has none or for a NULL receive
 */
CERVER_EXPORT const void *http_receive_get_route_custom_data (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the custom data of the HttpCerver that received a request.
 *
 * @param[in] http_receive the receive
 * @return the data, NULL if it has none or for a NULL receive
 */
CERVER_EXPORT const void *http_receive_get_cerver_custom_data (
	const HttpReceive *http_receive
);

/**
 * @brief Returns whether a request is a HEAD handled by the GET handler; its responses are sent without their body.
 *
 * @param[in] http_receive the receive
 * @return true for a HEAD, false for any other request or a NULL receive
 */
CERVER_EXPORT bool http_receive_is_head (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the methods that the path of a request accepts, the value of the Allow header.
 *
 * They are only the ones that the listener of the request serves (see http_group_set_listener ()).
 *
 * @param[in] http_receive the receive
 * @return the value, that belongs to the routes tree; NULL if the path did not match any route
 */
CERVER_EXPORT const char *http_receive_get_allow (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the stage that a request has reached.
 *
 * @param[in] http_receive the receive
 * @return the stage, HTTP_STAGE_QUEUED for a NULL receive
 */
CERVER_EXPORT HttpStage http_receive_get_stage (
	const HttpReceive *http_receive
);

/**
 * @brief Checks, without waiting and without reading its data, if the client of a request is still connected.
 *
 * A handler that takes long can call it to stop the work of a client that left.
 *
 * @param[in] http_receive the receive
 * @return HTTP_CLIENT_STATE_CONNECTED, HTTP_CLIENT_STATE_CLOSED when the client closed its side (an EOF), or
 * HTTP_CLIENT_STATE_RESET when its connection failed (a RST) and for a NULL receive; a gone client never comes back
 */
CERVER_EXPORT HttpClientState http_receive_get_client_state (
	const HttpReceive *http_receive
);

/**
 * @brief What http_receive_get_time_left () returns for a request without a time.
 *
 * @since 2.3
 */
#define HTTP_NO_DEADLINE					UINT64_MAX

/**
 * @brief Returns the milliseconds that a request has left of the time of its endpoint (http_endpoint_set_timeout ()),
 * to give only that time to what its handler asks.
 *
 * @param[in] http_receive the receive
 * @return the milliseconds, 0 once the time ended, #HTTP_NO_DEADLINE for a request without a time and for a NULL
 * receive
 * @threadsafety Safe from any thread while the request lives.
 * @since 2.3
 */
CERVER_EXPORT u64 http_receive_get_time_left (
	const HttpReceive *http_receive
);

/**
 * @brief Returns whether the client of a request is gone.
 *
 * A client is gone when it reset its connection, when it closed its side and the cerver takes it as gone
 * (http_cerver_set_half_close_is_gone ()), or when a send () of the response failed: a stream whose write fails is
 * also gone, and its handler must stop writing.
 *
 * @param[in] http_receive the receive
 * @return true if the client is gone, and for a NULL receive
 */
CERVER_EXPORT bool http_receive_is_client_gone (
	const HttpReceive *http_receive
);

/**
 * @brief Records that the client left while the request was being received.
 *
 * @param[in,out] http_receive the receive
 * @param[in] error 0 for an EOF, or the errno of the recv () or the send () that failed
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_receive_client_left (
	HttpReceive *http_receive, const int error
);

/**
 * @brief Records that a send () of the response failed; the request is counted once as a failed response.
 *
 * @param[in] http_receive the receive
 * @param[in] error the errno of the send ()
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_receive_response_failed (
	const HttpReceive *http_receive, const int error
);

/** @} */

/**
 * @defgroup http_deferred Deferred responses
 *
 * A handler that needs something that takes time (another service, a report, a job of its own) defers its response
 * and returns: with event loops the request waits without a thread, and any thread answers it later.
 *
 * @code{.c}
 * static void report_handler (const HttpReceive *http_receive, const HttpRequest *request) {
 *
 *     if (http_receive_defer (http_receive)) (void) http_response_send (busy_error, http_receive);
 *     else report_start (http_receive);    // returns at once
 *
 * }
 *
 * // any thread, later
 * static void report_done (const HttpReceive *http_receive, const char *json, const size_t length) {
 *
 *     (void) http_response_json_custom_reference_send (http_receive, HTTP_STATUS_OK, json, length);
 *     (void) http_receive_complete (http_receive);
 *
 * }
 * @endcode
 * @{
 */

/**
 * @brief Why a deferred request was abandoned.
 *
 * @since 2.2
 */
typedef enum HttpDeferredAbandon {

	/** @brief It was not completed in time (http_cerver_set_deferred_timeout ()): its client was answered or cut. */
	HTTP_DEFERRED_ABANDON_TIMEOUT	= 1,
	/**
	 * @brief Its client left. With half closed clients allowed (http_cerver_set_half_close_is_gone ()), one that only
	 * ended its side still waits for the response: the notice comes when its connection is reset or closed.
	 */
	HTTP_DEFERRED_ABANDON_CLIENT	= 2,
	/** @brief The cerver stops and the time of its drain ended: its client was answered or cut. */
	HTTP_DEFERRED_ABANDON_STOP		= 3

} HttpDeferredAbandon;

/**
 * @brief The notice that nobody waits for the response of a deferred request anymore, to stop its work.
 *
 * It runs in a thread of cerver that serves other clients: it must not wait, only tell the one that has the work.
 * The request is still completed by the one that has it, and the notice does not get its receive, that another thread
 * can be completing. It never runs before the handler returns, so the handler can prepare its work after it defers.
 * It can still be running when http_receive_complete () returns: only delete_args says that args are not used anymore.
 *
 * @param[in] reason why
 * @param[in] args the args of http_receive_defer_with ()
 * @since 2.2
 */
typedef void (*HttpDeferredAbandoned) (const HttpDeferredAbandon reason, void *args);

/**
 * @brief Defers the response of a request: its handler returns without answering it, and the request waits until
 * http_receive_complete ().
 *
 * The receive, the request and its values stay valid until the request is completed. What follows the handler (the
 * middlewares that run after it, the end of its stream and the access log) runs in the thread that completes it, or in
 * the one of the handler when it did not return yet.
 *
 * A request that is not completed in its time (http_cerver_set_deferred_timeout ()) is answered with 503, or cut when
 * its response already started. One whose whole response was sent is abandoned too until it is completed: its client
 * has the response, and its HTTP/1.1 connection is closed.
 *
 * Without event loops, the thread of the handler waits after the handler returns and runs what follows it, so
 * no thread is saved.
 *
 * @param[in] http_receive the receive
 * @retval 0 the response is deferred
 * @retval 1 it is not, and the request ends when its handler returns: a NULL receive, a call outside of the handler
 * of an endpoint or from another thread, a second call, a WebSocket or a body that is read by pieces
 * @warning **A deferred request must be completed, once,** also when its client left or its time ended: its memory
 * and its connection are kept until then, and a cerver that stops with one of them does not release its memory.
 * @since 2.2
 */
CERVER_EXPORT u8 http_receive_defer (const HttpReceive *http_receive);

/**
 * @brief The same as http_receive_defer (), with a notice when nobody waits for the response anymore.
 *
 * @param[in] http_receive the receive
 * @param[in] abandoned called once at most, NULL without a notice
 * @param[in] args passed to abandoned
 * @param[in] delete_args releases args, called once when neither the notice nor the request use them; it can run in
 * the thread that completes the request, in the one of its handler or in the one of the notice. It can be NULL
 * @retval 0 the response is deferred
 * @retval 1 it is not (http_receive_defer ()), args still belong to the caller
 * @since 2.2
 */
CERVER_EXPORT u8 http_receive_defer_with (
	const HttpReceive *http_receive,
	HttpDeferredAbandoned abandoned, void *args, void (*delete_args) (void *args)
);

/**
 * @brief Completes a request whose response was deferred: a request without a response is answered with 500.
 *
 * @param[in] http_receive the receive, that is not valid after this call
 * @retval 0 the request was completed
 * @retval 1 a NULL receive, a request that is not deferred, one that cerver already gave up on, that ends now, or one with
 * live events, that goes on until its stream closes (http_event_stream_close ())
 * @warning It is called once for each deferred request: after the first call, the memory of the receive can be the
 * one of another request.
 * @threadsafety Any thread, also the handler of the request before it returns.
 * @since 2.2
 */
CERVER_EXPORT u8 http_receive_complete (const HttpReceive *http_receive);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
