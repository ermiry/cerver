/**
 * @file cerver/http/http2/scheduler.h
 * @brief The order in which the streams of a connection of HTTP/2 send their data (RFC 9218 section 10).
 */

#ifndef _CERVER_HTTP_HTTP2_SCHEDULER_H_
#define _CERVER_HTTP_HTTP2_SCHEDULER_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/http2/priority.h"

/**
 * @defgroup http_http2_scheduler Scheduler
 * @ingroup http_http2
 * @brief Selects the stream that sends next. It has no locks and no memory of its own: the connection protects it,
 * and each entry is a part of its stream.
 *
 * The streams with a lower urgency are always first. In one urgency, the ones that are not incremental are sent one
 * after another in the order of their ids, the incremental ones take turns, and both kinds alternate.
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The place of a stream in a scheduler. All its bytes in 0 are an entry that is not queued.
 *
 * @since 3.0b-25
 */
typedef struct Http2ScheduleEntry {

	/** @brief The id of the stream. */
	u32 stream_id;
	/** @brief The priority, changed only with http2_scheduler_update () while the entry is queued. */
	Http2Priority priority;

	/** @brief The entry is in a scheduler. */
	bool queued;
	/** @brief The previous entry of its list, that is circular. */
	struct Http2ScheduleEntry *previous;
	/** @brief The next entry of its list, that is circular. */
	struct Http2ScheduleEntry *next;

} Http2ScheduleEntry;

/**
 * @brief The entries of one urgency.
 *
 * @since 3.0b-25
 */
typedef struct Http2ScheduleLevel {

	/** @brief The first of the ones that are not incremental, in the order of their ids. */
	Http2ScheduleEntry *serial;
	/** @brief The first of the incremental ones, in the order of their turns. */
	Http2ScheduleEntry *turns;
	/** @brief The last turn was of one that is not incremental. */
	bool serial_served;

} Http2ScheduleLevel;

/**
 * @brief The streams of a connection that have something to send.
 *
 * @since 3.0b-25
 */
typedef struct Http2Scheduler {

	/** @brief The entries of each urgency. */
	Http2ScheduleLevel levels[HTTP2_PRIORITY_URGENCIES];
	/** @brief The urgencies that have entries, a bit for each one: the lowest bit is the most urgent one. */
	unsigned int urgencies;
	/** @brief The number of entries that are queued. */
	unsigned int n_queued;

} Http2Scheduler;

/**
 * @brief Sets a scheduler without entries.
 *
 * @param[out] scheduler the scheduler
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_scheduler_init (Http2Scheduler *scheduler);

/**
 * @brief Adds an entry; one that is already queued keeps its place.
 *
 * @param[in,out] scheduler the scheduler
 * @param[in,out] entry the entry, it must live until it is removed
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_scheduler_add (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry
);

/**
 * @brief Removes an entry; one that is not queued does nothing.
 *
 * @param[in,out] scheduler the scheduler
 * @param[in,out] entry the entry
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_scheduler_remove (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry
);

/**
 * @brief Changes the priority of an entry; one that is queued moves to its new place, and keeps the one that it has
 * when the priority is the same.
 *
 * @param[in,out] scheduler the scheduler
 * @param[in,out] entry the entry
 * @param[in] priority the new priority
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_scheduler_update (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry, const Http2Priority *priority
);

/**
 * @brief Returns the entry that sends next, that stays queued.
 *
 * @param[in] scheduler the scheduler
 * @return the entry; NULL without entries
 * @since 3.0b-25
 */
CERVER_PUBLIC Http2ScheduleEntry *http2_scheduler_next (const Http2Scheduler *scheduler);

/**
 * @brief Ends the turn of an entry that sent something: an incremental one goes after the other ones of its urgency.
 *
 * @param[in,out] scheduler the scheduler
 * @param[in,out] entry the entry; one that is not queued does nothing
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_scheduler_served (
	Http2Scheduler *scheduler, Http2ScheduleEntry *entry
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
