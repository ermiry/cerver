#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/core/listener.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/routes/middleware.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/routes/validator.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/websockets/internal.h"

#include "cerver/json/json.h"
#include "cerver/json/writer.h"

#include "cerver/utils/log.h"

static const char *http_tree_root_path = { "/" };
static const char *http_tree_empty_path = { "" };

// a level of the printed routes
static const char *http_tree_indent = { "    " };
static const char *http_tree_values_separator = { ", " };

// the depth of the tree that is printed with indentation
#define HTTP_TREE_PRINT_INDENT_SIZE			64

// the methods or the per method values of a printed route
#define HTTP_TREE_PRINT_VALUES_SIZE			256

// the slices of a segment of a path
typedef struct HttpTreeSegment {

	HttpRouteNodeType type;

	// the text of a static segment
	const char *text;
	size_t text_len;

	// the name of a param or a wildcard
	const char *name;
	size_t name_len;

	// the validator's name of a param
	const char *validator;
	size_t validator_len;

} HttpTreeSegment;

static void http_route_settings_init (HttpRouteSettings *settings);

static void http_route_settings_end (HttpRouteSettings *settings);

const char *cerver_http_trailing_slash_to_string (
	const CerverHttpTrailingSlash trailing_slash
) {

	switch (trailing_slash) {
		#define XX(num, name, string, description) case HTTP_TRAILING_SLASH_##name: return #string;
		HTTP_TRAILING_SLASH_MAP(XX)
		#undef XX

		default: break;
	}

	return cerver_http_trailing_slash_to_string (HTTP_TRAILING_SLASH_NONE);

}

const char *cerver_http_trailing_slash_description (
	const CerverHttpTrailingSlash trailing_slash
) {

	switch (trailing_slash) {
		#define XX(num, name, string, description) case HTTP_TRAILING_SLASH_##name: return #description;
		HTTP_TRAILING_SLASH_MAP(XX)
		#undef XX

		default: break;
	}

	return cerver_http_trailing_slash_description (HTTP_TRAILING_SLASH_NONE);

}

#pragma region settings

static void http_route_settings_init (HttpRouteSettings *settings) {

	settings->set = 0;

	settings->modifier = HTTP_ROUTE_MODIFIER_NONE;

	settings->auth_type = HTTP_ROUTE_AUTH_TYPE_NONE;
	settings->client_certificate = HTTP_CLIENT_CERTIFICATE_NONE;

	settings->decode_data = NULL;
	settings->delete_decoded_data = NULL;

	settings->authentication_handler = NULL;

	settings->authentication_with_body = false;

	settings->custom_data = NULL;
	settings->delete_custom_data = NULL;

	settings->max_body_size = 0;
	settings->body_streaming = false;
	settings->max_file_size = 0;
	settings->max_multipart_parts = 0;
	(void) memset (&settings->part_handlers, 0, sizeof (CerverHttpPartHandlers));

	settings->cors = false;

	settings->etag = false;

	settings->compression = false;
	settings->compression_min_size = 0;
	settings->compression_level = 0;
	settings->compression_zstd = false;

	http_route_settings_limits_init (settings);

	(void) memset (settings->pool_name, 0, HTTP_POOL_NAME_SIZE);
	settings->pool = NULL;

	settings->listener = CERVER_LISTENER_MAIN;

	settings->limiter = NULL;
	settings->limiter_exempt = false;

	http_middlewares_init (&settings->middlewares);

	cerver_http_web_socket_settings_init (&settings->web_socket);

}

// keeps the name of the pool, the pool is found when the tree is compiled
// returns 0 on success, 1 for a name that no pool can have
static unsigned int http_route_settings_set_pool (
	HttpRouteSettings *settings, const char *name
) {

	unsigned int retval = 1;

	const char *pool_name = name ? name : http_tree_empty_path;

	if (strlen (pool_name) < HTTP_POOL_NAME_SIZE) {
		(void) memset (settings->pool_name, 0, HTTP_POOL_NAME_SIZE);
		(void) snprintf (settings->pool_name, HTTP_POOL_NAME_SIZE, "%s", pool_name);

		settings->set |= HTTP_ROUTE_SETTING_POOL;

		retval = 0;
	}

	return retval;

}

// deletes the custom data that the settings own
static void http_route_settings_end_custom_data (HttpRouteSettings *settings) {

	if (
		(settings->set & HTTP_ROUTE_SETTING_CUSTOM_DATA)
		&& settings->custom_data && settings->delete_custom_data
	) {
		settings->delete_custom_data (settings->custom_data);
	}

	settings->custom_data = NULL;

}

static void http_route_settings_end (HttpRouteSettings *settings) {

	http_route_settings_end_custom_data (settings);

	http_route_settings_limits_end (settings);

	http_middlewares_end (&settings->middlewares);

	cerver_http_web_socket_settings_end (&settings->web_socket);

}

// a different custom data deletes the one that the settings owned (it was lost), the same one is kept
static void http_route_settings_replace_custom_data (
	HttpRouteSettings *settings, void *custom_data, void (*delete_custom_data)(void *)
) {

	if (settings->custom_data != custom_data) {
		http_route_settings_end_custom_data (settings);
	}

	settings->custom_data = custom_data;
	settings->delete_custom_data = delete_custom_data;
	settings->set |= HTTP_ROUTE_SETTING_CUSTOM_DATA;

}

// takes from source the settings that were not set in resolved
static void http_route_settings_inherit (
	HttpRouteSettings *resolved, const HttpRouteSettings *source
) {

	const unsigned int missing = source->set & ~resolved->set;

	if (missing & HTTP_ROUTE_SETTING_MODIFIER) resolved->modifier = source->modifier;

	if (missing & HTTP_ROUTE_SETTING_AUTH_TYPE) resolved->auth_type = source->auth_type;

	if (missing & HTTP_ROUTE_SETTING_CLIENT_CERTIFICATE) resolved->client_certificate = source->client_certificate;

	if (missing & HTTP_ROUTE_SETTING_DECODE_DATA) {
		resolved->decode_data = source->decode_data;
		resolved->delete_decoded_data = source->delete_decoded_data;
	}

	if (missing & HTTP_ROUTE_SETTING_AUTHENTICATION_HANDLER) {
		resolved->authentication_handler = source->authentication_handler;
	}

	if (missing & HTTP_ROUTE_SETTING_AUTHENTICATION_WITH_BODY) {
		resolved->authentication_with_body = source->authentication_with_body;
	}

	if (missing & HTTP_ROUTE_SETTING_CUSTOM_DATA) resolved->custom_data = source->custom_data;

	if (missing & HTTP_ROUTE_SETTING_MAX_BODY_SIZE) resolved->max_body_size = source->max_body_size;

	if (missing & HTTP_ROUTE_SETTING_BODY_STREAMING) resolved->body_streaming = source->body_streaming;

	if (missing & HTTP_ROUTE_SETTING_MAX_FILE_SIZE) resolved->max_file_size = source->max_file_size;

	if (missing & HTTP_ROUTE_SETTING_MAX_MULTIPART_PARTS) {
		resolved->max_multipart_parts = source->max_multipart_parts;
	}

	if (missing & HTTP_ROUTE_SETTING_PART_HANDLERS) {
		resolved->part_handlers = source->part_handlers;
	}

	if (missing & HTTP_ROUTE_SETTING_CORS) resolved->cors = source->cors;

	if (missing & HTTP_ROUTE_SETTING_ETAG) resolved->etag = source->etag;

	if (missing & HTTP_ROUTE_SETTING_COMPRESSION) resolved->compression = source->compression;

	if (missing & HTTP_ROUTE_SETTING_COMPRESSION_ZSTD) resolved->compression_zstd = source->compression_zstd;

	if (missing & HTTP_ROUTE_SETTING_COMPRESSION_MIN_SIZE) {
		resolved->compression_min_size = source->compression_min_size;
	}

	if (missing & HTTP_ROUTE_SETTING_COMPRESSION_LEVEL) {
		resolved->compression_level = source->compression_level;
	}

	if (missing & HTTP_ROUTE_SETTING_POOL) {
		(void) memcpy (resolved->pool_name, source->pool_name, HTTP_POOL_NAME_SIZE);
	}

	if (missing & HTTP_ROUTE_SETTING_LISTENER) resolved->listener = source->listener;

	if (missing & HTTP_ROUTE_SETTING_LIMITER) resolved->limiter = source->limiter;

	if (source->limiter_exempt) resolved->limiter_exempt = true;

	http_route_settings_limits_inherit (resolved, source, missing);

	resolved->set |= missing;

	cerver_http_web_socket_settings_inherit (&resolved->web_socket, &source->web_socket);

}

// the limits and the compression that a group or an endpoint sets for its requests:
// a group and an endpoint keep them in the same settings

static void http_route_settings_set_max_file_size (
	HttpRouteSettings *settings, const size_t max_file_size
) {

	settings->max_file_size = max_file_size;
	settings->set |= HTTP_ROUTE_SETTING_MAX_FILE_SIZE;

}

static void http_route_settings_set_max_multipart_parts (
	HttpRouteSettings *settings, const unsigned int max_multipart_parts
) {

	settings->max_multipart_parts = max_multipart_parts;
	settings->set |= HTTP_ROUTE_SETTING_MAX_MULTIPART_PARTS;

}

// the methods are copied: NULL goes back to cerver, that saves the files and keeps the values
static void http_route_settings_set_part_handlers (
	HttpRouteSettings *settings, const CerverHttpPartHandlers *handlers
) {

	if (handlers) settings->part_handlers = *handlers;
	else (void) memset (&settings->part_handlers, 0, sizeof (CerverHttpPartHandlers));

	settings->set |= HTTP_ROUTE_SETTING_PART_HANDLERS;

}

static void http_route_settings_set_compression_min_size (
	HttpRouteSettings *settings, const size_t min_size
) {

	settings->compression_min_size = min_size;
	settings->set |= HTTP_ROUTE_SETTING_COMPRESSION_MIN_SIZE;

}

// a level that zlib does not have is not set, like the one of the cerver; 0 goes back to the one of the cerver
// returns 0 on success, 1 on error
static u8 http_route_settings_set_compression_level (
	HttpRouteSettings *settings, const int level
) {

	u8 retval = 1;

	if (!level || ((level >= HTTP_COMPRESSION_MIN_LEVEL) && (level <= HTTP_COMPRESSION_MAX_LEVEL))) {
		settings->compression_level = level;
		settings->set |= HTTP_ROUTE_SETTING_COMPRESSION_LEVEL;

		retval = 0;
	}

	else {
		cerver_log_warning (
			"cerver_http_group_set_compression_level () - %d is not between %d and %d",
			level, HTTP_COMPRESSION_MIN_LEVEL, HTTP_COMPRESSION_MAX_LEVEL
		);
	}

	return retval;

}

