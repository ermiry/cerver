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
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/pool.h"

#include "cerver/version.h"

#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/core/types.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/custom.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/https.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limiters.h"
#include "cerver/http/gateway/internal.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/session.h"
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

#include "cerver/jwt/jwt.h"
#include "cerver/jwt/key.h"

#include "cerver/threads/worker.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the first character of the file of a key that is a JWK (RFC 7517): the start of its object
#define CERVER_HTTP_JWT_JWK_START			'{'

HttpResponse *oki_doki = NULL;
HttpResponse *bad_request_error = NULL;
HttpResponse *bad_user_error = NULL;
HttpResponse *bad_auth_error = NULL;
HttpResponse *not_found_error = NULL;
HttpResponse *server_error = NULL;

HttpResponse *catch_all = NULL;

HttpResponse *payload_too_large_error = NULL;
HttpResponse *unsupported_media_type_error = NULL;
HttpResponse *uri_too_long_error = NULL;
HttpResponse *header_fields_too_large_error = NULL;
HttpResponse *too_many_requests_error = NULL;
HttpResponse *service_unavailable_error = NULL;
HttpResponse *request_timeout_error = NULL;
HttpResponse *method_not_allowed_error = NULL;
HttpResponse *not_implemented_error = NULL;
HttpResponse *http_version_not_supported_error = NULL;

// the rejections of an upgrade to a WebSocket endpoint
HttpResponse *upgrade_required_error = NULL;
HttpResponse *forbidden_error = NULL;
HttpResponse *too_early_error = NULL;
HttpResponse *misdirected_error = NULL;
HttpResponse *web_socket_unavailable_error = NULL;

// the answer of the ready route of a cerver that can not take a request
HttpResponse *not_ready_error = NULL;

static const char *upgrade_required_json = { "{\"error\": \"Upgrade to WebSocket required!\"}" };
static const char *web_socket_unavailable_json = { "{\"error\": \"Too many WebSocket connections!\"}" };
static const char *not_ready_json = { "{\"error\": \"Not ready!\"}" };

static const char *cerver_http_retry_after_header = { "Retry-After" };

// the HTTP cervers of the process that hold a reference to the shared state
static DoubleList *http_cervers = NULL;
static pthread_mutex_t http_cervers_mutex = PTHREAD_MUTEX_INITIALIZER;

#pragma region http

// the files that clients that do not read can keep open: a part of the ones of the process, whose connections need them
static size_t http_cerver_output_max_files (void) {

	struct rlimit limit;

	const bool less = !getrlimit (RLIMIT_NOFILE, &limit) && (limit.rlim_cur != RLIM_INFINITY)
		&& ((limit.rlim_cur / HTTP_CONNECTION_OUTPUT_FILES_PART) < HTTP_CONNECTION_OUTPUT_FILES);

	return less ? (size_t) (limit.rlim_cur / HTTP_CONNECTION_OUTPUT_FILES_PART) : HTTP_CONNECTION_OUTPUT_FILES;

}

