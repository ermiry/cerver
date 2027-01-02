/**
 * @file cerver/http/core/limits.h
 * @brief The limits and the timeouts of the requests of a CerverHttp, and the lenient flags of its parser.
 */

#ifndef _CERVER_HTTP_CORE_LIMITS_H_
#define _CERVER_HTTP_CORE_LIMITS_H_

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
 * The setters ignore a NULL CerverHttp. The size limits log a warning when the value is not a power of 2, and keep
 * it anyway; the timeouts take any value.
 * @{
 */

/**
 * @brief The pairs that a query or a form can have, see cerver_http_pairs_set_max ().
 *
 * @since 3.0b-44
 */
#define CERVER_HTTP_PAIRS_DEFAULT_MAX				(1 << 12)

/**
 * @brief Sets the pairs that the query of a request can have, and the ones of its form (a body with the type
 * application/x-www-form-urlencoded): a request with more in one of them is answered with 400 and its handler does not
 * run.
 *
 * The value is of the whole process, for every cerver of it, and it can be changed before or after they start; the
 * requests that are being handled keep the one that they found.
 *
 * @param[in] max the pairs, #CERVER_HTTP_PAIRS_DEFAULT_MAX by default; 0 for no limit
 * @threadsafety Thread safe.
 * @since 3.0b-44
 */
CERVER_EXPORT void cerver_http_pairs_set_max (const size_t max);

/**
 * @brief Returns the pairs that a query or a form can have (cerver_http_pairs_set_max ()).
 *
 * @return the pairs, 0 for no limit
 * @threadsafety Thread safe.
 * @since 3.0b-44
 */
CERVER_EXPORT size_t cerver_http_pairs_get_max (void);

/**
 * @brief Sets the max size in bytes of the body of a request; a bigger request is answered with 413.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_body_size the size, 0 disables the limit; the default is #CERVER_HTTP_DEFAULT_MAX_BODY_SIZE
 */
CERVER_EXPORT void cerver_http_set_max_body_size (
	CerverHttp *http_cerver, const size_t max_body_size
);

/**
 * @brief Sets the max size in bytes of the url of a request (its path and its query); a bigger url is answered with
 * 414.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_url_size the size, the limit is always active and 0 sets the default,
 * #CERVER_HTTP_DEFAULT_MAX_URL_SIZE
 */
CERVER_EXPORT void cerver_http_set_max_url_size (
	CerverHttp *http_cerver, const size_t max_url_size
);

/**
 * @brief Sets the max size in bytes of all the headers of a request; bigger headers are answered with 431.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_header_size the size, the limit is always active (the parser does not have one of its own) and 0
 * sets the default, #CERVER_HTTP_DEFAULT_MAX_HEADER_SIZE
 * @note It is also the limit of the names and the values of all the headers of each part of a multipart body, its
 * filename included.
 */
CERVER_EXPORT void cerver_http_set_max_header_size (
	CerverHttp *http_cerver, const size_t max_header_size
);

/**
 * @brief Sets the max size in bytes of all the headers of a response, with their names and the end of each line; a
 * header that does not fit is not added.
 *
 * The headers that every response has (cerver_http_add_responses_header ()) have the same limit, apart from it.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_response_headers_size the size, from #CERVER_HTTP_MIN_MAX_RESPONSE_HEADERS_SIZE to
 * #HTTP_HEADERS_BUFFER_LIMIT (one out of them is changed to the nearest); 0 sets the default,
 * #CERVER_HTTP_DEFAULT_MAX_RESPONSE_HEADERS_SIZE
 * @note Set it before the headers of every response are added, and before the cerver starts.
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_set_max_response_headers_size (
	CerverHttp *http_cerver, const size_t max_response_headers_size
);

/**
 * @brief Sets the max number of headers of a request; more headers are answered with 431.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_headers the headers, 0 disables the limit; the default is #CERVER_HTTP_DEFAULT_MAX_HEADERS
 */
CERVER_EXPORT void cerver_http_set_max_headers (
	CerverHttp *http_cerver, const unsigned int max_headers
);

/**
 * @brief Sets the max size in bytes of the value of a header that is not in the map of the HTTP headers (a custom
 * header, like the ones of a trace or the ones that a proxy adds), with the values of its repetitions joined; a
 * bigger value is answered with 431.
 *
 * The size of all the headers is still limited by cerver_http_set_max_header_size ().
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_custom_header_size the size, 0 disables the limit; the default is
 * #CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE
 */
CERVER_EXPORT void cerver_http_set_max_custom_header_size (
	CerverHttp *http_cerver, const size_t max_custom_header_size
);

/**
 * @brief Sets the max number of parts of a multipart request; more parts are answered with 413.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_multipart_parts the parts, 0 disables the limit; the default is
 * #CERVER_HTTP_DEFAULT_MAX_MULTIPART_PARTS
 */
CERVER_EXPORT void cerver_http_set_max_multipart_parts (
	CerverHttp *http_cerver, const unsigned int max_multipart_parts
);

/**
 * @brief Sets the max size in bytes of each file of a multipart request; a bigger file is answered with 413.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_file_size the size, 0 disables the limit; the default is #CERVER_HTTP_DEFAULT_MAX_FILE_SIZE
 */
CERVER_EXPORT void cerver_http_set_max_file_size (
	CerverHttp *http_cerver, const size_t max_file_size
);

/**
 * @brief Sets the seconds to receive the headers of a request; a client that is slower (like a slowloris) is
 * answered with 408.
 *
 * It is also the time that a header block of a connection of HTTP/2 has to end, counted from the first bytes
 * of its HEADERS frame: the frames that continue it do not renew it. A frame that did not arrive whole has the same
 * time, unless it is a DATA frame of a body that is being received, that has the times of its request. A connection
 * whose block or frame does not end in time ends with a GOAWAY frame with CANCEL. With this timeout disabled, the one
 * of the request (cerver_http_set_request_timeout ()) is used.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] headers_timeout the seconds, 0 disables the timeout; the default is
 * #CERVER_HTTP_DEFAULT_HEADERS_TIMEOUT
 */
CERVER_EXPORT void cerver_http_set_headers_timeout (
	CerverHttp *http_cerver, const unsigned int headers_timeout
);

/**
 * @brief The same as cerver_http_set_headers_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] headers_timeout the milliseconds, 0 disables the timeout
 */
CERVER_EXPORT void cerver_http_set_headers_timeout_milliseconds (
	CerverHttp *http_cerver, const unsigned int headers_timeout
);

/**
 * @brief Sets the seconds to receive a complete request (its headers and its body); a slower request is answered
 * with 408.
 *
 * While it is disabled, a body only needs to make progress before the idle timeout
 * (cerver_http_set_idle_timeout_milliseconds ()).
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] request_timeout the seconds, 0 disables the timeout; the default is
 * #CERVER_HTTP_DEFAULT_REQUEST_TIMEOUT
 */
CERVER_EXPORT void cerver_http_set_request_timeout (
	CerverHttp *http_cerver, const unsigned int request_timeout
);

/**
 * @brief The same as cerver_http_set_request_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] request_timeout the milliseconds, 0 disables the timeout
 */
CERVER_EXPORT void cerver_http_set_request_timeout_milliseconds (
	CerverHttp *http_cerver, const unsigned int request_timeout
);

/**
 * @brief Sets the most milliseconds that a connection waits without receiving anything.
 *
 * A request that had started is answered with 408, an empty connection is only closed.
 *
 * A connection whose first bytes are already in its socket is not closed while its event loop has too much to read to
 * get to it: it is read when its turn comes, and its timeouts start then. It is the same with the first bytes of the
 * next request of a connection that was kept. Without bytes it is closed in time, also by a loop that is behind.
 *
 * A loop that never catches up keeps such connections until the limit of connections of the cerver
 * (cerver_set_max_connections ()): a handler that takes long belongs in a pool.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] idle_timeout the milliseconds, 0 sets the default, #CERVER_HTTP_DEFAULT_IDLE_TIMEOUT_MILLISECONDS
 */
CERVER_EXPORT void cerver_http_set_idle_timeout_milliseconds (
	CerverHttp *http_cerver, const unsigned int idle_timeout
);

/**
 * @brief Sets the most milliseconds that all the sends of a response take together: its headers, its body and its
 * files.
 *
 * It applies also in a blocking socket with a longer SO_SNDTIMEO, so a client that stops reading costs that time in
 * total and not in each send. Each piece of a stream has its own deadline in a cerver with a thread for each connection;
 * in one with event loops they share it.
 *
 * A response of HTTP/2 or HTTP/3 shares its connection with others, so once its handler returned it gets the whole time
 * again while its client takes it, at least 16 KB of its body each time. So does a deferred one that its event loop
 * writes, as the ones of a gateway and of cerver_http_response_stream_on_drained (), but not while a thread waits for its
 * client. While its handler runs the time is a total, as in HTTP/1.1. One that waited for its turn while the other ones
 * of its connection were sent gets it again too, at most four times in a row, and only once in the whole response while
 * its handler runs: a client keeps a thread that writes to it for two of these times at most.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] send_timeout the milliseconds; the default is 0, that uses the send timeout of the cerver
 * (cerver_set_send_timeout (), in seconds)
 */
CERVER_EXPORT void cerver_http_set_send_timeout_milliseconds (
	CerverHttp *http_cerver, const unsigned int send_timeout
);

/**
 * @brief Sets whether a response gets its send timeout again while its client takes it, in a cerver with the relief of
 * the pools on. It is then by default, but the relief is off until cerver_http_set_send_pressure_relief () turns it on:
 * without it, this changes nothing.
 *
 * The send timeout, 32 seconds by default, is all the time that a response waits for its client, so a healthy client that
 * needs longer for a large one gets only a part of it. With this, when that time ends, what the client confirmed since the
 * response started to wait, or since the last time, is compared with the least that a client has to take, the 8 KiB per
 * second of cerver_http_set_send_pressure_min_rate (): one that took it has the send timeout again, and one that did not
 * ends as before. The times that it gives are never more than cerver_http_set_send_max_milliseconds () together.
 *
 * It only applies when nobody chose a send timeout, with cerver_http_set_send_timeout_milliseconds (),
 * cerver_set_send_timeout () or the settings of the endpoint, also when it is the same as the default: that one is still
 * all the time of the response. A 0 is the default again. It is for the cervers with event loops: in one with a thread for
 * each connection the send timeout is always all the time.
 *
 * In HTTP/2 and HTTP/3 what counts is what the client confirmed of its whole connection, as a stream that waits for its
 * turn is not one of a client that does not read. When the client closed the window of the stream, only what left that
 * stream counts. What makes a response of theirs go on without this, see cerver_http_set_send_timeout_milliseconds (),
 * still does, also after the most time.
 *
 * A stream by pieces (cerver_http_response_stream_write ()) can last longer than the most time: after it, it only ends
 * when a request waits for a thread of the pool whose thread sends it, with none of them free and up to a second later
 * too. A deferred response that nobody completed also
 * ends with the deadline of its request, whatever its client takes.
 *
 * What is measured is what the system of the client confirmed, not what its program read. A client that never reads,
 * but whose system has room for the least of a send timeout, 256 KiB with the defaults, gets one more. So does one that
 * stops after it took enough: the time that runs then was given for what it took before. And a system with
 * a large buffer can confirm nothing for longer than a send timeout while its program reads from it, so a client that
 * is over the least can still end. A cerver with large responses for those clients can choose a longer send timeout, that
 * has to be enough for the whole response. Behind a proxy, the client is the proxy. A socket that does not tell what was
 * confirmed, as one of a UNIX domain, is never given more time.
 *
 * No response gets its time again while its cerver stops.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] progress false for the send timeout to be all the time of a response
 * @since 3.0b-52
 */
CERVER_EXPORT void cerver_http_set_send_progress (CerverHttp *http_cerver, const bool progress);

/**
 * @brief Returns whether a response gets its send timeout again while its client takes it.
 *
 * @param[in] http_cerver the CerverHttp
 * @return what cerver_http_set_send_progress () set, true by default, also when the relief that it needs is off; false
 * for a NULL CerverHttp
 * @since 3.0b-52
 */
CERVER_EXPORT bool cerver_http_get_send_progress (const CerverHttp *http_cerver);

/**
 * @brief Sets the most milliseconds that a response waits for its client when it gets its send timeout again, see
 * cerver_http_set_send_progress (). They count from its first wait. The first send timeout is always whole, also when it is
 * longer than this. A response of HTTP/3 has a whole one again when its handler returns, and it is looked at each half of
 * one then, so it can end up to a send timeout and a half later than this.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] send_max the milliseconds, 0 sets the default, #CERVER_HTTP_DEFAULT_SEND_MAX_MILLISECONDS
 * @since 3.0b-52
 */
CERVER_EXPORT void cerver_http_set_send_max_milliseconds (CerverHttp *http_cerver, const unsigned int send_max);

/**
 * @brief Returns the most milliseconds that a response waits for its client when it gets its send timeout again.
 *
 * @param[in] http_cerver the CerverHttp
 * @return the milliseconds; 0 for a NULL CerverHttp
 * @since 3.0b-52
 */
CERVER_EXPORT unsigned int cerver_http_get_send_max_milliseconds (const CerverHttp *http_cerver);

/**
 * @brief Sets how much memory the responses that their clients did not read yet take before they keep their threads.
 *
 * A thread of a pool that sends a whole response does not wait for its client: the event loop of its connection ends it,
 * and the thread takes the next request. The bytes of the response stay in memory until its client reads them, or until
 * the send timeout. Once the responses of the cerver keep this much, the thread of one of more than 1 MB waits for its
 * client to read most of it.
 *
 * The files are not in memory, so they are not counted. A stream (cerver_http_response_stream_write ()) always waits,
 * with more than 1 MB that its client did not read.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] max_memory the bytes, 0 for no limit; the default is #CERVER_HTTP_DEFAULT_MAX_OUTPUT_MEMORY
 * @warning It is not a limit of the memory of the cerver: the smaller responses and the ones of the handlers that run in
 * an event loop never wait, and each thread can keep one more over it.
 * @since 3.0b-47
 */
CERVER_EXPORT void cerver_http_set_max_output_memory (
	CerverHttp *http_cerver, const size_t max_memory
);

/**
 * @brief Sets whether the responses whose clients do not read end before their send timeout when their pool has no
 * threads left for other requests.
 *
 * A thread that sends a stream, or a response over the limit of cerver_http_set_max_output_memory (), waits for its
 * client until the send timeout. Clients that do not read keep those threads, and with as many of them as the pool has
 * threads no other request is handled until the timeout: this is what happens by default. With the relief, that is off
 * until it is turned on here, while a request keeps waiting for a thread and all the threads of the pool but one wait
 * for their clients, the response whose client takes the least ends as if its send timeout had passed, when that is
 * less than 8 KiB per second (see cerver_http_set_send_pressure_min_rate ()). One response ends at a time, and never
 * more of them than requests wait. In HTTP/1.x its connection is reset, so the system keeps nothing of what its client
 * did not read, the responses before it included; in HTTP/2 and HTTP/3 only its stream ends.
 *
 * A client that takes more than the minimum keeps its thread, when it takes that much in the last two to four seconds
 * at any moment, so one that takes its response in bursts needs around twice as much, and when it took some of its
 * response in the first second that it waited for it, half a second with twice as many requests waiting as the pool has
 * threads, or longer when it is far away (see below): a pool with more downloads than threads serves them in turns, as
 * without the relief. The address of a client is never looked at, as the clients behind a proxy, or behind the same
 * operator, share one.
 *
 * What a client takes is what its kernel confirmed since the response first waited for it, also while the thread was
 * writing: a client that reads fast and stops for a moment is a fast one. Its speed is the least of the one since then
 * and of the one of the last seconds: taking a few bytes once in a while does not raise it, and neither does a fast
 * start. The time that a handler takes to write more, once all that it wrote left the cerver, is not of its client. A
 * response is looked at after a second of waiting, a quarter of a second with twice as many requests waiting as the
 * pool has threads; one that went on for a while before it first waited has that long more, four seconds at most. A
 * request has to wait through two looks in a row, a quarter of a second apart. A pool that is not under pressure
 * changes nothing: a slow client has its whole send timeout.
 *
 * What a client took of its response pays for the time that it is silent after it: a second for each 64 KiB, or for
 * each eight times the minimum when that is more, and two minutes at most. Its response does not end by the relief
 * before that time passed, so a client that takes a large part at once and then reads it slowly, as the ones that limit
 * their own speed do, keeps its thread. Only what left this machine pays, and in HTTP/3 only what the client confirmed
 * of the stream. In HTTP/2 and HTTP/3, a response whose stream has its window open waits for what its client does with
 * the whole connection, so it also has the time that was paid with the other responses of it. One whose own window was
 * closed by its client only has its own time, and the ones of a connection that wait at once share what it costs, eight
 * of them at most: each one has as many times the time of its bytes, up to the two minutes. What the kernel of a
 * client, or its library in HTTP/3, keeps without the client reading it can not be told from what it reads, so it pays
 * too: a client that took a large part and stops keeps its thread for two minutes more at most, or until its send
 * timeout when that is before. A larger minimum makes that time shorter.
 *
 * What the kernel of a client takes by itself is not what the client reads: the start of the response of a client that
 * never reads is confirmed, as much as its buffer holds, and then its kernel says that it has no room. A response whose
 * client has no room half a second after it first waited is counted from there, and it is watched for two seconds more
 * before it can end, or for what it paid when that is longer, however many requests wait. The window that a stream of
 * HTTP/2 or HTTP/3 starts with is the same: its client gave it without reading.
 *
 * A client that reads slowly from a buffer that is full is seen only when its kernel has room again, that with the
 * buffers of Linux by default is after it read around 100 KiB: under pressure, one that reads less than that in two
 * seconds, around 50 KiB per second, can be taken for one that does not read. A client that its network keeps slow is
 * seen as it takes, and so is one whose buffer is small; but a stream whose own window is closed is seen only when its
 * client opens it again.
 *
 * What a client that is far away takes is not known before it is confirmed: the first second, or half a second, of its
 * response, and the half a second after which it has no room, are at least as long as two round trips to it and a
 * quarter of a second more, two seconds and a half at most. A client that still has room by then has that most of them:
 * what it did not confirm can be on its way through a network that is slow. With a round trip of more than around 1.1
 * seconds, a client that reads can still end as one that does not.
 *
 * What the client of a stream of HTTP/2 or HTTP/3 takes is counted for its whole connection: a stream that waits behind
 * the other ones of a client that reads them keeps its thread. A stream whose own window was closed by its client is
 * counted by itself: the other streams of its connection do not speak for it.
 *
 * A response that was deferred (cerver_http_context_defer ()) and that another thread sends is not one of them: a
 * thread of the application, or of another pool, is not one that the pool of its connection gets back, so its wait is
 * not counted and its response is never ended by the relief. A client that does not read it has the whole send timeout,
 * and keeps that thread for it.
 *
 * The relief bounds what these clients cost, it does not remove it: one that took almost nothing keeps a thread for
 * around two and a half seconds, half of one to settle and two more watched, and longer when it paid for it. A request
 * waits that long for each group of them, as many as the pool has threads, that is before it in the queue: with 4
 * threads and 64 of them, around 40 seconds. And a client that takes just over the minimum keeps its thread: the
 * minimum can be raised.
 *
 * The relief is off by default because it can also end the response of a client that does read, while the pool is under
 * pressure: one that takes its response slowly, or one that stops for around three seconds or more when it took too
 * little to pay for that time.
 *
 * Turning it on also gives the send timeout again to a response while its client takes it, see
 * cerver_http_set_send_progress ().
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] relief true to end them; false, the default, for responses that always wait until their send timeout
 * @note In a pool with a single thread, a response whose client takes less than the minimum for more than a second ends
 * when another request keeps waiting.
 * @note A proxy that keeps the responses for its clients (the default of nginx, up to 1 GiB of each one) never waits: the
 * clients behind it do not reach these threads.
 * @note Whether a client has room is known since Linux 5.4, and always in HTTP/3. Before it, what the kernel of a client
 * took counts as taken, and a client that does not read keeps its thread for around four seconds.
 * @since 3.0b-52
 */
CERVER_EXPORT void cerver_http_set_send_pressure_relief (
	CerverHttp *http_cerver, const bool relief
);

/**
 * @brief Returns whether the responses of a cerver end before their send timeout when their pool has no threads left,
 * see cerver_http_set_send_pressure_relief ().
 *
 * @param[in] http_cerver the CerverHttp
 * @return true when they do; false when they do not, the default, and for a NULL CerverHttp
 * @since 3.0b-52
 */
CERVER_EXPORT bool cerver_http_get_send_pressure_relief (const CerverHttp *http_cerver);

/**
 * @brief Sets the bytes per second that a client has to take to keep its thread in a pool that has none left for other
 * requests, see cerver_http_set_send_pressure_relief ().
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] min_rate the bytes per second; the default is 8192, that 0 sets again
 * @since 3.0b-52
 */
CERVER_EXPORT void cerver_http_set_send_pressure_min_rate (
	CerverHttp *http_cerver, const u64 min_rate
);

/**
 * @brief Returns the bytes per second that a client has to take to keep its thread in a pool under pressure.
 *
 * @param[in] http_cerver the CerverHttp
 * @return the bytes per second; 0 for a NULL CerverHttp
 * @since 3.0b-52
 */
CERVER_EXPORT u64 cerver_http_get_send_pressure_min_rate (const CerverHttp *http_cerver);

/**
 * @brief Returns how many responses ended before their send timeout to free a thread of their pool.
 *
 * @param[in] http_cerver the CerverHttp
 * @return the responses, 0 for a NULL CerverHttp
 * @since 3.0b-52
 */
CERVER_EXPORT u64 cerver_http_get_send_pressure_cuts (const CerverHttp *http_cerver);

/**
 * @brief Sets whether a connection is kept after a request for the next one of its client, when the client
 * asked for it and its response tells where it ends.
 *
 * Without this call a cerver of CERVER_HANDLER_TYPE_EVENTS keeps its connections and the other handler types
 * close each one after its response.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] keep_alive true to keep the connections, false to close each one after its response
 * @warning With a handler type that is not CERVER_HANDLER_TYPE_EVENTS a connection that is kept uses a thread of
 * the pool of the cerver while it waits for its next request, up to the timeout of
 * cerver_http_set_keep_alive_timeout ().
 * @since 3.0b-5
 */
CERVER_EXPORT void cerver_http_set_keep_alive (
	CerverHttp *http_cerver, const bool keep_alive
);

/**
 * @brief Sets the most seconds that a connection that is kept waits for its next request, then it is closed
 * without a response.
 *
 * Behind a proxy that keeps its connections it has to be more than the time that the proxy keeps an idle one,
 * so the proxy is the one that closes them: a proxy that sends a request through a connection that the cerver
 * is closing answers 502.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] keep_alive_timeout the seconds, 0 sets the default, #CERVER_HTTP_DEFAULT_KEEP_ALIVE_TIMEOUT
 * @since 3.0b-5
 */
CERVER_EXPORT void cerver_http_set_keep_alive_timeout (
	CerverHttp *http_cerver, const unsigned int keep_alive_timeout
);

/**
 * @brief The same as cerver_http_set_keep_alive_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] keep_alive_timeout the milliseconds, 0 sets the default,
 * #CERVER_HTTP_DEFAULT_KEEP_ALIVE_TIMEOUT_MILLISECONDS
 * @since 3.0b-5
 */
CERVER_EXPORT void cerver_http_set_keep_alive_timeout_milliseconds (
	CerverHttp *http_cerver, const unsigned int keep_alive_timeout
);

/**
 * @brief Sets the most requests that a connection handles: the response of the last one has
 * "Connection: close" and the connection is closed after it.
 *
 * Behind a proxy that keeps its connections it has to be more than the requests that the proxy sends through
 * one of them.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] keep_alive_requests the requests, 0 disables the limit; the default is
 * #CERVER_HTTP_DEFAULT_KEEP_ALIVE_REQUESTS
 * @since 3.0b-5
 */
CERVER_EXPORT void cerver_http_set_keep_alive_requests (
	CerverHttp *http_cerver, const unsigned int keep_alive_requests
);

/**
 * @brief Sets whether http_receive_is_client_gone () takes a client that closed its side of the connection
 * (HTTP_CLIENT_STATE_CLOSED) as gone.
 *
 * A client that uses a half-close to end its request still waits for the response.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] half_close_is_gone true to take it as gone; the default is #CERVER_HTTP_DEFAULT_HALF_CLOSE_IS_GONE
 */
CERVER_EXPORT void cerver_http_set_half_close_is_gone (
	CerverHttp *http_cerver, const bool half_close_is_gone
);

/**
 * @brief Sets the lenient flags of the parser of every request.
 *
 * Each flag accepts requests that the strict mode answers with 400; a warning is logged for each flag that is
 * enabled.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] lenient the HttpParserLenient flags combined with |, the values out of #HTTP_PARSER_LENIENT_ALL are
 * dropped; the default is HTTP_PARSER_LENIENT_NONE (the strict mode)
 * @warning Each flag can open the cerver to request smuggling or cache poisoning attacks.
 */
CERVER_EXPORT void cerver_http_set_parser_lenient (
	CerverHttp *http_cerver, const unsigned int lenient
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
