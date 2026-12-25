#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/http/headers/fields.h>
#include <cerver/http/headers/types.h>

// a list of headers with a small limit: each operation takes its kind, its type, the lengths of its name and
// its value, and their bytes. The lines are always the ones of the fields, one after the other, and no value
// adds a line of its own

#define FUZZ_HEADERS_OPERATION_SIZE			5
#define FUZZ_HEADERS_LENGTH_FACTOR			8
#define FUZZ_HEADERS_MAX_LENGTH				(1 << 11)

typedef enum FuzzHeadersOperation {

	FUZZ_HEADERS_OPERATION_ADD = 0,
	FUZZ_HEADERS_OPERATION_SET = 1,
	FUZZ_HEADERS_OPERATION_ADD_NAME = 2,
	FUZZ_HEADERS_OPERATION_SET_NAME = 3,
	FUZZ_HEADERS_OPERATION_REMOVE = 4,
	FUZZ_HEADERS_OPERATION_REMOVE_NAME = 5,

	FUZZ_HEADERS_OPERATION_COUNT = 6

} FuzzHeadersOperation;

static void fuzz_headers_check (const HttpHeaders *headers) {

	if (headers->length > headers->max_length) abort ();

	size_t length = 0;
	const char *lines = http_headers_lines (headers, &length);

	size_t offset = 0;
	for (unsigned int idx = 0; idx < headers->count; idx++) {
		size_t line_length = 0;
		const char *line = http_headers_field_line (headers, http_headers_get (headers, idx), &line_length);

		if ((line != (lines + offset)) || (line_length < strlen (": \r\n"))) abort ();

		// the only end of a line is its own
		if (memchr (line, '\r', line_length) != (line + line_length - strlen ("\r\n"))) abort ();
		if (memchr (line, '\n', line_length) != (line + line_length - 1)) abort ();
		if (memchr (line, '\0', line_length)) abort ();

		offset += line_length;
	}

	if (offset != length) abort ();

}

static void fuzz_headers_operation (
	HttpHeaders *headers, const uint8_t kind, const http_header type,
	const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	const size_t length = headers->length;
	const unsigned int count = headers->count;

	u8 failed = 0;
	switch (kind % FUZZ_HEADERS_OPERATION_COUNT) {
		case FUZZ_HEADERS_OPERATION_ADD:
			failed = http_headers_add (headers, type, value, value_length);
			break;

		case FUZZ_HEADERS_OPERATION_SET:
			failed = http_headers_set (headers, type, value, value_length);
			if (!failed && (http_headers_count (headers, type) != 1)) abort ();
			break;

		case FUZZ_HEADERS_OPERATION_ADD_NAME:
			failed = http_headers_add_with_name (headers, name, name_length, value, value_length);
			break;

		case FUZZ_HEADERS_OPERATION_SET_NAME:
			failed = http_headers_set_with_name (headers, name, name_length, value, value_length);
			if (!failed && (http_headers_count_with_name (headers, name, name_length) != 1)) abort ();
			break;

		case FUZZ_HEADERS_OPERATION_REMOVE:
			(void) http_headers_remove (headers, type);
			if (http_headers_count (headers, type)) abort ();
			break;

		default:
			(void) http_headers_remove_with_name (headers, name, name_length);
			break;
	}

	// a header that was not added leaves the list as it was
	if (failed && ((headers->length != length) || (headers->count != count))) abort ();

	fuzz_headers_check (headers);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	HttpHeaders headers;
	http_headers_init (&headers);
	http_headers_set_max_length (&headers, FUZZ_HEADERS_MAX_LENGTH);

	while (size >= FUZZ_HEADERS_OPERATION_SIZE) {
		const uint8_t kind = data[0];
		const http_header type = (http_header) (data[1] % HTTP_HEADERS_SIZE);
		size_t name_length = data[2];
		size_t value_length = ((size_t) data[3] * FUZZ_HEADERS_LENGTH_FACTOR) + (data[4] % FUZZ_HEADERS_LENGTH_FACTOR);

		data += FUZZ_HEADERS_OPERATION_SIZE;
		size -= FUZZ_HEADERS_OPERATION_SIZE;

		if (name_length > size) name_length = size;
		if (value_length > (size - name_length)) value_length = size - name_length;

		fuzz_headers_operation (
			&headers, kind, type,
			(const char *) data, name_length,
			(const char *) data + name_length, value_length
		);

		data += name_length + value_length;
		size -= name_length + value_length;
	}

	http_headers_reset (&headers);

	return 0;

}
