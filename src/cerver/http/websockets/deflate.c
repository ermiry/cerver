#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <strings.h>

#ifdef CERVER_ZLIB
#include <zlib.h>
#endif

#include "cerver/types/types.h"

#include "cerver/compression/deflate.h"
#include "cerver/compression/inflate.h"

#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/frame.h"

#define CERVER_HTTP_WEB_SOCKET_DEFLATE_NAME_LENGTH				(sizeof (CERVER_HTTP_WEB_SOCKET_DEFLATE_NAME) - 1)

static const char *cerver_http_web_socket_deflate_server_no_context_takeover = { "server_no_context_takeover" };
static const char *cerver_http_web_socket_deflate_client_no_context_takeover = { "client_no_context_takeover" };
static const char *cerver_http_web_socket_deflate_server_max_window_bits = { "server_max_window_bits" };
static const char *cerver_http_web_socket_deflate_client_max_window_bits = { "client_max_window_bits" };

static const char cerver_http_web_socket_deflate_extension_separator = ',';
static const char cerver_http_web_socket_deflate_parameter_separator = ';';
static const char cerver_http_web_socket_deflate_value_separator = '=';
static const char cerver_http_web_socket_deflate_quote = '"';
static const char cerver_http_web_socket_deflate_escape = '\\';
static const char cerver_http_web_socket_deflate_space = ' ';
static const char cerver_http_web_socket_deflate_tab = '\t';
static const char cerver_http_web_socket_deflate_zero = '0';

// the characters that can not be part of a token (RFC 9110 section 5.6.2)
static const char *cerver_http_web_socket_deflate_delimiters = { "()<>@,;:\\\"/[]?={}" };

// the last character that is not a control one
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_LAST_VISIBLE			0x7E

#define CERVER_HTTP_WEB_SOCKET_DEFLATE_PARAMETER_FORMAT		"; %s"
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_BITS_FORMAT				"; %s=%u"

// the most digits of a number of window bits
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_BITS_MAX_DIGITS			2

#define CERVER_HTTP_WEB_SOCKET_DEFLATE_DECIMAL_BASE			10

// the bits that mark each parameter that was seen in an offer
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_SERVER_NO_CONTEXT	(1 << 0)
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_NO_CONTEXT	(1 << 1)
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_SERVER_BITS		(1 << 2)
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_BITS		(1 << 3)

// the bytes of a token or a value of a parameter
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE				(1 << 6)

// the first size of the output of the compressor, that doubles when it is full
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_OUTPUT_SIZE				(1 << 12)

// the bytes that the decompressor writes before it gives them to the sink
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_CHUNK_SIZE				(1 << 14)

// the end of a flushed block, that the sender removes and the receiver adds again (RFC 7692 section 7.2.1)
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE				4

static const u8 cerver_http_web_socket_deflate_tail[CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE] = { 0x00, 0x00, 0xFF, 0xFF };

// the window bits that a side takes when the memory of the compression is over its budget:
// the compressor of cerver does not take less memory with a smaller window, and zlib does not compress with one
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_DEGRADED_BITS			9

#ifdef CERVER_ZLIB
// the payload of a message without bytes: the header of a block without compression
static const u8 cerver_http_web_socket_deflate_empty_block = 0x00;

// the bit of the data_type of zlib that says that inflate () stopped between two blocks
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_BLOCK_BOUNDARY			(1 << 7)
#endif

// the memory that the compressions of the connections can take, and the one that they took
struct CerverHttpWebSocketDeflateBudget {

	size_t limit;
	size_t used;
	// the owner and each compression that was created with the budget
	unsigned int references;

};

// a compression with the budget that it took its memory from
typedef struct CerverHttpWebSocketDeflateActual {

	// the first field, so the compression is given as it
	CerverHttpWebSocketDeflate deflate;
	CerverHttpWebSocketDeflateBudget *budget;
	size_t reserved;

} CerverHttpWebSocketDeflateActual;

void cerver_http_web_socket_deflate_options_init (
	CerverHttpWebSocketDeflateOptions *options
) {

	if (options) {
		options->enabled = false;
		options->level = CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_LEVEL;
		options->memory_level = CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_MEMORY_LEVEL;
		options->window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
		options->no_context_takeover = false;
		options->min_size = CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_MIN_SIZE;
		options->budget = NULL;
	}

}

// cerver compresses with its own code, and with zlib when it was built with it
bool cerver_http_web_socket_deflate_available (void) {

	return true;

}

// the smallest window that the compressor of this build takes: zlib does not compress with 2^8
static u8 cerver_http_web_socket_deflate_compression_bits_min (void) {

	#ifdef CERVER_ZLIB
	return CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_COMPRESSION_BITS;
	#else
	return CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS;
	#endif

}

#pragma region budget

CerverHttpWebSocketDeflateBudget *cerver_http_web_socket_deflate_budget_create (const size_t limit) {

	CerverHttpWebSocketDeflateBudget *budget = (CerverHttpWebSocketDeflateBudget *) calloc (
		1, sizeof (CerverHttpWebSocketDeflateBudget)
	);

	if (budget) {
		budget->limit = limit;
		budget->references = 1;
	}

	return budget;

}

static void cerver_http_web_socket_deflate_budget_retain (CerverHttpWebSocketDeflateBudget *budget) {

	(void) __atomic_add_fetch (&budget->references, 1, __ATOMIC_SEQ_CST);

}

// the budget is released with its last reference: a connection can outlive the owner of its budget
static void cerver_http_web_socket_deflate_budget_release (CerverHttpWebSocketDeflateBudget *budget) {

	if (!__atomic_sub_fetch (&budget->references, 1, __ATOMIC_SEQ_CST)) free (budget);

}

void cerver_http_web_socket_deflate_budget_delete (CerverHttpWebSocketDeflateBudget *budget) {

	if (budget) cerver_http_web_socket_deflate_budget_release (budget);

}

void cerver_http_web_socket_deflate_budget_set_limit (CerverHttpWebSocketDeflateBudget *budget, const size_t limit) {

	if (budget) __atomic_store_n (&budget->limit, limit, __ATOMIC_SEQ_CST);

}

size_t cerver_http_web_socket_deflate_budget_limit (const CerverHttpWebSocketDeflateBudget *budget) {

	return budget ? __atomic_load_n (&budget->limit, __ATOMIC_SEQ_CST) : 0;

}