#pragma endregion

#pragma region endpoint

static HttpEndpoint *cerver_http_endpoint_new (void) {

	HttpEndpoint *endpoint = (HttpEndpoint *) malloc (sizeof (HttpEndpoint));
	if (endpoint) {
		endpoint->path = NULL;

		endpoint->method = (CerverHttpMethod) REQUEST_METHOD_UNDEFINED;
		endpoint->handler = NULL;

		endpoint->group = NULL;

		http_route_settings_init (&endpoint->settings);
		http_route_settings_init (&endpoint->resolved);

		endpoint->n_params = 0;
		endpoint->params_names = NULL;

		endpoint->stats = NULL;
		endpoint->file_stats = NULL;
	}

	return endpoint;

}

static void cerver_http_endpoint_params_names_delete (HttpEndpoint *endpoint) {

	if (endpoint->params_names) {
		for (unsigned int idx = 0; idx < endpoint->n_params; idx++) {
			free (endpoint->params_names[idx]);
		}

		free (endpoint->params_names);
		endpoint->params_names = NULL;
	}

	endpoint->n_params = 0;

}

void cerver_http_endpoint_delete (void *endpoint_ptr) {

	if (endpoint_ptr) {
		HttpEndpoint *endpoint = (HttpEndpoint *) endpoint_ptr;

		str_delete (endpoint->path);

		http_route_settings_end (&endpoint->settings);

		// the resolved settings only keep references to the custom data
		http_middlewares_end (&endpoint->resolved.middlewares);

		cerver_http_endpoint_params_names_delete (endpoint);

		cerver_http_route_stats_delete (endpoint->stats);
		cerver_http_route_file_stats_delete (endpoint->file_stats);

		free (endpoint);
	}

}

// creates an endpoint with its complete path
HttpEndpoint *cerver_http_endpoint_create (
	const char *path, const CerverHttpMethod method, const HttpHandler handler
) {

	HttpEndpoint *endpoint = cerver_http_endpoint_new ();
	if (endpoint) {
		endpoint->path = str_new (path);
		endpoint->method = method;
		endpoint->handler = handler;

		if (!endpoint->path) {
			cerver_http_endpoint_delete (endpoint);
			endpoint = NULL;
		}
	}

	return endpoint;

}

const String *cerver_http_endpoint_get_path (
	const HttpEndpoint *endpoint
) {

	return endpoint ? endpoint->path : NULL;

}

CerverHttpMethod cerver_http_endpoint_get_method (
	const HttpEndpoint *endpoint
) {

	return endpoint ? endpoint->method : (CerverHttpMethod) REQUEST_METHOD_UNDEFINED;

}

void cerver_http_endpoint_set_modifier (
	HttpEndpoint *endpoint, const CerverHttpRouteModifier modifier
) {

	if (endpoint) {
		endpoint->settings.modifier = modifier;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_MODIFIER;
	}

}

void cerver_http_endpoint_set_auth (
	HttpEndpoint *endpoint, const CerverHttpRouteAuthType auth_type
) {

	if (endpoint) {
		endpoint->settings.auth_type = auth_type;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_AUTH_TYPE;
	}

}

void cerver_http_endpoint_set_client_certificate (
	HttpEndpoint *endpoint, const CerverHttpClientCertificate certificate
) {

	if (endpoint) {
		endpoint->settings.client_certificate = certificate;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_CLIENT_CERTIFICATE;
	}

}

void cerver_http_endpoint_set_decode_data (
	HttpEndpoint *endpoint,
	HttpDecodeData decode_data, void (*delete_decoded_data)(void *)
) {

	if (endpoint) {
		endpoint->settings.decode_data = decode_data;
		endpoint->settings.delete_decoded_data = delete_decoded_data;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_DECODE_DATA;
	}

}

void cerver_http_endpoint_set_decode_data_into_json (
	HttpEndpoint *endpoint
) {

	cerver_http_endpoint_set_decode_data (endpoint, http_decode_data_into_json, free);

}

void cerver_http_endpoint_set_authentication_handler (
	HttpEndpoint *endpoint, const HttpAuthenticationHandler authentication_handler
) {

	if (endpoint) {
		endpoint->settings.authentication_handler = authentication_handler;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_AUTHENTICATION_HANDLER;
	}

}

void cerver_http_endpoint_set_authentication_with_body (
	HttpEndpoint *endpoint, const bool authentication_with_body
) {

	if (endpoint) {
		endpoint->settings.authentication_with_body = authentication_with_body;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_AUTHENTICATION_WITH_BODY;
	}

}

// the endpoint owns the data, it is deleted with delete_custom_data
void cerver_http_endpoint_set_custom_data (
	HttpEndpoint *endpoint, void *custom_data, void (*delete_custom_data)(void *)
) {

	if (endpoint) {
		http_route_settings_replace_custom_data (&endpoint->settings, custom_data, delete_custom_data);
	}

}

// the custom data of the endpoint, or the one that it inherits from its groups
const void *cerver_http_endpoint_get_custom_data (
	const HttpEndpoint *endpoint
) {

	const void *custom_data = NULL;

	if (endpoint) {
		custom_data = (endpoint->settings.set & HTTP_ROUTE_SETTING_CUSTOM_DATA) ?
			endpoint->settings.custom_data : endpoint->resolved.custom_data;
	}

	return custom_data;

}

void cerver_http_endpoint_set_max_body_size (
	HttpEndpoint *endpoint, const size_t max_body_size
) {

	if (endpoint) {
		endpoint->settings.max_body_size = max_body_size;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_MAX_BODY_SIZE;
	}

}

void cerver_http_endpoint_set_max_file_size (
	HttpEndpoint *endpoint, const size_t max_file_size
) {

	if (endpoint) http_route_settings_set_max_file_size (&endpoint->settings, max_file_size);

}

void cerver_http_endpoint_set_max_multipart_parts (
	HttpEndpoint *endpoint, const unsigned int max_multipart_parts
) {

	if (endpoint) http_route_settings_set_max_multipart_parts (&endpoint->settings, max_multipart_parts);

}

void cerver_http_endpoint_set_part_handlers (
	HttpEndpoint *endpoint, const CerverHttpPartHandlers *handlers
) {

	if (endpoint) http_route_settings_set_part_handlers (&endpoint->settings, handlers);

}

void cerver_http_endpoint_set_compression_min_size (
	HttpEndpoint *endpoint, const size_t min_size
) {

	if (endpoint) http_route_settings_set_compression_min_size (&endpoint->settings, min_size);

}

u8 cerver_http_endpoint_set_compression_level (
	HttpEndpoint *endpoint, const int level
) {

	return endpoint ? http_route_settings_set_compression_level (&endpoint->settings, level) : 1;

}

void cerver_http_endpoint_set_body_streaming (
	HttpEndpoint *endpoint, const bool streaming
) {

	if (endpoint) {
		endpoint->settings.body_streaming = streaming;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_BODY_STREAMING;
	}

}

void cerver_http_endpoint_set_cors (
	HttpEndpoint *endpoint, const bool cors
) {

	if (endpoint) {
		endpoint->settings.cors = cors;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_CORS;
	}

}

void cerver_http_endpoint_set_etag (
	HttpEndpoint *endpoint, const bool etag
) {

	if (endpoint) {
		endpoint->settings.etag = etag;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_ETAG;
	}

}

void cerver_http_endpoint_set_compression (
	HttpEndpoint *endpoint, const bool compression
) {

	if (endpoint) {
		endpoint->settings.compression = compression;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_COMPRESSION;
	}

}

void cerver_http_endpoint_set_compression_zstd (
	HttpEndpoint *endpoint, const bool zstd
) {

	if (endpoint) {
		endpoint->settings.compression_zstd = zstd;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_COMPRESSION_ZSTD;
	}

}

void cerver_http_endpoint_set_pool (
	HttpEndpoint *endpoint, const char *name
) {

	if (endpoint && http_route_settings_set_pool (&endpoint->settings, name)) {
		http_tree_error (
			endpoint->group ? endpoint->group->tree : NULL,
			"route %s \"%s\" - the name of its pool is too long",
			cerver_http_method_to_string (endpoint->method),
			endpoint->path ? endpoint->path->str : http_tree_empty_path
		);
	}

}

// the id is checked when the tree is compiled: the listeners of the cerver can be added after its routes,
// but before they are compiled, because the errors of the tree are kept
void cerver_http_endpoint_set_listener (
	HttpEndpoint *endpoint, const u32 listener_id
) {

	if (endpoint) {
		endpoint->settings.listener = listener_id;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_LISTENER;
	}

}

u8 cerver_http_endpoint_add_before (
	HttpEndpoint *endpoint, const HttpBeforeMiddleware middleware
) {

	return endpoint ? http_middlewares_add_before (&endpoint->settings.middlewares, middleware) : 1;

}

u8 cerver_http_endpoint_add_after (
	HttpEndpoint *endpoint, const HttpAfterMiddleware middleware
) {

	return endpoint ? http_middlewares_add_after (&endpoint->settings.middlewares, middleware) : 1;

}

#pragma endregion

#pragma region websocket

void cerver_http_endpoint_set_web_socket (
	HttpEndpoint *endpoint, const CerverHttpWebSocketHandlers *handlers
) {

	if (endpoint && handlers) {
		cerver_http_endpoint_set_modifier (endpoint, HTTP_ROUTE_MODIFIER_WEB_SOCKET);
		cerver_http_web_socket_settings_set_handlers (&endpoint->settings.web_socket, handlers);
	}

}

CerverHttpWebSocketSettings *cerver_http_endpoint_get_web_socket_settings (HttpEndpoint *endpoint) {

	return endpoint ? &endpoint->settings.web_socket : NULL;

}

#pragma endregion

#pragma region paths

