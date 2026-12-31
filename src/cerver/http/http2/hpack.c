#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/huffman.h"
#include "cerver/http/http2/internal.h"

// the representations of a field (RFC 7541 section 6): the bits of the first byte that tell each one,
// and the bits of the prefix of its integer
#define HTTP2_HPACK_INDEXED_BIT					0x80
#define HTTP2_HPACK_INDEXED_PREFIX				7

#define HTTP2_HPACK_INCREMENTAL_MASK			0xC0
#define HTTP2_HPACK_INCREMENTAL_BITS			0x40
#define HTTP2_HPACK_INCREMENTAL_PREFIX			6

#define HTTP2_HPACK_UPDATE_MASK					0xE0
#define HTTP2_HPACK_UPDATE_BITS					0x20
#define HTTP2_HPACK_UPDATE_PREFIX				5

// a literal without indexing has no bits, one that is never indexed has this one
#define HTTP2_HPACK_NEVER_BIT					0x10
#define HTTP2_HPACK_LITERAL_PREFIX				4

// a string literal (RFC 7541 section 5.2): the bit of the Huffman code and the prefix of its length
#define HTTP2_HPACK_HUFFMAN_BIT					0x80
#define HTTP2_HPACK_STRING_PREFIX				7

// an integer (RFC 7541 section 5.1): the bytes after the prefix have 7 bits and a bit that says that another follows
#define HTTP2_HPACK_INTEGER_MIN_PREFIX			1
#define HTTP2_HPACK_INTEGER_MAX_PREFIX			8
#define HTTP2_HPACK_INTEGER_BYTE_BITS			7
#define HTTP2_HPACK_INTEGER_BYTE_VALUES			(1 << HTTP2_HPACK_INTEGER_BYTE_BITS)
#define HTTP2_HPACK_INTEGER_BYTE_MASK			(HTTP2_HPACK_INTEGER_BYTE_VALUES - 1)
#define HTTP2_HPACK_INTEGER_MORE_BIT			0x80

// the shift of the last byte that a value of 32 bits can need: the fifth one after the prefix
#define HTTP2_HPACK_INTEGER_MAX_SHIFT			28

// the index of a literal whose name is a string, and the first index of the dynamic table
#define HTTP2_HPACK_INDEX_NONE					0
#define HTTP2_HPACK_DYNAMIC_FIRST_INDEX			(HTTP2_HPACK_STATIC_ENTRIES + 1)

// the bytes of a table are kept twice its largest size, so they are moved to its start half of the times
#define HTTP2_HPACK_TABLE_BYTES_FACTOR			2

// the first bytes and the first entries of a table, asked for with its first field; they double up to its largest size
#define HTTP2_HPACK_TABLE_INITIAL_BYTES			(1 << 9)
#define HTTP2_HPACK_TABLE_INITIAL_ENTRIES		8
#define HTTP2_HPACK_TABLE_GROWTH				2

// a string decoded from its Huffman code has at most 8 bits for each 5 of its code
#define HTTP2_HPACK_BITS_PER_BYTE				8

// the first bytes of the block of an encoder and of the buffer of a decoder, they double when they are full
#define HTTP2_HPACK_BUFFER_INITIAL_SIZE			(1 << 10)
#define HTTP2_HPACK_BUFFER_GROWTH				2

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_hpack_undefined = { "Undefined" };

const char *http2_hpack_error_to_string (
	const Http2HpackError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_HPACK_ERROR_##name: return #string;
		HTTP2_HPACK_ERROR_MAP(XX)
		#undef XX
	}

	return http2_hpack_undefined;

}

const char *http2_hpack_error_description (
	const Http2HpackError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_HPACK_ERROR_##name: return #description;
		HTTP2_HPACK_ERROR_MAP(XX)
		#undef XX
	}

	return http2_hpack_undefined;

}

bool http2_hpack_error_keeps_table (
	const Http2HpackError error
) {

	return (error == HTTP2_HPACK_ERROR_NONE)
		|| (error == HTTP2_HPACK_ERROR_LIST_SIZE)
		|| (error == HTTP2_HPACK_ERROR_HANDLER);

}

#pragma endregion

#pragma region integers

static bool http2_hpack_integer_prefix_is_valid (const unsigned int prefix_bits) {

	return (prefix_bits >= HTTP2_HPACK_INTEGER_MIN_PREFIX) && (prefix_bits <= HTTP2_HPACK_INTEGER_MAX_PREFIX);

}

// the largest value of a prefix says that the integer goes on in the bytes that follow
static u32 http2_hpack_integer_prefix_max (const unsigned int prefix_bits) {

	return ((u32) 1 << prefix_bits) - 1;

}

// what the prefix does not hold, in bytes of 7 bits from the least significant ones
static size_t http2_hpack_integer_encode_rest (u32 rest, u8 *output) {

	size_t written = 0;

	while (rest >= HTTP2_HPACK_INTEGER_BYTE_VALUES) {
		output[written++] = (u8) ((rest & HTTP2_HPACK_INTEGER_BYTE_MASK) | HTTP2_HPACK_INTEGER_MORE_BIT);
		rest >>= HTTP2_HPACK_INTEGER_BYTE_BITS;
	}

	output[written++] = (u8) rest;

	return written;

}

size_t http2_hpack_integer_encode (
	const u32 value, const unsigned int prefix_bits, const u8 first_bits, u8 *output
) {

	size_t written = 0;

	if (output && http2_hpack_integer_prefix_is_valid (prefix_bits)) {
		const u32 prefix_max = http2_hpack_integer_prefix_max (prefix_bits);

		if (value < prefix_max) {
			output[written++] = (u8) (first_bits | value);
		}

		else {
			output[written++] = (u8) (first_bits | prefix_max);
			written += http2_hpack_integer_encode_rest (value - prefix_max, output + written);
		}
	}

	return written;

}

