/**
 * @file http/events/internal.h
 * @internal
 * @brief The streams of live events: their messages, their queues, their channels and what their event loop does.
 * Never installed.
 *
 * The mutexes are taken in this order: the one of the registry, the one of a stream, the one of a connection of HTTP/2
 * and the one of the queue of a loop. Who has the one of a connection only asks the loop to look at a stream
 * (http_events_loop_notify ()).
 */

#ifndef _CERVER_HTTP_EVENTS_INTERNAL_H_
#define _CERVER_HTTP_EVENTS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>
#include <sys/types.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/collections/htab.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#include "cerver/http/events.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief What an event costs to a queue besides its bytes, so tiny ones do not take more than the limit. */
#define HTTP_EVENTS_MESSAGE_OVERHEAD			(1 << 6)

/** @internal @brief The milliseconds that a stream that closes has to send what is left in its queue. */
#define HTTP_EVENTS_CLOSE_TIMEOUT				1000

struct _HttpCerver;
struct _HttpReceive;

/** @internal @brief Why a stream closed. */
#define HTTP_EVENTS_CLOSE_MAP(XX)																		\
	XX(1,	CLIENT,			client)																		\
	XX(2,	SLOW,			slow)																		\
	XX(3,	AGE,			age)																		\
	XX(4,	STOP,			stop)																		\
	XX(5,	APPLICATION,	application)																\
	XX(6,	NOT_READY,		not_ready)																	\
	XX(7,	ERROR,			error)

typedef enum HttpEventsClose {

	/** @internal @brief The stream is open. */
	HTTP_EVENTS_CLOSE_NONE = 0,

	#define XX(num, name, string) HTTP_EVENTS_CLOSE_##name = num,
	HTTP_EVENTS_CLOSE_MAP (XX)
	#undef XX

	/** @internal @brief One more than the last reason. */
	HTTP_EVENTS_CLOSE_SIZE

} HttpEventsClose;

/**
 * @internal
 * @brief An event as it is sent, that every stream shares: its lines are inside of the chunk of HTTP/1.1.
 */
typedef struct HttpEventMessage {

	/** @internal @brief Atomic. */
	unsigned int references;
	/** @internal @brief Where the chunk starts in #bytes. */
	size_t first;
	/** @internal @brief The bytes of the chunk. */
	size_t size;
	/** @internal @brief Where the lines start in #bytes. */
	size_t start;
	/** @internal @brief The bytes of the lines, 0 for the last chunk. */
	size_t length;
	/** @internal @brief The chunk. */
	char bytes[];

} HttpEventMessage;

/** @internal @brief Returns whether the event can be sent: no line breaks in its name and its id, and valid UTF-8. */
CERVER_HIDDEN bool http_event_is_valid (const HttpEvent *event);

/** @internal @brief Creates the message of a valid event; NULL without memory. */
CERVER_HIDDEN HttpEventMessage *http_event_message_create (const HttpEvent *event);

/** @internal @brief Creates the message of some lines, that are sent as they are; without lines it is the last chunk. */
CERVER_HIDDEN HttpEventMessage *http_event_message_raw (const char *lines, const size_t length);

/** @internal @brief Creates the message that tells the client the milliseconds before it connects again. */
CERVER_HIDDEN HttpEventMessage *http_event_message_retry (const unsigned int milliseconds);

CERVER_HIDDEN HttpEventMessage *http_event_message_retain (HttpEventMessage *message);

CERVER_HIDDEN void http_event_message_release (HttpEventMessage *message);

/** @internal @brief Returns whether both messages have the same bytes. */
CERVER_HIDDEN bool http_event_message_is_equal (const HttpEventMessage *one, const HttpEventMessage *two);

/** @internal @brief What the message takes of the limit of a queue. */
CERVER_HIDDEN size_t http_event_message_cost (const HttpEventMessage *message);

/** @internal @brief The messages that wait for a client, in a ring; a zeroed one is empty. */
typedef struct HttpEventQueue {

	HttpEventMessage **messages;
	unsigned int capacity;
	unsigned int first;
	unsigned int count;
	/** @internal @brief What its messages cost. */
	size_t cost;

} HttpEventQueue;

/** @internal @brief Adds a message with a reference of its own; returns 0 on success, 1 without memory. */
CERVER_HIDDEN u8 http_event_queue_add (HttpEventQueue *queue, HttpEventMessage *message);

/** @internal @brief Returns the message in a position, that is less than the count. */
CERVER_HIDDEN HttpEventMessage *http_event_queue_get (const HttpEventQueue *queue, const unsigned int position);

