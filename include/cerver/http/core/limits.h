/**
 * @file cerver/http/core/limits.h
 * @brief The limits and the timeouts of the requests of an HttpCerver, and the lenient flags of its parser.
 */

#ifndef _CERVER_HTTP_CORE_LIMITS_H_
#define _CERVER_HTTP_CORE_LIMITS_H_

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_limits Limits
 * @ingroup http_core
 * @brief How big and how slow a request can be.
 *
 * The setters ignore a NULL HttpCerver. The size limits log a warning when the value is not a power of 2, and keep
 * it anyway; the timeouts take any value.
 * @{
 */

/**
 * @brief Sets the max size in bytes of the body of a request; a bigger request is answered with 413.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_body_size the size, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_BODY_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_body_size (
	HttpCerver *http_cerver, const size_t max_body_size
);

/**
 * @brief Sets the max size in bytes of the url of a request (its path and its query); a bigger url is answered with
 * 414.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_url_size the size, the limit is always active and 0 sets the default,
 * #HTTP_CERVER_DEFAULT_MAX_URL_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_url_size (
	HttpCerver *http_cerver, const size_t max_url_size
);

/**
 * @brief Sets the max size in bytes of all the headers of a request; bigger headers are answered with 431.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_header_size the size, the limit is always active (the parser does not have one of its own) and 0
 * sets the default, #HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE
 * @note Since 2.0b-83 it also limits the names and the values of all the headers of each part of a multipart body,
 * its filename included; the count starts again in each part.
 */
CERVER_EXPORT void http_cerver_set_max_header_size (
	HttpCerver *http_cerver, const size_t max_header_size
);

/**
 * @brief Sets the max number of headers of a request; more headers are answered with 431.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_headers the headers, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_HEADERS
 */
CERVER_EXPORT void http_cerver_set_max_headers (
	HttpCerver *http_cerver, const unsigned int max_headers
);

/**
 * @brief Sets the max size in bytes of all the headers of a response, with their names and the end of each line; a
 * header that does not fit is not added.
 *
 * The headers that every response has (http_cerver_add_responses_header ()) have the same limit, apart from it.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_response_headers_size the size, from #HTTP_CERVER_MIN_MAX_RESPONSE_HEADERS_SIZE to
 * #HTTP_HEADERS_LENGTH_MAX (one out of them is changed to the nearest); 0 sets the default,
 * #HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE
 * @note The Content-Type and the Content-Length that cerver writes (http_response_add_content_type_header (),
 * http_response_add_content_length_header ()) are never rejected by this limit, but the headers that are added after
 * them count their bytes.
 * @note Set it before the cerver starts; the headers that are added before it have the default. A response is created
 * without its cerver, so in a process with more than one HTTP cerver all the responses have the limit of the first one
 * that started, and when it ends, the one of another that is alive.
 * @since 2.1b-39
 */
CERVER_EXPORT void http_cerver_set_max_response_headers_size (
	HttpCerver *http_cerver, const size_t max_response_headers_size
);

/**
 * @brief Sets the max size in bytes of the value of a header that is not in the map of the HTTP headers (a custom
 * header, like the ones of a trace or the ones that a proxy adds), with the values of its repetitions joined; a
 * bigger value is answered with 431.
 *
 * The size of all the headers is still limited by http_cerver_set_max_header_size ().
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_custom_header_size the size, 0 disables the limit; the default is
 * #HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_custom_header_size (
	HttpCerver *http_cerver, const size_t max_custom_header_size
);

/**
 * @brief Sets the max number of parts of a multipart request; more parts are answered with 413.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_multipart_parts the parts, 0 disables the limit; the default is
 * #HTTP_CERVER_DEFAULT_MAX_MULTIPART_PARTS
 */
CERVER_EXPORT void http_cerver_set_max_multipart_parts (
	HttpCerver *http_cerver, const unsigned int max_multipart_parts
);

/**
 * @brief Sets the max size in bytes of each file of a multipart request; a bigger file is answered with 413.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_file_size the size, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_FILE_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_file_size (
	HttpCerver *http_cerver, const size_t max_file_size
);

/**
 * @brief Sets the seconds to receive the headers of a request; a client that is slower (like a slowloris) is
 * answered with 408.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] headers_timeout the seconds, 0 disables the timeout; the default is
 * #HTTP_CERVER_DEFAULT_HEADERS_TIMEOUT
 */
CERVER_EXPORT void http_cerver_set_headers_timeout (
	HttpCerver *http_cerver, const unsigned int headers_timeout
);

/**
 * @brief The same as http_cerver_set_headers_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] headers_timeout the milliseconds, 0 disables the timeout
 */
CERVER_EXPORT void http_cerver_set_headers_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int headers_timeout
);

