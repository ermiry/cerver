/**
 * @file tls/internal.h
 * @internal
 * @brief The settings and the connection of TLS, shared by the parts of tls/ and by the provider; never exported by
 * libcerver.so.
 */

#ifndef _CERVER_TLS_INTERNAL_H_
#define _CERVER_TLS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/crypto/provider.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
	/** @internal @brief Fails the build when the condition is false. */
	#define TLS_STATIC_ASSERT(condition, message)	static_assert (condition, message)
#else
	/** @internal @brief Fails the build when the condition is false. */
	#define TLS_STATIC_ASSERT(condition, message)	_Static_assert (condition, message)
#endif

/** @internal @brief The most plaintext of a record: 2^14 (RFC 8446 section 5.1). */
#define TLS_RECORD_PLAINTEXT_SIZE			16384

/** @internal @brief The most bytes that a record adds to its plaintext, its header included: 2^9. */
#define TLS_RECORD_OVERHEAD_SIZE			512

/** @internal @brief The bytes of a block of the output: a record with its overhead. */
#define TLS_BLOCK_SIZE						(TLS_RECORD_PLAINTEXT_SIZE + TLS_RECORD_OVERHEAD_SIZE)

/** @internal @brief Past these bytes that wait in the output, no more plaintext is encrypted: 2^16. */
#define TLS_OUTPUT_MARK						65536

/** @internal @brief The room of the output for what a session writes by itself (alerts, key updates, tickets): 2^12. */
#define TLS_OUTPUT_CONTROL_ROOM				4096

/** @internal @brief The most blocks of the output of a connection: a session that needs more fails. */
#define TLS_BLOCKS_MAX						8

/** @internal @brief The most bytes that the output of a connection can hold. */
#define TLS_OUTPUT_MAX_SIZE					(TLS_BLOCKS_MAX * TLS_BLOCK_SIZE)

/**
 * @internal
 * @brief The most bytes that the first flight of a cerver can take: its handshake writes it whole before any of
 * it is sent, so it has to fit in the output with room for a record.
 */
#define TLS_FLIGHT_MAX_SIZE					(TLS_OUTPUT_MAX_SIZE - TLS_BLOCK_SIZE)

/** @internal @brief The most bytes of an answer of OCSP that a cerver staples to its certificate: 2^13. */
#define TLS_OCSP_STAPLE_MAX_SIZE			8192

/** @internal @brief The most bytes that are given to a connection at once, the largest read of a socket: 2^16. */
#define TLS_INPUT_READ_SIZE					65536

/** @internal @brief The most bytes that the input of a connection keeps: a read of a socket and a record. */
#define TLS_INPUT_MAX_SIZE					(TLS_INPUT_READ_SIZE + TLS_BLOCK_SIZE)

/** @internal @brief The name of HTTP/2 in the protocols of a handshake (ALPN). */
#define TLS_ALPN_HTTP2						"h2"
/** @internal @brief The size of what identifies the sessions of a context, with its NUL: 2^5. */
#define TLS_SESSION_CONTEXT_SIZE			32
/** @internal @brief The size of the name of the listener of a TLS in the logs: 2^5. */
#define CERVER_TLS_LABEL_SIZE				32

/** @internal @brief The protocol of ALPN of HTTP/1.1. */
#define TLS_ALPN_HTTP1						"http/1.1"

/** @internal @brief The size of the reason of an error of a context. */
#define TLS_ERROR_SIZE						512

/** @internal @brief The size of a destination of a client: a host, `:` and a port. */
#define TLS_DESTINATION_SIZE				320

/**
 * @internal
 * @brief A certificate and its key, as their paths or URIs.
 */
typedef struct TlsCertificatePaths {

	/** @internal @brief The PEM file of the certificate and its chain. */
	char *chain;
	/** @internal @brief The PEM file of the key, or its URI in a key store. */
	char *key;

} TlsCertificatePaths;

/**
 * @internal
 * @brief The settings of TLS (see tls_settings_create ()).
 */
struct TlsSettings {

	/** @internal @brief The certificates of a cerver, the first one is the default. */
	TlsCertificatePaths *certificates;
	/** @internal @brief How many certificates. */
	size_t n_certificates;

	/** @internal @brief The certificate that a client presents, empty without one. */
	TlsCertificatePaths client_certificate;

	/** @internal @brief The name of the key store of the provider, NULL without one. */
	char *key_store_name;
	/** @internal @brief Its properties, NULL without them. */
	char *key_store_properties;

