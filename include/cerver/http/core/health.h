#ifndef _CERVER_HTTP_HEALTH_H_
#define _CERVER_HTTP_HEALTH_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @file
 * @brief The health listener: whether the cerver is alive and can take a request, in its own port and thread.
 */

/**
 * @defgroup http_health Health
 * @ingroup http_core
 * @brief The answers of the checks of Docker or of a load balancer, also when every thread of the pool is busy.
 *
 * - `GET /health` is always answered with 200: the process is alive. It does not say that the handlers work, because it
 *   does not use them.
 * - `GET /ready` is answered with 200 when http_cerver_is_ready (), or else with 503.
 *
 * HEAD works like GET, and anything else is answered with 404.
 *
 * @warning It takes one connection at a time, for a second at most: do not publish its port to the internet.
 * @{
 */

/** @brief The address of the health listener by default: only the same host, or the same container, can connect. */
#define HTTP_HEALTH_DEFAULT_ADDRESS				"127.0.0.1"

/** @brief The most bytes of a request that the health listener reads. */
#define HTTP_HEALTH_REQUEST_SIZE				(1 << 10)

/** @brief The most milliseconds that the health listener takes with a connection. */
#define HTTP_HEALTH_TIMEOUT						1000

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

/**
 * @brief Sets the address and the port where GET /health and GET /ready are answered.
 *
 * cerver_start () binds the port, and it fails when the port is not available.
 *
 * @param[in,out] http_cerver the HttpCerver, before cerver_start ()
 * @param[in] address a literal IPv4 or IPv6, copied; NULL for #HTTP_HEALTH_DEFAULT_ADDRESS
 * @param[in] port the port, 0 to let the kernel choose one, see http_cerver_get_health_port ()
 * @retval 0 the listener was set, and it replaces the previous one
 * @retval 1 a NULL HttpCerver, an address that is not valid, a listener that is already running, or without memory
 * @since 2.0.2
 */
CERVER_EXPORT u8 http_cerver_set_health_listener (
	struct _HttpCerver *http_cerver, const char *address, const u16 port
);

/**
 * @brief Returns the port of the health listener.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the real port after cerver_start () and the one that was set before it; 0 without a health listener
 * @threadsafety Safe from any thread.
 * @since 2.0.2
 */
CERVER_EXPORT u16 http_cerver_get_health_port (const struct _HttpCerver *http_cerver);

/**
 * @brief Returns whether an HTTP cerver can take a request: what /ready answers.
 *
 * @param[in] http_cerver the HttpCerver
 * @return false for a NULL cerver, one that is not running or that is stopping, or one whose pool has no place for
 * another connection
 * @note Call it after the cerver started, like from its CERVER_EVENT_STARTED event: before it, the answer says nothing.
 * @threadsafety Safe from any thread since the cerver started and until it is torn down.
 * @since 2.0.2
 */
CERVER_EXPORT bool http_cerver_is_ready (const struct _HttpCerver *http_cerver);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
