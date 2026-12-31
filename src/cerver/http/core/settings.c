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
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/prepared.h"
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

#pragma region headers

void cerver_http_set_date_header (
	HttpCerver *http_cerver, const bool date_header
) {

	if (http_cerver) http_cerver->date_header = date_header;

}

void cerver_http_set_request_id (
	HttpCerver *http_cerver, const bool request_id
) {

	if (http_cerver) http_cerver->request_id = request_id;

}

void cerver_http_set_trace_context (
	HttpCerver *http_cerver, const bool trace_context
) {

	if (http_cerver) http_cerver->trace_context = trace_context;

}

void cerver_http_set_compression_min_size (
	HttpCerver *http_cerver, const size_t min_size
) {

	if (http_cerver) http_cerver->compression_min_size = min_size;

}

void cerver_http_set_video_chunk_size (
	HttpCerver *http_cerver, const size_t chunk_size
) {

	if (http_cerver) {
		const size_t size = chunk_size ? chunk_size : CERVER_HTTP_DEFAULT_VIDEO_CHUNK_SIZE;

		// the bytes of a range are counted with a long
		http_cerver->video_chunk_size = (size < (size_t) LONG_MAX) ? size : (size_t) LONG_MAX;
	}

}

void cerver_http_set_compression_zstd (
	HttpCerver *http_cerver, const bool zstd
) {

	if (http_cerver) http_cerver->compression_zstd = zstd;

}

void cerver_http_set_compression_level (
	HttpCerver *http_cerver, const int level
) {

	if (http_cerver) {
		if ((level >= HTTP_COMPRESSION_MIN_LEVEL) && (level <= HTTP_COMPRESSION_MAX_LEVEL)) {
			http_cerver->compression_level = level;
		}

		else {
			cerver_log_warning (
				"cerver_http_set_compression_level () - %d is not between %d and %d",
				level, HTTP_COMPRESSION_MIN_LEVEL, HTTP_COMPRESSION_MAX_LEVEL
			);
		}
	}

}

#pragma endregion

#pragma region proxies

void cerver_http_set_trusted_proxies (
	HttpCerver *http_cerver, const CerverHttpTrustedProxies trusted_proxies
) {

	if (http_cerver) http_cerver->trusted_proxies = trusted_proxies;

}

u8 cerver_http_add_trusted_proxy (
	HttpCerver *http_cerver, const char *cidr
) {

	u8 retval = 1;

	if (http_cerver) {
		if (http_cerver->n_trusted_proxies >= HTTP_TRUSTED_PROXIES_SIZE) {
			http_tree_error (
				http_cerver->tree, "Trusted proxy %s exceeds the %d networks",
				cidr ? cidr : "NULL", HTTP_TRUSTED_PROXIES_SIZE
			);
		}

		else if (!cerver_http_proxy_network_parse (
			cidr, &http_cerver->trusted_proxies_networks[http_cerver->n_trusted_proxies]
		)) {
			http_tree_error (
				http_cerver->tree, "Trusted proxy %s is not a valid network",
				cidr ? cidr : "NULL"
			);
		}

		else {
			http_cerver->n_trusted_proxies += 1;
			retval = 0;
		}
	}

	return retval;

}

#pragma endregion
#pragma region origins

// adds a new domain to the HTTP cerver's origins whitelist
// returns 0 on success, 1 on error
u8 cerver_http_add_origin_to_whitelist (
	HttpCerver *http_cerver, const char *domain
) {

	u8 retval = 1;

	if (http_cerver && domain) {
		if (http_cerver->n_origins < HTTP_ORIGINS_SIZE) {
			cerver_http_origin_init (
				&http_cerver->origins_whitelist[http_cerver->n_origins],
				domain
			);

			http_cerver->n_origins += 1;

			retval = 0;
		}
	}

	return retval;

}

void cerver_http_print_origins_whitelist (
	const HttpCerver *http_cerver
) {

	if (http_cerver) {
		if (http_cerver->n_origins) {
			(void) printf ("Origins whitelist (%u): \n", http_cerver->n_origins);

			const HttpOrigin *origin = NULL;
			for (u8 idx = 0; idx < http_cerver->n_origins; idx++) {
				origin = &http_cerver->origins_whitelist[idx];

				(void) printf (
					"[%u]: (%d) - %s\n",
					idx, origin->len, origin->value
				);
			}
		}

		else {
			(void) printf ("Origins whitelist is empty!\n");
		}
	}

}

#pragma endregion

#pragma region data

const void *cerver_http_get_custom_data (
	const HttpCerver *http_cerver
) {

	return http_cerver ? http_cerver->custom_data : NULL;

}

void cerver_http_set_custom_data (
	HttpCerver *http_cerver, void *custom_data
) {

	if (http_cerver) http_cerver->custom_data = custom_data;

}

void cerver_http_set_delete_custom_data (
	HttpCerver *http_cerver, void (*delete_custom_data)(void *)
) {

	if (http_cerver) http_cerver->delete_custom_data = delete_custom_data;

}

void cerver_http_set_default_delete_custom_data (
	HttpCerver *http_cerver
) {

	if (http_cerver) http_cerver->delete_custom_data = free;

}

#pragma endregion

#pragma region responses

// the threads that send the responses read the default headers without a lock
static bool cerver_http_responses_headers_are_open (
	const HttpCerver *http_cerver, const char *name
) {

	const bool are_open = !http_cerver->global_reference;

	if (!are_open) {
		cerver_log_warning (
			"cerver_http_add_responses_header () - The %s header was not added, the cerver already started", name
		);
	}

	return are_open;

}

// adds a new global responses header
// this header will be added to all the responses
// if the response has the same header type,
// it will be used instead of the global header
// returns 0 on success, 1 on error
u8 cerver_http_add_responses_header (
	HttpCerver *http_cerver,
	const CerverHttpHeader type, const char *actual_header
) {

	u8 retval = 1;

	if (
		http_cerver && actual_header
		&& (type != HTTP_HEADER_CONTENT_LENGTH) && (type != HTTP_HEADER_TRANSFER_ENCODING)
	) {
		const char *name = cerver_http_header_to_string (type);

		if (cerver_http_responses_headers_are_open (http_cerver, name)) {
			const size_t length = strlen (actual_header);

			retval = http_headers_set (&http_cerver->response_headers, type, actual_header, length);

			if (retval) http_headers_log_rejected (&http_cerver->response_headers, name, actual_header, length);
		}
	}

	return retval;

}

// works like cerver_http_add_responses_header () with the name of any header,
// it replaces the ones with the same name
// returns 0 on success, 1 on error
u8 cerver_http_add_responses_header_with_name (
	HttpCerver *http_cerver, const char *name, const char *value
) {

	u8 retval = 1;

	if (
		http_cerver && name && value && !http_response_header_is_managed (name)
		&& cerver_http_responses_headers_are_open (http_cerver, name)
	) {
		const size_t length = strlen (value);

		retval = http_headers_set_with_name (&http_cerver->response_headers, name, strlen (name), value, length);

		if (retval) http_headers_log_rejected (&http_cerver->response_headers, name, value, length);
	}

	return retval;

}

#pragma endregion
