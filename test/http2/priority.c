#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/priority.h>

#include "../test.h"
#include "http2.h"

// the priority before each value, different from the default one, so a member that is ignored is seen
#define PRIORITY_TEST_URGENCY				6

// a value and what it does to the priority of the test
typedef struct PriorityTestValue {

	const char *value;
	u8 urgency;
	bool incremental;

} PriorityTestValue;

static const PriorityTestValue priority_test_values[] = {
	// the members of a priority
	{ "", 6, true },
	{ "   ", 6, true },
	{ "u=0", 0, true },
	{ "u=7", 7, true },
	{ "i", 6, true },
	{ "i=?1", 6, true },
	{ "i=?0", 6, false },
	{ "u=1, i=?0", 1, false },
	{ "i=?0,u=2", 2, false },
	{ "  u=1 \t,\t i=?0  ", 1, false },

	// the last value of a key that is repeated
	{ "u=1, u=5", 5, true },
	{ "u=1, u=9", 6, true },
	{ "i=?0, i", 6, true },

	// a member with another type or out of its range is ignored, and the other ones are not
	{ "u=8, i=?0", 6, false },
	{ "u=-1, i=?0", 6, false },
	{ "u=1.0, i=?0", 6, false },
	{ "u, i=?0", 6, false },
	{ "u=\"1\", i=?0", 6, false },
	{ "u=one, i=?0", 6, false },
	{ "u=(1), i=?0", 6, false },
	{ "u=999999999999999, i=?0", 6, false },
	{ "i=1, u=2", 2, true },
	{ "i=(), u=2", 2, true },

	// the keys that are not of a priority, with every type
	{ "a=1, u=2", 2, true },
	{ "ui=1, iu, u=2", 2, true },
	{ "ux=1, ix=?0", 6, true },
	{ "*k_-.*9=-12.125, u=2", 2, true },
	{ "a=\"b,\\\"\\\\ u=5\", u=2", 2, true },
	{ "a=*b/c:d, u=2", 2, true },
	{ "a=:aGVsbG8=:, u=2", 2, true },
	{ "a=::, u=2", 2, true },
	{ "a=(1 \"b\"  c;d=?0 ), u=2", 2, true },

	// the parameters are not members
	{ "u=2;u=5;  i=?0;x", 2, true },
	{ "a=();u=5, u=2", 2, true },
	{ "i;u=5", 6, true }
};

#define PRIORITY_TEST_VALUES				(sizeof (priority_test_values) / sizeof (priority_test_values[0]))

// the values that are not a dictionary change nothing, also when their first members are valid
static const char *priority_test_invalid[] = {
	",", "u=1,", "u=1, ", "u=1,,i", ",u=1", "u=1 i", "u=1;", "u=1; ,i", "u=", "u=1, i=", "\tu=1",
	"U=1", "1=u", "=1", "-u=1", "u =1", "u= 1", "u=1, \"i\"",
	"u=-", "u=--1", "u=1.", "u=.1", "u=1.2345", "u=1234567890123456", "u=1234567890123.1",
	"u=1, i=?", "u=1, i=?2", "u=1, i=?10",
	"u=1, a=\"b", "u=1, a=\"b\\c\"", "u=1, a=\"b\\", "u=1, a=\"b\tc\"", "u=1, a=\"\x7F\"", "u=1, a=\"\xC3\xB1\"",
	"u=1, a=:b", "u=1, a=:b-c:", "u=1, a=(1", "u=1, a=(1,2)", "u=1, a=(1\"b\")", "u=1, a=((1))", "u=1, a=@1",
	"u=1, a=(1;)", "u=1;A=2"
};

#define PRIORITY_TEST_INVALID				(sizeof (priority_test_invalid) / sizeof (priority_test_invalid[0]))

// the value in a buffer of its exact size, without an end, so a read past it is found
static bool priority_test_parse (Http2Priority *priority, const char *value, const size_t length) {

	priority->urgency = PRIORITY_TEST_URGENCY;
	priority->incremental = true;

	char *copy = (char *) malloc (length + 1);
	test_check_ptr (copy);
	char *start = copy + 1;
	(void) memcpy (start, value, length);

	const bool valid = http2_priority_parse (priority, start, length);

	free (copy);

	return valid;

}

static void test_priority_init (void) {

	Http2Priority priority = { 0, true };
	http2_priority_init (&priority);

	test_check_unsigned_eq (priority.urgency, HTTP2_PRIORITY_DEFAULT_URGENCY, NULL);
	test_check_false (priority.incremental);

}

static void test_priority_parse (void) {

	for (size_t index = 0; index < PRIORITY_TEST_VALUES; index++) {
		const PriorityTestValue *expected = &priority_test_values[index];

		Http2Priority priority;
		test_check (priority_test_parse (&priority, expected->value, strlen (expected->value)), expected->value);

		test_check_unsigned_eq (priority.urgency, expected->urgency, expected->value);
		test_check_unsigned_eq (priority.incremental, expected->incremental, expected->value);
	}

	Http2Priority priority = { PRIORITY_TEST_URGENCY, true };
	test_check (http2_priority_parse (&priority, NULL, 0), NULL);
	test_check_unsigned_eq (priority.urgency, PRIORITY_TEST_URGENCY, NULL);

}

static void test_priority_parse_invalid (void) {

	for (size_t index = 0; index < PRIORITY_TEST_INVALID; index++) {
		const char *value = priority_test_invalid[index];

		Http2Priority priority;
		test_check (!priority_test_parse (&priority, value, strlen (value)), value);

		test_check_unsigned_eq (priority.urgency, PRIORITY_TEST_URGENCY, value);
		test_check_unsigned_eq (priority.incremental, true, value);
	}

	// a byte in 0 is not the end of the value
	const char with_end[] = { 'u', '=', '1', '\0' };
	Http2Priority priority;
	test_check (!priority_test_parse (&priority, with_end, sizeof (with_end)), NULL);

}

// every priority is read as it was written
static void test_priority_write (void) {

	for (unsigned int urgency = 0; urgency < HTTP2_PRIORITY_URGENCIES; urgency++) {
		for (unsigned int incremental = 0; incremental < 2; incremental++) {
			const Http2Priority written = { (u8) urgency, (incremental != 0) };

			char buffer[HTTP2_PRIORITY_VALUE_SIZE];
			const size_t length = http2_priority_write (&written, buffer, HTTP2_PRIORITY_VALUE_SIZE);
			test_check_unsigned_eq (length, strlen (buffer), NULL);

			Http2Priority read = { PRIORITY_TEST_URGENCY, !written.incremental };
			test_check (http2_priority_parse (&read, buffer, length), NULL);
			test_check_unsigned_eq (read.urgency, written.urgency, NULL);
			test_check_unsigned_eq (read.incremental, written.incremental, NULL);
		}
	}

	char buffer[HTTP2_PRIORITY_VALUE_SIZE];

	const Http2Priority valid = { 1, false };
	test_check_unsigned_eq (http2_priority_write (&valid, buffer, strlen ("u=1, i=?0")), 0, NULL);

	const Http2Priority invalid = { HTTP2_PRIORITY_URGENCIES, false };
	test_check_unsigned_eq (http2_priority_write (&invalid, buffer, HTTP2_PRIORITY_VALUE_SIZE), 0, NULL);

}

void http2_tests_priority (void) {

	(void) printf ("\nTesting HTTP/2 priorities...\n");

	test_run (test_priority_init);
	test_run (test_priority_parse);
	test_run (test_priority_parse_invalid);
	test_run (test_priority_write);

	(void) printf ("Done!\n");

}