	/** @internal @brief The oldest version. */
	TlsVersion min_version;

	/** @internal @brief The ciphers of TLS 1.2 by their IANA names, NULL for the default. */
	char *ciphers12;
	/** @internal @brief The ciphers of TLS 1.3 by their IANA names, NULL for the default. */
	char *ciphers13;
	/** @internal @brief The groups, NULL for the default. */
	char *groups;
	/** @internal @brief The application protocols separated by `,`, NULL without them. */
	char *alpn;

	/** @internal @brief The PEM file of the trusted authorities, NULL for the store of the system. */
	char *ca_file;
	/** @internal @brief The folder of the trusted authorities, NULL without one. */
	char *ca_path;

	/** @internal @brief What a cerver asks of the certificates of its clients. */
	TlsClientVerify client_verify;

	/** @internal @brief The name that a client asks for, NULL for its host. */
	char *server_name;

	/** @internal @brief The session tickets. */
	bool tickets;
	/** @internal @brief The file of shared keys of the tickets, NULL for the keys of cerver. */
	char *ticket_keys_file;

	/** @internal @brief The most bytes of early data, 0 without it. */
	u32 early_data;

	/** @internal @brief The OCSP stapling. */
	bool ocsp_stapling;
	/** @internal @brief The URL of the responder, NULL for the one of the certificate. */
	char *ocsp_responder;

	/** @internal @brief The deadline of a handshake. */
	unsigned int handshake_timeout_milliseconds;
	/** @internal @brief The threads of the handshakes of a cerver that is not a web one. */
	unsigned int handshake_threads;

	/**
	 * @internal
	 * @brief What identifies the sessions of a listener with its own TLS, empty for the ones of its cerver.
	 */
	char session_context[TLS_SESSION_CONTEXT_SIZE];

};

/**
 * @internal
 * @brief The stats of TLS of a cerver or a client, written with __atomic.
 */
typedef struct TlsCounters {

	/** @internal @brief The values. */
	TlsStats stats;

} TlsCounters;

#pragma region blocks

/**
 * @internal
 * @brief The records that a connection received and that its session has not read, from start to end.
 *
 * Its memory is asked for when the first bytes are kept and released when the last ones are read: a connection
 * that waits holds none.
 */
typedef struct TlsInput {

	/** @internal @brief The bytes, NULL without them. */
	u8 *bytes;
	/** @internal @brief The first byte that waits. */
	size_t start;
	/** @internal @brief One past the last byte that waits. */
	size_t end;
	/** @internal @brief The size of bytes. */
	size_t capacity;

} TlsInput;

/**
 * @internal
 * @brief A block of the output of a connection: its memory never moves, so a send can have its bytes while more
 * are written after them.
 */
typedef struct TlsBlock {

	/** @internal @brief The next block, NULL in the last one. */
	struct TlsBlock *next;
	/** @internal @brief The bytes that were written to the block. */
	u32 length;
	/** @internal @brief The bytes of the block that were already sent. */
	u32 offset;
	/** @internal @brief The plaintext bytes of the records that end in the block and were not counted as sent. */
	u32 plain;
	/** @internal @brief A send has bytes of the block: it is not released until tls_output_sent (). */
	bool lent;
	/** @internal @brief The bytes. */
	char data[TLS_BLOCK_SIZE];

} TlsBlock;

/**
 * @internal
 * @brief The records that a session wrote and that were not sent yet, a list of blocks.
 */
typedef struct TlsOutput {

	/** @internal @brief The first block, the one that is sent; NULL without blocks. */
	TlsBlock *head;
	/** @internal @brief The last block, the one that is written. */
	TlsBlock *tail;
	/** @internal @brief How many blocks it has. */
	unsigned int n_blocks;
	/** @internal @brief The bytes that wait to be sent in all the blocks. */
	size_t waiting;
	/** @internal @brief A block was not allocated or the output passed #TLS_BLOCKS_MAX: bytes of a record were lost. */
	bool failed;

} TlsOutput;

/**
 * @internal
 * @brief Keeps bytes at the end of an input.
 *
 * @param[in,out] input the input
 * @param[in] data the bytes
 * @param[in] length how many, it can be 0
 * @return true when they were kept; false without memory or when the input would pass #TLS_INPUT_MAX_SIZE, and the
 * input is not changed
 */
CERVER_PRIVATE bool tls_input_append (TlsInput *input, const void *data, const size_t length);

