#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <strings.h>

#include "cerver/http/gateway/internal.h"
#include "cerver/http/parser/head.h"

// the bytes of the first list: most messages need no other
#define HTTP_GATEWAY_HEADERS_SIZE			2048

#define HTTP_GATEWAY_HEADERS_UNDERSCORE		'_'
#define HTTP_GATEWAY_HEADERS_COMMA			','

#define HTTP_GATEWAY_VERSION_ZERO			'0'

static const char http_gateway_connection[] = { "Connection" };
static const char http_gateway_host[] = { "Host" };
static const char http_gateway_content_length[] = { "Content-Length" };
static const char http_gateway_content_type[] = { "Content-Type" };
static const char http_gateway_transfer_encoding[] = { "Transfer-Encoding" };
static const char http_gateway_upgrade[] = { "Upgrade" };
static const char http_gateway_chunked[] = { "chunked" };
static const char http_gateway_server[] = { "Server" };
static const char http_gateway_via[] = { "Via" };
static const char http_gateway_forwarded_for[] = { "X-Forwarded-For" };
static const char http_gateway_forwarded_proto[] = { "X-Forwarded-Proto" };
static const char http_gateway_forwarded_host[] = { "X-Forwarded-Host" };
static const char http_gateway_real_ip[] = { "X-Real-IP" };

static const char http_gateway_separator[] = { ", " };

static const char http_gateway_scheme[] = { "http" };
static const char http_gateway_secure_scheme[] = { "https" };

// the headers of one connection (RFC 9110 section 7.6.1); the 100 Continue is answered by cerver
static const char *http_gateway_hop_names[] = {
	http_gateway_connection, "Keep-Alive", "TE", "Trailer", http_gateway_transfer_encoding, http_gateway_upgrade,
	"Expect", NULL
};
static const char *http_gateway_hop_prefixes[] = { "Proxy-", NULL };

// what a request says of its client
static const char *http_gateway_client_names[] = { "Forwarded", http_gateway_real_ip, NULL };
static const char *http_gateway_client_prefixes[] = { "X-Forwarded-", NULL };

// a Connection that names one of these takes away what its server needs to read or to authorize the message
static const char *http_gateway_kept_names[] = {
	http_gateway_host, http_gateway_content_length, http_gateway_content_type, "Authorization", "Cookie", "Set-Cookie",
	http_gateway_via, "Forwarded", http_gateway_real_ip, NULL
};

#pragma region names

static CerverHttpView http_gateway_view (const CerverHttpHead *head, const CerverHttpSpan span) {

	const CerverHttpView view = { cerver_http_head_at (head, span), span.length };

	return view;

}

static bool http_gateway_name_is (const CerverHttpView name, const char *other) {

	return (strlen (other) == name.length) && !strncasecmp (name.data, other, name.length);

}

static bool http_gateway_name_is_in (const CerverHttpView name, const char **names, const char **prefixes) {

	bool found = false;

	for (size_t idx = 0; !found && names[idx]; idx++) found = http_gateway_name_is (name, names[idx]);

	for (size_t idx = 0; !found && prefixes[idx]; idx++) {
		const size_t length = strlen (prefixes[idx]);

		found = (name.length >= length) && !strncasecmp (name.data, prefixes[idx], length);
	}

	return found;

}

static bool http_gateway_name_is_hop (const CerverHttpView name) {

	return http_gateway_name_is_in (name, http_gateway_hop_names, http_gateway_hop_prefixes);

}

static bool http_gateway_name_is_of_client (const CerverHttpView name) {

	return http_gateway_name_is_in (name, http_gateway_client_names, http_gateway_client_prefixes);

}

static bool http_gateway_name_is_kept (const CerverHttpView name) {

	return http_gateway_name_is_in (name, http_gateway_kept_names, http_gateway_client_prefixes);

}

static bool http_gateway_byte_is_space (const char byte) {

	return (byte == ' ') || (byte == '\t');

}

// the next element of a list, without the spaces around it: it can be empty
// returns false after the last one
static bool http_gateway_list_next (const CerverHttpView list, size_t *position, CerverHttpView *element) {

	const bool found = *position < list.length;

	if (found) {
		const char *start = list.data + *position;
		const char *end = (const char *) memchr (start, HTTP_GATEWAY_HEADERS_COMMA, list.length - *position);
		if (!end) end = list.data + list.length;

		*position = (size_t) (end - list.data) + 1;

		while ((start < end) && http_gateway_byte_is_space (*start)) start += 1;
		while ((end > start) && http_gateway_byte_is_space (*(end - 1))) end -= 1;

		element->data = start;
		element->length = (size_t) (end - start);
	}

	return found;

}

