#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <strings.h>

#ifdef CERVER_ZLIB
#include <zlib.h>
#endif

#include "cerver/collections/arena.h"

#include "cerver/compression/gzip.h"
#include "cerver/compression/zstd.h"

#include "cerver/http/core/public.h"

#include "cerver/http/responses/compression.h"

static const char cerver_http_compression_gzip_name[] = { HTTP_COMPRESSION_ENCODING };

static const char cerver_http_compression_x_gzip_name[] = { "x-gzip" };

static const char cerver_http_compression_any_name = '*';

static const char cerver_http_compression_list_separator = ',';
static const char cerver_http_compression_parameter_separator = ';';

static const char cerver_http_compression_quality_name[] = { "q=" };
static const size_t cerver_http_compression_quality_name_length = 2;

// a coding without a quality value
#define HTTP_COMPRESSION_DEFAULT_QUALITY		1.0
#define HTTP_COMPRESSION_UNSET_QUALITY			-1.0

static const char *cerver_http_compression_types[] = {
	"text/",
	"application/json",
	"application/javascript",
	"application/xml",
	"application/x-www-form-urlencoded",
	"image/svg+xml"
};

static const size_t cerver_http_compression_n_types = (
	sizeof (cerver_http_compression_types) / sizeof (const char *)
);

// the suffixes of the structured types, like "application/problem+json"
static const char *cerver_http_compression_type_suffixes[] = { "+json", "+xml" };
static const size_t cerver_http_compression_n_type_suffixes = 2;

static const char cerver_http_compression_type_parameters_separator = ';';

// cerver compresses with its own code, and with zlib when it was built with it
bool cerver_http_compression_available (void) {

	return true;

}

static const char *cerver_http_compression_trim_start (const char *current, const char *end) {

	while ((current < end) && isspace ((unsigned char) *current)) current += 1;

	return current;

}

static const char *cerver_http_compression_trim_end (const char *start, const char *end) {

	while ((end > start) && isspace ((unsigned char) *(end - 1))) end -= 1;

	return end;

}

// the quality value of the parameters of a coding, "q=0.5"
static double cerver_http_compression_quality (const char *parameters, const char *end) {

	double quality = HTTP_COMPRESSION_DEFAULT_QUALITY;

	const char *current = parameters;
	while (current < end) {
		current = cerver_http_compression_trim_start (current + 1, end);
		if (
			((size_t) (end - current) > cerver_http_compression_quality_name_length)
			&& !strncasecmp (current, cerver_http_compression_quality_name, cerver_http_compression_quality_name_length)
		) {
			quality = strtod (current + cerver_http_compression_quality_name_length, NULL);
			break;
		}

		const char *next = (const char *) memchr (current, cerver_http_compression_parameter_separator, (size_t) (end - current));
		current = next ? next : end;
	}

	return quality;

}

static bool cerver_http_compression_coding_is (
	const char *coding, const size_t length,
	const char *name, const size_t name_length
) {

	return (length == name_length) && !strncasecmp (coding, name, name_length);

}

// the names of a coding, the second one is NULL when it only has one
typedef struct HttpCompressionCoding {

	const char *name;
	const char *alias;

} HttpCompressionCoding;

static const HttpCompressionCoding cerver_http_compression_gzip_coding = {
	cerver_http_compression_gzip_name, cerver_http_compression_x_gzip_name
};

static const HttpCompressionCoding cerver_http_compression_identity_coding = { "identity", NULL };

// sets the quality of the coding and of "*" from one item of the list
static void cerver_http_compression_accept_item (
	const char *item, const char *item_end,
	const HttpCompressionCoding *coding,
	double *coding_quality, double *any_quality
) {

	const char *parameters = (const char *) memchr (item, cerver_http_compression_parameter_separator, (size_t) (item_end - item));
	const char *name_end = cerver_http_compression_trim_end (item, parameters ? parameters : item_end);
	const size_t name_length = (size_t) (name_end - item);

	const double quality = parameters ? cerver_http_compression_quality (parameters, item_end) : HTTP_COMPRESSION_DEFAULT_QUALITY;

	if (
		cerver_http_compression_coding_is (item, name_length, coding->name, strlen (coding->name))
		|| (coding->alias && cerver_http_compression_coding_is (item, name_length, coding->alias, strlen (coding->alias)))
	) {
		*coding_quality = quality;
	}

	else if ((name_length == 1) && (*item == cerver_http_compression_any_name)) {
		*any_quality = quality;
	}

}

