#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/zstd.h"
#include "cerver/compression/zstd/internal.h"

// the frames of RFC 8878 section 3.1. A block is always whole when it is decoded: a frame that is in memory gives them
// from it, and one that arrives in pieces gathers each one first

#pragma region results

const char *cerver_zstd_result_to_string (const CerverZstdResult result) {

	switch (result) {
		#define XX(num, name, description) case CERVER_ZSTD_RESULT_##name: return #description;
		CERVER_ZSTD_RESULT_MAP (XX)
		#undef XX

		default: break;
	}

	return cerver_zstd_result_to_string (CERVER_ZSTD_RESULT_INVALID);

}

#pragma endregion

#pragma region header

#define ZSTD_DESCRIPTOR_SIZE				1

#define ZSTD_DESCRIPTOR_CONTENT_SHIFT		6
#define ZSTD_DESCRIPTOR_SINGLE				0x20
#define ZSTD_DESCRIPTOR_RESERVED			0x08
#define ZSTD_DESCRIPTOR_CHECKSUM			0x04
#define ZSTD_DESCRIPTOR_DICTIONARY			0x03

#define ZSTD_WINDOW_MIN_BITS				10
#define ZSTD_WINDOW_MANTISSA				0x07

// a content of two bytes starts after the ones that fit in one
#define ZSTD_CONTENT_SIZE_2					256

typedef struct ZstdHeader {

	u64 window;
	bool has_content_size;
	u64 content_size;
	bool has_checksum;
	size_t block_max;

} ZstdHeader;

static const u8 zstd_dictionary_sizes[] = { 0, 1, 2, 4 };
static const u8 zstd_content_sizes[] = { 0, 2, 4, 8 };

static size_t zstd_header_content_bytes (const u8 descriptor) {

	const size_t bytes = zstd_content_sizes[descriptor >> ZSTD_DESCRIPTOR_CONTENT_SHIFT];

	return (!bytes && (descriptor & ZSTD_DESCRIPTOR_SINGLE)) ? 1 : bytes;

}

// the bytes of a header with its descriptor
static size_t zstd_header_size (const u8 descriptor) {

	return ZSTD_DESCRIPTOR_SIZE + ((descriptor & ZSTD_DESCRIPTOR_SINGLE) ? 0 : 1)
		+ zstd_dictionary_sizes[descriptor & ZSTD_DESCRIPTOR_DICTIONARY] + zstd_header_content_bytes (descriptor);

}

static u64 zstd_header_window (const u8 value) {

	const u64 base = (u64) 1 << (ZSTD_WINDOW_MIN_BITS + (value >> 3));

	return base + ((base / 8) * (value & ZSTD_WINDOW_MANTISSA));

}

// returns CERVER_ZSTD_RESULT_OK for a frame that can be read
static CerverZstdResult zstd_header_read (ZstdHeader *header, const u8 *bytes) {

	const u8 descriptor = bytes[0];
	const bool single = (descriptor & ZSTD_DESCRIPTOR_SINGLE);
	const size_t dictionary_bytes = zstd_dictionary_sizes[descriptor & ZSTD_DESCRIPTOR_DICTIONARY];
	const size_t content_bytes = zstd_header_content_bytes (descriptor);

	const u8 *dictionary = bytes + ZSTD_DESCRIPTOR_SIZE + (single ? 0 : 1);

	header->has_checksum = (descriptor & ZSTD_DESCRIPTOR_CHECKSUM);
	header->has_content_size = (content_bytes > 0);
	header->content_size = zstd_read (dictionary + dictionary_bytes, content_bytes)
		+ ((content_bytes == 2) ? ZSTD_CONTENT_SIZE_2 : 0);

	header->window = single ? header->content_size : zstd_header_window (bytes[ZSTD_DESCRIPTOR_SIZE]);
	header->block_max = (header->window < ZSTD_BLOCK_MAX_SIZE) ? (size_t) header->window : ZSTD_BLOCK_MAX_SIZE;

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	if (descriptor & ZSTD_DESCRIPTOR_RESERVED) result = CERVER_ZSTD_RESULT_INVALID;

	else if (zstd_read (dictionary, dictionary_bytes) || (header->window > CERVER_ZSTD_WINDOW_MAX)) {
		result = CERVER_ZSTD_RESULT_UNSUPPORTED;
	}

	return result;

}

#pragma endregion

#pragma region block

typedef struct ZstdTable {

	bool ready;
	unsigned int bits;
	ZstdFseCell cells[1 << ZSTD_FSE_MAX_BITS];

} ZstdTable;

