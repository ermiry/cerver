#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/compression/gzip.h"

#define CHECKSUM_NIBBLE_BITS			4
#define CHECKSUM_NIBBLE_MASK			0x0F
#define CHECKSUM_NIBBLES				(1 << CHECKSUM_NIBBLE_BITS)
#define CHECKSUM_INVERT					0xFFFFFFFF

// the CRC-32 of each half of a byte, with the polynomial 0xEDB88320: the bits go from the lowest one
static const u32 checksum_table[CHECKSUM_NIBBLES] = {
	0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC,
	0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
	0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
	0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C
};

u32 cerver_crc32 (const u32 crc, const void *data, const size_t length) {

	u32 value = crc;

	if (data) {
		const u8 *bytes = (const u8 *) data;

		// the value is kept inverted between the bytes
		value ^= CHECKSUM_INVERT;

		for (size_t index = 0; index < length; index++) {
			value ^= bytes[index];
			value = checksum_table[value & CHECKSUM_NIBBLE_MASK] ^ (value >> CHECKSUM_NIBBLE_BITS);
			value = checksum_table[value & CHECKSUM_NIBBLE_MASK] ^ (value >> CHECKSUM_NIBBLE_BITS);
		}

		value ^= CHECKSUM_INVERT;
	}

	return value;

}
