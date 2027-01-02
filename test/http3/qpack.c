#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/http/http3/internal.h"

#include "../test.h"
#include "http3.h"

#define QPACK_TEST_FIELDS			8
#define QPACK_TEST_TEXT				512
#define QPACK_TEST_SIZE				65536

typedef struct QpackFields {

	char names[QPACK_TEST_FIELDS][QPACK_TEST_TEXT];
	char values[QPACK_TEST_FIELDS][QPACK_TEST_TEXT];
	bool sensitive[QPACK_TEST_FIELDS];
	unsigned int count;
	unsigned int stop;

} QpackFields;

static int qpack_field (void *data, const Http2HpackField *field) {

	QpackFields *fields = (QpackFields *) data;

	test_check_true (fields->count < QPACK_TEST_FIELDS);
	test_check_true ((field->name_length < QPACK_TEST_TEXT) && (field->value_length < QPACK_TEST_TEXT));

	(void) memcpy (fields->names[fields->count], field->name, field->name_length);
	(void) memcpy (fields->values[fields->count], field->value, field->value_length);
	fields->names[fields->count][field->name_length] = '\0';
	fields->values[fields->count][field->value_length] = '\0';
	fields->sensitive[fields->count] = field->sensitive;
	fields->count += 1;

	return fields->count == fields->stop;

}

// each section is a copy with its own size, so a read past its end is seen
static Http3QpackResult qpack_read (QpackFields *fields, const u8 *bytes, const size_t length, const size_t max_size) {

	Http3Qpack qpack;
	(void) memset (&qpack, 0, sizeof (Http3Qpack));
	(void) memset (fields, 0, sizeof (QpackFields));

	u8 *copy = (u8 *) malloc (length ? length : 1);
	test_check_ptr (copy);
	if (length) (void) memcpy (copy, bytes, length);

	const Http3QpackResult result = http3_qpack_decode (&qpack, copy, length, max_size, qpack_field, fields);

	free (copy);
	http3_qpack_end (&qpack);

	return result;

}

static Http2HpackField qpack_make (const char *name, const char *value, const bool sensitive) {

	const Http2HpackField field = { name, strlen (name), value, strlen (value), sensitive };

	return field;

}

// the example of RFC 9204 that uses no dynamic table, and the first one that does
static void test_qpack_standard (void) {

	static const u8 path[] = { 0x00, 0x00, 0x51, 0x0b, 0x2f, 0x69, 0x6e, 0x64, 0x65, 0x78, 0x2e, 0x68, 0x74, 0x6d, 0x6c };
	QpackFields fields;
	test_check_int_eq (qpack_read (&fields, path, sizeof (path), QPACK_TEST_SIZE), HTTP3_QPACK_RESULT_NONE, NULL);
	test_check_unsigned_eq (fields.count, 1, NULL);
	test_check_str_eq (fields.names[0], ":path", NULL);
	test_check_str_eq (fields.values[0], "/index.html", NULL);

	static const u8 dynamic[] = { 0x03, 0x81, 0x10, 0x11 };
	test_check_int_eq (qpack_read (&fields, dynamic, sizeof (dynamic), QPACK_TEST_SIZE), HTTP3_QPACK_RESULT_FAILED, NULL);

}

static void test_qpack_static (void) {

	Http2HpackField field;
	test_check_unsigned_eq (http3_qpack_static (HTTP3_QPACK_STATIC_ENTRIES, &field), 1, NULL);

	// every entry is one byte or two, and comes back the same
	for (unsigned int i = 0; i < HTTP3_QPACK_STATIC_ENTRIES; i++) {
		test_check_unsigned_eq (http3_qpack_static (i, &field), 0, NULL);
		test_check_unsigned_eq (field.name_length, strlen (field.name), NULL);
		test_check_unsigned_eq (field.value_length, strlen (field.value), NULL);

		u8 large[256];
		QuicWriter all;
		quic_writer_init (&all, large, sizeof (large));
		test_check_unsigned_eq (http3_qpack_prefix_write (&all), 0, NULL);
		test_check_unsigned_eq (http3_qpack_field_write (&all, &field), 0, NULL);
		test_check_unsigned_eq (all.length, (i < 63) ? 3 : 4, NULL);

		QpackFields fields;
		test_check_int_eq (qpack_read (&fields, large, all.length, QPACK_TEST_SIZE), HTTP3_QPACK_RESULT_NONE, NULL);
		test_check_str_eq (fields.names[0], field.name, NULL);
		test_check_str_eq (fields.values[0], field.value, NULL);
	}

}