// what a block leaves to the next one, and the literals of the one that is decoded
typedef struct ZstdBlocks {

	u32 repeats[ZSTD_REPEATS];

	ZstdHuffman huffman;

	ZstdTable literals_table;
	ZstdTable offsets_table;
	ZstdTable matches_table;

	u8 literals[ZSTD_BLOCK_MAX_SIZE];

} ZstdBlocks;

// where a block is written: what is before the position is the content that its matches can use
typedef struct ZstdOutput {

	u8 *bytes;
	size_t position;
	size_t room;
	size_t window;
	size_t block_max;

} ZstdOutput;

typedef struct ZstdLiteralsRead {

	const u8 *bytes;
	size_t left;

} ZstdLiteralsRead;

static void zstd_blocks_init (ZstdBlocks *blocks) {

	blocks->repeats[0] = 1;
	blocks->repeats[1] = 4;
	blocks->repeats[2] = 8;

	blocks->huffman.max_bits = 0;

	blocks->literals_table.ready = false;
	blocks->offsets_table.ready = false;
	blocks->matches_table.ready = false;

}

// a content that does not fit is over the limit of who reads it, or over the one of any block
static CerverZstdResult zstd_output_check (const ZstdOutput *output, const size_t written, const size_t length) {

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	if (length > (output->block_max - written)) result = CERVER_ZSTD_RESULT_INVALID;
	else if (length > (output->room - written)) result = CERVER_ZSTD_RESULT_LIMIT;

	return result;

}

// the four streams of the literals: the sizes of the first three are before them
static bool zstd_literals_streams (
	ZstdBlocks *blocks, const u8 *bytes, const size_t size, const size_t length
) {

	enum { STREAMS = 4, JUMP = 6 };

	const size_t part = (length + (STREAMS - 1)) / STREAMS;

	bool valid = (size > JUMP) && (length >= JUMP) && ((part * (STREAMS - 1)) <= length);

	size_t offset = JUMP;
	for (unsigned int idx = 0; valid && (idx < STREAMS); idx++) {
		const bool last = (idx == (STREAMS - 1));

		const size_t stream = last ? (size - offset) : zstd_read16 (bytes + (idx * sizeof (u16)));
		const size_t written = part * idx;

		valid = (stream <= (size - offset)) && zstd_huffman_decode (
			&blocks->huffman, bytes + offset, stream,
			blocks->literals + written, last ? (length - written) : part
		);

		offset += stream;
	}

	return valid;

}

// the literals with a Huffman code, that is the one of the block before for the ones without a tree
// returns the bytes of the section, 0 when it is not valid
static size_t zstd_literals_compressed (
	ZstdBlocks *blocks, const u8 *bytes, const size_t size, const size_t block_max, ZstdLiteralsRead *literals
) {

	static const u8 head_sizes[] = { 3, 3, 4, 5 };
	static const u8 length_bits[] = { 10, 10, 14, 18 };

	const ZstdLiterals type = (ZstdLiterals) (bytes[0] & 3);
	const unsigned int format = (bytes[0] >> 2) & 3;

	const size_t head_size = head_sizes[format];
	if (size < head_size) return 0;

	const u64 head = zstd_read (bytes, head_size) >> 4;
	const u64 mask = ((u64) 1 << length_bits[format]) - 1;
	const size_t length = (size_t) (head & mask);
	const size_t compressed = (size_t) ((head >> length_bits[format]) & mask);

	if ((length > block_max) || (compressed > (size - head_size))) return 0;

	const u8 *streams = bytes + head_size;
	size_t tree = 0;

	if (type == ZSTD_LITERALS_COMPRESSED) {
		tree = zstd_huffman_read (&blocks->huffman, streams, compressed);
		if (!tree) return 0;
	}

	else if (!blocks->huffman.max_bits) return 0;

	const bool valid = format ?
		zstd_literals_streams (blocks, streams + tree, compressed - tree, length) :
		zstd_huffman_decode (&blocks->huffman, streams + tree, compressed - tree, blocks->literals, length);

	literals->bytes = blocks->literals;
	literals->left = length;

	return valid ? (head_size + compressed) : 0;

}

static size_t zstd_literals_plain (
	ZstdBlocks *blocks, const u8 *bytes, const size_t size, const size_t block_max, ZstdLiteralsRead *literals
) {

	static const u8 head_sizes[] = { 1, 2, 1, 3 };

	const ZstdLiterals type = (ZstdLiterals) (bytes[0] & 3);
	const unsigned int format = (bytes[0] >> 2) & 3;

	const size_t head_size = head_sizes[format];
	if (size < head_size) return 0;

	const size_t length = (size_t) (zstd_read (bytes, head_size) >> ((head_size == 1) ? 3 : 4));
	const size_t taken = (type == ZSTD_LITERALS_RLE) ? 1 : length;

	if ((length > block_max) || (taken > (size - head_size))) return 0;

	literals->bytes = bytes + head_size;
	literals->left = length;

	if (type == ZSTD_LITERALS_RLE) {
		(void) memset (blocks->literals, bytes[head_size], length);
		literals->bytes = blocks->literals;
	}

	return head_size + taken;

}

