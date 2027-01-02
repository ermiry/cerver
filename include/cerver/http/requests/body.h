/**
 * @file cerver/http/requests/body.h
 * @brief The body of a request that its handler takes by pieces, while it arrives.
 */

#ifndef _CERVER_HTTP_BODY_H_
#define _CERVER_HTTP_BODY_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/types.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_body Body by pieces
 * @ingroup http_requests
 * @brief The body of a request, given to its handler while it arrives instead of whole in memory.
 *
 * An endpoint asks for it with cerver_http_endpoint_set_body_streaming (). Its handler runs when the headers of a
 * request are complete, and takes the body in one of two ways:
 *
 * - cerver_http_request_body_receive (): the pieces are given to a method, in the event loop of the request, without a
 * thread that waits. cerver_http_request_body_pause () stops them until cerver_http_request_body_resume ().
 * - cerver_http_request_body_read (): a handler that runs in a thread of a pool waits for the bytes, and so does a thread
 * that took the request from an external pool (cerver_http_pool_take ()).
 *
 * What is not taken is not received: a client of HTTP/1.1 is stopped by TCP, and one of HTTP/2 or HTTP/3 by the window
 * of its stream, without stopping the other streams of its connection.
 *
 * @code
 * void upload_body (
 *     CerverHttpContext *context, const CerverHttpBodyEvent event, const void *piece, const size_t length, void *data
 * ) {
 *
 *     Upload *upload = (Upload *) data;
 *
 *     if (event == CERVER_HTTP_BODY_EVENT_PIECE) {
 *         upload_add (upload, piece, length);
 *     }
 *
 *     else {    // the last event, whatever it is
 *         if (event == CERVER_HTTP_BODY_EVENT_END) upload_answer (upload, context);
 *         (void) cerver_http_context_complete (context);
 *         upload_delete (upload);
 *     }
 *
 * }
 *
 * void upload_handler (CerverHttpContext *context) {
 *
 *     Upload *upload = upload_new ();
 *     if (cerver_http_request_body_receive (context, upload_body, upload)) {
 *         upload_delete (upload);    // a request without a body: it is answered here, as any other
 *         ...
 *     }
 *
 * }
 * @endcode
 *
 * A request that is answered before its body ended closes its connection of HTTP/1.1 after the response; in HTTP/2
 * and HTTP/3 only its stream ends.
 *
 * The request timeout is the time without anything that moves: a client that sends slowly is not cut by it, also while
 * its cerver stops. The time of the drain (cerver_set_drain_timeout ()) cuts it then, so do not leave it in 0.
 * @{
 */

/**
 * @brief The X-macro table of the events of a body: the number, the name, its string and the description of each one.
 *
 * @since 3.0b-36
 */
#define CERVER_HTTP_BODY_EVENT_MAP(XX)																						\
	XX(0,	PIECE,			Piece,			Bytes of the body arrived)														\
	XX(1,	END,			End,			The body ended)																	\
	XX(2,	TOO_LARGE,		Too Large,		The body is over the max body size of its endpoint)								\
	XX(3,	INVALID,		Invalid,		The body does not match its length or its chunks are not valid)					\
	XX(4,	TIMEOUT,		Timeout,		Nothing of the body moved in time)												\
	XX(5,	CLIENT_LEFT,	Client Left,	The client left or reset its request)											\
	XX(6,	CANCELED,		Canceled,		The request was completed or its cerver stopped before the body ended or without memory)

/**
 * @brief What happened with the body of a request. Every event but CERVER_HTTP_BODY_EVENT_PIECE is the last one.
 *
 * @since 3.0b-36
 */
typedef enum CerverHttpBodyEvent {

	#define XX(num, name, string, description) CERVER_HTTP_BODY_EVENT_##name = num,
	CERVER_HTTP_BODY_EVENT_MAP (XX)
	#undef XX

} CerverHttpBodyEvent;

/**
 * @brief Returns the name of an event of a body.
 *
 * @param[in] event the event
 * @return the name, "Undefined" for a value that is not an event
 * @since 3.0b-36
 */
CERVER_EXPORT const char *cerver_http_body_event_string (const CerverHttpBodyEvent event);

/**
 * @brief Takes the body of a request: it is called with each piece of it and, exactly once, with how it ended.
 *
 * It runs in the event loop of the request, that handles no other connection meanwhile: it must not wait. It can write
 * the response, pause the body, and complete the request (cerver_http_context_complete ()), also before the body
 * ended.
 *
 * After CERVER_HTTP_BODY_EVENT_PIECE it is called again, and any other event is the last one: \p data is not used by
 * cerver anymore. The request must still be completed, there or later, as any deferred one. The method can always do it
 * in the last event: with CERVER_HTTP_BODY_EVENT_CANCELED the request can have been completed already, and completing
 * it again there does nothing.
 *
 * @param[in,out] context the context of the request
 * @param[in] event what happened
 * @param[in] piece the bytes, valid until the method returns and without a '\0' after them; NULL in any other event
 * @param[in] length how many bytes, never 0 in a piece
 * @param[in,out] data the one of cerver_http_request_body_receive ()
 * @since 3.0b-36
 */
typedef void (*CerverHttpBodyHandler) (
	CerverHttpContext *context, const CerverHttpBodyEvent event,
	const void *piece, const size_t length, void *data
);

/**
 * @brief Returns whether the body of a request is taken by pieces.
 *
 * @param[in] context the context of the request
 * @return true for a request with a body whose endpoint asked for it (cerver_http_endpoint_set_body_streaming ());
 * false when it has none, or in a cerver without event loops, where the body is complete before the handler runs
 * (cerver_http_request_body ())
 * @since 3.0b-36
 */
CERVER_EXPORT bool cerver_http_request_body_is_streaming (const CerverHttpContext *context);

/**
 * @brief Gives the body of a request to a method while it arrives, and defers the response of the request, as
 * cerver_http_context_defer () does.
 *
 * The first piece is given after the handler returned.
 *
 * @param[in,out] context the context of the request, in its handler
 * @param[in] handler the method
 * @param[in] data what the method gets, it can be NULL
 * @retval 0 the method gets the body, and its last event exactly once
 * @retval 1 the method is never called: a NULL argument, a body that is not streamed (a request without one), a body
 * that is already being taken, a response that was already deferred, or a call that is not made from the handler
 * @warning The request must be completed once (cerver_http_context_complete ()). The after middlewares of its
 * endpoint run in its event loop when it is, whoever completes it.
 * @threadsafety The thread that runs the handler of the request.
 * @since 3.0b-36
 */
CERVER_EXPORT u8 cerver_http_request_body_receive (
	CerverHttpContext *context, CerverHttpBodyHandler handler, void *data
);

/**
 * @brief Stops the pieces of the body of a request until cerver_http_request_body_resume ().
 *
 * Its client is not read meanwhile: the bytes that already arrived are kept, up to one read of its socket in HTTP/1.1
 * and to the window of its stream in HTTP/2 and HTTP/3. The end of the body is an event as any other, it waits too.
 *
 * Called from the event loop of the request (from the method that takes the body) no piece is given after it. From any
 * other thread, the one that was being given can end after it returns.
 *
 * @param[in,out] context the context of the request, it can be NULL
 * @note While it is paused the request timeout still runs, and a client of HTTP/1.1 that leaves is only noticed once
 * the body is resumed.
 * @note It is for a body that a method takes: the one that a thread reads (cerver_http_request_body_read ()) is paused
 * and resumed by its reads.
 * @note It does nothing in an authentication handler, that runs before the body.
 * @threadsafety Any thread, until the request is completed.
 * @since 3.0b-36
 */
CERVER_EXPORT void cerver_http_request_body_pause (CerverHttpContext *context);

/**
 * @brief Goes on with the pieces of a body that was paused; one that was not does not change.
 *
 * @param[in,out] context the context of the request, it can be NULL
 * @warning A thread that resumes a body and another one that completes its request must agree on it: a request that was
 * completed can not be used anymore. The last event can also arrive while the body is paused (CERVER_HTTP_BODY_EVENT_TIMEOUT,
 * a client that left, a cerver that stops): with a method that completes the request in it, the thread that resumes needs
 * to know that it happened.
 * @threadsafety Any thread, until the request is completed.
 * @since 3.0b-36
 */
CERVER_EXPORT void cerver_http_request_body_resume (CerverHttpContext *context);

/**
 * @brief Reads bytes of the body of a request, and waits for them while its client has not sent them.
 *
 * It is called until it returns 0. The time that the handler takes between two reads is not a time of its client: the
 * body stops when the handler does not read, and goes on with it.
 *
 * The request timeout of a request whose response was deferred (cerver_http_context_defer ()) also runs while its
 * thread works: it counts from the last time that something of the request moved, and a read alone does not move it. The
 * bytes that wait to be read, and the completion of the request once the end of its body arrived, have that time. The
 * after middlewares of a deferred one run in its event loop.
 *
 * @param[in,out] context the context of the request
 * @param[out] buffer where the bytes are copied
 * @param[in] size the bytes that the buffer takes
 * @return the bytes that were read; 0 when the body ended; -1 on error, with errno: EINVAL for a NULL argument, a body
 * that is not streamed, one that cerver_http_request_body_receive () gives to a method, a call from an authentication
 * handler, that runs before the body, or a call from an event loop, that must not wait; ETIMEDOUT when nothing arrived
 * in time; ECONNRESET for a client that left or reset its request, or a deferred request that was given up before its
 * first read; EFBIG for a body over the max body size of its endpoint; EBADMSG for a body that is not valid; ECANCELED
 * when its cerver stops and the time of its drain is over, or when its event loop has no memory for what waits of the
 * body; ENOMEM without memory
 * @warning The thread waits for its client: one that sends a few bytes each time keeps it for as long as it wants, and as
 * many of them as the pool has threads leave it without threads for other requests. A handler that reads measures the
 * total time between its reads and stops; a body from clients that are not trusted is better taken with
 * cerver_http_request_body_receive (), that keeps no thread.
 * @threadsafety One thread at a time, not the one of an event loop: the endpoint chooses a pool of threads
 * (cerver_http_endpoint_set_pool ()).
 * @since 3.0b-36
 */
CERVER_EXPORT ssize_t cerver_http_request_body_read (
	CerverHttpContext *context, void *buffer, const size_t size
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
