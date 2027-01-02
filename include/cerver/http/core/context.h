/**
 * @file cerver/http/core/context.h
 * @brief The context of a request: what a handler receives, the views of its values and the types of the handlers.
 */

#ifndef _CERVER_HTTP_CORE_CONTEXT_H_
#define _CERVER_HTTP_CORE_CONTEXT_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _HttpCerver;
struct _HttpEndpoint;
struct _HttpGroup;
struct _HttpReceive;

struct TlsCertificate;

/**
 * @defgroup http_context Context
 * @ingroup http_core
 * @brief The context of a request and the views of its values.
 *
 * A handler receives one context: the functions of cerver/http/requests/request.h read the request from it and
 * the ones of cerver/http/responses/response.h write its response to it. The context belongs to cerver: it is
 * valid until the request ends, and what a handler takes from it (a view, the body, the JSON) ends with it.
 * @{
 */

/**
 * @brief The HTTP of a web cerver: its routes and its settings, see cerver/http/core/http.h.
 *
 * @since 3.0b-12 it replaces the old typedef of struct _HttpCerver, whose fields are not public anymore.
 */
typedef struct _HttpCerver CerverHttp;

/**
 * @brief The context of a request, the only argument of a handler.
 *
 * @since 3.0b-12 it replaces the HttpReceive and the HttpRequest that a handler received.
 */
typedef struct _HttpReceive CerverHttpContext;

/**
 * @brief An endpoint: the handler of a method in a path, see cerver/http/routes/tree.h.
 *
 * @since 3.0b-12 it replaces the old typedef of struct _HttpEndpoint, whose fields are not public anymore.
 */
typedef struct _HttpEndpoint CerverHttpEndpoint;

/**
 * @brief A group of endpoints that share a prefix and their settings, see cerver/http/routes/tree.h.
 *
 * @since 3.0b-12 it replaces the old typedef of struct _HttpGroup, whose fields are not public anymore.
 */
typedef struct _HttpGroup CerverHttpGroup;

/**
 * @brief A value of a request: its bytes and how many they are.
 *
 * The bytes belong to the request and they are valid until it ends; they always end with a '\0' that the length
 * does not count, so a view can be used as a C string. A value that the request does not have is an empty view,
 * with NULL data.
 *
 * @since 3.0b-12
 */
typedef struct CerverHttpView {

	/** @brief The bytes, that end with a '\0'; NULL for a value that the request does not have. */
	const char *data;

	/** @brief The bytes of #data, without its end. */
	size_t length;

} CerverHttpView;

/**
 * @brief Returns whether a view has no value.
 *
 * @param[in] view the view
 * @retval true the request does not have the value (its data is NULL)
 * @retval false it has it, even if it has no bytes
 * @since 3.0b-12
 */
CERVER_EXPORT bool cerver_http_view_is_missing (
	const CerverHttpView view
);

/**
 * @brief Compares a view with a string.
 *
 * @param[in] view the view
 * @param[in] string the string, that ends with '\0'
 * @retval true they have the same bytes
 * @retval false they differ, the view has no value or the string is NULL
 * @since 3.0b-12
 */
CERVER_EXPORT bool cerver_http_view_equals (
	const CerverHttpView view, const char *string
);

/**
 * @brief The handler of a request: it reads the request from its context and writes its response to it.
 *
 * By default it runs in the event loop that read the request, so it must not wait: an endpoint or a group whose
 * handlers wait (they read a database, they call a service) chooses a pool of threads, see cerver/http/core/pool.h.
 *
 * @param[in,out] context the context of the request, valid until the request ends
 * @since 3.0b-12 it replaces HttpHandler, that took a HttpReceive and a HttpRequest.
 */
typedef void (*CerverHttpHandler)(
	CerverHttpContext *context
);

/**
 * @brief The authentication handler of an endpoint with HTTP_ROUTE_AUTH_TYPE_CUSTOM.
 *
 * @param[in,out] context the context of the request
 * @return 0 when the request is authenticated; any other value rejects it, with the response that the handler
 * wrote or with a 401 when it wrote none
 * @since 3.0b-12 it replaces HttpAuthenticationHandler, that took a HttpReceive and a HttpRequest.
 */
typedef unsigned int (*CerverHttpAuthenticationHandler)(
	CerverHttpContext *context
);

/**
 * @brief Returns the cerver of a request.
 *
 * @param[in] context the context of the request
 * @return the cerver, NULL for a NULL context
 * @since 3.0b-12
 */
CERVER_EXPORT struct _Cerver *cerver_http_context_cerver (
	const CerverHttpContext *context
);

/**
 * @brief Returns the HTTP of the cerver of a request.
 *
 * @param[in] context the context of the request
 * @return the HTTP of its cerver, NULL for a NULL context
 * @since 3.0b-12 it replaces http_receive_get_cerver ().
 */