/**
 * @brief Sets the seconds to receive a complete request (its headers and its body); a slower request is answered
 * with 408.
 *
 * While it is disabled, a body only needs to make progress before the idle timeout
 * (http_cerver_set_idle_timeout_milliseconds ()).
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] request_timeout the seconds, 0 disables the timeout; the default is
 * #HTTP_CERVER_DEFAULT_REQUEST_TIMEOUT
 */
CERVER_EXPORT void http_cerver_set_request_timeout (
	HttpCerver *http_cerver, const unsigned int request_timeout
);

/**
 * @brief The same as http_cerver_set_request_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] request_timeout the milliseconds, 0 disables the timeout
 */
CERVER_EXPORT void http_cerver_set_request_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int request_timeout
);

/**
 * @brief Sets the most milliseconds that a request whose handler deferred its response (http_receive_defer ()) waits
 * to be completed, from the deferral.
 *
 * A request that is not completed in time is answered with 503, or its connection is cut when its response already
 * started. The response starts when a thread begins to send it: when the time ends right then, the connection can be
 * cut before its first byte.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] timeout the milliseconds, 0 for no limit; the default is #HTTP_CERVER_DEFAULT_DEFERRED_TIMEOUT
 * @since 2.2
 */
CERVER_EXPORT void http_cerver_set_deferred_timeout (
	HttpCerver *http_cerver, const u32 timeout
);

/**
 * @brief Sets the most milliseconds that a connection waits without receiving anything.
 *
 * A request that had started is answered with 408, an empty connection is only closed.
 *
 * A wait that started before the stop of the cerver is not cut by it: with a timeout longer than the drain timeout and
 * its grace (#CERVER_DRAIN_GRACE_TIMEOUT), a client that sends nothing can keep the cerver from being drained.
 *
 * With CERVER_HANDLER_TYPE_EVENTS, a connection whose first bytes are already in its socket is not closed while its
 * event loop has too much to read to get to it: it is read when its turn comes, and its timeouts start then. Without
 * bytes it is closed in time. A loop that never catches up keeps such connections until the limit of connections of the
 * cerver (cerver_set_max_connections ()). Also the first bytes that come when the time of a connection just ended, and
 * that are read before it is closed, start that time again, only once. A connection that is kept between two requests is
 * not one of them: it is closed when its time ends.
 *
 * An idle connection of HTTP/2 is kept for another timeout while its client still receives the end of its last
 * responses: something of them is pending when the first timeout ends, and at least 16 KB of it are acknowledged in
 * each one after that. A shorter timeout asks for a faster client, about 3 KB/s with 5 seconds. A client that is
 * slower, or that stops reading for a complete timeout, like a player that is paused, can still lose the end of a
 * response.
 * The stop of the cerver does not wait for this timeout, only for the one of a connection that ends, as
 * http_cerver_set_send_timeout_milliseconds () tells.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] idle_timeout the milliseconds, 0 sets the default, #HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS
 */
CERVER_EXPORT void http_cerver_set_idle_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int idle_timeout
);

/**
 * @brief Sets the most milliseconds that all the sends of a response take together: its headers, its body and its
 * files.
 *
 * It applies also in a blocking socket with a longer SO_SNDTIMEO, so a client that stops reading costs that time in
 * total and not in each send; each piece of a stream has its own deadline.
 *
 * A client that reads all the time can also be too slow: what cerver did not give to the system when the timeout ends
 * is not sent, and the response is cut after its status, that was already sent. With the default,
 * #CERVER_DEFAULT_SEND_TIMEOUT (32 seconds), it can happen to a big response with a known length, from the memory or
 * from a file, and a slow client. A cerver that has them can set a longer timeout, or send the response by pieces with
 * a stream. There is not an exact speed that avoids it, it depends on the size of the response and on the buffers of
 * the system and of the client.
 *
 * A connection of HTTP/2 that ends waits for a client that still has 16 KB or more of its responses to read, also after
 * its GOAWAY and in the stop of the cerver: while the client acknowledges at least 16 KB in each 4 seconds, and then up
 * to 4 seconds more for the end of its side. One that sent nothing in the last 4 seconds, and whose system already
 * received almost everything, is not waited for, and neither is the one of a connection that ends with an error. With a
 * thread for each connection all of it takes this timeout at most, so a client that is slower can still lose the end of
 * a response; CERVER_HANDLER_TYPE_EVENTS waits up to 256 seconds.
 * In the stop it is also as long as the drain (cerver_set_drain_timeout ()), or as this timeout when it has none.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] send_timeout the milliseconds; the default is 0, that uses the send timeout of the cerver
 * (cerver_set_send_timeout (), in seconds)
 */