static void test_qpack_fields (void) {

	char large[400];
	(void) memset (large, 'x', sizeof (large));
	large[sizeof (large) - 1] = '\0';

	const Http2HpackField sent[] = {
		qpack_make (":status", "200", false),
		qpack_make ("Content-Type", "application/json", false),
		qpack_make ("Content-Length", "1234", false),
		qpack_make ("X-Own-Header", "a value with Capitals & \x01\x7f\xff", false),
		qpack_make ("set-cookie", "secret", true),
		qpack_make ("x-large", large, true),
		qpack_make ("x-empty", "", false),
		qpack_make ("age", "0", true)
	};
	static const char *names[] = { ":status", "content-type", "content-length", "x-own-header", "set-cookie", "x-large", "x-empty", "age" };

	u8 bytes[2048];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (http3_qpack_prefix_write (&writer), 0, NULL);

	size_t size = 0;
	for (unsigned int i = 0; i < QPACK_TEST_FIELDS; i++) {
		const size_t before = writer.length;
		test_check_unsigned_eq (http3_qpack_field_write (&writer, &sent[i]), 0, NULL);
		test_check_true ((writer.length - before) <= http3_qpack_field_bound (&sent[i]));
		size += sent[i].name_length + sent[i].value_length + 32;
	}

	QpackFields fields;
	test_check_int_eq (qpack_read (&fields, bytes, writer.length, size), HTTP3_QPACK_RESULT_NONE, NULL);
	test_check_unsigned_eq (fields.count, QPACK_TEST_FIELDS, NULL);
	for (unsigned int i = 0; i < QPACK_TEST_FIELDS; i++) {
		test_check_str_eq (fields.names[i], names[i], NULL);
		test_check_str_eq (fields.values[i], sent[i].value, NULL);
		test_check_true (fields.sensitive[i] == sent[i].sensitive);
	}

	// one byte less than what they take
	test_check_int_eq (qpack_read (&fields, bytes, writer.length, size - 1), HTTP3_QPACK_RESULT_SIZE, NULL);
	test_check_unsigned_eq (fields.count, QPACK_TEST_FIELDS - 1, NULL);

	// a section that is cut ends between two fields, or fails
	unsigned int taken = 0;
	for (size_t length = 0; length < writer.length; length++) {
		const Http3QpackResult result = qpack_read (&fields, bytes, length, size);
		test_check_true ((result == HTTP3_QPACK_RESULT_NONE) || (result == HTTP3_QPACK_RESULT_FAILED));
		if (length < HTTP3_QPACK_PREFIX_SIZE) test_check_int_eq (result, HTTP3_QPACK_RESULT_FAILED, NULL);
		if (result == HTTP3_QPACK_RESULT_NONE) taken += 1;
	}
	// after the prefix, and after each field but the last one, that is the whole section
	test_check_unsigned_eq (taken, QPACK_TEST_FIELDS, NULL);

	// nothing is written when the field may not fit
	quic_writer_init (&writer, bytes, http3_qpack_field_bound (&sent[2]) - 1);
	test_check_unsigned_eq (http3_qpack_field_write (&writer, &sent[2]), 1, NULL);
	test_check_unsigned_eq (writer.length, 0, NULL);

}

