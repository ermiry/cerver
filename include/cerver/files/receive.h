/**
 * @file cerver/files/receive.h
 * @brief How a file that is sent after its packet is received and saved.
 */

#ifndef _CERVER_FILES_RECEIVE_H_
#define _CERVER_FILES_RECEIVE_H_

#include "cerver/config.h"

#include "cerver/files/files.h"
#include "cerver/files/send.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup files_receive Receive
 * @ingroup files
 * @brief Receiving a file.
 * @{
 */

/**
 * @brief How many names an uploaded file tries, each one with another random number, while the one before already
 * exists.
 * @since 1.9.5
 */
#define FILE_RECEIVE_NAME_ATTEMPTS			8

/**
 * @brief The random number of the name of an uploaded file goes from 0 to this value.
 * @since 1.9.5
 */
#define FILE_RECEIVE_NAME_RANDOM_MAX		1000

/**
 * @brief Saves a file in a new path: first the bytes that came with its packet, then the rest of the file from
 * the connection.
 *
 * @param[in] client the client of the connection
 * @param[in] connection the connection
 * @param[in] file_header the header of the file, with its length
 * @param[in] file_data the first bytes of the file that came in the buffer of the packet, it can be NULL
 * @param[in] file_data_len the bytes of file_data, the ones beyond the length of the file are not used
 * @param[in,out] saved_filename the path where the file is saved, allocated with malloc (); on error it is
 * released and set to NULL
 * @retval 0 the whole file was saved
 * @retval 1 the file could not be opened, written or received; a file that was opened is removed, so no partial
 * file is left in its path
 * @note The next bytes of the file are waited for with poll () up to 4 timeouts of the socket (its SO_RCVTIMEO;
 * the 5 seconds of #CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT when it has none, like the socket of a cerver that polls),
 * and never for more than INT_MAX milliseconds. The wait starts again with every byte of the file.
 * @note It is called in the thread that receives from the connection: it changes the state of its receive handle.
 * @warning A file that was opened and fails with bytes still to come ends its connection with
 * connection_drop_request (), and what the connection already received is discarded: those bytes would be read as
 * packets. A path that could not be opened leaves the connection as it was, so its caller can try another one: a
 * caller that does not must end the connection itself.
 * @warning The path is opened with O_EXCL: a path that already exists is not opened, it is left as it was and the
 * call returns 1 (before the 1.9.5 it was opened with O_TRUNC and overwritten).
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 file_receive_actual (
	struct _Client *client, struct _Connection *connection,
	FileHeader *file_header,
	const char *file_data, size_t file_data_len,
	char **saved_filename
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
