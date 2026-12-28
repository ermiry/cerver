/**
 * @internal
 * @file cerver/compression/zstd/internal.h
 * @brief What the files of the Zstandard format share: its constants, its bits and the tables of its two entropy
 * coders (RFC 8878).
 */

#ifndef _CERVER_COMPRESSION_ZSTD_INTERNAL_H_
#define _CERVER_COMPRESSION_ZSTD_INTERNAL_H_

#include <endian.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/compression/zstd.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup compression_zstd_internal Zstandard internal
 * @ingroup compression_internal
 * @brief The format and the state that the files of Zstandard share.
 * @{
 */

/** @brief The first four bytes of a frame, and of the ones that are skipped without their last four bits. */
#define ZSTD_MAGIC								0xFD2FB528
#define ZSTD_SKIPPABLE_MAGIC					0x184D2A50
#define ZSTD_SKIPPABLE_MASK						0xFFFFFFF0

#define ZSTD_MAGIC_SIZE							4
#define ZSTD_BLOCK_HEADER_SIZE					3
#define ZSTD_CHECKSUM_SIZE						4

/** @brief The most bytes of the header of a frame after its magic: descriptor, window, dictionary and content. */
#define ZSTD_HEADER_MAX_SIZE					14

/** @brief The most bytes of the content of a block. */
#define ZSTD_BLOCK_MAX_SIZE						(1 << 17)

/** @brief The codes of the lengths and of the offsets of the sequences. */
#define ZSTD_LITERAL_CODES						36
#define ZSTD_MATCH_CODES						53
#define ZSTD_OFFSET_CODES						32

/** @brief The largest tables of each code, in bits. */
#define ZSTD_LITERAL_TABLE_BITS					9
#define ZSTD_MATCH_TABLE_BITS					9
#define ZSTD_OFFSET_TABLE_BITS					8
#define ZSTD_FSE_MIN_BITS						5
#define ZSTD_FSE_MAX_BITS						9
#define ZSTD_FSE_MAX_SYMBOLS					53

/** @brief The tables that a block can use without writing them, in bits. */
#define ZSTD_LITERAL_DEFAULT_BITS				6
#define ZSTD_MATCH_DEFAULT_BITS					6
#define ZSTD_OFFSET_DEFAULT_BITS				5
#define ZSTD_OFFSET_DEFAULT_CODES				29

/** @brief The Huffman code of the literals: its longest code, its symbols, and the table of its weights. */
#define ZSTD_HUFFMAN_MAX_BITS					11
#define ZSTD_HUFFMAN_SYMBOLS					256
#define ZSTD_HUFFMAN_WEIGHTS_BITS				6
#define ZSTD_HUFFMAN_WEIGHTS_SYMBOLS			(ZSTD_HUFFMAN_MAX_BITS + 2)
#define ZSTD_HUFFMAN_DIRECT						128

/** @brief The offsets that a sequence can repeat. */
#define ZSTD_REPEATS							3

/** @brief The shortest match. */
#define ZSTD_MATCH_MIN							3

/** @brief The type of a block. */
typedef enum ZstdBlock {

	ZSTD_BLOCK_RAW			= 0,
	ZSTD_BLOCK_RLE			= 1,
	ZSTD_BLOCK_COMPRESSED	= 2,
	ZSTD_BLOCK_RESERVED		= 3

} ZstdBlock;

/** @brief How the literals of a block are written. */
typedef enum ZstdLiterals {

	ZSTD_LITERALS_RAW			= 0,
	ZSTD_LITERALS_RLE			= 1,
	ZSTD_LITERALS_COMPRESSED	= 2,
	ZSTD_LITERALS_TREELESS		= 3

} ZstdLiterals;

/** @brief Where the table of a code of the sequences comes from. */
typedef enum ZstdMode {

	ZSTD_MODE_DEFAULT		= 0,
	ZSTD_MODE_RLE			= 1,
	ZSTD_MODE_FSE			= 2,
	ZSTD_MODE_REPEAT		= 3

} ZstdMode;

/** @brief What a code stands for: its first value and the bits that are added to it. */
typedef struct ZstdCode {

	u32 base;
	u8 bits;

} ZstdCode;

CERVER_HIDDEN const ZstdCode zstd_literal_codes[ZSTD_LITERAL_CODES];
CERVER_HIDDEN const ZstdCode zstd_match_codes[ZSTD_MATCH_CODES];

/** @brief The probabilities of the tables that are not written; -1 is a symbol that is less than one. */
CERVER_HIDDEN const i16 zstd_literal_default[ZSTD_LITERAL_CODES];
CERVER_HIDDEN const i16 zstd_match_default[ZSTD_MATCH_CODES];
CERVER_HIDDEN const i16 zstd_offset_default[ZSTD_OFFSET_DEFAULT_CODES];

/** @brief The highest bit of a value that is not 0. */
static inline unsigned int zstd_highest_bit (const u32 value) {

	return 31 - (unsigned int) __builtin_clz (value);

}

static inline u16 zstd_read16 (const u8 *bytes) {

	u16 value = 0;
	(void) memcpy (&value, bytes, sizeof (u16));

	return le16toh (value);

}

static inline u32 zstd_read32 (const u8 *bytes) {

	u32 value = 0;
	(void) memcpy (&value, bytes, sizeof (u32));

	return le32toh (value);

}

static inline u64 zstd_read64 (const u8 *bytes) {

	u64 value = 0;
	(void) memcpy (&value, bytes, sizeof (u64));

	return le64toh (value);

}

/** @brief A value of size bytes, 8 at most, the first one is the lowest. */
static inline u64 zstd_read (const u8 *bytes, const size_t size) {

	u64 value = 0;
	for (size_t idx = 0; idx < size; idx++) value |= (u64) bytes[idx] << (idx * 8);

	return value;

}

/** @brief The XXH64 of a content that arrives in pieces, with the seed 0. */
typedef struct ZstdHash {

	u64 lanes[4];
	u64 total;
	u8 pending[32];
	size_t n_pending;

} ZstdHash;

CERVER_HIDDEN void zstd_hash_init (ZstdHash *hash);

CERVER_HIDDEN void zstd_hash_update (ZstdHash *hash, const u8 *bytes, size_t length);

CERVER_HIDDEN u64 zstd_hash_end (const ZstdHash *hash);

/**
 * @brief Bits that are read from the last one to the first one, as the entropy coders wrote them.
 *
 * The ones before the first bit are zeros, and they are counted: a stream that ends well leaves exactly 0.
 */
typedef struct ZstdBits {

	const u8 *start;
	size_t size;
	i64 left;

} ZstdBits;

/** @brief Starts at the bit that follows the mark of the last byte; false for an empty stream or without its mark. */
static inline bool zstd_bits_init (ZstdBits *bits, const u8 *start, const size_t size) {

	const bool valid = size && start[size - 1];

	bits->start = start;
	bits->size = size;
	bits->left = valid ? (i64) (((size - 1) * 8) + zstd_highest_bit (start[size - 1])) : 0;

	return valid;

}

/** @brief The next count bits without taking them, 56 at most; there can be fewer left. */
static inline u64 zstd_bits_peek (const ZstdBits *bits, const unsigned int count) {

	const u64 mask = ((u64) 1 << count) - 1;

	const i64 position = bits->left - (i64) count;

	u64 value = 0;
	if (position >= 0) {
		const size_t byte = (size_t) position >> 3;
		const size_t rest = bits->size - byte;

		value = (rest >= sizeof (u64)) ? zstd_read64 (bits->start + byte) : zstd_read (bits->start + byte, rest);
		value >>= (unsigned int) position & 7;
	}

	else if (bits->left > 0) {
		const size_t rest = (bits->size < sizeof (u64)) ? bits->size : sizeof (u64);

		value = zstd_read (bits->start, rest) & (((u64) 1 << (bits->left & 63)) - 1);
		value <<= (unsigned int) -position;
	}

	return value & mask;

}

static inline u64 zstd_bits_take (ZstdBits *bits, const unsigned int count) {

	const u64 value = zstd_bits_peek (bits, count);

	bits->left -= (i64) count;

	return value;

}

/** @brief A state of a FSE table: its symbol, and the bits that added to the base give the next one. */
typedef struct ZstdFseCell {

	u16 base;
	u8 symbol;
	u8 bits;

} ZstdFseCell;

/** @brief Reads the probabilities of a table; returns the bytes that they take, 0 when they are not valid. */
CERVER_HIDDEN size_t zstd_fse_read (
	const u8 *bytes, const size_t size, const unsigned int max_bits, const unsigned int max_symbols,
	i16 *probabilities, unsigned int *n_symbols, unsigned int *table_bits
);

/** @brief Gives the states of a table to its symbols, in the order of the format. */
CERVER_HIDDEN void zstd_fse_spread (
	const i16 *probabilities, const unsigned int n_symbols, const unsigned int table_bits, u8 *symbols
);

/** @brief Builds the table that reads some probabilities, whose sum is the size of the table. */
CERVER_HIDDEN void zstd_fse_build (
	const i16 *probabilities, const unsigned int n_symbols, const unsigned int table_bits, ZstdFseCell *cells
);

/** @brief What the bits of the longest code say: the symbol, and the bits that its code takes. */
typedef struct ZstdHuffmanCell {

	u8 symbol;
	u8 bits;

} ZstdHuffmanCell;

typedef struct ZstdHuffman {

	/** @brief 0 for a table that was never read. */
	unsigned int max_bits;
	ZstdHuffmanCell cells[1 << ZSTD_HUFFMAN_MAX_BITS];

} ZstdHuffman;

/** @brief Reads the description of a code; returns the bytes that it takes, 0 when it is not valid. */
CERVER_HIDDEN size_t zstd_huffman_read (ZstdHuffman *huffman, const u8 *bytes, const size_t size);

/** @brief Reads exactly the literals of a stream; false when it does not have them, or has more. */
CERVER_HIDDEN bool zstd_huffman_decode (
	const ZstdHuffman *huffman, const u8 *bytes, const size_t size, u8 *output, const size_t length
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