CERVER_EXPORT void http_cerver_set_send_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int send_timeout
);

/**
 * @brief Sets whether the send deadline of a response is renewed while its client takes it, in a cerver with the relief
 * of the pools on. It is then by default, but the relief is off until http_cerver_set_send_pressure_relief () turns it
 * on: without it no deadline is renewed, and the send timeout is all the time of the sends of a response.
 *
 * The deadline of the sends of a response is their send timeout, 32 seconds by default, and it used to be all the time
 * that they had together: a healthy client that needed longer for a large response got a part of it and a clean close.
 * When it is renewed, each time that the deadline passes, what the kernel of the client confirmed since the sends
 * started to wait, or since the last time, is compared with the least that a client has to take, the 8 KiB per second
 * of http_cerver_set_send_pressure_min_rate (): one that took it has the send timeout again, and one that did not ends
 * as before. So a client that does not read, or that takes less than that, still ends after the send timeout, and a
 * response never takes more than http_cerver_set_send_max_milliseconds () in total.
 *
 * It only applies to an HTTP cerver whose user did not choose a send timeout, with
 * http_cerver_set_send_timeout_milliseconds () or cerver_set_send_timeout (), also when it is the same as the default:
 * that one is still all the time that the sends of a response have together. A 0 is the default again: the deadline is
 * renewed when the two of them have a 0 or were never called. And it only applies with
 * http_cerver_set_send_pressure_relief () on, that is off by default: it is the one that protects the threads of a
 * pool from the clients that take long.
 *
 * In HTTP/2 a stream that waits with its window closed only has what left it, because its client can not take more
 * of it whatever it takes of its other streams. What had left it before that count started, and was still on its way
 * to its client, may not count: a client that fills its window at once and opens it again after more than a send
 * timeout can lose its response. By pieces, as each one starts its own count, it is what usually happens to that client
 * with threads, and it also happens with event loops. In any other moment what counts is what the client confirmed of
 * the whole connection since the send timeout started, so a stream that waits for its turn behind the others of a
 * client that reads them is not ended; and so a client that reads its other streams and opens the window of this one
 * only a little can be given the send timeout again, always within http_cerver_set_send_max_milliseconds ().
 * What fits in the window that a client starts with counts as taken: if it is more than the least of a send timeout,
 * 256 KiB with the defaults, a client that never opens it is given one more.
 * With an event loop, what a handler left in the queue of its stream when it returned, and the output of its
 * connection, are renewed the same way, each time that their send timeout passes; the most time of a response counts
 * from its first send, and what is in its queue is ended the next time that it is looked at, so up to one send
 * timeout after it, unless it only waits for its turn behind the other responses of its connection, as before. With
 * threads, a send timeout that ends in the middle of a frame closes the connection, with its other streams, as it
 * always did.
 *
 * Each piece of a stream (http_response_stream_write ()) has a deadline of its own, as before, and is given
 * its send timeout again in the same way, with what its client took since that piece first waited for it: the time
 * that a handler takes between two pieces is its own. A stream can last longer than
 * http_cerver_set_send_max_milliseconds (): once that time passed, a piece is not given its send timeout again only
 * when another request waits for a thread of the pool whose thread sends it, as ending the stream gives it one; the
 * one that a thread of the application sends, or one of another pool, goes on while its client takes it. A piece that
 * leaves before its deadline never asks: such a stream is not ended by this, and one that is can take a send timeout
 * more to end.
 *
 * In HTTP/2 the pool of a stream is the one of its endpoint, when it has one, and the requests that wait for the turn
 * of their own connection, with an event loop, are not ones that wait for a thread. What a handler left of a stream
 * by pieces when it returned leaves while its client takes it over the least rate, whatever time the stream had. With
 * threads, the end of a stream has its send timeout from when it has the socket that the others of its connection
 * write, and not from before that wait.
 *
 * So a client that stops reading ends after 32 seconds, or after 64 if its system had room to keep much of the
 * response: what is measured is what the kernel of the peer confirmed, that is not what its client read, and it counts
 * as taken in the first send timeout. A client that never reads, but whose kernel confirms 256 KiB after the sends
 * started to wait (8 KiB per second for the 32 seconds of the default), is given the send timeout once more, and ends
 * after two of them, because the second time it confirmed nothing. And the peer is the one of the socket: behind a
 * proxy it is the proxy that is measured, and not its client. A socket whose kernel does not tell what was confirmed,
 * like one of a UNIX domain, is never renewed.
 *
 * The kernel of a client confirms what it takes in steps, and not as its program reads. Once the buffer that a slow
 * client receives in is full, its kernel can wait to confirm more until the client read a good part of it, and with a
 * large buffer that can be longer than a send timeout. It is not rare for a client with a large buffer or window,
 * mostly for one that limits its own speed by receiving a lot and then waiting. So a client that is well above the
 * least rate can have a send timeout in which too little or nothing was confirmed, and its response ends there. The
 * rate that a client needs to be always safe is higher than the least, and depends on its buffer and on how it reads.
 * A cerver with large responses for those clients can have a longer send timeout of its own, that has to be enough for
 * the whole response because it is not given again, or a lower http_cerver_set_send_pressure_min_rate (), that still
 * needs something confirmed in each send timeout and also leaves the slow clients of a pool with their threads for
 * longer.
 *
 * The time that a handler takes between two sends of a response that is not a stream counts as the one of its client,
 * as it always did.
 *
 * The time of a response is counted by the thread of its loop: no handler of a loop should take about as long as the
 * send timeout. With a loop that late, a response can end before its client had all of its time.
 *
 * No deadline is renewed while its cerver stops: its stop waits for the send timeout that was running, as before, and
 * not for the most time of a response.
 *
 * A response that is renewed keeps its thread of the pool for longer than one send timeout, up to
 * http_cerver_set_send_max_milliseconds (). The requests that wait for a thread more than
 * cerver_set_overload_wait_timeout () are answered with a 503, as before, so a cerver with large responses and slow
 * clients needs a pool for the ones that it serves at once. With event loops, the streams of one connection of HTTP/2
 * use half of the threads of the pool at the most, and the 503 of one that waited goes after what its connection
 * already had to send.
 *
 * A response that was deferred (http_receive_defer ()) and that a thread of the application sends is renewed too, and
 * the relief does not watch that thread: no request that waits ends it. A client that keeps taking it has that thread
 * for longer than one send timeout: until http_cerver_set_send_max_milliseconds (), or until
 * http_cerver_set_deferred_timeout () passed since it was deferred, what comes first. That is 60 seconds with the
 * defaults, and 10 minutes without a deferred timeout. A stream by pieces is only bounded by the deferred timeout, and
 * without one it lasts while its client takes it. An application whose threads can not wait that long chooses a
 * send timeout, that is not renewed, or a shorter deferred timeout; a shorter most time bounds the responses that are
 * not streams by pieces. A client that does not read ends as the one of any other response, see above.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] progress false for the send timeout to be all the time of the sends of a response, as before 2.5
 * @since 2.5
 */