HttpCerver *cerver_http_new (void) {

	HttpCerver *http_cerver = (HttpCerver *) malloc (sizeof (HttpCerver));
	if (http_cerver) {
		http_cerver->cerver = NULL;

		http_cerver->static_paths = NULL;

		http_cerver->limiters = NULL;
		http_cerver->limiter = NULL;

		http_cerver->health = NULL;

		http_cerver->metrics = NULL;

		http_cerver->gateways = NULL;

		http_cerver->tree = NULL;

		http_cerver->default_handler = NULL;

		http_cerver->not_found_handler = false;
		http_cerver->not_found = NULL;

		http_cerver->uploads_path_len = 0;
		(void) memset (http_cerver->uploads_path, 0, CERVER_HTTP_UPLOADS_PATH_SIZE);

		http_cerver->uploads_file_mode = CERVER_HTTP_DEFAULT_UPLOADS_FILE_MODE;
		http_cerver->uploads_filename_generator = NULL;

		http_cerver->uploads_dir_mode = CERVER_HTTP_DEFAULT_UPLOADS_DIR_MODE;
		http_cerver->uploads_dirname_generator = NULL;

		http_cerver->uploads_delete_when_done = CERVER_HTTP_DEFAULT_UPLOADS_DELETE;

		http_cerver->uploads_sequence = 0;

		http_cerver->jwt_alg = CERVER_JWT_ALGORITHM_NONE;

		http_cerver->jwt_opt_key_name = NULL;
		http_cerver->jwt_private_key = NULL;

		http_cerver->jwt_opt_pub_key_name = NULL;
		http_cerver->jwt_public_key = NULL;

		http_cerver->jwt_max_size = CERVER_HTTP_DEFAULT_JWT_MAX_SIZE;
		http_cerver->jwt_require_expiration = CERVER_HTTP_DEFAULT_JWT_REQUIRE_EXPIRATION;
		http_cerver->jwt_leeway_seconds = CERVER_HTTP_DEFAULT_JWT_LEEWAY_SECONDS;
		http_cerver->jwt_issuer = NULL;
		http_cerver->jwt_subject = NULL;
		http_cerver->jwt_audience = NULL;

		http_cerver->n_origins = 0;
		for (u8 i = 0; i < HTTP_ORIGINS_SIZE; i++)
			cerver_http_origin_reset (&http_cerver->origins_whitelist[i]);

		http_cerver->custom_data = NULL;
		http_cerver->delete_custom_data = NULL;

		http_headers_init (&http_cerver->response_headers);

		http_cerver->global_reference = false;

		http_cerver->n_incompleted_requests = 0;
		http_cerver->n_unhandled_requests = 0;

		http_cerver->n_catch_all_requests = 0;
		http_cerver->n_failed_auth_requests = 0;

		http_cerver->enable_admin_routes = CERVER_HTTP_DEFAULT_ENABLE_ADMIN;
		http_cerver->admin_routes_ready = false;
		http_cerver->admin_path = NULL;
		http_cerver->enable_admin_info_route = CERVER_HTTP_DEFAULT_ENABLE_ADMIN_INFO;
		http_cerver->enable_admin_head_handlers = CERVER_HTTP_DEFAULT_ENABLE_ADMIN_HEADS;
		http_cerver->enable_admin_options_handlers = CERVER_HTTP_DEFAULT_ENABLE_ADMIN_OPTIONS;

		http_cerver->enable_admin_routes_auth = CERVER_HTTP_DEFAULT_ENABLE_ADMIN_AUTH;
		http_cerver->admin_auth_type = HTTP_ROUTE_AUTH_TYPE_NONE;
		http_cerver->admin_decode_data = NULL;
		http_cerver->admin_delete_decoded_data = NULL;
		http_cerver->admin_auth_handler = NULL;

		http_cerver->admin_routes_custom_data = NULL;
		http_cerver->delete_admin_routes_custom_data = NULL;

		http_cerver->enable_admin_cors_headers = CERVER_HTTP_DEFAULT_ENABLE_ADMIN_CORS;
		cerver_http_origin_reset (&http_cerver->admin_origin);

		http_cerver->admin_file_systems_stats = NULL;
		http_cerver->admin_workers = NULL;
		http_cerver->admin_mutex = NULL;

		http_cerver->mutex = NULL;

		http_cerver->max_body_size = CERVER_HTTP_DEFAULT_MAX_BODY_SIZE;
		http_cerver->max_url_size = CERVER_HTTP_DEFAULT_MAX_URL_SIZE;
		http_cerver->max_header_size = CERVER_HTTP_DEFAULT_MAX_HEADER_SIZE;
		http_cerver->max_response_headers_size = CERVER_HTTP_DEFAULT_MAX_RESPONSE_HEADERS_SIZE;
		http_cerver->max_headers = CERVER_HTTP_DEFAULT_MAX_HEADERS;
		http_cerver->max_multipart_parts = CERVER_HTTP_DEFAULT_MAX_MULTIPART_PARTS;
		http_cerver->max_file_size = CERVER_HTTP_DEFAULT_MAX_FILE_SIZE;
		http_cerver->max_custom_header_size = CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE;

		http_cerver->n_limited_requests = 0;

		http_cerver->headers_timeout = CERVER_HTTP_DEFAULT_HEADERS_TIMEOUT_MILLISECONDS;
		http_cerver->request_timeout = CERVER_HTTP_DEFAULT_REQUEST_TIMEOUT_MILLISECONDS;
		http_cerver->idle_timeout = CERVER_HTTP_DEFAULT_IDLE_TIMEOUT_MILLISECONDS;

		http_cerver->send_timeout = 0;
		http_cerver->send_progress = true;
		http_cerver->send_max = CERVER_HTTP_DEFAULT_SEND_MAX_MILLISECONDS;

		http_cerver->output.max_memory = CERVER_HTTP_DEFAULT_MAX_OUTPUT_MEMORY;
		http_cerver->output.memory = 0;
		http_cerver->output.files = 0;
		http_cerver->output.max_files = http_cerver_output_max_files ();
		http_cerver->output.max_carrier_files = HTTP_CONNECTION_OUTPUT_CARRIER_FILES;

		(void) memset (&http_cerver->pressure, 0, sizeof (HttpPressure));
		http_cerver->pressure.relief = HTTP_PRESSURE_DEFAULT_RELIEF;
		http_cerver->pressure.min_rate = HTTP_PRESSURE_MIN_RATE;

		http_cerver->web_sockets = NULL;

		http_cerver->http2 = NULL;

		http_cerver->http3 = NULL;

		http_cerver->clients_open = false;
		http_cerver->clients_sending = 0;

		http_cerver->n_timeout_requests = 0;

		http_cerver->n_unanswered_requests = 0;

		http_cerver->date_header = CERVER_HTTP_DEFAULT_DATE_HEADER;
		http_cerver->request_id = CERVER_HTTP_DEFAULT_REQUEST_ID;
		http_cerver->trace_context = CERVER_HTTP_DEFAULT_TRACE_CONTEXT;

		http_cerver->compression_min_size = HTTP_COMPRESSION_DEFAULT_MIN_SIZE;
		http_cerver->compression_level = HTTP_COMPRESSION_DEFAULT_LEVEL;
		http_cerver->compression_zstd = false;

		http_cerver->video_chunk_size = CERVER_HTTP_DEFAULT_VIDEO_CHUNK_SIZE;

		http_cerver->trusted_proxies = CERVER_HTTP_DEFAULT_TRUSTED_PROXIES;
		http_cerver->n_trusted_proxies = 0;
		(void) memset (
			http_cerver->trusted_proxies_networks, 0,
			HTTP_TRUSTED_PROXIES_SIZE * sizeof (HttpProxyNetwork)
		);

		(void) memset (
			http_cerver->n_responses_by_status, 0,
			CERVER_HTTP_RESPONSES_STATUS_SIZE * sizeof (size_t)
		);

		http_cerver->half_close_is_gone = CERVER_HTTP_DEFAULT_HALF_CLOSE_IS_GONE;

		http_cerver->parser_lenient = HTTP_PARSER_LENIENT_NONE;

		(void) memset (http_cerver->n_aborted_requests, 0, sizeof (http_cerver->n_aborted_requests));
		(void) memset (http_cerver->n_vanished_requests, 0, sizeof (http_cerver->n_vanished_requests));
		http_cerver->n_failed_responses = 0;

		http_cerver->keep_alive = false;
		http_cerver->keep_alive_configured = false;
		http_cerver->keep_alive_timeout = CERVER_HTTP_DEFAULT_KEEP_ALIVE_TIMEOUT_MILLISECONDS;
		http_cerver->keep_alive_requests = CERVER_HTTP_DEFAULT_KEEP_ALIVE_REQUESTS;

		http_cerver->n_reused_connections = 0;

		(void) memset (http_cerver->pools, 0, sizeof (http_cerver->pools));
		http_cerver->n_pools = 0;
		http_cerver->pools_started = false;
		http_cerver->loop_pool = NULL;
		http_cerver->handlers_pool = NULL;

		http_cerver->health_route = NULL;
		http_cerver->ready_route = NULL;

		http_cerver->https_redirects = NULL;
		http_cerver->hsts = NULL;

		http_cerver->n_health_requests = 0;
		http_cerver->n_ready_requests = 0;
		http_cerver->n_not_ready_requests = 0;

		(void) memset (http_cerver->connection_requests, 0, sizeof (http_cerver->connection_requests));
		http_cerver->n_connection_requests = 0;

		http_cerver->uploads_write_microseconds = 0;
		http_cerver->uploads_write_bytes = 0;
	}

	return http_cerver;

}