CERVER_EXPORT CerverHttp *cerver_http_context_http (
	const CerverHttpContext *context
);

/**
 * @brief Returns the endpoint that handles a request.
 *
 * @param[in] context the context of the request
 * @return the endpoint; NULL for a request that no endpoint handles (the catch all, a static file) and for a NULL
 * context
 * @since 3.0b-12 it replaces http_receive_get_endpoint ().
 */
CERVER_EXPORT const CerverHttpEndpoint *cerver_http_context_endpoint (
	const CerverHttpContext *context
);

/**
 * @brief Returns the custom data of the endpoint that handles a request: its own or the one that it inherited
 * from its groups.
 *
 * @param[in] context the context of the request
 * @return the custom data, NULL when there is none
 * @since 3.0b-12 it replaces http_receive_get_route_custom_data ().
 */
CERVER_EXPORT const void *cerver_http_context_endpoint_custom_data (
	const CerverHttpContext *context
);

/**
 * @brief Returns the custom data of the HTTP of the cerver of a request.
 *
 * @param[in] context the context of the request
 * @return the custom data, NULL when there is none
 * @since 3.0b-12 it replaces http_receive_get_cerver_custom_data ().
 */
CERVER_EXPORT const void *cerver_http_context_http_custom_data (
	const CerverHttpContext *context
);

/**
 * @brief Returns the methods that the path of a request handles, as the value of an Allow header: only the ones
 * that the listener of the request serves (cerver_http_endpoint_set_listener ()).
 *
 * @param[in] context the context of the request
 * @return the methods separated with ", ", like "GET, HEAD, OPTIONS"; NULL when the path matched no route
 * @since 3.0b-12 it replaces http_receive_get_allow ().
 */
CERVER_EXPORT const char *cerver_http_context_allow (
	const CerverHttpContext *context
);

/**
 * @brief Returns whether the client of a request left: it closed its connection or it stopped answering.
 *
 * It asks the socket, so a handler that works for a long time can stop when nobody waits for its response. A
 * client whose response can not be written anymore is gone too: a send failed, it did not read in time, or its
 * deferred response was not completed before the request timeout.
 *
 * @param[in] context the context of the request
 * @retval true the client is gone
 * @retval false it is still there, or the context is NULL
 * @since 3.0b-12 it replaces http_receive_is_client_gone ().
 */
CERVER_EXPORT bool cerver_http_context_client_is_gone (
	const CerverHttpContext *context
);

/**
 * @brief Returns the descriptor of the socket of the connection of a request.
 *
 * It identifies the connection while the request lasts: no other open connection of the process has it, so it can
 * be part of a name that must not repeat between the requests that are being handled (the folder of an upload).
 *
 * @param[in] context the context of the request
 * @return the descriptor, -1 for a NULL context
 * @warning Only the event loop of the connection reads, writes and closes the socket: a handler must not use the
 * descriptor for anything else than telling its connection apart, and its number is taken by another connection
 * once this one is closed.
 * @since 3.0b-12 it replaces http_receive_get_sock_fd ().
 */
CERVER_EXPORT int cerver_http_context_socket (
	const CerverHttpContext *context
);

/**
 * @brief Returns the listener of the cerver that accepted the connection of a request: the address and the port
 * where its client connected.
 *
 * @param[in] context the context of the request
 * @return the id that cerver_listener_add () gave to the listener; #CERVER_LISTENER_MAIN for the main address of
 * the cerver, the only one of a cerver without added listeners, and for a NULL context
 * @note The listener is of the connection: it is the same in every request of a connection that is kept.
 * @since 3.0b-20
 */
CERVER_EXPORT u32 cerver_http_context_listener (
	const CerverHttpContext *context
);

/**
 * @brief Whether a request came in a connection with the TLS of the cerver.
 *
 * @param[in] context the context of the request
 * @return true with TLS; false in the clear, also when a proxy in front of the cerver ended the TLS of the client
 * @since 3.0b-24
 */
CERVER_EXPORT bool cerver_http_context_is_secure (
	const CerverHttpContext *context
);

/**
 * @brief Whether a request started in the early data of its client (0-RTT, tls_settings_set_early_data ()).
 *
 * Only a GET, a HEAD or an OPTIONS without a body and without an upgrade gets to its handler from early data, any
 * other one is answered with a 425 (RFC 8470).
 *
 * @param[in] context the context of the request
 * @return true for a request that its client, or who recorded it, could send again
 * @since 3.0b-24
 */
CERVER_EXPORT bool cerver_http_context_is_early_data (
	const CerverHttpContext *context
);

