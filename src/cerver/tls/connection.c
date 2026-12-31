#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

// the early data of a handshake is read in pieces of these bytes: 2^12
#define TLS_EARLY_CHUNK_SIZE			4096

// a record with its control room fits in the blocks that are left once the output passed its mark, also when the
// first block has one byte: tls_connection_write () checks the mark and the BIO never has to ask for a retry
TLS_STATIC_ASSERT (
	(TLS_OUTPUT_MARK + TLS_BLOCK_SIZE + TLS_OUTPUT_CONTROL_ROOM) <= ((TLS_BLOCKS_MAX - 1) * TLS_BLOCK_SIZE),
	"The output of a TLS connection has no room for a record past its mark"
);

#pragma region held

// the counter of the bytes that the connections hold follows what this one holds
static void tls_connection_held_update (TlsConnection *connection) {

	if (connection->counters) {
		const size_t held = tls_connection_held (connection);

		if (held > connection->held_counted) {
			tls_counter_add (&connection->counters->stats.held_bytes, held - connection->held_counted);
		}

		else if (held < connection->held_counted) {
			tls_counter_subtract (&connection->counters->stats.held_bytes, connection->held_counted - held);
		}

		connection->held_counted = held;
	}

}

size_t tls_connection_held (const TlsConnection *connection) {

	return tls_input_waiting (&connection->input)
		+ tls_input_waiting (&connection->early)
		+ connection->output.waiting;

}

#pragma endregion

#pragma region create

TlsConnection *tls_connection_create (
	CryptoTlsContext *context, const bool server,
	const char *server_name, const char *destination, TlsCounters *counters
) {

	TlsConnection *connection = (TlsConnection *) calloc (1, sizeof (TlsConnection));
	if (connection) {
		connection->server = server;
		connection->counters = counters;
		connection->failure = TLS_FAILURE_NONE;

		// a client never reads early data; a cerver without it ends its early step at once
		connection->early_ended = !server;

		connection->session = cerver_crypto_provider_tls_session_create (
			context, connection, server_name, destination
		);

		if (!connection->session) {
			free (connection);
			connection = NULL;
		}
	}

	return connection;

}

void tls_connection_delete (void *connection_ptr) {

	TlsConnection *connection = (TlsConnection *) connection_ptr;
	if (connection) {
		cerver_crypto_provider_tls_session_delete (connection->session);

		tls_input_clear (&connection->input);
		tls_input_clear (&connection->early);
		tls_output_clear (&connection->output);

		tls_connection_held_update (connection);

		tls_certificate_delete (connection->peer);

		free (connection);
	}

}

#pragma endregion

#pragma region provider

size_t tls_connection_input_take (TlsConnection *connection, void *buffer, const size_t size) {

	return tls_input_take (&connection->input, buffer, size);

}

bool tls_connection_output_append (TlsConnection *connection, const void *data, const size_t size) {

	return tls_output_append (&connection->output, data, size);

}

#pragma endregion

#pragma region feed

bool tls_connection_feed (TlsConnection *connection, const void *data, const size_t length) {

	bool retval = false;

	if (!connection->failed) {
		retval = tls_input_append (&connection->input, data, length);

		// the bytes that were not kept are records that the session will never read
		if (!retval) connection->failed = true;

		tls_connection_held_update (connection);
	}

	return retval;

}

void tls_connection_feed_end (TlsConnection *connection) {

	connection->input_ended = true;

}

#pragma endregion

#pragma region handshake

// the handshake failed: its reason is counted once
static TlsStep tls_connection_handshake_failed (TlsConnection *connection, const TlsFailure failure) {

	if (!connection->failed || (connection->failure == TLS_FAILURE_NONE)) {
		connection->failed = true;
		connection->failure = failure;

		if (connection->counters) {
			tls_counter_add (&connection->counters->stats.failures[failure], 1);
		}
	}

	return TLS_STEP_FAILED;

}

void tls_connection_handshake_fail (TlsConnection *connection, const TlsFailure failure) {

	if (!connection->established) (void) tls_connection_handshake_failed (connection, failure);

}

TlsFailure tls_connection_failure (const TlsConnection *connection) {

	return connection->failure;

}

// reads the early data that the session has, in pieces, into the connection
// returns the reason when it fails
static TlsFailure tls_connection_handshake_early (TlsConnection *connection) {

	TlsFailure failure = TLS_FAILURE_NONE;

	char chunk[TLS_EARLY_CHUNK_SIZE];
	size_t read = 0;

	do {
		const CryptoTlsResult result = cerver_crypto_provider_tls_session_read_early (
			connection->session, chunk, sizeof (chunk), &read
		);

		if (read && !tls_input_append (&connection->early, chunk, read)) failure = TLS_FAILURE_MEMORY;

		else if (result == CRYPTO_TLS_RESULT_FAILED) failure = TLS_FAILURE_PROTOCOL;

		else if (result == CRYPTO_TLS_RESULT_DONE) connection->early_ended = true;
	} while (read && !connection->early_ended && (failure == TLS_FAILURE_NONE));

	return failure;

}