/**
 * @internal
 * @brief Takes bytes from the start of an input; the memory of an input that is left empty is released.
 *
 * @param[in,out] input the input
 * @param[out] buffer where they are copied
 * @param[in] size the most bytes to take
 * @return the bytes that were taken, 0 when the input is empty
 */
CERVER_PRIVATE size_t tls_input_take (TlsInput *input, void *buffer, const size_t size);

/**
 * @internal
 * @brief Returns the bytes that wait in an input.
 *
 * @param[in] input the input
 * @return the bytes
 */
CERVER_PRIVATE size_t tls_input_waiting (const TlsInput *input);

/**
 * @internal
 * @brief Releases the memory of an input and leaves it empty.
 *
 * @param[in,out] input the input
 */
CERVER_PRIVATE void tls_input_clear (TlsInput *input);

/**
 * @internal
 * @brief Writes bytes at the end of an output, in its last block and in new ones.
 *
 * @param[in,out] output the output
 * @param[in] data the bytes
 * @param[in] length how many
 * @return true when all were written; false without memory or past #TLS_BLOCKS_MAX: the output is marked as
 * failed, and what was written of these bytes stays
 */
CERVER_PRIVATE bool tls_output_append (TlsOutput *output, const void *data, const size_t length);

/**
 * @internal
 * @brief Adds plaintext bytes to the last block of an output: the ones of the record that was just written.
 *
 * @param[in,out] output the output, with at least one block
 * @param[in] plain the plaintext bytes
 */
CERVER_PRIVATE void tls_output_plain_add (TlsOutput *output, const size_t plain);

/**
 * @internal
 * @brief Returns the next bytes to send and lends their block: it is not released until tls_output_sent ().
 *
 * @param[in,out] output the output
 * @param[out] length how many bytes, 0 without them
 * @return the bytes, NULL when nothing waits; they do not move while they are lent
 * @warning Called again before tls_output_sent (), it returns the same bytes, and maybe more after them.
 */
CERVER_PRIVATE const char *tls_output_peek (TlsOutput *output, size_t *length);

/**
 * @internal
 * @brief Takes the bytes that were sent out of an output: the ones at the start of the block that was lent.
 *
 * @param[in,out] output the output
 * @param[in] sent the bytes that the socket took, at most the ones that tls_output_peek () gave
 * @return the plaintext bytes whose records were sent whole with these bytes
 */
CERVER_PRIVATE size_t tls_output_sent (TlsOutput *output, const size_t sent);

/**
 * @internal
 * @brief Releases the blocks of an output and leaves it empty, also a block that is lent.
 *
 * @param[in,out] output the output
 * @warning Only when no send has its bytes: after the socket was closed and its operations ended.
 */
CERVER_PRIVATE void tls_output_clear (TlsOutput *output);

#pragma endregion

#pragma region connection

/**
 * @internal
 * @brief The messages of the handshake that a cerver takes in a row after it ended, without bytes of the application
 * between them (the KeyUpdate of TLS 1.3): 2^5. One more fails the session, a client that updates its keys as it
 * sends its bytes never gets there.
 */
#define TLS_CONTROL_MESSAGES_MAX			32

/**
 * @internal
 * @brief The TLS of a connection: its session, the records that wait to be decrypted and the ones that wait to be
 * sent.
 *
 * It never touches a socket: its owner gives it what the socket had (tls_connection_feed ()) and sends what it
 * wrote (tls_connection_output_peek ()). It has no lock: one thread uses it at a time.
 */
struct _TlsConnection {

	/** @internal @brief The session of the provider. */
	CryptoTlsSession *session;

	/** @internal @brief True in a cerver. */
	bool server;

	/** @internal @brief The records that were received and not decrypted yet. */
	TlsInput input;
	/** @internal @brief The socket ended: no more records will be given. */
	bool input_ended;

	/** @internal @brief The records that were encrypted and not sent yet. */
	TlsOutput output;

	/** @internal @brief The early data that was read in the handshake and not taken yet. */
	TlsInput early;
	/** @internal @brief The client sent early data and the cerver took it. */
	bool early_data;
	/** @internal @brief The early data was read: always in a client, in a cerver once the client sent it all. */
	bool early_ended;