/**
 * @brief Returns the name of the cerver that the client asked for in its handshake (SNI).
 *
 * @param[in] context the context of the request
 * @return the name, valid until the request ends; NULL without TLS or when the client asked for none
 * @warning It is what the client wrote, like its Host: it proves nothing about the client.
 * @since 3.0b-24
 */
CERVER_EXPORT const char *cerver_http_context_server_name (
	const CerverHttpContext *context
);

/**
 * @brief Returns the certificate that the client of a request showed (mTLS), that its TLS verified.
 *
 * @param[in] context the context of the request
 * @return the certificate, with its PEM already made, valid until the request ends and never changed; NULL without
 * TLS or when the client showed none
 * @note It was valid when the connection started: only a route that asks for it
 * (cerver_http_endpoint_set_client_certificate ()) also checks its dates in each request.
 * @since 3.0b-24
 */
CERVER_EXPORT const struct TlsCertificate *cerver_http_context_client_certificate (
	const CerverHttpContext *context
);

/** @} */

/**
 * @defgroup http_context_deferred Deferred
 * @ingroup http_context
 * @brief A handler that answers later, without keeping a thread while it waits.
 *
 * A handler that needs something that takes time (another service, a job of its own, a timer) defers the response
 * of its request and returns: its thread, or its event loop, goes on with other requests. When the response is
 * ready, any thread writes it to the context with the methods of the response and completes the request. The
 * context, the request and its views stay valid from the deferral until the request is completed.
 *
 * @code
 * void handler (CerverHttpContext *context) {
 *     if (!cerver_http_context_defer (context)) work_start (context);    // returns at once
 * }
 *
 * void work_done (CerverHttpContext *context, const char *json, size_t length) {    // any thread, later
 *     (void) cerver_http_response_send_json (context, json, length);
 *     (void) cerver_http_context_complete (context);
 * }
 * @endcode
 * @{
 */

/**
 * @brief Defers the response of a request: its handler returns without answering it, and the request waits until
 * cerver_http_context_complete ().
 *
 * What follows a handler (the after middlewares of its endpoint, the end of a stream that it left open, the 500 of
 * a request that was not answered) happens when the request is completed, in the thread that completes it; the one of
 * a request whose body is taken by pieces (cerver_http_request_body_is_streaming ()), in its event loop.
 *
 * @param[in,out] context the context of the request, in its handler
 * @retval 0 the response is deferred
 * @retval 1 a NULL context, a call that is not made from the handler of the request, or a response that was
 * already deferred
 * @warning **A deferred request must be completed, once:** its connection and its memory are kept until then, also
 * when its client left or its event loop gave up on it, and a cerver that stops waits for it (its drain timeout).
 * @warning A request that is not completed before its request timeout (cerver_http_set_request_timeout (), or the
 * one of its endpoint) is given up by its event loop: its client is answered with 503 when nobody started to write
 * its response (a client whose response was started is only cut), its socket is shut down and what is written of
 * the response after that fails. So are the ones that are not completed when the drain of a cerver that stops ends.
 * cerver_http_context_client_is_gone () tells it; cerver_http_context_complete () returns 1 for it and must still be
 * called: the request and its connection end then.
 * @threadsafety The thread that runs the handler of the request.
 * @since 3.0b-13
 * @since 3.0b-14 the client of a request that is not completed in time is answered with 503
 */
CERVER_EXPORT u8 cerver_http_context_defer (CerverHttpContext *context);

/**
 * @brief Completes a request whose response was deferred: what was written of its response is sent, the request
 * ends, and its connection is kept for the next one or closed.
 *
 * The response is written before this call, with the methods of the response and the same context. After it the
 * context must not be used: it is of another request.
 *
 * @param[in,out] context the context of the deferred request
 * @retval 0 the request was completed; when its handler has not returned yet, it ends when it does
 * @retval 1 a NULL context, or a request whose response is not deferred or that was already completed; also a
 * request that waits for the verdict of its authentication (cerver_http_context_authentication_complete ()), and
 * one that its event loop gave up on (cerver_http_context_defer ()) or, in HTTP/2 or HTTP/3, whose client left or whose
 * response could not be kept without memory, that ends now: what was written for it is not sent
 * @threadsafety Any thread, also the handler of the request before it returns; one call for each deferred response.
 * A response is written by one thread at a time.
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_context_complete (CerverHttpContext *context);

/**
 * @brief Called when nothing else can be sent to the client of a deferred request.
 *
 * @param[in,out] context the context of the request, that still has to be completed
 * @param[in] data what was passed to cerver_http_context_on_client_gone ()
 * @warning It runs in the event loop of the request: it must not wait.
 * @since 3.0b-43
 */
typedef void (*CerverHttpClientGone) (CerverHttpContext *context, void *data);