CERVER_EXPORT void http_cerver_set_send_progress (HttpCerver *http_cerver, const bool progress);

/**
 * @brief Returns whether the send deadline of a response is renewed while its client takes it.
 *
 * @param[in] http_cerver the HttpCerver
 * @return what http_cerver_set_send_progress () set, true by default, also when the relief that it needs is off; false
 * for a NULL HttpCerver
 * @since 2.5
 */
CERVER_EXPORT bool http_cerver_get_send_progress (const HttpCerver *http_cerver);

/**
 * @brief Sets the most milliseconds that the sends of a response take together when its deadline is renewed, see
 * http_cerver_set_send_progress ().
 *
 * With the ten minutes of the default, a response of 1 GiB needs a client that takes about 1.8 MB per second, and one
 * of 100 MiB about 175 KiB per second. A stream by pieces is not ended by this time alone, see
 * http_cerver_set_send_progress ().
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] send_max the milliseconds, 0 sets the default, #HTTP_CERVER_DEFAULT_SEND_MAX_MILLISECONDS
 * @since 2.5
 */
CERVER_EXPORT void http_cerver_set_send_max_milliseconds (
	HttpCerver *http_cerver, const unsigned int send_max
);

/**
 * @brief Returns the most milliseconds that the sends of a response take together when its deadline is renewed.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the milliseconds; 0 for a NULL HttpCerver
 * @since 2.5
 */