static size_t zstd_literals_read (
	ZstdBlocks *blocks, const u8 *bytes, const size_t size, const size_t block_max, ZstdLiteralsRead *literals
) {

	size_t taken = 0;

	if (size) {
		taken = ((bytes[0] & 3) < ZSTD_LITERALS_COMPRESSED) ?
			zstd_literals_plain (blocks, bytes, size, block_max, literals) :
			zstd_literals_compressed (blocks, bytes, size, block_max, literals);
	}

	return taken;

}

// one of the three codes of the sequences
typedef struct ZstdCodeKind {

	const i16 *defaults;
	unsigned int default_symbols;
	unsigned int default_bits;
	unsigned int max_symbols;
	unsigned int max_bits;

} ZstdCodeKind;

static const ZstdCodeKind zstd_kind_literals = {
	zstd_literal_default, ZSTD_LITERAL_CODES, ZSTD_LITERAL_DEFAULT_BITS, ZSTD_LITERAL_CODES, ZSTD_LITERAL_TABLE_BITS
};

static const ZstdCodeKind zstd_kind_offsets = {
	zstd_offset_default, ZSTD_OFFSET_DEFAULT_CODES, ZSTD_OFFSET_DEFAULT_BITS, ZSTD_OFFSET_CODES, ZSTD_OFFSET_TABLE_BITS
};

static const ZstdCodeKind zstd_kind_matches = {
	zstd_match_default, ZSTD_MATCH_CODES, ZSTD_MATCH_DEFAULT_BITS, ZSTD_MATCH_CODES, ZSTD_MATCH_TABLE_BITS
};

// takes the table of a code from the bytes, that move after it
static bool zstd_table_read (
	ZstdTable *table, const ZstdCodeKind *kind, const ZstdMode mode, const u8 **bytes, size_t *size
) {

	i16 probabilities[ZSTD_FSE_MAX_SYMBOLS];
	unsigned int n_symbols = 0;
	size_t taken = 0;

	bool valid = true;

	switch (mode) {
		case ZSTD_MODE_DEFAULT:
			table->bits = kind->default_bits;
			zstd_fse_build (kind->defaults, kind->default_symbols, table->bits, table->cells);
			break;

		case ZSTD_MODE_RLE:
			valid = *size && ((*bytes)[0] < kind->max_symbols);
			if (valid) {
				table->bits = 0;
				table->cells[0] = (ZstdFseCell) { 0, (*bytes)[0], 0 };
				taken = 1;
			}
			break;

		case ZSTD_MODE_FSE:
			taken = zstd_fse_read (
				*bytes, *size, kind->max_bits, kind->max_symbols, probabilities, &n_symbols, &table->bits
			);
			valid = (taken > 0);
			if (valid) zstd_fse_build (probabilities, n_symbols, table->bits, table->cells);
			break;

		case ZSTD_MODE_REPEAT:
			valid = table->ready;
			break;

		default: valid = false; break;
	}

	table->ready = valid;

	*bytes += taken;
	*size -= taken;

	return valid;

}

// returns the bytes of the number of sequences, 0 when they are not there
static size_t zstd_sequences_count (const u8 *bytes, const size_t size, unsigned int *count) {

	const u8 head = size ? bytes[0] : 0;

	size_t taken = 1;
	if (head == 0xFF) taken = 3;
	else if (head >= 0x80) taken = 2;

	if (taken > size) taken = 0;

	switch (taken) {
		case 1: *count = head; break;
		case 2: *count = ((unsigned int) (head - 0x80) << 8) + bytes[1]; break;
		case 3: *count = (unsigned int) zstd_read16 (bytes + 1) + 0x7F00; break;
		default: *count = 0; break;
	}

	return taken;

}

// the offset of a sequence: a value over the repeated ones is a new one, and moves them; the others say which one is
// used again, one place later when no literal is before the match
// returns 0 for one that is not valid
static u32 zstd_offset (u32 *repeats, const u32 value, const bool no_literals) {

	u32 offset = 0;

	if (value > ZSTD_REPEATS) {
		offset = value - ZSTD_REPEATS;

		repeats[2] = repeats[1];
		repeats[1] = repeats[0];
		repeats[0] = offset;
	}

	else {
		const unsigned int place = value - 1 + (no_literals ? 1 : 0);

		offset = (place < ZSTD_REPEATS) ? repeats[place] : (repeats[0] - 1);

		if (place) {
			if (place > 1) repeats[2] = repeats[1];
			repeats[1] = repeats[0];
			repeats[0] = offset;
		}
	}

	return offset;

}

