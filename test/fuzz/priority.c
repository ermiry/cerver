#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/priority.h>

// the value of a priority header: one that is not a dictionary changes nothing, every priority is read as it was
// written, and two dictionaries are still one when a comma joins them, like two headers with the same name

#define FUZZ_PRIORITY_URGENCY				5

#define FUZZ_PRIORITY_SEPARATOR				','

static bool fuzz_priority_parse (Http2Priority *priority, const uint8_t *data, const size_t size) {

	priority->urgency = FUZZ_PRIORITY_URGENCY;
	priority->incremental = true;

	// a buffer of the exact size, so a read past it is found
	char *value = (char *) malloc (size);
	if (size && !value) abort ();
	if (size) (void) memcpy (value, data, size);

	const bool valid = http2_priority_parse (priority, value, size);

	free (value);

	if (priority->urgency >= HTTP2_PRIORITY_URGENCIES) abort ();
	if (!valid && ((priority->urgency != FUZZ_PRIORITY_URGENCY) || !priority->incremental)) abort ();

	return valid;

}

static void fuzz_priority_write (const Http2Priority *priority) {

	char buffer[HTTP2_PRIORITY_VALUE_SIZE];
	const size_t length = http2_priority_write (priority, buffer, HTTP2_PRIORITY_VALUE_SIZE);
	if (!length) abort ();

	Http2Priority read;
	http2_priority_init (&read);
	if (!http2_priority_parse (&read, buffer, length)) abort ();
	if ((read.urgency != priority->urgency) || (read.incremental != priority->incremental)) abort ();

}

static bool fuzz_priority_is_blank (const uint8_t *data, const size_t size) {

	bool blank = true;
	for (size_t index = 0; blank && (index < size); index++) blank = (data[index] == ' ');

	return blank;

}

static void fuzz_priority_join (const uint8_t *data, const size_t size) {

	uint8_t *joined = (uint8_t *) malloc ((size * 2) + 1);
	if (!joined) abort ();

	(void) memcpy (joined, data, size);
	joined[size] = FUZZ_PRIORITY_SEPARATOR;
	(void) memcpy (joined + size + 1, data, size);

	Http2Priority priority;
	if (!fuzz_priority_parse (&priority, joined, (size * 2) + 1)) abort ();

	free (joined);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	Http2Priority priority;
	const bool valid = fuzz_priority_parse (&priority, data, size);

	fuzz_priority_write (&priority);

	if (valid && !fuzz_priority_is_blank (data, size)) fuzz_priority_join (data, size);

	return 0;

}
