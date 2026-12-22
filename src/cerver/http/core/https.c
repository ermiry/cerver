#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/listener.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/responses/response.h"

#include "cerver/tls/cerver.h"

#include "cerver/utils/log.h"

// the limits of a name (RFC 1035 section 2.3.4), without its last dot
#define HTTP_HTTPS_HOST_SIZE			254
#define HTTP_HTTPS_LABEL_LENGTH			63

// "https://", the host and ":65535"
#define HTTP_HTTPS_ORIGIN_SIZE			(HTTP_HTTPS_HOST_SIZE + 16)

// what goes between the path and the query of a url
#define HTTP_HTTPS_QUERY				"?"

#define HTTP_HSTS_VALUE_SIZE			64

static const char http_https_root[] = { "/" };

#pragma region hosts

// letters, digits and '-', that is never the first nor the last one
static bool http_https_label_is_valid (const char *label, const size_t length) {

	bool valid = length && (length <= HTTP_HTTPS_LABEL_LENGTH)
		&& (label[0] != '-') && (label[length - 1] != '-');

	for (size_t i = 0; valid && (i < length); i++) {
		valid = isalnum ((unsigned char) label[i]) || (label[i] == '-');
	}

	return valid;

}

// a name or an IPv4, that has the form of one
static bool http_https_name_is_valid (const char *host) {

	bool valid = true;

	const char *label = host;
	while (valid && label) {
		const char *dot = strchr (label, '.');

		valid = http_https_label_is_valid (label, dot ? (size_t) (dot - label) : strlen (label));
		label = dot ? (dot + 1) : NULL;
	}

	return valid;

}

// an IPv6 between brackets, like in a url
static bool http_https_ipv6_is_valid (const char *host, const size_t length) {

	char address[INET6_ADDRSTRLEN] = { 0 };
	struct in6_addr parsed;

	bool valid = (length > 2) && (host[length - 1] == ']') && ((length - 2) < sizeof (address));
	if (valid) {
		(void) memcpy (address, host + 1, length - 2);
		valid = (inet_pton (AF_INET6, address, &parsed) == 1);
	}

	return valid;

}

// what is written in every Location: nothing that changes the authority or the rest of the header can be in it
static bool http_https_host_is_valid (const char *host) {

	const size_t length = strnlen (host, HTTP_HTTPS_HOST_SIZE);

	return length && (length < HTTP_HTTPS_HOST_SIZE)
		&& ((host[0] == '[') ? http_https_ipv6_is_valid (host, length) : http_https_name_is_valid (host));

}

#pragma endregion

#pragma region redirect

static HttpsRedirect *http_https_redirect_get (const HttpCerver *http_cerver, const u32 listener_id) {

	HttpsRedirect *redirect = http_cerver->https_redirects;
	while (redirect && (redirect->listener_id != listener_id)) redirect = redirect->next;

	return redirect;

}

static HttpsRedirect *http_https_redirect_create (HttpCerver *http_cerver, const u32 listener_id) {

	HttpsRedirect *redirect = (HttpsRedirect *) calloc (1, sizeof (HttpsRedirect));
	if (redirect) {
		redirect->listener_id = listener_id;
		redirect->next = http_cerver->https_redirects;

		http_cerver->https_redirects = redirect;
	}

	return redirect;

}

// returns 0 on success, 1 on error
static u8 http_https_redirect_set (
	HttpCerver *http_cerver, const u32 listener_id, const char *host, const u16 port
) {

	u8 retval = 1;

	char origin[HTTP_HTTPS_ORIGIN_SIZE] = { 0 };
	if (!port || (port == HTTP_HTTPS_PORT)) (void) snprintf (origin, sizeof (origin), "https://%s", host);
	else (void) snprintf (origin, sizeof (origin), "https://%s:%u", host, port);

	String *value = str_new (origin);
	if (value) {
		HttpsRedirect *redirect = http_https_redirect_get (http_cerver, listener_id);
		if (!redirect) redirect = http_https_redirect_create (http_cerver, listener_id);

		if (redirect) {
			str_delete (redirect->origin);
			redirect->origin = value;

			retval = 0;
		}

		else {
			str_delete (value);
		}
	}

	return retval;

}

