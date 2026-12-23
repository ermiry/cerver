#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/core/internal.h"
#include "cerver/http/core/types.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/routes/internal.h"
#include "cerver/http/security/origin.h"

HttpOrigin *cerver_http_origin_new (void) {

	HttpOrigin *origin = (HttpOrigin *) malloc (sizeof (HttpOrigin));
	if (origin) {
		(void) memset (origin, 0, sizeof (HttpOrigin));
	}

	return origin;

}

void cerver_http_origin_delete (void *origin_ptr) {

	if (origin_ptr) free (origin_ptr);

}

int cerver_http_origin_get_len (
	const HttpOrigin *origin
) {

	return origin->len;

}

const char *cerver_http_origin_get_value (
	const HttpOrigin *origin
) {

	return origin->value;

}

// a value that does not fit is truncated and always ends inside the origin
void cerver_http_origin_init (
	HttpOrigin *origin, const char *value
) {

	if (origin && value) {
		(void) strncpy (
			origin->value,
			value,
			HTTP_ORIGIN_VALUE_SIZE - 1
		);

		origin->value[HTTP_ORIGIN_VALUE_SIZE - 1] = '\0';

		origin->len = (int) strlen (origin->value);
	}

}

void cerver_http_origin_reset (HttpOrigin *origin) {

	if (origin) {
		(void) memset (origin, 0, sizeof (HttpOrigin));
	}

}

void cerver_http_origin_print (const HttpOrigin *origin) {

	if (origin) {
		(void) printf ("(%d) %s\n", origin->len, origin->value);
	}

}

// a preflight has no endpoint: its origins are the ones of the endpoint of the method that it asks for,
// when the listener of the request serves it: one of another listener does not exist there
static const HttpEndpoint *http_receive_origins_preflight_endpoint (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = NULL;

	const String *method = (http_receive->node && http_receive->request) ?
		http_receive->request->headers[HTTP_HEADER_ACCESS_CONTROL_REQUEST_METHOD] : NULL;

	for (unsigned int idx = 0; method && !endpoint && (idx < REQUEST_METHOD_SIZE); idx++) {
		if (!strcmp (cerver_http_method_to_string ((CerverHttpMethod) idx), method->str)) {
			endpoint = http_receive->node->endpoints[idx];
		}
	}

	if (endpoint && !cerver_http_endpoint_is_served (endpoint, http_receive_get_listener (http_receive))) {
		endpoint = NULL;
	}

	return endpoint;

}

const HttpOrigin *http_receive_origins (
	const HttpReceive *http_receive, u8 *n_origins
) {

	const HttpOrigin *origins = NULL;
	*n_origins = 0;

	const HttpEndpoint *endpoint = http_receive->endpoint ?
		http_receive->endpoint : http_receive_origins_preflight_endpoint (http_receive);

	const HttpRouteOrigins *route = endpoint ? endpoint->resolved.origins : NULL;

	if (route) {
		origins = route->origins;
		*n_origins = route->n_origins;
	}

	else if (http_receive->http_cerver) {
		origins = http_receive->http_cerver->origins_whitelist;
		*n_origins = http_receive->http_cerver->n_origins;
	}

	return origins;

}
