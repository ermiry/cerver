#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netinet/in.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/core/internal.h"

#include "cerver/events/internal.h"

#include "cerver/connection/connection.h"

#include "cerver/handler/handler.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/types.h"
#include "cerver/http/http3/http3.h"
#include "cerver/http/http3/internal.h"
#include "cerver/http/http3/session.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "cerver/tls/cerver.h"
#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"

// the control stream and the ones of QPACK of a client, and some that are not known (RFC 9114 section 6.2)
#define HTTP3_SERVER_UNI_STREAMS			8
#define HTTP3_SERVER_UNI_WINDOW				(1 << 16)

#pragma region settings

void cerver_http_http3_settings_init (Http3Settings *settings) {

	if (settings) {
		(void) memset (settings, 0, sizeof (Http3Settings));

		settings->max_concurrent_streams = HTTP3_DEFAULT_MAX_CONCURRENT_STREAMS;
		settings->stream_window = HTTP3_DEFAULT_STREAM_WINDOW;
		settings->connection_window = HTTP3_DEFAULT_CONNECTION_WINDOW;
		settings->max_field_section_size = HTTP3_DEFAULT_MAX_FIELD_SECTION_SIZE;
		settings->max_buffered_size = HTTP3_DEFAULT_MAX_BUFFERED_SIZE;
		settings->abuse_window = HTTP3_DEFAULT_ABUSE_WINDOW;
		settings->max_resets = HTTP3_DEFAULT_MAX_RESETS;
		settings->max_control_frames = HTTP3_DEFAULT_MAX_CONTROL_FRAMES;
		settings->pool_share = HTTP3_DEFAULT_POOL_SHARE;
		settings->max_web_sockets = HTTP3_DEFAULT_MAX_WEB_SOCKETS;
		settings->alt_svc = true;
		settings->alt_svc_max_age = HTTP3_DEFAULT_ALT_SVC_MAX_AGE;
	}

}

static bool http3_settings_are_valid (const Http3Settings *settings) {

	return (settings->max_concurrent_streams > 0)
		&& (settings->stream_window > 0)
		&& (settings->connection_window >= settings->stream_window)
		&& (settings->connection_window <= HTTP3_MAX_WINDOW)
		&& (settings->abuse_window > 0)
		&& (settings->pool_share > 0)
		&& (settings->pool_share <= HTTP3_MAX_POOL_SHARE);

}

#pragma endregion

#pragma region cerver

void http3_server_delete (HttpCerver *http_cerver) {

	if (http_cerver) {
		free (http_cerver->http3);
		http_cerver->http3 = NULL;
	}

}

static u8 http3_server_create (HttpCerver *http_cerver) {

	u8 retval = 0;

	if (!http_cerver->http3) {
		Http3Server *server = (Http3Server *) calloc (1, sizeof (Http3Server));
		if (server) cerver_http_http3_settings_init (&server->settings);
		else retval = 1;

		http_cerver->http3 = server;
	}

	return retval;

}

u8 cerver_http_set_http3 (CerverHttp *http_cerver, const bool http3) {

	u8 retval = 1;

	if (http_cerver) {
		if (http3) retval = http3_server_create (http_cerver);

		else {
			http3_server_delete (http_cerver);
			retval = 0;
		}
	}

	return retval;

}

bool cerver_http_get_http3 (const CerverHttp *http_cerver) {

	return http_cerver && http_cerver->http3;

}

u8 cerver_http_set_http3_settings (CerverHttp *http_cerver, const Http3Settings *settings) {

	u8 retval = 1;

	if (http_cerver && http_cerver->http3 && settings && http3_settings_are_valid (settings)) {
		http_cerver->http3->settings = *settings;

		retval = 0;
	}

	return retval;

}

const Http3Settings *cerver_http_get_http3_settings (const CerverHttp *http_cerver) {

	return (http_cerver && http_cerver->http3) ? &http_cerver->http3->settings : NULL;

}

static void http3_stats_copy (Http3Stats *stats, const Http3Stats *source) {

	stats->n_connections = CERVER_STATS_GET (source->n_connections);
	stats->n_active_connections = CERVER_STATS_GET (source->n_active_connections);
	stats->n_streams = CERVER_STATS_GET (source->n_streams);
	stats->n_refused_streams = CERVER_STATS_GET (source->n_refused_streams);
	stats->n_reset_streams = CERVER_STATS_GET (source->n_reset_streams);
	stats->n_connection_errors = CERVER_STATS_GET (source->n_connection_errors);
	stats->n_abuse_connections = CERVER_STATS_GET (source->n_abuse_connections);
	stats->n_timeout_streams = CERVER_STATS_GET (source->n_timeout_streams);

}

