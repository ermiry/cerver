#ifndef _CERVER_HTTP_HTTP3_SESSION_H_
#define _CERVER_HTTP_HTTP3_SESSION_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#include "cerver/http/http3/http3.h"
#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _CerverTls;
struct _HttpCerver;
struct _HttpReceive;
struct CerverHttpWebSocket;
struct CerverHttpWebSocketTransport;
struct EventLoop;
struct TlsCertificate;
struct HttpConnection;

struct Http3Server;
struct Http3Listener;

/** @internal @brief A loop of a listener: the owner of its connections of QUIC. */
typedef struct Http3ServerLoop {

	struct Http3Listener *listener;
	struct EventLoop *loop;
	unsigned int id;

} Http3ServerLoop;

/** @internal @brief The bytes of the Alt-Svc of a listener: its port and its seconds are numbers. */
#define HTTP3_ALT_SVC_SIZE					64

/** @internal @brief A listener of a cerver that also takes QUIC. */
typedef struct Http3Listener {

	struct Http3Server *server;
	/** @internal @brief The id of the listener, and its TLS. */
	u32 id;
	struct _CerverTls *tls;
	/** @internal @brief Its sockets; a loop can have a connection before it is here. */
	QuicServer *quic;
	/** @internal @brief One for each loop. */
	Http3ServerLoop *loops;
	/** @internal @brief The value of its Alt-Svc, empty without it. */
	char alt_svc[HTTP3_ALT_SVC_SIZE];
	size_t alt_svc_length;

	struct Http3Listener *next;

} Http3Listener;

/** @internal @brief HTTP/3 in a cerver. */
typedef struct Http3Server {

	/** @internal @brief They do not change once the cerver starts. */
	Http3Settings settings;
	/** @internal @brief Atomic. */
	Http3Stats stats;
	/** @internal @brief The listeners that take it, NULL until the cerver starts. */
	Http3Listener *listeners;

} Http3Server;

/** @internal @brief Opens HTTP/3 in the listeners with TLS, once the loops run: one that fails is only logged. */
CERVER_HIDDEN void http3_server_start (
	const struct _Cerver *cerver, struct EventLoop *const *loops, const unsigned int n_loops
);

/** @internal @brief Releases the listeners, after the loops ended and before they are deleted. */
CERVER_HIDDEN void http3_server_end (const struct _Cerver *cerver);

/** @internal @brief Releases what cerver_http_set_http3 () created. */
CERVER_HIDDEN void http3_server_delete (struct _HttpCerver *http_cerver);

/** @internal @brief The Alt-Svc of the response of a request, NULL without it. */
CERVER_HIDDEN const char *http3_alt_svc (const struct _HttpReceive *http_receive, size_t *length);

/** @internal @brief What a WebSocket asked of its request, as Http2Tunnel. */
typedef struct Http3Tunnel {

	/** @internal @brief The WebSocket, NULL before it starts and after it ends. */
	struct CerverHttpWebSocket *web_socket;
	/** @internal @brief It waits for bytes. */
	bool reads;
	/** @internal @brief What it sends, NULL without it, and the bytes that its stream took. */
	const char *data;
	size_t length;
	size_t taken;

} Http3Tunnel;

/** @internal @brief A request, between its stream of HTTP/3 and the connection without a socket that handles it. */
typedef struct Http3Request {

	struct Http3Session *session;
	/** @internal @brief NULL once its stream ended or was given up. */
	Http3Stream *stream;
	struct HttpConnection *connection;
	Http3Response response;

	/** @internal @brief It has output that was not given to its stream. */
	bool ready;
	/** @internal @brief The bytes that its stream took, the ones when its deadline was armed, and the ones of its session then. */
	u64 sent;
	u64 sent_armed;
	/** @internal @brief The ones when its whole send timeout started: its waits share it, and their progress. */
	u64 sent_started;
	u64 session_armed;
	/** @internal @brief The deadlines in a row that it got because the others had the turns. */
	unsigned int yielded;
	/** @internal @brief The memory of its body, the last time that its loop read it. */
	size_t buffered;
	/** @internal @brief Its body waits because its session keeps too much memory: its client is not late. */
	bool held;
	/** @internal @brief Its client ended it while it could not be told. */
	bool end_waits;
	/** @internal @brief It left its loop: its memory goes back when its session is settled. */
	bool left;

	/** @internal @brief It asked for a WebSocket, and has one of the places of its session. */
	bool tunnels;
	bool tunnel_counted;
	Http3Tunnel tunnel;

	struct Http3Request *next;

} Http3Request;

/** @internal @brief A connection of HTTP/3 of a cerver, with the connection without a socket that carries its requests. */
typedef struct Http3Session {

	Http3Server *server;
	/** @internal @brief The loop of its listener, where its connection of QUIC is. */
	const Http3ServerLoop *place;
	/** @internal @brief NULL once the connection of QUIC ended. */
	QuicConnection *quic;
	Http3Connection *http3;
	struct HttpConnection *carrier;
	Http3Request *requests;
	/** @internal @brief Its requests that are WebSockets. */
	unsigned int n_tunnels;
	/** @internal @brief It takes no more requests, and ends with the last one that it has. */
	bool draining;
	bool settling;
	/** @internal @brief Its cerver stops, and its client does not take what it asked for: its connection ends. */
	bool cut;
	/** @internal @brief The bytes that its requests sent. */
	u64 sent;
	/** @internal @brief The memory of the bodies of its requests. */
	size_t buffered;
	/** @internal @brief Its place between the ones that wait for a pool. */
	EventTurn turns[EVENT_LOOP_LANES_SIZE];
	/** @internal @brief The requests that its client left, and its frames of control, since the time when its window started. */
	u64 window_start;
	unsigned int n_resets;
	u64 control_start;
	bool abuses;
	/** @internal @brief The one of its client, once its connection of QUIC ended: a request can still use it. */
	struct TlsCertificate *certificate;

} Http3Session;

