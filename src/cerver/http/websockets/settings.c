#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/settings.h"

#pragma region strings

const char *cerver_http_web_socket_error_to_string (const CerverHttpWebSocketError error) {

	switch (error) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_ERROR_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_ERROR_MAP(XX)
		#undef XX
	}

	return cerver_http_web_socket_error_to_string (CERVER_HTTP_WEB_SOCKET_ERROR_NONE);

}

const char *cerver_http_web_socket_error_description (const CerverHttpWebSocketError error) {

	switch (error) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_ERROR_##name: return #description;
		CERVER_HTTP_WEB_SOCKET_ERROR_MAP(XX)
		#undef XX
	}

	return cerver_http_web_socket_error_description (CERVER_HTTP_WEB_SOCKET_ERROR_NONE);

}

const char *cerver_http_web_socket_overflow_to_string (const CerverHttpWebSocketOverflow overflow) {

	switch (overflow) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_OVERFLOW_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP(XX)
		#undef XX
	}

	return "Undefined";

}

const char *cerver_http_web_socket_overflow_description (const CerverHttpWebSocketOverflow overflow) {

	switch (overflow) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_OVERFLOW_##name: return #description;
		CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP(XX)
		#undef XX
	}

	return "Undefined";

}

#pragma endregion

#pragma region upgrade

// the headers that cerver writes in a 101, on_upgrade () can not add them again
static bool cerver_http_web_socket_upgrade_header_is_reserved (const char *name) {

	bool reserved = false;

	switch (cerver_http_header_with_string (name)) {
		case HTTP_HEADER_SERVER:
		case HTTP_HEADER_UPGRADE:
		case HTTP_HEADER_CONNECTION:
		case HTTP_HEADER_SEC_WEBSOCKET_ACCEPT:
		case HTTP_HEADER_SEC_WEBSOCKET_PROTOCOL:
		case HTTP_HEADER_SEC_WEBSOCKET_EXTENSIONS:
		case HTTP_HEADER_CONTENT_LENGTH:
		case HTTP_HEADER_TRANSFER_ENCODING:
			reserved = true;
			break;

		default: break;
	}

	return reserved;

}

u8 cerver_http_web_socket_upgrade_add_header (
	CerverHttpWebSocketUpgrade *upgrade, const char *name, const char *value
) {

	u8 retval = 1;

	if (
		upgrade && upgrade->headers && name && value
		&& !cerver_http_web_socket_upgrade_header_is_reserved (name)
	) {
		// the name must be a token and the value can not have the end of a line
		retval = http_headers_add_with_name (
			upgrade->headers, name, strlen (name), value, strlen (value)
		);
	}

	return retval;

}

#pragma endregion

#pragma region main

void cerver_http_web_socket_settings_init (CerverHttpWebSocketSettings *settings) {

	if (settings) {
		(void) memset (settings, 0, sizeof (CerverHttpWebSocketSettings));

		settings->set = 0;

		settings->max_message = CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_MESSAGE;

		settings->queue_size = CERVER_HTTP_WEB_SOCKET_DEFAULT_QUEUE_SIZE;
		settings->overflow = CERVER_HTTP_WEB_SOCKET_OVERFLOW_REJECT;

		settings->protocols = NULL;
		settings->n_protocols = 0;

		cerver_http_web_socket_deflate_options_init (&settings->compression);

		settings->origin_check = false;

		settings->ping_interval = CERVER_HTTP_WEB_SOCKET_DEFAULT_PING_INTERVAL;
		settings->pong_timeout = CERVER_HTTP_WEB_SOCKET_DEFAULT_PONG_TIMEOUT;

		settings->close_timeout = CERVER_HTTP_WEB_SOCKET_DEFAULT_CLOSE_TIMEOUT;

		settings->send_timeout = 0;
	}

}

static void cerver_http_web_socket_settings_protocols_delete (CerverHttpWebSocketSettings *settings) {

	if (settings->protocols) {
		for (unsigned int i = 0; i < settings->n_protocols; i++) {
			free (settings->protocols[i]);
		}

		free (settings->protocols);
	}

	settings->protocols = NULL;
	settings->n_protocols = 0;

}

// a subprotocol is a token (RFC 6455 section 4.1): a name with a separator or with a line end
// would be another element of the list or another line of the handshake
static bool cerver_http_web_socket_settings_protocols_are_valid (
	const char * const *protocols, const unsigned int n_protocols
) {

	bool valid = true;

	for (unsigned int i = 0; valid && (i < n_protocols); i++) {
		valid = protocols[i] && http_header_name_is_valid (protocols[i], strlen (protocols[i]));
	}

	return valid;

}

// copies the whole list or nothing of it
static u8 cerver_http_web_socket_settings_protocols_copy (
	CerverHttpWebSocketSettings *settings,
	const char * const *protocols, const unsigned int n_protocols
) {

	u8 retval = 1;

	settings->protocols = (char **) calloc (n_protocols, sizeof (char *));
	if (settings->protocols) {
		retval = 0;

		for (unsigned int i = 0; !retval && (i < n_protocols); i++) {
			settings->protocols[i] = strdup (protocols[i]);
			if (settings->protocols[i]) settings->n_protocols = i + 1;
			else retval = 1;
		}

		if (retval) cerver_http_web_socket_settings_protocols_delete (settings);
	}

	return retval;

}

void cerver_http_web_socket_settings_end (CerverHttpWebSocketSettings *settings) {

	if (settings && (settings->set & CERVER_HTTP_WEB_SOCKET_SETTING_PROTOCOLS)) {
		cerver_http_web_socket_settings_protocols_delete (settings);
	}

}

