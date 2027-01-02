#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "cerver/tls/internal.h"

// the start of a ClientHello up to the length of its session id: the type, the length, the version and the random
#define QUIC_HANDSHAKE_SESSION_ID_OFFSET	38

// a session is asked for more than one byte of the application: QUIC never has them in TLS
#define QUIC_HANDSHAKE_READ_SIZE			1

// the alert of a handshake without a protocol (RFC 9001 section 8.1)
#define QUIC_HANDSHAKE_ALERT_NO_PROTOCOL	120
#define QUIC_HANDSHAKE_ALERT_NO_EXTENSION	109

#pragma region create

u8 quic_connection_initial_keys (QuicConnection *connection, const QuicConnectionId *id) {

	u8 retval = 1;

	QuicSpace *space = &connection->spaces[QUIC_LEVEL_INITIAL];

	quic_keys_end (&space->read);
	quic_keys_end (&space->write);

	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];
	if (!quic_secret_initial (id, client, server)) {
		const u8 *read = connection->server ? client : server;
		const u8 *write = connection->server ? server : client;

		retval = quic_keys_create (&space->read, QUIC_CIPHER_AES_128_GCM, read, false, false, &connection->failed)
			|| quic_keys_create (&space->write, QUIC_CIPHER_AES_128_GCM, write, true, false, NULL);
	}

	return retval;

}

// the parameters of this side with the ids of the connection, that prove them to the peer (RFC 9000 section 7.3)
static u8 quic_connection_own_parameters (QuicConnection *connection, const QuicConnectionOptions *options) {

	QuicParameters parameters = *options->parameters;

	parameters.active_ids = QUIC_IDS_MAX;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_ACTIVE_IDS);
	parameters.udp_payload_size = QUIC_UDP_PAYLOAD_SIZE_OWN;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_UDP_PAYLOAD_SIZE);

	parameters.initial_id = connection->own_id;
	quic_parameters_mark (&parameters, QUIC_PARAMETER_INITIAL_ID);

	if (connection->server) {
		parameters.original_id = connection->original_id;
		quic_parameters_mark (&parameters, QUIC_PARAMETER_ORIGINAL_ID);

		if (connection->retried) {
			parameters.retry_id = connection->retry_id;
			quic_parameters_mark (&parameters, QUIC_PARAMETER_RETRY_ID);
		}

		if (options->reset_token) {
			(void) memcpy (parameters.reset_token, options->reset_token, QUIC_RESET_TOKEN_SIZE);
			quic_parameters_mark (&parameters, QUIC_PARAMETER_RESET_TOKEN);
		}
	}

	QuicWriter writer;
	quic_writer_init (&writer, connection->parameters, sizeof (connection->parameters));

	const u8 retval = quic_parameters_write (&parameters, &writer);
	connection->parameters_length = writer.length;

	return retval;

}

static u8 quic_connection_start (QuicConnection *connection, const QuicConnectionOptions *options) {

	u8 retval = 1;

	connection->tls = tls_connection_create (
		options->context, options->server, options->server_name, options->destination, NULL
	);

	if (connection->tls) {
		if (options->protocol) cerver_crypto_provider_tls_session_protocol_set (connection->tls->session, options->protocol);

		retval = quic_connection_own_parameters (connection, options)
			|| quic_connection_initial_keys (connection, quic_connection_first_id (connection))
			|| quic_provider_session_start (connection);
	}

	return retval;

}

const QuicConnectionId *quic_connection_first_id (const QuicConnection *connection) {

	return (connection->server && connection->retried) ? &connection->retry_id : &connection->original_id;

}

