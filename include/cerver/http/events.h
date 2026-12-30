/**
 * @file cerver/http/events.h
 * @brief Live events (Server-Sent Events): a cerver tells its clients what happens, when it happens.
 */

#ifndef _CERVER_HTTP_EVENTS_H_
#define _CERVER_HTTP_EVENTS_H_

#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_events Live events
 * @ingroup http
 * @brief A page opens a stream with an `EventSource`, and the cerver sends it the events of its channels, without a
 * thread for each client.
 *
 * @code{.c}
 * static void alerts_handler (const HttpReceive *http_receive, const HttpRequest *request) {
 *
 *     HttpEventStream *stream = http_event_stream_open (http_receive);
 *     if (stream) {
 *         (void) http_event_stream_join (stream, "organization:42");
 *         // what the client missed goes here, with http_event_stream_send ()
 *         (void) http_event_stream_ready (stream);
 *     }
 *
 *     else (void) http_response_send (unavailable_error, http_receive);
 *
 * }
 *
 * // any thread, later
 * const HttpEvent event = { .name = "report", .id = "1081", .data = json, .length = json_length };
 * (void) http_cerver_events_publish (http_cerver, "organization:42", &event, NULL);
 * @endcode
 *
 * Cerver does not keep old events. A client that connects again says the id of the last one that it got
 * (http_event_stream_get_last_id ()), and none is lost when the handler joins its channels first, then sends the events
 * after that id, and then calls http_event_stream_ready (): the live ones wait until that call. An event can arrive
 * twice, its id tells.
 *
 * @warning That needs an application that publishes an event after it was saved, and in the order of the ids.
 * @warning A channel is what separates the clients: its name is made with what the session of the request says, never
 * with a value of the request.
 *
 * It needs event loops. A channel is of one process: with many replicas, each one has to publish the event.
 * @{
 */

/** @brief The default most streams of a cerver. */
#define HTTP_EVENTS_DEFAULT_MAX_STREAMS				(1 << 10)

/** @brief The default most bytes that wait for a client. */
#define HTTP_EVENTS_DEFAULT_MAX_QUEUE				(1 << 16)

/** @brief The default milliseconds without events after which a comment keeps a stream alive. */
#define HTTP_EVENTS_DEFAULT_HEARTBEAT				15000

/** @brief The default milliseconds that a stream lives: its client connects again, and its permission is checked. */
#define HTTP_EVENTS_DEFAULT_MAX_AGE					3600000

/** @brief The milliseconds that a stream has to call http_event_stream_ready (). */
#define HTTP_EVENTS_READY_TIMEOUT					30000

/** @brief The most channels of a stream. */
#define HTTP_EVENTS_MAX_CHANNELS					16

/** @brief The most bytes of the name of a channel. */
#define HTTP_EVENTS_CHANNEL_MAX_LENGTH				128

/** @brief The most bytes of the last id that a client sends. */
#define HTTP_EVENTS_LAST_ID_MAX_LENGTH				1024

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;
struct _HttpReceive;
struct _HttpResponse;

/** @brief The stream of a client, a struct that only cerver knows. */
typedef struct HttpEventStream HttpEventStream;

/**
 * @brief An event, that is copied: it can be released after the call that takes it.
 *
 * @since 2.2
 */
typedef struct HttpEvent {

	/** @brief What the page listens to, without line breaks; NULL for "message". */
	const char *name;
	/** @brief What the client says when it connects again, without line breaks; NULL for none. */
	const char *id;
	/** @brief The text, in UTF-8; it can have many lines. */
	const char *data;
	/** @brief The bytes of #data. */
	size_t length;

} HttpEvent;

/**
 * @brief What happened with an event that was sent to one stream.
 *
 * @since 2.2
 */
typedef enum HttpEventSend {

	/** @brief It leaves in its order. */
	HTTP_EVENT_SEND_TAKEN			= 0,
	/** @brief The queue has no place now: the caller waits (http_event_stream_wait ()) and sends it again, or stops. */
	HTTP_EVENT_SEND_FULL			= 1,
	/** @brief It is larger than the whole queue. */
	HTTP_EVENT_SEND_TOO_LARGE		= 2,
	/** @brief The stream is closed. */
	HTTP_EVENT_SEND_CLOSED			= 3,
	/** @brief Its name or its id have a line break, or it is not UTF-8. */
	HTTP_EVENT_SEND_INVALID			= 4

} HttpEventSend;

/**
 * @brief What happened with an event that was published.
 *
 * @since 2.2
 */
typedef enum HttpEventPublish {

	/** @brief The streams of the channel have it, also when nobody listens. */
	HTTP_EVENT_PUBLISH_TAKEN		= 0,
	/** @brief It is larger than the queue of a client: nobody got it. */
	HTTP_EVENT_PUBLISH_TOO_LARGE	= 1,
	/** @brief Its name or its id have a line break, or it is not UTF-8: nobody got it. */
	HTTP_EVENT_PUBLISH_INVALID		= 2,
	/** @brief A NULL argument, no memory, or a cerver that stops: nobody got it. */
	HTTP_EVENT_PUBLISH_ERROR		= 3

} HttpEventPublish;

/**
 * @brief Answers a request with a stream of events, that goes on after its handler returns.
 *
 * The request ends when the stream closes; its handler does not send another response. The works that it asked for before
 * (http_receive_after ()) start when the stream opens, and their data is not of the handler anymore.
 *
 * @param[in] http_receive the receive of the request
 * @return the stream, valid until the handler returns (http_event_stream_reference ()); NULL when nothing was sent and
 * the handler answers: outside of the handler of an endpoint, without event loops, with HEAD or HTTP/1.0, over the
 * most streams, without memory for the stream or while the cerver stops. When its headers could not be sent, like to a
 * client that left, the stream is closed
 * @since 2.2
 */
CERVER_EXPORT HttpEventStream *http_event_stream_open (const struct _HttpReceive *http_receive);

/**
 * @brief Works like http_event_stream_open () with more headers, like the ones that a page of another origin needs.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] response a response whose headers are added, that stays with its owner; the ones that a stream sets
 * (Content-Type, Cache-Control, X-Accel-Buffering) and the ones of a length are not used
 * @return the stream or NULL, like http_event_stream_open ()
 * @since 2.2
 */
CERVER_EXPORT HttpEventStream *http_event_stream_open_with (
	const struct _HttpReceive *http_receive, const struct _HttpResponse *response
);

/**
 * @brief Returns the id of the last event that the client got before it connected again.
 *
 * @param[in] stream the stream
 * @return the id, valid as long as the stream; NULL when the client did not send one, or it is not valid
 * @since 2.2
 */
CERVER_EXPORT const char *http_event_stream_get_last_id (const HttpEventStream *stream);

/**
 * @brief Adds the stream to a channel, before http_event_stream_ready (). A channel exists while it has streams.
 *
 * @param[in,out] stream the stream
 * @param[in] channel the name, at most #HTTP_EVENTS_CHANNEL_MAX_LENGTH bytes
 * @retval 0 its events are for the stream, also when it was already in the channel
 * @retval 1 a NULL or invalid argument, a stream that is ready or closed, more than #HTTP_EVENTS_MAX_CHANNELS, or no
 * memory
 * @since 2.2
 */
CERVER_EXPORT u8 http_event_stream_join (HttpEventStream *stream, const char *channel);

/**
 * @brief Sends an event to one stream, without waiting.
 *
 * @param[in,out] stream the stream
 * @param[in] event the event
 * @return what happened; #HTTP_EVENT_SEND_FULL does not close the stream. Before http_event_stream_ready (), no other
 * event is taken until the one that had no place is sent again, so the client never misses one
 * @since 2.2
 */
CERVER_EXPORT HttpEventSend http_event_stream_send (HttpEventStream *stream, const HttpEvent *event);

/**
 * @brief Waits until everything that was sent left the queue.
 *
 * @param[in,out] stream the stream
 * @param[in] timeout the most milliseconds
 * @retval 0 the queue is empty: any event that is not too large has a place
 * @retval 1 the stream is closed, or the time ended
 * @since 2.2
 */
CERVER_EXPORT u8 http_event_stream_wait (HttpEventStream *stream, const u32 timeout);

/**
 * @brief The client has what it missed: the live events that waited since the stream joined its channels leave now, and
 * the next ones as they are published.
 *
 * A stream that is not ready in #HTTP_EVENTS_READY_TIMEOUT milliseconds is closed.
 *
 * @param[in,out] stream the stream
 * @retval 0 the stream is live
 * @retval 1 a closed stream, one that was already ready, or one with an event that was #HTTP_EVENT_SEND_FULL and was
 * not sent again: the client would never ask for it
 * @since 2.2
 */
CERVER_EXPORT u8 http_event_stream_ready (HttpEventStream *stream);

/**
 * @brief Closes the stream, after what it has in its queue; an `EventSource` connects again.
 *
 * @param[in,out] stream the stream
 * @since 2.2
 */
CERVER_EXPORT void http_event_stream_close (HttpEventStream *stream);

/**
 * @brief Keeps the stream after its handler returns; it can be used when it is closed.
 *
 * @param[in,out] stream the stream
 * @return the stream, released with http_event_stream_release ()
 * @since 2.2
 */
CERVER_EXPORT HttpEventStream *http_event_stream_reference (HttpEventStream *stream);

/**
 * @brief Releases a reference of http_event_stream_reference (); it does not close the stream.
 *
 * @param[in,out] stream the stream
 * @since 2.2
 */
CERVER_EXPORT void http_event_stream_release (HttpEventStream *stream);

/**
 * @brief Sends an event to every stream of a channel. It never waits for a client: one whose queue has no place is
 * closed, and it asks for what it missed when it connects again.
 * In HTTP/1.1 it also writes to the clients whose queue is full, so a burst to thousands of them can take long: do not
 * publish it from the thread of a loop
 *
 * @param[in,out] http_cerver the cerver
 * @param[in] channel the name of the channel
 * @param[in] event the event
 * @param[out] streams the streams that took it, it can be NULL
 * @return what happened
 * @threadsafety Safe from any thread, until the cerver is torn down. Two events that are published at the same time
 * have the same order in every stream, but not one that the application knows.
 * @since 2.2
 */
CERVER_EXPORT HttpEventPublish http_cerver_events_publish (
	struct _HttpCerver *http_cerver, const char *channel, const HttpEvent *event, unsigned int *streams
);

/**
 * @brief Closes every stream of a channel, like when a session ends or loses a permission.
 *
 * @param[in,out] http_cerver the cerver
 * @param[in] channel the name of the channel
 * @return the streams that were closed
 * @since 2.2
 */
CERVER_EXPORT unsigned int http_cerver_events_close (struct _HttpCerver *http_cerver, const char *channel);

/**
 * @brief Returns the streams of a channel.
 *
 * @param[in] http_cerver the cerver
 * @param[in] channel the name of the channel
 * @return the count
 * @since 2.2
 */
CERVER_EXPORT unsigned int http_cerver_events_count (struct _HttpCerver *http_cerver, const char *channel);

/**
 * @brief Sets the limits of the streams, before the cerver starts.
 *
 * @param[in,out] http_cerver the cerver
 * @param[in] max_streams the most streams, they also count as connections of the cerver
 * (cerver_set_max_connections ()); 0 for #HTTP_EVENTS_DEFAULT_MAX_STREAMS
 * @param[in] max_queue the most bytes that wait for a client; 0 for #HTTP_EVENTS_DEFAULT_MAX_QUEUE. The events before
 * http_event_stream_ready () and the live ones that wait for that call have this limit each. In HTTP/2, a burst that
 * finds it full can leave as much again in the stream, if its client has its window open; a longer one closes the
 * stream, also when its client reads
 * @param[in] heartbeat the milliseconds without events before a comment; 0 for #HTTP_EVENTS_DEFAULT_HEARTBEAT
 * @param[in] max_age the milliseconds that a stream lives, up to a tenth less; 0 for #HTTP_EVENTS_DEFAULT_MAX_AGE
 * @since 2.2
 */
CERVER_EXPORT void http_cerver_set_events_limits (
	struct _HttpCerver *http_cerver, const unsigned int max_streams, const size_t max_queue,
	const u32 heartbeat, const u32 max_age
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