// the bytes after the prefix, added to its largest value
static Http2HpackError http2_hpack_integer_decode_rest (
	const u8 *data, const size_t size, u64 *total, size_t *read
) {

	Http2HpackError error = HTTP2_HPACK_ERROR_TRUNCATED;

	unsigned int shift = 0;
	for (size_t index = 0; (error == HTTP2_HPACK_ERROR_TRUNCATED) && (index < size); index++) {
		if (shift > HTTP2_HPACK_INTEGER_MAX_SHIFT) error = HTTP2_HPACK_ERROR_INTEGER;

		else {
			*total += (u64) (data[index] & HTTP2_HPACK_INTEGER_BYTE_MASK) << shift;
			shift += HTTP2_HPACK_INTEGER_BYTE_BITS;

			if (*total > HTTP2_HPACK_INTEGER_MAX) error = HTTP2_HPACK_ERROR_INTEGER;

			else if (!(data[index] & HTTP2_HPACK_INTEGER_MORE_BIT)) {
				*read = index + 1;
				error = HTTP2_HPACK_ERROR_NONE;
			}
		}
	}

	return error;

}

Http2HpackError http2_hpack_integer_decode (
	const u8 *data, const size_t size, const unsigned int prefix_bits,
	u32 *value, size_t *read
) {

	if (!http2_hpack_integer_prefix_is_valid (prefix_bits)) return HTTP2_HPACK_ERROR_INTEGER;

	if (!data || !size) return HTTP2_HPACK_ERROR_TRUNCATED;

	Http2HpackError error = HTTP2_HPACK_ERROR_NONE;

	const u32 prefix_max = http2_hpack_integer_prefix_max (prefix_bits);

	u64 total = data[0] & prefix_max;
	size_t rest = 0;
	if (total == prefix_max) {
		error = http2_hpack_integer_decode_rest (data + 1, size - 1, &total, &rest);
	}

	if (error == HTTP2_HPACK_ERROR_NONE) {
		if (value) *value = (u32) total;

		if (read) *read = rest + 1;
	}

	return error;

}

#pragma endregion

#pragma region static

typedef struct Http2HpackStaticEntry {

	const char *name;
	const char *value;

} Http2HpackStaticEntry;

// the static table of RFC 7541 Appendix A, its first entry has the index 1
static const Http2HpackStaticEntry http2_hpack_static_table[HTTP2_HPACK_STATIC_ENTRIES] = {
	{ ":authority", "" },
	{ ":method", "GET" },
	{ ":method", "POST" },
	{ ":path", "/" },
	{ ":path", "/index.html" },
	{ ":scheme", "http" },
	{ ":scheme", "https" },
	{ ":status", "200" },
	{ ":status", "204" },
	{ ":status", "206" },
	{ ":status", "304" },
	{ ":status", "400" },
	{ ":status", "404" },
	{ ":status", "500" },
	{ "accept-charset", "" },
	{ "accept-encoding", "gzip, deflate" },
	{ "accept-language", "" },
	{ "accept-ranges", "" },
	{ "accept", "" },
	{ "access-control-allow-origin", "" },
	{ "age", "" },
	{ "allow", "" },
	{ "authorization", "" },
	{ "cache-control", "" },
	{ "content-disposition", "" },
	{ "content-encoding", "" },
	{ "content-language", "" },
	{ "content-length", "" },
	{ "content-location", "" },
	{ "content-range", "" },
	{ "content-type", "" },
	{ "cookie", "" },
	{ "date", "" },
	{ "etag", "" },
	{ "expect", "" },
	{ "expires", "" },
	{ "from", "" },
	{ "host", "" },
	{ "if-match", "" },
	{ "if-modified-since", "" },
	{ "if-none-match", "" },
	{ "if-range", "" },
	{ "if-unmodified-since", "" },
	{ "last-modified", "" },
	{ "link", "" },
	{ "location", "" },
	{ "max-forwards", "" },
	{ "proxy-authenticate", "" },
	{ "proxy-authorization", "" },
	{ "range", "" },
	{ "referer", "" },
	{ "refresh", "" },
	{ "retry-after", "" },
	{ "server", "" },
	{ "set-cookie", "" },
	{ "strict-transport-security", "" },
	{ "transfer-encoding", "" },
	{ "user-agent", "" },
	{ "vary", "" },
	{ "via", "" },
	{ "www-authenticate", "" }
};

static const Http2HpackStaticEntry *http2_hpack_static_entry (const unsigned int index) {

	return (index && (index <= HTTP2_HPACK_STATIC_ENTRIES)) ? &http2_hpack_static_table[index - 1] : NULL;

}

const char *http2_hpack_static_name (
	const unsigned int index, size_t *length
) {

	const Http2HpackStaticEntry *entry = http2_hpack_static_entry (index);

	if (entry && length) *length = strlen (entry->name);

	return entry ? entry->name : NULL;

}

const char *http2_hpack_static_value (
	const unsigned int index, size_t *length
) {

	const Http2HpackStaticEntry *entry = http2_hpack_static_entry (index);

	if (entry && length) *length = strlen (entry->value);

	return entry ? entry->value : NULL;

}

static bool http2_hpack_bytes_equal (
	const char *first, const size_t first_length, const char *second, const size_t second_length
) {

	return (first_length == second_length) && !memcmp (first, second, first_length);

}

// the entries of a table that have a field: the index of the one with its name and its value,
// and the index of the first one with its name
typedef struct Http2HpackMatch {

	unsigned int field_index;
	unsigned int name_index;

} Http2HpackMatch;

static void http2_hpack_match_entry (
	Http2HpackMatch *match, const unsigned int index, const Http2HpackField *field,
	const Http2HpackField *entry
) {

	if (http2_hpack_bytes_equal (entry->name, entry->name_length, field->name, field->name_length)) {
		if (!match->name_index) match->name_index = index;

		if (http2_hpack_bytes_equal (entry->value, entry->value_length, field->value, field->value_length)) {
			match->field_index = index;
		}
	}

}

