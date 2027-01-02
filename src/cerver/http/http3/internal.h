#ifndef _CERVER_HTTP_HTTP3_INTERNAL_H_
#define _CERVER_HTTP_HTTP3_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/config.h"

#include "cerver/types/types.h"

#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/internal.h"

#include "cerver/http/parser/parser.h"

#include "cerver/quic/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

#pragma region errors

/** @internal @brief The errors of HTTP/3 (RFC 9114 section 8.1) and of QPACK (RFC 9204 section 6). */
#define HTTP3_ERROR_MAP(XX)									\
	XX(0x0000,	NONE)										\
	XX(0x0100,	NO_ERROR)									\
	XX(0x0101,	GENERAL_PROTOCOL_ERROR)						\
	XX(0x0102,	INTERNAL_ERROR)								\
	XX(0x0103,	STREAM_CREATION_ERROR)						\
	XX(0x0104,	CLOSED_CRITICAL_STREAM)						\
	XX(0x0105,	FRAME_UNEXPECTED)							\
	XX(0x0106,	FRAME_ERROR)								\
	XX(0x0107,	EXCESSIVE_LOAD)								\
	XX(0x0108,	ID_ERROR)									\
	XX(0x0109,	SETTINGS_ERROR)								\
	XX(0x010a,	MISSING_SETTINGS)							\
	XX(0x010b,	REQUEST_REJECTED)							\
	XX(0x010c,	REQUEST_CANCELLED)							\
	XX(0x010d,	REQUEST_INCOMPLETE)							\
	XX(0x010e,	MESSAGE_ERROR)								\
	XX(0x010f,	CONNECT_ERROR)								\
	XX(0x0110,	VERSION_FALLBACK)							\
	XX(0x0200,	QPACK_DECOMPRESSION_FAILED)					\
	XX(0x0201,	QPACK_ENCODER_STREAM_ERROR)					\
	XX(0x0202,	QPACK_DECODER_STREAM_ERROR)

/** @internal @brief An error of HTTP/3; HTTP3_ERROR_NONE is not one, and never leaves. */
typedef enum Http3Error {

	#define XX(num, name) HTTP3_ERROR_##name = num,
	HTTP3_ERROR_MAP (XX)
	#undef XX

} Http3Error;

#pragma endregion

#pragma region qpack

/** @internal @brief The entries of the static table (RFC 9204 appendix A). */
#define HTTP3_QPACK_STATIC_ENTRIES				99

/** @internal @brief The bytes before the fields of a section that uses no dynamic table. */
#define HTTP3_QPACK_PREFIX_SIZE					2

/** @internal @brief How a section of fields was decoded. */
typedef enum Http3QpackResult {

	/** @internal @brief Whole. */
	HTTP3_QPACK_RESULT_NONE			= 0,
	/** @internal @brief It is not one: the connection ends with QPACK_DECOMPRESSION_FAILED. */
	HTTP3_QPACK_RESULT_FAILED		= 1,
	/** @internal @brief Its fields are larger than the limit: only its request is answered. */
	HTTP3_QPACK_RESULT_SIZE			= 2,
	/** @internal @brief Without memory. */
	HTTP3_QPACK_RESULT_MEMORY		= 3,
	/** @internal @brief The handler stopped it. */
	HTTP3_QPACK_RESULT_HANDLER		= 4

} Http3QpackResult;

/**
 * @internal
 * @brief The memory where the strings of the sections are decoded, used again by each one.
 *
 * cerver does not offer a dynamic table (SETTINGS_QPACK_MAX_TABLE_CAPACITY is 0): a section never waits for another
 * stream, and a client can not make cerver keep anything of it.
 */
typedef struct Http3Qpack {

	/** @internal @brief The bytes. */
	u8 *bytes;
	/** @internal @brief How many. */
	size_t size;

} Http3Qpack;

/** @internal @brief The name and the value of an entry of the static table. @return 1 when there is none */
CERVER_PRIVATE u8 http3_qpack_static (const u64 index, Http2HpackField *field);

/** @internal @brief Decodes a whole section. @param[in] max_size the most that its fields take (RFC 9114 section 4.2.2) */
CERVER_PRIVATE Http3QpackResult http3_qpack_decode (
	Http3Qpack *qpack, const u8 *section, const size_t length, const size_t max_size,
	Http2HpackFieldHandler handler, void *data
);

/** @internal @brief Releases the memory of the strings. */
CERVER_PRIVATE void http3_qpack_end (Http3Qpack *qpack);

/** @internal @brief The most bytes that a field takes in a section. */
CERVER_PRIVATE size_t http3_qpack_field_bound (const Http2HpackField *field);

/** @internal @brief Writes what goes before the fields of a section. @return 1 when it does not fit */
CERVER_PRIVATE u8 http3_qpack_prefix_write (QuicWriter *writer);

/** @internal @brief Writes a field, its name in lower case. @return 1 when it does not fit: nothing was written */
CERVER_PRIVATE u8 http3_qpack_field_write (QuicWriter *writer, const Http2HpackField *field);

/** @internal @brief What is read of the stream of the encoder or the decoder of a client, in pieces of any size. */
typedef struct Http3QpackStream {

	/** @internal @brief The integer that is being read. */
	u64 value;
	/** @internal @brief Its bits that were read. */
	unsigned int shift;
	/** @internal @brief It has not ended. */
	bool inside;

} Http3QpackStream;

/** @internal @brief Reads the stream of the encoder of a client, that has no table to change. */
CERVER_PRIVATE Http3Error http3_qpack_encoder_stream (Http3QpackStream *stream, const u8 *data, const size_t length);

/** @internal @brief Reads the stream of the decoder of a client, that only can say that it left a stream. */
CERVER_PRIVATE Http3Error http3_qpack_decoder_stream (Http3QpackStream *stream, const u8 *data, const size_t length);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