// a match can repeat what it writes
static void zstd_match_copy (u8 *output, const size_t offset, const size_t length) {

	const u8 *from = output - offset;

	if (offset >= length) (void) memcpy (output, from, length);

	else if (offset == 1) (void) memset (output, *from, length);

	else {
		size_t copied = 0;

		// the bytes that a step reads were all written before it
		if (offset >= sizeof (u64)) {
			while ((length - copied) >= sizeof (u64)) {
				(void) memcpy (output + copied, from + copied, sizeof (u64));
				copied += sizeof (u64);
			}
		}

		while (copied < length) {
			output[copied] = from[copied];
			copied += 1;
		}
	}

}

typedef struct ZstdSequence {

	size_t literals;
	size_t match;
	u32 offset;

} ZstdSequence;

static CerverZstdResult zstd_sequence_run (
	const ZstdOutput *output, ZstdLiteralsRead *literals, const ZstdSequence *sequence, size_t *written
) {

	const size_t length = sequence->literals + sequence->match;
	const size_t before = output->position + *written + sequence->literals;

	CerverZstdResult result = zstd_output_check (output, *written, length);

	if (
		(sequence->literals > literals->left)
		|| !sequence->offset || (sequence->offset > before) || (sequence->offset > output->window)
	) {
		result = CERVER_ZSTD_RESULT_INVALID;
	}

	if (!result) {
		u8 *bytes = output->bytes + output->position + *written;

		(void) memcpy (bytes, literals->bytes, sequence->literals);
		literals->bytes += sequence->literals;
		literals->left -= sequence->literals;

		zstd_match_copy (bytes + sequence->literals, sequence->offset, sequence->match);

		*written += length;
	}

	return result;

}

static CerverZstdResult zstd_sequences_run (
	ZstdBlocks *blocks, ZstdBits *bits, const unsigned int count,
	const ZstdOutput *output, ZstdLiteralsRead *literals, size_t *written
) {

	const ZstdFseCell *literal_cells = blocks->literals_table.cells;
	const ZstdFseCell *offset_cells = blocks->offsets_table.cells;
	const ZstdFseCell *match_cells = blocks->matches_table.cells;

	const ZstdFseCell *literal = literal_cells + zstd_bits_take (bits, blocks->literals_table.bits);
	const ZstdFseCell *offset = offset_cells + zstd_bits_take (bits, blocks->offsets_table.bits);
	const ZstdFseCell *match = match_cells + zstd_bits_take (bits, blocks->matches_table.bits);

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	for (unsigned int idx = 0; !result && (idx < count); idx++) {
		const ZstdCode *literal_code = &zstd_literal_codes[literal->symbol];
		const ZstdCode *match_code = &zstd_match_codes[match->symbol];

		// the code of an offset is how many bits it has after its first one
		const u32 offset_value = (1U << offset->symbol) + (u32) zstd_bits_take (bits, offset->symbol);

		ZstdSequence sequence = { 0, 0, 0 };
		sequence.match = match_code->base + (size_t) zstd_bits_take (bits, match_code->bits);
		sequence.literals = literal_code->base + (size_t) zstd_bits_take (bits, literal_code->bits);
		sequence.offset = zstd_offset (blocks->repeats, offset_value, !sequence.literals);

		if (idx < (count - 1)) {
			literal = literal_cells + literal->base + zstd_bits_take (bits, literal->bits);
			match = match_cells + match->base + zstd_bits_take (bits, match->bits);
			offset = offset_cells + offset->base + zstd_bits_take (bits, offset->bits);
		}

		result = (bits->left >= 0) ?
			zstd_sequence_run (output, literals, &sequence, written) : CERVER_ZSTD_RESULT_INVALID;
	}

	return (!result && bits->left) ? CERVER_ZSTD_RESULT_INVALID : result;

}

static CerverZstdResult zstd_sequences_read (
	ZstdBlocks *blocks, const u8 *bytes, size_t size,
	const ZstdOutput *output, ZstdLiteralsRead *literals, size_t *written
) {

	unsigned int count = 0;
	const size_t head = zstd_sequences_count (bytes, size, &count);

	if (!head) return CERVER_ZSTD_RESULT_INVALID;

	bytes += head;
	size -= head;

	// a block without sequences ends there
	if (!count) return size ? CERVER_ZSTD_RESULT_INVALID : CERVER_ZSTD_RESULT_OK;

	const u8 modes = size ? bytes[0] : 0xFF;
	if (modes & 3) return CERVER_ZSTD_RESULT_INVALID;

	bytes += 1;
	size -= 1;

	ZstdBits bits;

	const bool valid =
		zstd_table_read (&blocks->literals_table, &zstd_kind_literals, (ZstdMode) (modes >> 6), &bytes, &size)
		&& zstd_table_read (&blocks->offsets_table, &zstd_kind_offsets, (ZstdMode) ((modes >> 4) & 3), &bytes, &size)
		&& zstd_table_read (&blocks->matches_table, &zstd_kind_matches, (ZstdMode) ((modes >> 2) & 3), &bytes, &size)
		&& zstd_bits_init (&bits, bytes, size);

	return valid ?
		zstd_sequences_run (blocks, &bits, count, output, literals, written) : CERVER_ZSTD_RESULT_INVALID;

}

