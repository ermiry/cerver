/**
 * @file http/gateway/internal.h
 * @internal
 * @brief What the files of a gateway share: the paths and the headers that it takes, and its servers. Never installed.
 */

#ifndef _CERVER_HTTP_GATEWAY_INTERNAL_H_
#define _CERVER_HTTP_GATEWAY_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Returns whether every server reads a path as the routes of cerver did.
 *
 * It looks at the bytes that arrived. It refuses what changes when a path is normalized: an empty segment that is not
 * the last one, the segments "." and ".." (also with a parameter, as "..;a"), a backslash, a control character, a
 * space, a '#', an escape that is not complete, and the ones of '/', '\\', '.' and the control characters. Neither what
 * is not UTF-8, in its bytes or in its escapes: some servers read the long forms of a dot as one.
 *
 * @param[in] path the path, without its query
 * @param[in] length its bytes
 * @return true for a path that can be sent as it is
 * @since 3.0b-43
 */
CERVER_PRIVATE bool http_gateway_path_is_plain (const char *path, const size_t length);

/**
 * @internal
 * @brief Returns whether a query has no byte that ends a request line or starts a fragment.
 *
 * @param[in] query the query, without its '?'
 * @param[in] length its bytes
 * @return true for a query that can be sent as it is, also an empty one
 * @since 3.0b-43
 */
CERVER_PRIVATE bool http_gateway_query_is_plain (const char *query, const size_t length);

#ifdef __cplusplus
}
#endif

#endif
