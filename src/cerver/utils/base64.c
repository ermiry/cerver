#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/processor.h"

// the kernels with the vectors of the processor are compiled for arm64 and x86_64 with Linux,
// CERVER_BASE64_SCALAR leaves only the scalar code
#if !defined (CERVER_BASE64_SCALAR) && defined (__aarch64__) && defined (__linux__)
#define BASE64_KERNELS_NEON
#include <arm_neon.h>
#elif !defined (CERVER_BASE64_SCALAR) && defined (__x86_64__) && defined (__linux__)
#define BASE64_KERNELS_AVX2
#include <immintrin.h>
#endif

// the base64 of cerver, written from RFC 4648: each group of 3 bytes is 4 characters of 6 bits

#define BASE64_GROUP_BYTES					3
#define BASE64_GROUP_CHARACTERS				4

// the characters of a last group that is not whole: one of them alone carries less than a byte
#define BASE64_TAIL_ONE_BYTE				2
#define BASE64_TAIL_TWO_BYTES				3

#define BASE64_PADDING						'='
#define BASE64_PADDING_MAX					2

#define BASE64_VALUES						256
#define BASE64_CHARACTER_MASK				0x3F
#define BASE64_BYTE_MASK					0xFF

// the value of a character out of the alphabet, and the bit that only it has
#define BASE64_INVALID						0xFF
#define BASE64_INVALID_BIT					0x80

// where the bits of each byte go in the characters of its group, and back
#define BASE64_FIRST_SHIFT					2
#define BASE64_FIRST_REST_MASK				0x03
#define BASE64_FIRST_REST_SHIFT				4
#define BASE64_SECOND_SHIFT					4
#define BASE64_SECOND_REST_MASK				0x0F
#define BASE64_SECOND_REST_SHIFT			2
#define BASE64_THIRD_SHIFT					6

typedef struct Base64Variant {

	// the character of each value
	const char *alphabet;
	// the value of each character, or BASE64_INVALID
	const u8 *values;
	// whether the last group is filled with BASE64_PADDING
	bool padding;

	// for the vectors of AVX2, BASE64_NIBBLE_VALUES bytes each one:
	// what is added to a value to get its character, by the class of the value
	const u8 *encode_offsets;
	// the classes where a low nibble is not of the alphabet
	const u8 *decode_low;
	// the bit of the class of a high nibble
	const u8 *decode_high;
	// what is added to a character to get its value, by its high nibble
	const u8 *decode_offsets;
	// the character whose value does not follow the one of its class, and what is added to it besides
	u8 special;
	u8 special_offset;

} Base64Variant;

// a kernel of encode returns the bytes that it encoded, a multiple of BASE64_GROUP_BYTES: for each group it wrote
// its BASE64_GROUP_CHARACTERS characters and nothing else
typedef size_t (*Base64EncodeKernel) (
	char *encoded, const u8 *input, const size_t length, const Base64Variant *variant
);

// a kernel of decode returns the characters that it decoded, a multiple of BASE64_GROUP_CHARACTERS: for each group
// it wrote its BASE64_GROUP_BYTES bytes and nothing else; it stops before the first vector that has a character
// out of the alphabet, that the scalar code finds and rejects
typedef size_t (*Base64DecodeKernel) (
	u8 *output, const u8 *encoded, const size_t length, const Base64Variant *variant
);

// the kernels of a choice: the scalar one has none, the scalar code does everything
typedef struct Base64Kernels {

	Base64EncodeKernel encode;
	Base64DecodeKernel decode;

} Base64Kernels;

#define BASE64_NIBBLE_VALUES				16

static const char base64_standard_alphabet[] = {
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
};

static const char base64_url_alphabet[] = {
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
};

