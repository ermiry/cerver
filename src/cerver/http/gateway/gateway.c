#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/core/cerver.h"

#include "cerver/crypto/hash.h"
#include "cerver/crypto/random.h"

#include "cerver/events/internal.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/core/types.h"
#include "cerver/http/gateway/gateway.h"
#include "cerver/http/gateway/internal.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"

#include "cerver/utils/log.h"

#define HTTP_GATEWAY_WILDCARD				"*path"

#define HTTP_GATEWAY_NAME_PREFIX			"cerver-"
#define HTTP_GATEWAY_NAME_BYTES				8

#define HTTP_GATEWAY_URL_SECURE				"https://"
// what a url of a server can not have after its scheme: it is only a host and a port
#define HTTP_GATEWAY_URL_REFUSED			"/?#@\\"

static const CerverHttpMethod http_gateway_methods[] = {
	#define XX(num, name, string) REQUEST_METHOD_##name,
	REQUEST_METHOD_MAP (XX)
	#undef XX
};

#define HTTP_GATEWAY_N_METHODS				(sizeof (http_gateway_methods) / sizeof (http_gateway_methods[0]))

#pragma region main

void http_gateway_delete (void *gateway_ptr) {

	if (gateway_ptr) {
		CerverHttpGateway *gateway = (CerverHttpGateway *) gateway_ptr;

		for (unsigned int idx = 0; idx < gateway->n_servers; idx++) {
			cerver_http_client_delete (gateway->targets[idx].client);
			free (gateway->targets[idx].url);
		}

		free (gateway);
	}

}

// a tunnel and the echo of a request with its credentials are not for the servers behind a gateway
static bool http_gateway_method_passes (const CerverHttpMethod method) {

	return (method != REQUEST_METHOD_CONNECT) && (method != REQUEST_METHOD_TRACE);

}

// the settings that a group can not change: its requests are of their event loop, and their bodies are never whole
static bool http_gateway_endpoint_set (CerverHttpGateway *gateway, CerverHttpEndpoint *endpoint) {

	if (endpoint) {
		endpoint->gateway = gateway;

		cerver_http_endpoint_set_pool (endpoint, HTTP_POOL_LOOP_NAME);
		cerver_http_endpoint_set_body_streaming (endpoint, true);
	}

	return endpoint != NULL;

}

static bool http_gateway_routes_add (CerverHttpGateway *gateway) {

	bool added = true;

	for (size_t idx = 0; added && (idx < HTTP_GATEWAY_N_METHODS); idx++) {
		const CerverHttpMethod method = http_gateway_methods[idx];

		if (http_gateway_method_passes (method)) {
			added = http_gateway_endpoint_set (
					gateway, cerver_http_group_root_add (gateway->group, method, http_gateway_handler)
				)
				&& http_gateway_endpoint_set (
					gateway, cerver_http_group_route_add (gateway->group, method, HTTP_GATEWAY_WILDCARD, http_gateway_handler)
				);
		}
	}

	return added;

}

static bool http_gateway_name_set (CerverHttpGateway *gateway) {

	u8 bytes[HTTP_GATEWAY_NAME_BYTES] = { 0 };

	const bool random = cerver_crypto_random_bytes (bytes, sizeof (bytes))
		&& cerver_crypto_random_bytes (&gateway->random, sizeof (gateway->random));

	if (random) {
		(void) memcpy (gateway->name, HTTP_GATEWAY_NAME_PREFIX, sizeof (HTTP_GATEWAY_NAME_PREFIX));
		(void) cerver_crypto_hex (gateway->name + sizeof (HTTP_GATEWAY_NAME_PREFIX) - 1, bytes, sizeof (bytes));
	}

	return random;

}

CerverHttpGateway *cerver_http_gateway_create (CerverHttp *http_cerver, const char *prefix) {

	CerverHttpGateway *gateway = (http_cerver && prefix) ?
		(CerverHttpGateway *) calloc (1, sizeof (CerverHttpGateway)) : NULL;

	if (gateway) {
		gateway->http_cerver = http_cerver;

		gateway->connect_timeout = CERVER_HTTP_GATEWAY_DEFAULT_CONNECT_TIMEOUT;
		gateway->idle_timeout = CERVER_HTTP_GATEWAY_DEFAULT_IDLE_TIMEOUT;
		gateway->max_connections = CERVER_HTTP_GATEWAY_DEFAULT_MAX_CONNECTIONS;
		gateway->http2 = CERVER_HTTP_CLIENT_HTTP2_NEGOTIATE;

		// from here its cerver releases it: its routes are never without their gateway
		const bool owned = http_gateway_name_set (gateway)
			&& !dlist_insert_at_end_unsafe (http_cerver->gateways, gateway);

		if (!owned) {
			http_gateway_delete (gateway);
			gateway = NULL;
		}

		else {
			gateway->group = cerver_http_group_create (http_cerver, prefix);

			// what failed is in the tree, and the cerver does not start
			if (!gateway->group || !http_gateway_routes_add (gateway)) gateway = NULL;
		}
	}

	return gateway;

}

// the loops take their part of a limit, and 0 would be no limit for each one
static unsigned int http_gateway_loop_part (const unsigned int limit, const unsigned int n_loops) {

	const unsigned int part = limit / n_loops;

	return part ? part : 1;

}

static bool http_gateway_target_is_secure (const HttpGatewayTarget *target) {

	return !strncasecmp (target->url, HTTP_GATEWAY_URL_SECURE, strlen (HTTP_GATEWAY_URL_SECURE));

}