static void http2_hpack_static_match (Http2HpackMatch *match, const Http2HpackField *field) {

	for (unsigned int index = 1; !match->field_index && (index <= HTTP2_HPACK_STATIC_ENTRIES); index++) {
		const Http2HpackStaticEntry *entry = &http2_hpack_static_table[index - 1];
		const Http2HpackField entry_field = {
			entry->name, strlen (entry->name), entry->value, strlen (entry->value), false
		};

		http2_hpack_match_entry (match, index, field, &entry_field);
	}

}

#pragma endregion

#pragma region fields

size_t http2_hpack_field_size (
	const size_t name_length, const size_t value_length
) {

	return name_length + value_length + HTTP2_HPACK_ENTRY_OVERHEAD;

}

#pragma endregion

#pragma region table

// an entry of a dynamic table: where its name starts in the bytes of the table, its value follows it
typedef struct Http2HpackEntry {

	size_t offset;
	size_t name_length;
	size_t value_length;

} Http2HpackEntry;

// a dynamic table (RFC 7541 section 2.3.2): the entries in a ring, from the oldest one, and their bytes one
// after the other in the order that they were added
typedef struct Http2HpackTable {

	u8 *bytes;
	size_t bytes_size;
	size_t bytes_end;

	Http2HpackEntry *entries;
	unsigned int entries_size;

	// what they never pass
	size_t bytes_limit;
	unsigned int entries_limit;

	unsigned int oldest;
	unsigned int count;

	// the sum of the sizes of the entries, and the most that it can be now
	size_t size;
	size_t max_size;

} Http2HpackTable;

// a table that can grow to a size: an entry takes at least its overhead, so the entries are bounded too.
// Most peers use a small part of it, so its memory grows with its fields
static void http2_hpack_table_init (Http2HpackTable *table, const size_t largest_size) {

	(void) memset (table, 0, sizeof (Http2HpackTable));

	table->bytes_limit = largest_size * HTTP2_HPACK_TABLE_BYTES_FACTOR;
	table->entries_limit = (unsigned int) (largest_size / HTTP2_HPACK_ENTRY_OVERHEAD) + 1;

}

static void http2_hpack_table_end (Http2HpackTable *table) {

	free (table->bytes);
	free (table->entries);

	(void) memset (table, 0, sizeof (Http2HpackTable));

}

// the entry at a position from the newest one, that is the first one of the dynamic indexes
static const Http2HpackEntry *http2_hpack_table_entry (
	const Http2HpackTable *table, const unsigned int position
) {

	return &table->entries[(table->oldest + table->count - 1 - position) % table->entries_size];

}

static void http2_hpack_table_field (
	const Http2HpackTable *table, const unsigned int position, Http2HpackField *field
) {

	const Http2HpackEntry *entry = http2_hpack_table_entry (table, position);

	field->name = (const char *) table->bytes + entry->offset;
	field->name_length = entry->name_length;
	field->value = field->name + entry->name_length;
	field->value_length = entry->value_length;
	field->sensitive = false;

}

static void http2_hpack_table_evict (Http2HpackTable *table) {

	const Http2HpackEntry *entry = &table->entries[table->oldest];

	table->size -= http2_hpack_field_size (entry->name_length, entry->value_length);
	table->oldest = (table->oldest + 1) % table->entries_size;
	table->count -= 1;

	// an empty table writes from the start of its bytes again
	if (!table->count) table->bytes_end = 0;

}

// the entries leave from the oldest one until the table has the size
static void http2_hpack_table_shrink (Http2HpackTable *table, const size_t size) {

	while (table->count && (table->size > size)) http2_hpack_table_evict (table);

}

static void http2_hpack_table_set_max_size (Http2HpackTable *table, const size_t max_size) {

	table->max_size = max_size;

	http2_hpack_table_shrink (table, max_size);

}

// the bytes of the entries move to the start of the bytes of the table, where the ones that left were
static void http2_hpack_table_compact (Http2HpackTable *table) {

	const size_t start = table->count ? table->entries[table->oldest].offset : table->bytes_end;

	(void) memmove (table->bytes, table->bytes + start, table->bytes_end - start);

	for (unsigned int index = 0; index < table->count; index++) {
		table->entries[(table->oldest + index) % table->entries_size].offset -= start;
	}

	table->bytes_end -= start;

}

// the ring is copied from its oldest entry, that is the first one of the new one
static bool http2_hpack_table_grow_entries (Http2HpackTable *table) {

	unsigned int size = table->entries_size ?
		(table->entries_size * HTTP2_HPACK_TABLE_GROWTH) : HTTP2_HPACK_TABLE_INITIAL_ENTRIES;
	if (size > table->entries_limit) size = table->entries_limit;

	// a table inside of its largest size never has more entries than its limit: one that did is not written over
	if (size == table->entries_size) return false;

	Http2HpackEntry *entries = (Http2HpackEntry *) malloc (size * sizeof (Http2HpackEntry));
	if (entries) {
		for (unsigned int index = 0; index < table->count; index++) {
			entries[index] = table->entries[(table->oldest + index) % table->entries_size];
		}

		free (table->entries);

		table->entries = entries;
		table->entries_size = size;
		table->oldest = 0;
	}

	return entries != NULL;

}

static bool http2_hpack_table_grow_bytes (Http2HpackTable *table, const size_t needed) {

	size_t size = table->bytes_size ? table->bytes_size : HTTP2_HPACK_TABLE_INITIAL_BYTES;
	while (size < needed) size *= HTTP2_HPACK_TABLE_GROWTH;
	if (size > table->bytes_limit) size = table->bytes_limit;

	u8 *bytes = (u8 *) realloc (table->bytes, size);
	if (bytes) {
		table->bytes = bytes;
		table->bytes_size = size;
	}

	return bytes != NULL;

}

