/**
 * @file cerver/http/http2/priority.h
 * @brief The priority of a response of HTTP/2 (RFC 9218): what the `priority` header and the PRIORITY_UPDATE frame say.
 */

#ifndef _CERVER_HTTP_HTTP2_PRIORITY_H_
#define _CERVER_HTTP_HTTP2_PRIORITY_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_http2_priority Priorities
 * @ingroup http_http2
 * @brief The urgency of a response and whether it is used as it arrives.
 * @{
 */

/** @brief The number of urgencies, from 0, the most urgent one (RFC 9218 section 4.1). @since 3.0b-25 */
#define HTTP2_PRIORITY_URGENCIES				8

/** @brief The urgency of a response without one (RFC 9218 section 4.1). @since 3.0b-25 */
#define HTTP2_PRIORITY_DEFAULT_URGENCY			3

/** @brief The name of the header of the priority of a request and of its response (RFC 9218 section 5). @since 3.0b-25 */
#define HTTP2_PRIORITY_HEADER					"priority"

/** @brief The size that fits every value that http2_priority_write () writes, with its end. @since 3.0b-25 */
#define HTTP2_PRIORITY_VALUE_SIZE				(1 << 4)

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The priority of a response.
 *
 * @since 3.0b-25
 */
typedef struct Http2Priority {

	/** @brief The urgency, from 0 to 7; a lower one is sent first. */
	u8 urgency;
	/** @brief The client uses the response as it arrives, so it takes turns with the other ones of its urgency. */
	bool incremental;

} Http2Priority;

/**
 * @brief Sets the priority of a response that has none: the default urgency, and not incremental.
 *
 * @param[out] priority the priority
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_priority_init (Http2Priority *priority);

/**
 * @brief Reads the value of a `priority` header or of a PRIORITY_UPDATE frame, a dictionary of structured fields
 * (RFC 8941 section 3.2), over a priority.
 *
 * Only the members that the value has change the priority. The keys that are not `u` or `i` are ignored, and so is a
 * member with another type or out of its range (RFC 9218 section 4).
 *
 * @param[in,out] priority the priority; it is the same after a value that is not a dictionary
 * @param[in] value the value, it does not need an end; it can be NULL without a length
 * @param[in] length the bytes of the value
 * @retval true the value is a dictionary, also an empty one
 * @retval false the value is not a dictionary
 * @since 3.0b-25
 */
CERVER_PUBLIC bool http2_priority_parse (
	Http2Priority *priority, const char *value, const size_t length
);

/**
 * @brief Writes the value of the `priority` header of a priority, with its two members.
 *
 * @param[in] priority the priority
 * @param[out] buffer the value, with its end; #HTTP2_PRIORITY_VALUE_SIZE fits all of them
 * @param[in] size the bytes of the buffer
 * @return the length of the value without its end; 0 when it does not fit or the urgency is out of its range
 * @since 3.0b-25
 */
CERVER_PUBLIC size_t http2_priority_write (
	const Http2Priority *priority, char *buffer, const size_t size
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