static void test_qpack_invalid (void) {

	static const struct { u8 bytes[16]; size_t length; Http3QpackResult result; } cases[] = {
		// nothing, and only its first integer
		{ { 0 }, 0, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00 }, 1, HTTP3_QPACK_RESULT_FAILED },
		// no fields
		{ { 0x00, 0x00 }, 2, HTTP3_QPACK_RESULT_NONE },
		{ { 0x00, 0x05 }, 2, HTTP3_QPACK_RESULT_NONE },
		// a base before the first entry
		{ { 0x00, 0x80 }, 2, HTTP3_QPACK_RESULT_FAILED },
		// after the static table, that ends in 98
		{ { 0x00, 0x00, 0xff, 0x23 }, 4, HTTP3_QPACK_RESULT_NONE },
		{ { 0x00, 0x00, 0xff, 0x24 }, 4, HTTP3_QPACK_RESULT_FAILED },
		// the dynamic table: an entry, one after the base, a name and a name after the base
		{ { 0x00, 0x00, 0x80 }, 3, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00, 0x00, 0x10 }, 3, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00, 0x00, 0x40, 0x00 }, 4, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00, 0x00, 0x00, 0x00 }, 4, HTTP3_QPACK_RESULT_FAILED },
		// a string longer than its section, and an integer without an end or too large
		{ { 0x00, 0x00, 0x51, 0x05, 'a' }, 5, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00, 0x00, 0x51, 0x7f }, 4, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00, 0x00, 0x51, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01 }, 14, HTTP3_QPACK_RESULT_FAILED },
		{ { 0x00, 0x00, 0x51, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f }, 13, HTTP3_QPACK_RESULT_FAILED },
		// a padding of Huffman that is not made of ones
		{ { 0x00, 0x00, 0x51, 0x81, 0x00 }, 5, HTTP3_QPACK_RESULT_FAILED }
	};

	QpackFields fields;
	for (size_t i = 0; i < (sizeof (cases) / sizeof (cases[0])); i++) {
		test_check_int_eq (qpack_read (&fields, cases[i].bytes, cases[i].length, QPACK_TEST_SIZE), cases[i].result, NULL);
	}

	// a section that says that a string is large reserves nothing for it
	static const u8 huge[] = { 0x00, 0x00, 0x51, 0x7f, 0x80, 0x80, 0x80, 0x01 };
	Http3Qpack qpack;
	(void) memset (&qpack, 0, sizeof (Http3Qpack));
	(void) memset (&fields, 0, sizeof (QpackFields));
	test_check_int_eq (http3_qpack_decode (&qpack, huge, sizeof (huge), QPACK_TEST_SIZE, qpack_field, &fields), HTTP3_QPACK_RESULT_FAILED, NULL);
	test_check_true (qpack.size <= 256);
	http3_qpack_end (&qpack);

	// the handler stops it
	static const u8 two[] = { 0x00, 0x00, 0xc1, 0xd1 };
	u8 copy[sizeof (two)];
	(void) memcpy (copy, two, sizeof (two));
	(void) memset (&fields, 0, sizeof (QpackFields));
	fields.stop = 1;
	test_check_int_eq (http3_qpack_decode (&qpack, copy, sizeof (copy), QPACK_TEST_SIZE, qpack_field, &fields), HTTP3_QPACK_RESULT_HANDLER, NULL);
	test_check_unsigned_eq (fields.count, 1, NULL);
	http3_qpack_end (&qpack);

}

static void test_qpack_streams (void) {

	Http3QpackStream stream;
	(void) memset (&stream, 0, sizeof (Http3QpackStream));

	static const u8 capacity[] = { 0x20, 0x20 };
	static const u8 insert[] = { 0x20, 0xc0, 0x00 };
	test_check_int_eq (http3_qpack_encoder_stream (&stream, capacity, sizeof (capacity)), HTTP3_ERROR_NONE, NULL);
	test_check_int_eq (http3_qpack_encoder_stream (&stream, insert, sizeof (insert)), HTTP3_ERROR_QPACK_ENCODER_STREAM_ERROR, NULL);
	const u8 larger = 0x21;
	test_check_int_eq (http3_qpack_encoder_stream (&stream, &larger, 1), HTTP3_ERROR_QPACK_ENCODER_STREAM_ERROR, NULL);

	// streams that were left, one byte at a time
	static const u8 left[] = { 0x44, 0x7f, 0x80, 0x01, 0x40 };
	for (size_t i = 0; i < sizeof (left); i++) {
		test_check_int_eq (http3_qpack_decoder_stream (&stream, &left[i], 1), HTTP3_ERROR_NONE, NULL);
	}
	test_check_false (stream.inside);

	// a section and an entry that cerver never sent
	const u8 section = 0x84;
	const u8 entries = 0x01;
	test_check_int_eq (http3_qpack_decoder_stream (&stream, &section, 1), HTTP3_ERROR_QPACK_DECODER_STREAM_ERROR, NULL);
	(void) memset (&stream, 0, sizeof (Http3QpackStream));
	test_check_int_eq (http3_qpack_decoder_stream (&stream, &entries, 1), HTTP3_ERROR_QPACK_DECODER_STREAM_ERROR, NULL);

	// an integer without an end
	(void) memset (&stream, 0, sizeof (Http3QpackStream));
	u8 endless[12];
	(void) memset (endless, 0xff, sizeof (endless));
	endless[0] = 0x7f;
	test_check_int_eq (http3_qpack_decoder_stream (&stream, endless, sizeof (endless)), HTTP3_ERROR_QPACK_DECODER_STREAM_ERROR, NULL);

}

void http3_tests_qpack (void) {

	(void) printf ("Testing HTTP/3 QPACK...\n");

	test_run (test_qpack_standard);
	test_run (test_qpack_static);
	test_run (test_qpack_fields);
	test_run (test_qpack_invalid);
	test_run (test_qpack_streams);

}