QuicConnection *quic_connection_create (const QuicConnectionOptions *options) {

	QuicConnection *connection = NULL;

	if (quic_provider_available () && (options->original_id.length >= QUIC_ORIGINAL_ID_SIZE_MIN)) {
		connection = (QuicConnection *) calloc (1, sizeof (QuicConnection));
	}

	if (connection) {
		connection->server = options->server;
		connection->own_id = options->own_id;
		connection->original_id = options->original_id;
		connection->retried = options->server && options->retried;
		if (connection->retried) connection->retry_id = options->retry_id;

		// a client writes to the id that it chose until the server says its own
		connection->peer_id = options->server ? options->peer_id : options->original_id;

		connection->path = &connection->paths[0];
		quic_path_init (connection->path, &options->peer, &options->local, !options->server || options->proved);
		connection->path->has_id = true;
		connection->measured = options->peer;
		if (connection->path->state == QUIC_PATH_STATE_VALID) connection->proved = connection->path;

		quic_ids_init (&connection->ids, &options->own_id, options->ids);

		quic_parameters_init (&connection->peer_parameters);
		quic_connection_prepare (connection, options);

		if (quic_connection_start (connection, options)) {
			quic_connection_delete (connection);
			connection = NULL;
		}
	}

	return connection;

}

void quic_connection_delete (void *connection_ptr) {

	QuicConnection *connection = (QuicConnection *) connection_ptr;
	if (connection) {
		// the session can still use the levels while it ends
		if (connection->tls) quic_provider_session_end (connection);
		tls_connection_delete (connection->tls);

		for (int level = 0; level < QUIC_LEVEL_COUNT; level++) quic_connection_discard (connection, (QuicLevel) level);

		quic_ids_end (&connection->ids);
		quic_streams_end (&connection->streams);
		free (connection->token);
		free (connection);
	}

}

#pragma endregion

#pragma region tls

u8 quic_connection_secret (
	QuicConnection *connection, const QuicLevel level, const bool write, const QuicCipher cipher, const u8 *secret
) {

	QuicSpace *space = &connection->spaces[level];

	const u8 retval = quic_keys_create (
		write ? &space->write : &space->read, cipher, secret,
		write, (level == QUIC_LEVEL_APPLICATION), &connection->failed
	);

	if (retval) quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	else if (write) connection->write_level = level;
	else connection->read_level = level;

	return retval;

}

// the ids that the peer says are the ones that its packets had (RFC 9000 section 7.3)
static bool quic_connection_ids_match (const QuicConnection *connection, const QuicParameters *peer) {

	bool match = quic_parameters_has (peer, QUIC_PARAMETER_INITIAL_ID)
		&& quic_connection_id_equal (&peer->initial_id, &connection->peer_id);

	if (match && !connection->server) {
		match = quic_parameters_has (peer, QUIC_PARAMETER_ORIGINAL_ID)
			&& quic_connection_id_equal (&peer->original_id, &connection->original_id)
			&& (quic_parameters_has (peer, QUIC_PARAMETER_RETRY_ID) == connection->retried)
			&& (!connection->retried || quic_connection_id_equal (&peer->retry_id, &connection->retry_id));

		// a server without an id has no other address (RFC 9000 section 18.2)
		if (quic_parameters_has (peer, QUIC_PARAMETER_PREFERRED_ADDRESS)) match = match && (peer->initial_id.length > 0);
	}

	return match;

}

u8 quic_connection_parameters (QuicConnection *connection, const u8 *data, const size_t length) {

	const bool valid = (
		quic_parameters_read (&connection->peer_parameters, data, length, !connection->server) == QUIC_ERROR_NONE
	) && quic_connection_ids_match (connection, &connection->peer_parameters);

	if (valid) {
		connection->peer_parameters_read = true;
		quic_ids_start (&connection->ids, &connection->peer_id, &connection->peer_parameters);
		connection->path->id = connection->peer_id;
	}

	else quic_connection_fail (connection, QUIC_ERROR_TRANSPORT_PARAMETER, QUIC_FRAME_TYPE_CRYPTO);

	return valid ? 0 : 1;

}