CERVER_EXPORT unsigned int http_cerver_get_send_max_milliseconds (const HttpCerver *http_cerver);

/**
 * @brief Sets whether the responses whose clients do not read end before their send timeout when their pool has no
 * threads left for other requests.
 *
 * A thread that sends a response waits for its client until the send timeout. Clients that ask for large responses and
 * do not read them keep those threads, and with as many of them as the pool has threads no other request is handled
 * until the timeout: this is what happens by default. With the relief, that is off until it is turned on here, while a
 * request keeps waiting for a thread and all the threads of the pool but one wait for their clients, the response
 * whose client takes the least ends as if its send timeout had passed, when that is less than 8 KiB per second (see
 * http_cerver_set_send_pressure_min_rate ()). One response ends at a time, and never more of them than requests wait.
 * In HTTP/1.x its connection is reset, so the system keeps nothing of what its client did not read, the responses
 * before it included; in HTTP/2 only its stream ends. Turning it on also renews the send deadline of a response while
 * its client takes it, see http_cerver_set_send_progress ().
 *
 * A client that takes more than the minimum keeps its thread, when it takes that much in the last two to four seconds
 * at any moment and since the response first waited for it, so one that takes its response in bursts needs around
 * twice as much, and when it took some of its response in the first second that it waited for it, half a second with
 * twice as many requests waiting as the pool has threads, or longer when it is far away (see below): a pool with more
 * downloads than threads serves them in turns, as without the relief. The address of a client is never looked at, as
 * the clients behind a proxy, or behind the same operator, share one.
 *
 * What a client takes is what its kernel confirmed since the response first waited for it, also while the thread was
 * sending: a client that reads fast and stops for a moment is a fast one. Its speed is the least of the one since
 * then and of the one of the last seconds: taking a few bytes once in a while does not raise it, and neither does a
 * fast start. A client that stopped for a while and reads again is slow until its speed since the first wait is over
 * the minimum too, however fast it reads now: after 30 seconds without reading, at twice the minimum, that is around
 * 20 seconds more. A response is looked at after a second of waiting, a quarter of a second with twice as many
 * requests waiting as the pool has threads; one that went on for a while before it first waited has that long more,
 * four seconds at most. A request has to wait through two looks in a row, a quarter of a second apart. A pool that is
 * not under pressure changes nothing: a slow client has its whole send timeout.
 *
 * What a client took of its response pays for the time that it is silent after it: a second for each 64 KiB, or for
 * each eight times the minimum when that is more, and two minutes at most. Its response does not end by the relief
 * before that time passed, so a client that takes a large part at once and then reads it slowly, as the ones that
 * limit their own speed do, keeps its thread. Only what left this machine pays. In HTTP/2, a response whose stream has
 * its window open waits for what its client does with the whole connection, so it also has the time that was paid with
 * the other responses of it: several of them can have it at once, and it lasts when the response that paid it already
 * ended. One whose own window was closed by its client only has its own time, and the ones of a connection that wait
 * at once share what it costs, eight of them at most: each one has as many times the time of its bytes, up to the two
 * minutes, and more than eight have the time of eight. What was taken before the first wait of a response pays from
 * that wait, however long ago it was taken. What the kernel of a client keeps without the client reading it can not be
 * told from what it reads, so it pays too: a client that never reads keeps its thread for as long as its buffer paid,
 * and one that took a large part and stops, for two minutes more at most, or until its send timeout when that is
 * before. A larger minimum, over 8 KiB per second, makes that time shorter.
 *
 * What the kernel of a client takes by itself is not what the client reads: the start of the response of a client that
 * never reads is confirmed, as much as its buffer holds, and then its kernel says that it has no room. A response
 * whose client has no room half a second after it first waited is counted from there, and it is watched for two
 * seconds more before it can end, or for what it paid when that is longer, however many requests wait. The window that
 * a stream of HTTP/2 starts with is the same: its client gave it without reading.
 *
 * A client that reads slowly from a buffer that is full is seen only when its kernel has room again, that with the
 * buffers of Linux by default is after it read around 100 KiB: under pressure, one that reads less than that in two
 * seconds, around 50 KiB per second, can be taken for one that does not read. A client that its network keeps slow is
 * seen as it takes, but a stream of HTTP/2 whose own window is closed is seen only when its client opens it again: one
 * that takes less than around 70 KiB per second, also because its network does not give it more, can end between two
 * of those times when a request waits. That is the speed of all its responses together when up to eight of a
 * connection wait at once; with more of them, each one needs around 9 KiB per second.
 *
 * What a client that is far away takes is not known before it is confirmed: the first second, or half a second, of its
 * response, and the half a second after which it has no room, are at least as long as two round trips to it and a
 * quarter of a second more, two seconds and a half at most. A client whose kernel still has room by then has that most
 * of them: what it did not confirm can be on its way through a network that is slow. With a round trip of more than
 * around 1.1 seconds, a client that reads can still end as one that does not. One that tells a false distance and
 * takes nothing can end up to four seconds and a half after its response first waited, and one that takes some of it
 * before that, later.
 *
 * The waits of the streams of HTTP/2 are the same: for the socket, for the window of the client or the turn of the
 * stream, and for room in what an event loop sends. What the client takes is counted for its whole connection: a
 * stream that waits behind the other ones of a client that reads them keeps its thread. A stream whose own window
 * was closed by its client is counted by itself: the other streams of its connection do not speak for it.
 *
 * A handler that waits for its client with http_event_stream_wait () keeps its thread and is not one of these
 * waits: the relief does not count it. With two of them in a pool it never finds all the threads but one waiting
 * for their clients, so no response ends by it; how long that wait lasts is what its application gave it.
 *
 * A response that was deferred (http_receive_defer ()) and that another thread sends is not one of them either: a
 * thread of the application, or of another pool, is not one that the pool of its connection gets back, so its wait
 * is not counted and its response is never ended by the relief. A client that does not read it has the whole send
 * timeout, and keeps that thread for it. Only the thread of the pool that sends it, as the one of its handler before
 * it returns, is counted. Without event loops the thread of the handler that deferred it waits until it is completed
 * and is not counted either: with two of them in a pool the relief does not act in it, as with those handlers.
 *
 * With a thread for each connection, an idle connection that its thread gave back to the queue of the pool is not
 * a request that waits: a free thread goes from one of them to the next in milliseconds. One that waited there for
 * a quarter of a second, four milliseconds more for each of them in the queue and a second at most, counts as one:
 * no thread could take it, and its client can have sent its next request. With every thread taken, an idle
 * connection that waited that long counts although its client sent nothing.
 *
 * The relief bounds what these clients cost, it does not remove it: each one that took almost nothing keeps a thread
 * for around two seconds and a half before its response can end, and longer when it paid for it (see above), so a pool
 * frees as many of them as it has threads in that time. A request that arrives behind many of them waits that long for
 * each group of them as large as the pool: around 40 seconds behind 64 in a pool of 4 threads. Without the relief each
 * of those groups keeps the pool for a send timeout. And a client that takes just over the minimum keeps its thread:
 * the minimum can be raised.
 *
 * The relief is off by default because it can also end the response of a client that does read. While the pool is
 * under pressure, that can be one that takes its response slowly, also when it started fast; one that stops for around
 * three seconds or more when it took nothing of it yet, or too little to pay for that time, however fast it reads the
 * rest: until it reads again, it looks like one that never will; and in HTTP/2 one that only tells what it read every
 * few megabytes, also at some hundreds of KiB per second. In a machine without CPU left it can be one that reads near
 * the minimum too. It was not measured there with clients that read faster.
 *
 * A limiter of the whole cerver with fewer places than the threads of its pool, http_limiter_set_max_concurrent (),
 * keeps a thread free from the clients that do not read, with the relief or without it: the requests over its places
 * are answered with a 503 right away, and do not wait for a thread. The ones that have a place and do not read keep
 * it for their whole send timeout, at least, as the pool has a free thread and is not under pressure. With as many
 * places as threads nothing is left to answer that 503, so the requests wait and only the relief ends the responses
 * before their send timeout.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] relief true to end them; false, the default, for responses that always wait until their send timeout
 * @note A proxy that keeps the responses for its clients (the default of nginx, up to 1 GiB of each one) never
 * waits: the clients behind it do not reach these threads.
 * @note Without event loops, the streams of a connection of HTTP/2 share its socket: a response that ends while its
 * thread writes in it ends the connection, and its other streams with it, as a send timeout does.
 * @note In a pool with a single thread, a response whose client takes less than the minimum for more than a second
 * ends when another request keeps waiting.
 * @note A process tells the relief of 32 HTTP cervers apart: the ones after them keep the defaults, without it.
 * @note Whether a client has room is known since Linux 5.4. Before it, what the kernel of a client took counts as
 * taken, and a client that does not read keeps its thread for around four seconds.
 */