size_t cerver_http_web_socket_deflate_budget_used (const CerverHttpWebSocketDeflateBudget *budget) {

	return budget ? __atomic_load_n (&budget->used, __ATOMIC_SEQ_CST) : 0;

}

// a budget without a limit takes any cost
static bool cerver_http_web_socket_deflate_budget_fits (
	const CerverHttpWebSocketDeflateBudget *budget, const size_t cost
) {

	bool fits = true;

	const size_t limit = cerver_http_web_socket_deflate_budget_limit (budget);
	if (limit) {
		const size_t used = cerver_http_web_socket_deflate_budget_used (budget);

		fits = (used < limit) && (cost <= (limit - used));
	}

	return fits;

}

#pragma endregion

#pragma region parse

// a position in the value of a Sec-WebSocket-Extensions header
typedef struct CerverHttpWebSocketDeflateCursor {

	const char *value;
	size_t length;
	size_t position;

	// the syntax was broken, nothing after it can be trusted
	bool broken;

} CerverHttpWebSocketDeflateCursor;

// one extension of the list, with its parameters
typedef struct CerverHttpWebSocketDeflateExtension {

	bool is_deflate;

	// a parameter that is unknown, repeated or with a wrong value
	bool invalid;

	unsigned int seen;

	bool server_no_context_takeover;
	bool client_no_context_takeover;

	u8 server_max_window_bits;
	u8 client_max_window_bits;

} CerverHttpWebSocketDeflateExtension;

static void cerver_http_web_socket_deflate_skip_spaces (CerverHttpWebSocketDeflateCursor *cursor) {

	while (
		(cursor->position < cursor->length)
		&& (
			(cursor->value[cursor->position] == cerver_http_web_socket_deflate_space)
			|| (cursor->value[cursor->position] == cerver_http_web_socket_deflate_tab)
		)
	) {
		cursor->position += 1;
	}

}

static bool cerver_http_web_socket_deflate_is_token_char (const char c) {

	return (c > cerver_http_web_socket_deflate_space) && (c <= CERVER_HTTP_WEB_SOCKET_DEFLATE_LAST_VISIBLE)
		&& !strchr (cerver_http_web_socket_deflate_delimiters, c);

}

// reads a token in token (with its '\0'), returns its length, 0 when there is none
static size_t cerver_http_web_socket_deflate_read_token (
	CerverHttpWebSocketDeflateCursor *cursor, char *token
) {

	size_t length = 0;
	cerver_http_web_socket_deflate_skip_spaces (cursor);
	while (
		(cursor->position < cursor->length)
		&& cerver_http_web_socket_deflate_is_token_char (cursor->value[cursor->position])
	) {
		if (length < (CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE - 1)) token[length] = cursor->value[cursor->position];
		length += 1;
		cursor->position += 1;
	}

	if (length >= CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE) cursor->broken = true;

	token[(length < CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE) ? length : 0] = '\0';
	cerver_http_web_socket_deflate_skip_spaces (cursor);

	return length;

}

// reads a quoted string in value, without its quotes and escapes
static size_t cerver_http_web_socket_deflate_read_quoted (
	CerverHttpWebSocketDeflateCursor *cursor, char *value
) {

	size_t length = 0;
	bool closed = false;

	cursor->position += 1;
	while (!closed && (cursor->position < cursor->length)) {
		char c = cursor->value[cursor->position];
		cursor->position += 1;

		if (c == cerver_http_web_socket_deflate_quote) {
			closed = true;
		}

		else {
			if ((c == cerver_http_web_socket_deflate_escape) && (cursor->position < cursor->length)) {
				c = cursor->value[cursor->position];
				cursor->position += 1;
			}

			if (length < (CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE - 1)) value[length] = c;
			length += 1;
		}
	}

	if (!closed || (length >= CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE)) cursor->broken = true;

	value[(length < CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE) ? length : 0] = '\0';
	cerver_http_web_socket_deflate_skip_spaces (cursor);

	return length;

}

// a number of window bits, 8 to 15, only with digits
static bool cerver_http_web_socket_deflate_parse_bits (const char *value, u8 *bits) {

	bool valid = false;

	const size_t length = strlen (value);
	if ((length > 0) && (length <= CERVER_HTTP_WEB_SOCKET_DEFLATE_BITS_MAX_DIGITS)) {
		unsigned int number = 0;
		valid = true;
		for (size_t i = 0; i < length; i++) {
			if (!isdigit ((unsigned char) value[i])) valid = false;
			else {
				number = (number * CERVER_HTTP_WEB_SOCKET_DEFLATE_DECIMAL_BASE)
					+ (unsigned int) (value[i] - cerver_http_web_socket_deflate_zero);
			}
		}

		valid = valid && (value[0] != cerver_http_web_socket_deflate_zero)
			&& (number >= CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS)
			&& (number <= CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS);

		if (valid) *bits = (u8) number;
	}

	return valid;

}

// marks a parameter as seen, a repeated one makes the extension invalid
static bool cerver_http_web_socket_deflate_see (
	CerverHttpWebSocketDeflateExtension *extension, const unsigned int bit
) {

	if (extension->seen & bit) extension->invalid = true;
	extension->seen |= bit;

	return !extension->invalid;

}

// a parameter without a value
static void cerver_http_web_socket_deflate_parameter_flag (
	CerverHttpWebSocketDeflateExtension *extension,
	const unsigned int bit, bool *flag, const bool has_value
) {

	if (has_value) extension->invalid = true;
	else if (cerver_http_web_socket_deflate_see (extension, bit)) *flag = true;

}

// a parameter of window bits, its value is optional only when it can be empty
static void cerver_http_web_socket_deflate_parameter_bits (
	CerverHttpWebSocketDeflateExtension *extension,
	const unsigned int bit, u8 *bits,
	const char *value, const bool has_value, const bool value_optional
) {

	if (cerver_http_web_socket_deflate_see (extension, bit)) {
		if (has_value) {
			if (!cerver_http_web_socket_deflate_parse_bits (value, bits)) extension->invalid = true;
		}

		else if (!value_optional) {
			extension->invalid = true;
		}
	}

}

