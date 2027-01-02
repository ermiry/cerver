#include <stdio.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/http/http3/internal.h"

#include "../test.h"
#include "http3.h"

static void test_frame_header (void) {

	static const u64 numbers[] = { 0, 63, 64, 16383, 16384, 1073741823, 1073741824, QUIC_VARINT_MAX };
	const size_t count = sizeof (numbers) / sizeof (numbers[0]);

	for (size_t i = 0; i < (count * count); i++) {
		u8 bytes[HTTP3_FRAME_HEADER_MAX + 1];
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		test_check_unsigned_eq (http3_frame_header_write (&writer, numbers[i / count], numbers[i % count]), 0, NULL);
		const size_t length = writer.length;
		bytes[length] = 0xff;

		// in two pieces, cut in each place, and with one more byte that is not of it
		for (size_t cut = 0; cut <= length; cut++) {
			Http3Header header;
			(void) memset (&header, 0, sizeof (Http3Header));
			u64 values[2] = { 1, 1 };
			size_t taken = 0;

			const bool first = http3_header_read (&header, bytes, cut, 2, values, &taken);
			test_check_true (first == (cut == length));
			test_check_unsigned_eq (taken, cut, NULL);

			if (!first) {
				test_check_true (http3_header_read (&header, bytes + cut, length + 1 - cut, 2, values, &taken));
				test_check_unsigned_eq (taken, length - cut, NULL);
			}
			test_check_true ((values[0] == numbers[i / count]) && (values[1] == numbers[i % count]));
			test_check_unsigned_eq (header.length, 0, NULL);
		}

		// it does not fit
		quic_writer_init (&writer, bytes, length - 1);
		test_check_unsigned_eq (http3_frame_header_write (&writer, numbers[i / count], numbers[i % count]), 1, NULL);
		test_check_unsigned_eq (writer.length, 0, NULL);
	}

	// only the type of a stream
	Http3Header header;
	(void) memset (&header, 0, sizeof (Http3Header));
	static const u8 type[] = { 0x40, 0x02, 0x00 };
	u64 value = 0;
	size_t taken = 0;
	test_check_true (http3_header_read (&header, type, sizeof (type), 1, &value, &taken));
	test_check_true ((value == 2) && (taken == 2));

}

static void test_frame_settings (void) {

	static const struct { u8 bytes[16]; size_t length; Http3Error error; } cases[] = {
		{ { 0 }, 0, HTTP3_ERROR_NONE },
		{ { 0x01, 0x00, 0x06, 0x44, 0x00, 0x07, 0x00, 0x21, 0x05 }, 9, HTTP3_ERROR_NONE },
		{ { 0x08, 0x01 }, 2, HTTP3_ERROR_NONE },
		{ { 0x08, 0x02 }, 2, HTTP3_ERROR_SETTINGS_ERROR },
		// one without its value, and one that is cut
		{ { 0x06 }, 1, HTTP3_ERROR_FRAME_ERROR },
		{ { 0x06, 0x44 }, 2, HTTP3_ERROR_FRAME_ERROR },
		// the ones of HTTP/2, and one that is repeated
		{ { 0x02, 0x00 }, 2, HTTP3_ERROR_SETTINGS_ERROR },
		{ { 0x05, 0x00 }, 2, HTTP3_ERROR_SETTINGS_ERROR },
		{ { 0x21, 0x00, 0x21, 0x00 }, 4, HTTP3_ERROR_SETTINGS_ERROR }
	};

	for (size_t i = 0; i < (sizeof (cases) / sizeof (cases[0])); i++) {
		Http3PeerSettings settings;
		test_check_int_eq (http3_settings_read (&settings, cases[i].bytes, cases[i].length), cases[i].error, NULL);
		if (cases[i].error == HTTP3_ERROR_NONE) {
			test_check_true (settings.max_field_section_size == ((i == 1) ? 1024 : QUIC_VARINT_MAX));
		}
	}

	// more of them than any client has
	u8 many[195];
	size_t length = 0;
	for (unsigned int i = 0; i < 65; i++) {
		many[length] = (u8) (0x40 | (i >> 8));
		many[length + 1] = (u8) (0x80 + i);
		many[length + 2] = 0;
		length += 3;
	}
	Http3PeerSettings settings;
	test_check_int_eq (http3_settings_read (&settings, many, length - 3), HTTP3_ERROR_NONE, NULL);
	test_check_int_eq (http3_settings_read (&settings, many, length), HTTP3_ERROR_EXCESSIVE_LOAD, NULL);

}

static void test_frame_reserved (void) {

	unsigned int count = 0;
	for (u64 type = 0; type < 256; type++) if (http3_frame_type_is_reserved (type)) count += 1;
	test_check_unsigned_eq (count, 4, NULL);
	test_check_false (http3_frame_type_is_reserved (HTTP3_FRAME_TYPE_GOAWAY));

}

void http3_tests_frame (void) {

	(void) printf ("Testing HTTP/3 frames...\n");

	test_run (test_frame_header);
	test_run (test_frame_settings);
	test_run (test_frame_reserved);

}