// joins a path relative to a prefix, eg. "/api" and "users" is "/api/users"
String *http_tree_path_join (
	const char *prefix, const char *path
) {

	const char *relative = path ? path : http_tree_empty_path;
	if (*relative == HTTP_TREE_PATH_SEPARATOR) relative += 1;

	const bool root = !strcmp (prefix, http_tree_root_path);

	String *joined = NULL;
	if (!*relative) joined = str_new (prefix);
	else if (root) joined = str_create ("/%s", relative);
	else joined = str_create ("%s/%s", prefix, relative);

	return joined;

}

static bool http_tree_name_is_valid (const char *name, const size_t name_len) {

	bool valid = true;

	for (size_t idx = 0; idx < name_len; idx++) {
		if (!isalnum ((unsigned char) name[idx]) && (name[idx] != '_')) {
			valid = false;
			break;
		}
	}

	return valid;

}

// parses ":name" or ":name<validator>"
// returns 0 on success, 1 on error
static u8 http_tree_segment_parse_param (
	HttpTreeSegment *segment, const char *text, const size_t text_len,
	char *error, const size_t error_size
) {

	const char *name = text + 1;
	const char *start = (const char *) memchr (name, HTTP_TREE_VALIDATOR_START, text_len - 1);

	segment->type = HTTP_ROUTE_NODE_TYPE_PARAM;
	segment->name = name;
	segment->name_len = start ? (size_t) (start - name) : text_len - 1;

	if (!segment->name_len || !http_tree_name_is_valid (segment->name, segment->name_len)) {
		(void) snprintf (error, error_size, "the param \"%.*s\" needs a name of letters, digits or '_'", (int) text_len, text);
		return 1;
	}

	if (start) {
		segment->validator = start + 1;
		segment->validator_len = (size_t) ((text + text_len - 1) - segment->validator);

		if (
			(text[text_len - 1] != HTTP_TREE_VALIDATOR_END)
			|| !segment->validator_len
			|| (segment->validator_len >= HTTP_PARAM_VALIDATOR_NAME_SIZE)
			|| !http_tree_name_is_valid (segment->validator, segment->validator_len)
		) {
			(void) snprintf (error, error_size, "the param \"%.*s\" has an invalid validator", (int) text_len, text);
			return 1;
		}
	}

	return 0;

}

// parses a segment of a path
// returns 0 on success, 1 on error
static u8 http_tree_segment_parse (
	HttpTreeSegment *segment, const char *text, const size_t text_len, const bool last,
	char *error, const size_t error_size
) {

	(void) memset (segment, 0, sizeof (HttpTreeSegment));

	segment->text = text;
	segment->text_len = text_len;

	if (!text_len) {
		(void) snprintf (error, error_size, "a path can not have empty segments (\"//\" or a trailing \"/\")");
		return 1;
	}

	if (text[0] == HTTP_TREE_PARAM_PREFIX) {
		return http_tree_segment_parse_param (segment, text, text_len, error, error_size);
	}

	if (text[0] == HTTP_TREE_WILDCARD_PREFIX) {
		segment->type = HTTP_ROUTE_NODE_TYPE_WILDCARD;
		segment->name = text + 1;
		segment->name_len = text_len - 1;

		if (!last) {
			(void) snprintf (error, error_size, "the wildcard \"%.*s\" must be the last segment", (int) text_len, text);
			return 1;
		}

		if (!http_tree_name_is_valid (segment->name, segment->name_len)) {
			(void) snprintf (error, error_size, "the wildcard \"%.*s\" has an invalid name", (int) text_len, text);
			return 1;
		}

		return 0;
	}

	segment->type = HTTP_ROUTE_NODE_TYPE_STATIC;

	return 0;

}

// iterates the segments of a path without its first '/'
// returns 0 on success, 1 on error
typedef u8 (*HttpTreeSegmentCallback)(const HttpTreeSegment *segment, void *data);

static u8 http_tree_path_segments (
	const char *path, HttpTreeSegmentCallback callback, void *data,
	char *error, const size_t error_size
) {

	const char *relative = (*path == HTTP_TREE_PATH_SEPARATOR) ? path + 1 : path;
	const size_t relative_len = strlen (relative);

	u8 retval = 0;
	HttpTreeSegment segment = { HTTP_ROUTE_NODE_TYPE_NONE, NULL, 0, NULL, 0, NULL, 0 };

	size_t position = 0;
	while (!retval && (position < relative_len)) {
		const char *start = relative + position;
		const char *end = (const char *) memchr (start, HTTP_TREE_PATH_SEPARATOR, relative_len - position);
		const size_t text_len = end ? (size_t) (end - start) : relative_len - position;
		const bool last = !end;

		retval = http_tree_segment_parse (&segment, start, text_len, last, error, error_size);

		// a trailing '/' is an empty last segment
		if (!retval && end && ((size_t) (end - relative) + 1 == relative_len)) {
			(void) snprintf (error, error_size, "a path can not end with \"/\"");
			retval = 1;
		}

		if (!retval && callback) retval = callback (&segment, data);

		position += text_len + 1;
	}

	return retval;

}

// checks the syntax of a path relative to a group
// returns 0 if it is valid, 1 if it is not (the reason is written in error)
u8 cerver_http_tree_path_validate (
	const char *path, char *error, const size_t error_size
) {

	u8 retval = 1;

	if (path) {
		// only the root itself can be a single '/'
		const char *relative = (*path == HTTP_TREE_PATH_SEPARATOR) ? path + 1 : path;
		retval = (*relative == HTTP_TREE_PATH_SEPARATOR) ?
			(u8) (snprintf (error, error_size, "a path can not start with \"//\"") > 0) :
			http_tree_path_segments (path, NULL, NULL, error, error_size);
	}

	else {
		(void) snprintf (error, error_size, "a path is required");
	}

	return retval;

}

#pragma endregion

#pragma region group

#define HTTP_TREE_GROUP_MEMORY_ERROR		"group \"%s\" - there is no memory for it"

static HttpGroup *cerver_http_group_new (void) {

	HttpGroup *group = (HttpGroup *) malloc (sizeof (HttpGroup));
	if (group) {
		group->prefix = NULL;

		group->parent = NULL;
		group->tree = NULL;

		http_route_settings_init (&group->settings);

		group->groups = dlist_init (cerver_http_group_delete, NULL);
		group->endpoints = dlist_init (cerver_http_endpoint_delete, NULL);
	}

	return group;

}

void cerver_http_group_delete (void *group_ptr) {

	if (group_ptr) {
		HttpGroup *group = (HttpGroup *) group_ptr;

		str_delete (group->prefix);

		dlist_delete (group->groups);
		dlist_delete (group->endpoints);

		http_route_settings_end (&group->settings);

		free (group);
	}

}

// validates the prefix and creates the group under parent_prefix
static HttpGroup *cerver_http_group_create_internal (
	HttpTree *tree, HttpGroup *parent, const char *parent_prefix, const char *prefix
) {

	HttpGroup *group = NULL;

	// a group without prefix is the same path as its parent
	const char *relative = prefix ? prefix : http_tree_empty_path;

	char error[HTTP_TREE_ERROR_SIZE] = { 0 };
	if (cerver_http_tree_path_validate (relative, error, HTTP_TREE_ERROR_SIZE)) {
		http_tree_error (tree, "group \"%s\" - %s", relative, error);
	}

	else {
		group = cerver_http_group_new ();
		if (group) {
			group->prefix = http_tree_path_join (parent_prefix, relative);
			group->parent = parent;
			group->tree = tree;

			// without memory for one of its parts
			if (!group->prefix || !group->groups || !group->endpoints) {
				cerver_http_group_delete (group);
				group = NULL;
			}
		}

		if (!group) http_tree_error (tree, HTTP_TREE_GROUP_MEMORY_ERROR, relative);
	}

	return group;

}

// creates a top level group in the cerver, the prefix can be "" or "/" for the root
HttpGroup *cerver_http_group_create (
	HttpCerver *http_cerver, const char *prefix
) {

	HttpGroup *group = NULL;

	if (http_cerver && http_cerver->tree) {
		group = cerver_http_group_create_internal (
			http_cerver->tree, NULL, http_tree_root_path, prefix
		);

		if (group && dlist_insert_at_end_unsafe (http_cerver->tree->groups, group)) {
			http_tree_error (http_cerver->tree, HTTP_TREE_GROUP_MEMORY_ERROR, group->prefix->str);
			cerver_http_group_delete (group);
			group = NULL;
		}
	}

	return group;

}

// creates a group inside another one
HttpGroup *cerver_http_group_subgroup_add (
	HttpGroup *parent, const char *prefix
) {

	HttpGroup *group = NULL;

	if (parent) {
		group = cerver_http_group_create_internal (
			parent->tree, parent, parent->prefix->str, prefix
		);

		if (group && dlist_insert_at_end_unsafe (parent->groups, group)) {
			http_tree_error (parent->tree, HTTP_TREE_GROUP_MEMORY_ERROR, group->prefix->str);
			cerver_http_group_delete (group);
			group = NULL;
		}
	}

	return group;

}

const String *cerver_http_group_get_prefix (
	const HttpGroup *group
) {

	return group ? group->prefix : NULL;

}

// adds an endpoint to the group, the path is relative to the group's prefix,
// only a WebSocket endpoint can be without a handler
static HttpEndpoint *cerver_http_group_endpoint_add (
	HttpGroup *group,
	const CerverHttpMethod method, const char *path, const HttpHandler handler,
	const bool handler_required
) {

	HttpEndpoint *endpoint = NULL;

	if (group) {
		char error[HTTP_TREE_ERROR_SIZE] = { 0 };

		if (!cerver_http_method_is_valid (method)) {
			http_tree_error (group->tree, "route \"%s\" - the method %d is not valid", path ? path : "", (int) method);
		}

		else if (handler_required && !handler) {
			http_tree_error (group->tree, "route %s \"%s\" - a handler is required", cerver_http_method_to_string (method), path ? path : "");
		}

		else if (cerver_http_tree_path_validate (path, error, HTTP_TREE_ERROR_SIZE)) {
			http_tree_error (group->tree, "route %s \"%s\" - %s", cerver_http_method_to_string (method), path ? path : "", error);
		}

		else {
			String *complete = http_tree_path_join (group->prefix->str, path);
			if (complete) {
				endpoint = cerver_http_endpoint_create (complete->str, method, handler);
				str_delete (complete);
			}

			if (endpoint) {
				endpoint->group = group;
				endpoint->stats = cerver_http_route_stats_new ();
				endpoint->file_stats = cerver_http_route_file_stats_create ();

				if (
					!endpoint->stats || !endpoint->file_stats
					|| dlist_insert_at_end_unsafe (group->endpoints, endpoint)
				) {
					cerver_http_endpoint_delete (endpoint);
					endpoint = NULL;
				}
			}

			if (!endpoint) {
				http_tree_error (
					group->tree, "route %s \"%s\" - there is no memory for it", cerver_http_method_to_string (method), path
				);
			}
		}
	}

	return endpoint;

}