// the qualities of the coding and of "*" in the value, the ones that it does not have are not changed
static void cerver_http_compression_accept (
	const char *accept_encoding, const size_t length,
	const HttpCompressionCoding *coding,
	double *coding_quality, double *any_quality
) {

	const char *end = accept_encoding + length;
	const char *current = accept_encoding;
	while (current < end) {
		current = cerver_http_compression_trim_start (current, end);

		const size_t remaining = (current < end) ? (size_t) (end - current) : 0;
		const char *item_end = remaining ?
			(const char *) memchr (current, cerver_http_compression_list_separator, remaining) : NULL;

		if (!item_end) item_end = end;

		if (item_end > current) {
			cerver_http_compression_accept_item (current, item_end, coding, coding_quality, any_quality);
		}

		current = item_end + 1;
	}

}

// a coding named explicitly takes precedence over "*"
static double cerver_http_compression_coding_quality (
	const char *accept_encoding, const size_t length, const HttpCompressionCoding *coding
) {

	double coding_quality = HTTP_COMPRESSION_UNSET_QUALITY;
	double any_quality = HTTP_COMPRESSION_UNSET_QUALITY;

	if (accept_encoding) {
		cerver_http_compression_accept (accept_encoding, length, coding, &coding_quality, &any_quality);
	}

	return (coding_quality > HTTP_COMPRESSION_UNSET_QUALITY) ? coding_quality : any_quality;

}

bool cerver_http_compression_accepts_gzip (
	const char *accept_encoding, const size_t length
) {

	return cerver_http_compression_coding_quality (
		accept_encoding, length, &cerver_http_compression_gzip_coding
	) > 0;

}

// the quality of the file as it is, only when the request names it
static double cerver_http_compression_identity_quality (
	const char *accept_encoding, const size_t length
) {

	double quality = HTTP_COMPRESSION_UNSET_QUALITY;
	double any_quality = HTTP_COMPRESSION_UNSET_QUALITY;

	if (accept_encoding) {
		cerver_http_compression_accept (
			accept_encoding, length, &cerver_http_compression_identity_coding, &quality, &any_quality
		);
	}

	return quality;

}

// the formats of the files, from the first one that is used between equal qualities
static const struct {

	u32 format;
	HttpCompressionCoding coding;

} cerver_http_compression_formats[HTTP_COMPRESSION_N_FORMATS] = {
	{ CERVER_HTTP_PRECOMPRESSED_BROTLI, { "br", NULL } },
	{ CERVER_HTTP_PRECOMPRESSED_ZSTD, { HTTP_COMPRESSION_ZSTD_ENCODING, NULL } },
	{ CERVER_HTTP_PRECOMPRESSED_GZIP, { cerver_http_compression_gzip_name, cerver_http_compression_x_gzip_name } }
};

size_t cerver_http_compression_formats_accepted (
	const char *accept_encoding, const size_t length,
	const u32 formats, u32 *accepted
) {

	size_t n_accepted = 0;
	double qualities[HTTP_COMPRESSION_N_FORMATS] = { 0 };

	const double identity = cerver_http_compression_identity_quality (accept_encoding, length);

	for (size_t i = 0; i < HTTP_COMPRESSION_N_FORMATS; i++) {
		const double quality = (formats & cerver_http_compression_formats[i].format) ?
			cerver_http_compression_coding_quality (
				accept_encoding, length, &cerver_http_compression_formats[i].coding
			) : HTTP_COMPRESSION_UNSET_QUALITY;

		// the request can prefer the file as it is
		if ((quality > 0) && (quality >= identity)) {
			size_t position = n_accepted;
			while (position && (qualities[position - 1] < quality)) {
				qualities[position] = qualities[position - 1];
				accepted[position] = accepted[position - 1];
				position -= 1;
			}

			qualities[position] = quality;
			accepted[position] = cerver_http_compression_formats[i].format;
			n_accepted += 1;
		}
	}

	return n_accepted;

}