// the room of a new entry: the bytes grow until they are twice what the entries use, as the ones of a table of
// the largest size, so they are not moved with every field
static bool http2_hpack_table_reserve (Http2HpackTable *table, const size_t length) {

	bool reserved = (table->count < table->entries_size) || http2_hpack_table_grow_entries (table);

	if (reserved && (!table->bytes || ((table->bytes_end + length) > table->bytes_size))) {
		if (table->bytes) http2_hpack_table_compact (table);

		const size_t needed = (table->bytes_end + length) * HTTP2_HPACK_TABLE_BYTES_FACTOR;
		if (!table->bytes || ((needed > table->bytes_size) && (table->bytes_size < table->bytes_limit))) {
			reserved = http2_hpack_table_grow_bytes (table, needed);
		}
	}

	return reserved;

}

static void http2_hpack_table_write (
	Http2HpackTable *table, const Http2HpackField *field
) {

	const size_t length = field->name_length + field->value_length;

	Http2HpackEntry *entry = &table->entries[(table->oldest + table->count) % table->entries_size];
	entry->offset = table->bytes_end;
	entry->name_length = field->name_length;
	entry->value_length = field->value_length;

	if (field->name_length) (void) memcpy (table->bytes + table->bytes_end, field->name, field->name_length);

	if (field->value_length) {
		(void) memcpy (table->bytes + table->bytes_end + field->name_length, field->value, field->value_length);
	}

	table->bytes_end += length;
	table->count += 1;
	table->size += http2_hpack_field_size (field->name_length, field->value_length);

}

// a new entry is the first one of the table, after the oldest ones left to make its room; an entry larger
// than the table empties it and is not added (RFC 7541 section 4.4). The field must not be in the table
// returns false without memory: the table is not the one of the peer anymore
static bool http2_hpack_table_add (
	Http2HpackTable *table, const Http2HpackField *field
) {

	bool added = true;

	const size_t size = http2_hpack_field_size (field->name_length, field->value_length);

	if (size > table->max_size) http2_hpack_table_shrink (table, 0);

	else {
		http2_hpack_table_shrink (table, table->max_size - size);

		added = http2_hpack_table_reserve (table, field->name_length + field->value_length);
		if (added) http2_hpack_table_write (table, field);
	}

	return added;

}

// the entries of a dynamic table that have the field, with the indexes that a block uses for them
static void http2_hpack_table_match (
	const Http2HpackTable *table, Http2HpackMatch *match, const Http2HpackField *field
) {

	for (unsigned int position = 0; !match->field_index && (position < table->count); position++) {
		Http2HpackField entry_field;
		http2_hpack_table_field (table, position, &entry_field);

		http2_hpack_match_entry (match, HTTP2_HPACK_DYNAMIC_FIRST_INDEX + position, field, &entry_field);
	}

}

#pragma endregion

#pragma region buffer

// the size that holds what is used and some more bytes, doubling
static size_t http2_hpack_buffer_next_size (const Http2HpackBuffer *buffer, const size_t more) {

	size_t size = buffer->size ? buffer->size : HTTP2_HPACK_BUFFER_INITIAL_SIZE;
	while (size < (buffer->used + more)) size *= HTTP2_HPACK_BUFFER_GROWTH;

	return size;

}

// makes room for more bytes after the ones that are used
static bool http2_hpack_buffer_reserve (Http2HpackBuffer *buffer, const size_t more) {

	bool retval = true;

	if ((buffer->used + more) > buffer->size) {
		const size_t size = http2_hpack_buffer_next_size (buffer, more);

		u8 *bytes = (u8 *) realloc (buffer->bytes, size);
		if (bytes) {
			buffer->bytes = bytes;
			buffer->size = size;
		}

		else retval = false;
	}

	return retval;

}

static void http2_hpack_buffer_end (Http2HpackBuffer *buffer) {

	free (buffer->bytes);

	(void) memset (buffer, 0, sizeof (Http2HpackBuffer));

}

// what the buffer has is not used anymore: its bytes are written again from the first one
static void http2_hpack_buffer_restart (Http2HpackBuffer *buffer) {

	if (buffer->used > buffer->written) buffer->written = buffer->used;

	buffer->used = 0;

}

void http2_hpack_buffer_rest (Http2HpackBuffer *buffer, const bool keep) {

	http2_hpack_buffer_restart (buffer);

	if (buffer->written) cerver_crypto_cleanse (buffer->bytes, buffer->written);
	buffer->written = 0;

	if (!keep || (buffer->size > HTTP2_BUFFER_KEEP_SIZE)) http2_hpack_buffer_end (buffer);

}

#pragma endregion

#pragma region decoder

struct Http2HpackDecoder {

	Http2HpackTable table;

	// the largest limit that the settings can give, the one that the bytes of the table were made for
	size_t largest_size;

	// the limit of the settings that the peer acknowledged, a table size update can not be above it
	size_t limit;

	// the limit went below the size of the table: the next block starts with a table size update
	bool update_needed;

	// the name and the value of the literal that is decoded, in its own buffer or in one that is shared
	Http2HpackBuffer own;
	Http2HpackBuffer *scratch;

};

static size_t http2_hpack_size_bounded (const size_t size) {

	return (size > HTTP2_HPACK_MAX_TABLE_SIZE) ? HTTP2_HPACK_MAX_TABLE_SIZE : size;

}

