#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/http/core/context.h"
#include "cerver/http/core/limiter.h"
#include "cerver/http/routes/internal.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/security/origin.h"

#include "cerver/jwt/key.h"

// the timeouts, the origins, the JWT and the uploads that a group or an endpoint sets for its requests:
// a group and an endpoint keep them in the same settings, and what nobody set is the one of the cerver

#pragma region lifecycle

static void http_route_jwt_init (HttpRouteJwt *jwt) {

	jwt->set = 0;

	jwt->key = NULL;

	jwt->max_size = 0;
	jwt->require_expiration = false;
	jwt->leeway_seconds = 0;

	jwt->issuer = NULL;
	jwt->subject = NULL;
	jwt->audience = NULL;

}

void http_route_settings_limits_init (HttpRouteSettings *settings) {

	settings->request_timeout = 0;
	settings->send_timeout = 0;

	http2_priority_init (&settings->priority);

	settings->origins = NULL;

	http_route_jwt_init (&settings->jwt);

	settings->uploads_path = NULL;
	settings->uploads_dirname_generator = NULL;
	settings->uploads_filename_generator = NULL;

}

static void http_route_jwt_end (HttpRouteJwt *jwt) {

	cerver_jwt_key_delete (jwt->key);

	str_delete (jwt->issuer);
	str_delete (jwt->subject);
	str_delete (jwt->audience);

	http_route_jwt_init (jwt);

}

void http_route_settings_limits_end (HttpRouteSettings *settings) {

	free (settings->origins);
	settings->origins = NULL;

	http_route_jwt_end (&settings->jwt);

	str_delete (settings->uploads_path);
	settings->uploads_path = NULL;

}

#pragma endregion

#pragma region inherit

// each value of the JWT that resolved does not have is a reference to the one of source
static void http_route_jwt_inherit (HttpRouteJwt *resolved, const HttpRouteJwt *source) {

	const unsigned int missing = source->set & ~resolved->set;

	if (missing & HTTP_ROUTE_JWT_KEY) resolved->key = source->key;

	if (missing & HTTP_ROUTE_JWT_MAX_SIZE) resolved->max_size = source->max_size;

	if (missing & HTTP_ROUTE_JWT_REQUIRE_EXPIRATION) {
		resolved->require_expiration = source->require_expiration;
	}

	if (missing & HTTP_ROUTE_JWT_LEEWAY) resolved->leeway_seconds = source->leeway_seconds;

	if (missing & HTTP_ROUTE_JWT_ISSUER) resolved->issuer = source->issuer;
	if (missing & HTTP_ROUTE_JWT_SUBJECT) resolved->subject = source->subject;
	if (missing & HTTP_ROUTE_JWT_AUDIENCE) resolved->audience = source->audience;

	resolved->set |= missing;

}

void http_route_settings_limits_inherit (
	HttpRouteSettings *resolved, const HttpRouteSettings *source, const unsigned int missing
) {

	if (missing & HTTP_ROUTE_SETTING_REQUEST_TIMEOUT) resolved->request_timeout = source->request_timeout;

	if (missing & HTTP_ROUTE_SETTING_SEND_TIMEOUT) resolved->send_timeout = source->send_timeout;

	if (missing & HTTP_ROUTE_SETTING_PRIORITY) resolved->priority = source->priority;

	if (missing & HTTP_ROUTE_SETTING_ORIGINS) resolved->origins = source->origins;

	http_route_jwt_inherit (&resolved->jwt, &source->jwt);

	if (missing & HTTP_ROUTE_SETTING_UPLOADS_PATH) resolved->uploads_path = source->uploads_path;

	if (missing & HTTP_ROUTE_SETTING_UPLOADS_DIRNAME_GENERATOR) {
		resolved->uploads_dirname_generator = source->uploads_dirname_generator;
	}

	if (missing & HTTP_ROUTE_SETTING_UPLOADS_FILENAME_GENERATOR) {
		resolved->uploads_filename_generator = source->uploads_filename_generator;
	}

}