/** @internal @brief Releases the first message. */
CERVER_HIDDEN void http_event_queue_pop (HttpEventQueue *queue);

/** @internal @brief Moves every message to the end of another queue; returns 0 on success, 1 without memory. */
CERVER_HIDDEN u8 http_event_queue_move (HttpEventQueue *queue, HttpEventQueue *destination);

/** @internal @brief Releases the messages and the memory. */
CERVER_HIDDEN void http_event_queue_clear (HttpEventQueue *queue);

/** @internal @brief How the bytes of a stream leave; every method is called with the mutex of the stream. */
typedef struct HttpEventTransport {

	/** @internal @brief The events are sent as the chunks of HTTP/1.1. */
	bool chunked;
	/** @internal @brief The loop has the connection while the handler runs. */
	bool early;

	/** @internal @brief Takes bytes without waiting: returns how many, 0 when it is full, -1 when it failed. */
	ssize_t (*write) (HttpEventStream *stream, const struct iovec *parts, const int n_parts);
	/** @internal @brief Sends the bytes that it keeps: returns how many are left, -1 when it failed. */
	ssize_t (*flush) (HttpEventStream *stream);
	/** @internal @brief Asks to be told when the client leaves, and when it is not full; only the loop calls it. */
	void (*watch) (HttpEventStream *stream, const bool writes);
	/** @internal @brief The response ended, or it is cut; only the loop calls it, once. */
	void (*end) (HttpEventStream *stream, const bool cut);
	/** @internal @brief The file descriptor that a thread waits for before the loop has it, -1 for none. */
	int (*fd) (const HttpEventStream *stream);

} HttpEventTransport;

struct HttpEventChannel;

/** @internal @brief A stream in a channel, protected by the mutex of the registry. */
typedef struct HttpEventMembership {

	struct HttpEventChannel *channel;
	HttpEventStream *stream;
	struct HttpEventMembership *previous;
	struct HttpEventMembership *next;

} HttpEventMembership;

typedef struct HttpEventChannel {

	char *name;
	size_t length;
	HttpEventMembership *first;
	unsigned int count;

} HttpEventChannel;

/** @internal @brief The streams of a cerver (HttpCerver.events). */
typedef struct HttpEventsRegistry {

	/** @internal @brief Atomic. */
	unsigned int references;

	/** @internal @brief Protects the streams, the channels and #stopping. */
	pthread_mutex_t mutex;

	HttpEventStream *first;
	unsigned int count;
	Htab *channels;
	bool stopping;

	unsigned int max_streams;
	size_t max_queue;
	u32 heartbeat;
	u32 max_age;

	/** @internal @brief The messages that every stream uses. */
	HttpEventMessage *beat;
	HttpEventMessage *last;

	size_t n_opened;
	size_t n_rejected;
	size_t n_published;
	size_t n_sent;
	size_t n_closed[HTTP_EVENTS_CLOSE_SIZE];

} HttpEventsRegistry;

struct HttpEventStream {

	/** @internal @brief Atomic: the request, each task or job that has it, and the ones of the application. */
	unsigned int references;

	/** @internal @brief Protects what follows it, except what says something else. */
	pthread_mutex_t mutex;
	/** @internal @brief The queue is empty, or the stream closes. */
	pthread_cond_t cond;

	/** @internal @brief What leaves. */
	HttpEventQueue queue;
	/** @internal @brief The live events that wait for http_event_stream_ready (). */
	HttpEventQueue held;
	/** @internal @brief The bytes of the first message of #queue that left. */
	size_t sent;
	/** @internal @brief What the held events added over the limit of #queue. */
	size_t allowance;
	/** @internal @brief Its queue is full and who publishes writes: HTTP/2 takes up to the size of another queue. */
	bool burst;
	/** @internal @brief The bytes that the transport kept after the last flush. */
	size_t kept;
	/** @internal @brief Something waits for the transport. */
	bool pending;

	/** @internal @brief http_event_stream_ready () was called. */
	bool ready;
	/** @internal @brief The event that had no place before the stream was ready: no other one goes before it. */
	HttpEventMessage *refused;
	/** @internal @brief The loop writes and closes the stream. */
	bool attached;

	/** @internal @brief Why it closes, #HTTP_EVENTS_CLOSE_NONE while it is open. */
	HttpEventsClose reason;
	/** @internal @brief The loop started to close it. */
	bool closing;
	/** @internal @brief Nothing else leaves. */
	bool cut;
	/** @internal @brief The response ended: only its request is left. */
	bool finished;
	/** @internal @brief Its request was given to who completes it; only the loop uses it. */
	bool completed;