static CerverZstdResult zstd_block_compressed (
	ZstdBlocks *blocks, const u8 *bytes, const size_t size, const ZstdOutput *output, size_t *written
) {

	ZstdLiteralsRead literals = { NULL, 0 };

	const size_t taken = zstd_literals_read (blocks, bytes, size, output->block_max, &literals);

	CerverZstdResult result = taken ?
		zstd_sequences_read (blocks, bytes + taken, size - taken, output, &literals, written) :
		CERVER_ZSTD_RESULT_INVALID;

	// the literals that are left follow the last match
	if (!result) result = zstd_output_check (output, *written, literals.left);

	if (!result && literals.left) {
		(void) memcpy (output->bytes + output->position + *written, literals.bytes, literals.left);
		*written += literals.left;
	}

	return result;

}

typedef struct ZstdBlockHeader {

	bool last;
	ZstdBlock type;
	size_t size;

} ZstdBlockHeader;

static ZstdBlockHeader zstd_block_header (const u8 *bytes) {

	const u32 value = (u32) zstd_read (bytes, ZSTD_BLOCK_HEADER_SIZE);

	const ZstdBlockHeader header = { (value & 1) != 0, (ZstdBlock) ((value >> 1) & 3), value >> 3 };

	return header;

}

// the bytes that follow the header of a block
static size_t zstd_block_bytes (const ZstdBlockHeader *header) {

	return (header->type == ZSTD_BLOCK_RLE) ? 1 : header->size;

}

static bool zstd_block_valid (const ZstdBlockHeader *header, const size_t block_max) {

	return (header->type != ZSTD_BLOCK_RESERVED) && (header->size <= block_max);

}

static CerverZstdResult zstd_block_decode (
	ZstdBlocks *blocks, const ZstdBlockHeader *header, const u8 *bytes, const ZstdOutput *output, size_t *written
) {

	*written = 0;

	if (header->type == ZSTD_BLOCK_COMPRESSED) {
		return zstd_block_compressed (blocks, bytes, header->size, output, written);
	}

	const CerverZstdResult result = zstd_output_check (output, 0, header->size);

	if (!result && header->size) {
		u8 *start = output->bytes + output->position;

		if (header->type == ZSTD_BLOCK_RLE) (void) memset (start, bytes[0], header->size);
		else (void) memcpy (start, bytes, header->size);

		*written = header->size;
	}

	return result;

}

#pragma endregion

#pragma region whole

typedef struct ZstdInput {

	const u8 *bytes;
	size_t left;

} ZstdInput;

// the next bytes of the input, NULL when it does not have them
static const u8 *zstd_input_take (ZstdInput *input, const size_t size) {

	const u8 *bytes = NULL;

	if (size <= input->left) {
		bytes = input->bytes;

		input->bytes += size;
		input->left -= size;
	}

	return bytes;

}

// takes the magic of a frame, and the frames before it that are skipped
static bool zstd_input_magic (ZstdInput *input) {

	bool found = false;
	bool more = true;
	while (more) {
		const u8 *magic = zstd_input_take (input, ZSTD_MAGIC_SIZE);

		more = false;

		if (magic) {
			found = (zstd_read32 (magic) == ZSTD_MAGIC);

			if ((zstd_read32 (magic) & ZSTD_SKIPPABLE_MASK) == ZSTD_SKIPPABLE_MAGIC) {
				const u8 *size = zstd_input_take (input, sizeof (u32));
				more = size && zstd_input_take (input, zstd_read32 (size));
			}
		}
	}

	return found;

}

static CerverZstdResult zstd_input_header (ZstdInput *input, ZstdHeader *header) {

	CerverZstdResult result = CERVER_ZSTD_RESULT_INVALID;

	if (zstd_input_magic (input) && input->left) {
		const u8 *bytes = zstd_input_take (input, zstd_header_size (input->bytes[0]));
		if (bytes) result = zstd_header_read (header, bytes);
	}

	return result;

}