CERVER_EXPORT void http_cerver_set_send_pressure_relief (
	HttpCerver *http_cerver, const bool relief
);

/**
 * @brief Returns whether the responses of an HttpCerver end before their send timeout when their pool has no threads
 * left, see http_cerver_set_send_pressure_relief ().
 *
 * @param[in] http_cerver the HttpCerver
 * @return true when they do; false when they do not, the default, and for a NULL HttpCerver
 */
CERVER_EXPORT bool http_cerver_get_send_pressure_relief (const HttpCerver *http_cerver);

/**
 * @brief Sets the bytes per second that a client has to take to keep its thread in a pool that has none left for
 * other requests, see http_cerver_set_send_pressure_relief (). It does not turn the relief on.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] min_rate the bytes per second; the default is 8192, that 0 sets again
 */
CERVER_EXPORT void http_cerver_set_send_pressure_min_rate (
	HttpCerver *http_cerver, const u64 min_rate
);

/**
 * @brief Returns the bytes per second that a client has to take to keep its thread in a pool under pressure.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the bytes per second; 0 for a NULL HttpCerver
 */
CERVER_EXPORT u64 http_cerver_get_send_pressure_min_rate (const HttpCerver *http_cerver);

/**
 * @brief Returns how many responses ended before their send timeout to free a thread of their pool.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the responses, 0 for a NULL HttpCerver
 */