// applies a parameter of permessage-deflate,
// client_max_window_bits can be empty only in an offer
static void cerver_http_web_socket_deflate_parameter (
	CerverHttpWebSocketDeflateExtension *extension,
	const char *name, const char *value, const bool has_value,
	const bool offer
) {

	if (!strcasecmp (name, cerver_http_web_socket_deflate_server_no_context_takeover)) {
		cerver_http_web_socket_deflate_parameter_flag (
			extension, CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_SERVER_NO_CONTEXT,
			&extension->server_no_context_takeover, has_value
		);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_deflate_client_no_context_takeover)) {
		cerver_http_web_socket_deflate_parameter_flag (
			extension, CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_NO_CONTEXT,
			&extension->client_no_context_takeover, has_value
		);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_deflate_server_max_window_bits)) {
		cerver_http_web_socket_deflate_parameter_bits (
			extension, CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_SERVER_BITS,
			&extension->server_max_window_bits, value, has_value, false
		);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_deflate_client_max_window_bits)) {
		cerver_http_web_socket_deflate_parameter_bits (
			extension, CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_BITS,
			&extension->client_max_window_bits, value, has_value, offer
		);
	}

	else {
		extension->invalid = true;
	}

}

// reads the value of a parameter, a token or a quoted string
static bool cerver_http_web_socket_deflate_read_value (
	CerverHttpWebSocketDeflateCursor *cursor, char *value
) {

	bool has_value = false;

	if (
		(cursor->position < cursor->length)
		&& (cursor->value[cursor->position] == cerver_http_web_socket_deflate_value_separator)
	) {
		cursor->position += 1;
		cerver_http_web_socket_deflate_skip_spaces (cursor);

		if (
			(cursor->position < cursor->length)
			&& (cursor->value[cursor->position] == cerver_http_web_socket_deflate_quote)
		) {
			(void) cerver_http_web_socket_deflate_read_quoted (cursor, value);
		}

		else if (!cerver_http_web_socket_deflate_read_token (cursor, value)) {
			cursor->broken = true;
		}

		has_value = true;
	}

	return has_value;

}

// reads the parameters of an extension, until the ',' that ends it
static void cerver_http_web_socket_deflate_read_parameters (
	CerverHttpWebSocketDeflateCursor *cursor,
	CerverHttpWebSocketDeflateExtension *extension, const bool offer
) {

	char name[CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE];
	char value[CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE];

	while (
		!cursor->broken
		&& (cursor->position < cursor->length)
		&& (cursor->value[cursor->position] == cerver_http_web_socket_deflate_parameter_separator)
	) {
		cursor->position += 1;

		if (!cerver_http_web_socket_deflate_read_token (cursor, name)) {
			cursor->broken = true;
		}

		else {
			value[0] = '\0';
			const bool has_value = cerver_http_web_socket_deflate_read_value (cursor, value);
			if (extension->is_deflate && !cursor->broken) {
				cerver_http_web_socket_deflate_parameter (extension, name, value, has_value, offer);
			}
		}
	}

}

// reads the next extension of the list
// returns false when there are no more, or the syntax is broken
static bool cerver_http_web_socket_deflate_read_extension (
	CerverHttpWebSocketDeflateCursor *cursor,
	CerverHttpWebSocketDeflateExtension *extension, const bool offer
) {

	(void) memset (extension, 0, sizeof (CerverHttpWebSocketDeflateExtension));
	extension->server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	extension->client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	char name[CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE];

	// empty elements of the list are skipped
	cerver_http_web_socket_deflate_skip_spaces (cursor);
	while (
		(cursor->position < cursor->length)
		&& (cursor->value[cursor->position] == cerver_http_web_socket_deflate_extension_separator)
	) {
		cursor->position += 1;
		cerver_http_web_socket_deflate_skip_spaces (cursor);
	}

	bool read = false;
	if (!cursor->broken && (cursor->position < cursor->length)) {
		if (!cerver_http_web_socket_deflate_read_token (cursor, name)) {
			cursor->broken = true;
		}

		else {
			extension->is_deflate = !strcasecmp (name, CERVER_HTTP_WEB_SOCKET_DEFLATE_NAME);
			cerver_http_web_socket_deflate_read_parameters (cursor, extension, offer);

			const bool ended = (cursor->position >= cursor->length)
				|| (cursor->value[cursor->position] == cerver_http_web_socket_deflate_extension_separator);

			if (!ended) cursor->broken = true;
			read = !cursor->broken;
		}
	}

	return read;

}

#pragma endregion

#pragma region negotiation

// the window bits of the compressor of cerver, that zlib can use
static u8 cerver_http_web_socket_deflate_options_bits (
	const CerverHttpWebSocketDeflateOptions *options
) {

	u8 bits = options->window_bits;
	if (bits < cerver_http_web_socket_deflate_compression_bits_min ()) bits = cerver_http_web_socket_deflate_compression_bits_min ();
	if (bits > CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS) bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	return bits;

}

// a memory level out of its range is not one: it is not cut to a byte, that could make it a valid one
static u8 cerver_http_web_socket_deflate_memory_level (const int memory_level) {

	return (
		(memory_level >= CERVER_DEFLATE_MIN_MEMORY_LEVEL) && (memory_level <= CERVER_DEFLATE_MAX_MEMORY_LEVEL)
	) ? (u8) memory_level : 0;

}

// the window bits of the compressor of this side
static u8 cerver_http_web_socket_deflate_compressor_bits (
	const CerverHttpWebSocketRole role, const CerverHttpWebSocketDeflateParameters *parameters
) {

	const u8 bits = (role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER) ?
		parameters->server_max_window_bits : parameters->client_max_window_bits;

	return (bits < cerver_http_web_socket_deflate_compression_bits_min ()) ?
		cerver_http_web_socket_deflate_compression_bits_min () : bits;

}

