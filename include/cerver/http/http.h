/**
 * @file cerver/http/http.h
 * @brief The umbrella header of HTTP: it includes the core of cerver and every part of HTTP, and declares nothing.
 */

#ifndef _CERVER_HTTP_H_
#define _CERVER_HTTP_H_

#include "cerver/cerver.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/core/admin.h"
#include "cerver/http/core/context.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/health.h"
#include "cerver/http/core/limiter.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/metric.h"
#include "cerver/http/core/metrics.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/core/public.h"
#include "cerver/http/core/routes.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/core/stats.h"
#include "cerver/http/core/uploads.h"
#include "cerver/http/core/utils.h"
#include "cerver/http/headers/buffer.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/types.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http3/http3.h"
#include "cerver/http/http2/huffman.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/parser/body.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/multipart.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/body.h"
#include "cerver/http/requests/content.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/conditional.h"
#include "cerver/http/responses/date.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/routes/middleware.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/routes/validator.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/security/origin.h"
#include "cerver/http/security/proxy.h"
#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

/**
 * @defgroup http HTTP
 * @brief The HTTP/1.1 and HTTP/2 server of cerver: the CerverHttp of a cerver of type CERVER_TYPE_WEB, its routes, its
 * requests, its responses, its security and its WebSocket connections.
 *
 * A web cerver is created with cerver_create_web (), its CerverHttp is taken with cerver_http_get (), configured
 * with the setters of HTTP and started with cerver_start ().
 */

#endif