CERVER_EXPORT u64 http_cerver_get_send_pressure_cuts (const HttpCerver *http_cerver);

/**
 * @brief Sets whether a connection is kept after a request for the next one of its client, when the client
 * asked for it and its response tells where it ends.
 *
 * Without this call a cerver of CERVER_HANDLER_TYPE_EVENTS keeps its connections and the other handler types
 * close each one after its response.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] keep_alive true to keep the connections, false to close each one after its response
 * @warning With a handler type that is not CERVER_HANDLER_TYPE_EVENTS a connection that is kept uses a thread of
 * the pool of the cerver while it waits for its next request, up to the timeout of
 * http_cerver_set_keep_alive_timeout ().
 * @since 2.1b-16
 */
CERVER_EXPORT void http_cerver_set_keep_alive (
	HttpCerver *http_cerver, const bool keep_alive
);

/**
 * @brief Sets the most seconds that a connection that is kept waits for its next request, then it is closed
 * without a response.
 *
 * Behind a proxy that keeps its connections it has to be more than the time that the proxy keeps an idle one,
 * so the proxy is the one that closes them: a proxy that sends a request through a connection that the cerver
 * is closing answers 502.
 *
 * With CERVER_HANDLER_TYPE_EVENTS it is also the timeout of an idle connection of HTTP/2, that is kept for another one
 * while its client still receives the end of its last responses, as http_cerver_set_idle_timeout_milliseconds () tells.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] keep_alive_timeout the seconds, 0 sets the default, #HTTP_CERVER_DEFAULT_KEEP_ALIVE_TIMEOUT
 * @since 2.1b-16
 */
CERVER_EXPORT void http_cerver_set_keep_alive_timeout (
	HttpCerver *http_cerver, const unsigned int keep_alive_timeout
);

/**
 * @brief The same as http_cerver_set_keep_alive_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] keep_alive_timeout the milliseconds, 0 sets the default,
 * #HTTP_CERVER_DEFAULT_KEEP_ALIVE_TIMEOUT_MILLISECONDS
 * @since 2.1b-16
 */
CERVER_EXPORT void http_cerver_set_keep_alive_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int keep_alive_timeout
);

/**
 * @brief Sets the most requests that a connection handles: the response of the last one has
 * "Connection: close" and the connection is closed after it.
 *
 * Behind a proxy that keeps its connections it has to be more than the requests that the proxy sends through
 * one of them.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] keep_alive_requests the requests, 0 disables the limit; the default is
 * #HTTP_CERVER_DEFAULT_KEEP_ALIVE_REQUESTS
 * @since 2.1b-16
 */
