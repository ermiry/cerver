/**
 * @file http/core/secure.h
 * @internal
 * @brief What the transport of TLS of a connection of an event loop does with its output and its TLS, without
 * its connection: where the next plaintext byte to encrypt is, the encryption of its parts and the bytes that left.
 *
 * The part of the transport that changes the state of a connection is in http/core/connection.c.
 */

#ifndef _CERVER_HTTP_SECURE_H_
#define _CERVER_HTTP_SECURE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/connection.h"

#include "cerver/tls/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief A file ended before the bytes that its part has left (http_secure_fill ()): never an errno. */
#define HTTP_SECURE_FILE_SHORT				-1

/**
 * @internal
 * @brief Returns the bytes that a part of an output has left to send: its own and the ones of its file.
 *
 * @param[in] output the part
 * @return the bytes, 0 for a part that was sent whole or that never had any
 */
CERVER_PRIVATE size_t http_secure_part_left (const HttpConnectionOutput *output);

/**
 * @internal
 * @brief Finds where the next plaintext byte to encrypt is: what was encrypted and not sent yet is always the
 * start of what the output has left, so it is found from its head.
 *
 * @param[in] head the first part of the output, it can be NULL
 * @param[in] unsent the plaintext bytes that were encrypted and not counted as sent
 * @param[out] done how many of the bytes that the part has left were already encrypted
 * @return the part, NULL when all the output was encrypted; a part with nothing left is never returned
 */
CERVER_PRIVATE HttpConnectionOutput *http_secure_cipher_part (
	HttpConnectionOutput *head, const size_t unsent, size_t *done
);

/**
 * @internal
 * @brief Encrypts an output from where it was left, a record each time, while its TLS takes more
 * (#TLS_OUTPUT_MARK).
 *
 * The parts are not changed: what was encrypted is only counted in unsent, until it leaves
 * (http_secure_part_advance ()). The bytes of a file are read from its position (pread ()), never sent by the
 * kernel.
 *
 * @param[in,out] tls the TLS of the connection, after its handshake
 * @param[in] head the first part of the output, it can be NULL
 * @param[out] file_buffer where a record of a file is read, of #TLS_RECORD_PLAINTEXT_SIZE bytes
 * @param[in,out] unsent the plaintext bytes that were encrypted and not counted as sent
 * @param[out] whole true when no part is left to encrypt
 * @retval 0 on success, also when nothing was encrypted
 * @retval EPROTO the session failed, or its close_notify was already written
 * @retval HTTP_SECURE_FILE_SHORT a file ended before the bytes that its part has left; what was encrypted before
 * is counted in unsent
 * @retval other the errno of the read of a file
 */
CERVER_PRIVATE int http_secure_fill (
	TlsConnection *tls, HttpConnectionOutput *head, char *file_buffer, size_t *unsent, bool *whole
);

/**
 * @internal
 * @brief Counts plaintext bytes that left as sent in a part: its own bytes first, then the ones of its file.
 *
 * @param[in,out] output the part
 * @param[in] plain the plaintext bytes that left
 * @return the bytes that were of the part, at most the ones that it had left
 */
CERVER_PRIVATE size_t http_secure_part_advance (HttpConnectionOutput *output, const size_t plain);

/**
 * @internal
 * @brief Sends what a TLS has to its socket once, without waiting: what the socket does not take stays.
 *
 * @param[in,out] tls the TLS of the connection
 * @param[in] fd its socket
 * @warning Only when no send of the backend has a block of its output.
 */
CERVER_PRIVATE void http_secure_send_now (TlsConnection *tls, const int fd);

#ifdef __cplusplus
}
#endif

#endif
