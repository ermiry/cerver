/**
 * @file cerver/http/headers/fields.h
 * @brief The names and the values that the headers of a response can have.
 */

#ifndef _CERVER_HTTP_HEADERS_FIELDS_H_
#define _CERVER_HTTP_HEADERS_FIELDS_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/headers/types.h"

/**
 * @defgroup http_headers_fields Fields
 * @ingroup http_headers
 * @brief The fields of the headers of a response or of a cerver.
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Returns whether a name is a token (RFC 9110) of up to #HTTP_HEADER_NAME_MAX bytes.
 *
 * @param[in] name the name
 * @param[in] name_length its length
 * @return true for a valid name, false for a NULL or an empty one
 */
CERVER_PRIVATE bool http_header_name_is_valid (
	const char *name, const size_t name_length
);

/**
 * @brief Returns whether a value has no CR, LF or NUL, which would end its line.
 *
 * @param[in] value the value
 * @param[in] value_length its length
 * @return true for a valid value, false for a NULL one
 */
CERVER_PRIVATE bool http_header_value_is_valid (
	const char *value, const size_t value_length
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