// returns the clients whose TLS could not be made
static unsigned int http_gateway_clients_set (const CerverHttpGateway *gateway) {

	unsigned int errors = 0;

	const unsigned int n_loops = event_loop_group_count (gateway->http_cerver->cerver);
	const unsigned int max_connections = http_gateway_loop_part (gateway->max_connections, n_loops);

	for (unsigned int idx = 0; idx < gateway->n_servers; idx++) {
		CerverHttpClient *client = gateway->targets[idx].client;

		cerver_http_client_set_connect_timeout (client, gateway->connect_timeout);
		cerver_http_client_set_request_timeout (client, gateway->idle_timeout);
		cerver_http_client_set_http2 (client, gateway->http2);

		// every connection is kept: a burst that closed some would open them again for the next one
		cerver_http_client_set_max_connections (client, max_connections);
		cerver_http_client_set_max_idle_connections (client, max_connections);
		cerver_http_client_set_max_waiting (client, http_gateway_loop_part (CERVER_HTTP_GATEWAY_MAX_WAITING, n_loops));

		// the protocols were just chosen: the first request would make its context in an event loop
		if (http_gateway_target_is_secure (&gateway->targets[idx]) && !http_client_tls_context (client)) {
			cerver_log_error ("Failed to create the TLS of the server %s of a gateway", gateway->targets[idx].url);
			errors += 1;
		}
	}

	return errors;

}

unsigned int http_gateways_init (HttpCerver *http_cerver) {

	unsigned int errors = 0;

	for (ListElement *element = dlist_start (http_cerver->gateways); element; element = element->next) {
		const CerverHttpGateway *gateway = (const CerverHttpGateway *) element->data;

		if (http_cerver->cerver->handler_type != CERVER_HANDLER_TYPE_EVENTS) {
			cerver_log_error ("A gateway of cerver %s needs its event loops", http_cerver->cerver->info->name);
			errors |= 1;
		}

		else if (!gateway->n_servers) {
			cerver_log_error ("A gateway of cerver %s has no servers", http_cerver->cerver->info->name);
			errors |= 1;
		}

		else if (http_gateway_clients_set (gateway)) errors |= 1;
	}

	return errors;

}

#pragma endregion

#pragma region servers

// the client takes the url with the path of each request, and checks its host and its port
static bool http_gateway_url_is_valid (CerverHttpClient *client, const char *url) {

	const char *host = strstr (url, "://");

	bool valid = host && !strpbrk (host + 3, HTTP_GATEWAY_URL_REFUSED);

	if (valid) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);

		valid = (request != NULL);

		cerver_http_client_request_delete (request);
	}

	return valid;

}

static u8 http_gateway_target_add (CerverHttpGateway *gateway, const char *url, const unsigned int weight) {

	u8 retval = 1;

	HttpGatewayTarget target = { strdup (url), strlen (url), cerver_http_client_create (gateway->http_cerver) };

	if (target.url && target.client && http_gateway_url_is_valid (target.client, url)) {
		gateway->targets[gateway->n_servers] = target;
		gateway->servers[gateway->n_servers].weight = weight;
		gateway->n_servers += 1;

		retval = 0;
	}

	else {
		cerver_log_error ("cerver_http_gateway_add_server () - \"%s\" could not be added", url);

		cerver_http_client_delete (target.client);
		free (target.url);
	}

	return retval;

}

u8 cerver_http_gateway_add_server (
	CerverHttpGateway *gateway, const char *url, const unsigned int weight
) {

	u8 retval = 1;

	if (gateway && url) {
		if (!weight || (weight > CERVER_HTTP_GATEWAY_MAX_WEIGHT)) {
			cerver_log_error ("cerver_http_gateway_add_server () - %u is not a valid weight", weight);
		}

		else if (gateway->n_servers == CERVER_HTTP_GATEWAY_MAX_SERVERS) {
			cerver_log_error ("cerver_http_gateway_add_server () - the gateway has no place for \"%s\"", url);
		}

		else if (cerver_is_running (gateway->http_cerver->cerver)) {
			cerver_log_error ("cerver_http_gateway_add_server () - the cerver of \"%s\" already started", url);
		}

		else {
			retval = http_gateway_target_add (gateway, url, weight);
		}
	}

	return retval;

}

#pragma endregion

#pragma region settings

CerverHttpGroup *cerver_http_gateway_get_group (CerverHttpGateway *gateway) {

	return gateway ? gateway->group : NULL;

}

void cerver_http_gateway_set_connect_timeout (CerverHttpGateway *gateway, const u32 milliseconds) {

	if (gateway && milliseconds) gateway->connect_timeout = milliseconds;

}

void cerver_http_gateway_set_idle_timeout (CerverHttpGateway *gateway, const u32 milliseconds) {

	if (gateway) gateway->idle_timeout = milliseconds;

}

void cerver_http_gateway_set_max_connections (
	CerverHttpGateway *gateway, const unsigned int max_connections
) {

	if (gateway && max_connections) gateway->max_connections = max_connections;

}

void cerver_http_gateway_set_keep_host (CerverHttpGateway *gateway, const bool keep) {

	if (gateway) gateway->keep_host = keep;

}

void cerver_http_gateway_set_http2 (CerverHttpGateway *gateway, const CerverHttpClientHttp2 http2) {

	if (gateway) gateway->http2 = http2;

}

u8 cerver_http_gateway_set_tls (CerverHttpGateway *gateway, const TlsSettings *settings) {

	u8 retval = (gateway && gateway->n_servers) ? 0 : 1;

	if (!retval) {
		for (unsigned int idx = 0; !retval && (idx < gateway->n_servers); idx++) {
			retval = cerver_http_client_set_tls (gateway->targets[idx].client, settings);
		}
	}

	return retval;

}

#pragma endregion