static const u8 base64_standard_values[BASE64_VALUES] = {
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3E, 0xFF, 0xFF, 0xFF, 0x3F,
	0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E,
	0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
	0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32, 0x33, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

static const u8 base64_url_values[BASE64_VALUES] = {
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3E, 0xFF, 0xFF,
	0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E,
	0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F,
	0xFF, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
	0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32, 0x33, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

// the classes of a value, by where its character is: 13 the uppercase letters, 0 the lowercase ones, 1 to 10
// the digits, 11 and 12 the last two characters; each one with its character minus its value, as a byte
static const u8 base64_standard_encode_offsets[BASE64_NIBBLE_VALUES] = {
	0x47, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xED, 0xF0, 0x41, 0x00, 0x00
};

static const u8 base64_url_encode_offsets[BASE64_NIBBLE_VALUES] = {
	0x47, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xFC, 0xEF, 0x20, 0x41, 0x00, 0x00
};

// the classes of a character, by its high nibble: 0x01 the one of 2 (the signs), 0x02 the one of 3 (the digits),
// 0x04 the ones of 4 and 6 (the letters up to the o), 0x08 the ones of 5 and 7 (the letters from the p), and 0x10
// the others, that have no character of the alphabet; in base64url the 7 has its own, 0x20, because the 5 has the _
static const u8 base64_standard_decode_high[BASE64_NIBBLE_VALUES] = {
	0x10, 0x10, 0x01, 0x02, 0x04, 0x08, 0x04, 0x08, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10
};

static const u8 base64_url_decode_high[BASE64_NIBBLE_VALUES] = {
	0x10, 0x10, 0x01, 0x02, 0x04, 0x08, 0x04, 0x20, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10
};

// for each low nibble, the classes that do not have a character of the alphabet with it: a character is of the
// alphabet when its two nibbles share no bit
static const u8 base64_standard_decode_low[BASE64_NIBBLE_VALUES] = {
	0x15, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x13, 0x1A, 0x1B, 0x1B, 0x1B, 0x1A
};

static const u8 base64_url_decode_low[BASE64_NIBBLE_VALUES] = {
	0x15, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x13, 0x3B, 0x3B, 0x3A, 0x3B, 0x33
};

// the value of a character minus the character, as a byte, by its high nibble: the one of the first sign,
// of the digits, of the uppercase letters and of the lowercase ones
static const u8 base64_standard_decode_offsets[BASE64_NIBBLE_VALUES] = {
	0x00, 0x00, 0x13, 0x04, 0xBF, 0xBF, 0xB9, 0xB9, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

static const u8 base64_url_decode_offsets[BASE64_NIBBLE_VALUES] = {
	0x00, 0x00, 0x11, 0x04, 0xBF, 0xBF, 0xB9, 0xB9, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

// the / shares its high nibble with the +, whose offset leaves it 3 over its value;
// the _ shares it with the uppercase letters, whose offset leaves it 33 under
#define BASE64_STANDARD_SPECIAL				'/'
#define BASE64_STANDARD_SPECIAL_OFFSET		0xFD
#define BASE64_URL_SPECIAL					'_'
#define BASE64_URL_SPECIAL_OFFSET			0x21

static const Base64Variant base64_standard = {
	base64_standard_alphabet, base64_standard_values, true,
	base64_standard_encode_offsets, base64_standard_decode_low, base64_standard_decode_high,
	base64_standard_decode_offsets, BASE64_STANDARD_SPECIAL, BASE64_STANDARD_SPECIAL_OFFSET
};

static const Base64Variant base64_url = {
	base64_url_alphabet, base64_url_values, false,
	base64_url_encode_offsets, base64_url_decode_low, base64_url_decode_high,
	base64_url_decode_offsets, BASE64_URL_SPECIAL, BASE64_URL_SPECIAL_OFFSET
};

#pragma region avx2

#ifdef BASE64_KERNELS_AVX2

// the vectors of AVX2 follow the technique of Wojciech Mula and Daniel Lemire, "Faster Base64 Encoding and
// Decoding using AVX2 Instructions" (2018); the tables are made from each alphabet, and the value of a
// character is the offset of its high nibble with a correction for the only character that does not follow it

// an encode takes 12 bytes in each half of a vector, with a load of 16: the second one reads up to the byte 28
#define BASE64_AVX2_ENCODE_BYTES			24
#define BASE64_AVX2_ENCODE_HALF_BYTES		12
#define BASE64_AVX2_ENCODE_READ				28

// a decode takes 32 characters, and its 24 bytes are stored as 16 and 8
#define BASE64_AVX2_DECODE_CHARACTERS		32
#define BASE64_AVX2_DECODE_FIRST_STORE		16

#define BASE64_AVX2_UPPER_HALF				1

// the bits of the first and of the third value of each word of b1 b0 b2 b1, and the products that move them
// to their bytes; the ones of the second and of the fourth value
#define BASE64_AVX2_ENCODE_ODD_MASK			0x0fc0fc00
#define BASE64_AVX2_ENCODE_ODD_SHIFTS		0x04000040
#define BASE64_AVX2_ENCODE_EVEN_MASK		0x003f03f0
#define BASE64_AVX2_ENCODE_EVEN_SHIFTS		0x01000010

// the last value of the lowercase letters, the first one after the uppercase ones, and the class of these
#define BASE64_AVX2_LOWERCASE_LAST			51
#define BASE64_AVX2_UPPERCASE_END			26
#define BASE64_AVX2_UPPERCASE_CLASS			13

#define BASE64_AVX2_NIBBLE_MASK				0x0F
#define BASE64_AVX2_NIBBLE_BITS				4

// the products that join two values of 6 bits into 12, and two of 12 into 24
#define BASE64_AVX2_DECODE_PAIRS			0x01400140
#define BASE64_AVX2_DECODE_WORDS			0x00011000

// each 3 bytes b0 b1 b2 of a half go to a word as b1 b0 b2 b1
static const u8 base64_avx2_encode_spread[BASE64_NIBBLE_VALUES] = {
	1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10
};

// the 3 bytes of each word in their order, together at the start of a half; the others are cleared
static const u8 base64_avx2_decode_gather[BASE64_NIBBLE_VALUES] = {
	2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, 0x80, 0x80, 0x80, 0x80
};

// the 3 words of each half that have bytes, one half after the other
static const u32 base64_avx2_decode_halves[sizeof (__m256i) / sizeof (u32)] = {
	0, 1, 2, 4, 5, 6, 7, 7
};

// a table of 16 bytes in both halves of a vector
__attribute__ ((target ("avx2")))
static inline __m256i base64_avx2_table (const u8 *table) {

	return _mm256_broadcastsi128_si256 (_mm_loadu_si128 ((const __m128i *) table));

}

// the 32 values of 6 bits of 24 bytes, each one in its byte
__attribute__ ((target ("avx2")))
static inline __m256i base64_avx2_encode_values (const u8 *input) {

	const __m256i bytes = _mm256_shuffle_epi8 (
		_mm256_inserti128_si256 (
			_mm256_castsi128_si256 (_mm_loadu_si128 ((const __m128i *) input)),
			_mm_loadu_si128 ((const __m128i *) (input + BASE64_AVX2_ENCODE_HALF_BYTES)),
			BASE64_AVX2_UPPER_HALF
		),
		base64_avx2_table (base64_avx2_encode_spread)
	);

	return _mm256_or_si256 (
		_mm256_mulhi_epu16 (
			_mm256_and_si256 (bytes, _mm256_set1_epi32 (BASE64_AVX2_ENCODE_ODD_MASK)),
			_mm256_set1_epi32 (BASE64_AVX2_ENCODE_ODD_SHIFTS)
		),
		_mm256_mullo_epi16 (
			_mm256_and_si256 (bytes, _mm256_set1_epi32 (BASE64_AVX2_ENCODE_EVEN_MASK)),
			_mm256_set1_epi32 (BASE64_AVX2_ENCODE_EVEN_SHIFTS)
		)
	);

}

// the character of each value: the value plus the offset of its class
__attribute__ ((target ("avx2")))
static inline __m256i base64_avx2_encode_characters (const __m256i values, const __m256i offsets) {

	// 0 up to the last lowercase letter, 1 to 12 after it
	__m256i classes = _mm256_subs_epu8 (values, _mm256_set1_epi8 (BASE64_AVX2_LOWERCASE_LAST));

	classes = _mm256_or_si256 (classes, _mm256_and_si256 (
		_mm256_cmpgt_epi8 (_mm256_set1_epi8 (BASE64_AVX2_UPPERCASE_END), values),
		_mm256_set1_epi8 (BASE64_AVX2_UPPERCASE_CLASS)
	));

	return _mm256_add_epi8 (values, _mm256_shuffle_epi8 (offsets, classes));

}

__attribute__ ((target ("avx2")))
static size_t base64_encode_avx2 (
	char *encoded, const u8 *input, const size_t length, const Base64Variant *variant
) {

	const __m256i offsets = base64_avx2_table (variant->encode_offsets);

	size_t done = 0;

	while ((length - done) >= BASE64_AVX2_ENCODE_READ) {
		_mm256_storeu_si256 (
			(__m256i *) (encoded + ((done / BASE64_GROUP_BYTES) * BASE64_GROUP_CHARACTERS)),
			base64_avx2_encode_characters (base64_avx2_encode_values (input + done), offsets)
		);

		done += BASE64_AVX2_ENCODE_BYTES;
	}

	return done;

}

// the 24 bytes of 32 values of 6 bits, at the start of the vector
__attribute__ ((target ("avx2")))
static inline __m256i base64_avx2_decode_pack (const __m256i values) {

	const __m256i words = _mm256_madd_epi16 (
		_mm256_maddubs_epi16 (values, _mm256_set1_epi32 (BASE64_AVX2_DECODE_PAIRS)),
		_mm256_set1_epi32 (BASE64_AVX2_DECODE_WORDS)
	);

	return _mm256_permutevar8x32_epi32 (
		_mm256_shuffle_epi8 (words, base64_avx2_table (base64_avx2_decode_gather)),
		_mm256_loadu_si256 ((const __m256i *) base64_avx2_decode_halves)
	);

}

__attribute__ ((target ("avx2")))
static size_t base64_decode_avx2 (
	u8 *output, const u8 *encoded, const size_t length, const Base64Variant *variant
) {

	const __m256i low_classes = base64_avx2_table (variant->decode_low);
	const __m256i high_classes = base64_avx2_table (variant->decode_high);
	const __m256i offsets = base64_avx2_table (variant->decode_offsets);
	const __m256i nibble_mask = _mm256_set1_epi8 (BASE64_AVX2_NIBBLE_MASK);
	const __m256i special = _mm256_set1_epi8 ((char) variant->special);
	const __m256i special_offset = _mm256_set1_epi8 ((char) variant->special_offset);

	size_t done = 0;
	bool valid = true;

	while (valid && ((length - done) >= BASE64_AVX2_DECODE_CHARACTERS)) {
		const __m256i characters = _mm256_loadu_si256 ((const __m256i *) (encoded + done));

		const __m256i low_nibbles = _mm256_and_si256 (characters, nibble_mask);
		const __m256i high_nibbles = _mm256_and_si256 (
			_mm256_srli_epi32 (characters, BASE64_AVX2_NIBBLE_BITS), nibble_mask
		);

		valid = _mm256_testz_si256 (
			_mm256_shuffle_epi8 (low_classes, low_nibbles), _mm256_shuffle_epi8 (high_classes, high_nibbles)
		) != 0;

		if (valid) {
			const __m256i values = _mm256_add_epi8 (
				_mm256_add_epi8 (characters, _mm256_shuffle_epi8 (offsets, high_nibbles)),
				_mm256_and_si256 (_mm256_cmpeq_epi8 (characters, special), special_offset)
			);

			const __m256i bytes = base64_avx2_decode_pack (values);

			u8 *target = output + ((done / BASE64_GROUP_CHARACTERS) * BASE64_GROUP_BYTES);
			_mm_storeu_si128 ((__m128i *) target, _mm256_castsi256_si128 (bytes));
			_mm_storel_epi64 (
				(__m128i *) (target + BASE64_AVX2_DECODE_FIRST_STORE),
				_mm256_extracti128_si256 (bytes, BASE64_AVX2_UPPER_HALF)
			);

			done += BASE64_AVX2_DECODE_CHARACTERS;
		}
	}

	return done;

}

static const Base64Kernels base64_kernels_vectors = { base64_encode_avx2, base64_decode_avx2 };

#endif

#pragma endregion

#pragma region neon

#ifdef BASE64_KERNELS_NEON

// arm64 has tables of 64 entries and loads and stores that split and join the bytes of each group, so NEON is
// the scalar code with 16 groups at a time and with its same tables

#define BASE64_NEON_VECTOR_BYTES			16
#define BASE64_NEON_TABLE_VECTORS			4
#define BASE64_NEON_TABLE_SIZE				64

#define BASE64_NEON_ENCODE_BYTES			48
#define BASE64_NEON_DECODE_CHARACTERS		64

// a table of 64 entries
static inline uint8x16x4_t base64_neon_table (const u8 *table) {

	uint8x16x4_t vectors;

	for (unsigned int i = 0; i < BASE64_NEON_TABLE_VECTORS; i++) {
		vectors.val[i] = vld1q_u8 (table + (i * BASE64_NEON_VECTOR_BYTES));
	}

	return vectors;

}

static size_t base64_encode_neon (
	char *encoded, const u8 *input, const size_t length, const Base64Variant *variant
) {

	const uint8x16x4_t alphabet = base64_neon_table ((const u8 *) variant->alphabet);

	size_t done = 0;

	while ((length - done) >= BASE64_NEON_ENCODE_BYTES) {
		const uint8x16x3_t bytes = vld3q_u8 (input + done);

		uint8x16x4_t characters;

		characters.val[0] = vqtbl4q_u8 (alphabet, vshrq_n_u8 (bytes.val[0], BASE64_FIRST_SHIFT));

		characters.val[1] = vqtbl4q_u8 (alphabet, vorrq_u8 (
			vshlq_n_u8 (vandq_u8 (bytes.val[0], vdupq_n_u8 (BASE64_FIRST_REST_MASK)), BASE64_FIRST_REST_SHIFT),
			vshrq_n_u8 (bytes.val[1], BASE64_SECOND_SHIFT)
		));

		characters.val[2] = vqtbl4q_u8 (alphabet, vorrq_u8 (
			vshlq_n_u8 (vandq_u8 (bytes.val[1], vdupq_n_u8 (BASE64_SECOND_REST_MASK)), BASE64_SECOND_REST_SHIFT),
			vshrq_n_u8 (bytes.val[2], BASE64_THIRD_SHIFT)
		));

		characters.val[3] = vqtbl4q_u8 (alphabet, vandq_u8 (bytes.val[2], vdupq_n_u8 (BASE64_CHARACTER_MASK)));

		vst4q_u8 ((u8 *) encoded + ((done / BASE64_GROUP_BYTES) * BASE64_GROUP_CHARACTERS), characters);

		done += BASE64_NEON_ENCODE_BYTES;
	}

	return done;

}

// the value of each character: an index that is not of a table leaves what there was, BASE64_INVALID;
// a character under 64 is of the first one, one under 128 of the second one, and the others of none
static inline uint8x16_t base64_neon_values (
	const uint8x16_t characters, const uint8x16x4_t first, const uint8x16x4_t second
) {

	return vqtbx4q_u8 (
		vqtbx4q_u8 (vdupq_n_u8 (BASE64_INVALID), first, characters),
		second, vsubq_u8 (characters, vdupq_n_u8 (BASE64_NEON_TABLE_SIZE))
	);

}

static size_t base64_decode_neon (
	u8 *output, const u8 *encoded, const size_t length, const Base64Variant *variant
) {

	const uint8x16x4_t first = base64_neon_table (variant->values);
	const uint8x16x4_t second = base64_neon_table (variant->values + BASE64_NEON_TABLE_SIZE);

	size_t done = 0;
	bool valid = true;

	while (valid && ((length - done) >= BASE64_NEON_DECODE_CHARACTERS)) {
		const uint8x16x4_t characters = vld4q_u8 (encoded + done);

		uint8x16_t values[BASE64_GROUP_CHARACTERS];
		uint8x16_t any = vdupq_n_u8 (0);
		for (unsigned int i = 0; i < BASE64_GROUP_CHARACTERS; i++) {
			values[i] = base64_neon_values (characters.val[i], first, second);
			any = vorrq_u8 (any, values[i]);
		}

		valid = !(vmaxvq_u8 (any) & BASE64_INVALID_BIT);

		if (valid) {
			uint8x16x3_t bytes;

			bytes.val[0] = vorrq_u8 (
				vshlq_n_u8 (values[0], BASE64_FIRST_SHIFT), vshrq_n_u8 (values[1], BASE64_FIRST_REST_SHIFT)
			);

			bytes.val[1] = vorrq_u8 (
				vshlq_n_u8 (values[1], BASE64_SECOND_SHIFT), vshrq_n_u8 (values[2], BASE64_SECOND_REST_SHIFT)
			);

			bytes.val[2] = vorrq_u8 (vshlq_n_u8 (values[2], BASE64_THIRD_SHIFT), values[3]);

			vst3q_u8 (output + ((done / BASE64_GROUP_CHARACTERS) * BASE64_GROUP_BYTES), bytes);

			done += BASE64_NEON_DECODE_CHARACTERS;
		}
	}

	return done;

}

static const Base64Kernels base64_kernels_vectors = { base64_encode_neon, base64_decode_neon };

#endif

#pragma endregion

#pragma region kernels

static const Base64Kernels base64_kernels_scalar = { NULL, NULL };

// the kernels that encode and decode, chosen the first time that they are used
static const Base64Kernels *base64_kernels = NULL;

// the kernels with the vectors of the processor, NULL when it does not have them
static const Base64Kernels *base64_kernels_vectors_get (void) {

	const Base64Kernels *kernels = NULL;

	#if defined (BASE64_KERNELS_AVX2)
	if (processor_features () & PROCESSOR_FEATURE_AVX2) kernels = &base64_kernels_vectors;
	#elif defined (BASE64_KERNELS_NEON)
	if (processor_features () & PROCESSOR_FEATURE_NEON) kernels = &base64_kernels_vectors;
	#endif

	return kernels;

}

static const Base64Kernels *base64_kernels_select (const CerverBase64Kernel kernel) {

	const Base64Kernels *selected = NULL;

	if (kernel != CERVER_BASE64_KERNEL_SCALAR) selected = base64_kernels_vectors_get ();

	if (!selected && (kernel != CERVER_BASE64_KERNEL_VECTORS)) selected = &base64_kernels_scalar;

	return selected;

}

// two threads that find no kernels choose the same ones; the choice is only stored where there was none,
// so it never replaces the kernels that a test set at the same time
static const Base64Kernels *base64_kernels_get (void) {

	const Base64Kernels *current = __atomic_load_n (&base64_kernels, __ATOMIC_RELAXED);
	if (!current) {
		const Base64Kernels *selected = base64_kernels_select (CERVER_BASE64_KERNEL_AUTOMATIC);
		const bool stored = __atomic_compare_exchange_n (
			&base64_kernels, &current, selected, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED
		);

		// when another thread stored them first, current already is those
		if (stored) current = selected;
	}

	return current;

}

bool cerver_base64_kernel_set (const CerverBase64Kernel kernel) {

	const Base64Kernels *selected = base64_kernels_select (kernel);

	if (selected) __atomic_store_n (&base64_kernels, selected, __ATOMIC_RELAXED);

	return selected != NULL;

}

CerverBase64Kernel cerver_base64_kernel_get (void) {

	return (base64_kernels_get () == &base64_kernels_scalar) ?
		CERVER_BASE64_KERNEL_SCALAR : CERVER_BASE64_KERNEL_VECTORS;

}

#pragma endregion

#pragma region encode

// the 4 characters of 3 bytes
static inline void base64_encode_group (char *encoded, const u8 *input, const char *alphabet) {

	encoded[0] = alphabet[input[0] >> BASE64_FIRST_SHIFT];
	encoded[1] = alphabet[
		((input[0] & BASE64_FIRST_REST_MASK) << BASE64_FIRST_REST_SHIFT) | (input[1] >> BASE64_SECOND_SHIFT)
	];
	encoded[2] = alphabet[
		((input[1] & BASE64_SECOND_REST_MASK) << BASE64_SECOND_REST_SHIFT) | (input[2] >> BASE64_THIRD_SHIFT)
	];
	encoded[3] = alphabet[input[2] & BASE64_CHARACTER_MASK];

}

// the last 1 or 2 bytes: their bits are completed with zeros, and their group with the padding of the variant;
// returns the characters that it wrote
static size_t base64_encode_tail (
	char *encoded, const u8 *input, const size_t left, const Base64Variant *variant
) {

	const u8 bytes[BASE64_GROUP_BYTES] = {
		input[0], (u8) ((left > 1) ? input[1] : 0), 0
	};

	char group[BASE64_GROUP_CHARACTERS];
	base64_encode_group (group, bytes, variant->alphabet);

	// a byte takes 2 characters, 2 bytes take 3
	size_t length = left + 1;
	for (size_t i = 0; i < length; i++) encoded[i] = group[i];

	if (variant->padding) {
		while (length < BASE64_GROUP_CHARACTERS) encoded[length++] = BASE64_PADDING;
	}

	return length;

}

static size_t base64_encode_variant (
	char *encoded, const void *input, const size_t input_length, const Base64Variant *variant
) {

	if (!encoded) return 0;

	size_t length = 0;

	if (input) {
		const u8 *bytes = (const u8 *) input;
		size_t left = input_length;

		// the vectors take the groups that they can, the scalar code goes on from there
		const Base64Kernels *kernels = base64_kernels_get ();
		if (kernels->encode) {
			const size_t done = kernels->encode (encoded, bytes, input_length, variant);
			bytes += done;
			left -= done;
			length = (done / BASE64_GROUP_BYTES) * BASE64_GROUP_CHARACTERS;
		}

		for (; left >= BASE64_GROUP_BYTES; left -= BASE64_GROUP_BYTES) {
			base64_encode_group (encoded + length, bytes, variant->alphabet);
			bytes += BASE64_GROUP_BYTES;
			length += BASE64_GROUP_CHARACTERS;
		}

		if (left) length += base64_encode_tail (encoded + length, bytes, left, variant);
	}

	encoded[length] = '\0';

	return length;

}

size_t cerver_base64_encode (
	char *encoded, const void *input, size_t input_length
) {

	return base64_encode_variant (encoded, input, input_length, &base64_standard);

}

size_t cerver_base64url_encode (
	char *encoded, const void *input, size_t input_length
) {

	return base64_encode_variant (encoded, input, input_length, &base64_url);

}

#pragma endregion

#pragma region decode

// the 3 bytes of 4 characters; false for a character out of the alphabet
static inline bool base64_decode_group (u8 *output, const u8 *encoded, const u8 *values) {

	const u8 first = values[encoded[0]];
	const u8 second = values[encoded[1]];
	const u8 third = values[encoded[2]];
	const u8 fourth = values[encoded[3]];

	output[0] = (u8) ((first << BASE64_FIRST_SHIFT) | (second >> BASE64_FIRST_REST_SHIFT));
	output[1] = (u8) (((second & BASE64_SECOND_REST_MASK) << BASE64_SECOND_SHIFT) | (third >> BASE64_SECOND_REST_SHIFT));
	output[2] = (u8) (((third & BASE64_FIRST_REST_MASK) << BASE64_THIRD_SHIFT) | fourth);

	return !((first | second | third | fourth) & BASE64_INVALID_BIT);

}

// a last group of 2 characters is a byte: the 4 bits that the second one has left must be zero,
// otherwise two strings would decode into the same bytes
static bool base64_decode_tail_one (u8 *output, const u8 *encoded, const u8 *values) {

	const u8 first = values[encoded[0]];
	const u8 second = values[encoded[1]];

	const bool valid = !((first | second) & BASE64_INVALID_BIT) && !(second & BASE64_SECOND_REST_MASK);
	if (valid) output[0] = (u8) ((first << BASE64_FIRST_SHIFT) | (second >> BASE64_FIRST_REST_SHIFT));

	return valid;

}

// a last group of 3 characters is 2 bytes: the 2 bits that the third one has left must be zero
static bool base64_decode_tail_two (u8 *output, const u8 *encoded, const u8 *values) {

	const u8 first = values[encoded[0]];
	const u8 second = values[encoded[1]];
	const u8 third = values[encoded[2]];

	const bool valid = !((first | second | third) & BASE64_INVALID_BIT) && !(third & BASE64_FIRST_REST_MASK);
	if (valid) {
		output[0] = (u8) ((first << BASE64_FIRST_SHIFT) | (second >> BASE64_FIRST_REST_SHIFT));
		output[1] = (u8) (
			((second & BASE64_SECOND_REST_MASK) << BASE64_SECOND_SHIFT) | (third >> BASE64_SECOND_REST_SHIFT)
		);
	}

	return valid;

}

// the characters of a string without its padding; false for a single character in the last group
// returns the bytes in decoded
static bool base64_decode_characters (
	u8 *output, size_t *decoded, const u8 *encoded, const size_t length, const Base64Variant *variant
) {

	const u8 *values = variant->values;

	bool valid = true;
	size_t written = 0;

	const size_t groups = length / BASE64_GROUP_CHARACTERS;
	const size_t tail = length % BASE64_GROUP_CHARACTERS;

	// the vectors take the groups that they can: the scalar code goes on from there,
	// and it is the one that finds a character out of the alphabet
	size_t first = 0;
	const Base64Kernels *kernels = base64_kernels_get ();
	if (kernels->decode) {
		first = kernels->decode (output, encoded, length, variant) / BASE64_GROUP_CHARACTERS;
		written = first * BASE64_GROUP_BYTES;
	}

	for (size_t i = first; (i < groups) && valid; i++) {
		valid = base64_decode_group (output + written, encoded + (i * BASE64_GROUP_CHARACTERS), values);
		written += BASE64_GROUP_BYTES;
	}

	if (valid && tail) {
		const u8 *last = encoded + (groups * BASE64_GROUP_CHARACTERS);

		if (tail == BASE64_TAIL_ONE_BYTE) valid = base64_decode_tail_one (output + written, last, values);
		else if (tail == BASE64_TAIL_TWO_BYTES) valid = base64_decode_tail_two (output + written, last, values);
		else valid = false;

		written += tail - 1;
	}

	*decoded = written;

	return valid;

}

// the characters of padding at the end of a string whose length is a multiple of a group, up to 2
static size_t base64_decode_padding (const char *encoded, const size_t length) {

	size_t padding = 0;

	while (
		(padding < BASE64_PADDING_MAX) && (padding < length)
		&& (encoded[length - padding - 1] == BASE64_PADDING)
	) {
		padding += 1;
	}

	return padding;

}

unsigned int cerver_base64_decode (
	unsigned char *output, size_t *output_length,
	const char *encoded, size_t encoded_length
) {

	if (!output || !output_length || (!encoded && encoded_length)) {
		if (output_length) *output_length = 0;
		return 1;
	}

	bool valid = !(encoded_length % BASE64_GROUP_CHARACTERS);
	size_t decoded = 0;

	if (valid && encoded_length) {
		// any other padding is a character out of the alphabet
		const size_t padding = base64_decode_padding (encoded, encoded_length);
		valid = base64_decode_characters (
			output, &decoded, (const u8 *) encoded, encoded_length - padding, &base64_standard
		);
	}

	*output_length = valid ? decoded : 0;

	return valid ? 0 : 1;

}

unsigned int cerver_base64url_decode (
	unsigned char *output, size_t *output_length,
	const char *encoded, size_t encoded_length
) {

	if (!output || !output_length || (!encoded && encoded_length)) {
		if (output_length) *output_length = 0;
		return 1;
	}

	size_t decoded = 0;

	const bool valid = !encoded_length || base64_decode_characters (
		output, &decoded, (const u8 *) encoded, encoded_length, &base64_url
	);

	*output_length = valid ? decoded : 0;

	return valid ? 0 : 1;

}

#pragma endregion
