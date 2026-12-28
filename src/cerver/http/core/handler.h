/**
 * @internal
 * @file cerver/http/core/handler.h
 * @brief The HttpReceive: the state of an HTTP connection and of the request that it is receiving. It is the
 * CerverHttpContext that a handler takes, which an application only reaches through its methods.
 */

#ifndef _CERVER_HTTP_CORE_HANDLER_H_
#define _CERVER_HTTP_CORE_HANDLER_H_

#include <pthread.h>

#include "cerver/config.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/types.h"
#include "cerver/http/requests/internal.h"
#include "cerver/http/responses/prepared.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/internal.h"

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
 * @return the string of its row in #HTTP_RECEIVE_STATUS_MAP, or the one of HTTP_RECEIVE_STATUS_NONE for a value
 * out of the table; a static string that must not be freed
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_receive_status_str (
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
 * @brief The limiters of a request: the one of its cerver and the one of its endpoint.
 *
 * @since 3.0b-31
 */
#define HTTP_RECEIVE_LIMITERS					2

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
	 * @brief The health route of the cerver (cerver_http_set_health_route ()).
	 *
	 * @since 3.0b-5
	 */
	HTTP_RECEIVE_DISPATCH_HEALTH				= 6,
	/**
	 * @brief The ready route of the cerver (cerver_http_set_ready_route ()).
	 *
	 * @since 3.0b-5
	 */
	HTTP_RECEIVE_DISPATCH_READY					= 7,
	/**
	 * @brief The 404 of a route that the listener of the request does not serve
	 * (cerver_http_endpoint_set_listener ()), never the catch all handler.
	 *
	 * @since 3.0b-20
	 */
	HTTP_RECEIVE_DISPATCH_NOT_FOUND				= 8,

	/** @brief The number of dispatches, the first value that is not valid. */
	HTTP_RECEIVE_DISPATCH_MAX					= 9

} HttpReceiveDispatch;

/**
 * @brief What the owner of a receive lends to it: the arena where the data of each request lives and the buffer
 * where the head of a request that arrives in pieces is gathered.
 *
 * They are used by one request at a time and they are never released by the receive.
 */
struct _HttpReceiveResources {

	/** @brief The arena of the data of each request. */
	struct Arena *arena;

	/**
	 * @brief The buffer of the head of a request that does not arrive in one piece.
	 *
	 * @since 3.0b-9
	 */
	String *head_buffer;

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
 * @brief The fields of a request that a receive takes without an allocation.
 *
 * @since 3.0b-9
 */
#define HTTP_RECEIVE_FIELDS_INLINE			(1 << 5)

/**
 * @brief Where the parser of a request of an event loop stopped to give the request to a thread of the pool.
 *
 * @since 3.0b-5
 */
typedef enum HttpReceivePause {

	/** @brief The parser is not paused for the pool. */
	HTTP_RECEIVE_PAUSE_NONE				= 0,
	/** @brief The headers are complete: the request is authorized before its body is received. */
	HTTP_RECEIVE_PAUSE_HEADERS			= 1,
	/** @brief The request is complete: it is handled. */
	HTTP_RECEIVE_PAUSE_MESSAGE			= 2,
	/**
	 * @brief The headers are complete and the request was authorized: its body is saved to the disk, so the
	 * threads of a pool parse it (HttpReceive::body_off_loop).
	 *
	 * @since 3.0b-13
	 */
	HTTP_RECEIVE_PAUSE_BODY				= 3,
	/**
	 * @brief The headers are complete and the request was authorized: it is handled now, and its handler takes its body
	 * by pieces while it arrives (HttpReceive::body_streaming).
	 *
	 * @since 3.0b-36
	 */
	HTTP_RECEIVE_PAUSE_STREAM			= 4

} HttpReceivePause;

/**
 * @brief The verdict that was given for a request whose authentication handler deferred it.
 *
 * @since 3.0b-13
 */
typedef enum HttpReceiveVerdict {

	/** @brief No verdict was given: the authentication handler of the request decides. */
	HTTP_RECEIVE_VERDICT_NONE			= 0,
	/** @brief The request is authenticated. */
	HTTP_RECEIVE_VERDICT_ACCEPTED		= 1,
	/** @brief The request is rejected. */
	HTTP_RECEIVE_VERDICT_REJECTED		= 2

} HttpReceiveVerdict;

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

	/**
	 * @brief The connection takes no more requests after this one, also one that carries the requests of others: the
	 * certificate of its client is not valid anymore.
	 *
	 * @since 3.0b-24
	 */
	bool ends_connection;