Http2HpackDecoder *http2_hpack_decoder_create (
	const size_t max_table_size
) {

	Http2HpackDecoder *decoder = (Http2HpackDecoder *) calloc (1, sizeof (Http2HpackDecoder));
	if (decoder) {
		decoder->scratch = &decoder->own;

		// before the peer reads the settings its table has the default size
		const size_t bounded = http2_hpack_size_bounded (max_table_size);
		decoder->largest_size = (bounded > HTTP2_HPACK_DEFAULT_TABLE_SIZE) ? bounded : HTTP2_HPACK_DEFAULT_TABLE_SIZE;
		decoder->limit = HTTP2_HPACK_DEFAULT_TABLE_SIZE;

		http2_hpack_table_init (&decoder->table, decoder->largest_size);
		decoder->table.max_size = HTTP2_HPACK_DEFAULT_TABLE_SIZE;
	}

	return decoder;

}

void http2_hpack_decoder_delete (Http2HpackDecoder *decoder) {

	if (decoder) {
		http2_hpack_table_end (&decoder->table);
		http2_hpack_buffer_end (&decoder->own);

		free (decoder);
	}

}

void http2_hpack_decoder_share (Http2HpackDecoder *decoder, Http2HpackBuffer *buffer) {

	decoder->scratch = buffer;

}

u8 http2_hpack_decoder_set_max_table_size (
	Http2HpackDecoder *decoder, const size_t max_table_size
) {

	u8 retval = 1;

	if (decoder && (max_table_size <= decoder->largest_size)) {
		decoder->limit = max_table_size;

		if (max_table_size < decoder->table.max_size) decoder->update_needed = true;

		retval = 0;
	}

	return retval;

}

size_t http2_hpack_decoder_table_size (const Http2HpackDecoder *decoder) {

	return decoder ? decoder->table.size : 0;

}

unsigned int http2_hpack_decoder_table_entries (const Http2HpackDecoder *decoder) {

	return decoder ? decoder->table.count : 0;

}

// a block that is decoded: where it is read, the size of its header list and how its fields are handled
typedef struct Http2HpackReader {

	Http2HpackDecoder *decoder;

	const u8 *block;
	size_t size;
	size_t position;

	size_t max_list_size;
	size_t list_size;
	bool list_exceeded;

	Http2HpackFieldHandler handler;
	void *data;
	bool handler_stopped;

	// a field was read: a table size update can not follow
	bool fields_started;

} Http2HpackReader;

static Http2HpackError http2_hpack_reader_integer (
	Http2HpackReader *reader, const unsigned int prefix_bits, u32 *value
) {

	size_t read = 0;
	const Http2HpackError error = http2_hpack_integer_decode (
		reader->block + reader->position, reader->size - reader->position, prefix_bits, value, &read
	);

	if (error == HTTP2_HPACK_ERROR_NONE) reader->position += read;

	return error;

}

// the field of an index: the static table first, the dynamic one after it from its newest entry
static Http2HpackError http2_hpack_reader_indexed (
	const Http2HpackReader *reader, const u32 index, Http2HpackField *field
) {

	Http2HpackError error = HTTP2_HPACK_ERROR_NONE;

	const Http2HpackStaticEntry *entry = http2_hpack_static_entry (index);
	if (entry) {
		field->name = entry->name;
		field->name_length = strlen (entry->name);
		field->value = entry->value;
		field->value_length = strlen (entry->value);
		field->sensitive = false;
	}

	else if (
		(index >= HTTP2_HPACK_DYNAMIC_FIRST_INDEX)
		&& ((index - HTTP2_HPACK_DYNAMIC_FIRST_INDEX) < reader->decoder->table.count)
	) {
		http2_hpack_table_field (&reader->decoder->table, index - HTTP2_HPACK_DYNAMIC_FIRST_INDEX, field);
	}

	else error = HTTP2_HPACK_ERROR_INDEX;

	return error;

}

// the bytes of a string with its Huffman code, decoded after the ones that the buffer of the decoder has
static Http2HpackError http2_hpack_reader_huffman (
	Http2HpackReader *reader, const size_t length, size_t *decoded
) {

	Http2HpackBuffer *scratch = reader->decoder->scratch;

	const size_t most = ((length * HTTP2_HPACK_BITS_PER_BYTE) / HTTP2_HUFFMAN_CODE_MIN_BITS) + 1;
	if (!http2_hpack_buffer_reserve (scratch, most)) return HTTP2_HPACK_ERROR_MEMORY;

	const Http2HuffmanError error = http2_huffman_decode (
		reader->block + reader->position, length, scratch->bytes + scratch->used, most, decoded
	);

	return (error == HTTP2_HUFFMAN_ERROR_NONE) ? HTTP2_HPACK_ERROR_NONE : HTTP2_HPACK_ERROR_HUFFMAN;

}

static Http2HpackError http2_hpack_reader_raw (
	Http2HpackReader *reader, const size_t length, size_t *decoded
) {

	Http2HpackBuffer *scratch = reader->decoder->scratch;

	// one byte at least, so the buffer exists for an empty string too
	if (!http2_hpack_buffer_reserve (scratch, length + 1)) return HTTP2_HPACK_ERROR_MEMORY;

	if (length) (void) memcpy (scratch->bytes + scratch->used, reader->block + reader->position, length);

	*decoded = length;

	return HTTP2_HPACK_ERROR_NONE;

}

// a string literal is copied or decoded into the buffer of the decoder, after what it has
static Http2HpackError http2_hpack_reader_string (
	Http2HpackReader *reader, size_t *length
) {

	if (reader->position >= reader->size) return HTTP2_HPACK_ERROR_TRUNCATED;

	const bool huffman = (reader->block[reader->position] & HTTP2_HPACK_HUFFMAN_BIT) != 0;

	u32 encoded_length = 0;
	Http2HpackError error = http2_hpack_reader_integer (reader, HTTP2_HPACK_STRING_PREFIX, &encoded_length);

	if ((error == HTTP2_HPACK_ERROR_NONE) && (encoded_length > (reader->size - reader->position))) {
		error = HTTP2_HPACK_ERROR_TRUNCATED;
	}

	if (error == HTTP2_HPACK_ERROR_NONE) {
		error = huffman ?
			http2_hpack_reader_huffman (reader, encoded_length, length) :
			http2_hpack_reader_raw (reader, encoded_length, length);
	}

	if (error == HTTP2_HPACK_ERROR_NONE) {
		reader->position += encoded_length;
		reader->decoder->scratch->used += *length;
	}

	return error;

}

