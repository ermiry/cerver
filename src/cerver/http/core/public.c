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
#include "cerver/http/core/public.h"
#include "cerver/http/core/recycle.h"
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

#pragma region public

static const u32 cerver_http_static_path_formats = (
	CERVER_HTTP_PRECOMPRESSED_GZIP | CERVER_HTTP_PRECOMPRESSED_BROTLI | CERVER_HTTP_PRECOMPRESSED_ZSTD
);

static HttpStaticPath *cerver_http_static_path_new (void) {

	HttpStaticPath *http_static_path = (HttpStaticPath *) malloc (sizeof (HttpStaticPath));
	if (http_static_path) {
		http_static_path->path = NULL;
		http_static_path->auth_type = HTTP_ROUTE_AUTH_TYPE_NONE;

		http_static_path->decode_data = NULL;
		http_static_path->delete_decoded_data = NULL;

		http_static_path->authentication_handler = NULL;

		http_static_path->hidden_files = false;

		http_static_path->cache_control = NULL;
		http_static_path->precompressed = CERVER_HTTP_PRECOMPRESSED_NONE;
	}

	return http_static_path;

}

void cerver_http_static_path_delete (void *http_static_path_ptr) {

	if (http_static_path_ptr) {
		HttpStaticPath *http_static_path = (HttpStaticPath *) http_static_path_ptr;

		str_delete (http_static_path->path);
		str_delete (http_static_path->cache_control);

		free (http_static_path);
	}

}

int cerver_http_static_path_comparator (const void *a, const void *b) {

	return strcmp (((HttpStaticPath *) a)->path->str, ((HttpStaticPath *) b)->path->str);

}

static HttpStaticPath *cerver_http_static_path_create (const char *path) {

	HttpStaticPath *http_static_path = cerver_http_static_path_new ();
	if (http_static_path) {
		http_static_path->path = str_new (path);

		// a static path without its path, or without its characters, would be dereferenced when it is resolved
		if (!http_static_path->path || !http_static_path->path->str) {
			cerver_http_static_path_delete (http_static_path);
			http_static_path = NULL;
		}
	}

	return http_static_path;

}

// sets the authentication of the files of a whole static path
void cerver_http_static_path_set_auth (
	HttpStaticPath *static_path, CerverHttpRouteAuthType auth_type
) {

	if (static_path) static_path->auth_type = auth_type;

}

void cerver_http_static_path_set_decode_data (
	HttpStaticPath *static_path,
	HttpDecodeData decode_data,
	void (*delete_decoded_data)(void *)
) {

	if (static_path) {
		static_path->decode_data = decode_data;
		static_path->delete_decoded_data = delete_decoded_data;
	}

}

void cerver_http_static_path_set_authentication_handler (
	HttpStaticPath *static_path,
	HttpAuthenticationHandler authentication_handler
) {

	if (static_path) static_path->authentication_handler = authentication_handler;

}

void cerver_http_static_path_set_hidden_files (
	HttpStaticPath *static_path, const bool hidden_files
) {

	if (static_path) static_path->hidden_files = hidden_files;

}

static bool cerver_http_static_path_cache_control_is_valid (const char *cache_control) {

	bool valid = *cache_control && (strlen (cache_control) < HTTP_STATIC_PATH_CACHE_CONTROL_SIZE);
	for (const char *current = cache_control; valid && *current; current++) {
		valid = !iscntrl ((unsigned char) *current);
	}

	return valid;

}

u8 cerver_http_static_path_set_cache_control (
	HttpStaticPath *static_path, const char *cache_control
) {

	u8 retval = 1;

	if (static_path && (!cache_control || cerver_http_static_path_cache_control_is_valid (cache_control))) {
		String *value = cache_control ? str_new (cache_control) : NULL;

		if (!cache_control || (value && value->str)) {
			str_delete (static_path->cache_control);
			static_path->cache_control = value;
			retval = 0;
		}

		else str_delete (value);
	}

	return retval;

}

u8 cerver_http_static_path_set_precompressed (
	HttpStaticPath *static_path, const u32 formats
) {

	u8 retval = 1;

	if (static_path && !(formats & ~cerver_http_static_path_formats)) {
		static_path->precompressed = formats;
		retval = 0;
	}

	return retval;

}

// add a new static path where static files can be served upon request
// it is recomened to set absoulute paths
// returns the http static path structure that was added to the cerver
HttpStaticPath *cerver_http_static_path_add (
	HttpCerver *http_cerver, const char *static_path
) {

	HttpStaticPath *http_static_path = NULL;

	if (http_cerver && static_path) {
		http_static_path = cerver_http_static_path_create (static_path);

		// a path that the list could not take is not returned as added
		if (http_static_path && dlist_insert_at_end (http_cerver->static_paths, http_static_path)) {
			cerver_http_static_path_delete (http_static_path);
			http_static_path = NULL;
		}
	}

	return http_static_path;

}

// removes a path from the served public paths
// returns 0 on success, 1 on error
u8 cerver_http_static_path_remove (
	HttpCerver *http_cerver, const char *static_path
) {

	u8 retval = 1;

	if (http_cerver && static_path) {
		// the list's comparator receives static paths
		HttpStaticPath *query = cerver_http_static_path_create (static_path);

		void *data = query ? dlist_remove (
			http_cerver->static_paths,
			query,
			NULL
		) : NULL;

		if (data) {
			cerver_http_static_path_delete (data);
			retval = 0;
		}

		cerver_http_static_path_delete (query);
	}

	return retval;

}

#pragma endregion