static CerverZstdResult zstd_input_checksum (ZstdInput *input, const u8 *content, const size_t length) {

	const u8 *checksum = zstd_input_take (input, ZSTD_CHECKSUM_SIZE);

	ZstdHash hash;
	zstd_hash_init (&hash);
	zstd_hash_update (&hash, content, length);

	return (checksum && (zstd_read32 (checksum) == (u32) zstd_hash_end (&hash))) ?
		CERVER_ZSTD_RESULT_END : CERVER_ZSTD_RESULT_INVALID;

}

static CerverZstdResult zstd_input_frame (
	ZstdInput *input, const ZstdHeader *header, ZstdBlocks *blocks, u8 *content, const size_t limit, size_t *length
) {

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	bool last = false;
	while (!result && !last) {
		const u8 *head = zstd_input_take (input, ZSTD_BLOCK_HEADER_SIZE);
		if (!head) return CERVER_ZSTD_RESULT_INVALID;

		const ZstdBlockHeader block = zstd_block_header (head);
		const u8 *bytes = zstd_block_valid (&block, header->block_max) ?
			zstd_input_take (input, zstd_block_bytes (&block)) : NULL;
		if (!bytes) return CERVER_ZSTD_RESULT_INVALID;

		const ZstdOutput output = {
			content, *length, limit - *length, (size_t) header->window, header->block_max
		};

		size_t written = 0;
		result = zstd_block_decode (blocks, &block, bytes, &output, &written);
		if (!result) *length += written;

		if (!result && header->has_content_size && (*length > header->content_size)) {
			result = CERVER_ZSTD_RESULT_INVALID;
		}

		last = block.last;
	}

	if (!result) {
		if (header->has_content_size && (*length != header->content_size)) result = CERVER_ZSTD_RESULT_INVALID;
		else if (header->has_checksum) result = zstd_input_checksum (input, content, *length);
		else result = CERVER_ZSTD_RESULT_END;
	}

	return result;

}

CerverZstdResult cerver_zstd_decompress (
	const void *data, const size_t length,
	void *output, const size_t limit,
	size_t *decompressed_length, size_t *consumed
) {

	CerverZstdResult result = CERVER_ZSTD_RESULT_INVALID;

	size_t written = 0;
	ZstdInput input = { (const u8 *) data, data ? length : 0 };

	if (data && (output || !limit)) {
		// a content without bytes has nowhere to be written
		u8 nothing = 0;

		ZstdHeader header;
		result = zstd_input_header (&input, &header);

		// nothing is allocated for a content that says that it does not fit
		if (!result && header.has_content_size && (header.content_size > limit)) result = CERVER_ZSTD_RESULT_LIMIT;

		if (!result) {
			ZstdBlocks *blocks = (ZstdBlocks *) malloc (sizeof (ZstdBlocks));
			if (blocks) {
				zstd_blocks_init (blocks);

				result = zstd_input_frame (&input, &header, blocks, output ? (u8 *) output : &nothing, limit, &written);

				free (blocks);
			}

			else result = CERVER_ZSTD_RESULT_MEMORY;
		}
	}

	if (decompressed_length) *decompressed_length = written;
	if (consumed) *consumed = data ? (length - input.left) : 0;

	return result;

}

#pragma endregion

#pragma region pieces

// what the next bytes of the input are
typedef enum ZstdStage {

	ZSTD_STAGE_MAGIC		= 0,
	ZSTD_STAGE_SKIP_SIZE	= 1,
	ZSTD_STAGE_SKIP			= 2,
	ZSTD_STAGE_DESCRIPTOR	= 3,
	ZSTD_STAGE_HEADER		= 4,
	ZSTD_STAGE_BLOCK_HEADER	= 5,
	ZSTD_STAGE_BLOCK		= 6,
	ZSTD_STAGE_CHECKSUM		= 7,
	ZSTD_STAGE_END			= 8

} ZstdStage;

struct CerverZstdInflate {

	u64 limit;

	ZstdStage stage;
	// what ended the frame, CERVER_ZSTD_RESULT_OK until then
	CerverZstdResult result;

	// the bytes of the stage that arrived, and how many it needs
	size_t gathered;
	size_t wanted;

	ZstdHeader header;
	ZstdBlockHeader block;

	u64 total;
	ZstdHash hash;

	// the content that the matches can use, with what was not given yet at its end
	u8 *window;
	size_t capacity;
	size_t used;
	size_t given;

	ZstdBlocks blocks;

	u8 input[ZSTD_BLOCK_MAX_SIZE];

};

static void zstd_inflate_stage (CerverZstdInflate *zstd, const ZstdStage stage, const size_t wanted) {

	zstd->stage = stage;
	zstd->gathered = 0;
	zstd->wanted = wanted;

}

