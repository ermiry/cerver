#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

// the first two bits of an integer say its size
#define HTTP3_VARINT_SIZE_SHIFT				6

// the settings of HTTP/2 that are not valid here (RFC 9114 section 7.2.4.1)
#define HTTP3_SETTING_RESERVED_FIRST		0x02
#define HTTP3_SETTING_RESERVED_LAST			0x05

// the settings that a frame can have: more than any client sends, and few enough to look for one that is repeated
#define HTTP3_SETTINGS_MAX					64

bool http3_header_read (
	Http3Header *header, const u8 *data, const size_t length, const unsigned int count, u64 *values, size_t *taken
) {

	bool whole = false;
	bool more = true;
	*taken = 0;

	while (more) {
		// where each integer ends, as far as it is known
		size_t needed = 0;
		unsigned int known = 0;
		while ((known < count) && (needed < header->length)) {
			needed += (size_t) 1 << (header->bytes[needed] >> HTTP3_VARINT_SIZE_SHIFT);
			known += 1;
		}

		whole = (known == count) && (header->length == needed);

		// the first byte of the next integer
		if (!whole && (header->length == needed)) needed += 1;

		const size_t missing = needed - header->length;
		const size_t left = length - *taken;
		const size_t copied = (missing < left) ? missing : left;
		if (copied) (void) memcpy (header->bytes + header->length, data + *taken, copied);

		header->length += copied;
		*taken += copied;
		more = !whole && copied;
	}

	if (whole) {
		QuicReader reader;
		quic_reader_init (&reader, header->bytes, header->length);
		for (unsigned int i = 0; i < count; i++) (void) quic_varint_read (&reader, &values[i]);

		header->length = 0;
	}

	return whole;

}

u8 http3_frame_header_write (QuicWriter *writer, const u64 type, const u64 length) {

	const size_t start = writer->length;

	const u8 retval = quic_varint_write (writer, type) || quic_varint_write (writer, length);
	if (retval) writer->length = start;

	return retval;

}

bool http3_frame_type_is_reserved (const u64 type) {

	return (type == 0x02) || (type == 0x06) || (type == 0x08) || (type == 0x09);

}

static bool http3_setting_is_repeated (const u64 *ids, const unsigned int count, const u64 id) {

	bool found = false;
	for (unsigned int i = 0; !found && (i < count); i++) found = (ids[i] == id);

	return found;

}

Http3Error http3_settings_read (Http3PeerSettings *settings, const u8 *payload, const size_t length) {

	Http3Error error = HTTP3_ERROR_NONE;

	u64 ids[HTTP3_SETTINGS_MAX];
	unsigned int count = 0;

	settings->max_field_section_size = QUIC_VARINT_MAX;

	QuicReader reader;
	quic_reader_init (&reader, payload, length);

	while ((error == HTTP3_ERROR_NONE) && (reader.position < length)) {
		u64 id = 0;
		u64 value = 0;

		if (quic_varint_read (&reader, &id) || quic_varint_read (&reader, &value)) error = HTTP3_ERROR_FRAME_ERROR;

		else if (count == HTTP3_SETTINGS_MAX) error = HTTP3_ERROR_EXCESSIVE_LOAD;

		else if (
			((id >= HTTP3_SETTING_RESERVED_FIRST) && (id <= HTTP3_SETTING_RESERVED_LAST))
			|| http3_setting_is_repeated (ids, count, id)
			|| ((id == HTTP3_SETTING_ID_ENABLE_CONNECT_PROTOCOL) && (value > 1))
		) error = HTTP3_ERROR_SETTINGS_ERROR;

		else {
			ids[count] = id;
			count += 1;

			if (id == HTTP3_SETTING_ID_MAX_FIELD_SECTION_SIZE) settings->max_field_section_size = value;
		}
	}

	return error;

}
