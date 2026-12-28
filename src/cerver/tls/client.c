#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/client/client.h"

#include "cerver/network/socket.h"

#include "cerver/tls/client.h"
#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"

ClientTls *client_tls_create (TlsSettings *settings) {

	ClientTls *client_tls = (ClientTls *) calloc (1, sizeof (ClientTls));
	if (client_tls) {
		client_tls->references = 1;
		client_tls->settings = settings;
		(void) pthread_mutex_init (&client_tls->mutex, NULL);
	}

	return client_tls;

}

void client_tls_delete (void *client_tls_ptr) {

	ClientTls *client_tls = (ClientTls *) client_tls_ptr;
	if (client_tls && !__atomic_sub_fetch (&client_tls->references, 1, __ATOMIC_ACQ_REL)) {
		cerver_crypto_provider_tls_context_release (client_tls->context);
		tls_settings_delete (client_tls->settings);

		(void) pthread_mutex_destroy (&client_tls->mutex);

		free (client_tls);
	}

}

ClientTls *client_tls_retain (ClientTls *client_tls) {

	if (client_tls) (void) __atomic_add_fetch (&client_tls->references, 1, __ATOMIC_RELAXED);

	return client_tls;

}

// a client in the clear does not take the lock
ClientTls *client_tls_take (const struct _Client *client) {

	if (!__atomic_load_n (&client->tls, __ATOMIC_ACQUIRE)) return NULL;

	if (client->lock) (void) pthread_mutex_lock (client->lock);

	ClientTls *client_tls = client_tls_retain (client->tls);

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	return client_tls;

}

// the context is made with the first connection, and kept for the next ones (and their sessions)
static CryptoTlsContext *client_tls_context_get (ClientTls *client_tls, TlsFailure *failure) {

	(void) pthread_mutex_lock (&client_tls->mutex);

	if (!client_tls->context) {
		char error[TLS_ERROR_SIZE] = { 0 };
		client_tls->context = cerver_crypto_provider_tls_context_create (
			client_tls->settings, false, false, error, sizeof (error)
		);

		if (!client_tls->context) cerver_log_error ("Client TLS - %s", error);
	}

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_reference (client_tls->context);

	(void) pthread_mutex_unlock (&client_tls->mutex);

	if (!context) *failure = TLS_FAILURE_CERTIFICATE;

	return context;

}

// the milliseconds of a handshake: the ones of the settings, or the ones before a deadline that ends sooner
// a deadline that ended leaves one, because 0 is the timeout by default
static unsigned int client_tls_handshake_timeout (const TlsSettings *settings, const struct timespec *deadline) {

	unsigned int timeout = settings->handshake_timeout_milliseconds;

	const int remaining = deadline ? socket_deadline_remaining (deadline) : 0;
	if (deadline && ((unsigned int) remaining < timeout)) timeout = (remaining > 0) ? (unsigned int) remaining : 1;

	return timeout;

}

TlsConnection *client_tls_connection_create (
	ClientTls *client_tls, const int fd, const char *host, const u16 port, TlsFailure *failure
) {

	*failure = TLS_FAILURE_NONE;

	TlsConnection *connection = NULL;

	CryptoTlsContext *context = client_tls_context_get (client_tls, failure);
	if (context) {
		char destination[TLS_DESTINATION_SIZE] = { 0 };
		(void) snprintf (destination, sizeof (destination), "%s:%u", host, (unsigned int) port);

		const char *server_name = client_tls->settings->server_name ? client_tls->settings->server_name : host;

		connection = tls_connection_create (
			context, fd, false, client_tls->settings->ktls, server_name, destination, &client_tls->counters
		);

		cerver_crypto_provider_tls_context_release (context);

		// the counters outlive the client
		if (connection) connection->client_tls = client_tls_retain (client_tls);
		else *failure = TLS_FAILURE_MEMORY;
	}

	return connection;

}

TlsFailure client_tls_handshake (
	const ClientTls *client_tls, TlsConnection *connection, const struct timespec *deadline
) {

	return tls_connection_handshake (connection, client_tls_handshake_timeout (client_tls->settings, deadline));

}

TlsConnection *client_tls_connect (
	ClientTls *client_tls, const int fd, const char *host, const u16 port,
	const struct timespec *deadline, TlsFailure *failure
) {

	TlsConnection *connection = client_tls_connection_create (client_tls, fd, host, port, failure);
	if (connection) {
		*failure = client_tls_handshake (client_tls, connection, deadline);

		if (*failure != TLS_FAILURE_NONE) {
			tls_connection_delete (connection);
			connection = NULL;
		}
	}

	return connection;

}

// a connect () that is running keeps the TLS that it took
static ClientTls *client_tls_replace (Client *client, ClientTls *client_tls) {

	if (client->lock) (void) pthread_mutex_lock (client->lock);

	ClientTls *replaced = client->tls;
	__atomic_store_n (&client->tls, client_tls, __ATOMIC_RELEASE);

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	return replaced;

}

u8 client_set_tls (struct _Client *client, TlsSettings *settings) {

	u8 retval = 1;

	ClientTls *client_tls = (client && settings) ? client_tls_create (settings) : NULL;
	if (client_tls) {
		client_tls_delete (client_tls_replace (client, client_tls));
		retval = 0;
	}

	else {
		tls_settings_delete (settings);
	}

	return retval;

}

u8 client_tls_get_stats (const struct _Client *client, TlsStats *stats) {

	u8 retval = 1;

	ClientTls *client_tls = (client && stats) ? client_tls_take (client) : NULL;
	if (client_tls) {
		tls_counters_copy (&client_tls->counters, stats);
		client_tls_delete (client_tls);

		retval = 0;
	}

	return retval;

}
