/**
 * @file cerver/http/core/health.h
 * @brief The health listener: whether the cerver is alive and can take a request, in its own port and thread.
 */

#ifndef _CERVER_HTTP_CORE_HEALTH_H_
#define _CERVER_HTTP_CORE_HEALTH_H_

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_health Health
 * @ingroup http_core
 * @brief The answers of the checks of Docker or of a load balancer, also when every event loop and every thread of
 * the cerver is busy.
 *
 * - `GET /health` is always answered with 200: the process is alive. It does not say that the handlers work, because
 *   it does not use them.
 * - `GET /ready` is answered with 200 when cerver_http_is_ready (), or else with 503.
 *
 * HEAD works like GET, and anything else is answered with 404. The routes of cerver_http_set_health_route () and
 * cerver_http_set_ready_route () are other ones: they are in the port of the cerver, and its event loops answer them.
 *
 * @warning It takes one connection at a time, for a second at most: do not publish its port to the internet.
 * @{
 */

/**
 * @brief The address of the health listener by default: only the same host, or the same container, can connect.
 *
 * @since 3.0b-31
 */
#define HTTP_HEALTH_DEFAULT_ADDRESS				"127.0.0.1"

/**
 * @brief The most bytes of a request that the health listener reads.
 *
 * @since 3.0b-31
 */
#define HTTP_HEALTH_REQUEST_SIZE				(1 << 10)

/**
 * @brief The most milliseconds that the health listener takes with a connection.
 *
 * @since 3.0b-31
 */
#define HTTP_HEALTH_TIMEOUT						1000

/**
 * @brief Sets the address and the port where GET /health and GET /ready are answered.
 *
 * cerver_start () binds the port, and it fails when the port is not available.
 *
 * @param[in,out] http_cerver the cerver, before cerver_start ()
 * @param[in] address a literal IPv4 or IPv6, copied; NULL for #HTTP_HEALTH_DEFAULT_ADDRESS
 * @param[in] port the port, 0 to let the kernel choose one, see cerver_http_get_health_port ()
 * @retval 0 the listener was set, and it replaces the previous one
 * @retval 1 a NULL cerver, an address that is not valid, a listener that is already running, or without memory
 * @since 3.0b-31
 */
CERVER_EXPORT u8 cerver_http_set_health_listener (
	CerverHttp *http_cerver, const char *address, const u16 port
);

/**
 * @brief Returns the port of the health listener.
 *
 * @param[in] http_cerver the cerver
 * @return the real port after cerver_start () and the one that was set before it; 0 without a health listener
 * @threadsafety Safe from any thread.
 * @since 3.0b-31
 */
CERVER_EXPORT u16 cerver_http_get_health_port (const CerverHttp *http_cerver);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
