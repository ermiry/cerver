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

#pragma region frames

/** @internal @brief The most bytes of the type and the length of a frame. */
#define HTTP3_FRAME_HEADER_MAX					16

/** @internal @brief The types of the frames (RFC 9114 section 7.2 and RFC 9218 section 7.2). */
typedef enum Http3FrameType {

	HTTP3_FRAME_TYPE_DATA					= 0x00,
	HTTP3_FRAME_TYPE_HEADERS				= 0x01,
	HTTP3_FRAME_TYPE_CANCEL_PUSH			= 0x03,
	HTTP3_FRAME_TYPE_SETTINGS				= 0x04,
	HTTP3_FRAME_TYPE_PUSH_PROMISE			= 0x05,
	HTTP3_FRAME_TYPE_GOAWAY					= 0x07,
	HTTP3_FRAME_TYPE_MAX_PUSH_ID			= 0x0d,
	HTTP3_FRAME_TYPE_PRIORITY_UPDATE		= 0xf0700,
	HTTP3_FRAME_TYPE_PRIORITY_UPDATE_PUSH	= 0xf0701

} Http3FrameType;

/** @internal @brief The types of the streams of one way (RFC 9114 section 6.2 and RFC 9204 section 4.2). */
typedef enum Http3StreamType {

	HTTP3_STREAM_TYPE_CONTROL				= 0x00,
	HTTP3_STREAM_TYPE_PUSH					= 0x01,
	HTTP3_STREAM_TYPE_QPACK_ENCODER			= 0x02,
	HTTP3_STREAM_TYPE_QPACK_DECODER			= 0x03

} Http3StreamType;

/** @internal @brief The settings that cerver knows (RFC 9114 section 7.2.4.1, RFC 9204 section 5 and RFC 9220). */
typedef enum Http3SettingId {

	HTTP3_SETTING_ID_QPACK_MAX_TABLE_CAPACITY	= 0x01,
	HTTP3_SETTING_ID_MAX_FIELD_SECTION_SIZE		= 0x06,
	HTTP3_SETTING_ID_QPACK_BLOCKED_STREAMS		= 0x07,
	HTTP3_SETTING_ID_ENABLE_CONNECT_PROTOCOL	= 0x08

} Http3SettingId;

/** @internal @brief Reads integers that arrive in pieces: the type of a stream, and the header of a frame. */
typedef struct Http3Header {

	/** @internal @brief The bytes that arrived. */
	u8 bytes[HTTP3_FRAME_HEADER_MAX];
	/** @internal @brief How many. */
	size_t length;

} Http3Header;

/**
 * @internal
 * @brief Takes the bytes of the next integers, and no more than them.
 *
 * @param[in] count how many integers, 2 at most @param[out] values them, only when all of them arrived
 * @param[out] taken the bytes that were used
 * @return true when all of them arrived: the header is empty again
 */
CERVER_PRIVATE bool http3_header_read (
	Http3Header *header, const u8 *data, const size_t length, const unsigned int count, u64 *values, size_t *taken
);

/** @internal @brief Writes the type and the length of a frame. @return 1 when they do not fit */
CERVER_PRIVATE u8 http3_frame_header_write (QuicWriter *writer, const u64 type, const u64 length);

/** @internal @brief Whether a type is one of HTTP/2 that HTTP/3 forbids (RFC 9114 section 7.2.8). */
CERVER_PRIVATE bool http3_frame_type_is_reserved (const u64 type);

/** @internal @brief What a client said in its SETTINGS. */
typedef struct Http3PeerSettings {

	/** @internal @brief The most that the fields of a response take, QUIC_VARINT_MAX without a limit. */
	u64 max_field_section_size;

} Http3PeerSettings;

/** @internal @brief Reads the whole payload of a SETTINGS. */
CERVER_PRIVATE Http3Error http3_settings_read (Http3PeerSettings *settings, const u8 *payload, const size_t length);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
