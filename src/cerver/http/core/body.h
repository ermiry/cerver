/**
 * @file http/core/body.h
 * @internal
 * @brief The bytes of the body of a request between its event loop and a thread that waits for them. Never installed.
 */

#ifndef _CERVER_HTTP_CORE_BODY_H_
#define _CERVER_HTTP_CORE_BODY_H_

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief The bytes that wait for the thread before the loop stops reading its client; the piece that goes over it is
 * kept too.
 *
 * @since 3.0b-36
 */
#define HTTP_BODY_READER_SIZE				(1 << 16)

/**
 * @internal
 * @brief The bytes that are left when the loop reads its client again.
 *
 * @since 3.0b-36
 */
#define HTTP_BODY_READER_RESUME				(1 << 15)

/** @internal @brief What a thread reads the body of a request from. */
struct HttpBodyReader;

/**
 * @internal
 * @brief Releases a reader that no thread uses anymore.
 *
 * @param[in] reader the reader, it can be NULL
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_body_reader_delete (struct HttpBodyReader *reader);

#ifdef __cplusplus
}
#endif

#endif