// the window bits of the decompressor of this side: the ones of the compressor of the peer
// only when the response has them, a peer that was not told can use any window (RFC 7692 section 7.2.2)
static u8 cerver_http_web_socket_deflate_decompressor_bits (
	const CerverHttpWebSocketRole role, const CerverHttpWebSocketDeflateParameters *parameters
) {

	u8 bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;

	#ifndef CERVER_ZLIB
	if ((role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER) && parameters->client_max_window_bits_set) {
		bits = parameters->client_max_window_bits;
	}

	else if ((role != CERVER_HTTP_WEB_SOCKET_ROLE_SERVER) && parameters->server_max_window_bits_set) {
		bits = parameters->server_max_window_bits;
	}

	if (bits > CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS) bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
	if (bits < CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS) bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS;
	#else
	// the decompressor of zlib always takes the largest window
	(void) role;
	(void) parameters;
	#endif

	return bits;

}

size_t cerver_http_web_socket_deflate_cost (
	const CerverHttpWebSocketRole role,
	const CerverHttpWebSocketDeflateParameters *parameters,
	const CerverHttpWebSocketDeflateOptions *options
) {

	size_t cost = 0;

	if (parameters && options) {
		cost = sizeof (CerverHttpWebSocketDeflateActual)
			+ cerver_inflate_memory (cerver_http_web_socket_deflate_decompressor_bits (role, parameters))
			+ cerver_deflate_memory (
				cerver_http_web_socket_deflate_compressor_bits (role, parameters),
				cerver_http_web_socket_deflate_memory_level (options->memory_level)
			)
			+ CERVER_HTTP_WEB_SOCKET_DEFLATE_OUTPUT_SIZE + CERVER_HTTP_WEB_SOCKET_DEFLATE_CHUNK_SIZE;
	}

	return cost;

}

// the parameters that take the least memory: no side keeps its context between two messages,
// and both compress with a small window; the client is only told its window when it offered it
static void cerver_http_web_socket_deflate_degrade (
	const CerverHttpWebSocketDeflateExtension *offer, CerverHttpWebSocketDeflateParameters *parameters
) {

	parameters->server_no_context_takeover = true;
	parameters->client_no_context_takeover = true;

	if (parameters->server_max_window_bits > CERVER_HTTP_WEB_SOCKET_DEFLATE_DEGRADED_BITS) {
		parameters->server_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_DEGRADED_BITS;
	}

	parameters->server_max_window_bits_set = true;

	if (offer->seen & CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_BITS) {
		if (parameters->client_max_window_bits > CERVER_HTTP_WEB_SOCKET_DEFLATE_DEGRADED_BITS) {
			parameters->client_max_window_bits = CERVER_HTTP_WEB_SOCKET_DEFLATE_DEGRADED_BITS;
		}

		parameters->client_max_window_bits_set = true;
	}

}

// the parameters of an offer fit in the budget of the options, as they are or with the least memory
// returns false when they do not fit either way
static bool cerver_http_web_socket_deflate_accept_budget (
	const CerverHttpWebSocketDeflateExtension *offer,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
) {

	bool fits = cerver_http_web_socket_deflate_budget_fits (
		options->budget, cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, parameters, options)
	);

	if (!fits) {
		cerver_http_web_socket_deflate_degrade (offer, parameters);

		fits = cerver_http_web_socket_deflate_budget_fits (
			options->budget, cerver_http_web_socket_deflate_cost (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, parameters, options)
		);
	}

	return fits;

}

// the server decides the parameters of an offer that it can accept
// returns false when it has to decline it
static bool cerver_http_web_socket_deflate_accept_offer (
	const CerverHttpWebSocketDeflateExtension *offer,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
) {

	bool accepted = false;

	u8 bits = cerver_http_web_socket_deflate_options_bits (options);
	const bool limited = (offer->seen & CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_SERVER_BITS) != 0;
	if (!limited || (offer->server_max_window_bits >= cerver_http_web_socket_deflate_compression_bits_min ())) {
		if (limited && (offer->server_max_window_bits < bits)) bits = offer->server_max_window_bits;

		(void) memset (parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));

		parameters->server_no_context_takeover = offer->server_no_context_takeover || options->no_context_takeover;
		parameters->client_no_context_takeover = offer->client_no_context_takeover || options->no_context_takeover;

		parameters->server_max_window_bits = bits;
		parameters->server_max_window_bits_set = limited || (bits < CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS);

		// the client keeps its window: what it offered is a hint, and it is not told one
		parameters->client_max_window_bits = (offer->seen & CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_BITS) ?
			offer->client_max_window_bits : CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS;
		parameters->client_max_window_bits_set = false;

		accepted = cerver_http_web_socket_deflate_accept_budget (offer, options, parameters);
	}

	return accepted;

}

bool cerver_http_web_socket_deflate_negotiate (
	const char *offers, const size_t length,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
) {

	bool accepted = false;

	if (
		offers && options && parameters
		&& options->enabled && cerver_http_web_socket_deflate_available ()
	) {
		CerverHttpWebSocketDeflateCursor cursor = { offers, length, 0, false };
		CerverHttpWebSocketDeflateExtension extension;

		while (!accepted && cerver_http_web_socket_deflate_read_extension (&cursor, &extension, true)) {
			if (extension.is_deflate && !extension.invalid) {
				accepted = cerver_http_web_socket_deflate_accept_offer (&extension, options, parameters);
			}
		}
	}

	return accepted;

}

// appends text to the value, returns false when it does not fit
static bool cerver_http_web_socket_deflate_append (
	char *value, const size_t size, size_t *length, const char *text
) {

	bool appended = false;

	const size_t text_length = strlen (text);
	if ((*length + text_length) < size) {
		(void) memcpy (value + *length, text, text_length);
		*length += text_length;
		value[*length] = '\0';
		appended = true;
	}

	return appended;

}

// appends "; name" or "; name=bits"
static bool cerver_http_web_socket_deflate_append_parameter (
	char *value, const size_t size, size_t *length,
	const char *name, const u8 bits, const bool with_bits
) {

	char parameter[CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE];
	const int written = with_bits ?
		snprintf (
			parameter, CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE,
			CERVER_HTTP_WEB_SOCKET_DEFLATE_BITS_FORMAT, name, (unsigned int) bits
		) :
		snprintf (parameter, CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE, CERVER_HTTP_WEB_SOCKET_DEFLATE_PARAMETER_FORMAT, name);

	return (written > 0) && (written < CERVER_HTTP_WEB_SOCKET_DEFLATE_TOKEN_SIZE)
		&& cerver_http_web_socket_deflate_append (value, size, length, parameter);

}