#pragma endregion

#pragma region set

static void http_route_settings_set_request_timeout (HttpRouteSettings *settings, const unsigned int timeout) {

	settings->request_timeout = timeout;
	settings->set |= HTTP_ROUTE_SETTING_REQUEST_TIMEOUT;

}

static void http_route_settings_set_send_timeout (HttpRouteSettings *settings, const unsigned int timeout) {

	settings->send_timeout = timeout;
	settings->set |= HTTP_ROUTE_SETTING_SEND_TIMEOUT;

}

// an urgency out of its range changes nothing
static void http_route_settings_set_limiter (
	HttpRouteSettings *settings, CerverHttpLimiter *limiter
) {

	settings->limiter = limiter;
	settings->set |= HTTP_ROUTE_SETTING_LIMITER;

}

static void http_route_settings_set_priority (
	HttpRouteSettings *settings, const u8 urgency, const bool incremental
) {

	if (urgency < HTTP2_PRIORITY_URGENCIES) {
		settings->priority.urgency = urgency;
		settings->priority.incremental = incremental;
		settings->set |= HTTP_ROUTE_SETTING_PRIORITY;
	}

}

// the first origin replaces the whitelist of the cerver for these requests
// returns 0 on success, 1 when there is no room or no memory
static u8 http_route_settings_add_origin (HttpRouteSettings *settings, const char *origin) {

	if (!settings->origins) {
		settings->origins = (HttpRouteOrigins *) calloc (1, sizeof (HttpRouteOrigins));
	}

	u8 retval = 1;

	HttpRouteOrigins *origins = settings->origins;
	if (origins && (origins->n_origins < HTTP_ORIGINS_SIZE)) {
		cerver_http_origin_init (&origins->origins[origins->n_origins], origin);
		origins->n_origins += 1;

		settings->set |= HTTP_ROUTE_SETTING_ORIGINS;

		retval = 0;
	}

	return retval;

}

// the key that the settings had is released, they own the new one
static void http_route_settings_set_jwt_key (HttpRouteSettings *settings, CerverJwtKey *key) {

	if (settings->jwt.key != key) cerver_jwt_key_delete (settings->jwt.key);

	settings->jwt.key = key;
	settings->jwt.set |= HTTP_ROUTE_JWT_KEY;

}

static void http_route_settings_set_jwt_max_size (HttpRouteSettings *settings, const size_t max_size) {

	settings->jwt.max_size = max_size;
	settings->jwt.set |= HTTP_ROUTE_JWT_MAX_SIZE;

}

static void http_route_settings_set_jwt_require_expiration (HttpRouteSettings *settings, const bool require) {

	settings->jwt.require_expiration = require;
	settings->jwt.set |= HTTP_ROUTE_JWT_REQUIRE_EXPIRATION;

}

static void http_route_settings_set_jwt_leeway (HttpRouteSettings *settings, const unsigned int leeway) {

	settings->jwt.leeway_seconds = leeway;
	settings->jwt.set |= HTTP_ROUTE_JWT_LEEWAY;

}

// a copy of the value, NULL accepts any; the flag is set either way, so a NULL does not inherit
static void http_route_settings_set_string (
	String **destination, unsigned int *set, const unsigned int flag, const char *value
) {

	str_delete (*destination);
	*destination = value ? str_new (value) : NULL;

	*set |= flag;

}

static void http_route_settings_set_uploads_path (HttpRouteSettings *settings, const char *path) {

	str_delete (settings->uploads_path);
	settings->uploads_path = path ? str_new (path) : NULL;

	settings->set |= HTTP_ROUTE_SETTING_UPLOADS_PATH;

}

static void http_route_settings_set_uploads_dirname_generator (
	HttpRouteSettings *settings, const CerverHttpHandler generator
) {

	settings->uploads_dirname_generator = generator;
	settings->set |= HTTP_ROUTE_SETTING_UPLOADS_DIRNAME_GENERATOR;

}