/**
 * @brief Sets the method that the event loop of a deferred request calls, once, when nothing else can be sent to its
 * client: a send failed because it left, it did not read in time, it reset its stream of HTTP/2 or HTTP/3, or the
 * request was not completed before its request timeout. A piece that was not written without memory is only told by its
 * return value.
 *
 * A stream that is written with cerver_http_response_stream_on_drained () needs it: its method is only called after
 * bytes were sent, so without this one nobody completes the request of a client that left.
 *
 * @code
 * (void) cerver_http_response_stream_on_drained (context, download_next, download);
 *
 * if (!cerver_http_context_defer (context)) {
 *     (void) cerver_http_context_on_client_gone (context, download_gone, download);
 * }
 *
 * void download_gone (CerverHttpContext *context, void *data) {
 *     (void) cerver_http_context_complete (context);
 *     free (data);
 * }
 * @endcode
 *
 * @param[in,out] context the context of the request, whose response is already deferred
 * @param[in] gone the method, NULL to set none
 * @param[in] data passed to the method
 * @note It is told once each time that it is set: one that is set again after it was told is told again.
 * @retval 0 the method was set; a client that is already gone is told after the handler returns
 * @retval 1 a NULL context, a response that is not deferred, or a call that is not made from the event loop of the
 * request, as the one of a handler of a pool of threads
 * @warning **The request must still be completed, once:** by the method, or by who was going to do it.
 * @warning Only for a request that is completed in its event loop, as the methods of
 * cerver_http_response_stream_on_drained () do. Another thread can complete it and release \p data while the method
 * runs, and nothing tells it apart: that one asks with cerver_http_context_client_is_gone () instead.
 * @warning The client of HTTP/1.1 that leaves while nothing is being sent to it is not seen until the next write:
 * cerver_http_context_client_is_gone () asks for it.
 * @threadsafety The thread of the event loop of the request.
 * @since 3.0b-43
 */
CERVER_EXPORT u8 cerver_http_context_on_client_gone (
	CerverHttpContext *context, CerverHttpClientGone gone, void *data
);

/** @} */

/**
 * @defgroup http_context_authentication Deferred authentication
 * @ingroup http_context
 * @brief An authentication handler that asks someone else: it defers its verdict and returns, and its request
 * waits without a thread until the verdict is given.
 *
 * The authentication handler of an endpoint (#CerverHttpAuthenticationHandler) calls
 * cerver_http_context_authentication_defer () and returns: what it returns is not read. The request waits, without
 * a thread of a pool and without stopping its event loop, until any thread calls
 * cerver_http_context_authentication_complete () with the verdict. Then the request goes on where it would have
 * (its event loop, or a thread of the pool of its endpoint): its body is read and its handler runs, or it is
 * answered with the response that was written for it, or with a 401 when none was.
 *
 * cerver_http_context_authentication_request () (cerver/http/clients/client.h) does it with a request of the
 * HTTP client of cerver: the response of another service decides.
 * @{
 */

/**
 * @brief Defers the verdict of the authentication of a request.
 *
 * @param[in,out] context the context of the request, in its authentication handler
 * @retval 0 the verdict is deferred: what the authentication handler returns is not read
 * @retval 1 a NULL context, a call that is not made from the authentication handler of the request, or a verdict
 * that was already deferred
 * @warning **A deferred verdict must be given, once:** the connection and the memory of the request are kept until
 * then, also when its client left or its event loop gave up on it, and a cerver that stops waits for it (its drain
 * timeout).
 * @warning A request whose verdict is not given before its request timeout (cerver_http_set_request_timeout (), or
 * the one of its endpoint), or when the drain of a cerver that stops ends, is given up by its event loop: its client
 * is answered with 504 when nobody started to write a response for it, and its socket is shut down.
 * cerver_http_context_authentication_complete () returns 1 for it and must still be called: the request ends then,
 * rejected whatever the verdict.
 * @threadsafety The thread that runs the authentication handler of the request.
 * @since 3.0b-13
 * @since 3.0b-14 a verdict that is not given in time is answered with 504 by the event loop
 */
CERVER_EXPORT u8 cerver_http_context_authentication_defer (CerverHttpContext *context);

/**
 * @brief Gives the verdict of the authentication of a request that deferred it.
 *
 * A response for a request that is rejected is written before this call, with the methods of the response and
 * the same context; without one the request is answered with a 401. After the call the context must not be
 * used.
 *
 * @param[in,out] context the context of the request
 * @param[in] authenticated true when the request is authenticated, false to reject it
 * @retval 0 the verdict was given
 * @retval 1 a NULL context, or a request whose verdict is not deferred or was already given; also a request that
 * its event loop gave up on (cerver_http_context_authentication_defer ()), that ends now
 * @threadsafety Any thread, also the authentication handler of the request before it returns; one call for each
 * deferred verdict.
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_context_authentication_complete (
	CerverHttpContext *context, const bool authenticated
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
