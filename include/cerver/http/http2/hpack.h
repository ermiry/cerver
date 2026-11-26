/**
 * @file cerver/http/http2/hpack.h
 * @brief HPACK (RFC 7541): the compression of the header fields of HTTP/2, with its static table, its dynamic
 * table, its integers and its string literals.
 */

#ifndef _CERVER_HTTP_HTTP2_HPACK_H_
#define _CERVER_HTTP_HTTP2_HPACK_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_http2_hpack HPACK
 * @ingroup http_http2
 * @brief The header blocks of HTTP/2: how a list of header fields is encoded and decoded.
 * @{
 */

/** @brief The entries of the static table (RFC 7541 Appendix A), their indexes go from 1. */
#define HTTP2_HPACK_STATIC_ENTRIES				61

/** @brief The bytes that an entry adds to its name and its value in the size of a table (RFC 7541 section 4.1). */
#define HTTP2_HPACK_ENTRY_OVERHEAD				32

/** @brief The size of a dynamic table before any setting changes it (RFC 9113 section 6.5.2). */
#define HTTP2_HPACK_DEFAULT_TABLE_SIZE			(1 << 12)

/** @brief The largest size of a dynamic table that cerver keeps, for the tables of the two directions. */
#define HTTP2_HPACK_MAX_TABLE_SIZE				(1 << 16)

/** @brief The largest value of an integer of a header block that cerver takes. */
#define HTTP2_HPACK_INTEGER_MAX					0xFFFFFFFFU

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the errors of a header block: the number, the name, the string and the description of
 * each one.
 *
 * Every one of them but `LIST_SIZE` and `HANDLER` leaves the dynamic table of the decoder out of step with the one
 * of its peer: the connection must end with COMPRESSION_ERROR (RFC 9113 section 4.3).
 *
 * @since 2.1b-26
 */
#define HTTP2_HPACK_ERROR_MAP(XX)																				\
	XX(0,	NONE,			None,			No error)															\
	XX(1,	TRUNCATED,		Truncated,		The block ends in the middle of a field)							\
	XX(2,	INTEGER,		Integer,		An integer is too large or too long)								\
	XX(3,	INDEX,			Index,			An index is not in the tables)										\
	XX(4,	HUFFMAN,		Huffman,		A string has a Huffman code that is not valid)						\
	XX(5,	TABLE_SIZE,		Table Size,		A table size update is larger than the limit of the settings)		\
	XX(6,	TABLE_UPDATE,	Table Update,	A table size update is not at the start of the block)				\
	XX(7,	UPDATE_MISSING,	Update Missing,	The block does not start with the update that a new limit asks for)	\
	XX(8,	MEMORY,			Memory,			A buffer could not be allocated)									\
	XX(9,	LIST_SIZE,		List Size,		The header list is larger than its limit)							\
	XX(10,	HANDLER,		Handler,		The handler of the fields stopped the block)

/**
 * @brief The error of a header block, one `HTTP2_HPACK_ERROR_<name>` for each row of #HTTP2_HPACK_ERROR_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2HpackError {

	#define XX(num, name, string, description) HTTP2_HPACK_ERROR_##name = num,
	HTTP2_HPACK_ERROR_MAP (XX)
	#undef XX

} Http2HpackError;

/**
 * @brief Returns the string of an HPACK error.
 *
 * @param[in] error the error
 * @return the string of its row in #HTTP2_HPACK_ERROR_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_hpack_error_to_string (
	const Http2HpackError error
);

/**
 * @brief Returns the description of an HPACK error.
 *
 * @param[in] error the error
 * @return the description of its row in #HTTP2_HPACK_ERROR_MAP, or "Undefined" for a value out of the table; a
 * static string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_hpack_error_description (
	const Http2HpackError error
);

/**
 * @brief Returns whether an error leaves the dynamic table of a decoder as the one of its peer: the block was
 * decoded whole, so only its stream fails.
 *
 * @param[in] error the error
 * @return true for HTTP2_HPACK_ERROR_NONE, HTTP2_HPACK_ERROR_LIST_SIZE and HTTP2_HPACK_ERROR_HANDLER
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_hpack_error_keeps_table (
	const Http2HpackError error
);

/**
 * @defgroup http_http2_hpack_integer Integers
 * @ingroup http_http2_hpack
 * @brief The integers with a prefix of RFC 7541 section 5.1.
 * @{
 */

/** @brief The most bytes of an integer that cerver writes: its prefix and the five bytes of 32 bits. */
#define HTTP2_HPACK_INTEGER_MAX_SIZE			6

/**
 * @brief Writes an integer with a prefix.
 *
 * @param[in] value the value
 * @param[in] prefix_bits the bits of the prefix, from 1 to 8
 * @param[in] first_bits the bits of the first byte above the prefix, as they are in that byte
 * @param[out] output where the integer is written, at least #HTTP2_HPACK_INTEGER_MAX_SIZE bytes
 * @return the bytes that were written; 0 for a prefix that is not from 1 to 8 bits
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_hpack_integer_encode (
	const u32 value, const unsigned int prefix_bits, const u8 first_bits, u8 *output
);

/**
 * @brief Reads an integer with a prefix.
 *
 * @param[in] data the bytes, from the one with the prefix
 * @param[in] size the number of bytes
 * @param[in] prefix_bits the bits of the prefix, from 1 to 8
 * @param[out] value the value that was read
 * @param[out] read the bytes of the integer
 * @retval HTTP2_HPACK_ERROR_NONE the integer was read
 * @retval HTTP2_HPACK_ERROR_TRUNCATED the bytes end before the integer
 * @retval HTTP2_HPACK_ERROR_INTEGER the value is above #HTTP2_HPACK_INTEGER_MAX, the integer has more bytes than a
 * value of 32 bits needs, or the prefix is not from 1 to 8 bits
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2HpackError http2_hpack_integer_decode (
	const u8 *data, const size_t size, const unsigned int prefix_bits,
	u32 *value, size_t *read
);

/** @} */

/**
 * @defgroup http_http2_hpack_static Static table
 * @ingroup http_http2_hpack
 * @brief The 61 entries of RFC 7541 Appendix A.
 * @{
 */

/**
 * @brief Returns the name of an entry of the static table.
 *
 * @param[in] index the index of the entry, from 1 to #HTTP2_HPACK_STATIC_ENTRIES
 * @param[out] length the length of the name; it can be NULL
 * @return the name, a static string that must not be freed; NULL for another index
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_hpack_static_name (
	const unsigned int index, size_t *length
);

/**
 * @brief Returns the value of an entry of the static table.
 *
 * @param[in] index the index of the entry, from 1 to #HTTP2_HPACK_STATIC_ENTRIES
 * @param[out] length the length of the value; it can be NULL
 * @return the value, an empty string for an entry without one, a static string that must not be freed; NULL for
 * another index
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_hpack_static_value (
	const unsigned int index, size_t *length
);

/** @} */

/**
 * @defgroup http_http2_hpack_field Fields
 * @ingroup http_http2_hpack
 * @brief A header field of a block.
 * @{
 */

/**
 * @brief A header field of a block: the bytes of its name and of its value, that are not terminated.
 *
 * @since 2.1b-26
 */
typedef struct Http2HpackField {

	/** @brief The name, in lower case in a block that is valid in HTTP/2. */
	const char *name;
	/** @brief The length of the name. */
	size_t name_length;

	/** @brief The value. */
	const char *value;
	/** @brief The length of the value. */
	size_t value_length;

	/**
	 * @brief The field must never be indexed (RFC 7541 section 6.2.3): its value is sensitive, and an intermediary
	 * that encodes it again keeps it out of every table.
	 */
	bool sensitive;

} Http2HpackField;

/**
 * @brief Returns the size of a field in a header list and in a table: the bytes of its name and of its value, and
 * #HTTP2_HPACK_ENTRY_OVERHEAD.
 *
 * @param[in] name_length the length of the name
 * @param[in] value_length the length of the value
 * @return the size of the field
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_hpack_field_size (
	const size_t name_length, const size_t value_length
);

/** @} */

/**
 * @defgroup http_http2_hpack_decoder Decoder
 * @ingroup http_http2_hpack
 * @brief The decoder of the header blocks that a connection receives, with its dynamic table.
 * @{
 */

/**
 * @brief The decoder of a connection: its dynamic table and the buffer of the field that is decoded. Its definition
 * is internal.
 *
 * @since 2.1b-26
 */
typedef struct Http2HpackDecoder Http2HpackDecoder;

/**
 * @brief The handler of each field of a block that is decoded, in the order of the block.
 *
 * @param[in] data the data given to http2_hpack_decode ()
 * @param[in] field the field; its name and its value are only valid during the call
 * @return 0 to go on; any other value stops the calls for the block, that is still decoded whole, and
 * http2_hpack_decode () returns HTTP2_HPACK_ERROR_HANDLER
 * @since 2.1b-26
 */
typedef int (*Http2HpackFieldHandler) (void *data, const Http2HpackField *field);

/**
 * @brief Creates the decoder of a connection, with an empty dynamic table.
 *
 * @param[in] max_table_size the largest limit that http2_hpack_decoder_set_max_table_size () will take, the
 * largest SETTINGS_HEADER_TABLE_SIZE that the peer is told; a value above #HTTP2_HPACK_MAX_TABLE_SIZE is taken as
 * that one, and one below #HTTP2_HPACK_DEFAULT_TABLE_SIZE as the default. The table and its limit start with
 * #HTTP2_HPACK_DEFAULT_TABLE_SIZE, the size that the peer uses before it acknowledges a setting
 * @return the decoder, deleted with http2_hpack_decoder_delete (); NULL when it could not be allocated
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2HpackDecoder *http2_hpack_decoder_create (
	const size_t max_table_size
);

/**
 * @brief Deletes a decoder.
 *
 * @param[in] decoder the decoder; it can be NULL
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_hpack_decoder_delete (Http2HpackDecoder *decoder);

/**
 * @brief Sets the limit of the dynamic table that the peer acknowledged: the SETTINGS_HEADER_TABLE_SIZE of a
 * SETTINGS frame whose ACK arrived.
 *
 * A limit below the size that the table has now needs a table size update at the start of the next block
 * (RFC 7541 section 4.2): a block without it is HTTP2_HPACK_ERROR_UPDATE_MISSING.
 *
 * @param[in,out] decoder the decoder
 * @param[in] max_table_size the new limit, the one given at its creation at most
 * @retval 0 the limit was set
 * @retval 1 a NULL decoder, or a limit above the one of its creation
 * @since 2.1b-26
 */
CERVER_PUBLIC u8 http2_hpack_decoder_set_max_table_size (
	Http2HpackDecoder *decoder, const size_t max_table_size
);

/**
 * @brief Returns the size of the dynamic table of a decoder: the sum of the sizes of its entries.
 *
 * @param[in] decoder the decoder
 * @return the size of its table; 0 for a NULL decoder
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_hpack_decoder_table_size (const Http2HpackDecoder *decoder);

/**
 * @brief Returns the entries of the dynamic table of a decoder.
 *
 * @param[in] decoder the decoder
 * @return the number of entries; 0 for a NULL decoder
 * @since 2.1b-26
 */
CERVER_PUBLIC unsigned int http2_hpack_decoder_table_entries (const Http2HpackDecoder *decoder);

/**
 * @brief Decodes a whole header block: the fragments of its HEADERS and CONTINUATION frames together.
 *
 * The size of the header list (the sum of http2_hpack_field_size () of its fields) is checked against its limit
 * with the decoded sizes, never with the bytes of the block: a field after the limit is not given to the handler,
 * but the block is decoded to its end so the dynamic table follows the one of the peer.
 *
 * @param[in,out] decoder the decoder of the connection
 * @param[in] block the bytes of the block; it can be NULL when the size is 0
 * @param[in] size the number of bytes
 * @param[in] max_list_size the limit of the size of the header list; 0 for no limit
 * @param[in] handler called for each field; it can be NULL to only update the table
 * @param[in] data given to the handler
 * @return HTTP2_HPACK_ERROR_NONE when the block was decoded and every field was handled; with
 * http2_hpack_error_keeps_table () the block was decoded whole; any other error ends the connection
 * @threadsafety Not safe: the blocks of a connection are decoded one by one, in the order that they arrived.
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2HpackError http2_hpack_decode (
	Http2HpackDecoder *decoder,
	const u8 *block, const size_t size, const size_t max_list_size,
	Http2HpackFieldHandler handler, void *data
);

/** @} */

/**
 * @defgroup http_http2_hpack_encoder Encoder
 * @ingroup http_http2_hpack
 * @brief The encoder of the header blocks that a connection sends, with its dynamic table.
 * @{
 */

/**
 * @brief The encoder of a connection: its dynamic table and the block that is being written. Its definition is
 * internal.
 *
 * @since 2.1b-26
 */
typedef struct Http2HpackEncoder Http2HpackEncoder;

/**
 * @brief Creates the encoder of a connection, with an empty dynamic table of #HTTP2_HPACK_DEFAULT_TABLE_SIZE.
 *
 * @param[in] max_table_size the largest dynamic table that the encoder uses, whatever its peer allows; 0 never
 * indexes a field, and a value above #HTTP2_HPACK_MAX_TABLE_SIZE is taken as that one
 * @return the encoder, deleted with http2_hpack_encoder_delete (); NULL when it could not be allocated
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2HpackEncoder *http2_hpack_encoder_create (
	const size_t max_table_size
);

/**
 * @brief Deletes an encoder.
 *
 * @param[in] encoder the encoder; it can be NULL
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_hpack_encoder_delete (Http2HpackEncoder *encoder);

/**
 * @brief Sets the limit of the dynamic table that the peer allows: the SETTINGS_HEADER_TABLE_SIZE of a SETTINGS
 * frame that it sent.
 *
 * The table takes the smallest of the limit and the one of the creation of the encoder, and the next block starts
 * with the table size update that tells it to the peer (RFC 7541 section 4.2); when the limit changed more than
 * once between two blocks, with the smallest one first.
 *
 * @param[in,out] encoder the encoder
 * @param[in] peer_table_size the limit of the peer
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_hpack_encoder_set_peer_table_size (
	Http2HpackEncoder *encoder, const size_t peer_table_size
);

/**
 * @brief Returns the size of the dynamic table of an encoder: the sum of the sizes of its entries.
 *
 * @param[in] encoder the encoder
 * @return the size of its table; 0 for a NULL encoder
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_hpack_encoder_table_size (const Http2HpackEncoder *encoder);

/**
 * @brief Returns the entries of the dynamic table of an encoder.
 *
 * @param[in] encoder the encoder
 * @return the number of entries; 0 for a NULL encoder
 * @since 2.1b-26
 */
CERVER_PUBLIC unsigned int http2_hpack_encoder_table_entries (const Http2HpackEncoder *encoder);

/**
 * @brief Starts a header block: the block of the encoder is emptied, and it starts with the table size updates
 * that wait.
 *
 * @param[in,out] encoder the encoder
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_hpack_encoder_begin (Http2HpackEncoder *encoder);

/**
 * @brief Adds a field to the block of an encoder.
 *
 * A field that is in a table is written as its index; any other one as a literal that is added to the dynamic
 * table, with its name as an index when a table has it. A sensitive field is a literal that is never indexed, and a
 * field larger than the dynamic table is a literal without indexing. A string is written with its Huffman code when
 * it is shorter.
 *
 * @param[in,out] encoder the encoder
 * @param[in] field the field; its name must be in lower case (RFC 9113 section 8.2.1), the encoder does not change
 * it
 * @retval 0 the field was added
 * @retval 1 a NULL argument, a string longer than #HTTP2_HPACK_INTEGER_MAX, or the block could not grow; the
 * encoder must not be used for another block: its table may not be the one that its peer has
 * @since 2.1b-26
 */
CERVER_PUBLIC u8 http2_hpack_encoder_add (
	Http2HpackEncoder *encoder, const Http2HpackField *field
);

/**
 * @brief Returns the block of an encoder: what http2_hpack_encoder_add () wrote since
 * http2_hpack_encoder_begin ().
 *
 * @param[in] encoder the encoder
 * @param[out] size the bytes of the block
 * @return the block, valid until the next call that changes the encoder; NULL for a NULL encoder or an empty block
 * @threadsafety Not safe: the blocks of a connection are encoded and sent one by one, the peer decodes them in the
 * order that they were encoded.
 * @since 2.1b-26
 */
CERVER_PUBLIC const u8 *http2_hpack_encoder_block (
	const Http2HpackEncoder *encoder, size_t *size
);

/** @} */

#ifdef __cplusplus
}
#endif

/** @} */

#endif