static void http_route_settings_set_uploads_filename_generator (
	HttpRouteSettings *settings, const CerverHttpHandler generator
) {

	settings->uploads_filename_generator = generator;
	settings->set |= HTTP_ROUTE_SETTING_UPLOADS_FILENAME_GENERATOR;

}

#pragma endregion

#pragma region endpoint

void cerver_http_endpoint_set_request_timeout_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int request_timeout
) {

	if (endpoint) http_route_settings_set_request_timeout (&endpoint->settings, request_timeout);

}

void cerver_http_endpoint_set_send_timeout_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int send_timeout
) {

	if (endpoint) http_route_settings_set_send_timeout (&endpoint->settings, send_timeout);

}

void cerver_http_endpoint_set_priority (
	CerverHttpEndpoint *endpoint, const u8 urgency, const bool incremental
) {

	if (endpoint) http_route_settings_set_priority (&endpoint->settings, urgency, incremental);

}

void cerver_http_endpoint_set_limiter (
	CerverHttpEndpoint *endpoint, CerverHttpLimiter *limiter
) {

	if (endpoint) http_route_settings_set_limiter (&endpoint->settings, limiter);

}

u8 cerver_http_endpoint_add_origin (
	CerverHttpEndpoint *endpoint, const char *origin
) {

	return (endpoint && origin) ? http_route_settings_add_origin (&endpoint->settings, origin) : 1;

}

void cerver_http_endpoint_set_jwt_key (
	CerverHttpEndpoint *endpoint, CerverJwtKey *key
) {

	if (endpoint) http_route_settings_set_jwt_key (&endpoint->settings, key);
	else cerver_jwt_key_delete (key);

}

void cerver_http_endpoint_set_jwt_max_size (
	CerverHttpEndpoint *endpoint, const size_t max_size
) {

	if (endpoint) http_route_settings_set_jwt_max_size (&endpoint->settings, max_size);

}

void cerver_http_endpoint_set_jwt_require_expiration (
	CerverHttpEndpoint *endpoint, const bool require
) {

	if (endpoint) http_route_settings_set_jwt_require_expiration (&endpoint->settings, require);

}

void cerver_http_endpoint_set_jwt_leeway_seconds (
	CerverHttpEndpoint *endpoint, const unsigned int leeway_seconds
) {

	if (endpoint) http_route_settings_set_jwt_leeway (&endpoint->settings, leeway_seconds);

}

void cerver_http_endpoint_set_jwt_issuer (
	CerverHttpEndpoint *endpoint, const char *issuer
) {

	if (endpoint) {
		http_route_settings_set_string (
			&endpoint->settings.jwt.issuer, &endpoint->settings.jwt.set, HTTP_ROUTE_JWT_ISSUER, issuer
		);
	}

}

void cerver_http_endpoint_set_jwt_subject (
	CerverHttpEndpoint *endpoint, const char *subject
) {

	if (endpoint) {
		http_route_settings_set_string (
			&endpoint->settings.jwt.subject, &endpoint->settings.jwt.set, HTTP_ROUTE_JWT_SUBJECT, subject
		);
	}

}

void cerver_http_endpoint_set_jwt_audience (
	CerverHttpEndpoint *endpoint, const char *audience
) {

	if (endpoint) {
		http_route_settings_set_string (
			&endpoint->settings.jwt.audience, &endpoint->settings.jwt.set, HTTP_ROUTE_JWT_AUDIENCE, audience
		);
	}

}

void cerver_http_endpoint_set_uploads_path (
	CerverHttpEndpoint *endpoint, const char *uploads_path
) {

	if (endpoint) http_route_settings_set_uploads_path (&endpoint->settings, uploads_path);

}

void cerver_http_endpoint_set_uploads_dirname_generator (
	CerverHttpEndpoint *endpoint, const CerverHttpHandler dirname_generator
) {

	if (endpoint) http_route_settings_set_uploads_dirname_generator (&endpoint->settings, dirname_generator);

}