// the name of a literal: the one of an entry of a table, copied because the entry can leave its table when the
// literal is added, or a string
static Http2HpackError http2_hpack_reader_name (
	Http2HpackReader *reader, const u32 index, size_t *length
) {

	if (index == HTTP2_HPACK_INDEX_NONE) return http2_hpack_reader_string (reader, length);

	Http2HpackField entry;
	Http2HpackError error = http2_hpack_reader_indexed (reader, index, &entry);

	if (error == HTTP2_HPACK_ERROR_NONE) {
		Http2HpackBuffer *scratch = reader->decoder->scratch;

		if (http2_hpack_buffer_reserve (scratch, entry.name_length + 1)) {
			// the reserve can move the bytes of the buffer, never the ones of a table
			(void) memcpy (scratch->bytes + scratch->used, entry.name, entry.name_length);

			scratch->used += entry.name_length;
			*length = entry.name_length;
		}

		else error = HTTP2_HPACK_ERROR_MEMORY;
	}

	return error;

}

// a literal: its name and its value end in the buffer of the decoder, one after the other
static Http2HpackError http2_hpack_reader_literal (
	Http2HpackReader *reader, const unsigned int prefix_bits, Http2HpackField *field
) {

	http2_hpack_buffer_restart (reader->decoder->scratch);

	u32 index = 0;
	Http2HpackError error = http2_hpack_reader_integer (reader, prefix_bits, &index);

	if (error == HTTP2_HPACK_ERROR_NONE) error = http2_hpack_reader_name (reader, index, &field->name_length);

	if (error == HTTP2_HPACK_ERROR_NONE) error = http2_hpack_reader_string (reader, &field->value_length);

	if (error == HTTP2_HPACK_ERROR_NONE) {
		// the buffer does not move anymore
		field->name = (const char *) reader->decoder->scratch->bytes;
		field->value = field->name + field->name_length;
	}

	return error;

}

// a field of the block counts in the size of its header list, and goes to the handler while the list
// is inside its limit and the handler wants more
static void http2_hpack_reader_field (
	Http2HpackReader *reader, const Http2HpackField *field
) {

	reader->list_size += http2_hpack_field_size (field->name_length, field->value_length);

	if (reader->max_list_size && (reader->list_size > reader->max_list_size)) reader->list_exceeded = true;

	const bool handled = reader->handler && !reader->list_exceeded && !reader->handler_stopped;
	if (handled && reader->handler (reader->data, field)) reader->handler_stopped = true;

}

// a table size update (RFC 7541 section 6.3): only before the fields of a block, and inside the limit
static Http2HpackError http2_hpack_reader_update (Http2HpackReader *reader) {

	if (reader->fields_started) return HTTP2_HPACK_ERROR_TABLE_UPDATE;

	u32 max_size = 0;
	Http2HpackError error = http2_hpack_reader_integer (reader, HTTP2_HPACK_UPDATE_PREFIX, &max_size);

	if ((error == HTTP2_HPACK_ERROR_NONE) && (max_size > reader->decoder->limit)) {
		error = HTTP2_HPACK_ERROR_TABLE_SIZE;
	}

	if (error == HTTP2_HPACK_ERROR_NONE) {
		http2_hpack_table_set_max_size (&reader->decoder->table, max_size);

		reader->decoder->update_needed = false;
	}

	return error;

}

static Http2HpackError http2_hpack_reader_index_field (
	Http2HpackReader *reader, Http2HpackField *field
) {

	u32 index = 0;
	Http2HpackError error = http2_hpack_reader_integer (reader, HTTP2_HPACK_INDEXED_PREFIX, &index);

	if (error == HTTP2_HPACK_ERROR_NONE) error = http2_hpack_reader_indexed (reader, index, field);

	return error;

}

// a literal with incremental indexing is the newest entry of the table
static Http2HpackError http2_hpack_reader_incremental_field (
	Http2HpackReader *reader, Http2HpackField *field
) {

	field->sensitive = false;

	Http2HpackError error = http2_hpack_reader_literal (reader, HTTP2_HPACK_INCREMENTAL_PREFIX, field);

	if ((error == HTTP2_HPACK_ERROR_NONE) && !http2_hpack_table_add (&reader->decoder->table, field)) {
		error = HTTP2_HPACK_ERROR_MEMORY;
	}

	return error;

}

// a literal that stays out of the table: without indexing, or never indexed
static Http2HpackError http2_hpack_reader_plain_field (
	Http2HpackReader *reader, const u8 first, Http2HpackField *field
) {

	field->sensitive = (first & HTTP2_HPACK_NEVER_BIT) != 0;

	return http2_hpack_reader_literal (reader, HTTP2_HPACK_LITERAL_PREFIX, field);

}

// the representation of a field, by the bits of its first byte
static Http2HpackError http2_hpack_reader_representation (
	Http2HpackReader *reader, const u8 first, Http2HpackField *field
) {

	if (first & HTTP2_HPACK_INDEXED_BIT) return http2_hpack_reader_index_field (reader, field);

	if ((first & HTTP2_HPACK_INCREMENTAL_MASK) == HTTP2_HPACK_INCREMENTAL_BITS) {
		return http2_hpack_reader_incremental_field (reader, field);
	}

	return http2_hpack_reader_plain_field (reader, first, field);

}