CERVER_EXPORT void http_cerver_set_keep_alive_requests (
	HttpCerver *http_cerver, const unsigned int keep_alive_requests
);

/**
 * @brief Sets the time that the thread of a pool that answered a request of a connection that is kept looks for
 * the next request of that connection, to handle it by itself.
 *
 * A request that arrives in that time is read, parsed and handled by the thread that answered the one before it:
 * it does not wait for its event loop nor for another thread, that cost more than the request of a quick client.
 * The thread looks for it without sleeping, so a connection whose client did not send it in time is looked
 * for less often (once in 2, 4 ... 64 requests) until one arrives in time again. A thread never does it while
 * another request waits for a thread of its pool, and it stops looking when one arrives: the cerver gains with
 * it while it has threads without work, and it changes nothing when all of them are busy. A request that is
 * not complete in what the thread read, that needs its authentication before its body or that belongs to
 * another pool goes back to the event loop as it is.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] microseconds the time, #HTTP_CERVER_KEEP_ALIVE_FOLLOW_SHORT is one to start with; 0 disables it,
 * the connection always goes back to its event loop: it is the default (#HTTP_CERVER_DEFAULT_KEEP_ALIVE_FOLLOW)
 * @note Only with CERVER_HANDLER_TYPE_EVENTS: with the other handler types a thread already has its connection.
 * @warning A thread that looks for a request uses its processor all that time. It pays when the clients send
 * their next request at once and the cerver has threads and processors without work; a cerver that shares its
 * processors with other work (its clients, in a test) can lose more than it gains.
 * @since 2.1b-17
 */
CERVER_EXPORT void http_cerver_set_keep_alive_follow (
	HttpCerver *http_cerver, const unsigned int microseconds
);

/**
 * @brief Sets whether the threads of the pools read the next request of a connection that is kept.
 *
 * With it the next request of an idle connection is read, parsed and handled by a thread of the pool of the
 * request before it, without its event loop, the way a thread of CERVER_HANDLER_TYPE_THREADS handles its own
 * connection. The event loop still reads it when that pool has no place for it (it is full, or requests already
 * wait for it in the loop) or the cerver rejects its requests, so a request waits and is refused like any other.
 * A request that is not complete in what the thread read goes back to the event loop with the time of any
 * request, and one of another pool goes to that pool.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] pool_read true for the threads of the pools to read it, the default
 * (#HTTP_CERVER_DEFAULT_KEEP_ALIVE_POOL_READ); false for the event loop to read every request
 * @note Only with CERVER_HANDLER_TYPE_EVENTS and connections that are kept (http_cerver_set_keep_alive ()).
 * @since 2.1b-19
 */
CERVER_EXPORT void http_cerver_set_keep_alive_pool_read (
	HttpCerver *http_cerver, const bool pool_read
);

/**
 * @brief Sets whether http_receive_is_client_gone () takes a client that closed its side of the connection
 * (HTTP_CLIENT_STATE_CLOSED) as gone.
 *
 * A client that uses a half-close to end its request still waits for the response.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] half_close_is_gone true to take it as gone; the default is #HTTP_CERVER_DEFAULT_HALF_CLOSE_IS_GONE
 */
CERVER_EXPORT void http_cerver_set_half_close_is_gone (
	HttpCerver *http_cerver, const bool half_close_is_gone
);

/**
 * @brief Sets the lenient flags of the parser of every request.
 *
 * Each flag accepts requests that the strict mode answers with 400; a warning is logged for each flag that is
 * enabled.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] lenient the HttpParserLenient flags combined with |, the values out of #HTTP_PARSER_LENIENT_ALL are
 * dropped; the default is HTTP_PARSER_LENIENT_NONE (the strict mode)
 * @warning Each flag can open the cerver to request smuggling or cache poisoning attacks.
 */
CERVER_EXPORT void http_cerver_set_parser_lenient (
	HttpCerver *http_cerver, const unsigned int lenient
);

/**
 * @brief Returns the lenient flags of the parser of every request.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the HttpParserLenient flags combined with | that http_cerver_set_parser_lenient () kept, or
 * HTTP_PARSER_LENIENT_NONE (the strict mode) without an HttpCerver
 * @threadsafety Safe from any thread once the cerver started.
 * @since 2.1b-21
 */
CERVER_EXPORT unsigned int http_cerver_get_parser_lenient (
	const HttpCerver *http_cerver
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