	/** @brief Handles each buffer that the connection receives. */
	void (*handler)(
		struct _HttpReceive *, ssize_t, char *
	);

	/** @brief The HttpCerver of the connection. */
	HttpCerver *http_cerver;

	/**
	 * @brief The parser of the requests of the connection (cerver/http/parser).
	 *
	 * @since 3.0b-9
	 */
	CerverHttpParser parser;

	/**
	 * @brief The fields of the head of the request: #fields_inline, or an array of the receive for a request with
	 * more fields than it takes, that stays for the next requests of the connection.
	 *
	 * @since 3.0b-9
	 */
	CerverHttpField *fields;
	/**
	 * @brief The fields that #fields takes.
	 *
	 * @since 3.0b-9
	 */
	unsigned int fields_capacity;
	/**
	 * @brief The fields of most requests, without an allocation.
	 *
	 * @since 3.0b-9
	 */
	CerverHttpField fields_inline[HTTP_RECEIVE_FIELDS_INLINE];

	/**
	 * @brief The head of a request that did not arrive in one piece, gathered until it is complete; lent by the
	 * owner of the receive or its own.
	 *
	 * @since 3.0b-9
	 */
	String *head_buffer;

	/**
	 * @brief What takes each piece of the body of the request: it is saved, it is discarded (a request that no
	 * endpoint handles) or it is a multipart body; it returns 0, or 1 when the request was rejected.
	 *
	 * @since 3.0b-9
	 */
	int (*body_handler)(
		struct _HttpReceive *, const char *, size_t
	);

	/** @brief What the client asked when its request was completed (cerver_http_parser_keep_alive ()): HTTP/1.1 without "Connection: close" or HTTP/1.0 with "Connection: keep-alive". */
	bool keep_alive_requested;

	/** @brief The bytes of the last buffer that were not parsed after the request was completed (a pipelined request). */
	size_t unparsed;

	/** @brief The parser of a multipart body: #multipart while the request is multipart, NULL otherwise. */
	CerverHttpMultipart *mpart_parser;
	/**
	 * @brief The memory of the parser of a multipart body, without an allocation.
	 *
	 * @since 3.0b-9
	 */
	CerverHttpMultipart multipart;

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

	/**
	 * @brief A route that matches the request is not served by its listener: a node of its path was skipped, or
	 * the endpoint of its method (the GET, for a HEAD without its own one) is of another listener. The request is
	 * never answered with the catch all handler.
	 *
	 * @since 3.0b-20
	 */
	bool hidden;
	/**
	 * @brief The route that is not served has the method of the request and a path without params: the request
	 * is not served as a file of the static paths.
	 *
	 * @since 3.0b-20
	 */
	bool hidden_file;

	/** @brief The static file that was served. */
	const char *served_file;

	/** @brief A HEAD request handled by the GET handler, its responses are sent without their body. */
	bool head;

	/** @brief The body limit of the request, the one of its endpoint or the one of its cerver. */
	size_t max_body_size;

	/** @brief The status of the response. */
	CerverHttpStatus status;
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
	/**
	 * @brief The directory of the uploads of a request whose body a thread of a pool parses is named and created by
	 * that thread, with the first bytes of its body: its event loop never waits for the disk.
	 *
	 * @since 3.0b-14
	 */
	bool upload_directory_pending;

	/** @brief The bytes of the body, for the limits. */
	size_t body_size;
	/** @brief The parts of a multipart body, for the limits. */
	unsigned int n_parts;
	/** @brief The bytes of the headers of the current part of a multipart body, for the limits. */
	size_t part_header_size;

	/**
	 * @brief The request of a stream of HTTP/2 chose how its body is handled: what its arena takes from then on
	 * (the text of the parts of a multipart) counts as memory of its body, its head does not.
	 *
	 * @since 3.0b-22
	 */
	bool buffered_counts;
	/** @brief The bytes that the arena of the request used when #buffered_counts was set. */
	size_t buffered_start;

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
	 * @brief Called by the event loop of the request each time that what was written of its stream was sent, while
	 * its response is deferred (cerver_http_response_stream_on_drained ()); NULL without one.
	 *
	 * @since 3.0b-13
	 */
	CerverHttpStreamDrained stream_drained;
	/**
	 * @brief Passed to #stream_drained.
	 *
	 * @since 3.0b-13
	 */
	void *stream_drained_data;