size_t cerver_http_web_socket_deflate_response (
	const CerverHttpWebSocketDeflateParameters *parameters,
	char *value, const size_t size
) {

	size_t length = 0;
	bool fits = parameters && value && size
		&& cerver_http_web_socket_deflate_append (value, size, &length, CERVER_HTTP_WEB_SOCKET_DEFLATE_NAME);

	if (fits && parameters->server_no_context_takeover) {
		fits = cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_server_no_context_takeover, 0, false
		);
	}

	if (fits && parameters->client_no_context_takeover) {
		fits = cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_client_no_context_takeover, 0, false
		);
	}

	if (fits && parameters->server_max_window_bits_set) {
		fits = cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_server_max_window_bits,
			parameters->server_max_window_bits, true
		);
	}

	if (fits && parameters->client_max_window_bits_set) {
		fits = cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_client_max_window_bits,
			parameters->client_max_window_bits, true
		);
	}

	return fits ? length : 0;

}

size_t cerver_http_web_socket_deflate_offer (
	const CerverHttpWebSocketDeflateOptions *options,
	char *value, const size_t size
) {

	size_t length = 0;
	bool fits = options && value && size
		&& cerver_http_web_socket_deflate_append (value, size, &length, CERVER_HTTP_WEB_SOCKET_DEFLATE_NAME);

	if (fits && options->no_context_takeover) {
		fits = cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_server_no_context_takeover, 0, false
		) && cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_client_no_context_takeover, 0, false
		);
	}

	// the client says that it can limit its window, to the value of the response
	if (fits) {
		const u8 bits = cerver_http_web_socket_deflate_options_bits (options);
		fits = cerver_http_web_socket_deflate_append_parameter (
			value, size, &length, cerver_http_web_socket_deflate_client_max_window_bits,
			bits, bits < CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS
		);
	}

	return fits ? length : 0;

}

// the parameters of a valid response, from the side of the client
static bool cerver_http_web_socket_deflate_accept_response (
	const CerverHttpWebSocketDeflateExtension *response,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
) {

	bool accepted = false;

	u8 bits = cerver_http_web_socket_deflate_options_bits (options);
	const bool limited = (response->seen & CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_CLIENT_BITS) != 0;
	if (!limited || (response->client_max_window_bits >= cerver_http_web_socket_deflate_compression_bits_min ())) {
		if (limited && (response->client_max_window_bits < bits)) bits = response->client_max_window_bits;

		(void) memset (parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));

		parameters->server_no_context_takeover = response->server_no_context_takeover;
		parameters->client_no_context_takeover = response->client_no_context_takeover || options->no_context_takeover;

		parameters->server_max_window_bits = response->server_max_window_bits;
		parameters->server_max_window_bits_set = (response->seen & CERVER_HTTP_WEB_SOCKET_DEFLATE_SEEN_SERVER_BITS) != 0;

		parameters->client_max_window_bits = bits;
		parameters->client_max_window_bits_set = limited;

		accepted = true;
	}

	return accepted;

}

bool cerver_http_web_socket_deflate_accept (
	const char *value, const size_t length,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
) {

	bool accepted = false;

	if (
		value && options && parameters
		&& options->enabled && cerver_http_web_socket_deflate_available ()
	) {
		CerverHttpWebSocketDeflateCursor cursor = { value, length, 0, false };
		CerverHttpWebSocketDeflateExtension extension;

		// the response has only the extension that was offered, once
		unsigned int n_extensions = 0;
		bool valid = true;
		while (valid && cerver_http_web_socket_deflate_read_extension (&cursor, &extension, false)) {
			n_extensions += 1;
			valid = extension.is_deflate && !extension.invalid && (n_extensions == 1)
				&& cerver_http_web_socket_deflate_accept_response (&extension, options, parameters);
		}

		accepted = valid && !cursor.broken && (n_extensions == 1);
	}

	return accepted;

}

#pragma endregion

#pragma region streams

// the memory of a compression is taken from the budget when it is created and not when it is first used,
// so a connection is never left without its compression later because of the budget
static void cerver_http_web_socket_deflate_reserve (
	CerverHttpWebSocketDeflateActual *actual, const CerverHttpWebSocketDeflateOptions *options
) {

	if (options->budget) {
		actual->budget = options->budget;
		actual->reserved = cerver_http_web_socket_deflate_cost (
			actual->deflate.role, &actual->deflate.parameters, options
		);

		cerver_http_web_socket_deflate_budget_retain (actual->budget);
		(void) __atomic_add_fetch (&actual->budget->used, actual->reserved, __ATOMIC_SEQ_CST);
	}

}

static void cerver_http_web_socket_deflate_unreserve (CerverHttpWebSocketDeflateActual *actual) {

	if (actual->budget) {
		(void) __atomic_sub_fetch (&actual->budget->used, actual->reserved, __ATOMIC_SEQ_CST);

		cerver_http_web_socket_deflate_budget_release (actual->budget);
	}

}

CerverHttpWebSocketDeflate *cerver_http_web_socket_deflate_create (
	const CerverHttpWebSocketRole role,
	const CerverHttpWebSocketDeflateParameters *parameters,
	const CerverHttpWebSocketDeflateOptions *options
) {

	CerverHttpWebSocketDeflate *deflate = NULL;

	if (parameters && options) {
		CerverHttpWebSocketDeflateActual *actual = (CerverHttpWebSocketDeflateActual *) calloc (
			1, sizeof (CerverHttpWebSocketDeflateActual)
		);

		if (actual) {
			// the compression is the first field of what was allocated: it is given, and released, as it
			deflate = (CerverHttpWebSocketDeflate *) actual;
			deflate->role = role;
			deflate->parameters = *parameters;
			deflate->level = options->level;
			deflate->memory_level = options->memory_level;
			deflate->min_size = options->min_size;

			cerver_http_web_socket_deflate_reserve (actual, options);
		}
	}

	return deflate;

}

// the compressor of cerver starts each message from zero
static bool cerver_http_web_socket_deflate_compressor_resets (const CerverHttpWebSocketDeflate *deflate) {

	return (deflate->role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER) ?
		deflate->parameters.server_no_context_takeover : deflate->parameters.client_no_context_takeover;

}