// whether a Connection of the message names a header
static bool http_gateway_head_names (const CerverHttpHead *head, const CerverHttpView name) {

	bool named = false;

	for (unsigned int idx = 0; !named && (idx < head->fields_count); idx++) {
		if (http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), http_gateway_connection)) {
			const CerverHttpView list = http_gateway_view (head, head->fields[idx].value);

			CerverHttpView element = { NULL, 0 };
			size_t position = 0;
			while (!named && http_gateway_list_next (list, &position, &element)) {
				named = (element.length == name.length) && !strncasecmp (element.data, name.data, name.length);
			}
		}
	}

	return named;

}

static unsigned int http_gateway_head_count (const CerverHttpHead *head, const char *name) {

	unsigned int count = 0;

	for (unsigned int idx = 0; idx < head->fields_count; idx++) {
		if (http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), name)) count += 1;
	}

	return count;

}

// the first value of a header, without data when the head does not have it
static CerverHttpView http_gateway_head_value (const CerverHttpHead *head, const char *name) {

	CerverHttpView value = { NULL, 0 };

	for (unsigned int idx = 0; !value.data && (idx < head->fields_count); idx++) {
		if (http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), name)) {
			value = http_gateway_view (head, head->fields[idx].value);
		}
	}

	return value;

}

// HTTP/1.0 does not have it: what is before the gateway can see another end in the message (RFC 9112 section 6.1)
static bool http_gateway_head_has_old_encoding (const CerverHttpHead *head) {

	return (head->major == 1) && !head->minor && http_gateway_head_count (head, http_gateway_transfer_encoding);

}

// only the chunks are undone here: the bytes of another encoding would arrive without its name
static bool http_gateway_head_has_other_encoding (const CerverHttpHead *head) {

	bool other = false;

	for (unsigned int idx = 0; !other && (idx < head->fields_count); idx++) {
		other = http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), http_gateway_transfer_encoding)
			&& !http_gateway_name_is (http_gateway_view (head, head->fields[idx].value), http_gateway_chunked);
	}

	return other;

}

// a Connection that names a header that must arrive, or a header that has only one value and came twice
static bool http_gateway_head_is_ambiguous (const CerverHttpHead *head) {

	bool ambiguous = http_gateway_head_has_old_encoding (head)
		|| (http_gateway_head_count (head, http_gateway_host) > 1)
		|| (http_gateway_head_count (head, http_gateway_content_type) > 1);

	for (unsigned int idx = 0; !ambiguous && (idx < head->fields_count); idx++) {
		if (http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), http_gateway_connection)) {
			const CerverHttpView list = http_gateway_view (head, head->fields[idx].value);

			CerverHttpView element = { NULL, 0 };
			size_t position = 0;
			while (!ambiguous && http_gateway_list_next (list, &position, &element)) {
				ambiguous = http_gateway_name_is_kept (element);
			}
		}
	}

	return ambiguous;

}

#pragma endregion

#pragma region list

// room for more bytes; the memory can move, so the list keeps positions and not addresses until it is complete
static bool http_gateway_headers_reserve (HttpGatewayHeaders *headers, const size_t length) {

	bool reserved = true;

	if ((headers->length + length) > headers->size) {
		size_t size = headers->size ? headers->size : HTTP_GATEWAY_HEADERS_SIZE;
		while (size < (headers->length + length)) size *= 2;

		char *data = (char *) realloc (headers->data, size);
		if (data) {
			headers->data = data;
			headers->size = size;
		}

		reserved = (data != NULL);
	}

	return reserved;

}

static bool http_gateway_headers_append (HttpGatewayHeaders *headers, const char *bytes, const size_t length) {

	const bool appended = http_gateway_headers_reserve (headers, length);

	if (appended && length) {
		(void) memcpy (headers->data + headers->length, bytes, length);
		headers->length += length;
	}

	return appended;

}

static bool http_gateway_headers_finish (HttpGatewayHeaders *headers) {

	return http_gateway_headers_append (headers, "", 1);

}

static bool http_gateway_headers_start (HttpGatewayHeaders *headers, const char *name) {

	headers->count += 1;

	return http_gateway_headers_append (headers, name, strlen (name) + 1);

}

static bool http_gateway_headers_add (
	HttpGatewayHeaders *headers, const CerverHttpView name, const CerverHttpView value
) {

	headers->count += 1;

	return http_gateway_headers_append (headers, name.data, name.length) && http_gateway_headers_finish (headers)
		&& http_gateway_headers_append (headers, value.data, value.length) && http_gateway_headers_finish (headers);

}