// the handshake ended: the counters and what the session tells
static void tls_connection_handshake_ended (TlsConnection *connection) {

	connection->established = true;
	connection->early_data = cerver_crypto_provider_tls_session_early_data_accepted (connection->session)
		&& tls_input_waiting (&connection->early);

	if (connection->counters) {
		tls_counter_add (&connection->counters->stats.handshakes, 1);

		if (cerver_crypto_provider_tls_session_resumed (connection->session)) {
			tls_counter_add (&connection->counters->stats.resumed, 1);
		}
	}

}

// one step of the session, after its early data
static TlsStep tls_connection_handshake_session (TlsConnection *connection) {

	TlsStep step = TLS_STEP_READ;

	TlsFailure failure = TLS_FAILURE_NONE;
	const CryptoTlsResult result = cerver_crypto_provider_tls_session_handshake (connection->session, &failure);

	// what the session wrote and did not fit was lost: its peer can not go on
	if (connection->output.failed) step = tls_connection_handshake_failed (connection, TLS_FAILURE_MEMORY);

	else if (result == CRYPTO_TLS_RESULT_DONE) {
		tls_connection_handshake_ended (connection);
		step = TLS_STEP_DONE;
	}

	else if (result != CRYPTO_TLS_RESULT_WANT_READ) {
		step = tls_connection_handshake_failed (
			connection, (failure == TLS_FAILURE_NONE) ? TLS_FAILURE_PROTOCOL : failure
		);
	}

	return step;

}

TlsStep tls_connection_handshake (TlsConnection *connection) {

	TlsStep step = TLS_STEP_READ;

	if (connection->failed) step = TLS_STEP_FAILED;

	else if (connection->established) step = TLS_STEP_DONE;

	else {
		TlsFailure failure = TLS_FAILURE_NONE;
		if (!connection->early_ended) failure = tls_connection_handshake_early (connection);

		if (failure != TLS_FAILURE_NONE) step = tls_connection_handshake_failed (connection, failure);

		else if (connection->early_ended) step = tls_connection_handshake_session (connection);

		// the session read all that the peer sent and it is not enough
		if ((step == TLS_STEP_READ) && connection->input_ended && !tls_input_waiting (&connection->input)) {
			step = tls_connection_handshake_failed (connection, TLS_FAILURE_CLOSED);
		}
	}

	tls_connection_held_update (connection);

	return step;

}

bool tls_connection_established (const TlsConnection *connection) {

	return connection->established;

}

#pragma endregion

#pragma region read

// a read of the session ended without plaintext. With bytes left it took a record that has none, and what comes
// after it is still to be read, also when the socket already ended. Without them it has no whole record: the peer
// can send more, or its socket ended without its close_notify, and a record that was cut ends the same way
static TlsStep tls_connection_read_more (TlsConnection *connection) {

	TlsStep step = TLS_STEP_READ;

	if (tls_input_waiting (&connection->input)) step = TLS_STEP_AGAIN;

	else if (connection->input_ended) {
		// only once: the next reads do not come here
		if (connection->counters) tls_counter_add (&connection->counters->stats.truncated, 1);

		connection->truncated = true;
		step = TLS_STEP_TRUNCATED;
	}

	return step;

}

// decrypts from the records of the session
static TlsStep tls_connection_read_session (
	TlsConnection *connection, void *buffer, const size_t size, size_t *read
) {

	TlsStep step = TLS_STEP_FAILED;

	switch (cerver_crypto_provider_tls_session_read (connection->session, buffer, size, read)) {
		case CRYPTO_TLS_RESULT_DONE: step = TLS_STEP_DONE; break;
		case CRYPTO_TLS_RESULT_WANT_READ: step = tls_connection_read_more (connection); break;

		case CRYPTO_TLS_RESULT_CLOSED:
			connection->received_close = true;
			step = TLS_STEP_CLOSED;
			break;

		default: connection->failed = true; break;
	}

	// an alert or a key update that the session answered and that did not fit, or a peer that only sends messages
	// of the handshake: they are counted before the bytes that came with the last one start the count again
	if (connection->output.failed || (connection->control_messages > TLS_CONTROL_MESSAGES_MAX)) {
		connection->failed = true;
		*read = 0;
		step = TLS_STEP_FAILED;
	}

	else if (*read) {
		connection->control_messages = 0;
	}

	return step;

}

TlsStep tls_connection_read (TlsConnection *connection, void *buffer, const size_t size, size_t *read) {

	TlsStep step = TLS_STEP_FAILED;
	*read = 0;

	if (connection->failed || !connection->established) step = TLS_STEP_FAILED;

	// the early data is given once the handshake ended, before the records that came after it
	else if (tls_input_waiting (&connection->early)) {
		*read = tls_input_take (&connection->early, buffer, size);
		step = TLS_STEP_DONE;
	}

	else if (connection->received_close) step = TLS_STEP_CLOSED;

	else if (connection->truncated) step = TLS_STEP_TRUNCATED;

	else step = tls_connection_read_session (connection, buffer, size, read);

	tls_connection_held_update (connection);

	return step;

}