void cerver_http_endpoint_set_uploads_filename_generator (
	CerverHttpEndpoint *endpoint, const CerverHttpHandler filename_generator
) {

	if (endpoint) http_route_settings_set_uploads_filename_generator (&endpoint->settings, filename_generator);

}

#pragma endregion

#pragma region group

void cerver_http_group_set_request_timeout_milliseconds (
	CerverHttpGroup *group, const unsigned int request_timeout
) {

	if (group) http_route_settings_set_request_timeout (&group->settings, request_timeout);

}

void cerver_http_group_set_send_timeout_milliseconds (
	CerverHttpGroup *group, const unsigned int send_timeout
) {

	if (group) http_route_settings_set_send_timeout (&group->settings, send_timeout);

}

void cerver_http_group_set_priority (
	CerverHttpGroup *group, const u8 urgency, const bool incremental
) {

	if (group) http_route_settings_set_priority (&group->settings, urgency, incremental);

}

void cerver_http_group_set_limiter (
	CerverHttpGroup *group, CerverHttpLimiter *limiter
) {

	if (group) http_route_settings_set_limiter (&group->settings, limiter);

}

u8 cerver_http_group_add_origin (
	CerverHttpGroup *group, const char *origin
) {

	return (group && origin) ? http_route_settings_add_origin (&group->settings, origin) : 1;

}

void cerver_http_group_set_jwt_key (
	CerverHttpGroup *group, CerverJwtKey *key
) {

	if (group) http_route_settings_set_jwt_key (&group->settings, key);
	else cerver_jwt_key_delete (key);

}

void cerver_http_group_set_jwt_max_size (
	CerverHttpGroup *group, const size_t max_size
) {

	if (group) http_route_settings_set_jwt_max_size (&group->settings, max_size);

}

void cerver_http_group_set_jwt_require_expiration (
	CerverHttpGroup *group, const bool require
) {

	if (group) http_route_settings_set_jwt_require_expiration (&group->settings, require);

}

void cerver_http_group_set_jwt_leeway_seconds (
	CerverHttpGroup *group, const unsigned int leeway_seconds
) {

	if (group) http_route_settings_set_jwt_leeway (&group->settings, leeway_seconds);

}

void cerver_http_group_set_jwt_issuer (
	CerverHttpGroup *group, const char *issuer
) {

	if (group) {
		http_route_settings_set_string (
			&group->settings.jwt.issuer, &group->settings.jwt.set, HTTP_ROUTE_JWT_ISSUER, issuer
		);
	}

}

void cerver_http_group_set_jwt_subject (
	CerverHttpGroup *group, const char *subject
) {

	if (group) {
		http_route_settings_set_string (
			&group->settings.jwt.subject, &group->settings.jwt.set, HTTP_ROUTE_JWT_SUBJECT, subject
		);
	}

}

void cerver_http_group_set_jwt_audience (
	CerverHttpGroup *group, const char *audience
) {

	if (group) {
		http_route_settings_set_string (
			&group->settings.jwt.audience, &group->settings.jwt.set, HTTP_ROUTE_JWT_AUDIENCE, audience
		);
	}

}

void cerver_http_group_set_uploads_path (
	CerverHttpGroup *group, const char *uploads_path
) {

	if (group) http_route_settings_set_uploads_path (&group->settings, uploads_path);

}

void cerver_http_group_set_uploads_dirname_generator (
	CerverHttpGroup *group, const CerverHttpHandler dirname_generator
) {

	if (group) http_route_settings_set_uploads_dirname_generator (&group->settings, dirname_generator);

}

void cerver_http_group_set_uploads_filename_generator (
	CerverHttpGroup *group, const CerverHttpHandler filename_generator
) {

	if (group) http_route_settings_set_uploads_filename_generator (&group->settings, filename_generator);

}

#pragma endregion