// the next field of the block; the update that a new limit asks for comes before it
static Http2HpackError http2_hpack_reader_next_field (
	Http2HpackReader *reader, const u8 first
) {

	if (reader->decoder->update_needed) return HTTP2_HPACK_ERROR_UPDATE_MISSING;

	reader->fields_started = true;

	Http2HpackField field = { NULL, 0, NULL, 0, false };
	const Http2HpackError error = http2_hpack_reader_representation (reader, first, &field);

	if (error == HTTP2_HPACK_ERROR_NONE) http2_hpack_reader_field (reader, &field);

	return error;

}

static Http2HpackError http2_hpack_reader_next (Http2HpackReader *reader) {

	const u8 first = reader->block[reader->position];

	return ((first & HTTP2_HPACK_UPDATE_MASK) == HTTP2_HPACK_UPDATE_BITS) ?
		http2_hpack_reader_update (reader) :
		http2_hpack_reader_next_field (reader, first);

}

// a block that was decoded whole: what happened to its fields
static Http2HpackError http2_hpack_reader_result (const Http2HpackReader *reader) {

	Http2HpackError error = HTTP2_HPACK_ERROR_NONE;

	if (reader->list_exceeded) error = HTTP2_HPACK_ERROR_LIST_SIZE;

	else if (reader->handler_stopped) error = HTTP2_HPACK_ERROR_HANDLER;

	return error;

}

Http2HpackError http2_hpack_decode (
	Http2HpackDecoder *decoder,
	const u8 *block, const size_t size, const size_t max_list_size,
	Http2HpackFieldHandler handler, void *data
) {

	if (!decoder) return HTTP2_HPACK_ERROR_MEMORY;

	Http2HpackReader reader;
	(void) memset (&reader, 0, sizeof (Http2HpackReader));
	reader.decoder = decoder;
	reader.block = block;
	reader.size = block ? size : 0;
	reader.max_list_size = max_list_size;
	reader.handler = handler;
	reader.data = data;

	Http2HpackError error = HTTP2_HPACK_ERROR_NONE;
	while ((error == HTTP2_HPACK_ERROR_NONE) && (reader.position < reader.size)) {
		error = http2_hpack_reader_next (&reader);
	}

	return (error == HTTP2_HPACK_ERROR_NONE) ? http2_hpack_reader_result (&reader) : error;

}

#pragma endregion

#pragma region encoder

struct Http2HpackEncoder {

	Http2HpackTable table;

	// the largest table that the encoder uses, whatever its peer allows
	size_t largest_size;

	// the size of the table that the peer knows: the default one until a block tells another
	size_t told_size;

	// the sizes that changed since the last block: the smallest one and the last one are told to the peer
	bool update_pending;
	size_t update_smallest;
	size_t update_last;

	// the block that is written, in its own buffer or in one that is shared
	Http2HpackBuffer own;
	Http2HpackBuffer *block;

	// a field could not be written after it changed the table
	bool failed;

};

// the table takes a size: one that the peer does not know waits for the next block, with the smallest one
// that the table had since the last one
static void http2_hpack_encoder_resize (Http2HpackEncoder *encoder, const size_t max_size) {

	if (encoder->update_pending) {
		if (max_size < encoder->update_smallest) encoder->update_smallest = max_size;

		encoder->update_last = max_size;
	}

	else if (max_size != encoder->told_size) {
		encoder->update_smallest = max_size;
		encoder->update_last = max_size;
		encoder->update_pending = true;
	}

	http2_hpack_table_set_max_size (&encoder->table, max_size);

}

// the smallest of the size that the peer allows and the largest one that the encoder uses
static size_t http2_hpack_encoder_allowed_size (
	const Http2HpackEncoder *encoder, const size_t peer_table_size
) {

	return (peer_table_size < encoder->largest_size) ? peer_table_size : encoder->largest_size;

}

Http2HpackEncoder *http2_hpack_encoder_create (
	const size_t max_table_size
) {

	Http2HpackEncoder *encoder = (Http2HpackEncoder *) calloc (1, sizeof (Http2HpackEncoder));
	if (encoder) {
		encoder->block = &encoder->own;

		encoder->largest_size = http2_hpack_size_bounded (max_table_size);
		encoder->told_size = HTTP2_HPACK_DEFAULT_TABLE_SIZE;

		http2_hpack_table_init (&encoder->table, encoder->largest_size);

		// the peer starts with the default size: a smaller table is told in the first block
		http2_hpack_encoder_resize (
			encoder, http2_hpack_encoder_allowed_size (encoder, HTTP2_HPACK_DEFAULT_TABLE_SIZE)
		);
	}

	return encoder;

}

void http2_hpack_encoder_delete (Http2HpackEncoder *encoder) {

	if (encoder) {
		http2_hpack_table_end (&encoder->table);
		http2_hpack_buffer_end (&encoder->own);

		free (encoder);
	}

}

void http2_hpack_encoder_share (Http2HpackEncoder *encoder, Http2HpackBuffer *buffer) {

	encoder->block = buffer;

}

void http2_hpack_encoder_set_peer_table_size (
	Http2HpackEncoder *encoder, const size_t peer_table_size
) {

	if (encoder) {
		http2_hpack_encoder_resize (encoder, http2_hpack_encoder_allowed_size (encoder, peer_table_size));
	}

}

size_t http2_hpack_encoder_table_size (const Http2HpackEncoder *encoder) {

	return encoder ? encoder->table.size : 0;

}

unsigned int http2_hpack_encoder_table_entries (const Http2HpackEncoder *encoder) {

	return encoder ? encoder->table.count : 0;

}

static bool http2_hpack_encoder_integer (
	Http2HpackEncoder *encoder, const u32 value, const unsigned int prefix_bits, const u8 first_bits
) {

	const bool reserved = http2_hpack_buffer_reserve (encoder->block, HTTP2_HPACK_INTEGER_MAX_SIZE);
	if (reserved) {
		encoder->block->used += http2_hpack_integer_encode (
			value, prefix_bits, first_bits, encoder->block->bytes + encoder->block->used
		);
	}

	return reserved;

}