static bool http_gateway_headers_add_string (HttpGatewayHeaders *headers, const char *name, const char *value) {

	return http_gateway_headers_start (headers, name)
		&& http_gateway_headers_append (headers, value, strlen (value) + 1);

}

// every value that the message has of a header, and one more at the end
static bool http_gateway_headers_join (
	HttpGatewayHeaders *headers, const CerverHttpHead *head, const char *name, const char *last, const size_t last_length
) {

	bool added = http_gateway_headers_start (headers, name);

	for (unsigned int idx = 0; added && head && (idx < head->fields_count); idx++) {
		if (http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), name)) {
			const CerverHttpView value = http_gateway_view (head, head->fields[idx].value);

			if (value.length) {
				added = http_gateway_headers_append (headers, value.data, value.length)
					&& http_gateway_headers_append (headers, http_gateway_separator, sizeof (http_gateway_separator) - 1);
			}
		}
	}

	return added && http_gateway_headers_append (headers, last, last_length) && http_gateway_headers_finish (headers);

}

// the protocol that the message arrived with and the name of the gateway, after the ones that it already has
static bool http_gateway_headers_add_via (HttpGatewayHeaders *headers, const CerverHttpHead *head, const char *name) {

	char via[HTTP_GATEWAY_NAME_SIZE * 2] = { 0 };
	size_t length = 0;

	via[length++] = (char) (HTTP_GATEWAY_VERSION_ZERO + (head->major % 10));
	via[length++] = '.';
	via[length++] = (char) (HTTP_GATEWAY_VERSION_ZERO + (head->minor % 10));
	via[length++] = ' ';

	const size_t name_length = strnlen (name, HTTP_GATEWAY_NAME_SIZE);
	(void) memcpy (via + length, name, name_length);

	return http_gateway_headers_join (headers, head, http_gateway_via, via, length + name_length);

}

bool http_gateway_headers_next (
	const HttpGatewayHeaders *headers, size_t *position, const char **name, const char **value
) {

	const bool found = *position < headers->length;

	if (found) {
		*name = headers->data + *position;
		*position += strlen (*name) + 1;

		*value = headers->data + *position;
		*position += strlen (*value) + 1;
	}

	return found;

}

void http_gateway_headers_end (HttpGatewayHeaders *headers) {

	free (headers->data);

	(void) memset (headers, 0, sizeof (HttpGatewayHeaders));

}

#pragma endregion

#pragma region request

CerverHttpView http_gateway_headers_host (const CerverHttpHead *head) {

	return http_gateway_head_value (head, http_gateway_host);

}

// the name of a gateway is random: a Via that has it is of a request that comes back
static bool http_gateway_head_has_name (const CerverHttpHead *head, const char *name) {

	bool found = false;

	for (unsigned int idx = 0; !found && (idx < head->fields_count); idx++) {
		if (http_gateway_name_is (http_gateway_view (head, head->fields[idx].name), http_gateway_via)) {
			const CerverHttpView value = http_gateway_view (head, head->fields[idx].value);

			found = memmem (value.data, value.length, name, strlen (name)) != NULL;
		}
	}

	return found;

}

static bool http_gateway_request_passes (const CerverHttpHead *head, const CerverHttpView name) {

	return !http_gateway_name_is_hop (name) && !http_gateway_name_is_of_client (name)
		&& !http_gateway_name_is (name, http_gateway_host) && !http_gateway_name_is (name, http_gateway_content_length)
		&& !http_gateway_name_is (name, http_gateway_content_type) && !http_gateway_name_is (name, http_gateway_via)
		&& !memchr (name.data, HTTP_GATEWAY_HEADERS_UNDERSCORE, name.length)
		&& !http_gateway_head_names (head, name);

}

// what a trusted proxy said of its client, only when it said one thing; what the gateway knows otherwise
static bool http_gateway_headers_add_said (
	HttpGatewayHeaders *headers, const CerverHttpHead *head, const HttpGatewayPeer *peer,
	const char *name, const CerverHttpView known
) {

	const CerverHttpView header = { name, strlen (name) };

	const CerverHttpView said = http_gateway_head_value (head, name);
	const bool keeps = peer->trusted && said.length && (http_gateway_head_count (head, name) == 1);

	const CerverHttpView value = keeps ? said : known;

	return !value.length || http_gateway_headers_add (headers, header, value);

}

