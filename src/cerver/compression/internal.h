/**
 * @internal
 * @file cerver/compression/internal.h
 * @brief What the files of the compression of cerver share: the constants and the tables of the deflate format
 * (RFC 1951) and the state of the decompressor.
 */

#ifndef _CERVER_COMPRESSION_INTERNAL_H_
#define _CERVER_COMPRESSION_INTERNAL_H_

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/compression/deflate.h"
#include "cerver/compression/inflate.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup compression_internal Internal
 * @ingroup compression
 * @brief The deflate format and the state that the files of the compression share.
 * @{
 */

/** @brief The bits of a byte. */
#define DEFLATE_BYTE_BITS						8

/** @brief The mask of a byte. */
#define DEFLATE_BYTE_MASK						0xFF

/** @brief The longest code of a literal, of a length or of a distance. */
#define DEFLATE_MAX_BITS						15

/** @brief The symbols of the code of the literals and the lengths; 286 and 287 are never valid in the data. */
#define DEFLATE_LITERALS						288

/** @brief The symbols of the literals and the lengths that a block with its own codes can have. */
#define DEFLATE_LITERALS_USED					286

/** @brief The symbols of the code of the distances; 30 and 31 are never valid in the data. */
#define DEFLATE_DISTANCES						32

/** @brief The symbols of the distances that a block with its own codes can have. */
#define DEFLATE_DISTANCES_USED					30

/** @brief The symbols of the code that writes the lengths of the other two. */
#define DEFLATE_CODES							19

/** @brief The first symbol that is not a literal: the end of a block. */
#define DEFLATE_END_OF_BLOCK					256

/** @brief The first symbol of a length. */
#define DEFLATE_FIRST_LENGTH					257

/** @brief The symbols of the lengths. */
#define DEFLATE_LENGTHS							29

/** @brief The shortest match. */
#define DEFLATE_MIN_MATCH						3

/** @brief The longest match. */
#define DEFLATE_MAX_MATCH						258

/** @brief The bits of the header of a block that say whether it is the last one. */
#define DEFLATE_BLOCK_LAST_BITS					1

/** @brief The bits of the header of a block that have its type. */
#define DEFLATE_BLOCK_TYPE_BITS					2

/** @brief The type of a block without compression. */
#define DEFLATE_BLOCK_STORED					0

/** @brief The type of a block with the fixed codes. */
#define DEFLATE_BLOCK_FIXED						1

/** @brief The type of a block with its own codes. */
#define DEFLATE_BLOCK_DYNAMIC					2

/** @brief The bits of the length of a block without compression, and of its complement. */
#define DEFLATE_STORED_LENGTH_BITS				16

/** @brief The mask of the length of a block without compression. */
#define DEFLATE_STORED_LENGTH_MASK				0xFFFF

/** @brief The bits of the count of the literals and the lengths of a block with its own codes. */
#define DEFLATE_TABLE_LITERALS_BITS				5

/** @brief The bits of the count of the distances of a block with its own codes. */
#define DEFLATE_TABLE_DISTANCES_BITS			5

/** @brief The bits of the count of the lengths of the code of the lengths. */
#define DEFLATE_TABLE_CODES_BITS				4

/** @brief The fewest literals and lengths of a block with its own codes. */
#define DEFLATE_TABLE_LITERALS_BASE				257

/** @brief The fewest distances of a block with its own codes. */
#define DEFLATE_TABLE_DISTANCES_BASE			1

/** @brief The fewest lengths of the code of the lengths. */
#define DEFLATE_TABLE_CODES_BASE				4

/** @brief The bits of each length of the code of the lengths. */
#define DEFLATE_CODE_LENGTH_BITS				3

/** @brief The symbols of the code of the lengths below this one are a length. */
#define DEFLATE_CODE_REPEAT						16

/** @brief The symbol that repeats zeros a few times. */
#define DEFLATE_CODE_ZEROS						17

/** @brief The symbol that repeats zeros many times. */
#define DEFLATE_CODE_ZEROS_LONG					18

/** @brief The extra bits of #DEFLATE_CODE_REPEAT. */
#define DEFLATE_CODE_REPEAT_BITS				2

/** @brief The fewest times of #DEFLATE_CODE_REPEAT. */
#define DEFLATE_CODE_REPEAT_BASE				3

/** @brief The extra bits of #DEFLATE_CODE_ZEROS. */
#define DEFLATE_CODE_ZEROS_BITS					3

/** @brief The fewest times of #DEFLATE_CODE_ZEROS. */
#define DEFLATE_CODE_ZEROS_BASE					3

/** @brief The extra bits of #DEFLATE_CODE_ZEROS_LONG. */
#define DEFLATE_CODE_ZEROS_LONG_BITS			7

/** @brief The fewest times of #DEFLATE_CODE_ZEROS_LONG. */
#define DEFLATE_CODE_ZEROS_LONG_BASE			11

/** @brief The length of the first literals of the fixed code. */
#define DEFLATE_FIXED_LITERAL_BITS				8

/** @brief The first literal of the fixed code with the long length. */
#define DEFLATE_FIXED_LONG_FIRST				144

/** @brief The length of the literals of the fixed code from #DEFLATE_FIXED_LONG_FIRST. */
#define DEFLATE_FIXED_LONG_BITS					9

/** @brief The first symbol of the fixed code with the short length. */
#define DEFLATE_FIXED_SHORT_FIRST				256

/** @brief The length of the symbols of the fixed code from #DEFLATE_FIXED_SHORT_FIRST. */
#define DEFLATE_FIXED_SHORT_BITS				7

/** @brief The first symbol of the fixed code that has the length of the first literals again. */
#define DEFLATE_FIXED_LAST_FIRST				280

/** @brief The length of every distance of the fixed code. */
#define DEFLATE_FIXED_DISTANCE_BITS				5

/** @brief The base of each symbol of a length. */
CERVER_HIDDEN const u16 deflate_length_bases[DEFLATE_LENGTHS];

/** @brief The extra bits of each symbol of a length. */
CERVER_HIDDEN const u8 deflate_length_bits[DEFLATE_LENGTHS];

/** @brief The base of each symbol of a distance. */
CERVER_HIDDEN const u16 deflate_distance_bases[DEFLATE_DISTANCES_USED];

/** @brief The extra bits of each symbol of a distance. */
CERVER_HIDDEN const u8 deflate_distance_bits[DEFLATE_DISTANCES_USED];

/** @brief The order in which a block writes the lengths of the code of the lengths. */
CERVER_HIDDEN const u8 deflate_codes_order[DEFLATE_CODES];

/**
 * @brief Returns the bits of a code in the order of a stream: the first one that is read or written is its most
 * significant one.
 *
 * @param[in] value the code
 * @param[in] bits the bits of the code
 * @return the code with its bits reversed
 */
CERVER_HIDDEN unsigned int deflate_code_reverse (unsigned int value, const unsigned int bits);

/**
 * @brief Writes the lengths of the fixed codes (RFC 1951 section 3.2.6).
 *
 * @param[out] literals the lengths of the #DEFLATE_LITERALS symbols of the literals and the lengths
 * @param[out] distances the lengths of the #DEFLATE_DISTANCES symbols of the distances
 */
CERVER_HIDDEN void deflate_fixed_lengths (u8 *literals, u8 *distances);

/** @brief The bits of the table of the code of the literals and the lengths. */
#define INFLATE_LITERAL_ROOT_BITS				10

/** @brief The bits of the table of the code of the distances. */
#define INFLATE_DISTANCE_ROOT_BITS				8

/** @brief The bits of the table of the code of the lengths, its longest code. */
#define INFLATE_CODE_ROOT_BITS					7

/** @brief The bits that the buffer of a decompressor holds. */
#define INFLATE_BITS_SIZE						64

/** @brief The buffer takes another byte of the input while it has these bits or fewer: it is left with 57 to 64. */
#define INFLATE_REFILL_BITS						56

/** @brief What decoding a symbol returns when no code has its bits. */
#define INFLATE_DECODE_INVALID					UINT_MAX

/**
 * @brief What an entry of the table of a code has.
 */
typedef enum InflateEntryKind {

	/** @brief No code starts with the bits of the entry. */
	INFLATE_ENTRY_NONE			= 0,
	/** @brief The symbol of the code that the bits of the entry start with. */
	INFLATE_ENTRY_DIRECT		= 1,
	/** @brief A code that is longer than the table starts with the bits of the entry. */
	INFLATE_ENTRY_LONG			= 2

} InflateEntryKind;

/**
 * @brief An entry of the table of a code, for the next bits of the stream.
 */
typedef struct InflateEntry {

	/** @brief The symbol, of a #INFLATE_ENTRY_DIRECT. */
	u16 symbol;
	/** @brief The bits of the code of the symbol. */
	u8 bits;
	/** @brief An InflateEntryKind. */
	u8 kind;

} InflateEntry;

/**
 * @brief The code that is being built: what it is allowed to leave without a symbol.
 */
typedef enum InflateCodeKind {

	/** @brief The code of the lengths: it must be complete. */
	INFLATE_CODE_KIND_CODES			= 0,
	/** @brief The code of the literals and the lengths: complete, or a single symbol of one bit. */
	INFLATE_CODE_KIND_LITERALS		= 1,
	/** @brief The code of the distances: complete, a single symbol of one bit, or no symbol. */
	INFLATE_CODE_KIND_DISTANCES		= 2

} InflateCodeKind;

/**
 * @brief A Huffman code that is read: a table for its short codes, and its symbols in canonical order for the
 * ones that are longer than the table, that are read bit by bit.
 */
typedef struct InflateCode {

	/** @brief The table, with an entry for each value of its bits. */
	InflateEntry *root;
	/** @brief The bits of the table. */
	u8 root_bits;
	/** @brief The longest code, 1 when no symbol has one: no code is looked for past it. */
	u8 max_bits;
	/** @brief How many symbols have a code of each length. */
	u16 count[DEFLATE_MAX_BITS + 1];
	/** @brief The symbols with a code, by its length and then by their number. */
	u16 symbols[DEFLATE_LITERALS];

} InflateCode;

/**
 * @brief What a decompressor reads next.
 */
typedef enum InflateState {

	/** @brief The header of a block. */
	INFLATE_STATE_HEAD				= 0,
	/** @brief The length of a block without compression. */
	INFLATE_STATE_STORED_LENGTH		= 1,
	/** @brief The bytes of a block without compression. */
	INFLATE_STATE_STORED			= 2,
	/** @brief The counts of the codes of a block. */
	INFLATE_STATE_TABLE				= 3,
	/** @brief The lengths of the code of the lengths. */
	INFLATE_STATE_CODES				= 4,
	/** @brief The lengths of the codes of the literals and of the distances. */
	INFLATE_STATE_LENGTHS			= 5,
	/** @brief A literal, a match or the end of the block. */
	INFLATE_STATE_SYMBOL			= 6,
	/** @brief The bytes of a match that did not fit in the output. */
	INFLATE_STATE_MATCH				= 7,
	/** @brief A last block ended. */
	INFLATE_STATE_END				= 8,
	/** @brief The decompressor stays with CerverInflate::failure. */
	INFLATE_STATE_FAILED			= 9

} InflateState;

/**
 * @brief The state of a decompressor.
 */
struct CerverInflate {

	/** @brief What is read next. */
	InflateState state;
	/** @brief The result of every call in #INFLATE_STATE_FAILED. */
	CerverInflateResult failure;
	/** @brief The block that is being read is the last one. */
	bool last;
	/**
	 * @brief The codes of the literals and of the distances are the fixed ones: they are built once, not for each
	 * block that uses them, that can be as small as ten bits and write nothing.
	 */
	bool fixed;

	/** @brief The bits that were taken from the input and were not read yet, the first one is the lowest. */
	u64 bits;
	/** @brief How many bits there are in CerverInflate::bits. */
	unsigned int n_bits;

	/** @brief The bytes that are left of a block without compression. */
	u32 stored;

	/** @brief The literals and the lengths of the block. */
	unsigned int n_literals;
	/** @brief The distances of the block. */
	unsigned int n_distances;
	/** @brief The lengths of the code of the lengths of the block. */
	unsigned int n_codes;
	/** @brief The lengths that were already read. */
	unsigned int index;
	/** @brief The lengths of the code of the lengths. */
	u8 code_lengths[DEFLATE_CODES];
	/** @brief The lengths of the codes of the literals and, after them, of the distances. */
	u8 lengths[DEFLATE_LITERALS + DEFLATE_DISTANCES];

	/** @brief The code of the literals and the lengths. */
	InflateCode literals;
	/** @brief The code of the distances. */
	InflateCode distances;
	/** @brief The code of the lengths. */
	InflateCode codes;
	/** @brief The table of CerverInflate::literals. */
	InflateEntry literal_root[1 << INFLATE_LITERAL_ROOT_BITS];
	/** @brief The table of CerverInflate::distances. */
	InflateEntry distance_root[1 << INFLATE_DISTANCE_ROOT_BITS];
	/** @brief The table of CerverInflate::codes. */
	InflateEntry code_root[1 << INFLATE_CODE_ROOT_BITS];

	/** @brief The bytes that are left of the match that is being copied. */
	u32 length;
	/** @brief The distance of the match that is being copied. */
	u32 distance;

	/** @brief The bits of the window. */
	u8 window_bits;
	/** @brief The size of the window. */
	u32 window_size;
	/** @brief The last bytes that were written before the current call, as a ring; NULL until the first ones. */
	u8 *window;
	/** @brief Where the next byte of the window goes. */
	u32 window_next;
	/** @brief The whole output is in the buffer of a single call, so there is no window. */
	bool windowless;

	/** @brief The bytes that were written since the last reset. */
	u64 history;
	/** @brief The output has a limit. */
	bool limited;
	/** @brief The most bytes that are written when the output has a limit. */
	u64 limit;
	/** @brief The bytes that were written since the limit was last restarted. */
	u64 total;

};

/**
 * @brief Starts a decompressor in the memory of its caller; its window is released by the caller.
 *
 * @param[out] inflate the decompressor
 * @param[in] window_bits the bits of the window, that are not checked
 */
CERVER_HIDDEN void inflate_init (CerverInflate *inflate, const u8 window_bits);

/**
 * @brief Starts a decompressor in the memory of its caller, without a window: its whole output must be given to
 * a single call of cerver_inflate_run ().
 *
 * @param[out] inflate the decompressor
 */
CERVER_HIDDEN void inflate_init_windowless (CerverInflate *inflate);

/** @brief The bytes that a compressor wants ahead of its position: the longest match, the shortest one and one. */
#define DEFLATE_MIN_LOOKAHEAD					(DEFLATE_MAX_MATCH + DEFLATE_MIN_MATCH + 1)

/** @brief The bits of the smallest window that a compressor keeps: one of 2^8 does not have a match ahead. */
#define DEFLATE_MIN_WINDOW_BITS					9

/** @brief The bits of the hash of a compressor, over its memory level. */
#define DEFLATE_HASH_BITS_BASE					7

/** @brief The bits that each byte moves the hash of the three bytes of a position. */
#define DEFLATE_HASH_SHIFT						5

/** @brief The bits of the count of the symbols of a block, over the memory level. */
#define DEFLATE_SYMBOLS_BITS_BASE				6

/** @brief The most bytes that a symbol takes in a block: 31 bits with the fixed codes, the longest ones. */
#define DEFLATE_PENDING_SYMBOL_BYTES			4

/** @brief The room of the pending bytes over the symbols of a block: its header, its end and an empty block. */
#define DEFLATE_PENDING_MARGIN					16

/** @brief The longest block without compression. */
#define DEFLATE_STORED_MAX						65535

/** @brief A match of the shortest length is not worth it from farther than this. */
#define DEFLATE_TOO_FAR							4096

/** @brief The longest code of the code of the lengths. */
#define DEFLATE_CODES_MAX_BITS					7

/** @brief The lengths that a block with its own codes writes: the ones of its literals and of its distances. */
#define DEFLATE_TABLE_LENGTHS					(DEFLATE_LITERALS_USED + DEFLATE_DISTANCES_USED)

/** @brief The longest run of #DEFLATE_CODE_REPEAT. */
#define DEFLATE_CODE_REPEAT_MAX					6

/** @brief The longest run of #DEFLATE_CODE_ZEROS. */
#define DEFLATE_CODE_ZEROS_MAX					10

/** @brief The longest run of #DEFLATE_CODE_ZEROS_LONG. */
#define DEFLATE_CODE_ZEROS_LONG_MAX				138

/** @brief The bits of the header of a block. */
#define DEFLATE_BLOCK_HEADER_BITS				(DEFLATE_BLOCK_LAST_BITS + DEFLATE_BLOCK_TYPE_BITS)

/**
 * @brief Returns the symbol of a length, from 0.
 *
 * @param[in] length the length of a match, #DEFLATE_MIN_MATCH to #DEFLATE_MAX_MATCH
 * @return the index of its symbol in deflate_length_bases
 */
CERVER_HIDDEN unsigned int deflate_length_symbol (const u32 length);

/**
 * @brief Returns the symbol of a distance.
 *
 * @param[in] distance the distance of a match, from 1
 * @return its symbol
 */
CERVER_HIDDEN unsigned int deflate_distance_symbol (const u32 distance);

/**
 * @brief How hard a level looks for a match.
 */
typedef struct DeflateLevel {

	/** @brief With a match of this length the chain is a quarter. */
	u16 good;
	/** @brief Greedy: the longest match whose positions are all added to the hash. Lazy: no better match is looked for after one of this length. */
	u16 lazy;
	/** @brief A match of this length is taken without looking further. */
	u16 nice;
	/** @brief The most positions of a chain that are compared. */
	u16 chain;

} DeflateLevel;

/**
 * @brief A Huffman code that is written: the code and the length of each symbol.
 */
typedef struct DeflateCode {

	/** @brief The code of each symbol, with its first bit the lowest. */
	u16 codes[DEFLATE_LITERALS];
	/** @brief The bits of the code of each symbol, 0 without one. */
	u8 lengths[DEFLATE_LITERALS];

} DeflateCode;

/**
 * @brief What a compressor is doing.
 */
typedef enum DeflateStatus {

	/** @brief It takes input. */
	DEFLATE_STATUS_RUNNING			= 0,
	/** @brief A flush was written whole into the pending bytes. */
	DEFLATE_STATUS_FLUSHED			= 1,
	/** @brief The stream ended. */
	DEFLATE_STATUS_FINISHED			= 2

} DeflateStatus;

/**
 * @brief The state of a compressor.
 */
struct CerverDeflate {

	/** @brief The level, 0 to 9. */
	int level;
	/** @brief The bits of the window that the stream can be read with. */
	u8 window_bits;
	/** @brief The memory level. */
	u8 memory_level;
	/** @brief What the level looks for. */
	DeflateLevel parameters;

	/** @brief Half of the window that is kept: the bytes that a match can reach. */
	u32 window_size;
	/** @brief The mask of a position in CerverDeflate::previous. */
	u32 window_mask;
	/** @brief The longest distance that is written. */
	u32 max_distance;
	/** @brief The bytes of the input: the ones behind the position and the ones ahead, twice the window size. */
	u8 *window;

	/** @brief The last position of each hash, 0 is none. */
	u16 *head;
	/** @brief The mask of a hash. */
	u32 hash_mask;
	/** @brief The position before each one with its same hash, 0 is none. */
	u16 *previous;

	/** @brief The position that is compressed next. */
	u32 start;
	/** @brief The bytes of the input from the position. */
	u32 lookahead;
	/** @brief Where the block that is open starts, below zero when it left the window. */
	long block_start;

	/** @brief The length of the match of the position. */
	u32 match_length;
	/** @brief Where the match of the position starts. */
	u32 match_start;
	/** @brief The length of the match of the position before. */
	u32 previous_length;
	/** @brief Where the match of the position before starts. */
	u32 previous_match;
	/** @brief The byte before the position waits to know whether the position has a better match. */
	bool match_available;

	/** @brief The distance of each symbol of the block, 0 in a literal. */
	u16 *distances;
	/** @brief The literal of each symbol of the block, or its length less the shortest one. */
	u8 *lengths;
	/** @brief The symbols of the block. */
	u32 n_symbols;
	/** @brief The most symbols of a block. */
	u32 symbols_size;
	/** @brief How many times the block has each literal and each length. */
	u32 literal_frequencies[DEFLATE_LITERALS];
	/** @brief How many times the block has each distance. */
	u32 distance_frequencies[DEFLATE_DISTANCES];

	/** @brief The code of the literals and the lengths of the block. */
	DeflateCode literals;
	/** @brief The code of the distances of the block. */
	DeflateCode distances_code;
	/** @brief The code of the lengths of the block. */
	DeflateCode codes;
	/** @brief The fixed code of the literals and the lengths. */
	DeflateCode fixed_literals;
	/** @brief The fixed code of the distances. */
	DeflateCode fixed_distances;

	/** @brief The bytes that were written and did not fit in the output yet. */
	u8 *pending;
	/** @brief The size of CerverDeflate::pending. */
	u32 pending_size;
	/** @brief The first byte of CerverDeflate::pending that was not given. */
	u32 pending_next;
	/** @brief The bytes of CerverDeflate::pending. */
	u32 pending_end;
	/** @brief The bits that do not make a byte yet, the first one is the lowest. */
	u64 bits;
	/** @brief How many bits there are in CerverDeflate::bits. */
	unsigned int n_bits;

	/** @brief What the compressor is doing. */
	DeflateStatus status;
	/** @brief The flush that was asked and is not complete, a CerverDeflateFlush. */
	int flushing;
	/** @brief A call with the flush that is not complete took all of its input. */
	bool flush_input_done;

};

/**
 * @brief Writes the lengths of the Huffman code of some frequencies, none longer than a limit; the code is always
 * complete, with two symbols at least.
 *
 * @param[in] frequencies how many times each symbol is used
 * @param[in] n_symbols the number of symbols, #DEFLATE_LITERALS at most
 * @param[in] limit the longest code, #DEFLATE_MAX_BITS at most
 * @param[out] lengths the bits of the code of each symbol, 0 for the ones that are not used
 * @note For the internal methods of cerver and their tests: a block only shows the limit with frequencies that
 * its input can hardly have.
 */
CERVER_PRIVATE void cerver_deflate_huffman_lengths (
	const u32 *frequencies, const unsigned int n_symbols, const unsigned int limit, u8 *lengths
);

/**
 * @brief Writes the canonical codes of some lengths, each one with its first bit the lowest.
 *
 * @param[in,out] code the code, with its lengths
 * @param[in] n_symbols the number of symbols
 */
CERVER_HIDDEN void deflate_huffman_codes (DeflateCode *code, const unsigned int n_symbols);

/**
 * @brief Looks for the longest match of the position in the chain of its hash.
 *
 * @param[in,out] deflate the compressor; CerverDeflate::match_start is set when a longer match is found
 * @param[in] candidate the first position of the chain
 * @return the length of the longest match, CerverDeflate::previous_length when there is no longer one
 */
CERVER_HIDDEN u32 deflate_match_longest (CerverDeflate *deflate, u32 candidate);

/**
 * @brief Writes bits into the pending bytes.
 *
 * @param[in,out] deflate the compressor
 * @param[in] value the bits, the first one is the lowest
 * @param[in] count how many bits, 16 at most
 */
CERVER_HIDDEN void deflate_bits_put (CerverDeflate *deflate, const u32 value, const unsigned int count);

/**
 * @brief Writes zeros until the next whole byte.
 *
 * @param[in,out] deflate the compressor
 */
CERVER_HIDDEN void deflate_bits_align (CerverDeflate *deflate);

/**
 * @brief Writes the block of the symbols of the compressor with the cheapest of its three forms, and starts the
 * next one.
 *
 * @param[in,out] deflate the compressor, with its pending bytes empty
 * @param[in] last the block is the last one of the stream
 */
CERVER_HIDDEN void deflate_block_write (CerverDeflate *deflate, const bool last);

/**
 * @brief Writes a block without compression.
 *
 * @param[in,out] deflate the compressor
 * @param[in] data the bytes of the block
 * @param[in] length the number of bytes, #DEFLATE_STORED_MAX at most
 * @param[in] last the block is the last one of the stream
 */
CERVER_HIDDEN void deflate_block_stored (
	CerverDeflate *deflate, const u8 *data, const u32 length, const bool last
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