bool tls_connection_pending (const TlsConnection *connection) {

	bool pending = false;

	// nothing is read before the handshake ends, nor after the session failed
	if (!connection->established || connection->failed) pending = false;

	else if (tls_input_waiting (&connection->early)) pending = true;

	else if (!connection->received_close && !connection->truncated) {
		pending = cerver_crypto_provider_tls_session_pending (connection->session)
			|| tls_input_waiting (&connection->input)
			|| connection->input_ended;
	}

	return pending;

}

bool tls_connection_early_data (const TlsConnection *connection) {

	return connection->early_data;

}

size_t tls_connection_early_size (const TlsConnection *connection) {

	return connection->early_data ? tls_input_waiting (&connection->early) : 0;

}

#pragma endregion

#pragma region write

TlsStep tls_connection_write (
	TlsConnection *connection, const void *data, const size_t size, size_t *written
) {

	TlsStep step = TLS_STEP_FAILED;
	*written = 0;

	if (connection->failed || connection->sent_close || !connection->established || !size) step = TLS_STEP_FAILED;

	else if (connection->output.waiting > TLS_OUTPUT_MARK) step = TLS_STEP_WRITE;

	else {
		const size_t record = (size < TLS_RECORD_PLAINTEXT_SIZE) ? size : TLS_RECORD_PLAINTEXT_SIZE;

		const CryptoTlsResult result = cerver_crypto_provider_tls_session_write (connection->session, data, record);

		if ((result == CRYPTO_TLS_RESULT_DONE) && !connection->output.failed) {
			tls_output_plain_add (&connection->output, record);

			*written = record;
			step = TLS_STEP_DONE;
		}

		else connection->failed = true;
	}

	tls_connection_held_update (connection);

	return step;

}

TlsStep tls_connection_close (TlsConnection *connection) {

	TlsStep step = TLS_STEP_FAILED;

	if (connection->sent_close) step = TLS_STEP_DONE;

	else if (!connection->failed) {
		cerver_crypto_provider_tls_session_close (connection->session);
		connection->sent_close = true;

		if (connection->output.failed) connection->failed = true;
		else step = TLS_STEP_DONE;
	}

	tls_connection_held_update (connection);

	return step;

}

#pragma endregion

#pragma region output

const char *tls_connection_output_peek (TlsConnection *connection, size_t *length) {

	return tls_output_peek (&connection->output, length);

}

size_t tls_connection_output_sent (TlsConnection *connection, const size_t sent) {

	const size_t plain = tls_output_sent (&connection->output, sent);

	tls_connection_held_update (connection);

	return plain;

}

size_t tls_connection_output_waiting (const TlsConnection *connection) {

	return connection->output.waiting;

}

void tls_connection_blocks_set (TlsConnection *connection, TlsBlocks *blocks) {

	connection->output.blocks = blocks;

}

#pragma endregion

#pragma region peer

TlsCertificate *tls_connection_peer_certificate (TlsConnection *connection) {

	if (!connection->peer_checked && connection->established) {
		connection->peer = cerver_crypto_provider_tls_session_peer_certificate (connection->session);
		connection->peer_checked = true;
	}

	return connection->peer;

}

const char *tls_connection_server_name (const TlsConnection *connection) {

	return cerver_crypto_provider_tls_session_server_name (connection->session);

}

bool tls_connection_covers (const TlsConnection *connection, const char *name) {

	return cerver_crypto_provider_tls_session_covers (connection->session, name);

}

bool tls_connection_alpn_is_missing (const TlsConnection *connection) {

	unsigned int size = 0;

	const bool missing = !cerver_crypto_provider_tls_session_alpn (connection->session, &size)
		&& cerver_crypto_provider_tls_session_offers (connection->session, TLS_ALPN_HTTP2)
		&& !cerver_crypto_provider_tls_session_offers (connection->session, TLS_ALPN_HTTP1);

	if (missing && connection->counters) tls_counter_add (&connection->counters->stats.alpn_missing, 1);

	return missing;

}

bool tls_connection_alpn_is (const TlsConnection *connection, const char *protocol) {

	unsigned int size = 0;
	const u8 *selected = connection ? cerver_crypto_provider_tls_session_alpn (connection->session, &size) : NULL;

	return selected && protocol && (size == strlen (protocol)) && !memcmp (selected, protocol, size);

}

TlsVersion tls_connection_version (const TlsConnection *connection) {

	return connection->established
		? cerver_crypto_provider_tls_session_version (connection->session)
		: TLS_VERSION_NONE;

}

#pragma endregion