	/**
	 * @brief The response that the handler of the request is writing (its status and its headers), taken from the
	 * cache of the thread that first wrote it; NULL until then, and again once it was sent or the request ended.
	 *
	 * @since 3.0b-12
	 */
	struct _HttpResponse *writer;

	/**
	 * @brief The arena that the owner of the receive lends to it: the data of its request lives there and it is
	 * released all at once when the request ends; NULL in a receive that allocates the memory of its request.
	 */
	struct Arena *arena;

	/** @brief The buffer of the head belongs to the owner of the receive and it is reused between requests. */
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
	CerverHttpStage stage;

	/** @brief How the client left, when a recv () or a send () found that it was gone. */
	CerverHttpAbortReason abort_reason;

	/** @brief A send () of the response failed. */
	bool response_failed;
	/** @brief The errno of the send () that failed. */
	int response_error;

	/** @brief The deadline of all the sends of the response, set by its first send; each piece of a stream sets its own. */
	struct timespec send_deadline;
	/** @brief #send_deadline was set. */
	bool send_deadline_set;

	/** @brief The request of an upgrade to a WebSocket endpoint, until its connection starts. */
	struct CerverHttpWebSocketHandshake *web_socket;

	/** @brief The 101 was sent, the connection belongs to its WebSocket now. */
	bool upgraded;

	/** @brief The last state of the client that was found, a gone client never comes back. */
	CerverHttpClientState client_state;

	/**
	 * @brief The connection of the event loop that owns the receive, NULL with the other handler types.
	 *
	 * With it the parser does not handle the request: it pauses, and the loop answers it or gives it to the pool.
	 *
	 * @since 3.0b-5
	 */
	struct HttpConnection *connection;

	/**
	 * @brief The request came in a stream of a connection of HTTP/2: its connection has no socket of its own and
	 * never decides if the one that carries it is kept, and its response is sent as frames.
	 *
	 * @since 3.0b-22
	 */
	bool multiplexed;

	/**
	 * @brief The request asks for a WebSocket in a stream of a connection of HTTP/2 (RFC 8441): it is only taken by the
	 * endpoint of a WebSocket, and its handshake has no key.
	 *
	 * @since 3.0b-25
	 */
	bool tunnel;

	/**
	 * @brief The connection of the tunnel already has all the WebSockets that it can: its handshake is rejected.
	 *
	 * @since 3.0b-25
	 */
	bool tunnel_exceeds;

	/**
	 * @brief The handler of the endpoint of the request is running, in #handler_thread: only there the response
	 * of the request can be deferred.
	 *
	 * @since 3.0b-13
	 */
	bool handling;
	/**
	 * @brief The thread that runs the handler of the endpoint of the request, valid while #handling.
	 *
	 * @since 3.0b-13
	 */
	pthread_t handler_thread;

	/**
	 * @brief The authentication handler of the request is running, in #handler_thread: only there its verdict can
	 * be deferred.
	 *
	 * @since 3.0b-13
	 */
	bool authenticating;
	/**
	 * @brief The authentication handler of the request deferred its verdict, and the request has not gone on with
	 * the one that was given (cerver_http_context_authentication_complete ()).
	 *
	 * @since 3.0b-13
	 */
	bool authentication_deferred;
	/**
	 * @brief The verdict that was given for the request, a value of HttpReceiveVerdict: its authentication takes
	 * it instead of calling its handler again.
	 *
	 * @since 3.0b-13
	 */
	unsigned int authentication_verdict;
	/**
	 * @brief Decides the authentication of the request with the response of the request that its authentication
	 * handler sent (cerver_http_context_authentication_request ()).
	 *
	 * @since 3.0b-13
	 */
	CerverHttpAuthenticationResponse authentication_response;

	/**
	 * @brief The limiters where the request has a place, NULL without one.
	 *
	 * @since 3.0b-31
	 */
	struct CerverHttpLimiter *limiters_taken[HTTP_RECEIVE_LIMITERS];

	/**
	 * @brief The body of the request of an event loop is saved to the disk (a multipart one): the loop reads its
	 * bytes and a thread of a pool parses each read and writes its files, an event loop does not write the disk.
	 *
	 * @since 3.0b-13
	 */
	bool body_off_loop;

	/**
	 * @brief The handler of the request takes its body by pieces: it is authorized and handled before its body, that is
	 * not kept. Decided with its headers, before any other thread has the request.
	 *
	 * @since 3.0b-36
	 */
	bool body_streaming;

	/**
	 * @brief Where the parser was paused for the pool, a value of a request.
	 *
	 * @since 3.0b-5
	 */
	HttpReceivePause pause;