	/** @internal @brief The handshake ended. */
	bool established;
	/** @internal @brief The peer sent its close_notify. */
	bool received_close;
	/** @internal @brief The peer ended without its close_notify. */
	bool truncated;
	/** @internal @brief The close_notify was written. */
	bool sent_close;
	/** @internal @brief The session failed, nothing more can be read or written. */
	bool failed;
	/** @internal @brief Why the handshake failed, #TLS_FAILURE_NONE when it did not. */
	TlsFailure failure;

	/**
	 * @internal @brief In a cerver, the messages of the handshake that came after it since the last bytes of the
	 * application, see #TLS_CONTROL_MESSAGES_MAX.
	 */
	unsigned int control_messages;

	/** @internal @brief The certificate of the peer, made when it is asked for. */
	TlsCertificate *peer;
	/** @internal @brief The certificate of the peer was already asked for. */
	bool peer_checked;

	/** @internal @brief The counters to update, NULL without them. */
	TlsCounters *counters;
	/** @internal @brief The bytes of the connection that the counter of the held bytes has. */
	size_t held_counted;

};

/** @internal @brief The TLS of a connection, see struct _TlsConnection. */
typedef struct _TlsConnection TlsConnection;

/**
 * @internal
 * @brief The X-macro table of what a step of a connection asks its owner for: the number and the name of each one.
 */
#define TLS_STEP_MAP(XX)			\
	XX(0,	DONE)					\
	XX(1,	READ)					\
	XX(2,	WRITE)					\
	XX(3,	CLOSED)					\
	XX(4,	TRUNCATED)				\
	XX(5,	FAILED)					\
	XX(6,	AGAIN)

/**
 * @internal
 * @brief What a step of a connection asks its owner for, one `TLS_STEP_<name>` for each row of #TLS_STEP_MAP.
 *
 * DONE: the step ended. READ: it needs more records of the peer. WRITE: its output passed #TLS_OUTPUT_MARK, it
 * goes on once bytes are sent. CLOSED: the peer ended with its close_notify. TRUNCATED: the peer ended without it
 * (RFC 8446 section 6.1). FAILED: the session failed, in a handshake its reason was counted. AGAIN: a read took a
 * record without plaintext and the connection still has bytes: the owner reads again when it wants, and never waits
 * for its socket first, that can have nothing more to give.
 */
typedef enum TlsStep {

	#define XX(num, name) TLS_STEP_##name = num,
	TLS_STEP_MAP (XX)
	#undef XX

} TlsStep;

/**
 * @internal
 * @brief Makes the TLS of a connection, before its handshake.
 *
 * @param[in,out] context the context, the connection takes a reference
 * @param[in] server true in a cerver
 * @param[in] server_name the name that a client asks for and verifies, NULL in a cerver
 * @param[in] destination the destination of a client for its cache of sessions (host, `:` and port), NULL in a cerver
 * @param[in] counters the counters to update, NULL without them; they must outlive the connection
 * @return the TLS, NULL without memory
 */
CERVER_PRIVATE TlsConnection *tls_connection_create (
	CryptoTlsContext *context, const bool server,
	const char *server_name, const char *destination, TlsCounters *counters
);

/**
 * @internal
 * @brief Deletes the TLS of a connection.
 *
 * @param[in] connection_ptr the TLS of a connection, it can be NULL
 * @warning Only when no send has bytes of its output.
 */
CERVER_PRIVATE void tls_connection_delete (void *connection_ptr);

/**
 * @internal
 * @brief Gives a connection the bytes that its socket had; they are copied, the caller keeps its buffer.
 *
 * @param[in,out] connection the connection
 * @param[in] data the bytes
 * @param[in] length how many, at most #TLS_INPUT_READ_SIZE
 * @return true when they were kept; false without memory or when the connection already keeps
 * #TLS_INPUT_MAX_SIZE: the session failed
 * @note A caller that reads what the connection has (tls_connection_read ()) until it asks for more before it
 * reads its socket again never keeps more than a read and a record.
 */
CERVER_PRIVATE bool tls_connection_feed (TlsConnection *connection, const void *data, const size_t length);

/**
 * @internal
 * @brief Tells a connection that its socket ended: no more bytes will be given.
 *
 * @param[in,out] connection the connection
 */
CERVER_PRIVATE void tls_connection_feed_end (TlsConnection *connection);

/**
 * @internal
 * @brief Advances the handshake with the bytes that the connection has; it never waits.
 *
 * @param[in,out] connection the connection
 * @retval TLS_STEP_DONE the handshake ended; what it wrote can still wait in the output
 * @retval TLS_STEP_READ it needs more records of the peer
 * @retval TLS_STEP_FAILED it failed, also when the peer ended; its reason was counted and is in the connection
 */