CerverZstdInflate *cerver_zstd_inflate_create (void) {

	CerverZstdInflate *zstd = (CerverZstdInflate *) malloc (sizeof (CerverZstdInflate));
	if (zstd) {
		zstd->limit = 0;
		zstd->window = NULL;
		zstd->capacity = 0;

		cerver_zstd_inflate_reset (zstd);
	}

	return zstd;

}

void cerver_zstd_inflate_delete (CerverZstdInflate *zstd) {

	if (zstd) {
		free (zstd->window);

		free (zstd);
	}

}

void cerver_zstd_inflate_reset (CerverZstdInflate *zstd) {

	if (zstd) {
		zstd->result = CERVER_ZSTD_RESULT_OK;
		zstd->total = 0;
		zstd->used = 0;
		zstd->given = 0;

		zstd_blocks_init (&zstd->blocks);

		zstd_inflate_stage (zstd, ZSTD_STAGE_MAGIC, ZSTD_MAGIC_SIZE);
	}

}

void cerver_zstd_inflate_set_limit (CerverZstdInflate *zstd, const u64 limit) {

	if (zstd) zstd->limit = limit;

}

// place for the content of the next block after what its matches can use. The memory grows with the content, and once
// it has all that it can the last window moves to its start: never before as much content as half of it, or as a whole
// block, was added, so blocks of a few bytes do not move it each time
static CerverZstdResult zstd_inflate_reserve (CerverZstdInflate *zstd) {

	const size_t window = (size_t) zstd->header.window;
	// a frame without content has a place too, so there is always one to write to
	const size_t block = zstd->header.block_max ? zstd->header.block_max : 1;
	const size_t most = window + block + (((window / 2) > block) ? (window / 2) : block);

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	if ((zstd->used + block) > zstd->capacity) {
		if (zstd->capacity < most) {
			size_t capacity = (zstd->capacity * 2) + block;
			if (capacity < (zstd->used + block)) capacity = zstd->used + block;
			if (capacity > most) capacity = most;

			u8 *bytes = (u8 *) realloc (zstd->window, capacity);
			if (bytes) {
				zstd->window = bytes;
				zstd->capacity = capacity;
			}

			else result = CERVER_ZSTD_RESULT_MEMORY;
		}

		if (!result && ((zstd->used + block) > zstd->capacity)) {
			(void) memmove (zstd->window, zstd->window + (zstd->used - window), window);
			zstd->used = window;
			zstd->given = window;
		}
	}

	return result;

}

static CerverZstdResult zstd_inflate_block (CerverZstdInflate *zstd) {

	CerverZstdResult result = zstd_inflate_reserve (zstd);

	if (!result) {
		u64 left = ZSTD_BLOCK_MAX_SIZE;

		// it can be lower than what was given already
		if (zstd->limit) left = (zstd->limit > zstd->total) ? (zstd->limit - zstd->total) : 0;

		const ZstdOutput output = {
			zstd->window, zstd->used,
			(left < ZSTD_BLOCK_MAX_SIZE) ? (size_t) left : ZSTD_BLOCK_MAX_SIZE,
			(size_t) zstd->header.window, zstd->header.block_max
		};

		size_t written = 0;
		result = zstd_block_decode (&zstd->blocks, &zstd->block, zstd->input, &output, &written);

		if (!result) {
			if (zstd->header.has_checksum) zstd_hash_update (&zstd->hash, zstd->window + zstd->used, written);

			zstd->used += written;
			zstd->total += written;

			const bool wrong = zstd->header.has_content_size && (
				(zstd->total > zstd->header.content_size)
				|| (zstd->block.last && (zstd->total != zstd->header.content_size))
			);

			if (wrong) result = CERVER_ZSTD_RESULT_INVALID;
		}
	}

	if (!zstd->block.last) zstd_inflate_stage (zstd, ZSTD_STAGE_BLOCK_HEADER, ZSTD_BLOCK_HEADER_SIZE);
	else if (zstd->header.has_checksum) zstd_inflate_stage (zstd, ZSTD_STAGE_CHECKSUM, ZSTD_CHECKSUM_SIZE);
	else zstd_inflate_stage (zstd, ZSTD_STAGE_END, 0);

	return result;

}

static CerverZstdResult zstd_inflate_magic (CerverZstdInflate *zstd) {

	const u32 magic = zstd_read32 (zstd->input);

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	if (magic == ZSTD_MAGIC) zstd_inflate_stage (zstd, ZSTD_STAGE_DESCRIPTOR, ZSTD_DESCRIPTOR_SIZE);

	else if ((magic & ZSTD_SKIPPABLE_MASK) == ZSTD_SKIPPABLE_MAGIC) {
		zstd_inflate_stage (zstd, ZSTD_STAGE_SKIP_SIZE, sizeof (u32));
	}

	else result = CERVER_ZSTD_RESULT_INVALID;

	return result;

}