/** @internal @brief Its loop does what it has in the end of this step (http3_session_settle ()). */
CERVER_HIDDEN void http3_request_ask (const Http3Request *request);

/** @internal @brief Its stream is given up: the client is told why. */
CERVER_HIDDEN void http3_request_cancel (Http3Request *request, const Http3Error error);

/** @internal @brief The transport of a WebSocket that is a request of HTTP/3. */
CERVER_HIDDEN const struct CerverHttpWebSocketTransport *http3_tunnel_transport (void);

/** @internal @brief Takes bytes of its client. @return the ones that it takes, the others wait in its stream */
CERVER_HIDDEN size_t http3_tunnel_body (Http3Request *request, const u8 *bytes, const size_t length);

/** @internal @brief Its client ended its side, or left: its WebSocket is told. */
CERVER_HIDDEN void http3_tunnel_ended (Http3Request *request);

/** @internal @brief Gives its stream what its WebSocket sends. */
CERVER_HIDDEN void http3_tunnel_output_run (Http3Request *request);

/** @internal @brief The methods of QuicOwner, whose endpoint owner is a Http3ServerLoop. */
CERVER_HIDDEN void *http3_session_opened (void *owner, QuicConnection *quic);

CERVER_HIDDEN void http3_session_failed (void *owner, const QuicConnection *quic, const bool late);

CERVER_HIDDEN void http3_session_readable (void *owner, QuicConnection *quic);

CERVER_HIDDEN void http3_session_writable (void *owner, QuicConnection *quic);

CERVER_HIDDEN void http3_session_closed (void *owner, const u64 error, const bool application);

/** @internal @brief Reads what arrived, sends what the requests have and releases the ones that ended. */
CERVER_HIDDEN void http3_session_settle (Http3Session *session);

/** @internal @brief Whether a request still uses the carrier. */
CERVER_HIDDEN bool http3_session_has_requests (const Http3Session *session);

/** @internal @brief Whether it already takes no more requests. */
CERVER_HIDDEN bool http3_session_is_draining (const Http3Session *session);

/** @internal @brief Whether one of its requests, that is not a WebSocket, still has a response to send. */
CERVER_HIDDEN bool http3_session_answers (const Http3Session *session);

/** @internal @brief Whether its client did not confirm all that it was sent, or its close is still to be sent. */
CERVER_HIDDEN bool http3_session_lingers (const Http3Session *session);

/** @internal @brief Calls a method with the connection of each request that did not end. */
CERVER_HIDDEN void http3_session_each (Http3Session *session, void (*method) (struct HttpConnection *stream));

/** @internal @brief It takes no more requests, and ends with the last one; http3_session_settle () has to follow. */
CERVER_HIDDEN void http3_session_shutdown (Http3Session *session);

/** @internal @brief Whether a response waits for its client to open the window of its stream, or the one of the connection. */
CERVER_HIDDEN bool http3_session_output_blocked (const Http3Session *session);

/** @internal @brief All that its client added to those windows: it does not change while its client takes nothing. */
CERVER_HIDDEN u64 http3_session_granted (const Http3Session *session);

/** @internal @brief The time that its cerver has to stop is ending: it ends when a response is still being sent. */
CERVER_HIDDEN void http3_session_cut (Http3Session *session);

/** @internal @brief The timer of its carrier expired: its client loses what it does not end, or does not take. */
CERVER_HIDDEN void http3_session_expired (Http3Session *session);

/** @internal @brief The memory of the body of a request changed. */
CERVER_HIDDEN void http3_request_buffered_refresh (Http3Request *request);

/** @internal @brief Releases a session whose carrier is being released. */
CERVER_HIDDEN void http3_session_delete (Http3Session *session);

/** @internal @brief The turn of its connection in a lane, shared by its requests; NULL when they take no turns. */
CERVER_HIDDEN EventTurn *http3_request_turn (Http3Request *request, const unsigned int lane);

/** @internal @brief The priority of the endpoint of a request is used instead of the one of its client. */
CERVER_HIDDEN void http3_request_priority_route (Http3Request *request, const Http2Priority *priority);

/** @internal @brief The urgency of the response of a request, the default one after its stream ended. */
CERVER_HIDDEN u8 http3_request_urgency (const Http3Request *request);

/**
 * @internal
 * @brief The deadline of its output starts: the turns of the others count from here, and so does its own progress when it
 * has its whole send timeout again.
 *
 * @param[in] whole it has its whole send timeout, and not what the waits before left of it
 */
CERVER_PRIVATE void http3_request_deadline_armed (Http3Request *request, const bool whole);

/**
 * @internal
 * @brief The deadline of its output ended.
 *
 * @param[in] thread a thread waits for it, that is not the one of its loop
 * @return true when it gets its time again: its client takes it, or the other requests had the turns
 */
CERVER_PRIVATE bool http3_request_deadline_rearms (Http3Request *request, const bool thread);

/** @internal @brief The response of a request was not sent in its time. */
CERVER_HIDDEN void http3_request_timed_out (Http3Request *request);

/** @internal @brief Whether the response of a request can end as its head said. */
CERVER_HIDDEN bool http3_request_response_is_whole (const Http3Request *request);

#ifdef __cplusplus
}
#endif

#endif