	/** @internal @brief In the clock of the loop. */
	u64 age_at;
	u64 beat_at;
	u64 ready_at;
	u64 stalled_at;
	u64 end_at;

	/** @internal @brief These do not change after it was opened. */
	struct _HttpCerver *http_cerver;
	struct _HttpReceive *http_receive;
	HttpEventsRegistry *registry;
	const HttpEventTransport *transport;
	void *owner;
	EventLoop *loop;
	unsigned int lane;
	u32 send_timeout;
	char *last_id;

	/** @internal @brief What the transport asked its poller for, only the loop uses it. */
	unsigned int watched;

	/** @internal @brief #task is in the queue of the loop, atomic. */
	bool notified;
	EventTask task;
	EventTimer timer;

	/** @internal @brief These are protected by the mutex of the registry. */
	HttpEventMembership memberships[HTTP_EVENTS_MAX_CHANNELS];
	unsigned int n_memberships;
	bool registered;
	HttpEventStream *previous;
	HttpEventStream *next;

};

CERVER_HIDDEN HttpEventsRegistry *http_events_registry_create (void);

/** @internal @brief A registry lives until its cerver and every stream release it. */
CERVER_HIDDEN HttpEventsRegistry *http_events_registry_retain (HttpEventsRegistry *registry);

CERVER_HIDDEN void http_events_registry_release (HttpEventsRegistry *registry);

/** @internal @brief Adds a stream; returns 0 on success, 1 over the limit or when the cerver stops. */
CERVER_HIDDEN u8 http_events_registry_add (HttpEventsRegistry *registry, HttpEventStream *stream);

/** @internal @brief Takes a stream out of its channels and of the registry. */
CERVER_HIDDEN void http_events_registry_remove (HttpEventsRegistry *registry, HttpEventStream *stream);

/** @internal @brief The cerver stops: every stream closes, and no other one is opened. */
CERVER_HIDDEN void http_events_registry_go_away (HttpEventsRegistry *registry);

/** @internal @brief Returns the streams that are open. */
CERVER_HIDDEN unsigned int http_events_registry_count (HttpEventsRegistry *registry);

/** @internal @brief Gives a message to a stream; false when it is closed, or when it did not fit and it closes. */
CERVER_HIDDEN bool http_event_stream_take (HttpEventStream *stream, HttpEventMessage *message);

/** @internal @brief Closes a stream that is open for a reason; returns false when it already had one. */
CERVER_HIDDEN bool http_event_stream_end (HttpEventStream *stream, const HttpEventsClose reason);

/** @internal @brief Returns whether the request is answered with a stream, from its headers until it ends. */
CERVER_HIDDEN bool http_receive_has_events (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Writes what the transport takes, without waiting; called with the mutex of the stream.
 *
 * A transport that failed closes the stream.
 */
CERVER_HIDDEN void http_events_flush (HttpEventStream *stream);

/**
 * @internal @brief Tells the client a time to connect again that is different for each one, so the ones that are closed
 * together do not come back together. Called with the mutex of the stream.
 */
CERVER_HIDDEN void http_events_retry (HttpEventStream *stream);

/** @internal @brief Asks the loop to look at the stream, from any thread and with any mutex of the ones above. */
CERVER_HIDDEN void http_events_loop_notify (HttpEventStream *stream);

/** @internal @brief The handler returned: from now on the loop writes; called by the loop. */
CERVER_HIDDEN void http_events_loop_attached (HttpEventStream *stream);

/** @internal @brief The transport can take more; called by the loop. */
CERVER_HIDDEN void http_events_loop_writable (HttpEventStream *stream);

/** @internal @brief The timer of the stream expired; called by the loop. */
CERVER_HIDDEN void http_events_loop_timeout (HttpEventStream *stream);

/** @internal @brief Prepares what the loop uses of a stream. */
CERVER_HIDDEN void http_events_loop_init (HttpEventStream *stream);

/** @internal @brief Sets the transport of a stream of a connection of HTTP/1.1; false without an event loop. */
CERVER_HIDDEN bool http_connection_events_prepare (HttpEventStream *stream);

/** @internal @brief Sets the transport of a stream of HTTP/2; false without an event loop. */
CERVER_HIDDEN bool http2_loop_events_prepare (HttpEventStream *stream);

#ifdef __cplusplus
}
#endif

#endif