static CerverZstdResult zstd_inflate_header (CerverZstdInflate *zstd) {

	CerverZstdResult result = zstd_header_read (&zstd->header, zstd->input);

	// a content that says that it does not fit is refused before its first block
	if (!result && zstd->limit && zstd->header.has_content_size && (zstd->header.content_size > zstd->limit)) {
		result = CERVER_ZSTD_RESULT_LIMIT;
	}

	zstd_hash_init (&zstd->hash);

	zstd_inflate_stage (zstd, ZSTD_STAGE_BLOCK_HEADER, ZSTD_BLOCK_HEADER_SIZE);

	return result;

}

static CerverZstdResult zstd_inflate_block_header (CerverZstdInflate *zstd) {

	zstd->block = zstd_block_header (zstd->input);

	const bool valid = zstd_block_valid (&zstd->block, zstd->header.block_max);

	if (valid) zstd_inflate_stage (zstd, ZSTD_STAGE_BLOCK, zstd_block_bytes (&zstd->block));

	return valid ? CERVER_ZSTD_RESULT_OK : CERVER_ZSTD_RESULT_INVALID;

}

// all the bytes of the stage arrived
static CerverZstdResult zstd_inflate_step (CerverZstdInflate *zstd) {

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;

	switch (zstd->stage) {
		case ZSTD_STAGE_MAGIC: result = zstd_inflate_magic (zstd); break;

		case ZSTD_STAGE_SKIP_SIZE:
			zstd_inflate_stage (zstd, ZSTD_STAGE_SKIP, zstd_read32 (zstd->input));
			break;

		case ZSTD_STAGE_SKIP: zstd_inflate_stage (zstd, ZSTD_STAGE_MAGIC, ZSTD_MAGIC_SIZE); break;

		// the first byte stays: it is one of the header
		case ZSTD_STAGE_DESCRIPTOR:
			zstd->stage = ZSTD_STAGE_HEADER;
			zstd->wanted = zstd_header_size (zstd->input[0]);
			break;

		case ZSTD_STAGE_HEADER: result = zstd_inflate_header (zstd); break;

		case ZSTD_STAGE_BLOCK_HEADER: result = zstd_inflate_block_header (zstd); break;

		case ZSTD_STAGE_BLOCK: result = zstd_inflate_block (zstd); break;

		case ZSTD_STAGE_CHECKSUM:
			result = (zstd_read32 (zstd->input) == (u32) zstd_hash_end (&zstd->hash)) ?
				CERVER_ZSTD_RESULT_OK : CERVER_ZSTD_RESULT_INVALID;
			zstd_inflate_stage (zstd, ZSTD_STAGE_END, 0);
			break;

		default: result = CERVER_ZSTD_RESULT_END; break;
	}

	return result;

}

static void zstd_inflate_gather (CerverZstdInflate *zstd, const u8 **input, size_t *input_size) {

	const size_t missing = zstd->wanted - zstd->gathered;
	const size_t taken = (*input_size < missing) ? *input_size : missing;

	if (taken) {
		if (zstd->stage != ZSTD_STAGE_SKIP) (void) memcpy (zstd->input + zstd->gathered, *input, taken);

		zstd->gathered += taken;
		*input += taken;
		*input_size -= taken;
	}

}

static size_t zstd_inflate_give (CerverZstdInflate *zstd, u8 *output, const size_t room) {

	const size_t waits = zstd->used - zstd->given;
	const size_t taken = (room < waits) ? room : waits;

	if (taken) {
		(void) memcpy (output, zstd->window + zstd->given, taken);
		zstd->given += taken;
	}

	return taken;

}

CerverZstdResult cerver_zstd_inflate_run (
	CerverZstdInflate *zstd,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
) {

	if (produced) *produced = 0;

	if (!zstd || !input || !input_size || !produced || (*input_size && !*input) || (output_size && !output)) {
		return CERVER_ZSTD_RESULT_INVALID;
	}

	bool more = true;
	while (more) {
		if (output) *produced += zstd_inflate_give (zstd, output + *produced, output_size - *produced);

		// what a block gave is taken before anything that follows it, also before an error
		more = !zstd->result && (zstd->used == zstd->given);

		if (more) {
			zstd_inflate_gather (zstd, input, input_size);

			more = (zstd->gathered == zstd->wanted);
			if (more) zstd->result = zstd_inflate_step (zstd);
		}
	}

	return (zstd->used == zstd->given) ? zstd->result : CERVER_ZSTD_RESULT_OK;

}

#pragma endregion