static bool http2_hpack_encoder_update (Http2HpackEncoder *encoder, const size_t max_size) {

	return http2_hpack_encoder_integer (
		encoder, (u32) max_size, HTTP2_HPACK_UPDATE_PREFIX, HTTP2_HPACK_UPDATE_BITS
	);

}

// the limits that changed between two blocks: the smallest one first when the last one is another,
// so the peer evicts what the encoder evicted (RFC 7541 section 4.2)
static bool http2_hpack_encoder_updates (Http2HpackEncoder *encoder) {

	bool written = true;

	if (encoder->update_smallest < encoder->update_last) {
		written = http2_hpack_encoder_update (encoder, encoder->update_smallest);
	}

	return written && http2_hpack_encoder_update (encoder, encoder->update_last);

}

void http2_hpack_encoder_begin (Http2HpackEncoder *encoder) {

	if (encoder) {
		http2_hpack_buffer_restart (encoder->block);

		if (encoder->update_pending) {
			if (!http2_hpack_encoder_updates (encoder)) encoder->failed = true;

			encoder->told_size = encoder->update_last;
			encoder->update_pending = false;
		}
	}

}

// a string with its Huffman code when it is shorter, as it is otherwise
static bool http2_hpack_encoder_string (
	Http2HpackEncoder *encoder, const char *string, const size_t length
) {

	const size_t huffman_size = http2_huffman_encoded_size ((const u8 *) string, length);
	const bool huffman = huffman_size && (huffman_size < length);
	const size_t size = huffman ? huffman_size : length;

	bool written = http2_hpack_encoder_integer (
		encoder, (u32) size, HTTP2_HPACK_STRING_PREFIX, huffman ? HTTP2_HPACK_HUFFMAN_BIT : 0
	);

	written = written && http2_hpack_buffer_reserve (encoder->block, size + 1);
	if (written) {
		u8 *output = encoder->block->bytes + encoder->block->used;

		if (huffman) (void) http2_huffman_encode ((const u8 *) string, length, output, size);

		else if (length) (void) memcpy (output, string, length);

		encoder->block->used += size;
	}

	return written;

}

// a literal: its name as the index of an entry that has it, or as a string, and its value
static bool http2_hpack_encoder_literal (
	Http2HpackEncoder *encoder, const Http2HpackField *field,
	const unsigned int name_index, const unsigned int prefix_bits, const u8 first_bits
) {

	bool written = http2_hpack_encoder_integer (encoder, name_index, prefix_bits, first_bits);

	if (written && (name_index == HTTP2_HPACK_INDEX_NONE)) {
		written = http2_hpack_encoder_string (encoder, field->name, field->name_length);
	}

	return written && http2_hpack_encoder_string (encoder, field->value, field->value_length);

}

// a field that no table has: a sensitive one is never indexed, one that does not fit in the dynamic table is
// not indexed, and any other one is added to the table of the two sides
static bool http2_hpack_encoder_new_field (
	Http2HpackEncoder *encoder, const Http2HpackField *field, const unsigned int name_index
) {

	bool written = false;

	if (field->sensitive) {
		written = http2_hpack_encoder_literal (
			encoder, field, name_index, HTTP2_HPACK_LITERAL_PREFIX, HTTP2_HPACK_NEVER_BIT
		);
	}

	else if (http2_hpack_field_size (field->name_length, field->value_length) > encoder->table.max_size) {
		written = http2_hpack_encoder_literal (encoder, field, name_index, HTTP2_HPACK_LITERAL_PREFIX, 0);
	}

	else {
		written = http2_hpack_encoder_literal (
			encoder, field, name_index, HTTP2_HPACK_INCREMENTAL_PREFIX, HTTP2_HPACK_INCREMENTAL_BITS
		);

		// the name can be the one of an entry of the table: it was written before the entry leaves
		written = written && http2_hpack_table_add (&encoder->table, field);
	}

	return written;

}

// the entries of the tables that have the field: the static one first, its indexes are the shortest
static void http2_hpack_encoder_match (
	const Http2HpackEncoder *encoder, const Http2HpackField *field, Http2HpackMatch *match
) {

	http2_hpack_static_match (match, field);

	if (!match->field_index) http2_hpack_table_match (&encoder->table, match, field);

}

static bool http2_hpack_encoder_field_is_valid (const Http2HpackField *field) {

	return field
		&& (field->name || !field->name_length) && (field->value || !field->value_length)
		&& (field->name_length <= HTTP2_HPACK_INTEGER_MAX) && (field->value_length <= HTTP2_HPACK_INTEGER_MAX);

}

u8 http2_hpack_encoder_add (
	Http2HpackEncoder *encoder, const Http2HpackField *field
) {

	u8 retval = 1;

	if (encoder && !encoder->failed && http2_hpack_encoder_field_is_valid (field)) {
		Http2HpackMatch match = { HTTP2_HPACK_INDEX_NONE, HTTP2_HPACK_INDEX_NONE };
		http2_hpack_encoder_match (encoder, field, &match);

		const bool written = (match.field_index && !field->sensitive) ?
			http2_hpack_encoder_integer (
				encoder, match.field_index, HTTP2_HPACK_INDEXED_PREFIX, HTTP2_HPACK_INDEXED_BIT
			) :
			http2_hpack_encoder_new_field (encoder, field, match.name_index);

		if (written) retval = 0;

		else encoder->failed = true;
	}

	return retval;

}

const u8 *http2_hpack_encoder_block (
	const Http2HpackEncoder *encoder, size_t *size
) {

	const bool block = encoder && !encoder->failed && encoder->block->used;

	if (size) *size = block ? encoder->block->used : 0;

	return block ? encoder->block->bytes : NULL;

}

#pragma endregion