// the bucket of a connection by its requests: the first power of two that is not less than them
static unsigned int cerver_http_connection_requests_bucket (const size_t n_requests) {

	unsigned int bucket = 0;
	while (
		(bucket < (CERVER_HTTP_CONNECTION_REQUESTS_BUCKETS - 1))
		&& (((size_t) 1 << bucket) < n_requests)
	) {
		bucket += 1;
	}

	return bucket;

}

void cerver_http_connection_ended (HttpCerver *http_cerver, const size_t n_requests) {

	if (http_cerver && n_requests) {
		CERVER_STATS_ADD (
			http_cerver->connection_requests[cerver_http_connection_requests_bucket (n_requests)], 1
		);

		CERVER_STATS_ADD (http_cerver->n_connection_requests, n_requests);
	}

}

void cerver_http_delete (void *cerver_http_ptr) {

	if (cerver_http_ptr) {
		HttpCerver *http_cerver = (HttpCerver *) cerver_http_ptr;

		http_health_delete (http_cerver->health);

		dlist_delete (http_cerver->static_paths);

		dlist_delete (http_cerver->limiters);

		dlist_delete (http_cerver->metrics);

		dlist_delete (http_cerver->gateways);

		http_tree_delete (http_cerver->tree);

		str_delete (http_cerver->jwt_opt_key_name);
		cerver_jwt_key_delete (http_cerver->jwt_private_key);

		str_delete (http_cerver->jwt_opt_pub_key_name);
		cerver_jwt_key_delete (http_cerver->jwt_public_key);

		str_delete (http_cerver->jwt_issuer);
		str_delete (http_cerver->jwt_subject);
		str_delete (http_cerver->jwt_audience);

		if (http_cerver->custom_data) {
			if (http_cerver->delete_custom_data) {
				http_cerver->delete_custom_data (
					http_cerver->custom_data
				);
			}
		}

		http_headers_reset (&http_cerver->response_headers);

		if (http_cerver->admin_routes_custom_data) {
			if (http_cerver->delete_admin_routes_custom_data) {
				http_cerver->delete_admin_routes_custom_data (
					http_cerver->admin_routes_custom_data
				);
			}
		}

		dlist_delete (http_cerver->admin_file_systems_stats);
		dlist_delete (http_cerver->admin_workers);
		thread_mutex_delete (http_cerver->admin_mutex);

		thread_mutex_delete (http_cerver->mutex);

		cerver_http_web_socket_registry_delete (http_cerver->web_sockets);

		http2_server_delete (http_cerver);

		http3_server_delete (http_cerver);

		cerver_http_pools_delete (http_cerver);

		str_delete (http_cerver->health_route);
		str_delete (http_cerver->ready_route);

		cerver_http_https_redirects_delete (http_cerver);
		str_delete (http_cerver->hsts);

		str_delete (http_cerver->admin_path);

		free (cerver_http_ptr);
	}

}