	/**
	 * @brief The second part of the headers (the authentication, the upgrade, the uploads, the static path) has not
	 * run: a thread of the pool runs it before the body is received or before the request is handled.
	 *
	 * @since 3.0b-5
	 */
	bool authorize_pending;

	/**
	 * @brief The requests that were completed in the connection, with the one that is being handled; a value of
	 * the connection.
	 *
	 * @since 3.0b-5
	 */
	unsigned int n_requests;

	/**
	 * @brief A response was given to the event loop of the connection and is not counted yet: its loop counts its
	 * status and its bytes when it sent it whole; a value of a request.
	 *
	 * @since 3.0b-11
	 */
	bool response_written;

	/**
	 * @brief The bytes of the response that were given to the event loop of the connection, counted when the loop
	 * sent them; a value of a request.
	 *
	 * @since 3.0b-11
	 */
	size_t response_written_bytes;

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
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const CerverReceive *http_receive_get_cerver_receive (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the socket of the connection of a request.
 *
 * @param[in] http_receive the receive
 * @return the fd, -1 for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_receive_get_sock_fd (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the listener of the cerver that accepted the connection of a request.
 *
 * @param[in] http_receive the receive
 * @return the id of the listener; #CERVER_LISTENER_MAIN for a NULL receive and for one without a connection
 * @note For the internal methods of cerver.
 * @since 3.0b-20
 */
CERVER_PRIVATE u32 http_receive_get_listener (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the HttpCerver that received a request.
 *
 * @param[in] http_receive the receive
 * @return the HttpCerver, NULL for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const HttpCerver *http_receive_get_cerver (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the endpoint that handles a request.
 *
 * @param[in] http_receive the receive
 * @return the endpoint, NULL if no endpoint matched or for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const HttpEndpoint *http_receive_get_endpoint (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the custom data of the endpoint that handles a request: its own, or the one that it inherits from
 * its groups.
 *
 * @param[in] http_receive the receive
 * @return the data, NULL if it has none or for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const void *http_receive_get_route_custom_data (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the custom data of the HttpCerver that received a request.
 *
 * @param[in] http_receive the receive
 * @return the data, NULL if it has none or for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const void *http_receive_get_cerver_custom_data (
	const HttpReceive *http_receive
);

/**
 * @brief Returns whether a request is a HEAD handled by the GET handler; its responses are sent without their body.
 *
 * @param[in] http_receive the receive
 * @return true for a HEAD, false for any other request or a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_receive_is_head (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the methods that the path of a request accepts, the value of the Allow header: only the ones
 * that the listener of the request serves (cerver_http_endpoint_set_listener ()).
 *
 * @param[in] http_receive the receive
 * @return the value, that belongs to the routes tree; NULL if the path did not match any route
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_receive_get_allow (
	const HttpReceive *http_receive
);

/**
 * @brief Returns the stage that a request has reached.
 *
 * @param[in] http_receive the receive
 * @return the stage, HTTP_STAGE_QUEUED for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE CerverHttpStage http_receive_get_stage (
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
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE CerverHttpClientState http_receive_get_client_state (
	const HttpReceive *http_receive
);

/**
 * @internal
 * @brief Checks the socket of a request, without waiting and without reading its data, to know if its client is
 * still connected: what http_receive_get_client_state () does for a request whose bytes come through its socket.
 *
 * @param[in] http_receive the receive
 * @return HTTP_CLIENT_STATE_CONNECTED, HTTP_CLIENT_STATE_CLOSED or HTTP_CLIENT_STATE_RESET, also without a socket
 * @since 3.0b-22
 */
CERVER_HIDDEN CerverHttpClientState http_receive_client_state_socket (
	const HttpReceive *http_receive
);

/**
 * @brief Returns whether the client of a request is gone.
 *
 * A client is gone when it reset its connection, when it closed its side and the cerver takes it as gone
 * (cerver_http_set_half_close_is_gone ()), or when a send () of the response failed: a stream whose write fails is
 * also gone, and its handler must stop writing.
 *
 * @param[in] http_receive the receive
 * @return true if the client is gone, and for a NULL receive
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_receive_is_client_gone (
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

/**
 * @brief Records that the handler aborted the response of its request; it is counted once as a failed response.
 *
 * @param[in,out] http_receive the receive
 * @param[in] sent the bytes of the response that were sent
 */
CERVER_PRIVATE void http_receive_response_aborted (HttpReceive *http_receive, const size_t sent);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