// adds an endpoint to the group, the path is relative to the group's prefix
HttpEndpoint *cerver_http_group_route_add (
	HttpGroup *group,
	const CerverHttpMethod method, const char *path, const HttpHandler handler
) {

	return cerver_http_group_endpoint_add (group, method, path, handler, true);

}

HttpEndpoint *cerver_http_group_root_add (
	HttpGroup *group,
	const CerverHttpMethod method, const HttpHandler handler
) {

	return cerver_http_group_route_add (group, method, http_tree_empty_path, handler);

}

HttpEndpoint *cerver_http_group_get (
	HttpGroup *group, const char *path, const HttpHandler handler
) {

	return cerver_http_group_route_add (group, REQUEST_METHOD_GET, path, handler);

}

HttpEndpoint *cerver_http_group_post (
	HttpGroup *group, const char *path, const HttpHandler handler
) {

	return cerver_http_group_route_add (group, REQUEST_METHOD_POST, path, handler);

}

HttpEndpoint *cerver_http_group_put (
	HttpGroup *group, const char *path, const HttpHandler handler
) {

	return cerver_http_group_route_add (group, REQUEST_METHOD_PUT, path, handler);

}

HttpEndpoint *cerver_http_group_patch (
	HttpGroup *group, const char *path, const HttpHandler handler
) {

	return cerver_http_group_route_add (group, REQUEST_METHOD_PATCH, path, handler);

}

HttpEndpoint *cerver_http_group_delete_route (
	HttpGroup *group, const char *path, const HttpHandler handler
) {

	return cerver_http_group_route_add (group, REQUEST_METHOD_DELETE, path, handler);

}

void cerver_http_group_set_modifier (
	HttpGroup *group, const CerverHttpRouteModifier modifier
) {

	if (group) {
		group->settings.modifier = modifier;
		group->settings.set |= HTTP_ROUTE_SETTING_MODIFIER;
	}

}

void cerver_http_group_set_auth (
	HttpGroup *group, const CerverHttpRouteAuthType auth_type
) {

	if (group) {
		group->settings.auth_type = auth_type;
		group->settings.set |= HTTP_ROUTE_SETTING_AUTH_TYPE;
	}

}

void cerver_http_group_set_client_certificate (
	HttpGroup *group, const CerverHttpClientCertificate certificate
) {

	if (group) {
		group->settings.client_certificate = certificate;
		group->settings.set |= HTTP_ROUTE_SETTING_CLIENT_CERTIFICATE;
	}

}

void cerver_http_group_set_decode_data (
	HttpGroup *group,
	HttpDecodeData decode_data, void (*delete_decoded_data)(void *)
) {

	if (group) {
		group->settings.decode_data = decode_data;
		group->settings.delete_decoded_data = delete_decoded_data;
		group->settings.set |= HTTP_ROUTE_SETTING_DECODE_DATA;
	}

}

void cerver_http_group_set_decode_data_into_json (
	HttpGroup *group
) {

	cerver_http_group_set_decode_data (group, http_decode_data_into_json, free);

}

void cerver_http_group_set_authentication_handler (
	HttpGroup *group, const HttpAuthenticationHandler authentication_handler
) {

	if (group) {
		group->settings.authentication_handler = authentication_handler;
		group->settings.set |= HTTP_ROUTE_SETTING_AUTHENTICATION_HANDLER;
	}

}

void cerver_http_group_set_authentication_with_body (
	HttpGroup *group, const bool authentication_with_body
) {

	if (group) {
		group->settings.authentication_with_body = authentication_with_body;
		group->settings.set |= HTTP_ROUTE_SETTING_AUTHENTICATION_WITH_BODY;
	}

}

// the group owns the data, it is deleted with delete_custom_data
void cerver_http_group_set_custom_data (
	HttpGroup *group, void *custom_data, void (*delete_custom_data)(void *)
) {

	if (group) {
		http_route_settings_replace_custom_data (&group->settings, custom_data, delete_custom_data);
	}

}

void cerver_http_group_set_max_body_size (
	HttpGroup *group, const size_t max_body_size
) {

	if (group) {
		group->settings.max_body_size = max_body_size;
		group->settings.set |= HTTP_ROUTE_SETTING_MAX_BODY_SIZE;
	}

}

void cerver_http_group_set_max_file_size (
	HttpGroup *group, const size_t max_file_size
) {

	if (group) http_route_settings_set_max_file_size (&group->settings, max_file_size);

}

void cerver_http_group_set_max_multipart_parts (
	HttpGroup *group, const unsigned int max_multipart_parts
) {

	if (group) http_route_settings_set_max_multipart_parts (&group->settings, max_multipart_parts);

}

void cerver_http_group_set_part_handlers (
	HttpGroup *group, const CerverHttpPartHandlers *handlers
) {

	if (group) http_route_settings_set_part_handlers (&group->settings, handlers);

}

void cerver_http_group_set_compression_min_size (
	HttpGroup *group, const size_t min_size
) {

	if (group) http_route_settings_set_compression_min_size (&group->settings, min_size);

}

u8 cerver_http_group_set_compression_level (
	HttpGroup *group, const int level
) {

	return group ? http_route_settings_set_compression_level (&group->settings, level) : 1;

}

void cerver_http_group_set_body_streaming (
	HttpGroup *group, const bool streaming
) {

	if (group) {
		group->settings.body_streaming = streaming;
		group->settings.set |= HTTP_ROUTE_SETTING_BODY_STREAMING;
	}

}

void cerver_http_group_set_cors (
	HttpGroup *group, const bool cors
) {

	if (group) {
		group->settings.cors = cors;
		group->settings.set |= HTTP_ROUTE_SETTING_CORS;
	}

}

void cerver_http_group_set_etag (
	HttpGroup *group, const bool etag
) {

	if (group) {
		group->settings.etag = etag;
		group->settings.set |= HTTP_ROUTE_SETTING_ETAG;
	}

}

void cerver_http_group_set_compression (
	HttpGroup *group, const bool compression
) {

	if (group) {
		group->settings.compression = compression;
		group->settings.set |= HTTP_ROUTE_SETTING_COMPRESSION;
	}

}

void cerver_http_group_set_compression_zstd (
	HttpGroup *group, const bool zstd
) {

	if (group) {
		group->settings.compression_zstd = zstd;
		group->settings.set |= HTTP_ROUTE_SETTING_COMPRESSION_ZSTD;
	}

}

void cerver_http_group_set_pool (
	HttpGroup *group, const char *name
) {

	if (group && http_route_settings_set_pool (&group->settings, name)) {
		http_tree_error (
			group->tree, "group \"%s\" - the name of its pool is too long",
			group->prefix ? group->prefix->str : http_tree_empty_path
		);
	}

}

void cerver_http_group_set_listener (
	HttpGroup *group, const u32 listener_id
) {

	if (group) {
		group->settings.listener = listener_id;
		group->settings.set |= HTTP_ROUTE_SETTING_LISTENER;
	}

}

u8 cerver_http_group_add_before (
	HttpGroup *group, const HttpBeforeMiddleware middleware
) {

	return group ? http_middlewares_add_before (&group->settings.middlewares, middleware) : 1;

}

u8 cerver_http_group_add_after (
	HttpGroup *group, const HttpAfterMiddleware middleware
) {

	return group ? http_middlewares_add_after (&group->settings.middlewares, middleware) : 1;

}

HttpEndpoint *cerver_http_group_web_socket_add (
	HttpGroup *group, const char *path, const CerverHttpWebSocketHandlers *handlers
) {

	HttpEndpoint *endpoint = cerver_http_group_endpoint_add (group, REQUEST_METHOD_GET, path, NULL, false);

	// without handlers it inherits the ones of its groups
	cerver_http_endpoint_set_modifier (endpoint, HTTP_ROUTE_MODIFIER_WEB_SOCKET);
	if (endpoint && handlers) cerver_http_web_socket_settings_set_handlers (&endpoint->settings.web_socket, handlers);

	return endpoint;

}

void cerver_http_group_set_web_socket (
	HttpGroup *group, const CerverHttpWebSocketHandlers *handlers
) {

	if (group && handlers) cerver_http_web_socket_settings_set_handlers (&group->settings.web_socket, handlers);

}

CerverHttpWebSocketSettings *cerver_http_group_get_web_socket_settings (HttpGroup *group) {

	return group ? &group->settings.web_socket : NULL;

}

#pragma endregion

#pragma region nodes

static HttpRouteNode *http_route_node_new (const HttpRouteNodeType type) {

	HttpRouteNode *node = (HttpRouteNode *) malloc (sizeof (HttpRouteNode));
	if (node) {
		(void) memset (node, 0, sizeof (HttpRouteNode));
		node->type = type;
	}

	return node;

}

static void http_route_node_delete (HttpRouteNode *node) {

	if (node) {
		for (size_t idx = 0; idx < node->n_statics; idx++) {
			http_route_node_delete (node->statics[idx]);
		}

		for (size_t idx = 0; idx < node->n_params; idx++) {
			http_route_node_delete (node->params[idx]);
		}

		http_route_node_delete (node->wildcard);

		free (node->statics);
		free (node->params);
		free (node->listeners);

		str_delete (node->segment);

		free (node);
	}

}

// adds a child to an array of children
// returns the child, NULL on error
static HttpRouteNode *http_route_node_children_add (
	HttpRouteNode ***children, size_t *n_children, HttpRouteNode *child
) {

	HttpRouteNode **added = (HttpRouteNode **) realloc (
		*children, (*n_children + 1) * sizeof (HttpRouteNode *)
	);

	if (added && child) {
		added[*n_children] = child;
		*children = added;
		*n_children += 1;
	}

	else {
		if (added) *children = added;
		http_route_node_delete (child);
		child = NULL;
	}

	return child;

}

static bool http_route_node_segment_equals (
	const String *segment, const char *text, const size_t text_len
) {

	return segment && (segment->len == text_len) && !strncmp (segment->str, text, text_len);

}