// a level of TLS starts with its own bytes: the ones before it were all used (RFC 9001 section 4.1.3)
static void quic_connection_check_levels (QuicConnection *connection) {

	for (int level = 0; level < (int) connection->read_level; level++) {
		if (quic_crypto_held (&connection->spaces[level].crypto)) {
			quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, QUIC_FRAME_TYPE_CRYPTO);
		}
	}

}

void quic_connection_confirm (QuicConnection *connection) {

	if (connection->state == QUIC_CONNECTION_STATE_COMPLETE) {
		connection->state = QUIC_CONNECTION_STATE_CONFIRMED;
		quic_connection_discard (connection, QUIC_LEVEL_HANDSHAKE);
		quic_connection_give_ids (connection);
	}

}

static void quic_connection_complete (QuicConnection *connection) {

	unsigned int size = 0;
	(void) cerver_crypto_provider_tls_session_alpn (connection->tls->session, &size);

	if (!size) quic_connection_fail (connection, QUIC_ERROR_CRYPTO + QUIC_HANDSHAKE_ALERT_NO_PROTOCOL, 0);

	// TLS ended without the extension of the parameters (RFC 9001 section 8.2)
	else if (!connection->peer_parameters_read) {
		quic_connection_fail (connection, QUIC_ERROR_CRYPTO + QUIC_HANDSHAKE_ALERT_NO_EXTENSION, 0);
	}

	else {
		connection->tls->established = true;
		connection->state = QUIC_CONNECTION_STATE_COMPLETE;

		// the parameters of the peer can be trusted now
		connection->recovery.max_delay = connection->peer_parameters.ack_delay * QUIC_TIME_GRANULARITY;
		quic_streams_start (&connection->streams, &connection->peer_parameters);

		// a server that completed also confirmed, and says it to the client
		if (connection->server) {
			connection->done_due = true;
			quic_connection_confirm (connection);
		}
	}

}

// a client that asks for the compatibility of TLS 1.3 with old machines breaks the protocol (RFC 9001 section 8.4);
// returns false while the start of its ClientHello is not there
static bool quic_connection_hello_is_ready (QuicConnection *connection) {

	bool ready = true;

	const QuicCrypto *crypto = &connection->spaces[QUIC_LEVEL_INITIAL].crypto;
	if (connection->server && (connection->read_level == QUIC_LEVEL_INITIAL) && !crypto->read) {
		ready = (crypto->ready > QUIC_HANDSHAKE_SESSION_ID_OFFSET);

		if (ready && crypto->bytes[QUIC_HANDSHAKE_SESSION_ID_OFFSET]) {
			quic_connection_fail (connection, QUIC_ERROR_PROTOCOL_VIOLATION, QUIC_FRAME_TYPE_CRYPTO);
			ready = false;
		}
	}

	return ready;

}

void quic_connection_advance (QuicConnection *connection) {

	CryptoTlsResult result = CRYPTO_TLS_RESULT_WANT_READ;

	if (connection->state == QUIC_CONNECTION_STATE_HANDSHAKE) {
		if (quic_connection_hello_is_ready (connection)) {
			TlsFailure failure = TLS_FAILURE_NONE;
			result = cerver_crypto_provider_tls_session_handshake (connection->tls->session, &failure);

			if (result == CRYPTO_TLS_RESULT_DONE) quic_connection_complete (connection);
		}
	}

	else {
		u8 byte = 0;
		size_t read = 0;
		result = cerver_crypto_provider_tls_session_read (
			connection->tls->session, &byte, QUIC_HANDSHAKE_READ_SIZE, &read
		);
	}

	// the alert or the parameters already said why, unless there was no memory
	if ((result == CRYPTO_TLS_RESULT_FAILED) || (result == CRYPTO_TLS_RESULT_CLOSED)) {
		quic_connection_fail (connection, QUIC_ERROR_INTERNAL, 0);
	}

	if (quic_connection_is_open (connection)) quic_connection_check_levels (connection);

}

#pragma endregion