// the peer starts each message from zero, so the decompressor does too
static bool cerver_http_web_socket_deflate_decompressor_resets (const CerverHttpWebSocketDeflate *deflate) {

	return (deflate->role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER) ?
		deflate->parameters.client_no_context_takeover : deflate->parameters.server_no_context_takeover;

}

#ifdef CERVER_ZLIB

static z_stream *cerver_http_web_socket_deflate_compressor (CerverHttpWebSocketDeflate *deflate) {

	if (!deflate->compressor) {
		z_stream *stream = (z_stream *) calloc (1, sizeof (z_stream));
		if (stream) {
			// a negative window is raw deflate, without the header and the checksum of zlib
			if (deflateInit2 (
				stream, deflate->level, Z_DEFLATED,
				-((int) cerver_http_web_socket_deflate_compressor_bits (deflate->role, &deflate->parameters)),
				deflate->memory_level, Z_DEFAULT_STRATEGY
			) == Z_OK) {
				deflate->compressor = stream;
			}

			else {
				free (stream);
			}
		}
	}

	return (z_stream *) deflate->compressor;

}

static z_stream *cerver_http_web_socket_deflate_decompressor (CerverHttpWebSocketDeflate *deflate) {

	if (!deflate->decompressor) {
		z_stream *stream = (z_stream *) calloc (1, sizeof (z_stream));
		u8 *chunk = (u8 *) malloc (CERVER_HTTP_WEB_SOCKET_DEFLATE_CHUNK_SIZE);
		if (
			stream && chunk
			&& (inflateInit2 (stream, -CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS) == Z_OK)
		) {
			deflate->decompressor = stream;
			deflate->chunk = chunk;
			deflate->chunk_size = CERVER_HTTP_WEB_SOCKET_DEFLATE_CHUNK_SIZE;
		}

		else {
			free (stream);
			free (chunk);
		}
	}

	return (z_stream *) deflate->decompressor;

}

#endif