u8 cerver_http_get_http3_stats (const CerverHttp *http_cerver, Http3Stats *stats) {

	u8 retval = 1;

	if (http_cerver && stats) {
		(void) memset (stats, 0, sizeof (Http3Stats));

		if (http_cerver->http3) http3_stats_copy (stats, &http_cerver->http3->stats);

		retval = 0;
	}

	return retval;

}

#pragma endregion

#pragma region listeners

static void http3_server_parameters (const HttpCerver *http_cerver, QuicParameters *parameters) {

	const Http3Settings *settings = &http_cerver->http3->settings;

	quic_parameters_init (parameters);

	parameters->idle_timeout = http_cerver->keep_alive_timeout;
	parameters->data = settings->connection_window;
	parameters->stream_data_bidi_remote = settings->stream_window;
	parameters->stream_data_uni = HTTP3_SERVER_UNI_WINDOW;
	parameters->streams_bidi = settings->max_concurrent_streams;
	parameters->streams_uni = HTTP3_SERVER_UNI_STREAMS;

	if (parameters->idle_timeout) quic_parameters_mark (parameters, QUIC_PARAMETER_IDLE_TIMEOUT);
	quic_parameters_mark (parameters, QUIC_PARAMETER_DATA);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAM_DATA_UNI);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAMS_BIDI);
	quic_parameters_mark (parameters, QUIC_PARAMETER_STREAMS_UNI);

}

// the certificates that serve now: a reload is seen by the next connection
static CryptoTlsContext *http3_listener_context (void *listener_ptr) {

	return cerver_tls_context_get (((const Http3Listener *) listener_ptr)->tls);

}

static void http3_listener_alt_svc (Http3Listener *listener, const u16 port) {

	const Http3Settings *settings = &listener->server->settings;
	if (settings->alt_svc) {
		listener->alt_svc_length = (size_t) snprintf (
			listener->alt_svc, sizeof (listener->alt_svc), HTTP3_ALPN "=\":%u\"; ma=%u",
			(unsigned int) (settings->alt_svc_port ? settings->alt_svc_port : port), settings->alt_svc_max_age
		);
	}

}

static void http3_listener_free (Http3Listener *listener) {

	free (listener->loops);
	free (listener);

}

static void http3_listener_address (const Cerver *cerver, const u32 id, struct sockaddr_storage *address) {

	*address = *cerver_listener_get_address (cerver, id);

	const u16 port = htons (cerver_listener_get_port (cerver, id));
	if (address->ss_family == AF_INET6) ((struct sockaddr_in6 *) address)->sin6_port = port;
	else ((struct sockaddr_in *) address)->sin_port = port;

}

static QuicServer *http3_listener_open (
	Http3Listener *listener, const Cerver *cerver, EventLoop *const *loops, const unsigned int n_loops
) {

	QuicServer *quic = NULL;

	struct sockaddr_storage address;
	http3_listener_address (cerver, listener->id, &address);

	QuicParameters parameters;
	http3_server_parameters ((const HttpCerver *) cerver->cerver_data, &parameters);

	QuicServerSettings settings;
	(void) memset (&settings, 0, sizeof (QuicServerSettings));
	settings.address = &address;
	settings.context_get = http3_listener_context;
	settings.context_owner = listener;
	settings.protocol = HTTP3_ALPN;
	settings.parameters = &parameters;
	settings.owner.opened = http3_session_opened;
	settings.owner.failed = http3_session_failed;
	settings.owner.readable = http3_session_readable;
	settings.owner.writable = http3_session_writable;
	settings.owner.closed = http3_session_closed;
	settings.connections_max = cerver->max_connections;

	void **owners = (void **) calloc (n_loops, sizeof (void *));
	if (owners) {
		for (unsigned int i = 0; i < n_loops; i++) owners[i] = &listener->loops[i];
		settings.owners = owners;

		quic = quic_server_create (loops, n_loops, &settings);
	}
	free (owners);

	return quic;

}