static HttpRouteNode *http_route_node_static_get (
	HttpRouteNode *node, const char *text, const size_t text_len
) {

	for (size_t idx = 0; idx < node->n_statics; idx++) {
		if (http_route_node_segment_equals (node->statics[idx]->segment, text, text_len)) {
			return node->statics[idx];
		}
	}

	HttpRouteNode *child = http_route_node_new (HTTP_ROUTE_NODE_TYPE_STATIC);
	if (child) {
		child->segment = str_create_from_bytes (text, text_len);
		if (!child->segment) {
			http_route_node_delete (child);
			child = NULL;
		}
	}

	return http_route_node_children_add (&node->statics, &node->n_statics, child);

}

static HttpRouteNode *http_route_node_param_get (
	HttpRouteNode *node, const HttpParamValidator *validator
) {

	for (size_t idx = 0; idx < node->n_params; idx++) {
		if (node->params[idx]->validator == validator) {
			return node->params[idx];
		}
	}

	HttpRouteNode *child = http_route_node_new (HTTP_ROUTE_NODE_TYPE_PARAM);
	if (child) {
		child->validator = validator;
		if (validator) child->segment = str_new (validator->name);
	}

	return http_route_node_children_add (&node->params, &node->n_params, child);

}

static HttpRouteNode *http_route_node_wildcard_get (HttpRouteNode *node) {

	if (!node->wildcard) {
		node->wildcard = http_route_node_new (HTTP_ROUTE_NODE_TYPE_WILDCARD);
	}

	return node->wildcard;

}

static int http_route_node_static_comparator (const void *a, const void *b) {

	const HttpRouteNode *first = *(const HttpRouteNode **) a;
	const HttpRouteNode *second = *(const HttpRouteNode **) b;

	return strcmp (first->segment->str, second->segment->str);

}

// the params with a validator are tried before the one without it
static int http_route_node_param_comparator (const void *a, const void *b) {

	const HttpRouteNode *first = *(const HttpRouteNode **) a;
	const HttpRouteNode *second = *(const HttpRouteNode **) b;

	return (first->validator ? 0 : 1) - (second->validator ? 0 : 1);

}

// a marker for the methods that have an endpoint in the Allow header
static void http_route_node_allow_marker (CerverHttpContext *context) {

	(void) context;

}

static bool cerver_http_endpoint_is_limited (const HttpEndpoint *endpoint) {

	return (endpoint->resolved.set & HTTP_ROUTE_SETTING_LISTENER) != 0;

}

bool cerver_http_endpoint_is_served (
	const HttpEndpoint *endpoint, const u32 listener
) {

	return !cerver_http_endpoint_is_limited (endpoint) || (endpoint->resolved.listener == listener);

}

// the methods with a marker, with HEAD (when they have GET) and OPTIONS
static size_t http_route_node_allow_string (HttpHandler *methods, char *allow) {

	if (methods[REQUEST_METHOD_GET]) methods[REQUEST_METHOD_HEAD] = http_route_node_allow_marker;
	methods[REQUEST_METHOD_OPTIONS] = http_route_node_allow_marker;

	return cerver_http_route_methods_string (methods, allow, HTTP_TREE_ALLOW_SIZE);

}

// the methods of all the endpoints of the node
static void http_route_node_allow_build (HttpRouteNode *node) {

	HttpHandler methods[REQUEST_METHOD_SIZE] = { 0 };

	for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
		const HttpEndpoint *endpoint = node->endpoints[method];
		if (endpoint) {
			methods[method] = http_route_node_allow_marker;
			if (endpoint->resolved.cors) node->cors = true;
			if (cerver_http_endpoint_is_limited (endpoint)) node->limited = true;
		}
	}

	node->allow_len = http_route_node_allow_string (methods, node->allow);

}

// what a listener serves of the node
static void http_route_node_listener_build (
	const HttpRouteNode *node, const u32 listener, HttpRouteListener *served
) {

	HttpHandler methods[REQUEST_METHOD_SIZE] = { 0 };

	for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
		const HttpEndpoint *endpoint = node->endpoints[method];
		if (endpoint && cerver_http_endpoint_is_served (endpoint, listener)) {
			methods[method] = http_route_node_allow_marker;
			served->served = true;
			if (endpoint->resolved.cors) served->cors = true;
		}
	}

	served->allow_len = http_route_node_allow_string (methods, served->allow);

}

// only a node with a limited endpoint keeps what each listener serves: its answers change with the listener
// returns 0 on success, 1 without memory
static u8 http_route_node_listeners_build (HttpRouteNode *node, const u32 n_listeners) {

	u8 retval = 1;

	node->listeners = (HttpRouteListener *) calloc (n_listeners, sizeof (HttpRouteListener));
	if (node->listeners) {
		node->n_listeners = n_listeners;

		for (u32 listener = 0; listener < n_listeners; listener++) {
			http_route_node_listener_build (node, listener, &node->listeners[listener]);
		}

		retval = 0;
	}

	return retval;

}

// sorts the children of each node and builds their Allow headers
// returns 0 on success, 1 without memory
static u8 http_route_node_finish (HttpRouteNode *node, const u32 n_listeners) {

	u8 errors = 0;

	if (node) {
		if (node->n_statics > 1) {
			qsort (node->statics, node->n_statics, sizeof (HttpRouteNode *), http_route_node_static_comparator);
		}

		if (node->n_params > 1) {
			qsort (node->params, node->n_params, sizeof (HttpRouteNode *), http_route_node_param_comparator);
		}

		if (node->n_endpoints) http_route_node_allow_build (node);
		if (node->limited) errors |= http_route_node_listeners_build (node, n_listeners);

		for (size_t idx = 0; idx < node->n_statics; idx++) {
			errors |= http_route_node_finish (node->statics[idx], n_listeners);
		}

		for (size_t idx = 0; idx < node->n_params; idx++) {
			errors |= http_route_node_finish (node->params[idx], n_listeners);
		}

		errors |= http_route_node_finish (node->wildcard, n_listeners);
	}

	return errors;

}

#pragma endregion

#pragma region tree

HttpTree *http_tree_create (HttpCerver *http_cerver) {

	HttpTree *tree = (HttpTree *) malloc (sizeof (HttpTree));
	if (tree) {
		tree->http_cerver = http_cerver;

		tree->groups = dlist_init (cerver_http_group_delete, NULL);
		tree->validators = dlist_init (cerver_http_param_validator_delete, NULL);

		tree->root = NULL;
		tree->compiled = false;
		tree->n_endpoints = 0;

		tree->max_params = HTTP_TREE_DEFAULT_MAX_PARAMS;
		tree->trailing_slash = HTTP_TREE_DEFAULT_TRAILING_SLASH;

		tree->method_not_allowed = false;
		tree->method_not_allowed_handler = NULL;

		http_middlewares_init (&tree->middlewares);

		tree->n_errors = 0;
		(void) memset (tree->error, 0, HTTP_TREE_ERROR_SIZE);
	}

	return tree;

}

// a tree is kept without the lists that could not be allocated
bool http_tree_is_complete (const HttpTree *tree) {

	return tree && tree->groups && tree->validators;

}

void http_tree_delete (void *tree_ptr) {

	if (tree_ptr) {
		HttpTree *tree = (HttpTree *) tree_ptr;

		http_route_node_delete (tree->root);

		dlist_delete (tree->groups);
		dlist_delete (tree->validators);

		http_middlewares_end (&tree->middlewares);

		free (tree);
	}

}

// keeps the error of a registration, the first one is the one that is reported
void http_tree_error (
	HttpTree *tree, const char *format, ...
) {

	char message[HTTP_TREE_ERROR_SIZE] = { 0 };

	va_list args;
	va_start (args, format);
	(void) vsnprintf (message, HTTP_TREE_ERROR_SIZE, format, args);
	va_end (args);

	cerver_log_error ("[TREE] %s", message);

	if (tree) {
		if (!tree->n_errors) {
			(void) snprintf (tree->error, HTTP_TREE_ERROR_SIZE, "%s", message);
		}

		tree->n_errors += 1;
	}

}

static const HttpParamValidator *http_tree_validator_get (
	const HttpTree *tree, const char *name, const size_t name_len
) {

	const HttpParamValidator *validator = NULL;

	for (ListElement *le = dlist_start (tree->validators); le; le = le->next) {
		const HttpParamValidator *custom = (const HttpParamValidator *) le->data;
		if ((strlen (custom->name) == name_len) && !strncmp (custom->name, name, name_len)) {
			validator = custom;
			break;
		}
	}

	return validator ? validator : cerver_http_param_validator_builtin (name, name_len);

}

// the state of an endpoint while it is inserted in the tree
typedef struct HttpTreeInsert {

	HttpTree *tree;
	HttpEndpoint *endpoint;

	HttpRouteNode *node;

	unsigned int n_params;
	char *names[HTTP_TREE_DEFAULT_MAX_PARAMS + 1];
	unsigned int n_names;
	char **extra_names;

	char error[HTTP_TREE_ERROR_SIZE];

} HttpTreeInsert;

// keeps the name of a param, NULL for a wildcard without name
static u8 http_tree_insert_name (
	HttpTreeInsert *insert, const char *name, const size_t name_len
) {

	char **names = (char **) realloc (
		insert->extra_names, (insert->n_names + 1) * sizeof (char *)
	);

	char *copy = (names && name_len) ? strndup (name, name_len) : NULL;

	if (names) insert->extra_names = names;

	if (!names || (name_len && !copy)) {
		(void) snprintf (insert->error, HTTP_TREE_ERROR_SIZE, "failed to allocate the name of a param");
		return 1;
	}

	insert->extra_names[insert->n_names] = copy;
	insert->n_names += 1;

	return 0;

}

static u8 http_tree_insert_param (
	HttpTreeInsert *insert, const HttpTreeSegment *segment
) {

	const HttpParamValidator *validator = NULL;
	if (segment->validator) {
		validator = http_tree_validator_get (insert->tree, segment->validator, segment->validator_len);
		if (!validator) {
			(void) snprintf (
				insert->error, HTTP_TREE_ERROR_SIZE, "the validator \"%.*s\" is not registered",
				(int) segment->validator_len, segment->validator
			);

			return 1;
		}
	}

	insert->node = http_route_node_param_get (insert->node, validator);
	insert->n_params += 1;

	return http_tree_insert_name (insert, segment->name, segment->name_len);

}