CERVER_PRIVATE TlsStep tls_connection_handshake (TlsConnection *connection);

/**
 * @internal
 * @brief Returns why the handshake of a connection failed.
 *
 * @param[in] connection the connection
 * @return the reason, #TLS_FAILURE_NONE when it did not fail
 */
CERVER_PRIVATE TlsFailure tls_connection_failure (const TlsConnection *connection);

/**
 * @internal
 * @brief Sets the reason of a handshake that its owner ends (its deadline, its socket) and counts it, once.
 *
 * @param[in,out] connection the connection, in its handshake
 * @param[in] failure the reason
 */
CERVER_PRIVATE void tls_connection_handshake_fail (TlsConnection *connection, const TlsFailure failure);

/**
 * @internal
 * @brief Decrypts bytes that the connection has: first its early data, then its records.
 *
 * @param[in,out] connection the connection, after its handshake
 * @param[out] buffer where the plaintext is written
 * @param[in] size the size of buffer
 * @param[out] read the bytes that were written, more than 0 only with TLS_STEP_DONE
 * @retval TLS_STEP_DONE bytes were read
 * @retval TLS_STEP_READ it has no whole record: it needs more bytes of the peer
 * @retval TLS_STEP_AGAIN a record without plaintext was taken, and more bytes wait to be read
 * @retval TLS_STEP_CLOSED the peer sent its close_notify
 * @retval TLS_STEP_TRUNCATED the socket ended without the close_notify of the peer
 * @retval TLS_STEP_FAILED the session failed
 */
CERVER_PRIVATE TlsStep tls_connection_read (
	TlsConnection *connection, void *buffer, const size_t size, size_t *read
);

/**
 * @internal
 * @brief Encrypts bytes into the output of the connection, at most one record (#TLS_RECORD_PLAINTEXT_SIZE).
 *
 * @param[in,out] connection the connection, after its handshake
 * @param[in] data the plaintext
 * @param[in] size how many bytes, more than 0
 * @param[out] written the bytes that were encrypted, more than 0 only with TLS_STEP_DONE
 * @retval TLS_STEP_DONE bytes were encrypted
 * @retval TLS_STEP_WRITE more than #TLS_OUTPUT_MARK bytes wait in the output: nothing was encrypted
 * @retval TLS_STEP_FAILED the session failed or its close_notify was already written
 */
CERVER_PRIVATE TlsStep tls_connection_write (
	TlsConnection *connection, const void *data, const size_t size, size_t *written
);

/**
 * @internal
 * @brief Writes the close_notify of the connection into its output, once.
 *
 * @param[in,out] connection the connection
 * @retval TLS_STEP_DONE it was written, now or before
 * @retval TLS_STEP_FAILED the session failed, nothing was written
 */
CERVER_PRIVATE TlsStep tls_connection_close (TlsConnection *connection);

/**
 * @internal
 * @brief Returns the next bytes to send, see tls_output_peek ().
 *
 * @param[in,out] connection the connection
 * @param[out] length how many bytes
 * @return the bytes, NULL when nothing waits
 */
CERVER_PRIVATE const char *tls_connection_output_peek (TlsConnection *connection, size_t *length);

/**
 * @internal
 * @brief Takes the bytes that were sent out of the output, see tls_output_sent ().
 *
 * @param[in,out] connection the connection
 * @param[in] sent the bytes that the socket took
 * @return the plaintext bytes whose records were sent whole with these bytes
 */
CERVER_PRIVATE size_t tls_connection_output_sent (TlsConnection *connection, const size_t sent);

/**
 * @internal
 * @brief Returns the bytes that wait to be sent.
 *
 * @param[in] connection the connection
 * @return the bytes
 */