HttpCerver *cerver_http_get (Cerver *cerver) {

	return cerver ? (HttpCerver *) cerver->cerver_data : NULL;

}

HttpCerver *cerver_http_create (Cerver *cerver) {

	HttpCerver *http_cerver = cerver_http_new ();
	if (http_cerver) {
		http_cerver->cerver = cerver;

		http_cerver->static_paths = dlist_init (
			cerver_http_static_path_delete, cerver_http_static_path_comparator
		);

		http_cerver->limiters = dlist_init (http_limiter_delete, NULL);

		http_cerver->metrics = dlist_init (http_metric_delete, NULL);

		http_cerver->gateways = dlist_init (http_gateway_delete, NULL);

		http_cerver->tree = http_tree_create (http_cerver);

		http_cerver->default_handler = http_receive_handle_default_route;

		http_cerver->not_found = http_receive_handle_not_found_route;

		http_cerver->jwt_alg = CERVER_HTTP_DEFAULT_JWT_ALGORITHM;

		http_cerver->admin_file_systems_stats = dlist_init (
			http_admin_file_system_stats_delete, NULL
		);

		http_cerver->admin_workers = dlist_init (NULL, NULL);

		http_cerver->admin_mutex = thread_mutex_new ();

		http_cerver->mutex = thread_mutex_new ();

		http_cerver->web_sockets = cerver_http_web_socket_registry_create ();

		(void) cerver_http_pools_create (http_cerver);
	}

	return http_cerver;

}

// a JSON response of a rejected upgrade, with the Upgrade header,
// and with one more header when its type is not HTTP_HEADER_UNDEFINED
static HttpResponse *cerver_http_web_socket_response (
	const CerverHttpStatus status, const char *json,
	const CerverHttpHeader type, const char *value
) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		response->status = status;

		const size_t json_len = strlen (json);
		(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_JSON);
		(void) http_response_add_content_length_header (response, json_len);
		(void) http_response_add_header (response, HTTP_HEADER_UPGRADE, CERVER_HTTP_WEB_SOCKET_UPGRADE_TOKEN);
		if (type != HTTP_HEADER_UNDEFINED) (void) http_response_add_header (response, type, value);

		// the json is a static string
		response->data = (char *) json;
		response->data_len = json_len;
		response->data_ref = true;

		(void) http_response_compile (response);
	}

	return response;

}

