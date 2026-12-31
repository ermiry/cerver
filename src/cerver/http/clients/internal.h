/**
 * @internal
 * @file cerver/http/clients/internal.h
 * @brief What the files of the HTTP client share: a client, its requests, their responses and its connections,
 * that the event loops drive as sources.
 */

#ifndef _CERVER_HTTP_CLIENTS_INTERNAL_H_
#define _CERVER_HTTP_CLIENTS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/events.h"
#include "cerver/events/internal.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/core/http.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/method.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @defgroup http_clients_internal Client internals
 * @ingroup http_clients
 * @brief The structures of the HTTP client and what its files share.
 *
 * A request and a connection are sources of an event loop (struct EventSource): only the thread of their loop
 * uses them from the moment that the request is given to it until its handler was called.
 * @{
 */

/** @internal @brief The bytes of the host of a request, with its end. */
#define HTTP_CLIENT_HOST_SIZE					256

/**
 * @internal
 * @brief The bytes of the destination of a request with its end: its host and its port (`host:65535`), after its
 * scheme for the ones of TLS (`https://host:65535`).
 */
#define HTTP_CLIENT_DESTINATION_SIZE			(HTTP_CLIENT_HOST_SIZE + 16)

/** @internal @brief The application protocols of TLS that a connection of a client speaks (ALPN, RFC 7301). */
#define HTTP_CLIENT_ALPN_HTTP1					"http/1.1"
#define HTTP_CLIENT_ALPN_HTTP2					"h2"
#define HTTP_CLIENT_ALPN_BOTH					"h2,http/1.1"

/**
 * @internal
 * @brief The destinations whose server chose HTTP/1.1 that a loop of a client remembers.
 *
 * @since 3.0b-41
 */
#define HTTP_CLIENT_PROTOCOLS_SIZE				(1 << 3)

/** @internal @brief The fields that the head of a response has at most. */
#define HTTP_CLIENT_FIELDS						CERVER_HTTP_PARSER_DEFAULT_FIELDS

/** @internal @brief The bytes that the head of a response has at most. */
#define HTTP_CLIENT_HEAD_SIZE					(1 << 16)

/** @internal @brief The first bytes that the buffer of the head or of the body of a response takes. */
#define HTTP_CLIENT_BUFFER_SIZE					(1 << 12)

/** @internal @brief The addresses of a host that a request tries at most, one after the other. */
#define HTTP_CLIENT_ADDRESSES					4

/** @internal @brief An address of the host of a request. */
typedef struct HttpClientAddress {

	/** @internal @brief The address, with its port. */
	struct sockaddr_storage address;
	/** @internal @brief The bytes of #address. */
	socklen_t length;

} HttpClientAddress;

/**
 * @internal
 * @brief The hosts whose addresses a loop of a client remembers.
 *
 * @since 3.0b-14
 */
#define HTTP_CLIENT_DNS_CACHE_SIZE				(1 << 3)

/**
 * @internal
 * @brief The milliseconds that the addresses of a host are remembered: getaddrinfo () does not give the time to
 * live of the record, so it is the same for every host.
 *
 * @since 3.0b-14
 */
#define HTTP_CLIENT_DNS_CACHE_TTL				(1 << 16)

/**
 * @internal
 * @brief The addresses that were found for a host and a port.
 *
 * @since 3.0b-14
 */
typedef struct HttpClientDnsEntry {

	/** @internal @brief The host, empty for an entry that was never used. */
	char host[HTTP_CLIENT_HOST_SIZE];
	/** @internal @brief The port. */
	u16 port;
	/** @internal @brief The milliseconds of the loop when the entry is not used anymore. */
	u64 expiry;
	/** @internal @brief The addresses, in the order that they were found. */
	HttpClientAddress addresses[HTTP_CLIENT_ADDRESSES];
	/** @internal @brief The addresses in #addresses. */
	unsigned int n_addresses;

} HttpClientDnsEntry;

/** @internal @brief A connection of a client, see struct HttpClientConnection. */
typedef struct HttpClientConnection HttpClientConnection;

/** @internal @brief The streams that a connection has at once, whatever its server takes. */
#define HTTP_CLIENT_SESSION_STREAMS				(1 << 7)
/** @internal @brief The window of each stream, from its start; never under the default one of HTTP/2. */
#define HTTP_CLIENT_SESSION_STREAM_WINDOW		(1 << 20)
/** @internal @brief The window of a connection. */
#define HTTP_CLIENT_SESSION_WINDOW				(1 << 22)
/** @internal @brief The bytes of a header block that arrives in many frames, at most. */
#define HTTP_CLIENT_SESSION_BLOCK_SIZE			(1 << 17)
/** @internal @brief The bytes of the frames that wait before more DATA is not written. */
#define HTTP_CLIENT_SESSION_OUTPUT_LIMIT		HTTP2_OUTPUT_CARRIER_LIMIT
/** @internal @brief The informational responses that a stream has before they count as control frames. */
#define HTTP_CLIENT_SESSION_INFORMATIONAL		2

typedef struct HttpClientSession HttpClientSession;

/**
 * @internal
 * @brief How the stream of a request ended.
 *
 * @since 3.0b-26
 */
typedef enum HttpClientStreamEnd {

	/** @internal @brief It goes on. */
	HTTP_CLIENT_STREAM_END_NONE			= 0,
	/** @internal @brief Its response is complete. */
	HTTP_CLIENT_STREAM_END_DONE			= 1,
	/** @internal @brief Its response has the error. */
	HTTP_CLIENT_STREAM_END_FAILED		= 2,
	/** @internal @brief Its server refused it without processing it: it can be sent again after a while. */
	HTTP_CLIENT_STREAM_END_REFUSED		= 3,
	/** @internal @brief Its server did not process it: it can be sent again at once. */
	HTTP_CLIENT_STREAM_END_UNPROCESSED	= 4

} HttpClientStreamEnd;

/**
 * @internal
 * @brief The stream of a request in an HTTP/2 connection. An active one is one that its server did not end.
 *
 * @since 3.0b-26
 */
typedef struct HttpClientStream {

	/** @internal @brief The session that has it, active or ended; NULL without one. */
	HttpClientSession *session;
	/** @internal @brief Its id, 0 before its HEADERS frame is written. */
	u32 id;
	/** @internal @brief How it ended. */
	HttpClientStreamEnd end;

	/** @internal @brief Its HEADERS frame was in bytes that the backend took: its server can have processed it. */
	bool delivered;
	/** @internal @brief Its server started to answer it, also with an informational response. */
	bool answered;

	/** @internal @brief The bytes of DATA that its server takes. */
	i64 send_window;
	/** @internal @brief The bytes of the body of the request that are in frames. */
	size_t framed;

	/** @internal @brief The bytes of DATA that its server can send. */
	i64 receive_window;
	/** @internal @brief The bytes that arrived and that no WINDOW_UPDATE gave back. */
	size_t unacknowledged;
	/** @internal @brief The bytes of the body of the response that arrived. */
	u64 received;

	/** @internal @brief The checks of the head that is being read. */
	Http2ResponseFields fields;
	/** @internal @brief The error of the block that is being read. */
	CerverHttpClientError block_error;
	/** @internal @brief The informational responses that arrived. */
	unsigned int n_informational;

	/** @internal @brief The bytes that its session had received when it was assigned. */
	u64 mark;

	/** @internal @brief The next one of its list. */
	struct _CerverHttpClientRequest *next;
	/** @internal @brief The previous one of its list. */
	struct _CerverHttpClientRequest *previous;

} HttpClientStream;

/**
 * @internal
 * @brief A list of the requests of a session.
 *
 * @since 3.0b-26
 */
typedef struct HttpClientStreams {

	/** @internal @brief The first one. */
	struct _CerverHttpClientRequest *first;
	/** @internal @brief The last one. */
	struct _CerverHttpClientRequest *last;
	/** @internal @brief How many. */
	unsigned int count;

} HttpClientStreams;

/**
 * @internal
 * @brief Bytes that grow.
 *
 * @since 3.0b-26
 */
typedef struct HttpClientBytes {

	/** @internal @brief The bytes. */
	u8 *bytes;
	/** @internal @brief The ones that are used. */
	size_t length;
	/** @internal @brief The ones that it has. */
	size_t capacity;

} HttpClientBytes;

/**
 * @internal
 * @brief The HTTP/2 of a connection of a client: it takes the bytes that arrive, gives the ones to send, and leaves
 * in #ended each request whose stream ended. It knows nothing of sockets, loops or other connections.
 *
 * @since 3.0b-26
 */
struct HttpClientSession {

	/** @internal @brief The parser of the frames. */
	Http2FrameParser parser;
	/** @internal @brief The table of the headers that arrive. */
	Http2HpackDecoder *decoder;
	/** @internal @brief The table of the headers that are sent. */
	Http2HpackEncoder *encoder;
	/** @internal @brief The counts of what its server sends without need. */
	Http2Abuse abuse;
	/** @internal @brief The milliseconds of the loop, of the last call that has them. */
	u64 now;

	/** @internal @brief The requests whose streams are active. */
	HttpClientStreams streams;
	/** @internal @brief The requests whose streams ended, until they are taken. */
	HttpClientStreams ended;
	/** @internal @brief The id of the next stream. */
	u32 next_stream_id;
	/**
	 * @internal
	 * @brief The streams that it opens before its server answers one, 0 for no limit: each answer gives two more.
	 */
	u32 careful;
	/** @internal @brief The streams that got their response. */
	u32 n_done;

	/** @internal @brief The streams that its server takes, never more than #HTTP_CLIENT_SESSION_STREAMS. */
	u32 max_streams;
	/** @internal @brief The window that its server gives to each new stream. */
	u32 peer_initial_window_size;
	/** @internal @brief The largest frame that its server takes. */
	u32 peer_max_frame_size;
	/** @internal @brief The largest header list that its server takes. */
	u32 peer_max_header_list_size;

	/** @internal @brief The bytes of DATA that its server takes. */
	i64 send_window;
	/** @internal @brief The bytes of DATA that its server can send. */
	i64 receive_window;
	/** @internal @brief The bytes that arrived and that no WINDOW_UPDATE gave back. */
	size_t unacknowledged;

	/** @internal @brief The header block that did not end. */
	HttpClientBytes block;
	/** @internal @brief The stream of the block, 0 without one. */
	u32 block_stream_id;
	/** @internal @brief The block ends its stream. */
	bool block_ends;

	/** @internal @brief The header blocks that can still arrive for streams that were cancelled. */
	u64 late_blocks;
	/** @internal @brief The bytes of DATA that can still arrive for them. */
	u64 late_data;
	/** @internal @brief The empty DATA frames that can still end them. */
	u64 late_ends;
	/** @internal @brief The RST_STREAM frames that do not count: one for each stream. */
	u64 free_resets;

	/** @internal @brief The bytes that the backend has: they do not change until all of them were sent. */
	HttpClientBytes sending;
	/** @internal @brief The bytes of #sending that were sent. */
	size_t sent;
	/** @internal @brief The frames that go next. */
	HttpClientBytes waiting;
	/** @internal @brief Every byte that was written. */
	u64 n_written;
	/** @internal @brief Every byte that was sent. */
	u64 n_sent;
	/** @internal @brief Every byte that arrived. */
	u64 n_received;

	/** @internal @brief The SETTINGS of its server arrived. */
	bool settings_received;
	/** @internal @brief Its server took the SETTINGS of the client. */
	bool settings_acknowledged;
	/** @internal @brief It takes no more requests: a GOAWAY arrived, or no ids are left. */
	bool draining;
	/** @internal @brief A GOAWAY arrived. */
	bool goaway;
	/** @internal @brief The last stream of the last GOAWAY. */
	u32 goaway_last_id;
	/** @internal @brief It ended, by an error of its server or without memory: only its last frames are left. */
	bool failed;
	/** @internal @brief The error that it ended with. */
	Http2Error error;

};

/**
 * @internal
 * @brief A destination of the requests of a loop of a client with a limit of connections
 * (cerver_http_client_set_max_connections ()): its places and the requests that wait for one.
 *
 * A place belongs to one owner at a time: to the request that is about to open a connection (while its address is
 * looked for, and between two connections of a request that is sent again), and to its connection from the moment
 * that it exists until its socket is closed, also while it is kept. Only the thread of the loop of its pool uses it,
 * and it is released when it has no places taken and no requests.
 *
 * Its key is the destination as the requests write it (struct _CerverHttpClientRequest): what tells two
 * destinations apart goes there.
 *
 * @since 3.0b-19
 */
typedef struct HttpClientDestination {

	/** @internal @brief Its key: the destination of its requests and of its connections. */
	char destination[HTTP_CLIENT_DESTINATION_SIZE];
	/** @internal @brief Its pool. */
	struct HttpClientPool *pool;
	/** @internal @brief The places that are taken: the ones of its connections and of its requests. */
	unsigned int open;
	/** @internal @brief The request that waits for a place since before the others, NULL without one. */
	struct _CerverHttpClientRequest *first;
	/** @internal @brief The request that waited last, NULL without one. */
	struct _CerverHttpClientRequest *last;
	/**
	 * @internal
	 * @brief The last one that went back to its place between the ones that wait, NULL without one.
	 *
	 * @since 3.0b-26
	 */
	struct _CerverHttpClientRequest *back;
	/** @internal @brief The requests that wait. */
	unsigned int n_waiting;
	/**
	 * @internal
	 * @brief Its requests are being served: a place that is left meanwhile is given by that same pass, and the
	 * destination is not released until it ends.
	 */
	bool waking;
	/**
	 * @internal
	 * @brief Its connections that speak HTTP/2.
	 *
	 * @since 3.0b-26
	 */
	HttpClientConnection *sessions;
	/**
	 * @internal
	 * @brief The connections of HTTP/2 that are being opened, until the SETTINGS of their server arrive.
	 *
	 * @since 3.0b-26
	 */
	unsigned int n_starting;
	/**
	 * @internal
	 * @brief Its server sent its SETTINGS once: #known_streams has a value.
	 *
	 * @since 3.0b-26
	 */
	bool streams_known;
	/**
	 * @internal
	 * @brief The streams that a connection of it took the last time, 0 for a server that takes none.
	 *
	 * @since 3.0b-26
	 */
	u32 known_streams;
	/**
	 * @internal
	 * @brief The requests that its server processed in the last connection that it ended with others left, at least 1;
	 * 0 when it ended none, or when another one went on.
	 *
	 * @since 3.0b-26
	 */
	u32 processed;
	/**
	 * @internal
	 * @brief The protocol of its requests and of the connections that it opens. The one of a destination whose
	 * server chooses (HttpClientPool#protocols) is HTTP/2 until a connection of it says otherwise: one connection is
	 * opened and the requests wait for it, like for one of HTTP/2 whose SETTINGS did not arrive.
	 *
	 * @since 3.0b-41
	 */
	CerverHttpClientProtocol protocol;

	/** @internal @brief The next destination of its pool. */
	struct HttpClientDestination *next;

} HttpClientDestination;

/**
 * @internal
 * @brief The bytes of the body of a request that is written in pieces that wait at most to be sent; a piece that is
 * bigger waits alone.
 *
 * @since 3.0b-41
 */
#define HTTP_CLIENT_PARTS_LIMIT					(1 << 16)

/** @internal @brief The bytes before the ones of a piece, for the size of its chunk and its line break. @since 3.0b-41 */
#define HTTP_CLIENT_PARTS_START					((sizeof (size_t) * 2) + 2)

/** @internal @brief The bytes after the ones of a piece, for the end of its chunk and the last chunk. @since 3.0b-41 */
#define HTTP_CLIENT_PARTS_END					(sizeof ("\r\n0\r\n\r\n") - 1)

/**
 * @internal
 * @brief Bytes of the body of a request, with room for a chunk around them (#HTTP_CLIENT_PARTS_START,
 * #HTTP_CLIENT_PARTS_END).
 *
 * @since 3.0b-41
 */
typedef struct HttpClientPart {

	/** @internal @brief The memory: the bytes of the body start after #HTTP_CLIENT_PARTS_START. */
	char *bytes;
	/** @internal @brief The bytes of the body. */
	size_t length;
	/** @internal @brief The bytes that #bytes takes. */
	size_t capacity;

} HttpClientPart;

/**
 * @internal
 * @brief The body of a request that is written in pieces (cerver_http_client_request_set_body_stream ()). Any thread
 * adds to #waiting and its loop sends #flowing: they change places when all of it was sent.
 *
 * @since 3.0b-41
 */
typedef struct HttpClientParts {

	/** @internal @brief The request has a body in pieces; it does not change after it is sent. */
	bool used;
	/** @internal @brief The bytes that its head says, SIZE_MAX when they are not known. */
	size_t promised;
	/** @internal @brief Called by its loop when nothing waits, after a write that did not fit; it can be NULL. */
	void (*on_drained) (void *data);

	/** @internal @brief The bytes that were written and that its loop did not take; with the mutex of the request. */
	HttpClientPart waiting;
	/** @internal @brief Every byte that was written; with the mutex. */
	size_t written;
	/** @internal @brief The bytes that were written and not sent; with the mutex. */
	size_t unsent;
	/** @internal @brief Nothing more is written; with the mutex. */
	bool ended;
	/** @internal @brief A write did not fit: #on_drained is called when nothing waits; with the mutex. */
	bool full;

	/** @internal @brief The bytes that are being sent; only its loop uses it, as the ones that follow. */
	HttpClientPart flowing;
	/** @internal @brief The bytes of #flowing that HTTP/2 put in frames. */
	size_t offset;
	/** @internal @brief Every byte that its loop took. */
	size_t flowed;
	/** @internal @brief Its loop took a part of the body, or its end: the request is not sent again. */
	bool taken;
	/** @internal @brief The end of the body was taken. */
	bool finished;

} HttpClientParts;

/**
 * @internal
 * @brief The bytes of a Host header: its host, its brackets, its port and its end.
 *
 * @since 3.0b-42
 */
#define HTTP_CLIENT_HOST_HEADER_SIZE			(HTTP_CLIENT_HOST_SIZE + 16)

/**
 * @internal
 * @brief A header that was added to a request, its bytes are the ones of the request.
 *
 * @since 3.0b-42
 */
typedef struct HttpClientHeader {

	const char *name;
	size_t name_length;

	const char *value;
	size_t value_length;

} HttpClientHeader;

/**
 * @internal
 * @brief What other threads ask the loop of a request to do, as bits (http_client_request_ask ()).
 *
 * @since 3.0b-41
 */
typedef enum HttpClientAsk {

	/** @internal @brief It was sent. */
	HTTP_CLIENT_ASK_START		= 1 << 0,
	/** @internal @brief The thread that looked for the address of its host ended. */
	HTTP_CLIENT_ASK_RESOLVED	= 1 << 1,
	/** @internal @brief It goes on after a pause. */
	HTTP_CLIENT_ASK_RESUME		= 1 << 2,
	/** @internal @brief Its body has more bytes, or its end. */
	HTTP_CLIENT_ASK_WRITE		= 1 << 3,
	/** @internal @brief Its body is not the one that its head said. */
	HTTP_CLIENT_ASK_BROKEN		= 1 << 4,
	/** @internal @brief It is cancelled. */
	HTTP_CLIENT_ASK_CANCEL		= 1 << 5,
	/** @internal @brief It goes on where its response said. @since 3.0b-42 */
	HTTP_CLIENT_ASK_FOLLOW		= 1 << 6

} HttpClientAsk;

/**
 * @internal
 * @brief The times that a request is sent again at most, whatever its servers say.
 *
 * @since 3.0b-26
 */
#define HTTP_CLIENT_REPEATS						128

/**
 * @internal
 * @brief The connections of a client that an event loop keeps for its next requests, and the message that
 * closes them when their client is deleted.
 */
typedef struct HttpClientPool {

	/** @internal @brief Gives the pool to its loop to close its connections; the first member. */
	EventSource source;
	/** @internal @brief The client. */
	struct _CerverHttpClient *client;
	/** @internal @brief The loop of the pool, set by the first request that it handles. */
	EventLoop *loop;
	/** @internal @brief The connection that was kept last. */
	HttpClientConnection *idle;
	/** @internal @brief The connections in #idle. */
	unsigned int n_idle;
	/**
	 * @internal
	 * @brief The addresses of the hosts of the last requests of the loop; only the loop uses them.
	 *
	 * @since 3.0b-14
	 */
	HttpClientDnsEntry dns[HTTP_CLIENT_DNS_CACHE_SIZE];
	/**
	 * @internal
	 * @brief The requests that have a thread that looks for their host, one for each host and port; only the loop
	 * uses them.
	 *
	 * @since 3.0b-41
	 */
	struct _CerverHttpClientRequest *resolving;
	/**
	 * @internal
	 * @brief The entry of #dns that the next host takes when it has none.
	 *
	 * @since 3.0b-14
	 */
	unsigned int dns_next;
	/**
	 * @internal
	 * @brief The destinations of the loop that have a place taken or a request that waits, NULL without one; only
	 * the loop uses them.
	 *
	 * @since 3.0b-19
	 */
	HttpClientDestination *destinations;

	/**
	 * @internal
	 * @brief The connections of HTTP/2 that something happened to: they are settled when the call of the loop ends.
	 *
	 * @since 3.0b-26
	 */
	HttpClientConnection *dirty;
	/**
	 * @internal
	 * @brief The requests of HTTP/2 that the loop took: each one has its number, that is its place when it waits.
	 *
	 * @since 3.0b-26
	 */
	u64 n_arrivals;
	/**
	 * @internal
	 * @brief The destinations of TLS whose server chose HTTP/1.1 the last time, empty for an entry that is not used:
	 * their next requests do not wait for one connection. A destination that is not here is taken as one of HTTP/2.
	 *
	 * @since 3.0b-41
	 */
	char protocols[HTTP_CLIENT_PROTOCOLS_SIZE][HTTP_CLIENT_DESTINATION_SIZE];
	/**
	 * @internal
	 * @brief The entry of #protocols that the next destination takes.
	 *
	 * @since 3.0b-41
	 */
	unsigned int protocols_next;
	/**
	 * @internal
	 * @brief Whether the pool was given to its loop to be closed, a value of HttpClientPoolState; atomic: the
	 * thread that deletes the client waits until the loop does not use the pool anymore.
	 */
	unsigned int state;

} HttpClientPool;

/** @internal @brief What the end of its client did to a pool. */
typedef enum HttpClientPoolState {

	/** @internal @brief Its client goes on. */
	HTTP_CLIENT_POOL_STATE_OPEN			= 0,
	/** @internal @brief It was given to its loop, that closes the connections that it keeps. */
	HTTP_CLIENT_POOL_STATE_CLOSING		= 1,
	/** @internal @brief Its loop closed its connections and does not use it anymore. */
	HTTP_CLIENT_POOL_STATE_CLOSED		= 2

} HttpClientPoolState;

/** @internal @brief Where a request is. */
typedef enum HttpClientState {

	/** @internal @brief It has not been sent. */
	HTTP_CLIENT_STATE_NONE				= 0,
	/** @internal @brief It is in the queue of its loop. */
	HTTP_CLIENT_STATE_GIVEN				= 1,
	/** @internal @brief A thread looks for the address of its host. */
	HTTP_CLIENT_STATE_RESOLVE			= 2,
	/** @internal @brief Its connection is connecting. */
	HTTP_CLIENT_STATE_CONNECT			= 3,
	/** @internal @brief Its bytes are being sent and its response is being read. */
	HTTP_CLIENT_STATE_EXCHANGE			= 4,
	/** @internal @brief It ended: its response is complete or it has an error. */
	HTTP_CLIENT_STATE_DONE				= 5,
	/**
	 * @internal
	 * @brief It waits for a place of its destination, in the queue of it.
	 *
	 * @since 3.0b-19
	 */
	HTTP_CLIENT_STATE_WAIT				= 6,
	/**
	 * @internal
	 * @brief Its server refused it: it waits a moment to be sent again.
	 *
	 * @since 3.0b-26
	 */
	HTTP_CLIENT_STATE_PAUSE				= 7

} HttpClientState;

/**
 * @internal
 * @brief The response of a request, in the memory of its request.
 */
struct _CerverHttpClientResponse {

	/** @internal @brief Why the request failed, #CERVER_HTTP_CLIENT_ERROR_NONE for a complete response. */
	CerverHttpClientError error;
	/** @internal @brief The errno of the system call that failed, or the code of getaddrinfo (); 0 without one. */
	int error_code;

	/** @internal @brief The protocol of its request. */
	CerverHttpClientProtocol protocol;

	/** @internal @brief The parser of the response. */
	CerverHttpParser parser;
	/** @internal @brief The fields of the head of the response. */
	CerverHttpField fields[HTTP_CLIENT_FIELDS];

	/** @internal @brief The bytes of the head, that its spans point to; the values of its fields end with a '\0'. */
	char *head;
	/** @internal @brief The bytes in #head. */
	size_t head_length;
	/** @internal @brief The bytes that #head takes. */
	size_t head_capacity;
	/** @internal @brief The head is complete: its status and its fields can be read. */
	bool head_complete;

	/** @internal @brief The body, without its transfer coding; it ends with a '\0'. */
	char *body;
	/** @internal @brief The bytes in #body, without its end. */
	size_t body_length;
	/** @internal @brief The bytes that #body takes. */
	size_t body_capacity;

	/** @internal @brief Bytes of the response were read: a request that failed before them can be sent again. */
	bool started;
	/** @internal @brief The message is complete. */
	bool complete;
	/** @internal @brief Bytes arrived after the end of the message: nobody asked for them, its connection is not kept. */
	bool exceeded;
	/** @internal @brief Its server ended the connection. */
	bool ended;

	/** @internal @brief Decompresses the body, NULL for one that is taken as it is. @since 3.0b-42 */
	struct CerverGzipInflate *gzip;
	/** @internal @brief Bytes of the body were given to #gzip. @since 3.0b-42 */
	bool gzip_started;
	/** @internal @brief The last member of #gzip is complete. @since 3.0b-42 */
	bool gzip_ended;

};

/**
 * @internal
 * @brief A request of a client.
 */
struct _CerverHttpClientRequest {

	/** @internal @brief Gives the request to its loop, and its timer; the first member. */
	EventSource source;
	/** @internal @brief The client. */
	struct _CerverHttpClient *client;

	/** @internal @brief The method. */
	CerverHttpMethod method;
	/** @internal @brief The host of its url, without the brackets of an IPv6. */
	char host[HTTP_CLIENT_HOST_SIZE];
	/** @internal @brief Its host came in brackets: it is written like that in its Host header. */
	bool ipv6;
	/**
	 * @internal
	 * @brief The value of its Host header when it is not the one of its url, a copy; NULL without one.
	 *
	 * @since 3.0b-43
	 */
	char *host_header;
	/** @internal @brief The port of its url. */
	u16 port;
	/** @internal @brief Its url is one of `https://`: its connection speaks TLS. @since 3.0b-41 */
	bool secure;
	/**
	 * @internal
	 * @brief The server of its destination chooses its protocol, in the handshake of TLS of each connection.
	 *
	 * @since 3.0b-41
	 */
	bool negotiated;
	/**
	 * @internal
	 * @brief Its scheme when it is the one of TLS, its host and its port: the requests of the same destination share
	 * the connections that are kept.
	 */
	char destination[HTTP_CLIENT_DESTINATION_SIZE];
	/** @internal @brief The addresses of its host, in the order that they are tried. */
	HttpClientAddress addresses[HTTP_CLIENT_ADDRESSES];
	/** @internal @brief The addresses in #addresses, 0 until they are known. */
	unsigned int n_addresses;
	/** @internal @brief The address that its next connection connects to: the next one after each one that failed. */
	unsigned int next_address;
	/** @internal @brief What getaddrinfo () returned for its host, 0 when it found its addresses. */
	int resolve_code;
	/**
	 * @internal
	 * @brief The requests that wait for the addresses that this one looks for, the last one that came first.
	 *
	 * @since 3.0b-41
	 */
	struct _CerverHttpClientRequest *resolve_waiters;
	/**
	 * @internal
	 * @brief The next one of the list that it is in: the ones of #resolve_waiters, or the ones of its pool that look
	 * for a host.
	 *
	 * @since 3.0b-41
	 */
	struct _CerverHttpClientRequest *resolve_next;

	/** @internal @brief The target of its request line: the path and the query of its url. */
	char *target;
	/** @internal @brief The lines of the headers that were added, each one with its line break. */
	char *headers;
	/** @internal @brief The bytes in #headers. */
	size_t headers_length;
	/** @internal @brief The bytes that #headers takes. */
	size_t headers_capacity;
	/** @internal @brief The value of its Content-Type, a copy; NULL without one. */
	char *content_type;
	/** @internal @brief The body of the request, a copy; NULL without one. */
	char *body;
	/** @internal @brief The bytes of #body. */
	size_t body_length;
	/** @internal @brief The request has a body, that can be empty: its Content-Length is sent. */
	bool has_body;

	/** @internal @brief The bytes that are sent: the head and, after it, the body; written when the request is sent. */
	char *output;
	/**
	 * @internal
	 * @brief What is being sent in HTTP/1.1: #output, and then each part of a body in pieces (#parts).
	 *
	 * @since 3.0b-41
	 */
	const char *sending;
	/** @internal @brief The bytes in #sending. */
	size_t output_length;
	/** @internal @brief The bytes of #sending that were sent. */
	size_t sent;
	/** @internal @brief The bytes of #sending that the TLS of its connection took, sent or not. @since 3.0b-41 */
	size_t encrypted;

	/** @internal @brief The milliseconds that the request has, 0 for the ones of its client. */
	u64 timeout;

	/** @internal @brief Called with the response; NULL for a request that its caller waits for. */
	CerverHttpClientHandler handler;
	/** @internal @brief Passed to #handler, #on_head, #on_body and HttpClientParts#on_drained. */
	void *data;
	/** @internal @brief Called with the head of the response, NULL without one. @since 3.0b-41 */
	CerverHttpClientHead on_head;
	/** @internal @brief Called with each piece of the body of the response; NULL to keep it in memory. @since 3.0b-41 */
	CerverHttpClientBody on_body;
	/** @internal @brief The body of the request when it is written in pieces. @since 3.0b-41 */
	HttpClientParts parts;

	/**
	 * @internal
	 * @brief The ones that can use the request: who created it, that gives its reference to its client when it is
	 * sent, and each cerver_http_client_request_reference (); atomic.
	 *
	 * @since 3.0b-41
	 */
	unsigned int references;
	/** @internal @brief What its loop was asked for and did not see, #HttpClientAsk; with #mutex. @since 3.0b-41 */
	unsigned int asked;
	/** @internal @brief It has a loop: what is asked before waits for its start; with #mutex. @since 3.0b-41 */
	bool started;
	/** @internal @brief It is in the queue of its loop, that a source is in once; with #mutex. @since 3.0b-41 */
	bool given;
	/** @internal @brief Its loop left it: nothing that is asked is done; with #mutex. @since 3.0b-41 */
	bool gone;
	/** @internal @brief It was cancelled; atomic: its loop looks at it after each call to a handler. @since 3.0b-41 */
	bool cancelled;
	/** @internal @brief Its response is not read; atomic, changed with #mutex when it goes on. @since 3.0b-41 */
	bool paused;
	/** @internal @brief The reads of its connection stopped because of a pause; only its loop uses it. @since 3.0b-41 */
	bool stalled;
	/**
	 * @internal
	 * @brief The milliseconds that it can be without activity when it goes in pieces, 0 for one with a time in total.
	 *
	 * @since 3.0b-41
	 */
	u64 inactivity;

	/** @internal @brief Its caller waits for it (cerver_http_client_request_perform ()). */
	bool blocking;
	/** @internal @brief Protects #finished, what is asked and what is written. */
	pthread_mutex_t mutex;
	/** @internal @brief Told when the request is finished. */
	pthread_cond_t condition;
	/** @internal @brief The loop does not use the request anymore. */
	bool finished;

	/** @internal @brief Where the request is. */
	HttpClientState state;
	/** @internal @brief Its connection, NULL without one. */
	HttpClientConnection *connection;
	/** @internal @brief It was sent again in a new connection: the one that it took had been closed by its server. */
	bool retried;
	/** @internal @brief Its handler was called, or its error was set for its caller. */
	bool completed;
	/**
	 * @internal
	 * @brief The milliseconds of the clock of its loop when its time ends, 0 without a limit. One with #inactivity
	 * moves it with each piece, and its timer finds it out when it expires.
	 */
	u64 deadline;

	/**
	 * @internal
	 * @brief The place of its destination that it has, to open a connection; NULL without one.
	 *
	 * @since 3.0b-19
	 */
	HttpClientDestination *place;
	/**
	 * @internal
	 * @brief The destination whose queue it is in, NULL when it does not wait.
	 *
	 * @since 3.0b-19
	 */
	HttpClientDestination *queue;
	/**
	 * @internal
	 * @brief Its time ended while it waited in #queue for a connection of the ones that its client allows, and in HTTP/2
	 * none was being opened.
	 *
	 * @since 3.0b-43
	 */
	bool only_waited;
	/**
	 * @internal
	 * @brief The request that waits after it in #queue.
	 *
	 * @since 3.0b-19
	 */
	struct _CerverHttpClientRequest *next_waiting;
	/**
	 * @internal
	 * @brief The request that waits before it in #queue.
	 *
	 * @since 3.0b-19
	 */
	struct _CerverHttpClientRequest *previous_waiting;

	/**
	 * @internal
	 * @brief Its stream, in an HTTP/2 connection.
	 *
	 * @since 3.0b-26
	 */
	HttpClientStream stream;
	/**
	 * @internal
	 * @brief It has the mark of a connection that is being opened, see HttpClientDestination#n_starting.
	 *
	 * @since 3.0b-26
	 */
	bool starting;
	/**
	 * @internal
	 * @brief The times that it was sent again because its server did not process it.
	 *
	 * @since 3.0b-26
	 */
	unsigned int n_repeats;
	/**
	 * @internal
	 * @brief Its number between the requests of HTTP/2 of its loop, from 1; it keeps it when it is sent again.
	 *
	 * @since 3.0b-26
	 */
	u64 arrival;
	/**
	 * @internal
	 * @brief The ones of #n_repeats after a server that refused it, or that processed nothing in its connection.
	 *
	 * @since 3.0b-26
	 */
	unsigned int n_refusals;

	/** @internal @brief It asked for a body with gzip. @since 3.0b-42 */
	bool gzip;
	/**
	 * @internal
	 * @brief Where it goes when its response ends, that is a redirection whose body is thrown away; NULL otherwise.
	 * It is a request that is never sent, only its url and its method are used.
	 *
	 * @since 3.0b-42
	 */
	struct _CerverHttpClientRequest *next;
	/** @internal @brief The bytes of the body of the redirection that were thrown away. @since 3.0b-42 */
	size_t skipped;
	/** @internal @brief The redirections that it followed. @since 3.0b-42 */
	unsigned int n_redirects;

	/** @internal @brief Its response. */
	struct _CerverHttpClientResponse response;

};

/**
 * @internal
 * @brief The times of a connection that speaks HTTP/2: its timer has the first one.
 *
 * @since 3.0b-26
 */
typedef enum HttpClientDeadline {

	/** @internal @brief The SETTINGS of its server, and its answer to the ones of the client. */
	HTTP_CLIENT_DEADLINE_SETTINGS	= 0,
	/** @internal @brief The answer to a PING, of a connection that can be dead. */
	HTTP_CLIENT_DEADLINE_ANSWER		= 1,
	/** @internal @brief What is left to read after it could not send. */
	HTTP_CLIENT_DEADLINE_READ		= 2,
	/** @internal @brief Its last frames. */
	HTTP_CLIENT_DEADLINE_FLUSH		= 3,
	/** @internal @brief The time that it is kept without requests. */
	HTTP_CLIENT_DEADLINE_IDLE		= 4,

	/** @internal @brief It has a limit because its server ended another one early, and it did not end this one. */
	HTTP_CLIENT_DEADLINE_CAREFUL	= 5,

	/** @internal @brief How many. */
	HTTP_CLIENT_DEADLINES			= 6

} HttpClientDeadline;

/**
 * @internal
 * @brief A connection of a client to a destination.
 */
struct HttpClientConnection {

	/** @internal @brief Its socket and the timer of the time that it is kept; the first member. */
	EventSource source;
	/** @internal @brief The client. */
	struct _CerverHttpClient *client;
	/** @internal @brief The pool of its loop, NULL when its loop keeps no connections of its client. */
	HttpClientPool *pool;
	/** @internal @brief The destination that it is connected to. */
	char destination[HTTP_CLIENT_DESTINATION_SIZE];
	/**
	 * @internal
	 * @brief The place of its destination that it has, until its socket is closed; NULL for a connection that was
	 * opened without a limit, or whose request took its place back to open another one.
	 *
	 * @since 3.0b-19
	 */
	HttpClientDestination *place;

	/** @internal @brief The request that it serves, NULL while it is kept. */
	struct _CerverHttpClientRequest *request;
	/** @internal @brief It served a request before the current one. */
	bool reused;
	/** @internal @brief It is connected. */
	bool connected;
	/** @internal @brief It is being closed: it waits for the end of the operations of its socket. */
	bool closing;
	/**
	 * @internal
	 * @brief A request that left it with a send that did not end: the backend can still read its bytes, so it keeps a
	 * reference until its socket has no operations.
	 *
	 * @since 3.0b-41
	 */
	struct _CerverHttpClientRequest *sending;
	/** @internal @brief The bytes of that send, when its request goes on with other ones. @since 3.0b-42 */
	char *output;

	/** @internal @brief The next connection that its pool keeps. */
	HttpClientConnection *next;
	/** @internal @brief The previous connection that its pool keeps. */
	HttpClientConnection *previous;
	/** @internal @brief It is in the list of its pool. */
	bool idle;

	/**
	 * @internal
	 * @brief Its HTTP/2, NULL for HTTP/1.1 and before it connects. #next and #previous are then the ones of
	 * HttpClientDestination#sessions.
	 *
	 * @since 3.0b-26
	 */
	HttpClientSession *session;
	/** @internal @brief See HttpClientDestination#n_starting. @since 3.0b-26 */
	bool starting;
	/** @internal @brief It is in HttpClientPool#dirty. @since 3.0b-26 */
	bool dirty;
	/** @internal @brief The next one of HttpClientPool#dirty. @since 3.0b-26 */
	HttpClientConnection *next_dirty;
	/** @internal @brief Nothing arrived for a request whose time ended: it takes no more until something does. @since 3.0b-26 */
	bool suspect;
	/** @internal @brief It could not send: it only reads what its server already sent. @since 3.0b-26 */
	bool mute;
	/** @internal @brief The error of the send that failed. @since 3.0b-26 */
	int mute_code;
	/** @internal @brief Its socket ended, or its server does not answer: it is closed at once. @since 3.0b-26 */
	bool over;
	/** @internal @brief It is closed when its last frames were sent. @since 3.0b-26 */
	bool flushing;
	/** @internal @brief The milliseconds of the loop of each time, 0 without it. @since 3.0b-26 */
	u64 deadlines[HTTP_CLIENT_DEADLINES];

	/** @internal @brief Its TLS, NULL for a connection in clear text. @since 3.0b-41 */
	struct _TlsConnection *tls;
	/** @internal @brief The handshake of its TLS ended: it carries the bytes of its requests. @since 3.0b-41 */
	bool secured;
	/** @internal @brief Its socket ended: nothing more is read from it. @since 3.0b-41 */
	bool ended;
	/**
	 * @internal
	 * @brief The bytes that its session gave to send that its TLS took and that were not sent whole yet.
	 *
	 * @since 3.0b-41
	 */
	size_t encrypted;
	/** @internal @brief The milliseconds of the loop when it must be connected, with its handshake. @since 3.0b-41 */
	u64 connect_deadline;
	/**
	 * @internal
	 * @brief What its TLS decrypted is being read: when it is closed meanwhile, it is released at the end of the read.
	 *
	 * @since 3.0b-41
	 */
	bool reading;
	/** @internal @brief It was closed while #reading, and its socket has no operations. @since 3.0b-41 */
	bool released;

};

/**
 * @internal
 * @brief The bit of _CerverHttpClient::http2 of a client that had a request: its protocol does not change anymore.
 *
 * @since 3.0b-26
 */
#define HTTP_CLIENT_HTTP2_FIXED					(1U << 8)

/**
 * @internal
 * @brief An HTTP client.
 */
struct _CerverHttpClient {

	/** @internal @brief The HTTP cerver whose event loops run its requests, NULL for a client with its own loop. */
	CerverHttp *http_cerver;

	/** @internal @brief Its own loop, NULL for the client of a cerver. */
	EventLoop *loop;
	/** @internal @brief The thread of #loop. */
	pthread_t thread;
	/** @internal @brief #thread was created. */
	bool started;

	/** @internal @brief The milliseconds that a connection has to connect. */
	u64 connect_timeout;
	/** @internal @brief The milliseconds that a request has, from the moment it is sent until its response is complete. */
	u64 request_timeout;
	/**
	 * @internal
	 * @brief The longest of the request timeouts of the requests that were sent, the one that its end waits for;
	 * atomic.
	 *
	 * @since 3.0b-14
	 */
	u64 longest_timeout;
	/** @internal @brief The milliseconds that a connection is kept without a request. */
	u64 idle_timeout;
	/** @internal @brief The connections that each loop keeps for each destination, 0 keeps none. */
	unsigned int max_idle;
	/**
	 * @internal
	 * @brief The connections that each loop has at most to each destination, 0 without a limit.
	 *
	 * @since 3.0b-19
	 */
	unsigned int max_connections;
	/**
	 * @internal
	 * @brief The requests that wait at most for a place of a destination in each loop, 0 without a limit.
	 *
	 * @since 3.0b-19
	 */
	unsigned int max_waiting;
	/** @internal @brief The bytes that the body of a response has at most. */
	size_t max_response_size;
	/**
	 * @internal
	 * @brief How its connections use HTTP/2, with #HTTP_CLIENT_HTTP2_FIXED since its first request; atomic.
	 *
	 * @since 3.0b-26
	 */
	unsigned int http2;

	/** @internal @brief The pools of its loops, each one in the position of its loop; atomic until it is set. */
	HttpClientPool *pools;
	/** @internal @brief The pools in #pools; atomic. */
	unsigned int n_pools;

	/** @internal @brief The client is being deleted: it takes no more requests; atomic. */
	bool deleting;
	/** @internal @brief The requests that were sent and have not finished; atomic. */
	unsigned int n_requests;
	/** @internal @brief Its connections, also the ones that are being closed; atomic. */
	unsigned int n_alive;
	/**
	 * @internal
	 * @brief The threads that look for the address of a host of its requests: each one uses the loop of its
	 * request, and the client, until it leaves; atomic.
	 */
	unsigned int n_resolving;
	/** @internal @brief The loop of the cerver that takes its next request from a thread that is not a loop; atomic. */
	unsigned int next_loop;

	/** @internal @brief Every connection that it created; atomic. */
	u64 n_connections;
	/** @internal @brief Every request that took a connection that was kept; atomic. */
	u64 n_reused;
	/**
	 * @internal
	 * @brief Every request whose time ended while it waited for a place of its destination; atomic.
	 *
	 * @since 3.0b-19
	 */
	u64 n_waited;

	/** @internal @brief Protects #tls_settings and #tls until the first request. @since 3.0b-41 */
	pthread_mutex_t tls_mutex;
	/** @internal @brief The settings of its TLS, a copy; NULL for the store of the system. @since 3.0b-41 */
	TlsSettings *tls_settings;
	/**
	 * @internal
	 * @brief The context of its TLS, with the sessions of its destinations; NULL until it is made. It does not change
	 * after the first request: the loops read it without the mutex.
	 *
	 * @since 3.0b-41
	 */
	struct CryptoTlsContext *tls;
	/**
	 * @internal
	 * @brief A body that ends with its connection is complete without the close_notify of its server.
	 *
	 * @since 3.0b-41
	 */
	bool unclean_close;
	/** @internal @brief Its requests ask for bodies with gzip, that are decompressed. @since 3.0b-42 */
	bool gzip;
	/** @internal @brief The redirections that each request follows, 0 for none. @since 3.0b-42 */
	unsigned int max_redirects;

};

/**
 * @internal
 * @brief Returns the context of the TLS of a client, that is made the first time with the settings that it has.
 *
 * @param[in,out] client the client
 * @return the context, of the client; NULL when it could not be made, with the reason in the log
 * @since 3.0b-41
 */
CERVER_HIDDEN struct CryptoTlsContext *http_client_tls_context (struct _CerverHttpClient *client);

/**
 * @internal
 * @brief Gives a request to an event loop of its client.
 *
 * @param[in,out] request the request, with its bytes ready
 * @retval 0 the request was given: its loop calls its handler, or wakes its caller up
 * @retval 1 the client is being deleted, or its cerver is not running
 */
CERVER_HIDDEN u8 http_client_request_give (struct _CerverHttpClientRequest *request);

/** @internal @brief The bytes of a response were read, and it needs more (http_client_response_read ()). */
#define HTTP_CLIENT_READ_MORE					0
/** @internal @brief The response is complete. */
#define HTTP_CLIENT_READ_COMPLETE				1
/** @internal @brief The response failed: its error says why. */
#define HTTP_CLIENT_READ_FAILED					2

/**
 * @internal
 * @brief Starts the response of a request: its parser, that takes no body for the response of a HEAD.
 *
 * @param[in,out] request the request
 * @note A request that is sent starts its response by itself; the tests and the fuzzers that read a response
 * without a connection call it first.
 */
CERVER_PRIVATE void http_client_response_start (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Reads bytes of the response of a request, like the ones that its connection receives: the head (also
 * the informational ones before it) and the body, with the limits of its client.
 *
 * @param[in,out] request the request, after http_client_response_start ()
 * @param[in] data the bytes
 * @param[in] length how many
 * @retval HTTP_CLIENT_READ_MORE the response needs more bytes
 * @retval HTTP_CLIENT_READ_COMPLETE the response is complete
 * @retval HTTP_CLIENT_READ_FAILED the response is not valid, it is over a limit or there is no memory: its error
 * was set
 * @note For the tests and the fuzzers: a request that is sent reads its response from its connection.
 */
CERVER_PRIVATE unsigned int http_client_response_read (
	struct _CerverHttpClientRequest *request, const char *data, const size_t length
);

/**
 * @internal
 * @brief Releases a request and what it has.
 *
 * @param[in] request the request, that no loop uses
 */
CERVER_HIDDEN void http_client_request_free (struct _CerverHttpClientRequest *request);

/** @internal @brief Releases what a response has, it does not clean it. @since 3.0b-42 */
CERVER_HIDDEN void http_client_response_end (struct _CerverHttpClientResponse *response);

/** @internal @brief Sets why a request fails, before it is ended. @since 3.0b-42 */
CERVER_HIDDEN void http_client_request_error (
	struct _CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
);

/** @internal @brief Writes the host of a request as in its Host header (#HTTP_CLIENT_HOST_HEADER_SIZE). @since 3.0b-42 */
CERVER_HIDDEN void http_client_request_host_header (const struct _CerverHttpClientRequest *request, char *host);

/**
 * @internal
 * @brief The next line of the headers that were added to a request, whose bytes were checked then.
 *
 * @param[in] request the request
 * @param[in,out] offset where it starts, moved to the next one
 * @param[out] header its name and its value
 * @return whether there was one
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_request_header_next (
	const struct _CerverHttpClientRequest *request, size_t *offset, HttpClientHeader *header
);

/**
 * @internal
 * @brief Chooses the protocol of a request for its url, writes its bytes and starts its response: what is done before
 * its loop sends it, each time that its url is another one.
 *
 * @param[in,out] request the request, without output
 * @retval 0 it can be sent
 * @retval 1 without memory
 * @since 3.0b-42
 */
CERVER_HIDDEN u8 http_client_request_prepare (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Looks at whether the head of a response is a redirection that its request follows, and where to
 * (_CerverHttpClientRequest#next).
 *
 * @param[in,out] request the request, with the head of its response
 * @return false when it was already redirected as many times as its client allows, with its error set
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_redirect_take (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Throws away bytes of the body of a redirection that is followed.
 *
 * @param[in,out] request the request
 * @param[in] length the bytes
 * @return false when there were more than the limit of a response, with its error set
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_redirect_skip (struct _CerverHttpClientRequest *request, const size_t length);

/**
 * @internal
 * @brief Makes a request the one that its redirection says, without a connection and with a new response.
 *
 * @param[in,out] request the request, that left its connection
 * @retval 0 it can be sent
 * @retval 1 without memory
 * @since 3.0b-42
 */
CERVER_PRIVATE u8 http_client_redirect_follow (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Gets ready to decompress the body of a response, when its request asked for it and its head says so.
 *
 * @param[in,out] request the request, with the head of its response
 * @return false without memory, with its error set
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_encoding_begin (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Decompresses bytes of a body and gives its content (http_client_response_plain ()).
 *
 * @param[in,out] request the request, whose response has a decompressor
 * @param[in] piece the compressed bytes
 * @param[in] length how many
 * @return false when the request can not go on, with its error set
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_encoding_piece (
	struct _CerverHttpClientRequest *request, const char *piece, const size_t length
);

/**
 * @internal
 * @brief The body of a response ended: a compressed one has to be complete.
 *
 * @param[in,out] request the request
 * @return false when it is not, with its error set
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_encoding_end (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Sets the Host header of a request, or its `:authority` with HTTP/2, in place of the one of its url. Its
 * connection and the certificate of its server are still the ones of its url.
 *
 * @param[in,out] request a request that was not sent
 * @param[in] host the value, copied; a valid one of another request
 * @param[in] length the bytes of \p host
 * @return false for a value that is empty or too long, or without memory
 * @since 3.0b-43
 */
CERVER_PRIVATE bool http_client_request_set_host (
	struct _CerverHttpClientRequest *request, const char *host, const size_t length
);

/**
 * @internal
 * @brief Asks the loop of a request for something, #HttpClientAsk. It does nothing when its loop left it.
 *
 * @threadsafety Any thread with a reference.
 * @since 3.0b-41
 */
CERVER_HIDDEN void http_client_request_ask (struct _CerverHttpClientRequest *request, const unsigned int asks);

/**
 * @internal
 * @brief A request that was not sent is not going to be: what is written in it fails, and its reference is released.
 *
 * @since 3.0b-41
 */
CERVER_HIDDEN void http_client_request_discard (struct _CerverHttpClientRequest *request);

/** @internal @brief Something of a request in pieces was sent or arrived: its time starts again. @since 3.0b-41 */
CERVER_HIDDEN void http_client_request_active (struct _CerverHttpClientRequest *request, const u64 now);

/** @internal @brief Releases the body in pieces of a request, that has none after it. @since 3.0b-41 */
CERVER_HIDDEN void http_client_parts_end (HttpClientParts *parts);

/**
 * @internal
 * @brief Takes the next bytes of the body of a request of HTTP/1.1, once the ones before were sent.
 *
 * @return false without any: struct _CerverHttpClientRequest::sending does not change
 * @since 3.0b-41
 */
CERVER_PRIVATE bool http_client_parts_next (struct _CerverHttpClientRequest *request);

/** @internal @brief The bytes that http_client_parts_next () took were sent. @since 3.0b-41 */
CERVER_PRIVATE void http_client_parts_sent (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief Returns the next bytes of the body of a request of HTTP/2.
 *
 * @param[in,out] request the request
 * @param[out] length the bytes, 0 without any
 * @param[out] last nothing goes after them
 * @since 3.0b-41
 */
CERVER_HIDDEN const u8 *http_client_parts_peek (
	struct _CerverHttpClientRequest *request, size_t *length, bool *last
);

/** @internal @brief Bytes of http_client_parts_peek () are in a frame, that can be the last one. @since 3.0b-41 */
CERVER_HIDDEN void http_client_parts_framed (
	struct _CerverHttpClientRequest *request, const size_t length, const bool last
);

/** @internal @brief The body in pieces of a request was taken whole: also true for one without it. @since 3.0b-41 */
CERVER_PRIVATE bool http_client_parts_are_done (const HttpClientParts *parts);

/**
 * @internal
 * @brief The head of the response of a request is complete: its handler is called.
 *
 * @return false when it cancelled the request, with the error in the response
 * @since 3.0b-41
 */
CERVER_HIDDEN bool http_client_response_headed (struct _CerverHttpClientRequest *request);

/**
 * @internal
 * @brief A piece of the body of the response of a request: it goes to its handler, or to the memory of the response.
 *
 * @return false when the request ends with it, with the error in the response
 * @since 3.0b-41
 */
CERVER_HIDDEN bool http_client_response_plain (
	struct _CerverHttpClientRequest *request, const char *piece, const size_t length
);

/**
 * @internal
 * @brief Takes bytes of the body of a response as they arrived: they are thrown away in a redirection that is followed,
 * decompressed when they have to be, and given (http_client_response_plain ()).
 *
 * @param[in,out] request the request
 * @param[in] piece the bytes
 * @param[in] length how many, not 0
 * @return false when the request can not go on, with its error set
 * @since 3.0b-42
 */
CERVER_HIDDEN bool http_client_response_piece (
	struct _CerverHttpClientRequest *request, const char *piece, const size_t length
);

/**
 * @internal
 * @brief Makes room for more bytes in a buffer of a response, with their end.
 *
 * @return false without memory
 */
CERVER_HIDDEN bool http_client_buffer_reserve (char **buffer, size_t *capacity, const size_t needed);

/**
 * @internal
 * @brief Adds a piece to the body of the response of a request.
 *
 * @return false when it does not fit or without memory, with the error in the response
 */
CERVER_HIDDEN bool http_client_response_body_add (
	struct _CerverHttpClientRequest *request, const char *piece, const size_t length
);

/**
 * @internal
 * @brief Checks that a request can be sent in HTTP/2 to a server that takes header lists up to a size, before its
 * header block starts: a block that fails in the middle ends its connection.
 *
 * The headers of a connection of HTTP/1.1, that are not sent, are also counted: a request that has them can be
 * refused when it would fit, never the other way.
 *
 * @since 3.0b-26
 */
CERVER_HIDDEN bool http_client_request_is_encodable (
	const struct _CerverHttpClientRequest *request, const size_t max_list_size
);

/**
 * @internal
 * @brief Writes the header block of a request in an encoder.
 *
 * @return 0 on success, 1 without memory: the encoder can not be used anymore
 * @since 3.0b-26
 */
CERVER_HIDDEN u8 http_client_request_encode (
	const struct _CerverHttpClientRequest *request, Http2HpackEncoder *encoder
);

/**
 * @defgroup http_clients_session Session
 * @internal
 * @brief The HTTP/2 of a connection (stream.c). Only the thread of its loop uses it.
 * @{
 */

/** @internal @brief Creates a session with its first frames written, NULL without memory. @since 3.0b-26 */
CERVER_PRIVATE HttpClientSession *http_client_session_create (const u64 now);

/** @internal @brief Releases a session that has no requests. @since 3.0b-26 */
CERVER_PRIVATE void http_client_session_delete (HttpClientSession *session);

/**
 * @internal
 * @brief The streams that a session opened, without two for each one that got its response: what its limit counts
 * after its server ended another connection early.
 *
 * @since 3.0b-26
 */
CERVER_HIDDEN u32 http_client_session_unanswered (const HttpClientSession *session);

/**
 * @internal
 * @brief Returns the requests that a session takes now: only one before the SETTINGS of its server.
 *
 * @since 3.0b-26
 */
CERVER_PRIVATE unsigned int http_client_session_room (const HttpClientSession *session);

/**
 * @internal
 * @brief Opens the stream of a request, in a session with room. One that can not be sent is left in the ended ones.
 *
 * @since 3.0b-26
 */
CERVER_PRIVATE void http_client_session_add (
	HttpClientSession *session, struct _CerverHttpClientRequest *request, const u64 now
);

/**
 * @internal
 * @brief Cancels the stream of a request, active or ended: the request leaves its session at once.
 *
 * @return false when nothing arrived since the request was assigned: its connection can be dead
 * @since 3.0b-26
 */
CERVER_PRIVATE bool http_client_session_cancel (HttpClientSession *session, struct _CerverHttpClientRequest *request);

/** @internal @brief Takes the bytes that arrived. @since 3.0b-26 */
CERVER_PRIVATE void http_client_session_received (
	HttpClientSession *session, const u8 *bytes, const size_t length, const u64 now
);

/**
 * @internal
 * @brief Returns the bytes to send, NULL without any. They do not change until http_client_session_sent () was
 * called for all of them.
 *
 * @since 3.0b-26
 */
CERVER_PRIVATE const u8 *http_client_session_output (HttpClientSession *session, size_t *length);

/** @internal @brief The backend took the bytes of http_client_session_output (). @since 3.0b-26 */
CERVER_PRIVATE void http_client_session_delivered (HttpClientSession *session);

/** @internal @brief The backend sent some of the bytes that it took. @since 3.0b-26 */
CERVER_PRIVATE void http_client_session_sent (HttpClientSession *session, const size_t length);

/** @internal @brief Writes a PING, whose answer says that the connection is alive. @since 3.0b-26 */
CERVER_PRIVATE void http_client_session_ping (HttpClientSession *session);

/** @internal @brief Writes the GOAWAY of a session that the client ends. @since 3.0b-26 */
CERVER_PRIVATE void http_client_session_goaway (HttpClientSession *session);

/**
 * @internal
 * @brief The connection of a session ended: each stream that was not delivered can be sent again, and the others
 * fail with CERVER_HTTP_CLIENT_ERROR_RECEIVE.
 *
 * @since 3.0b-26
 */
CERVER_PRIVATE void http_client_session_closed (HttpClientSession *session, const int code);

/**
 * @internal
 * @brief The stream of a request that was paused goes on: its server gets back the window of what was delivered.
 *
 * @since 3.0b-41
 */
CERVER_HIDDEN void http_client_session_resume (HttpClientSession *session, struct _CerverHttpClientRequest *request);

/** @internal @brief Takes a request whose stream ended, NULL without one. @since 3.0b-26 */
CERVER_PRIVATE struct _CerverHttpClientRequest *http_client_session_take (HttpClientSession *session);

/** @} */

/**
 * @internal
 * @brief The methods of a request as a source of its loop.
 */
CERVER_HIDDEN const EventSourceMethods http_client_request_methods;

/**
 * @internal
 * @brief The methods of a request of a client of HTTP/2 as a source of its loop.
 *
 * @since 3.0b-26
 */
CERVER_HIDDEN const EventSourceMethods http_client_multiplex_request_methods;

/**
 * @internal
 * @brief The methods of a connection as a source of its loop.
 */
CERVER_HIDDEN const EventSourceMethods http_client_connection_methods;

/**
 * @internal
 * @brief The methods of the connections that speak HTTP/2.
 *
 * @since 3.0b-26
 */
CERVER_HIDDEN const EventSourceMethods http_client_multiplex_connection_methods;

/**
 * @internal
 * @brief The methods of the pool of a loop as a source: it closes the connections that it keeps.
 */
CERVER_HIDDEN const EventSourceMethods http_client_pool_methods;

/**
 * @internal
 * @brief The event loops of an HTTP cerver exist: its clients can send their requests.
 *
 * @param[in,out] http_cerver the HTTP cerver, it can be NULL
 */
CERVER_HIDDEN void http_clients_open (CerverHttp *http_cerver);

/**
 * @internal
 * @brief The event loops of an HTTP cerver are about to be released: its clients send no more requests, and the
 * threads that were sending one have left the loops when this returns.
 *
 * @param[in,out] http_cerver the HTTP cerver, it can be NULL
 */
CERVER_HIDDEN void http_clients_close (CerverHttp *http_cerver);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
