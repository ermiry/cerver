#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/http/requests/internal.h"
#include <cerver/http/responses/conditional.h>

// the first bytes are the size of a file, and the rest is a Range and also a traceparent: a part is always
// inside its file, and an id is always complete

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	uint32_t file_size = 0;

	if (size >= sizeof (file_size)) {
		(void) memcpy (&file_size, data, sizeof (file_size));

		// a copy without its end, so a read after it is found
		const size_t length = size - sizeof (file_size);
		char *value = (char *) malloc (length ? length : 1);
		if (value) {
			(void) memcpy (value, data + sizeof (file_size), length);

			HttpRange range;
			const HttpRangeResult result = cerver_http_range_parse (value, length, (off_t) file_size, &range);

			if (result == HTTP_RANGE_RESULT_PARTIAL) {
				if (!range.length || (range.start < 0)) abort ();
				if (((uint64_t) range.start + range.length) > file_size) abort ();
			}

			char trace_id[HTTP_REQUEST_TRACE_ID_SIZE] = { 0 };
			const bool valid = http_request_trace_id_parse (value, length, trace_id);
			if (strlen (trace_id) != (valid ? HTTP_REQUEST_TRACE_ID_LENGTH : 0)) abort ();

			free (value);
		}
	}

	return 0;

}
