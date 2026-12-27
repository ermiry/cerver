#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/pool.h"

#include "cerver/version.h"

#include "cerver/connection/connection.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/core/custom.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/routes.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/security/proxy.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/worker.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region routes

void cerver_http_set_catch_all_route (
	HttpCerver *http_cerver,
	CerverHttpHandler catch_all_route
) {

	if (http_cerver && catch_all_route) {
		http_cerver->default_handler = catch_all_route;
	}

}

// enables the use of the default not found handler
// which returns 404 status on no matching routes
// by default this option is disabled
// as the catch all handler is used instead
void cerver_http_set_not_found_handler (
	HttpCerver *http_cerver
) {

	if (http_cerver)
		http_cerver->not_found_handler = true;

}

// sets a custom handler to be executed on no matching routes
// it should return status 404
void cerver_http_set_not_found_route (
	HttpCerver *http_cerver,
	CerverHttpHandler not_found
) {

	if (http_cerver && not_found) {
		http_cerver->not_found = not_found;
		http_cerver->not_found_handler = true;
	}

}

void cerver_http_set_method_not_allowed (
	HttpCerver *http_cerver, const bool method_not_allowed
) {

	if (http_cerver && http_cerver->tree) {
		http_cerver->tree->method_not_allowed = method_not_allowed;
	}

}

void cerver_http_set_method_not_allowed_handler (
	HttpCerver *http_cerver, const HttpHandler handler
) {

	if (http_cerver && http_cerver->tree) {
		http_cerver->tree->method_not_allowed_handler = handler;
	}

}

void cerver_http_set_trailing_slash (
	HttpCerver *http_cerver, const CerverHttpTrailingSlash trailing_slash
) {

	if (
		http_cerver && http_cerver->tree
		&& (trailing_slash > HTTP_TRAILING_SLASH_NONE)
		&& (trailing_slash < HTTP_TRAILING_SLASH_MAX)
	) {
		http_cerver->tree->trailing_slash = trailing_slash;
	}

}

void cerver_http_set_max_route_params (
	HttpCerver *http_cerver, const unsigned int max_params
) {

	if (http_cerver && http_cerver->tree && max_params) {
		http_cerver->tree->max_params = max_params;
	}

}

u8 cerver_http_register_param_validator (
	HttpCerver *http_cerver, const char *name, const HttpParamValidate validate
) {

	u8 retval = 1;

	if (http_cerver && http_cerver->tree) {
		HttpParamValidator *validator = cerver_http_param_validator_create (name, validate);
		if (validator) {
			retval = (u8) dlist_insert_at_end_unsafe (http_cerver->tree->validators, validator);
			if (retval) cerver_http_param_validator_delete (validator);
		}
	}

	return retval;

}

u8 cerver_http_add_before (
	HttpCerver *http_cerver, const HttpBeforeMiddleware middleware
) {

	return (http_cerver && http_cerver->tree) ? http_middlewares_add_before (&http_cerver->tree->middlewares, middleware) : 1;

}

u8 cerver_http_add_after (
	HttpCerver *http_cerver, const HttpAfterMiddleware middleware
) {

	return (http_cerver && http_cerver->tree) ? http_middlewares_add_after (&http_cerver->tree->middlewares, middleware) : 1;

}

const char *cerver_http_routes_error (
	const HttpCerver *http_cerver
) {

	return (http_cerver && http_cerver->tree && http_cerver->tree->n_errors) ? http_cerver->tree->error : NULL;

}

size_t cerver_http_routes_errors_count (
	const HttpCerver *http_cerver
) {

	return (http_cerver && http_cerver->tree) ? http_cerver->tree->n_errors : 0;

}

u8 cerver_http_routes_compile (
	HttpCerver *http_cerver
) {

	u8 retval = 1;

	if (http_cerver) {
		cerver_http_init_admin_routes (http_cerver);

		retval = http_tree_compile (http_cerver->tree);
	}

	return retval;

}

void cerver_http_routes_print (
	const HttpCerver *http_cerver
) {

	if (http_cerver) cerver_http_tree_print (http_cerver->tree);

}

char *cerver_http_routes_generate_json (
	const HttpCerver *http_cerver
) {

	return http_cerver ? http_tree_generate_json (http_cerver->tree) : NULL;

}

void cerver_http_routes_json_delete (char *json) {

	free (json);

}

#pragma endregion