static u8 http_tree_insert_segment (const HttpTreeSegment *segment, void *data) {

	HttpTreeInsert *insert = (HttpTreeInsert *) data;

	u8 retval = 0;

	switch (segment->type) {
		case HTTP_ROUTE_NODE_TYPE_STATIC:
			insert->node = http_route_node_static_get (insert->node, segment->text, segment->text_len);
			break;

		case HTTP_ROUTE_NODE_TYPE_PARAM:
			retval = http_tree_insert_param (insert, segment);
			break;

		case HTTP_ROUTE_NODE_TYPE_WILDCARD:
			insert->node = http_route_node_wildcard_get (insert->node);
			insert->n_params += 1;
			retval = http_tree_insert_name (insert, segment->name, segment->name_len);
			break;

		default:
			retval = 1;
			break;
	}

	if (!retval && !insert->node) {
		(void) snprintf (insert->error, HTTP_TREE_ERROR_SIZE, "failed to allocate a node of the tree");
		retval = 1;
	}

	return retval;

}

static void http_tree_insert_fail (HttpTreeInsert *insert) {

	const HttpEndpoint *endpoint = insert->endpoint;

	http_tree_error (
		insert->tree, "route %s %s - %s",
		cerver_http_method_to_string (endpoint->method), endpoint->path->str, insert->error
	);

	for (unsigned int idx = 0; idx < insert->n_names; idx++) free (insert->extra_names[idx]);
	free (insert->extra_names);

}

// adds a resolved endpoint to the routes tree
// returns 0 on success, 1 on error
u8 http_tree_insert (
	HttpTree *tree, HttpEndpoint *endpoint
) {

	HttpTreeInsert insert;
	(void) memset (&insert, 0, sizeof (HttpTreeInsert));
	insert.tree = tree;
	insert.endpoint = endpoint;

	if (!tree->root) tree->root = http_route_node_new (HTTP_ROUTE_NODE_TYPE_STATIC);
	insert.node = tree->root;

	u8 retval = insert.node ? http_tree_path_segments (
		endpoint->path->str, http_tree_insert_segment, &insert,
		insert.error, HTTP_TREE_ERROR_SIZE
	) : 1;

	if (!retval && (insert.n_params > tree->max_params)) {
		(void) snprintf (
			insert.error, HTTP_TREE_ERROR_SIZE, "it has %u params, the max is %u",
			insert.n_params, tree->max_params
		);

		retval = 1;
	}

	if (!retval && insert.node->endpoints[endpoint->method]) {
		(void) snprintf (
			insert.error, HTTP_TREE_ERROR_SIZE, "it is already registered as %s",
			insert.node->endpoints[endpoint->method]->path->str
		);

		retval = 1;
	}

	if (retval) {
		http_tree_insert_fail (&insert);
	}

	else {
		insert.node->endpoints[endpoint->method] = endpoint;
		insert.node->n_endpoints += 1;

		cerver_http_endpoint_params_names_delete (endpoint);
		endpoint->n_params = insert.n_names;
		endpoint->params_names = insert.extra_names;

		tree->n_endpoints += 1;
	}

	return retval;

}

// the middlewares of the groups, from the outermost one
static u8 http_tree_resolve_groups_middlewares (
	HttpMiddlewares *middlewares, const HttpGroup *group
) {

	u8 errors = 0;

	if (group) {
		errors |= http_tree_resolve_groups_middlewares (middlewares, group->parent);
		errors |= http_middlewares_append (middlewares, &group->settings.middlewares);
	}

	return errors;

}

// a WebSocket endpoint needs its handlers, set in it or in one of its groups, and it is a GET
static u8 http_tree_resolve_web_socket (
	HttpTree *tree, const HttpEndpoint *endpoint
) {

	u8 errors = 0;

	if (endpoint->resolved.modifier == HTTP_ROUTE_MODIFIER_WEB_SOCKET) {
		if (!(endpoint->resolved.web_socket.set & CERVER_HTTP_WEB_SOCKET_SETTING_HANDLERS)) {
			http_tree_error (
				tree, "websocket \"%s\" - it needs its handlers (cerver_http_endpoint_set_web_socket ())",
				endpoint->path->str
			);

			errors = 1;
		}

		else if (endpoint->method != REQUEST_METHOD_GET) {
			http_tree_error (
				tree, "websocket %s \"%s\" - a WebSocket endpoint is a GET",
				cerver_http_method_to_string (endpoint->method), endpoint->path->str
			);

			errors = 1;
		}
	}

	return errors;

}

// finds the pool that the endpoint or one of its groups chose, the cerver must have it
u8 http_tree_resolve_pool (
	HttpTree *tree, HttpEndpoint *endpoint
) {

	u8 errors = 0;

	HttpRouteSettings *resolved = &endpoint->resolved;

	resolved->pool = NULL;

	if (resolved->pool_name[0]) {
		resolved->pool = cerver_http_pool_get_with_name (tree->http_cerver, resolved->pool_name);
		if (!resolved->pool) {
			http_tree_error (
				tree, "route %s \"%s\" - the cerver has no pool \"%s\" (cerver_http_pool_create ())",
				cerver_http_method_to_string (endpoint->method), endpoint->path->str, resolved->pool_name
			);

			errors = 1;
		}
	}

	return errors;

}

// resolves the settings that the endpoint inherits from its groups
static u8 http_tree_resolve_endpoint (
	HttpTree *tree, HttpEndpoint *endpoint
) {

	http_middlewares_end (&endpoint->resolved.middlewares);

	HttpMiddlewares middlewares = endpoint->resolved.middlewares;
	endpoint->resolved = endpoint->settings;

	// the resolved settings never own the data
	endpoint->resolved.middlewares = middlewares;
	endpoint->resolved.delete_custom_data = NULL;

	for (const HttpGroup *group = endpoint->group; group; group = group->parent) {
		http_route_settings_inherit (&endpoint->resolved, &group->settings);
	}

	u8 errors = http_tree_resolve_web_socket (tree, endpoint);

	errors |= http_tree_resolve_pool (tree, endpoint);

	errors |= http_middlewares_append (&endpoint->resolved.middlewares, &tree->middlewares);
	errors |= http_tree_resolve_groups_middlewares (&endpoint->resolved.middlewares, endpoint->group);
	errors |= http_middlewares_append (&endpoint->resolved.middlewares, &endpoint->settings.middlewares);

	return errors;

}

// the listeners of the cerver of the tree, a tree without a cerver only has the main one
static u32 http_tree_get_n_listeners (const HttpTree *tree) {

	const u32 n_listeners = tree->http_cerver ? cerver_get_n_listeners (tree->http_cerver->cerver) : 0;

	return n_listeners ? n_listeners : (CERVER_LISTENER_MAIN + 1);

}

// the listener that a group or an endpoint set itself has to exist: the resolved one would miss
// an empty group, and a group whose listener is replaced by each of its endpoints
static bool http_tree_listener_is_missing (const HttpTree *tree, const HttpRouteSettings *settings) {

	return (settings->set & HTTP_ROUTE_SETTING_LISTENER)
		&& (settings->listener >= http_tree_get_n_listeners (tree));

}

static u8 http_tree_check_group_listener (HttpTree *tree, const HttpGroup *group) {

	u8 errors = 0;

	if (http_tree_listener_is_missing (tree, &group->settings)) {
		http_tree_error (
			tree, "group \"%s\" - the cerver has no listener %u (cerver_listener_add ())",
			group->prefix ? group->prefix->str : http_tree_empty_path, group->settings.listener
		);

		errors = 1;
	}

	return errors;

}

static u8 http_tree_check_endpoint_listener (HttpTree *tree, const HttpEndpoint *endpoint) {

	u8 errors = 0;

	if (http_tree_listener_is_missing (tree, &endpoint->settings)) {
		http_tree_error (
			tree, "route %s \"%s\" - the cerver has no listener %u (cerver_listener_add ())",
			cerver_http_method_to_string (endpoint->method), endpoint->path->str, endpoint->settings.listener
		);

		errors = 1;
	}

	return errors;

}

static u8 http_tree_compile_group (HttpTree *tree, HttpGroup *group) {

	u8 errors = http_tree_check_group_listener (tree, group);

	for (ListElement *le = dlist_start (group->endpoints); le; le = le->next) {
		HttpEndpoint *endpoint = (HttpEndpoint *) le->data;

		errors |= http_tree_check_endpoint_listener (tree, endpoint);
		errors |= http_tree_resolve_endpoint (tree, endpoint);
		errors |= http_tree_insert (tree, endpoint);
	}

	for (ListElement *le = dlist_start (group->groups); le; le = le->next) {
		errors |= http_tree_compile_group (tree, (HttpGroup *) le->data);
	}

	return errors;

}

// builds the routes tree with the groups
// returns 0 on success, 1 on error (the cerver does not start)
u8 http_tree_compile (HttpTree *tree) {

	u8 errors = 0;

	if (!http_tree_is_complete (tree)) {
		cerver_log_error ("[TREE] there was not enough memory to create the routes of the cerver!");

		errors = 1;
	}

	else {
		http_route_node_delete (tree->root);
		tree->root = http_route_node_new (HTTP_ROUTE_NODE_TYPE_STATIC);
		tree->n_endpoints = 0;

		for (ListElement *le = dlist_start (tree->groups); le; le = le->next) {
			errors |= http_tree_compile_group (tree, (HttpGroup *) le->data);
		}

		if (http_route_node_finish (tree->root, http_tree_get_n_listeners (tree))) {
			http_tree_error (tree, "failed to allocate what each listener serves of the routes");
		}

		tree->compiled = true;

		// an error during the registration also stops the cerver
		if (tree->n_errors) {
			cerver_log_error (
				"[TREE] %zu routes errors, the first one: %s",
				tree->n_errors, tree->error
			);

			errors = 1;
		}
	}

	return errors;

}

#pragma endregion

#pragma region match

static int http_tree_segment_compare (
	const String *segment, const char *text, const size_t text_len
) {

	const size_t length = (segment->len < text_len) ? segment->len : text_len;

	int result = strncmp (segment->str, text, length);
	if (!result) result = (segment->len < text_len) ? -1 : ((segment->len > text_len) ? 1 : 0);

	return result;

}

static const HttpRouteNode *http_tree_static_find (
	const HttpRouteNode *node, const char *text, const size_t text_len
) {

	const HttpRouteNode *found = NULL;

	size_t low = 0;
	size_t high = node->n_statics;
	while (low < high) {
		const size_t middle = low + ((high - low) / 2);
		const int result = http_tree_segment_compare (node->statics[middle]->segment, text, text_len);

		if (!result) {
			found = node->statics[middle];
			break;
		}

		if (result < 0) low = middle + 1;
		else high = middle;
	}

	return found;

}