// the 503 of the ready route, with the Retry-After of the 503 of a request that was rejected
static HttpResponse *cerver_http_not_ready_response (void) {

	HttpResponse *response = (HttpResponse *) http_response_new ();
	if (response) {
		response->status = HTTP_STATUS_SERVICE_UNAVAILABLE;

		const size_t json_len = strlen (not_ready_json);
		(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_JSON);
		(void) http_response_add_content_length_header (response, json_len);
		(void) http_response_header_add_with_name (
			response, cerver_http_retry_after_header, HTTP_RESPONSE_RETRY_AFTER_SECONDS
		);

		// the json is a static string
		response->data = (char *) not_ready_json;
		response->data_len = json_len;
		response->data_ref = true;

		(void) http_response_compile (response);
	}

	return response;

}

static unsigned int cerver_http_init_responses (void) {

	unsigned int retval = 1;

	oki_doki = http_response_create_json_key_value (
		HTTP_STATUS_OK, "oki", "doki"
	);

	bad_request_error = http_response_create_json_key_value (
		HTTP_STATUS_BAD_REQUEST, "error", "Bad request!"
	);

	bad_user_error = http_response_create_json_key_value (
		HTTP_STATUS_BAD_REQUEST, "error", "Bad user!"
	);

	bad_auth_error = http_response_create_json_key_value (
		HTTP_STATUS_UNAUTHORIZED, "error", "Failed to authenticate!"
	);

	not_found_error = http_response_create_json_key_value (
		HTTP_STATUS_NOT_FOUND, "error", "Not found!"
	);

	server_error = http_response_create_json_key_value (
		HTTP_STATUS_INTERNAL_SERVER_ERROR, "error", "Internal error!"
	);

	catch_all = http_response_create_json_key_value (
		HTTP_STATUS_OK, "msg", "HTTP Cerver!"
	);

	payload_too_large_error = http_response_create_json_key_value (
		HTTP_STATUS_PAYLOAD_TOO_LARGE, "error", "Payload too large!"
	);

	unsupported_media_type_error = http_response_create_json_key_value (
		HTTP_STATUS_UNSUPPORTED_MEDIA_TYPE, "error", "Unsupported media type!"
	);

	uri_too_long_error = http_response_create_json_key_value (
		HTTP_STATUS_URI_TOO_LONG, "error", "URI too long!"
	);

	header_fields_too_large_error = http_response_create_json_key_value (
		HTTP_STATUS_REQUEST_HEADER_FIELDS_TOO_LARGE, "error", "Request header fields too large!"
	);

	too_many_requests_error = http_response_create_json_key_value (
		HTTP_STATUS_TOO_MANY_REQUESTS, "error", "Too many requests!"
	);

	service_unavailable_error = http_response_create_json_key_value (
		HTTP_STATUS_SERVICE_UNAVAILABLE, "error", "Service unavailable!"
	);

	request_timeout_error = http_response_create_json_key_value (
		HTTP_STATUS_REQUEST_TIMEOUT, "error", "Request timeout!"
	);

	method_not_allowed_error = http_response_create_json_key_value (
		HTTP_STATUS_METHOD_NOT_ALLOWED, "error", "Method not allowed!"
	);

	not_implemented_error = http_response_create_json_key_value (
		HTTP_STATUS_NOT_IMPLEMENTED, "error", "Not implemented!"
	);

	http_version_not_supported_error = http_response_create_json_key_value (
		HTTP_STATUS_HTTP_VERSION_NOT_SUPPORTED, "error", "HTTP version not supported!"
	);

	upgrade_required_error = cerver_http_web_socket_response (
		HTTP_STATUS_UPGRADE_REQUIRED, upgrade_required_json, HTTP_HEADER_SEC_WEBSOCKET_VERSION, CERVER_HTTP_WEB_SOCKET_VERSION
	);

	forbidden_error = http_response_create_json_key_value (
		HTTP_STATUS_FORBIDDEN, "error", "Forbidden!"
	);

	too_early_error = http_response_create_json_key_value (
		HTTP_STATUS_TOO_EARLY, "error", "Too early!"
	);

	misdirected_error = http_response_create_json_key_value (
		HTTP_STATUS_MISDIRECTED_REQUEST, "error", "Misdirected request!"
	);

	web_socket_unavailable_error = cerver_http_web_socket_response (
		HTTP_STATUS_SERVICE_UNAVAILABLE, web_socket_unavailable_json, HTTP_HEADER_UNDEFINED, NULL
	);

	not_ready_error = cerver_http_not_ready_response ();

	if (
		oki_doki
		&& bad_request_error && bad_user_error
		&& bad_auth_error && not_found_error
		&& server_error
		&& catch_all
		&& payload_too_large_error && unsupported_media_type_error
		&& uri_too_long_error
		&& header_fields_too_large_error
		&& too_many_requests_error && service_unavailable_error
		&& request_timeout_error
		&& method_not_allowed_error && not_implemented_error
		&& http_version_not_supported_error
		&& upgrade_required_error && forbidden_error && web_socket_unavailable_error
		&& too_early_error && misdirected_error
		&& not_ready_error
	) retval = 0;

	return retval;

}