// RFC 8878 section 3.1.1.1, the header of a frame
#define HTTP_COMPRESSION_ZSTD_MAGIC_SIZE			4
#define HTTP_COMPRESSION_ZSTD_SINGLE_SEGMENT		0x20u
#define HTTP_COMPRESSION_ZSTD_RESERVED				0x08u
#define HTTP_COMPRESSION_ZSTD_CONTENT_SHIFT			6
#define HTTP_COMPRESSION_ZSTD_DICTIONARY_MASK		0x03u
#define HTTP_COMPRESSION_ZSTD_WINDOW_LOG			10
#define HTTP_COMPRESSION_ZSTD_WINDOW_SHIFT			3
#define HTTP_COMPRESSION_ZSTD_WINDOW_MASK			0x07u
#define HTTP_COMPRESSION_ZSTD_CONTENT_OFFSET		256

static const u8 cerver_http_compression_zstd_magic[HTTP_COMPRESSION_ZSTD_MAGIC_SIZE] = { 0x28, 0xb5, 0x2f, 0xfd };

static const size_t cerver_http_compression_zstd_content_sizes[] = { 1, 2, 4, 8 };

// a frame with a single segment has no window, it needs its whole content
// returns 0 when the header is not complete
static u64 cerver_http_compression_zstd_content (const u8 *header, const size_t length, const u8 descriptor) {

	const size_t start = HTTP_COMPRESSION_ZSTD_MAGIC_SIZE + 1;
	const size_t size = cerver_http_compression_zstd_content_sizes[descriptor >> HTTP_COMPRESSION_ZSTD_CONTENT_SHIFT];

	u64 content = 0;
	if ((start + size) <= length) {
		for (size_t i = 0; i < size; i++) content |= (u64) header[start + i] << (8 * i);

		if (size == 2) content += HTTP_COMPRESSION_ZSTD_CONTENT_OFFSET;

		// an empty content also has its header
		if (!content) content = 1;
	}

	return content;

}

static u64 cerver_http_compression_zstd_window (const u8 descriptor) {

	const u64 base = (u64) 1 << (HTTP_COMPRESSION_ZSTD_WINDOW_LOG + (descriptor >> HTTP_COMPRESSION_ZSTD_WINDOW_SHIFT));

	return base + ((base >> HTTP_COMPRESSION_ZSTD_WINDOW_SHIFT) * (descriptor & HTTP_COMPRESSION_ZSTD_WINDOW_MASK));

}

bool cerver_http_compression_zstd_is_readable (const u8 *header, const size_t length) {

	u64 window = 0;

	if (
		header && (length > (HTTP_COMPRESSION_ZSTD_MAGIC_SIZE + 1))
		&& !memcmp (header, cerver_http_compression_zstd_magic, HTTP_COMPRESSION_ZSTD_MAGIC_SIZE)
	) {
		const u8 descriptor = header[HTTP_COMPRESSION_ZSTD_MAGIC_SIZE];

		// the clients do not have a dictionary
		if (!(descriptor & (HTTP_COMPRESSION_ZSTD_RESERVED | HTTP_COMPRESSION_ZSTD_DICTIONARY_MASK))) {
			window = (descriptor & HTTP_COMPRESSION_ZSTD_SINGLE_SEGMENT) ?
				cerver_http_compression_zstd_content (header, length, descriptor) :
				cerver_http_compression_zstd_window (header[HTTP_COMPRESSION_ZSTD_MAGIC_SIZE + 1]);
		}
	}

	return window && (window <= HTTP_COMPRESSION_ZSTD_MAX_WINDOW);

}

static bool cerver_http_compression_has_suffix (
	const char *content_type, const size_t length,
	const char *suffix
) {

	const size_t suffix_length = strlen (suffix);

	return (length >= suffix_length)
		&& !strncasecmp (content_type + length - suffix_length, suffix, suffix_length);

}

