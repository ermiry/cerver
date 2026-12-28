/**
 * @file http/core/access.h
 * @internal
 * @brief The accounting of the requests that ended: their line in the log and their stats.
 */

#ifndef _CERVER_HTTP_ACCESS_H_
#define _CERVER_HTTP_ACCESS_H_

#include "cerver/config.h"

#include "cerver/connection/connection.h"

#include "cerver/http/requests/method.h"

/** @internal @brief The size of the address of the client and the one of the proxy that forwarded its request. */
#define HTTP_ACCESS_CLIENT_SIZE			((2 * CONNECTION_IP_SIZE) + 8)

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpReceive;

/**
 * @internal
 * @brief Accounts for a request that ended: its line in the log and the stats of its endpoint and of its cerver.
 *
 * The line has its client, its method, its path, the bytes that were received, the time that it took, its status
 * and the bytes that were sent. It is called once for each request, before its data is released.
 *
 * @param[in] http_receive the receive of the request
 */
CERVER_PRIVATE void http_access_request (
	const struct _HttpReceive *http_receive
);

/**
 * @internal
 * @brief The method of a request that was rejected, for its line in the log: the one that its parser found, because
 * a request of HTTP/1.x can be rejected before its headers are complete; the one of a stream of HTTP/2 has no
 * parser, its fields set it.
 *
 * @param[in] http_receive the receive of the request
 * @return the method
 * @since 2.1b-31
 */
CERVER_PRIVATE HttpRequestMethod http_access_rejected_method (
	const struct _HttpReceive *http_receive
);

#ifdef __cplusplus
}
#endif

#endif