// what the server knows of the client: only a trusted proxy adds to it
static bool http_gateway_headers_add_client (
	HttpGatewayHeaders *headers, const CerverHttpHead *head, const HttpGatewayPeer *peer
) {

	const char *scheme = peer->secure ? http_gateway_secure_scheme : http_gateway_scheme;
	const CerverHttpView proto = { scheme, strlen (scheme) };

	return http_gateway_headers_join (
			headers, peer->trusted ? head : NULL, http_gateway_forwarded_for, peer->peer_ip, strlen (peer->peer_ip)
		)
		&& http_gateway_headers_add_said (headers, head, peer, http_gateway_forwarded_proto, proto)
		&& http_gateway_headers_add_said (headers, head, peer, http_gateway_forwarded_host, http_gateway_headers_host (head))
		&& http_gateway_headers_add_string (headers, http_gateway_real_ip, peer->client_ip)
		&& http_gateway_headers_add_via (headers, head, peer->name);

}

static bool http_gateway_headers_set_request (
	HttpGatewayHeaders *headers, const CerverHttpHead *head, const HttpGatewayPeer *peer
) {

	bool added = true;

	for (unsigned int idx = 0; added && (idx < head->fields_count); idx++) {
		const CerverHttpView name = http_gateway_view (head, head->fields[idx].name);

		if (http_gateway_request_passes (head, name)) {
			added = http_gateway_headers_add (headers, name, http_gateway_view (head, head->fields[idx].value));
		}
	}

	added = added && http_gateway_headers_add_client (headers, head, peer);

	// after the list, that ends before it: its address is of the memory that does not move anymore
	const CerverHttpView type = http_gateway_head_value (head, http_gateway_content_type);
	if (added && type.length) {
		const size_t length = headers->length;

		added = http_gateway_headers_append (headers, type.data, type.length) && http_gateway_headers_finish (headers);

		headers->length = length;
		if (added) headers->content_type = headers->data + length;
	}

	return added;

}

HttpGatewayHeadersResult http_gateway_headers_request (
	const CerverHttpHead *head, const HttpGatewayPeer *peer, HttpGatewayHeaders *headers
) {

	HttpGatewayHeadersResult result = HTTP_GATEWAY_HEADERS_RESULT_DONE;

	(void) memset (headers, 0, sizeof (HttpGatewayHeaders));

	if (http_gateway_head_is_ambiguous (head)) result = HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS;

	else if (http_gateway_head_has_other_encoding (head)) result = HTTP_GATEWAY_HEADERS_RESULT_ENCODING;

	else if (http_gateway_head_count (head, http_gateway_upgrade)) result = HTTP_GATEWAY_HEADERS_RESULT_UPGRADE;

	else if (http_gateway_head_has_name (head, peer->name)) result = HTTP_GATEWAY_HEADERS_RESULT_LOOP;

	else if (!http_gateway_headers_set_request (headers, head, peer)) result = HTTP_GATEWAY_HEADERS_RESULT_MEMORY;

	return result;

}

#pragma endregion

#pragma region response

// the cerver writes its own Server in every response
static bool http_gateway_response_passes (const CerverHttpHead *head, const CerverHttpView name) {

	return !http_gateway_name_is_hop (name)
		&& !http_gateway_name_is (name, http_gateway_content_length) && !http_gateway_name_is (name, http_gateway_via)
		&& !http_gateway_name_is (name, http_gateway_server) && !http_gateway_head_names (head, name);

}

HttpGatewayHeadersResult http_gateway_headers_response (
	const CerverHttpHead *head, const char *name, HttpGatewayHeaders *headers
) {

	HttpGatewayHeadersResult result = HTTP_GATEWAY_HEADERS_RESULT_DONE;

	(void) memset (headers, 0, sizeof (HttpGatewayHeaders));

	if (http_gateway_head_is_ambiguous (head)) {
		result = HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS;
	}

	else if (http_gateway_head_has_other_encoding (head)) result = HTTP_GATEWAY_HEADERS_RESULT_ENCODING;

	else {
		bool added = true;

		for (unsigned int idx = 0; added && (idx < head->fields_count); idx++) {
			const CerverHttpView field = http_gateway_view (head, head->fields[idx].name);

			if (http_gateway_response_passes (head, field)) {
				added = http_gateway_headers_add (headers, field, http_gateway_view (head, head->fields[idx].value));
			}
		}

		if (!added || !http_gateway_headers_add_via (headers, head, name)) result = HTTP_GATEWAY_HEADERS_RESULT_MEMORY;
	}

	return result;

}

#pragma endregion
