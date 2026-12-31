/**
 * @file http/headers/internal.h
 * @internal
 * @brief What the headers share: the end of their lines and the search of a known name.
 */

#ifndef _CERVER_HTTP_HEADERS_INTERNAL_H_
#define _CERVER_HTTP_HEADERS_INTERNAL_H_

#include <stddef.h>

#include "cerver/config.h"

#include "cerver/http/headers/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief The end of the line of a header. */
static const char http_headers_line_end[] = { "\r\n" };
/** @internal @brief The length of #http_headers_line_end. */
static const size_t http_headers_line_end_length = 2;

/** @internal @brief Returns the type of a name that may not end with '\0', HTTP_HEADER_UNDEFINED for an unknown one. */
CERVER_PRIVATE http_header http_header_type_with_name (
	const char *name, const size_t name_length
);

#ifdef __cplusplus
}
#endif

#endif