// the file of a key is a JWK when its first character that is not a space starts an object
static bool cerver_http_init_jwt_key_is_jwk (
	const char *material, const size_t material_length
) {

	size_t position = 0;
	while ((position < material_length) && isspace ((unsigned char) material[position])) position += 1;

	return (position < material_length) && (material[position] == CERVER_HTTP_JWT_JWK_START);

}

// the algorithms whose key is a secret: its file is its bytes, as they are
static bool cerver_http_init_jwt_key_is_secret (const CerverJwtAlgorithm algorithm) {

	return (algorithm == CERVER_JWT_ALGORITHM_HS256)
		|| (algorithm == CERVER_JWT_ALGORITHM_HS384)
		|| (algorithm == CERVER_JWT_ALGORITHM_HS512);

}

// the key of the content of a file, by what the file is: a JWK, a secret or a PEM
static CerverJwtKey *cerver_http_init_read_jwt_key (
	const HttpCerver *http_cerver,
	const char *material, const size_t material_length,
	const bool is_private, CerverJwtError *error
) {

	if (cerver_http_init_jwt_key_is_jwk (material, material_length)) {
		return cerver_jwt_key_create_jwk (http_cerver->jwt_alg, material, material_length, error);
	}

	if (cerver_http_init_jwt_key_is_secret (http_cerver->jwt_alg)) {
		return cerver_jwt_key_create_secret (http_cerver->jwt_alg, material, material_length, error);
	}

	return cerver_jwt_key_create_pem (http_cerver->jwt_alg, material, material_length, is_private, error);

}

// the key of the file is created for the algorithm of the cerver,
// it must have the type, the curve and the strength that the algorithm asks,
// and the one that signs the tokens must be able to: a public key is not the private key of a cerver
// returns the key, or NULL and the reason in error
static CerverJwtKey *cerver_http_init_create_jwt_key (
	const HttpCerver *http_cerver,
	const char *material, const size_t material_length,
	const bool is_private, CerverJwtError *error
) {

	CerverJwtKey *key = cerver_http_init_read_jwt_key (
		http_cerver, material, material_length, is_private, error
	);

	if (key && is_private && !cerver_jwt_key_is_private (key)) {
		*error = CERVER_JWT_ERROR_KEY;

		cerver_jwt_key_delete (key);
		key = NULL;
	}

	return key;

}

static const char *cerver_http_init_jwt_key_name (const bool is_private) {

	return is_private ? "private" : "public";

}

// reads the file of a key, its content is cleared after the key is created
// returns the key, or NULL if it can not be used: the cerver does not start
static CerverJwtKey *cerver_http_init_load_jwt_key (
	const HttpCerver *http_cerver,
	const String *filename, const bool is_private
) {

	CerverJwtKey *key = NULL;
	CerverJwtError error = CERVER_JWT_ERROR_ARGUMENTS;

	size_t material_length = 0;
	char *material = file_read (filename->str, &material_length);
	const bool read = (material != NULL);
	if (read) {
		key = cerver_http_init_create_jwt_key (
			http_cerver, material, material_length, is_private, &error
		);

		cerver_crypto_cleanse (material, material_length);
		free (material);
	}

	if (key) {
		cerver_log_success (
			"Loaded cerver's %s http jwt %s key for %s!",
			http_cerver->cerver->info->name,
			cerver_http_init_jwt_key_name (is_private), cerver_jwt_algorithm_to_string (http_cerver->jwt_alg)
		);
	}

	else {
		cerver_log_error (
			"Failed to load cerver's %s http jwt %s key %s for %s: %s",
			http_cerver->cerver->info->name,
			cerver_http_init_jwt_key_name (is_private), filename->str,
			cerver_jwt_algorithm_to_string (http_cerver->jwt_alg),
			read ? cerver_jwt_error_to_string (error) : "The file can not be read"
		);
	}

	return key;

}