// the state of a match, the params are written in order and removed when backtracking
typedef struct HttpTreeMatch {

	HttpRequestParam *params;
	unsigned int n_params;
	unsigned int max_params;

	// every node matches, whatever its listener
	bool any_listener;
	u32 listener;

	// a node that matched was skipped, its listener does not serve it
	bool hidden;
	// the skipped node of a path without params
	const HttpRouteNode *literal;

} HttpTreeMatch;

// a node without a limited endpoint is served complete in every listener
static bool http_tree_match_is_served (const HttpRouteNode *node, HttpTreeMatch *match) {

	bool served = true;

	if (node->limited && !match->any_listener) {
		served = (match->listener < node->n_listeners) && node->listeners[match->listener].served;
		if (!served) match->hidden = true;
	}

	return served;

}

// the last node of a path, the one of a path without params that is skipped is kept as the literal: a param
// was already written when its node gets here, and a wildcard never does (it is skipped before its param is
// written, in http_tree_match_wildcard ()), so the type of the node is only a second guard
static bool http_tree_match_last_is_served (const HttpRouteNode *node, HttpTreeMatch *match) {

	const bool served = http_tree_match_is_served (node, match);

	if (!served && (node->type == HTTP_ROUTE_NODE_TYPE_STATIC) && !match->n_params) {
		match->literal = node;
	}

	return served;

}

static const HttpRouteNode *http_tree_match_node (
	const HttpRouteNode *node, const char *rest, const size_t rest_len,
	HttpTreeMatch *match
);

// the node matched the segment, the rest of the path continues in its children
static const HttpRouteNode *http_tree_match_next (
	const HttpRouteNode *child, const char *next, const size_t next_len,
	const bool last, HttpTreeMatch *match
) {

	const HttpRouteNode *found = NULL;

	if (last) {
		if (child->n_endpoints && http_tree_match_last_is_served (child, match)) found = child;
	}

	// a '/' followed by nothing is an empty segment
	else if (next_len) {
		found = http_tree_match_node (child, next, next_len, match);
	}

	return found;

}

static bool http_tree_match_param_push (
	HttpTreeMatch *match, const char *value, const size_t length
) {

	bool pushed = false;

	if (match->n_params < match->max_params) {
		match->params[match->n_params].value = value;
		match->params[match->n_params].len = length;
		match->params[match->n_params].decoded = NULL;
		match->n_params += 1;

		pushed = true;
	}

	return pushed;

}

static const HttpRouteNode *http_tree_match_params (
	const HttpRouteNode *node,
	const char *segment, const size_t segment_len,
	const char *next, const size_t next_len, const bool last,
	HttpTreeMatch *match
) {

	const HttpRouteNode *found = NULL;

	for (size_t idx = 0; !found && (idx < node->n_params); idx++) {
		const HttpRouteNode *param = node->params[idx];
		if (param->validator && !param->validator->validate (segment, segment_len)) continue;

		if (http_tree_match_param_push (match, segment, segment_len)) {
			found = http_tree_match_next (param, next, next_len, last, match);
			if (!found) match->n_params -= 1;
		}
	}

	return found;

}

static const HttpRouteNode *http_tree_match_wildcard (
	const HttpRouteNode *node, const char *rest, const size_t rest_len,
	HttpTreeMatch *match
) {

	const HttpRouteNode *found = NULL;

	const HttpRouteNode *wildcard = node->wildcard;
	if (
		wildcard && wildcard->n_endpoints
		&& http_tree_match_is_served (wildcard, match)
		&& http_tree_match_param_push (match, rest, rest_len)
	) {
		found = wildcard;
	}

	return found;

}

// matches the rest of a path (after a '/') with the children of the node:
// the static child first, then the params and at last the wildcard
static const HttpRouteNode *http_tree_match_node (
	const HttpRouteNode *node, const char *rest, const size_t rest_len,
	HttpTreeMatch *match
) {

	const char *end = (const char *) memchr (rest, HTTP_TREE_PATH_SEPARATOR, rest_len);
	const size_t segment_len = end ? (size_t) (end - rest) : rest_len;
	const bool last = !end;

	const char *next = end ? end + 1 : NULL;
	const size_t next_len = end ? rest_len - segment_len - 1 : 0;

	// an empty segment ("//") never matches
	if (!segment_len) return NULL;

	const HttpRouteNode *found = NULL;

	const HttpRouteNode *child = http_tree_static_find (node, rest, segment_len);
	if (child) found = http_tree_match_next (child, next, next_len, last, match);

	if (!found) {
		found = http_tree_match_params (node, rest, segment_len, next, next_len, last, match);
	}

	if (!found) {
		found = http_tree_match_wildcard (node, rest, rest_len, match);
	}

	return found;

}

// matches a path with the tree, the params are written in the ones of the state (max_params + 1 slots)
// returns true if a node with endpoints that the state serves matched the path
static bool http_tree_match_path (
	const HttpTree *tree,
	const char *path, const size_t path_len,
	HttpTreeMatch *state, HttpRouteMatch *match
) {

	match->node = NULL;
	match->n_params = 0;

	if (tree && tree->root && path && path_len && (*path == HTTP_TREE_PATH_SEPARATOR)) {
		state->max_params = tree->max_params;

		// the path "/" is the root itself, that is never kept as the literal: no file has its path
		if (path_len == 1) {
			if (tree->root->n_endpoints && http_tree_match_is_served (tree->root, state)) {
				match->node = tree->root;
			}
		}

		else {
			match->node = http_tree_match_node (tree->root, path + 1, path_len - 1, state);
		}

		match->n_params = match->node ? state->n_params : 0;
	}

	return match->node != NULL;

}

bool http_tree_match (
	const HttpTree *tree,
	const char *path, const size_t path_len,
	HttpRequestParam *params, HttpRouteMatch *match
) {

	HttpTreeMatch state = { params, 0, 0, true, CERVER_LISTENER_MAIN, false, NULL };

	return http_tree_match_path (tree, path, path_len, &state, match);

}

bool http_tree_match_listener (
	const HttpTree *tree,
	const char *path, const size_t path_len, const u32 listener,
	HttpRequestParam *params, HttpRouteMatch *match,
	bool *hidden, const HttpRouteNode **literal
) {

	HttpTreeMatch state = { params, 0, 0, false, listener, false, NULL };

	const bool found = http_tree_match_path (tree, path, path_len, &state, match);

	if (state.hidden) *hidden = true;
	if (state.literal) *literal = state.literal;

	return found;

}

// the visit of every route that has a path
typedef struct HttpTreeVisit {

	// the path as it was, to restore each segment
	const char *original;
	char *path;
	size_t path_len;

	HttpTreeNodeVisit visit;
	void *args;

} HttpTreeVisit;

static bool http_tree_visit_node (
	const HttpRouteNode *node, char *rest, const size_t rest_len, const bool literal, const HttpTreeVisit *visit
);

static bool http_tree_visit_next (
	const HttpRouteNode *child, char *next, const size_t next_len, const bool literal, const HttpTreeVisit *visit
) {

	if (next) return next_len && http_tree_visit_node (child, next, next_len, literal, visit);

	return child->n_endpoints && visit->visit (visit->args, child, literal, visit->path, visit->path_len);

}

// each node is visited once at most, so the visits are never more than the nodes of the tree
static bool http_tree_visit_node (
	const HttpRouteNode *node, char *rest, const size_t rest_len, const bool literal, const HttpTreeVisit *visit
) {

	char *end = (char *) memchr (rest, HTTP_TREE_PATH_SEPARATOR, rest_len);
	const size_t segment_len = end ? (size_t) (end - rest) : rest_len;

	// an empty segment ("//") never matches
	if (!segment_len) return false;

	char *next = end ? end + 1 : NULL;
	const size_t next_len = end ? rest_len - segment_len - 1 : 0;

	bool stop = false;

	for (size_t idx = 0; !stop && (idx < node->n_statics); idx++) {
		const String *segment = node->statics[idx]->segment;
		if ((segment->len == segment_len) && !strncasecmp (segment->str, rest, segment_len)) {
			(void) memcpy (rest, segment->str, segment_len);
			stop = http_tree_visit_next (node->statics[idx], next, next_len, literal, visit);
			(void) memcpy (rest, visit->original + (rest - visit->path), segment_len);
		}
	}

	for (size_t idx = 0; !stop && (idx < node->n_params); idx++) {
		const HttpRouteNode *param = node->params[idx];
		if (!param->validator || param->validator->validate (rest, segment_len)) {
			stop = http_tree_visit_next (param, next, next_len, false, visit);
		}
	}

	if (!stop && node->wildcard) {
		stop = http_tree_visit_next (node->wildcard, NULL, 0, false, visit);
	}

	return stop;

}

bool http_tree_visit_path (
	const HttpTree *tree, const char *original, char *path, const size_t path_len,
	const HttpTreeNodeVisit visit, void *args
) {

	const HttpTreeVisit state = { original, path, path_len, visit, args };

	return tree->root && (path_len > 1) && (*path == HTTP_TREE_PATH_SEPARATOR)
		&& http_tree_visit_node (tree->root, path + 1, path_len - 1, true, &state);

}

#pragma endregion

#pragma region print

// every route is printed as a block with its path, methods,
// modifier and auth, and the closest routes below it with an endpoint as its children,
// the path segments without an endpoint add no level

static size_t http_tree_print_count_children (const HttpRouteNode *node);

// a child without an endpoint is replaced by the closest routes below it that have one
static size_t http_tree_print_count_node (const HttpRouteNode *node) {

	return node->n_endpoints ? 1 : http_tree_print_count_children (node);

}

static size_t http_tree_print_count_children (const HttpRouteNode *node) {

	size_t count = 0;

	for (size_t idx = 0; idx < node->n_statics; idx++) {
		count += http_tree_print_count_node (node->statics[idx]);
	}

	for (size_t idx = 0; idx < node->n_params; idx++) {
		count += http_tree_print_count_node (node->params[idx]);
	}

	if (node->wildcard) count += http_tree_print_count_node (node->wildcard);

	return count;

}

static const HttpEndpoint *http_tree_print_first_endpoint (const HttpRouteNode *node) {

	const HttpEndpoint *first = NULL;
	for (unsigned int method = 0; (method < REQUEST_METHOD_SIZE) && !first; method++) {
		first = node->endpoints[method];
	}

	return first;

}