// a loop can have a client before this returns: what it needs is ready, and the socket is published last
static u8 http3_listener_start (
	Http3Server *server, const Cerver *cerver, const u32 id, EventLoop *const *loops, const unsigned int n_loops
) {

	u8 retval = 1;

	Http3Listener *listener = (Http3Listener *) calloc (1, sizeof (Http3Listener));
	if (listener) {
		listener->server = server;
		listener->id = id;
		listener->tls = cerver_listener_tls (cerver, id);
		listener->loops = (Http3ServerLoop *) calloc (n_loops, sizeof (Http3ServerLoop));

		for (unsigned int i = 0; listener->loops && (i < n_loops); i++) {
			listener->loops[i].listener = listener;
			listener->loops[i].loop = loops[i];
			listener->loops[i].id = i;
		}

		http3_listener_alt_svc (listener, cerver_listener_get_port (cerver, id));

		QuicServer *quic = listener->loops ? http3_listener_open (listener, cerver, loops, n_loops) : NULL;
		if (quic) {
			__atomic_store_n (&listener->quic, quic, __ATOMIC_RELEASE);

			listener->next = server->listeners;
			__atomic_store_n (&server->listeners, listener, __ATOMIC_RELEASE);

			retval = 0;
		}

		else http3_listener_free (listener);
	}

	return retval;

}

static bool http3_listener_can_start (const Cerver *cerver, const u32 id) {

	const struct sockaddr_storage *address = cerver_listener_get_address (cerver, id);

	return address && ((address->ss_family == AF_INET) || (address->ss_family == AF_INET6))
		&& cerver_listener_has_tls (cerver, id);

}

void http3_server_start (const Cerver *cerver, EventLoop *const *loops, const unsigned int n_loops) {

	const HttpCerver *http_cerver = (cerver->type == CERVER_TYPE_WEB) ? (const HttpCerver *) cerver->cerver_data : NULL;
	Http3Server *server = http_cerver ? http_cerver->http3 : NULL;
	if (!server) return;

	if (!quic_provider_available ()) {
		cerver_log_warning ("Cerver %s goes on without HTTP/3: it needs OpenSSL 3.5 or later", cerver->info->name);
		return;
	}

	unsigned int found = 0;
	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; id < n_listeners; id++) {
		if (http3_listener_can_start (cerver, id)) {
			found += 1;

			const u16 port = cerver_listener_get_port (cerver, id);
			if (http3_listener_start (server, cerver, id, loops, n_loops)) {
				cerver_log_error ("Cerver %s goes on without HTTP/3 in port %u: it could not open it", cerver->info->name, port);
			}

			else cerver_log_success ("Cerver %s serves HTTP/3 in UDP port %u", cerver->info->name, port);
		}
	}

	if (!found) cerver_log_warning ("Cerver %s goes on without HTTP/3: it has no listener with TLS", cerver->info->name);

}

void http3_server_end (const Cerver *cerver) {

	const HttpCerver *http_cerver = (cerver->type == CERVER_TYPE_WEB) ? (const HttpCerver *) cerver->cerver_data : NULL;
	Http3Server *server = http_cerver ? http_cerver->http3 : NULL;

	Http3Listener *listener = server ? server->listeners : NULL;
	while (listener) {
		Http3Listener *next = listener->next;

		if (quic_server_delete (listener->quic)) {
			cerver_log_error ("Cerver %s could not release its UDP port of HTTP/3", cerver->info->name);
		}

		else http3_listener_free (listener);

		listener = next;
	}

	if (server) server->listeners = NULL;

}

#pragma endregion

#pragma region alt-svc

const char *http3_alt_svc (const HttpReceive *http_receive, size_t *length) {

	const char *value = NULL;

	const Http3Server *server = http_receive->http_cerver->http3;
	const Connection *peer = http_receive->cr ? http_receive->cr->connection : NULL;

	// a client of HTTP/3 is already there
	const bool other = server && peer && !(http_receive->connection && http_receive->connection->http3_request);

	const Http3Listener *listener = other ? __atomic_load_n (&server->listeners, __ATOMIC_ACQUIRE) : NULL;
	while (listener && (listener->id != peer->listener)) listener = listener->next;

	if (listener && listener->alt_svc_length) {
		value = listener->alt_svc;
		*length = listener->alt_svc_length;
	}

	return value;

}

#pragma endregion