// a key that can not be used is an error, so the cerver does not start
static unsigned int cerver_http_init_load_jwt_keys (
	HttpCerver *http_cerver
) {

	unsigned int errors = 0;

	if (http_cerver->jwt_opt_key_name && !http_cerver->jwt_private_key) {
		http_cerver->jwt_private_key = cerver_http_init_load_jwt_key (
			http_cerver, http_cerver->jwt_opt_key_name, true
		);

		if (!http_cerver->jwt_private_key) errors |= 1;
	}

	if (http_cerver->jwt_opt_pub_key_name && !http_cerver->jwt_public_key) {
		http_cerver->jwt_public_key = cerver_http_init_load_jwt_key (
			http_cerver, http_cerver->jwt_opt_pub_key_name, false
		);

		if (!http_cerver->jwt_public_key) errors |= 1;
	}

	return errors;

}

// the common responses are global, so they are reset
// for the next cerver that calls cerver_http_init ()
static void cerver_http_end_responses (void) {

	http_response_delete (oki_doki);
	oki_doki = NULL;
	http_response_delete (bad_request_error);
	bad_request_error = NULL;
	http_response_delete (bad_user_error);
	bad_user_error = NULL;
	http_response_delete (bad_auth_error);
	bad_auth_error = NULL;
	http_response_delete (not_found_error);
	not_found_error = NULL;
	http_response_delete (server_error);
	server_error = NULL;
	http_response_delete (catch_all);
	catch_all = NULL;

	http_response_delete (payload_too_large_error);
	payload_too_large_error = NULL;
	http_response_delete (unsupported_media_type_error);
	unsupported_media_type_error = NULL;
	http_response_delete (uri_too_long_error);
	uri_too_long_error = NULL;
	http_response_delete (too_many_requests_error);
	too_many_requests_error = NULL;
	http_response_delete (service_unavailable_error);
	service_unavailable_error = NULL;
	http_response_delete (header_fields_too_large_error);
	header_fields_too_large_error = NULL;
	http_response_delete (request_timeout_error);
	request_timeout_error = NULL;
	http_response_delete (method_not_allowed_error);
	method_not_allowed_error = NULL;
	http_response_delete (not_implemented_error);
	not_implemented_error = NULL;
	http_response_delete (http_version_not_supported_error);
	http_version_not_supported_error = NULL;

	http_response_delete (upgrade_required_error);
	upgrade_required_error = NULL;
	http_response_delete (forbidden_error);
	forbidden_error = NULL;
	http_response_delete (too_early_error);
	too_early_error = NULL;
	http_response_delete (misdirected_error);
	misdirected_error = NULL;
	http_response_delete (web_socket_unavailable_error);
	web_socket_unavailable_error = NULL;

	http_response_delete (not_ready_error);
	not_ready_error = NULL;

}

// releases the state shared by every HTTP cerver of the process
static void cerver_http_global_end (void) {

	http_responses_end ();

	cerver_http_jwt_end_pool ();

	cerver_http_end_responses ();

	http_multi_parts_end_pool ();

}

// creates the state shared by every HTTP cerver of the process, that belongs to none of them:
// the default headers of a response are the ones of the cerver of its request
// what was created is released if something fails
static unsigned int cerver_http_global_init (void) {

	unsigned int errors = 0;

	// init HTTP jwt pool
	errors |= cerver_http_jwt_init_pool ();

	// init HTTP responses pool
	errors |= http_responses_init ();

	// init common responses
	errors |= cerver_http_init_responses ();

	// init multi-parts pool
	errors |= http_multi_parts_init_pool ();

	if (errors) cerver_http_global_end ();

	return errors;

}

static int http_cervers_compare (const void *one, const void *two) {

	return (one == two) ? 0 : 1;

}

// the shared state lives while the list has a cerver
static void http_cervers_release (void) {

	cerver_http_global_end ();

	dlist_delete (http_cervers);
	http_cervers = NULL;

}

// the first HTTP cerver of the process creates the shared state,
// every cerver takes a reference to it
// returns 0 on success, 1 on error
static unsigned int http_cervers_add (
	HttpCerver *http_cerver
) {

	unsigned int errors = 0;

	(void) pthread_mutex_lock (&http_cervers_mutex);

	if (!http_cervers) http_cervers = dlist_init (NULL, http_cervers_compare);

	if (dlist_is_empty (http_cervers)) errors |= cerver_http_global_init ();

	if (!errors) errors |= (unsigned int) dlist_insert_at_end_unsafe (http_cervers, http_cerver);

	http_cerver->global_reference = !errors;

	(void) pthread_mutex_unlock (&http_cervers_mutex);

	return errors;

}