static void http_tree_print_append (
	char *values, size_t *length, const char *value
) {

	const int written = snprintf (
		values + *length, HTTP_TREE_PRINT_VALUES_SIZE - *length, "%s%s",
		*length ? http_tree_values_separator : http_tree_empty_path, value
	);

	if (written > 0) {
		*length += (size_t) written;
		if (*length >= HTTP_TREE_PRINT_VALUES_SIZE) *length = HTTP_TREE_PRINT_VALUES_SIZE - 1;
	}

}

static void http_tree_print_methods (const HttpRouteNode *node, const char *indent) {

	char methods[HTTP_TREE_PRINT_VALUES_SIZE] = { 0 };
	size_t length = 0;

	for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
		if (node->endpoints[method]) {
			http_tree_print_append (methods, &length, cerver_http_method_to_string (node->endpoints[method]->method));
		}
	}

	cerver_log_msg ("%sMethods: %s", indent, methods);

}

// the auth type or the modifier of the endpoints of a route,
// one value when every method agrees, or "METHOD value" for each one
static void http_tree_print_value (
	const HttpRouteNode *node, const char *indent, const char *name,
	const char *(*value)(const HttpEndpoint *endpoint)
) {

	const char *first = value (http_tree_print_first_endpoint (node));

	bool same = true;
	for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
		if (node->endpoints[method] && strcmp (value (node->endpoints[method]), first)) same = false;
	}

	char values[HTTP_TREE_PRINT_VALUES_SIZE] = { 0 };
	size_t length = 0;

	for (unsigned int method = 0; (method < REQUEST_METHOD_SIZE) && !same; method++) {
		if (!node->endpoints[method]) continue;

		char method_value[HTTP_TREE_PRINT_VALUES_SIZE] = { 0 };
		(void) snprintf (
			method_value, HTTP_TREE_PRINT_VALUES_SIZE, "%s %s",
			cerver_http_method_to_string (node->endpoints[method]->method), value (node->endpoints[method])
		);

		http_tree_print_append (values, &length, method_value);
	}

	cerver_log_msg ("%s%s: %s", indent, name, same ? first : values);

}

static const char *http_tree_print_modifier (const HttpEndpoint *endpoint) {

	return cerver_http_route_modifier_to_string (endpoint->resolved.modifier);

}

static const char *http_tree_print_auth (const HttpEndpoint *endpoint) {

	return cerver_http_route_auth_type_to_string (endpoint->resolved.auth_type);

}

// the listener of each method of a route that has a limited one
static void http_tree_print_listeners (const HttpRouteNode *node, const char *indent) {

	char values[HTTP_TREE_PRINT_VALUES_SIZE] = { 0 };
	size_t length = 0;

	for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
		const HttpEndpoint *endpoint = node->endpoints[method];
		if (!endpoint || !cerver_http_endpoint_is_limited (endpoint)) continue;

		char method_value[HTTP_TREE_PRINT_VALUES_SIZE] = { 0 };
		(void) snprintf (
			method_value, HTTP_TREE_PRINT_VALUES_SIZE, "%s %u",
			cerver_http_method_to_string (endpoint->method), endpoint->resolved.listener
		);

		http_tree_print_append (values, &length, method_value);
	}

	cerver_log_msg ("%sListener: %s", indent, values);

}

static void http_tree_print_node (
	const HttpRouteNode *node, char *indent, const size_t depth
);

// the children of a route are printed two levels deeper, below its "Children" line
static void http_tree_print_children (
	const HttpRouteNode *node, char *indent, const size_t depth
) {

	for (size_t idx = 0; idx < node->n_statics; idx++) {
		http_tree_print_node (node->statics[idx], indent, depth);
	}

	for (size_t idx = 0; idx < node->n_params; idx++) {
		http_tree_print_node (node->params[idx], indent, depth);
	}

	if (node->wildcard) http_tree_print_node (node->wildcard, indent, depth);

}

// the indentation of a level deeper than depth, capped at HTTP_TREE_PRINT_INDENT_SIZE
static size_t http_tree_print_deeper (char *indent, const size_t depth) {

	const size_t indent_len = strlen (http_tree_indent);
	const bool deeper = (depth + indent_len) < HTTP_TREE_PRINT_INDENT_SIZE;
	if (deeper) (void) memcpy (indent + depth, http_tree_indent, indent_len + 1);

	return deeper ? depth + indent_len : depth;

}

static void http_tree_print_route (
	const HttpRouteNode *node, char *indent, const size_t depth
) {

	cerver_log_msg ("%sRoute: %s", indent, http_tree_print_first_endpoint (node)->path->str);

	const size_t values_depth = http_tree_print_deeper (indent, depth);

	http_tree_print_methods (node, indent);
	http_tree_print_value (node, indent, "Modifier", http_tree_print_modifier);
	http_tree_print_value (node, indent, "Auth", http_tree_print_auth);
	if (node->limited) http_tree_print_listeners (node, indent);

	const size_t n_children = http_tree_print_count_children (node);
	if (n_children) {
		cerver_log_msg ("%sChildren (%zu):", indent, n_children);

		http_tree_print_children (node, indent, http_tree_print_deeper (indent, values_depth));
	}

	indent[depth] = '\0';

}

static void http_tree_print_node (
	const HttpRouteNode *node, char *indent, const size_t depth
) {

	if (node->n_endpoints) http_tree_print_route (node, indent, depth);

	else http_tree_print_children (node, indent, depth);

}

// prints the compiled routes tree
void cerver_http_tree_print (const HttpTree *tree) {

	if (tree && tree->root) {
		cerver_log_msg ("HTTP routes (%zu endpoints):", tree->n_endpoints);

		char indent[HTTP_TREE_PRINT_INDENT_SIZE + 1] = { 0 };

		http_tree_print_node (tree->root, indent, 0);
	}

}

// the number of endpoints in the compiled tree
size_t cerver_http_tree_get_n_endpoints (const HttpTree *tree) {

	return tree ? tree->n_endpoints : 0;

}

#pragma endregion

#pragma region json

// the WebSocket settings of an endpoint: its protocols, compression and limits
static void http_tree_web_socket_json (
	CerverJsonWriter *writer, const HttpEndpoint *endpoint
) {

	const CerverHttpWebSocketSettings *settings = &endpoint->resolved.web_socket;

	cerver_json_writer_key (writer, "websocket");
	cerver_json_writer_object_begin (writer);

	cerver_json_writer_key (writer, "protocols");
	cerver_json_writer_array_begin (writer);

	// a protocol is a token, so it is always written
	for (unsigned int i = 0; i < settings->n_protocols; i++) {
		cerver_json_writer_string (writer, settings->protocols[i], strlen (settings->protocols[i]));
	}

	cerver_json_writer_array_end (writer);

	http_json_member_boolean (writer, "compression", settings->compression.enabled);
	http_json_member_boolean (writer, "origin_check", settings->origin_check);
	http_json_member_integer (writer, "max_message", (i64) settings->max_message);
	http_json_member_integer (writer, "ping_interval", (i64) settings->ping_interval);

	cerver_json_writer_object_end (writer);

}

// the priority of the responses of an endpoint, as the value of their header
static void http_tree_priority_json (
	CerverJsonWriter *writer, const HttpEndpoint *endpoint
) {

	char value[HTTP2_PRIORITY_VALUE_SIZE] = { 0 };
	(void) http2_priority_write (&endpoint->resolved.priority, value, HTTP2_PRIORITY_VALUE_SIZE);

	http_json_member_string (writer, "priority", value);

}

static void http_tree_endpoint_json (
	CerverJsonWriter *writer, const HttpEndpoint *endpoint
) {

	cerver_json_writer_object_begin (writer);

	http_json_member_string (writer, "method", cerver_http_method_to_string (endpoint->method));
	http_json_member_string (writer, "path", endpoint->path->str);
	http_json_member_string (writer, "auth", cerver_http_route_auth_type_to_string (endpoint->resolved.auth_type));
	http_json_member_string (writer, "modifier", cerver_http_route_modifier_to_string (endpoint->resolved.modifier));

	http_json_member_boolean (writer, "cors", endpoint->resolved.cors);
	http_json_member_boolean (writer, "etag", endpoint->resolved.etag);
	http_json_member_boolean (writer, "compression", endpoint->resolved.compression);

	if (endpoint->resolved.set & HTTP_ROUTE_SETTING_PRIORITY) http_tree_priority_json (writer, endpoint);

	// only the endpoints that are served in one listener have it
	if (cerver_http_endpoint_is_limited (endpoint)) {
		http_json_member_integer (writer, "listener", (i64) endpoint->resolved.listener);
	}

	if (endpoint->resolved.modifier == HTTP_ROUTE_MODIFIER_WEB_SOCKET) {
		http_tree_web_socket_json (writer, endpoint);
	}

	cerver_json_writer_object_end (writer);

}

static void http_tree_node_json (
	CerverJsonWriter *writer, const HttpRouteNode *node
) {

	for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
		const HttpEndpoint *endpoint = node->endpoints[method];
		if (endpoint) http_tree_endpoint_json (writer, endpoint);
	}

	for (size_t idx = 0; idx < node->n_statics; idx++) {
		http_tree_node_json (writer, node->statics[idx]);
	}

	for (size_t idx = 0; idx < node->n_params; idx++) {
		http_tree_node_json (writer, node->params[idx]);
	}

	if (node->wildcard) http_tree_node_json (writer, node->wildcard);

}

// the compiled endpoints of a tree, in the order of its nodes
static void http_tree_write_json (
	CerverJsonWriter *writer, const void *tree_ptr
) {

	const HttpTree *tree = (const HttpTree *) tree_ptr;

	cerver_json_writer_object_begin (writer);

	http_json_member_integer (writer, "n_endpoints", (i64) tree->n_endpoints);

	cerver_json_writer_key (writer, "endpoints");
	cerver_json_writer_array_begin (writer);
	http_tree_node_json (writer, tree->root);
	cerver_json_writer_array_end (writer);

	cerver_json_writer_object_end (writer);

}

// the compiled endpoints as a json string, NULL if the tree is not compiled
char *http_tree_generate_json (const HttpTree *tree) {

	return (tree && tree->root) ? http_json_generate (http_tree_write_json, tree) : NULL;

}

#pragma endregion