void cerver_http_web_socket_settings_inherit (
	CerverHttpWebSocketSettings *resolved, const CerverHttpWebSocketSettings *source
) {

	if (resolved && source) {
		const unsigned int missing = source->set & ~resolved->set;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_HANDLERS) resolved->handlers = source->handlers;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_MAX_MESSAGE) resolved->max_message = source->max_message;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_QUEUE_SIZE) resolved->queue_size = source->queue_size;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_OVERFLOW) resolved->overflow = source->overflow;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_PROTOCOLS) {
			resolved->protocols = source->protocols;
			resolved->n_protocols = source->n_protocols;
		}

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_COMPRESSION) resolved->compression = source->compression;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_ORIGIN) resolved->origin_check = source->origin_check;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_PING) {
			resolved->ping_interval = source->ping_interval;
			resolved->pong_timeout = source->pong_timeout;
		}

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_CLOSE_TIMEOUT) resolved->close_timeout = source->close_timeout;

		if (missing & CERVER_HTTP_WEB_SOCKET_SETTING_SEND_TIMEOUT) resolved->send_timeout = source->send_timeout;

		resolved->set |= missing;
	}

}

#pragma endregion

#pragma region setters

u8 cerver_http_web_socket_settings_set_handlers (
	CerverHttpWebSocketSettings *settings, const CerverHttpWebSocketHandlers *handlers
) {

	u8 retval = 1;

	if (settings && handlers) {
		settings->handlers = *handlers;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_HANDLERS;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_max_message (
	CerverHttpWebSocketSettings *settings, const size_t max_message
) {

	u8 retval = 1;

	if (settings) {
		settings->max_message = max_message ? max_message : CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_MESSAGE;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_MAX_MESSAGE;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_queue_size (
	CerverHttpWebSocketSettings *settings, const size_t queue_size
) {

	u8 retval = 1;

	if (settings && (!queue_size || (queue_size >= CERVER_HTTP_WEB_SOCKET_MIN_QUEUE_SIZE))) {
		settings->queue_size = queue_size ? queue_size : CERVER_HTTP_WEB_SOCKET_DEFAULT_QUEUE_SIZE;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_QUEUE_SIZE;

		retval = 0;
	}

	return retval;

}

static bool cerver_http_web_socket_overflow_is_known (const CerverHttpWebSocketOverflow overflow) {

	bool known = false;

	switch (overflow) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_OVERFLOW_##name: known = true; break;
		CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP(XX)
		#undef XX

		default: break;
	}

	return known;

}

u8 cerver_http_web_socket_settings_set_overflow (
	CerverHttpWebSocketSettings *settings, const CerverHttpWebSocketOverflow overflow
) {

	u8 retval = 1;

	if (settings && cerver_http_web_socket_overflow_is_known (overflow)) {
		settings->overflow = overflow;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_OVERFLOW;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_protocols (
	CerverHttpWebSocketSettings *settings,
	const char * const *protocols, const unsigned int n_protocols
) {

	u8 retval = 1;

	// a list that is rejected does not change the settings
	if (
		settings && (protocols || !n_protocols) && (n_protocols <= CERVER_HTTP_WEB_SOCKET_MAX_PROTOCOLS)
		&& cerver_http_web_socket_settings_protocols_are_valid (protocols, n_protocols)
	) {
		if (settings->set & CERVER_HTTP_WEB_SOCKET_SETTING_PROTOCOLS) {
			cerver_http_web_socket_settings_protocols_delete (settings);
		}

		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_PROTOCOLS;

		retval = n_protocols ? cerver_http_web_socket_settings_protocols_copy (settings, protocols, n_protocols) : 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_compression_options (
	CerverHttpWebSocketSettings *settings, const CerverHttpWebSocketDeflateOptions *options
) {

	u8 retval = 1;

	if (settings && options) {
		settings->compression = *options;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_COMPRESSION;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_compression (
	CerverHttpWebSocketSettings *settings, const bool compression
) {

	CerverHttpWebSocketDeflateOptions options;
	cerver_http_web_socket_deflate_options_init (&options);
	options.enabled = compression;

	return cerver_http_web_socket_settings_set_compression_options (settings, &options);

}

u8 cerver_http_web_socket_settings_set_origin_check (
	CerverHttpWebSocketSettings *settings, const bool origin_check
) {

	u8 retval = 1;

	if (settings) {
		settings->origin_check = origin_check;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_ORIGIN;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_ping_milliseconds (
	CerverHttpWebSocketSettings *settings,
	const unsigned int ping_interval, const unsigned int pong_timeout
) {

	u8 retval = 1;

	if (settings) {
		settings->ping_interval = ping_interval;
		settings->pong_timeout = pong_timeout ? pong_timeout : CERVER_HTTP_WEB_SOCKET_DEFAULT_PONG_TIMEOUT;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_PING;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_close_timeout_milliseconds (
	CerverHttpWebSocketSettings *settings, const unsigned int close_timeout
) {

	u8 retval = 1;

	if (settings) {
		settings->close_timeout = close_timeout ? close_timeout : CERVER_HTTP_WEB_SOCKET_DEFAULT_CLOSE_TIMEOUT;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_CLOSE_TIMEOUT;

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_settings_set_send_timeout_milliseconds (
	CerverHttpWebSocketSettings *settings, const unsigned int send_timeout
) {

	u8 retval = 1;

	if (settings) {
		settings->send_timeout = send_timeout;
		settings->set |= CERVER_HTTP_WEB_SOCKET_SETTING_SEND_TIMEOUT;

		retval = 0;
	}

	return retval;

}

#pragma endregion