bool cerver_http_compression_is_compressible (
	const char *content_type, const size_t length
) {

	bool compressible = false;

	if (content_type) {
		// the media type, without its parameters ("; charset=UTF-8")
		const char *parameters = (const char *) memchr (content_type, cerver_http_compression_type_parameters_separator, length);
		const char *end = cerver_http_compression_trim_end (content_type, parameters ? parameters : content_type + length);
		const size_t type_length = (size_t) (end - content_type);

		for (size_t i = 0; !compressible && (i < cerver_http_compression_n_types); i++) {
			const size_t prefix_length = strlen (cerver_http_compression_types[i]);
			compressible = (type_length >= prefix_length)
				&& !strncasecmp (content_type, cerver_http_compression_types[i], prefix_length);
		}

		for (size_t i = 0; !compressible && (i < cerver_http_compression_n_type_suffixes); i++) {
			compressible = cerver_http_compression_has_suffix (content_type, type_length, cerver_http_compression_type_suffixes[i]);
		}
	}

	return compressible;

}

bool cerver_http_compression_zstd (
	Arena *arena,
	const void *data, const size_t length,
	void **compressed, size_t *compressed_length
) {

	bool done = false;

	if (arena && data && length && compressed && compressed_length) {
		const size_t bound = cerver_zstd_bound (length);

		void *output = arena_alloc (arena, bound);
		if (output && cerver_zstd_compress (data, length, output, bound, compressed_length)) {
			*compressed = output;
			done = true;
		}
	}

	return done;

}

#ifdef CERVER_ZLIB

// the window bits of zlib plus 16 write a gzip header and trailer
#define HTTP_COMPRESSION_GZIP_WINDOW_BITS		(15 + 16)
#define HTTP_COMPRESSION_MEMORY_LEVEL			8

static voidpf cerver_http_compression_arena_alloc (voidpf opaque, uInt items, uInt size) {

	return arena_alloc ((Arena *) opaque, (size_t) items * (size_t) size);

}

// the memory is released with the arena
static void cerver_http_compression_arena_free (voidpf opaque, voidpf address) {

	(void) opaque;
	(void) address;

}

static bool cerver_http_compression_gzip_actual (
	z_stream *stream,
	const void *data, const size_t length,
	void **compressed, size_t *compressed_length
) {

	bool done = false;

	const uLong bound = deflateBound (stream, (uLong) length);
	Bytef *output = (Bytef *) arena_alloc ((Arena *) stream->opaque, (size_t) bound);
	if (output) {
		stream->next_in = (Bytef *) data;
		stream->avail_in = (uInt) length;
		stream->next_out = output;
		stream->avail_out = (uInt) bound;

		if (deflate (stream, Z_FINISH) == Z_STREAM_END) {
			*compressed = output;
			*compressed_length = (size_t) stream->total_out;
			done = true;
		}
	}

	return done;

}

bool cerver_http_compression_gzip (
	Arena *arena,
	const void *data, const size_t length, const int level,
	void **compressed, size_t *compressed_length
) {

	bool done = false;

	// zlib takes the lengths as 32 bits
	if (arena && data && length && compressed && compressed_length && (length <= (size_t) UINT32_MAX)) {
		z_stream stream;
		(void) memset (&stream, 0, sizeof (z_stream));
		stream.zalloc = cerver_http_compression_arena_alloc;
		stream.zfree = cerver_http_compression_arena_free;
		stream.opaque = arena;

		if (deflateInit2 (
			&stream, level, Z_DEFLATED,
			HTTP_COMPRESSION_GZIP_WINDOW_BITS, HTTP_COMPRESSION_MEMORY_LEVEL, Z_DEFAULT_STRATEGY
		) == Z_OK) {
			done = cerver_http_compression_gzip_actual (&stream, data, length, compressed, compressed_length);

			(void) deflateEnd (&stream);
		}
	}

	return done;

}

#else

bool cerver_http_compression_gzip (
	Arena *arena,
	const void *data, const size_t length, const int level,
	void **compressed, size_t *compressed_length
) {

	bool done = false;

	if (arena && data && length && compressed && compressed_length) {
		const size_t bound = cerver_gzip_bound (length);

		void *output = arena_alloc (arena, bound);
		if (output && cerver_gzip_compress (data, length, level, output, bound, compressed_length)) {
			*compressed = output;
			done = true;
		}
	}

	return done;

}

#endif