u8 http_cerver_set_https_redirect (
	HttpCerver *http_cerver, const u32 listener_id, const char *host, const u16 port
) {

	u8 retval = 1;

	if (
		http_cerver && host
		&& !cerver_is_running (http_cerver->cerver)
		&& (listener_id < cerver_get_n_listeners (http_cerver->cerver))
	) {
		if (http_https_host_is_valid (host)) {
			retval = http_https_redirect_set (http_cerver, listener_id, host, port);
		}

		else {
			cerver_log_error ("http_cerver_set_https_redirect () - The host is not a name nor an address");
		}
	}

	return retval;

}

void http_cerver_https_redirects_delete (HttpCerver *http_cerver) {

	while (http_cerver->https_redirects) {
		HttpsRedirect *redirect = http_cerver->https_redirects;
		http_cerver->https_redirects = redirect->next;

		str_delete (redirect->origin);
		free (redirect);
	}

}

// a listener with TLS that redirects to https would send its clients in circles
unsigned int http_cerver_init_https (const HttpCerver *http_cerver) {

	unsigned int errors = 0;

	const HttpsRedirect *redirect = http_cerver->https_redirects;
	while (redirect) {
		if (cerver_listener_has_tls (http_cerver->cerver, redirect->listener_id)) {
			cerver_log_error (
				"Cerver %s can not redirect its listener %u to https: it already uses TLS",
				http_cerver->cerver->info->name, redirect->listener_id
			);

			errors = 1;
		}

		redirect = redirect->next;
	}

	return errors;

}

const HttpsRedirect *http_receive_https_redirect (const HttpReceive *http_receive) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	return (http_cerver->https_redirects && http_receive->cr) ?
		http_https_redirect_get (http_cerver, connection_get_listener (http_receive->cr->connection)) : NULL;

}

// the url can have more bytes than the ones of http_response_add_custom_header ()
// returns 0 on success, 1 on error
static u8 http_https_location_add (
	HttpResponse *response, const HttpRequest *request, const HttpsRedirect *redirect
) {

	u8 retval = 1;

	// the target of an OPTIONS can be '*', that is not a path
	const bool has_path = request->url && (request->url->str[0] == http_https_root[0]);
	const char *path = has_path ? request->url->str : http_https_root;
	const char *query = request->query ? request->query->str : "";

	const size_t size = strlen (redirect->origin->str) + strlen (path) + sizeof (HTTP_HTTPS_QUERY) + strlen (query);
	char *location = (char *) malloc (size);
	if (location) {
		(void) snprintf (
			location, size, "%s%s%s%s", redirect->origin->str, path, request->query ? HTTP_HTTPS_QUERY : "", query
		);

		retval = http_response_add_header (response, HTTP_HEADER_LOCATION, location);

		free (location);
	}

	return retval;

}

// the connection is closed: a client that follows the redirect needs another one,
// and the body of the request is not received in clear text
int http_receive_reject_https (HttpReceive *http_receive, const HttpsRedirect *redirect) {

	HttpResponse *response = http_response_create (HTTP_STATUS_PERMANENT_REDIRECT, NULL, 0);
	if (response) {
		if (http_https_location_add (response, http_receive->request, redirect)) {
			http_response_delete (response);
			response = NULL;
		}

		else {
			(void) http_response_add_content_length_header (response, 0);
		}
	}

	(void) http_receive_reject (
		http_receive, response ? response : server_error, HTTP_RECEIVE_STATUS_REJECTED
	);

	http_response_delete (response);

	return 1;

}

#pragma endregion

#pragma region hsts

u8 http_cerver_set_hsts (
	HttpCerver *http_cerver, const u32 max_age, const bool include_subdomains, const bool preload
) {

	u8 retval = 1;

	const bool preload_allowed = include_subdomains && (max_age >= HTTP_HSTS_PRELOAD_MAX_AGE);

	if (http_cerver && !cerver_is_running (http_cerver->cerver) && (!preload || preload_allowed)) {
		char value[HTTP_HSTS_VALUE_SIZE] = { 0 };
		(void) snprintf (
			value, sizeof (value), "max-age=%u%s%s",
			max_age, include_subdomains ? "; includeSubDomains" : "", preload ? "; preload" : ""
		);

		String *hsts = str_new (value);
		if (hsts) {
			str_delete (http_cerver->hsts);
			http_cerver->hsts = hsts;

			retval = 0;
		}
	}

	return retval;

}

#pragma endregion
