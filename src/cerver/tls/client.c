#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/client/client.h"

#include "cerver/crypto/provider.h"

#include "cerver/network/socket.h"

#include "cerver/tls/client.h"
#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"

#pragma region main

static ClientTls *client_tls_create (TlsSettings *settings) {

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

// the lock is only taken with TLS: nothing changes for a client in the clear
ClientTls *client_tls_take (const struct _Client *client) {

	if (!__atomic_load_n (&client->tls, __ATOMIC_ACQUIRE)) return NULL;

	if (client->lock) (void) pthread_mutex_lock (client->lock);

	ClientTls *client_tls = client->tls;
	if (client_tls) (void) __atomic_add_fetch (&client_tls->references, 1, __ATOMIC_RELAXED);

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	return client_tls;

}

// a connect () that is running keeps the TLS that it took
// returns the TLS that the client does not have anymore: the new one when it can not replace the other
static ClientTls *client_tls_replace (Client *client, ClientTls *client_tls) {

	ClientTls *removed = client_tls;

	if (client->lock) (void) pthread_mutex_lock (client->lock);

	if (!client->tls || !dlist_size (client->connections)) {
		removed = client->tls;
		__atomic_store_n (&client->tls, client_tls, __ATOMIC_RELEASE);
	}

	if (client->lock) (void) pthread_mutex_unlock (client->lock);

	return removed;

}

u8 client_set_tls (struct _Client *client, TlsSettings *settings) {

	u8 retval = 1;

	ClientTls *client_tls = (client && settings) ? client_tls_create (settings) : NULL;
	if (client_tls) {
		ClientTls *removed = client_tls_replace (client, client_tls);
		if (removed != client_tls) retval = 0;

		client_tls_delete (removed);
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

#pragma endregion

#pragma region connect

// the context is made with the first connection, and kept for the next ones with their sessions
static CryptoTlsContext *client_tls_context_get (ClientTls *client_tls) {

	(void) pthread_mutex_lock (&client_tls->mutex);

	if (!client_tls->context) {
		char error[TLS_ERROR_SIZE] = { 0 };
		client_tls->context = cerver_crypto_provider_tls_context_create (
			client_tls->settings, false, false, error, sizeof (error)
		);

		if (!client_tls->context) cerver_log_error ("Client TLS - %s", error);
	}

	CryptoTlsContext *context = client_tls->context ?
		cerver_crypto_provider_tls_context_reference (client_tls->context) : NULL;

	(void) pthread_mutex_unlock (&client_tls->mutex);

	return context;

}

u8 client_tls_prepare (ClientTls *client_tls, Socket *socket, const char *host, const u16 port) {

	u8 retval = 1;

	CryptoTlsContext *context = client_tls_context_get (client_tls);
	if (context) {
		char destination[TLS_DESTINATION_SIZE] = { 0 };
		(void) snprintf (destination, sizeof (destination), "%s:%u", host, (unsigned int) port);

		const char *server_name = client_tls->settings->server_name ? client_tls->settings->server_name : host;

		// the connection takes its own reference to the context
		TlsBlocking *blocking = tls_blocking_create (
			tls_connection_create (context, false, server_name, destination, &client_tls->counters),
			socket->sock_fd
		);

		cerver_crypto_provider_tls_context_release (context);

		if (blocking) {
			(void) __atomic_add_fetch (&client_tls->references, 1, __ATOMIC_RELAXED);
			blocking->client_tls = client_tls;

			socket_tls_set (socket, blocking);

			retval = 0;
		}

		else {
			cerver_log_error ("Client TLS - failed to create the session of a connection to %s", destination);
		}
	}

	return retval;

}

TlsFailure client_tls_handshake (
	const ClientTls *client_tls, Socket *socket, const TlsBlockingCancelled cancelled, void *argument
) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, client_tls->settings->handshake_timeout_milliseconds);

	return tls_blocking_handshake (socket->tls, &deadline, cancelled, argument);

}

#pragma endregion