CERVER_PRIVATE size_t tls_connection_output_waiting (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns the bytes that the connection holds: the records that wait to be decrypted and to be sent.
 *
 * @param[in] connection the connection
 * @return the bytes
 */
CERVER_PRIVATE size_t tls_connection_held (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns whether a read would give something without more bytes of the socket: early data, decrypted
 * bytes, bytes that wait in the input or the end of the peer.
 *
 * @param[in] connection the connection
 * @return true when tls_connection_read () is worth a call
 */
CERVER_PRIVATE bool tls_connection_pending (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns whether the handshake of the connection ended.
 *
 * @param[in] connection the connection
 * @return true after its handshake
 */
CERVER_PRIVATE bool tls_connection_established (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns the certificate that the peer presented, made the first time that it is asked for.
 *
 * @param[in,out] connection the connection, after its handshake
 * @return the certificate, owned by the connection; NULL when the peer presented none or without memory
 */
CERVER_PRIVATE TlsCertificate *tls_connection_peer_certificate (TlsConnection *connection);

/**
 * @internal
 * @brief Returns the name that the client asked for (SNI).
 *
 * @param[in] connection the connection, after its handshake
 * @return the name, owned by the session; NULL without one
 */
CERVER_PRIVATE const char *tls_connection_server_name (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns whether the certificate that the cerver showed in the handshake has a name.
 *
 * @param[in] connection the connection of a cerver, after its handshake
 * @param[in] name the name of a host, without a port
 * @return true when it has it, exactly or by a wildcard of one level
 */
CERVER_PRIVATE bool tls_connection_covers (const TlsConnection *connection, const char *name);

/**
 * @internal
 * @brief Returns whether the handshake chose an application protocol.
 *
 * @param[in] connection the connection, after its handshake
 * @param[in] protocol the protocol, like `h2`
 * @return true when ALPN chose it
 */
CERVER_PRIVATE bool tls_connection_alpn_is (const TlsConnection *connection, const char *protocol);

/**
 * @internal
 * @brief Returns whether a client chose no application protocol of a cerver that offers HTTP/2 and not HTTP/1.1: it
 * would be served one that the settings of the cerver left out. It is counted in the stats.
 *
 * @param[in] connection the connection of a cerver, after its handshake
 * @return true when the connection can not go on
 */
CERVER_PRIVATE bool tls_connection_alpn_is_missing (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns the version of TLS of the connection.
 *
 * @param[in] connection the connection, after its handshake
 * @return the version, #TLS_VERSION_NONE before the handshake ends
 */
CERVER_PRIVATE TlsVersion tls_connection_version (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns whether the cerver took the early data of the client.
 *
 * @param[in] connection the connection
 * @return true when what tls_connection_read () gave first was early data
 */
CERVER_PRIVATE bool tls_connection_early_data (const TlsConnection *connection);

/**
 * @internal
 * @brief Returns how many bytes of early data tls_connection_read () did not give yet: right after the handshake,
 * all the ones that the cerver took.
 *
 * @param[in] connection the connection
 * @return the bytes, 0 without early data
 */
CERVER_PRIVATE size_t tls_connection_early_size (const TlsConnection *connection);

/**
 * @internal
 * @brief For the provider: takes records that the connection received, as its session reads them.
 *
 * @param[in,out] connection the connection
 * @param[out] buffer where they are copied
 * @param[in] size the most bytes to take
 * @return the bytes that were taken, 0 when none wait
 */
CERVER_HIDDEN size_t tls_connection_input_take (TlsConnection *connection, void *buffer, const size_t size);

/**
 * @internal
 * @brief For the provider: keeps records that the session wrote, to be sent.
 *
 * @param[in,out] connection the connection
 * @param[in] data the bytes
 * @param[in] size how many
 * @return true when they were kept; false when the output failed, and the session fails with it
 */
CERVER_HIDDEN bool tls_connection_output_append (TlsConnection *connection, const void *data, const size_t size);

#pragma endregion

#pragma region settings

/**
 * @internal
 * @brief Adds to a counter of TLS.
 *
 * @param[in,out] counter the counter
 * @param[in] value what is added
 */
CERVER_HIDDEN void tls_counter_add (u64 *counter, const u64 value);

/**
 * @internal
 * @brief Subtracts from a counter of TLS.
 *
 * @param[in,out] counter the counter
 * @param[in] value what is subtracted
 */
CERVER_HIDDEN void tls_counter_subtract (u64 *counter, const u64 value);

/**
 * @internal
 * @brief Copies the counters of TLS into the stats.
 *
 * @param[in] counters the counters
 * @param[out] stats the stats
 */
CERVER_PRIVATE void tls_counters_copy (const TlsCounters *counters, TlsStats *stats);

/**
 * @internal
 * @brief Returns whether a key of the settings is an URI of a key store: it starts with a scheme of two or more
 * letters and `:`, like `pkcs11:`.
 *
 * @param[in] key the key, it can be NULL
 * @return true for an URI, false for a path
 */
CERVER_PRIVATE bool tls_settings_key_is_uri (const char *key);

/**
 * @internal
 * @brief Writes the application protocols of the settings in the form of ALPN: each one after its size in a byte.
 *
 * @param[in] protocols the protocols separated by `,`
 * @param[out] wire where they are written
 * @param[in] wire_size the size of wire
 * @return the bytes that were written, 0 when a protocol is empty or too long or they do not fit
 */
CERVER_HIDDEN size_t tls_settings_alpn_wire (const char *protocols, u8 *wire, const size_t wire_size);

/**
 * @internal
 * @brief Deletes the certificate of a peer.
 *
 * @param[in] certificate_ptr the certificate, it can be NULL
 */
CERVER_HIDDEN void tls_certificate_delete (void *certificate_ptr);

/**
 * @internal
 * @brief Copies the settings: the cerver keeps the ones that it started with.
 *
 * @param[in] settings the settings
 * @return a new copy, deleted with tls_settings_delete (); NULL without memory
 */
CERVER_PRIVATE TlsSettings *tls_settings_clone (const TlsSettings *settings);

#pragma endregion

#pragma region cerver

struct _Cerver;
struct _Connection;

/**
 * @internal
 * @brief The TLS of a cerver or of one of its listeners: its settings, its current context and the thread of its maintenance (the reloads,
 * the OCSP answers, the rotation of the keys of the tickets).
 *
 * Who owns what: the cerver owns the CerverTls (cerver_set_tls () to cerver_delete ()); the CerverTls owns its
 * settings and one reference to its current context; each connection owns a reference to the context that it was
 * created with, taken with cerver_tls_context_get () and given to tls_connection_create (), so a reload never ends
 * the certificates of a connection that is alive. The counters live as long as the CerverTls: a connection keeps
 * a pointer to them, so every connection ends before the cerver is deleted.
 */
typedef struct _CerverTls {

	/**
	 * @internal
	 * @brief The listener that it belongs to, as the logs write it after the name of the cerver; empty for the one of
	 * the cerver.
	 */
	char label[CERVER_TLS_LABEL_SIZE];

	/** @internal @brief The settings that the application gave, owned; they can change until the cerver starts. */
	TlsSettings *settings;
	/**
	 * @internal
	 * @brief The copy of the settings that cerver_start () made, with the protocols of the cerver: the one that the
	 * contexts, the reloads and the connections use. NULL before the start. Never written after it.
	 */
	TlsSettings *frozen;

	/** @internal @brief Guards the context while it is replaced. */
	pthread_mutex_t mutex;
	/**
	 * @internal
	 * @brief Only one reload reads the files at a time, so one that started before never replaces the certificates
	 * of a later one. No handshake waits for it, and it is not held while an OCSP responder is asked.
	 */
	pthread_mutex_t reload_mutex;
	/** @internal @brief The context of the new connections. */
	CryptoTlsContext *context;

	/** @internal @brief The counters. */
	TlsCounters counters;

	/** @internal @brief The signal that reloads the certificates, 0 without one. */
	int reload_signal;
	/** @internal @brief The files are watched to reload them. */
	bool reload_watch;
	/** @internal @brief The milliseconds that the watch waits for the files to settle. */
	unsigned int reload_debounce_milliseconds;

	/** @internal @brief The thread of the maintenance. */
	pthread_t maintenance;
	/** @internal @brief The thread of the maintenance is running. */
	bool maintenance_running;
	/** @internal @brief The eventfd that wakes the maintenance: a signal or the stop. */
	int wake_fd;
	/** @internal @brief The eventfd that tells the maintenance that a reload failed, so it waits for its retry. */
	int retry_fd;
	/** @internal @brief A reload failed and is tried again; with the two that follow, guarded by the mutex. */
	bool retry_pending;
	/** @internal @brief The milliseconds of the wait of the retry, that double each time that it fails. */
	unsigned int retry_wait_milliseconds;
	/** @internal @brief When the retry runs, in the milliseconds of the monotonic clock. */
	i64 retry_at;
	/**
	 * @internal @brief When the OCSP answers of the current context are asked for again, in the seconds of the wall
	 * clock, 0 without them. Guarded by the mutex.
	 */
	time_t ocsp_at;
	/** @internal @brief The maintenance must end; read and written with __atomic. */
	bool stopping;
	/**
	 * @internal @brief The cerver started with it and has not ended it: its maintenance runs, it can be reloaded
	 * and it can not be replaced. Guarded by the mutex.
	 */
	bool started;
	/**
	 * @internal @brief The reloads that the application asked for and that still run: the end waits for them.
	 * Guarded by the mutex.
	 */
	unsigned int reloads_running;
	/** @internal @brief The last of those reloads ended. */
	pthread_cond_t reloads_ended;

	/** @internal @brief What the layer of the handshakes of a cerver that is not a web one keeps, owned by it. */
	void *handshakes;

} CerverTls;

/**
 * @internal
 * @brief Deletes the TLS of a cerver.
 *
 * @param[in] tls_ptr the CerverTls, it can be NULL
 */
CERVER_HIDDEN void cerver_tls_delete (void *tls_ptr);

/**
 * @internal
 * @brief Whether a cerver or one of its listeners has a TLS.
 *
 * @param[in] cerver the cerver
 * @return true with one of them
 */
CERVER_HIDDEN bool cerver_tls_any (const struct _Cerver *cerver);

/**
 * @internal
 * @brief Whether the connections of a cerver are served with its TLS: the ones of a web cerver in its event loops.
 * A cerver of another type, a web cerver with another handler type and a cerver with admins would take connections
 * in plaintext; the reason is logged.
 *
 * @param[in] cerver a cerver with TLS
 * @return true when every connection of the cerver uses its TLS
 */
CERVER_PRIVATE bool cerver_tls_is_served (const struct _Cerver *cerver);

/**
 * @internal
 * @brief Starts the TLS of a cerver and the ones of its listeners: copies their settings, loads their certificates
 * and starts their maintenance.
 *
 * @param[in,out] cerver a cerver with TLS
 * @retval 0 started
 * @retval 1 the certificates or the settings are not valid (the reason is logged), or a thread was not created; none
 * of them is left running
 */
CERVER_PRIVATE u8 cerver_tls_start (struct _Cerver *cerver);

/**
 * @internal
 * @brief Ends the maintenance of the TLS of a cerver and of the ones of its listeners; their contexts stay for the
 * connections that are alive.
 *
 * @param[in,out] cerver a cerver, without TLS it does nothing
 * @warning It waits, without a limit, for the reloads that run: what they take to read their files and to ask
 * their OCSP responder.
 */
CERVER_PRIVATE void cerver_tls_end (struct _Cerver *cerver);

/**
 * @internal
 * @brief Returns the TLS that a connection of a cerver uses: the only place that decides it.
 *
 * @param[in] cerver the cerver
 * @param[in] connection the connection, accepted by the cerver
 * @return the TLS, NULL when the connection is a plain one
 */
CERVER_HIDDEN CerverTls *cerver_connection_tls (
	const struct _Cerver *cerver, const struct _Connection *connection
);

/**
 * @internal
 * @brief Returns the context of the new connections of a cerver, with a reference for the caller.
 *
 * @param[in,out] tls the TLS of a cerver that started
 * @return the context, released with cerver_crypto_provider_tls_context_release (); NULL before the start
 */
CERVER_PRIVATE CryptoTlsContext *cerver_tls_context_get (CerverTls *tls);

/**
 * @internal
 * @brief Returns the settings that a cerver started with: its copy, that never changes while it runs.
 *
 * @param[in] tls the TLS of a cerver that started
 * @return the settings, owned by the cerver; NULL before the start
 */
CERVER_PRIVATE const TlsSettings *cerver_tls_settings (const CerverTls *tls);

/**
 * @internal
 * @brief Returns the counters of the TLS of a cerver, for its connections.
 *
 * @param[in,out] tls the TLS of a cerver
 * @return the counters, that live as long as the cerver
 */
CERVER_HIDDEN TlsCounters *cerver_tls_counters (CerverTls *tls);

/**
 * @internal
 * @brief Counts a connection that was closed before its handshake.
 *
 * @param[in,out] tls the TLS of a cerver
 */
CERVER_HIDDEN void cerver_tls_reject (CerverTls *tls);

/**
 * @internal
 * @brief Returns the TLS of a cerver, for the tests.
 *
 * @param[in] cerver the cerver
 * @return its TLS, NULL without it
 */
CERVER_PRIVATE CerverTls *cerver_tls_of (const struct _Cerver *cerver);

/**
 * @internal
 * @brief Returns the TLS that a listener uses: its own or the one of its cerver.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the listener
 * @return the TLS, NULL when the listener does not use it or does not exist
 */
CERVER_PRIVATE CerverTls *cerver_listener_tls (const struct _Cerver *cerver, const u32 listener_id);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