// the last HTTP cerver of the process releases the shared state
static void http_cervers_remove (
	HttpCerver *http_cerver
) {

	(void) pthread_mutex_lock (&http_cervers_mutex);

	(void) dlist_remove (http_cervers, http_cerver, NULL);

	if (dlist_is_empty (http_cervers)) http_cervers_release ();

	http_cerver->global_reference = false;

	(void) pthread_mutex_unlock (&http_cervers_mutex);

}

// the connections are kept between requests by default only in an event loop, where an idle one
// costs no thread; a cerver that handles each connection with a thread keeps them only when it was asked to
static void cerver_http_init_keep_alive (HttpCerver *http_cerver) {

	const bool events = (http_cerver->cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS);

	if (!http_cerver->keep_alive_configured) http_cerver->keep_alive = events;

	if (http_cerver->keep_alive && !events) {
		cerver_log_warning (
			"Cerver %s keeps its HTTP connections alive without an event loop: "
			"each idle connection uses a thread of its pool",
			http_cerver->cerver->info->name
		);
	}

}

// an event loop answers the health and the ready routes by itself, also when every thread is busy;
// with the other handler types they are answered by the thread that has the connection, that waits for a thread
static void cerver_http_init_health (const HttpCerver *http_cerver) {

	const bool events = (http_cerver->cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS);

	if ((http_cerver->health_route || http_cerver->ready_route) && !events) {
		cerver_log_warning (
			"Cerver %s answers its health and ready routes without an event loop: "
			"they wait for a thread of its pool like any request",
			http_cerver->cerver->info->name
		);
	}

}

static unsigned int cerver_http_init_internal (
	HttpCerver *http_cerver
) {

	unsigned int errors = 0;

	#ifdef HTTP_DEBUG
	cerver_log_msg ("Initializing HTTP cerver...");
	#endif

	cerver_http_init_keep_alive (http_cerver);

	// the thpool of the cerver was started before, the named pools start here
	errors |= cerver_http_pools_start (http_cerver);

	errors |= cerver_http_limiters_init (http_cerver);

	errors |= http_gateways_init (http_cerver);

	cerver_http_init_health (http_cerver);

	errors |= cerver_http_init_https (http_cerver);

	// the jwt pool, the responses and the multi-parts pool
	if (!http_cerver->global_reference) errors |= http_cervers_add (http_cerver);

	// load jwt keys
	errors |= cerver_http_init_load_jwt_keys (http_cerver);

	return errors;

}

// the admin routes are the endpoints of a top level group of their own, so they take no setting of the groups
// of the application (its authentication, its middlewares, its pool) and do not depend on their order
// they are added only once, the routes can be compiled before the cerver starts
void cerver_http_init_admin_routes (
	HttpCerver *http_cerver
) {

	if (http_cerver->enable_admin_routes && !http_cerver->admin_routes_ready) {
		HttpGroup *admin = cerver_http_group_create (
			http_cerver,
			http_cerver->admin_path ? http_cerver->admin_path->str : CERVER_HTTP_DEFAULT_ADMIN_PATH
		);

		(void) cerver_http_admin_group_init (http_cerver, admin);

		http_cerver->admin_routes_ready = true;
	}

}

// builds the routes tree, a registration error stops the cerver
// returns 0 on success, 1 on error
static u8 cerver_http_init_routes (
	HttpCerver *http_cerver
) {

	#ifdef HTTP_DEBUG
	cerver_log_msg ("Loading HTTP routes...");
	#endif

	cerver_http_init_admin_routes (http_cerver);

	const u8 retval = http_tree_compile (http_cerver->tree);

	if (!retval) {
		cerver_http_tree_print (http_cerver->tree);

		#ifdef HTTP_DEBUG
		cerver_log_success ("Done loading HTTP routes!");
		#endif
	}

	return retval;

}

u8 cerver_http_init (HttpCerver *http_cerver) {

	u8 retval = 1;

	if (http_cerver) {
		if (!cerver_http_init_internal (http_cerver)) {
			retval = cerver_http_init_routes (http_cerver);
		}
	}

	return retval;

}

// destroy values allocated in cerver_http_init (),
// the shared state is released by the last HTTP cerver of the process
// a cerver that never started has no reference
void cerver_http_end (HttpCerver *http_cerver) {

	if (http_cerver && http_cerver->global_reference) {
		http_cervers_remove (http_cerver);
	}

}

#pragma endregion