// doubles the output when it is full
static bool cerver_http_web_socket_deflate_output_reserve (CerverHttpWebSocketDeflate *deflate) {

	bool reserved = true;

	if (deflate->output_size == deflate->output_capacity) {
		const size_t capacity = deflate->output_capacity ?
			(deflate->output_capacity * 2) : CERVER_HTTP_WEB_SOCKET_DEFLATE_OUTPUT_SIZE;

		u8 *output = (u8 *) realloc (deflate->output, capacity);
		if (output) {
			deflate->output = output;
			deflate->output_capacity = capacity;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

#ifdef CERVER_ZLIB

// runs the compressor until it takes all the input, and until it flushes everything at the end
static u8 cerver_http_web_socket_deflate_compress_run (
	CerverHttpWebSocketDeflate *compression, z_stream *stream, const int flush
) {

	u8 retval = 0;

	bool running = true;
	while (running && !retval) {
		if (!cerver_http_web_socket_deflate_output_reserve (compression)) {
			retval = 1;
			break;
		}

		stream->next_out = compression->output + compression->output_size;
		stream->avail_out = (uInt) (compression->output_capacity - compression->output_size);

		const int result = deflate (stream, flush);
		compression->output_size = compression->output_capacity - stream->avail_out;

		if ((result != Z_OK) && (result != Z_BUF_ERROR)) retval = 1;

		// a flush is complete when it did not fill the output
		running = stream->avail_in || !stream->avail_out;
	}

	return retval;

}

// a message without bytes is an empty block without compression, without its tail
// (RFC 7692 section 7.2.3.6), that does not change the context that the peer keeps
// returns 0 on success, 1 on error
static u8 cerver_http_web_socket_deflate_compress_empty (CerverHttpWebSocketDeflate *deflate) {

	u8 retval = 1;

	if (cerver_http_web_socket_deflate_output_reserve (deflate)) {
		deflate->output[0] = cerver_http_web_socket_deflate_empty_block;
		deflate->output_size = sizeof (cerver_http_web_socket_deflate_empty_block);

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_deflate_compress (
	CerverHttpWebSocketDeflate *deflate,
	const void *data, const size_t size, const bool end,
	const u8 **output, size_t *output_size
) {

	u8 retval = 1;

	z_stream *stream = deflate ? cerver_http_web_socket_deflate_compressor (deflate) : NULL;
	if (
		stream && (data || !size) && output && output_size
		&& (size <= CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX)
	) {
		deflate->output_size = 0;

		stream->next_in = (Bytef *) data;
		stream->avail_in = (uInt) size;

		retval = cerver_http_web_socket_deflate_compress_run (
			deflate, stream, end ? Z_SYNC_FLUSH : Z_NO_FLUSH
		);

		if (!retval && end) {
			if (
				(deflate->output_size >= CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE)
				&& !memcmp (
					deflate->output + deflate->output_size - CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE,
					cerver_http_web_socket_deflate_tail, CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE
				)
			) {
				deflate->output_size -= CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE;
			}

			// the compressor gives nothing for a flush without input right after another flush
			if (!deflate->output_size) retval = cerver_http_web_socket_deflate_compress_empty (deflate);

			if (cerver_http_web_socket_deflate_compressor_resets (deflate)) (void) deflateReset (stream);
		}

		*output = deflate->output;
		*output_size = deflate->output_size;
	}

	return retval;

}

// a block with BFINAL ends the stream of zlib, but not the message nor the context of the connection
// (RFC 7692 section 7.2.3.4): the inflater starts again in the next byte and keeps its window,
// inflateResetKeep () is the inflateReset () that does not forget it
// returns 0 on success, 1 on error
static u8 cerver_http_web_socket_deflate_decompress_restart (
	CerverHttpWebSocketDeflate *deflate, z_stream *stream
) {

	u8 retval = CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED;

	if (inflateResetKeep (stream) == Z_OK) {
		deflate->ended = true;

		retval = 0;
	}

	return retval;

}

// the memory of zlib is a failure of cerver, anything else is in the bytes of the peer
static u8 cerver_http_web_socket_deflate_decompress_error (const int result) {

	return (result == Z_MEM_ERROR) ?
		CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED : CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID;

}

// inflates the input that the stream has, giving each piece to the sink
static u8 cerver_http_web_socket_deflate_decompress_run (
	CerverHttpWebSocketDeflate *deflate, z_stream *stream,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	u8 retval = 0;

	bool running = true;
	while (running && !retval) {
		const uInt input = stream->avail_in;

		stream->next_out = deflate->chunk;
		stream->avail_out = (uInt) deflate->chunk_size;

		deflate->ended = false;

		const int result = inflate (stream, Z_SYNC_FLUSH);
		const size_t produced = deflate->chunk_size - stream->avail_out;

		if (produced && sink (sink_data, deflate->chunk, produced)) retval = CERVER_HTTP_WEB_SOCKET_INFLATE_STOPPED;

		if (result == Z_STREAM_END) {
			const u8 restarted = cerver_http_web_socket_deflate_decompress_restart (deflate, stream);
			if (!retval) retval = restarted;

			// the blocks that follow the last one
			running = (stream->avail_in != 0);
		}

		else if ((result != Z_OK) && (result != Z_BUF_ERROR)) {
			if (!retval) retval = cerver_http_web_socket_deflate_decompress_error (result);
		}

		else if (!produced && (input == stream->avail_in)) {
			// zlib can not go on, the input is truncated until the next piece
			running = false;
		}

		else {
			running = stream->avail_in || !stream->avail_out;
		}
	}

	return retval;

}

static u8 cerver_http_web_socket_deflate_decompress_input (
	CerverHttpWebSocketDeflate *deflate, z_stream *stream,
	const u8 *data, const size_t size,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	u8 retval = 0;

	if (size) {
		stream->next_in = (Bytef *) data;
		stream->avail_in = (uInt) size;
		retval = cerver_http_web_socket_deflate_decompress_run (deflate, stream, sink, sink_data);
	}

	return retval;

}

// the end of a message: the tail that its sender removed completes the empty block of its flush,
// and the inflater must be left between two blocks, a message that ends inside one was cut
// a message that ends right after a block with BFINAL is complete without the tail
// returns 0 on success, CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID on a message that is not complete
static u8 cerver_http_web_socket_deflate_decompress_end (
	CerverHttpWebSocketDeflate *deflate, z_stream *stream,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	u8 retval = 0;

	if (!deflate->ended) {
		stream->next_in = (Bytef *) cerver_http_web_socket_deflate_tail;
		stream->avail_in = CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE;
		retval = cerver_http_web_socket_deflate_decompress_run (deflate, stream, sink, sink_data);

		// a last block that ends with the last byte of the tail is the empty block that ends a message too
		if (!retval && !deflate->ended && !(stream->data_type & CERVER_HTTP_WEB_SOCKET_DEFLATE_BLOCK_BOUNDARY)) {
			retval = CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID;
		}
	}

	if (!retval && cerver_http_web_socket_deflate_decompressor_resets (deflate)) {
		(void) inflateReset (stream);
	}

	return retval;

}

u8 cerver_http_web_socket_deflate_decompress (
	CerverHttpWebSocketDeflate *deflate,
	const u8 *data, const size_t size, const bool end,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	// without its decompressor (its memory) or with a piece that zlib does not take
	u8 retval = CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED;

	z_stream *stream = deflate ? cerver_http_web_socket_deflate_decompressor (deflate) : NULL;
	if (stream && (data || !size) && sink && (size <= CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX)) {
		retval = cerver_http_web_socket_deflate_decompress_input (deflate, stream, data, size, sink, sink_data);

		if (!retval && end) {
			retval = cerver_http_web_socket_deflate_decompress_end (deflate, stream, sink, sink_data);
		}

		if (end) deflate->ended = false;
	}

	return retval;

}

static void cerver_http_web_socket_deflate_streams_delete (CerverHttpWebSocketDeflate *deflate) {

	if (deflate->compressor) {
		(void) deflateEnd ((z_stream *) deflate->compressor);
		free (deflate->compressor);
	}

	if (deflate->decompressor) {
		(void) inflateEnd ((z_stream *) deflate->decompressor);
		free (deflate->decompressor);
	}

}

#else

// the level of the options that means the default one
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_LEVEL_DEFAULT			(-1)

static CerverDeflate *cerver_http_web_socket_deflate_compressor (CerverHttpWebSocketDeflate *deflate) {

	if (!deflate->compressor) {
		deflate->compressor = cerver_deflate_create (
			(deflate->level == CERVER_HTTP_WEB_SOCKET_DEFLATE_LEVEL_DEFAULT) ?
				CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_LEVEL : deflate->level,
			cerver_http_web_socket_deflate_compressor_bits (deflate->role, &deflate->parameters),
			cerver_http_web_socket_deflate_memory_level (deflate->memory_level)
		);
	}

	return (CerverDeflate *) deflate->compressor;

}

static CerverInflate *cerver_http_web_socket_deflate_decompressor (CerverHttpWebSocketDeflate *deflate) {

	if (!deflate->chunk) {
		deflate->chunk = (u8 *) malloc (CERVER_HTTP_WEB_SOCKET_DEFLATE_CHUNK_SIZE);
		if (deflate->chunk) deflate->chunk_size = CERVER_HTTP_WEB_SOCKET_DEFLATE_CHUNK_SIZE;
	}

	if (deflate->chunk && !deflate->decompressor) {
		deflate->decompressor = cerver_inflate_create (
			cerver_http_web_socket_deflate_decompressor_bits (deflate->role, &deflate->parameters)
		);
	}

	return deflate->chunk ? (CerverInflate *) deflate->decompressor : NULL;

}

// runs the compressor until it takes all the input, and until its flush is complete at the end
// returns 0 on success, 1 on error
static u8 cerver_http_web_socket_deflate_compress_run (
	CerverHttpWebSocketDeflate *compression, CerverDeflate *deflate,
	const u8 *data, size_t size, const CerverDeflateFlush flush
) {

	u8 retval = 0;

	bool running = true;
	while (running && !retval) {
		if (!cerver_http_web_socket_deflate_output_reserve (compression)) {
			retval = 1;
			break;
		}

		size_t produced = 0;
		const CerverDeflateResult result = cerver_deflate_run (
			deflate, &data, &size,
			compression->output + compression->output_size,
			compression->output_capacity - compression->output_size, &produced,
			flush
		);

		compression->output_size += produced;

		if (result == CERVER_DEFLATE_RESULT_ERROR) retval = 1;

		// without a flush the compressor is done when it took the input and did not fill the output
		running = (flush == CERVER_DEFLATE_FLUSH_NONE) ?
			(size || (compression->output_size == compression->output_capacity)) :
			(result != CERVER_DEFLATE_RESULT_DONE);
	}

	return retval;

}

// the flush of the end of a message always ends with the tail, that is removed; a message without bytes
// is left as the header of its empty block (RFC 7692 section 7.2.3.6)
// a compressor that does not keep its context is released until the next message
static void cerver_http_web_socket_deflate_compress_end (CerverHttpWebSocketDeflate *deflate) {

	if (deflate->output_size >= CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE) {
		deflate->output_size -= CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE;
	}

	if (cerver_http_web_socket_deflate_compressor_resets (deflate)) {
		cerver_deflate_delete ((CerverDeflate *) deflate->compressor);
		deflate->compressor = NULL;
	}

}

u8 cerver_http_web_socket_deflate_compress (
	CerverHttpWebSocketDeflate *deflate,
	const void *data, const size_t size, const bool end,
	const u8 **output, size_t *output_size
) {

	u8 retval = 1;

	CerverDeflate *compressor = deflate ? cerver_http_web_socket_deflate_compressor (deflate) : NULL;
	if (compressor && (data || !size) && output && output_size) {
		deflate->output_size = 0;

		retval = cerver_http_web_socket_deflate_compress_run (
			deflate, compressor, (const u8 *) data, size,
			end ? CERVER_DEFLATE_FLUSH_SYNC : CERVER_DEFLATE_FLUSH_NONE
		);

		if (!retval && end) cerver_http_web_socket_deflate_compress_end (deflate);

		*output = deflate->output;
		*output_size = deflate->output_size;
	}

	return retval;

}

// the memory of the decompressor is a failure of cerver, anything else is in the bytes of the peer
static u8 cerver_http_web_socket_deflate_decompress_error (const CerverInflateResult result) {

	return (result == CERVER_INFLATE_RESULT_MEMORY) ?
		CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED : CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID;

}

// decompresses some bytes, giving each piece to the sink
// a block with BFINAL does not end the message nor the context of the connection
// (RFC 7692 section 7.2.3.4): the decompressor goes on in the next byte and keeps its window
static u8 cerver_http_web_socket_deflate_decompress_run (
	CerverHttpWebSocketDeflate *deflate, CerverInflate *inflate,
	const u8 *data, size_t size,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	u8 retval = 0;

	bool running = true;
	while (running && !retval) {
		size_t produced = 0;

		deflate->ended = false;

		const CerverInflateResult result = cerver_inflate_run (
			inflate, &data, &size, deflate->chunk, deflate->chunk_size, &produced
		);

		if (produced && sink (sink_data, deflate->chunk, produced)) retval = CERVER_HTTP_WEB_SOCKET_INFLATE_STOPPED;

		if (result == CERVER_INFLATE_RESULT_END) {
			cerver_inflate_restart (inflate);
			deflate->ended = true;

			// the blocks that follow the last one
			running = (size != 0);
		}

		else if (result != CERVER_INFLATE_RESULT_OK) {
			if (!retval) retval = cerver_http_web_socket_deflate_decompress_error (result);
		}

		else {
			// the decompressor has more to write when it filled the piece
			running = size || (produced == deflate->chunk_size);
		}
	}

	return retval;

}

// the end of a message: the tail that its sender removed completes the empty block of its flush,
// and the decompressor must be left between two blocks, a message that ends inside one was cut
// a message that ends right after a block with BFINAL is complete without the tail
// a decompressor of a peer that does not keep its context is released until the next message
// returns 0 on success, CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID on a message that is not complete
static u8 cerver_http_web_socket_deflate_decompress_end (
	CerverHttpWebSocketDeflate *deflate, CerverInflate *inflate,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	u8 retval = 0;

	if (!deflate->ended) {
		retval = cerver_http_web_socket_deflate_decompress_run (
			deflate, inflate, cerver_http_web_socket_deflate_tail, CERVER_HTTP_WEB_SOCKET_DEFLATE_TAIL_SIZE, sink, sink_data
		);

		if (!retval && !cerver_inflate_at_boundary (inflate)) retval = CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID;
	}

	if (!retval && cerver_http_web_socket_deflate_decompressor_resets (deflate)) {
		cerver_inflate_delete (inflate);
		deflate->decompressor = NULL;
	}

	return retval;

}

u8 cerver_http_web_socket_deflate_decompress (
	CerverHttpWebSocketDeflate *deflate,
	const u8 *data, const size_t size, const bool end,
	CerverHttpWebSocketInflateSink sink, void *sink_data
) {

	// without its decompressor (its memory)
	u8 retval = CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED;

	CerverInflate *inflate = deflate ? cerver_http_web_socket_deflate_decompressor (deflate) : NULL;
	if (inflate && (data || !size) && sink) {
		retval = size ?
			cerver_http_web_socket_deflate_decompress_run (deflate, inflate, data, size, sink, sink_data) : 0;

		if (!retval && end) {
			retval = cerver_http_web_socket_deflate_decompress_end (deflate, inflate, sink, sink_data);
		}

		if (end) deflate->ended = false;
	}

	return retval;

}

static void cerver_http_web_socket_deflate_streams_delete (CerverHttpWebSocketDeflate *deflate) {

	cerver_deflate_delete ((CerverDeflate *) deflate->compressor);
	cerver_inflate_delete ((CerverInflate *) deflate->decompressor);

}

#endif

// the output of a message is never bigger than what its bytes take with the fixed codes
size_t cerver_http_web_socket_deflate_bound (const CerverHttpWebSocketDeflate *deflate, const size_t size) {

	return deflate ? cerver_deflate_bound (size) : 0;

}

// the compression is the first field of what cerver_http_web_socket_deflate_create () allocated
void cerver_http_web_socket_deflate_delete (CerverHttpWebSocketDeflate *deflate) {

	if (deflate) {
		cerver_http_web_socket_deflate_streams_delete (deflate);

		free (deflate->output);
		free (deflate->chunk);

		cerver_http_web_socket_deflate_unreserve ((CerverHttpWebSocketDeflateActual *) deflate);

		free (deflate);
	}

}

#pragma endregion
