/**
 * @file quic/internal.h
 * @internal
 * @brief The packets, the frames and the handshake of QUIC version 1 (RFC 9000 and RFC 9001), in memory.
 *
 * Nothing here reads or writes a socket. Every byte that is read comes from a peer that can be hostile: each length is
 * checked before it is used.
 */

#ifndef _CERVER_QUIC_INTERNAL_H_
#define _CERVER_QUIC_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"
#include "cerver/network/datagram.h"

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

/** @internal @brief The version of QUIC that cerver speaks (RFC 9000 section 15). */
#define QUIC_VERSION_1							0x00000001
/** @internal @brief The version of a packet of version negotiation. */
#define QUIC_VERSION_NEGOTIATION				0x00000000

/** @internal @brief The largest integer of variable length: 2^62 - 1 (RFC 9000 section 16). */
#define QUIC_VARINT_MAX							((((u64) 1) << 62) - 1)
/** @internal @brief The most bytes of an integer of variable length. */
#define QUIC_VARINT_SIZE_MAX					8

/** @internal @brief The most bytes of a connection id (RFC 9000 section 17.2). */
#define QUIC_CONNECTION_ID_SIZE					20
/** @internal @brief The fewest bytes of the first id that a client chooses for its server (RFC 9000 section 7.2). */
#define QUIC_ORIGINAL_ID_SIZE_MIN				8
/** @internal @brief The bytes of a stateless reset token. */
#define QUIC_RESET_TOKEN_SIZE					16
/** @internal @brief The bytes of the data of a path challenge and of its response. */
#define QUIC_PATH_DATA_SIZE						8

/** @internal @brief The fewest bytes of a datagram with an Initial packet (RFC 9000 section 14.1). */
#define QUIC_DATAGRAM_SIZE_MIN					1200

/** @internal @brief The bytes of the tag that ends every protected packet. */
#define QUIC_TAG_SIZE							16
/** @internal @brief The bytes of the nonce of every cipher. */
#define QUIC_NONCE_SIZE							12
/** @internal @brief The counts of ECN: ECT(0), ECT(1) and CE. */
#define QUIC_ECN_COUNTS							3
/** @internal @brief The bits of IP of a datagram with ECT(0). */
#define QUIC_ECN_MARK							0x02
/** @internal @brief The bytes of a packet that its header protection takes. */
#define QUIC_SAMPLE_SIZE						16
/** @internal @brief The bytes of the mask of a header. */
#define QUIC_MASK_SIZE							5
/** @internal @brief The most bytes of a packet number; the sample starts after them. */
#define QUIC_NUMBER_SIZE_MAX					4
/** @internal @brief The most bytes of a secret, the ones of SHA-384. */
#define QUIC_SECRET_SIZE_MAX					48
/** @internal @brief The most bytes of a key. */
#define QUIC_KEY_SIZE_MAX						32

/** @internal @brief The most bytes of the handshake that a connection holds before they are used: 2^16. */
#define QUIC_CRYPTO_MAX_SIZE					65536

/** @internal @brief The ones of the first level, that come from an address that nobody proved: a hello has less. */
#define QUIC_CRYPTO_INITIAL_MAX_SIZE			16384
/**
 * @internal
 * @brief The most pieces of the handshake that wait for the ones before them: 2^7.
 *
 * The 4096 bytes that RFC 9000 section 7.5 asks for always fit in pieces of 32 bytes or more; in smaller ones with gaps
 * between all of them the connection can end before.
 */
#define QUIC_CRYPTO_PIECES_MAX					128

/** @internal @brief The ranges of packet numbers that are remembered, for the acknowledgements. */
#define QUIC_RANGES_MAX							32

/** @internal @brief The most bytes of the transport parameters that this side writes. */
#define QUIC_PARAMETERS_SIZE_MAX				512

#ifdef __cplusplus
extern "C" {
#endif

#pragma region errors

/**
 * @internal
 * @brief The X-macro table of the errors of the transport (RFC 9000 section 20.1).
 */
#define QUIC_ERROR_MAP(XX)						\
	XX(0x00,	NONE)							\
	XX(0x01,	INTERNAL)						\
	XX(0x02,	CONNECTION_REFUSED)				\
	XX(0x03,	FLOW_CONTROL)					\
	XX(0x04,	STREAM_LIMIT)					\
	XX(0x05,	STREAM_STATE)					\
	XX(0x06,	FINAL_SIZE)						\
	XX(0x07,	FRAME_ENCODING)					\
	XX(0x08,	TRANSPORT_PARAMETER)			\
	XX(0x09,	CONNECTION_ID_LIMIT)			\
	XX(0x0a,	PROTOCOL_VIOLATION)				\
	XX(0x0b,	INVALID_TOKEN)					\
	XX(0x0c,	APPLICATION)					\
	XX(0x0d,	CRYPTO_BUFFER_EXCEEDED)			\
	XX(0x0e,	KEY_UPDATE)						\
	XX(0x0f,	AEAD_LIMIT_REACHED)				\
	XX(0x10,	NO_VIABLE_PATH)					\
	XX(0x11,	VERSION_NEGOTIATION)

/** @internal @brief An error of the transport, one `QUIC_ERROR_<name>` for each row of #QUIC_ERROR_MAP. */
typedef enum QuicError {

	#define XX(num, name) QUIC_ERROR_##name = num,
	QUIC_ERROR_MAP (XX)
	#undef XX

} QuicError;

/** @internal @brief An alert of TLS is this error plus its number (RFC 9001 section 4.8). */
#define QUIC_ERROR_CRYPTO						0x0100

#pragma endregion

#pragma region bytes

/**
 * @internal
 * @brief Some bytes that are read in order; they are never copied.
 */
typedef struct QuicReader {

	/** @internal @brief The bytes. */
	const u8 *data;
	/** @internal @brief How many. */
	size_t length;
	/** @internal @brief The ones that were read, never more than #length. */
	size_t position;

} QuicReader;

/**
 * @internal
 * @brief A buffer that is written in order.
 */
typedef struct QuicWriter {

	/** @internal @brief The buffer. */
	u8 *data;
	/** @internal @brief Its size. */
	size_t size;
	/** @internal @brief The bytes that were written, never more than #size. */
	size_t length;

} QuicWriter;

/** @internal @brief Starts to read some bytes. */
CERVER_PRIVATE void quic_reader_init (QuicReader *reader, const u8 *data, const size_t length);

/** @internal @brief The bytes that are left to read. */
CERVER_PRIVATE size_t quic_reader_left (const QuicReader *reader);

/**
 * @internal
 * @brief Takes some bytes.
 *
 * @return 0 on success, 1 when there are fewer: the reader does not move
 */
CERVER_PRIVATE u8 quic_reader_take (QuicReader *reader, const u64 count, const u8 **bytes);

/** @internal @brief Reads a byte. @return 0 on success, 1 without bytes */
CERVER_PRIVATE u8 quic_reader_byte (QuicReader *reader, u8 *value);

/** @internal @brief Starts to write a buffer. */
CERVER_PRIVATE void quic_writer_init (QuicWriter *writer, u8 *data, const size_t size);

/** @internal @brief The bytes that can still be written. */
CERVER_PRIVATE size_t quic_writer_left (const QuicWriter *writer);

/** @internal @brief Writes some bytes. @return 0 on success, 1 without room: nothing is written */
CERVER_PRIVATE u8 quic_writer_put (QuicWriter *writer, const void *bytes, const size_t count);

/** @internal @brief Writes a byte. @return 0 on success, 1 without room */
CERVER_PRIVATE u8 quic_writer_byte (QuicWriter *writer, const u8 value);

/**
 * @internal
 * @brief Reads an integer of variable length (RFC 9000 section 16).
 *
 * @return 0 on success, 1 when the bytes end before the integer: the reader does not move
 */
CERVER_PRIVATE u8 quic_varint_read (QuicReader *reader, u64 *value);

/** @internal @brief The fewest bytes of an integer: 1, 2, 4 or 8, and 0 when it is larger than #QUIC_VARINT_MAX. */
CERVER_PRIVATE size_t quic_varint_size (const u64 value);

/**
 * @internal
 * @brief Writes an integer with its fewest bytes.
 *
 * @return 0 on success, 1 without room or when it is too large: nothing is written
 */
CERVER_PRIVATE u8 quic_varint_write (QuicWriter *writer, const u64 value);

/**
 * @internal
 * @brief Writes an integer with a size, for one whose value is only known later.
 *
 * @param[in] size 1, 2, 4 or 8, not less than what the integer needs
 * @return 0 on success, 1 when it does not fit: nothing is written
 */
CERVER_PRIVATE u8 quic_varint_write_sized (QuicWriter *writer, const u64 value, const size_t size);

#pragma endregion

#pragma region packets

/**
 * @internal
 * @brief The id of a connection.
 */
typedef struct QuicConnectionId {

	/** @internal @brief The bytes of the id, 0 for an empty one. */
	u8 length;
	/** @internal @brief The id. */
	u8 bytes[QUIC_CONNECTION_ID_SIZE];

} QuicConnectionId;

/**
 * @internal
 * @brief Sets an id.
 *
 * @return 0 on success, 1 when it is longer than #QUIC_CONNECTION_ID_SIZE
 */
CERVER_PRIVATE u8 quic_connection_id_set (QuicConnectionId *id, const u8 *bytes, const size_t length);

/** @internal @brief Whether two ids are the same. */
CERVER_PRIVATE bool quic_connection_id_equal (const QuicConnectionId *first, const QuicConnectionId *second);

/** @internal @brief The type of a packet. */
typedef enum QuicPacketType {

	/** @internal @brief The first flights, with keys that anyone who sees the first packet can make. */
	QUIC_PACKET_TYPE_INITIAL		= 0,
	/** @internal @brief 0-RTT: cerver knows it, and drops it. */
	QUIC_PACKET_TYPE_EARLY			= 1,
	/** @internal @brief The rest of the handshake. */
	QUIC_PACKET_TYPE_HANDSHAKE		= 2,
	/** @internal @brief A server asks for its token. */
	QUIC_PACKET_TYPE_RETRY			= 3,
	/** @internal @brief 1-RTT, the only one with a short header. */
	QUIC_PACKET_TYPE_SHORT			= 4,
	/** @internal @brief The versions of a server. */
	QUIC_PACKET_TYPE_NEGOTIATION	= 5,
	/** @internal @brief A long header of another version: only its ids are known. */
	QUIC_PACKET_TYPE_UNKNOWN		= 6

} QuicPacketType;

/**
 * @internal
 * @brief A packet in its datagram, before its protection is removed: its views point to the datagram.
 */
typedef struct QuicPacket {

	/** @internal @brief The type. */
	QuicPacketType type;
	/** @internal @brief The version, 0 in a short header. */
	u32 version;
	/** @internal @brief The id of the receiver. */
	QuicConnectionId destination;
	/** @internal @brief The id of the sender, empty in a short header. */
	QuicConnectionId source;
	/** @internal @brief The token of an Initial or of a Retry; the versions of a version negotiation. */
	const u8 *token;
	/** @internal @brief The bytes of #token. */
	size_t token_length;
	/** @internal @brief Where the packet starts in the datagram. */
	size_t offset;
	/** @internal @brief Where its protected number starts, from the start of the packet. */
	size_t number_offset;
	/** @internal @brief The bytes of the whole packet. */
	size_t length;

} QuicPacket;

/**
 * @internal
 * @brief Reads the header of the packet that starts at an offset of a datagram.
 *
 * @param[out] packet the packet
 * @param[in] datagram the datagram
 * @param[in] length its bytes
 * @param[in] offset where the packet starts
 * @param[in] own_id_length the bytes of the ids of this side: a short header does not have them
 * @return 0 on success, 1 when the bytes are not a packet: it is dropped with what follows it, and never answered
 */
CERVER_PRIVATE u8 quic_packet_parse (
	QuicPacket *packet, const u8 *datagram, const size_t length,
	const size_t offset, const size_t own_id_length
);

/** @internal @brief The bytes of the header of a packet, with its number. */
CERVER_PRIVATE size_t quic_packet_header_size (const QuicPacket *packet, const size_t number_length);

/**
 * @internal
 * @brief Writes the header of a packet, not protected.
 *
 * @param[in] packet its type, its ids and its token
 * @param[in] key_phase the phase of a short header
 * @param[in] number the number of the packet
 * @param[in] number_length the bytes of the number, from 1 to 4
 * @param[in] payload_length the bytes that follow the number, without the tag
 * @return 0 on success, 1 without room or for a packet that has no number
 */
CERVER_PRIVATE u8 quic_packet_header_write (
	QuicWriter *writer, const QuicPacket *packet, const bool key_phase,
	const u64 number, const size_t number_length, const size_t payload_length
);

/**
 * @internal
 * @brief The bytes that a number needs so its receiver finds it (RFC 9000 appendix A.2).
 *
 * @param[in] unacknowledged the numbers after the largest one that was acknowledged, the one of the packet included
 */
CERVER_PRIVATE size_t quic_number_size (const u64 unacknowledged);

/**
 * @internal
 * @brief The whole number of a packet (RFC 9000 appendix A.3).
 *
 * @param[in] expected the number after the largest one that was opened, 0 when none was
 * @param[in] truncated the number of the packet
 * @param[in] number_length its bytes
 */
CERVER_PRIVATE u64 quic_number_decode (const u64 expected, const u64 truncated, const size_t number_length);

#pragma endregion

#pragma region protection

/** @internal @brief The cipher of some keys. */
typedef enum QuicCipher {

	/** @internal @brief AEAD_AES_128_GCM with SHA-256. */
	QUIC_CIPHER_AES_128_GCM			= 0,
	/** @internal @brief AEAD_AES_256_GCM with SHA-384. */
	QUIC_CIPHER_AES_256_GCM			= 1,
	/** @internal @brief AEAD_CHACHA20_POLY1305 with SHA-256. */
	QUIC_CIPHER_CHACHA20_POLY1305	= 2

} QuicCipher;

/** @internal @brief The packets that a key of AES-GCM protects: 2^23 (RFC 9001 section 6.6). */
#define QUIC_SEAL_LIMIT_AES						(((u64) 1) << 23)
/** @internal @brief The packets that a connection with AES-GCM can fail to open: 2^52. */
#define QUIC_OPEN_LIMIT_AES						(((u64) 1) << 52)
/** @internal @brief The packets that a connection with ChaCha20-Poly1305 can fail to open: 2^36. */
#define QUIC_OPEN_LIMIT_CHACHA20				(((u64) 1) << 36)

/**
 * @internal
 * @brief A key and its iv.
 */
typedef struct QuicKey {

	/** @internal @brief The context of the provider, NULL without a key. */
	void *aead;
	/** @internal @brief The iv. */
	u8 iv[QUIC_NONCE_SIZE];

} QuicKey;

/**
 * @internal
 * @brief The keys of one direction of a level.
 */
typedef struct QuicKeys {

	/** @internal @brief The keys can be used. */
	bool ready;
	/** @internal @brief They protect packets; if not, they open them. */
	bool seal;
	/** @internal @brief The cipher. */
	QuicCipher cipher;

	/** @internal @brief The context of the protection of the headers: a key update does not change it. */
	void *mask;

	/** @internal @brief The key in use. */
	QuicKey current;
	/** @internal @brief The one of the next phase, made before it is needed; only in 1-RTT. */
	QuicKey next;
	/** @internal @brief The one of the last phase, for the packets that come late; only to open. */
	QuicKey previous;

	/** @internal @brief The secret of the next phase. */
	u8 secret[QUIC_SECRET_SIZE_MAX];
	/** @internal @brief The bytes of #secret. */
	size_t secret_size;

	/** @internal @brief The phase of the key in use. */
	bool phase;
	/** @internal @brief The lowest number of the phase in use. */
	u64 phase_start;

	/** @internal @brief The packets that the key in use protected. */
	u64 sealed;
	/** @internal @brief The packets of the connection that did not open, with any of its keys. */
	u64 *failed;

} QuicKeys;

/** @internal @brief What is only known once the protection of a packet was removed. */
typedef struct QuicPayload {

	/** @internal @brief The number of the packet. */
	u64 number;
	/** @internal @brief The packet started a new phase: quic_keys_prepare () makes the next one. */
	bool updated;
	/** @internal @brief The frames, in the datagram. */
	const u8 *data;
	/** @internal @brief Their bytes. */
	size_t length;

} QuicPayload;

/** @internal @brief What happened with a packet. */
typedef enum QuicOpenResult {

	/** @internal @brief It is open. */
	QUIC_OPEN_RESULT_DONE		= 0,
	/** @internal @brief It is not ours or it was changed: nothing is said. */
	QUIC_OPEN_RESULT_DROPPED	= 1,
	/** @internal @brief It is authentic and breaks the protocol: the connection ends. */
	QUIC_OPEN_RESULT_VIOLATION	= 2,
	/** @internal @brief Too many packets failed: the connection ends (RFC 9001 section 6.6). */
	QUIC_OPEN_RESULT_LIMIT		= 3

} QuicOpenResult;

/**
 * @internal
 * @brief HKDF-Expand-Label of TLS 1.3 without a context (RFC 8446 section 7.1), for at most the bytes of a hash.
 *
 * @return 0 on success, 1 on error
 */
CERVER_PRIVATE u8 quic_secret_expand (
	const QuicCipher cipher, const u8 *secret, const size_t secret_size,
	const char *label, u8 *output, const size_t output_size
);

/**
 * @internal
 * @brief The secrets of the Initial packets, from the first id that the client chose for its server
 * (RFC 9001 section 5.2).
 *
 * @return 0 on success, 1 on error
 */
CERVER_PRIVATE u8 quic_secret_initial (
	const QuicConnectionId *id, u8 client[QUIC_SECRET_SIZE_MAX], u8 server[QUIC_SECRET_SIZE_MAX]
);

/** @internal @brief The bytes of the secrets of a cipher, the ones of its hash. */
CERVER_PRIVATE size_t quic_cipher_secret_size (const QuicCipher cipher);

/**
 * @internal
 * @brief Makes the keys of a secret.
 *
 * @param[out] keys the keys, all zeros before
 * @param[in] secret the secret, of quic_cipher_secret_size () bytes
 * @param[in] seal true to protect packets, false to open them
 * @param[in] updates the keys can change of phase: the ones of the next one are made too
 * @param[in] failed the packets of the connection that did not open, it can be NULL for the ones that protect
 * @return 0 on success, 1 without memory: there are no keys
 */
CERVER_PRIVATE u8 quic_keys_create (
	QuicKeys *keys, const QuicCipher cipher, const u8 *secret,
	const bool seal, const bool updates, u64 *failed
);

/** @internal @brief Releases the keys and cleans them. */
CERVER_PRIVATE void quic_keys_end (QuicKeys *keys);

/**
 * @internal
 * @brief Makes the key of the next phase, when there is none.
 *
 * @return 0 on success, 1 without memory
 */
CERVER_PRIVATE u8 quic_keys_prepare (QuicKeys *keys);

/**
 * @internal
 * @brief The next phase starts.
 *
 * @param[in] number the first number of the phase
 * @return 0 on success, 1 without the key of the next phase
 */
CERVER_PRIVATE u8 quic_keys_update (QuicKeys *keys, const u64 number);

/** @internal @brief Releases the key of the last phase: its late packets do not open anymore. */
CERVER_PRIVATE void quic_keys_forget (QuicKeys *keys);

/** @internal @brief The packets that the key in use can still protect. */
CERVER_PRIVATE u64 quic_keys_left (const QuicKeys *keys);

/**
 * @internal
 * @brief Protects a packet in its place: its header is already written, and the tag is written after its payload.
 *
 * @param[in,out] packet the packet, with room for #QUIC_TAG_SIZE more bytes
 * @param[in] number_offset where its number starts
 * @param[in] number_length the bytes of its number
 * @param[in] payload_length the bytes after its number: with it, at least #QUIC_NUMBER_SIZE_MAX
 * @param[in] number the whole number
 * @return 0 on success, 1 on error or when the key can not protect more packets: it must not be sent
 */
CERVER_PRIVATE u8 quic_protection_seal (
	QuicKeys *keys, u8 *packet, const size_t number_offset, const size_t number_length,
	const size_t payload_length, const u64 number
);

/**
 * @internal
 * @brief Removes the protection of a packet in its place, all of it in one step (RFC 9001 section 9.5).
 *
 * @param[in,out] keys the keys of its level
 * @param[in] packet the packet
 * @param[in,out] datagram its datagram, it changes also when the packet does not open
 * @param[in] expected the number after the largest one that was opened, 0 when none was
 * @param[out] payload what the packet has, only when it is open
 */
CERVER_PRIVATE QuicOpenResult quic_protection_open (
	QuicKeys *keys, const QuicPacket *packet, u8 *datagram,
	const u64 expected, QuicPayload *payload
);

/**
 * @internal
 * @brief The tag of a Retry (RFC 9001 section 5.8).
 *
 * @param[in] original the first id that the client chose
 * @param[in] retry the packet, without its tag
 * @return 0 on success, 1 on error
 */
CERVER_PRIVATE u8 quic_retry_tag (
	const QuicConnectionId *original, const u8 *retry, const size_t length, u8 tag[QUIC_TAG_SIZE]
);

/**
 * @internal
 * @brief Whether the tag of a Retry is right (RFC 9001 section 5.8).
 *
 * @param[in] original the id that the client chose for its server
 * @param[in] retry the whole packet
 * @param[in] length its bytes, with the tag
 */
CERVER_PRIVATE bool quic_retry_is_valid (const QuicConnectionId *original, const u8 *retry, const size_t length);

#pragma endregion

#pragma region frames

/** @internal @brief The levels where a frame can be, as bits: the ones of table 3 of RFC 9000. */
#define QUIC_FRAME_IN_INITIAL					(1 << QUIC_PACKET_TYPE_INITIAL)
/** @internal @brief In a 0-RTT packet. */
#define QUIC_FRAME_IN_EARLY						(1 << QUIC_PACKET_TYPE_EARLY)
/** @internal @brief In a Handshake packet. */
#define QUIC_FRAME_IN_HANDSHAKE					(1 << QUIC_PACKET_TYPE_HANDSHAKE)
/** @internal @brief In a 1-RTT packet. */
#define QUIC_FRAME_IN_SHORT						(1 << QUIC_PACKET_TYPE_SHORT)

/** @internal @brief In every packet. */
#define QUIC_FRAME_IN_ALL						\
	(QUIC_FRAME_IN_INITIAL | QUIC_FRAME_IN_EARLY | QUIC_FRAME_IN_HANDSHAKE | QUIC_FRAME_IN_SHORT)
/** @internal @brief In every packet but 0-RTT. */
#define QUIC_FRAME_IN_ACKNOWLEDGED				(QUIC_FRAME_IN_INITIAL | QUIC_FRAME_IN_HANDSHAKE | QUIC_FRAME_IN_SHORT)
/** @internal @brief In the packets of the application. */
#define QUIC_FRAME_IN_APPLICATION				(QUIC_FRAME_IN_EARLY | QUIC_FRAME_IN_SHORT)

/**
 * @internal
 * @brief The X-macro table of the frames: the type, the name and where it can be. A stream has the types 0x08 to 0x0f.
 */
#define QUIC_FRAME_TYPE_MAP(XX)													\
	XX(0x00,	PADDING,					QUIC_FRAME_IN_ALL)					\
	XX(0x01,	PING,						QUIC_FRAME_IN_ALL)					\
	XX(0x02,	ACK,						QUIC_FRAME_IN_ACKNOWLEDGED)			\
	XX(0x03,	ACK_ECN,					QUIC_FRAME_IN_ACKNOWLEDGED)			\
	XX(0x04,	RESET_STREAM,				QUIC_FRAME_IN_APPLICATION)			\
	XX(0x05,	STOP_SENDING,				QUIC_FRAME_IN_APPLICATION)			\
	XX(0x06,	CRYPTO,						QUIC_FRAME_IN_ACKNOWLEDGED)			\
	XX(0x07,	NEW_TOKEN,					QUIC_FRAME_IN_SHORT)				\
	XX(0x08,	STREAM,						QUIC_FRAME_IN_APPLICATION)			\
	XX(0x10,	MAX_DATA,					QUIC_FRAME_IN_APPLICATION)			\
	XX(0x11,	MAX_STREAM_DATA,			QUIC_FRAME_IN_APPLICATION)			\
	XX(0x12,	MAX_STREAMS_BIDI,			QUIC_FRAME_IN_APPLICATION)			\
	XX(0x13,	MAX_STREAMS_UNI,			QUIC_FRAME_IN_APPLICATION)			\
	XX(0x14,	DATA_BLOCKED,				QUIC_FRAME_IN_APPLICATION)			\
	XX(0x15,	STREAM_DATA_BLOCKED,		QUIC_FRAME_IN_APPLICATION)			\
	XX(0x16,	STREAMS_BLOCKED_BIDI,		QUIC_FRAME_IN_APPLICATION)			\
	XX(0x17,	STREAMS_BLOCKED_UNI,		QUIC_FRAME_IN_APPLICATION)			\
	XX(0x18,	NEW_CONNECTION_ID,			QUIC_FRAME_IN_APPLICATION)			\
	XX(0x19,	RETIRE_CONNECTION_ID,		QUIC_FRAME_IN_SHORT)				\
	XX(0x1a,	PATH_CHALLENGE,				QUIC_FRAME_IN_APPLICATION)			\
	XX(0x1b,	PATH_RESPONSE,				QUIC_FRAME_IN_SHORT)				\
	XX(0x1c,	CONNECTION_CLOSE,			QUIC_FRAME_IN_ALL)					\
	XX(0x1d,	APPLICATION_CLOSE,			QUIC_FRAME_IN_APPLICATION)			\
	XX(0x1e,	HANDSHAKE_DONE,				QUIC_FRAME_IN_SHORT)

/** @internal @brief The type of a frame, one `QUIC_FRAME_TYPE_<name>` for each row of #QUIC_FRAME_TYPE_MAP. */
typedef enum QuicFrameType {

	#define XX(num, name, packets) QUIC_FRAME_TYPE_##name = num,
	QUIC_FRAME_TYPE_MAP (XX)
	#undef XX

} QuicFrameType;

/** @internal @brief The largest number of streams of a kind: 2^60 (RFC 9000 section 4.6). */
#define QUIC_STREAMS_MAX						(((u64) 1) << 60)

/** @internal @brief An ACK: its ranges are read with quic_ack_next (). */
typedef struct QuicAckFrame {

	/** @internal @brief The largest number that is acknowledged. */
	u64 largest;
	/** @internal @brief The delay, as it was sent. */
	u64 delay;
	/** @internal @brief The numbers before the largest one that are acknowledged with it. */
	u64 first;
	/** @internal @brief The other ranges, they were already checked. */
	const u8 *ranges;
	/** @internal @brief The bytes of #ranges. */
	size_t ranges_length;
	/** @internal @brief How many. */
	u64 count;
	/** @internal @brief The counts of ECT(0), ECT(1) and CE, only in an ACK_ECN. */
	u64 ecn[QUIC_ECN_COUNTS];

} QuicAckFrame;

/** @internal @brief Some bytes: a CRYPTO, a STREAM or a NEW_TOKEN. */
typedef struct QuicDataFrame {

	/** @internal @brief The stream, only in a STREAM. */
	u64 stream;
	/** @internal @brief Where the bytes go. */
	u64 offset;
	/** @internal @brief The bytes, in the packet. */
	const u8 *data;
	/** @internal @brief How many. */
	size_t length;
	/** @internal @brief They are the last ones of the stream. */
	bool end;

} QuicDataFrame;

/** @internal @brief A frame of only integers: the ones of streams, of limits and RETIRE_CONNECTION_ID. */
typedef struct QuicValueFrame {

	/** @internal @brief The stream, when the frame has one. */
	u64 stream;
	/** @internal @brief The limit, the sequence or the error of the application. */
	u64 value;
	/** @internal @brief The final size of a RESET_STREAM. */
	u64 size;

} QuicValueFrame;

/** @internal @brief A NEW_CONNECTION_ID. */
typedef struct QuicIdFrame {

	/** @internal @brief The sequence of the id. */
	u64 sequence;
	/** @internal @brief The ids before this sequence are retired. */
	u64 retire;
	/** @internal @brief The id. */
	QuicConnectionId id;
	/** @internal @brief Its stateless reset token. */
	u8 token[QUIC_RESET_TOKEN_SIZE];

} QuicIdFrame;

/** @internal @brief A CONNECTION_CLOSE of the transport or of the application. */
typedef struct QuicCloseFrame {

	/** @internal @brief The error. */
	u64 error;
	/** @internal @brief The type of the frame that caused it, 0 when it is not known; only in the transport. */
	u64 frame;
	/** @internal @brief The reason, in the packet and without an end. */
	const u8 *reason;
	/** @internal @brief The bytes of #reason. */
	size_t reason_length;

} QuicCloseFrame;

/**
 * @internal
 * @brief A frame; its views point to the packet.
 */
typedef struct QuicFrame {

	/** @internal @brief The type. */
	QuicFrameType type;

	/** @internal @brief What the frame has, by its type. */
	union {
		/** @internal @brief PADDING: the bytes of padding that are together. */
		size_t padding;
		/** @internal @brief ACK and ACK_ECN. */
		QuicAckFrame ack;
		/** @internal @brief CRYPTO, STREAM and NEW_TOKEN. */
		QuicDataFrame data;
		/** @internal @brief The frames of only integers. */
		QuicValueFrame value;
		/** @internal @brief NEW_CONNECTION_ID. */
		QuicIdFrame id;
		/** @internal @brief PATH_CHALLENGE and PATH_RESPONSE. */
		u8 path[QUIC_PATH_DATA_SIZE];
		/** @internal @brief CONNECTION_CLOSE and APPLICATION_CLOSE. */
		QuicCloseFrame close;
	} as;

} QuicFrame;

/** @internal @brief Some numbers of packets that are together, both included. */
typedef struct QuicRange {

	/** @internal @brief The first one. */
	u64 first;
	/** @internal @brief The last one. */
	u64 last;

} QuicRange;

/**
 * @internal
 * @brief Reads the next frame of a packet.
 *
 * @param[in] packet the type of the packet
 * @return #QUIC_ERROR_NONE, or the error that ends the connection
 */
CERVER_PRIVATE QuicError quic_frame_read (QuicReader *reader, const QuicPacketType packet, QuicFrame *frame);

/** @internal @brief Whether a frame asks for an acknowledgement (RFC 9000 section 13.2). */
CERVER_PRIVATE bool quic_frame_is_eliciting (const QuicFrameType type);

/**
 * @internal
 * @brief Writes a frame.
 *
 * A STREAM always has its length. The ranges of an ACK are written as they are.
 *
 * @return 0 on success, 1 without room or when a value is too large: nothing is written
 */
CERVER_PRIVATE u8 quic_frame_write (QuicWriter *writer, const QuicFrame *frame);

/**
 * @internal
 * @brief The ranges of an ACK, from the largest one.
 *
 * @param[in,out] reader starts over the ranges of the frame, see quic_ack_first ()
 * @param[in,out] range the last range that was read, it gets the next one
 * @return 0 on success, 1 when there are no more, or when a range is not valid
 */
CERVER_PRIVATE u8 quic_ack_next (QuicReader *reader, QuicRange *range);

/** @internal @brief The first range of an ACK, and the reader of the other ones. */
CERVER_PRIVATE void quic_ack_first (const QuicAckFrame *ack, QuicReader *reader, QuicRange *range);

#pragma endregion

#pragma region ranges

/**
 * @internal
 * @brief The numbers that were received, from the largest range to the smallest one.
 */
typedef struct QuicRanges {

	/** @internal @brief The ranges, none touches another. */
	QuicRange ranges[QUIC_RANGES_MAX];
	/** @internal @brief How many. */
	size_t count;
	/** @internal @brief The numbers below this one were forgotten: they are taken as received. */
	u64 floor;

} QuicRanges;

/** @internal @brief Whether a number was already received, or is too old to know. */
CERVER_PRIVATE bool quic_ranges_has (const QuicRanges *ranges, const u64 number);

/** @internal @brief Adds a number; without room the lowest range is forgotten. */
CERVER_PRIVATE void quic_ranges_add (QuicRanges *ranges, const u64 number);

/**
 * @internal
 * @brief Writes an ACK of the ranges, with the largest ones that fit.
 *
 * @param[in] delay how long the largest one waited, already with its exponent
 * @return 0 on success, 1 without ranges or without room for the first one: nothing is written
 */
CERVER_PRIVATE u8 quic_ranges_write (const QuicRanges *ranges, const u64 delay, const u64 *ecn, QuicWriter *writer);

/** @internal @brief Forgets the numbers before one: the peer knows that they came. */
CERVER_PRIVATE void quic_ranges_forget (QuicRanges *ranges, const u64 number);

#pragma endregion

#pragma region parameters

/** @internal @brief The most that a max_udp_payload_size says, and its default. */
#define QUIC_UDP_PAYLOAD_SIZE_DEFAULT			65527
/** @internal @brief The largest payload that this side reads: the one of its sockets. */
#define QUIC_UDP_PAYLOAD_SIZE_OWN				2048
/** @internal @brief The default of ack_delay_exponent. */
#define QUIC_ACK_DELAY_EXPONENT_DEFAULT			3
/** @internal @brief The largest ack_delay_exponent. */
#define QUIC_ACK_DELAY_EXPONENT_MAX				20
/** @internal @brief The default of max_ack_delay, in milliseconds. */
#define QUIC_ACK_DELAY_DEFAULT					25
/** @internal @brief A max_ack_delay is less than this: 2^14. */
#define QUIC_ACK_DELAY_LIMIT					16384
/** @internal @brief The default and the smallest active_connection_id_limit. */
#define QUIC_ACTIVE_IDS_DEFAULT					2

/** @internal @brief The transport parameters (RFC 9000 section 18.2). */
typedef enum QuicParameter {

	QUIC_PARAMETER_ORIGINAL_ID				= 0x00,
	QUIC_PARAMETER_IDLE_TIMEOUT				= 0x01,
	QUIC_PARAMETER_RESET_TOKEN				= 0x02,
	QUIC_PARAMETER_UDP_PAYLOAD_SIZE			= 0x03,
	QUIC_PARAMETER_DATA						= 0x04,
	QUIC_PARAMETER_STREAM_DATA_BIDI_LOCAL	= 0x05,
	QUIC_PARAMETER_STREAM_DATA_BIDI_REMOTE	= 0x06,
	QUIC_PARAMETER_STREAM_DATA_UNI			= 0x07,
	QUIC_PARAMETER_STREAMS_BIDI				= 0x08,
	QUIC_PARAMETER_STREAMS_UNI				= 0x09,
	QUIC_PARAMETER_ACK_DELAY_EXPONENT		= 0x0a,
	QUIC_PARAMETER_ACK_DELAY				= 0x0b,
	QUIC_PARAMETER_NO_MIGRATION				= 0x0c,
	QUIC_PARAMETER_PREFERRED_ADDRESS		= 0x0d,
	QUIC_PARAMETER_ACTIVE_IDS				= 0x0e,
	QUIC_PARAMETER_INITIAL_ID				= 0x0f,
	QUIC_PARAMETER_RETRY_ID					= 0x10,

	/** @internal @brief The known ones are below this. */
	QUIC_PARAMETER_COUNT					= 0x11

} QuicParameter;

/** @internal @brief The bytes of the two addresses of a preferred_address, with their ports. */
#define QUIC_PREFERRED_ADDRESSES_SIZE			24

/**
 * @internal
 * @brief The transport parameters of a side.
 */
typedef struct QuicParameters {

	/** @internal @brief The ones that are there, a bit for each #QuicParameter. */
	u32 present;

	/** @internal @brief The first id that the client chose for its server; only of a server. */
	QuicConnectionId original_id;
	/** @internal @brief The source of the first Initial of the side. */
	QuicConnectionId initial_id;
	/** @internal @brief The source of the Retry; only of a server. */
	QuicConnectionId retry_id;

	/** @internal @brief The stateless reset token; only of a server. */
	u8 reset_token[QUIC_RESET_TOKEN_SIZE];

	/** @internal @brief In milliseconds, 0 without a timeout. */
	u64 idle_timeout;
	/** @internal @brief The largest payload that the side takes. */
	u64 udp_payload_size;

	/** @internal @brief The bytes of all the streams. */
	u64 data;
	/** @internal @brief The bytes of each stream that the side opens in both ways. */
	u64 stream_data_bidi_local;
	/** @internal @brief The bytes of each stream that the peer opens in both ways. */
	u64 stream_data_bidi_remote;
	/** @internal @brief The bytes of each stream that the peer opens in one way. */
	u64 stream_data_uni;
	/** @internal @brief The streams in both ways that the peer can open. */
	u64 streams_bidi;
	/** @internal @brief The streams in one way that the peer can open. */
	u64 streams_uni;

	/** @internal @brief The exponent of the delays of an ACK. */
	u64 ack_delay_exponent;
	/** @internal @brief The most that the side waits to acknowledge, in milliseconds. */
	u64 ack_delay;
	/** @internal @brief The ids that the side keeps. */
	u64 active_ids;

	/** @internal @brief The addresses of the preferred_address, as they came; only of a server. */
	u8 preferred_addresses[QUIC_PREFERRED_ADDRESSES_SIZE];
	/** @internal @brief Its id. */
	QuicConnectionId preferred_id;
	/** @internal @brief The reset token of its id. */
	u8 preferred_token[QUIC_RESET_TOKEN_SIZE];

} QuicParameters;

/** @internal @brief Sets the default values: none is there. */
CERVER_PRIVATE void quic_parameters_init (QuicParameters *parameters);

/** @internal @brief Whether a parameter is there. */
CERVER_PRIVATE bool quic_parameters_has (const QuicParameters *parameters, const QuicParameter parameter);

/** @internal @brief Marks a parameter, so it is written. */
CERVER_PRIVATE void quic_parameters_mark (QuicParameters *parameters, const QuicParameter parameter);

/**
 * @internal
 * @brief Reads the parameters of a peer; the ones that are not known are ignored.
 *
 * @param[in] server they are the ones of a server
 * @return #QUIC_ERROR_NONE, or #QUIC_ERROR_TRANSPORT_PARAMETER
 */
CERVER_PRIVATE QuicError quic_parameters_read (
	QuicParameters *parameters, const u8 *data, const size_t length, const bool server
);

/** @internal @brief Writes the parameters that are there. @return 0 on success, 1 without room */
CERVER_PRIVATE u8 quic_parameters_write (const QuicParameters *parameters, QuicWriter *writer);

#pragma endregion

#pragma region buffers

/** @internal @brief The bytes of a block of the ones that a stream received. */
#define QUIC_INPUT_BLOCK_SIZE					4096
/** @internal @brief The most pieces with gaps between them of a stream: 2^8. */
#define QUIC_INPUT_SPANS_MAX					256

/** @internal @brief Some bytes of a stream: #end is not included. */
typedef struct QuicSpan {

	/** @internal @brief The offset of the first one. */
	u64 start;
	/** @internal @brief The offset after the last one. */
	u64 end;

} QuicSpan;

/** @internal @brief Some spans in order, none touches another. */
typedef struct QuicSpans {

	/** @internal @brief The spans, NULL without them. */
	QuicSpan *spans;
	/** @internal @brief How many. */
	size_t count;
	/** @internal @brief The room of #spans. */
	size_t size;

} QuicSpans;

/** @internal @brief Whether some bytes overlap or touch a span. */
CERVER_PRIVATE bool quic_spans_touches (const QuicSpans *spans, const u64 start, const u64 end);

/** @internal @brief Whether a byte is in a span. */
CERVER_PRIVATE bool quic_spans_has (const QuicSpans *spans, const u64 offset);

/** @internal @brief Adds some bytes. @return 0 on success, 1 without memory: nothing changes */
CERVER_PRIVATE u8 quic_spans_add (QuicSpans *spans, const u64 start, const u64 end);

/** @internal @brief Removes some bytes. @return 0 on success, 1 without memory to split a span: nothing changes */
CERVER_PRIVATE u8 quic_spans_remove (QuicSpans *spans, const u64 start, const u64 end);

/** @internal @brief Releases the spans. */
CERVER_PRIVATE void quic_spans_end (QuicSpans *spans);

/** @internal @brief The bytes that this side sends, kept until they are acknowledged. */
typedef struct QuicOutput {

	/** @internal @brief The bytes, NULL without them. */
	u8 *bytes;
	/** @internal @brief The room of #bytes. */
	size_t size;
	/** @internal @brief Where the byte of #base is. */
	size_t start;
	/** @internal @brief The offset of the first byte that is kept: the ones before were acknowledged. */
	u64 base;
	/** @internal @brief The offset of the first byte that was never sent. */
	u64 sent;
	/** @internal @brief The offset after the last byte. */
	u64 end;
	/** @internal @brief The ones after #base that were acknowledged. */
	QuicSpans acknowledged;
	/** @internal @brief The ones that must be sent again. */
	QuicSpans lost;

} QuicOutput;

/** @internal @brief Adds bytes at the end. @return 0 on success, 1 without memory */
CERVER_PRIVATE u8 quic_output_append (QuicOutput *output, const u8 *data, const size_t length);

/**
 * @internal
 * @brief The next bytes to send: first the ones that were lost.
 *
 * @param[in] limit the offset that the new ones do not pass
 * @param[in] most the most bytes
 * @param[out] offset where they start
 * @param[out] bytes the bytes
 * @return how many, 0 without them
 */
CERVER_PRIVATE size_t quic_output_next (
	const QuicOutput *output, const u64 limit, const size_t most, u64 *offset, const u8 **bytes
);

/** @internal @brief The first bytes of the ones of quic_output_next () were sent. */
CERVER_PRIVATE void quic_output_sent (QuicOutput *output, const u64 offset, const size_t length);

/** @internal @brief Some bytes were acknowledged. @return 0 on success, 1 without memory */
CERVER_PRIVATE u8 quic_output_acknowledged (QuicOutput *output, const u64 offset, const size_t length);

/** @internal @brief Some bytes were lost: the ones that did not come in another packet are sent again. @return as above */
CERVER_PRIVATE u8 quic_output_lost (QuicOutput *output, const u64 offset, const size_t length);

/** @internal @brief Releases the bytes; the offsets stay. */
CERVER_PRIVATE void quic_output_end (QuicOutput *output);

/** @internal @brief What happened to some bytes that came. */
typedef enum QuicInputResult {

	/** @internal @brief They were taken, or they were already there. */
	QUIC_INPUT_RESULT_TAKEN				= 0,
	/** @internal @brief There are too many gaps: their packet must come again. */
	QUIC_INPUT_RESULT_REFUSED			= 1,
	/** @internal @brief There is no memory. */
	QUIC_INPUT_RESULT_FAILED			= 2

} QuicInputResult;

/** @internal @brief The bytes of a stream that came and were not read; the room is by blocks, only of what came. */
typedef struct QuicInput {

	/** @internal @brief The blocks from the one of #read, NULL each one without bytes. */
	u8 **blocks;
	/** @internal @brief The room of #blocks. */
	size_t size;
	/** @internal @brief The offset of the first byte that was not read. */
	u64 read;
	/** @internal @brief The ones that came. */
	QuicSpans received;

} QuicInput;

/** @internal @brief Takes some bytes; the ones that already came do not change. */
CERVER_PRIVATE QuicInputResult quic_input_receive (
	QuicInput *input, const u64 offset, const u8 *data, const size_t length
);

/** @internal @brief The bytes that can be read, without a gap. */
CERVER_PRIVATE u64 quic_input_ready (const QuicInput *input);

/** @internal @brief The first of them that are together in memory. @return how many, 0 without them */
CERVER_PRIVATE size_t quic_input_peek (const QuicInput *input, const u8 **data);

/** @internal @brief Some of the bytes that are ready were read. */
CERVER_PRIVATE void quic_input_read (QuicInput *input, const size_t length);

/** @internal @brief Releases the bytes. */
CERVER_PRIVATE void quic_input_end (QuicInput *input);

#pragma endregion

#pragma region recovery

/** @internal @brief The levels of encryption that a connection keeps, each one with its own numbers. */
typedef enum QuicLevel {

	QUIC_LEVEL_INITIAL			= 0,
	QUIC_LEVEL_HANDSHAKE		= 1,
	QUIC_LEVEL_APPLICATION		= 2,

	QUIC_LEVEL_COUNT			= 3

} QuicLevel;

/** @internal @brief A time that never comes; the times are microseconds of a clock that only grows, given by the caller. */
#define QUIC_TIME_NEVER							((u64) -1)
/** @internal @brief The precision of the timers: 1 millisecond (RFC 9002 section 6.1.2). */
#define QUIC_TIME_GRANULARITY					1000
/** @internal @brief The round trip before it is measured: 333 milliseconds (RFC 9002 section 6.2.2). */
#define QUIC_RTT_INITIAL						333000
/** @internal @brief The packets after a lost one that tell its loss (RFC 9002 section 6.1.1). */
#define QUIC_LOSS_PACKETS						3
/** @internal @brief The probe timeouts of a persistent congestion (RFC 9002 section 7.6.1), and of the ends of a connection. */
#define QUIC_TIMEOUTS_LONG						3
/** @internal @brief The most times that a probe timeout doubles. */
#define QUIC_PROBES_SHIFT_MAX					8

/** @internal @brief The packets of the first congestion window (RFC 9002 section 7.2). */
#define QUIC_WINDOW_PACKETS_INITIAL				10
/** @internal @brief The packets of the smallest congestion window. */
#define QUIC_WINDOW_PACKETS_MIN					2
/** @internal @brief The largest congestion window: 2^24 bytes. */
#define QUIC_WINDOW_MAX							16777216

/** @internal @brief The frames of a packet that are remembered: no more are written in it. */
#define QUIC_SENT_FRAMES_MAX					8
/** @internal @brief The first room of the packets that were sent, a power of two. */
#define QUIC_SENT_PACKETS_MIN					16
/** @internal @brief The most packets of a level that are remembered: 2^14. */
#define QUIC_SENT_PACKETS_MAX					16384
/** @internal @brief The packets that were lost and are remembered, in case that they only came late: 2^9. */
#define QUIC_SENT_LOST_MAX						512
/** @internal @brief The numbers that were skipped and are remembered: 2^6. */
#define QUIC_SENT_SKIPPED_MAX					64
/** @internal @brief The numbers that were skipped and wait: with these ones no other is skipped, 2^7. */
#define QUIC_SENT_SKIPPED_WAITING				128
/** @internal @brief One of each these packets can be one that is not needed, before all of those leave. */
#define QUIC_SENT_SPARE_PART					4

/** @internal @brief The round trip of a path (RFC 9002 section 5). */
typedef struct QuicRtt {

	/** @internal @brief The last sample. */
	u64 latest;
	/** @internal @brief The smallest one. */
	u64 min;
	/** @internal @brief Its mean. */
	u64 smoothed;
	/** @internal @brief Its variation. */
	u64 variation;
	/** @internal @brief When the first sample was taken. */
	u64 first_time;
	/** @internal @brief There is a sample. */
	bool sampled;

} QuicRtt;

/** @internal @brief Starts with the values of a path that nobody measured. */
CERVER_PRIVATE void quic_rtt_init (QuicRtt *rtt);

/** @internal @brief Takes a sample. @param[in] delay the time that the peer says that it waited, already limited */
CERVER_PRIVATE void quic_rtt_sample (QuicRtt *rtt, const u64 latest, const u64 delay, const u64 now);

/** @internal @brief The probe timeout, without its backoff (RFC 9002 section 6.2.1). */
CERVER_PRIVATE u64 quic_rtt_timeout (const QuicRtt *rtt, const u64 max_delay);

/**
 * @internal
 * @brief How much can be in the network: NewReno (RFC 9002 section 7). Only its functions know the algorithm.
 */
typedef struct QuicCongestion {

	/** @internal @brief The bytes that can be in flight. */
	u64 window;
	/** @internal @brief Below this window it doubles in each round trip. */
	u64 threshold;
	/** @internal @brief The bytes of the packets without an answer. */
	u64 in_flight;
	/** @internal @brief The bytes acknowledged since the last growth of one packet, after #threshold. */
	u64 credit;
	/** @internal @brief When the last recovery started: the packets before it do not change the window again. */
	u64 recovery_time;
	/** @internal @brief There was a recovery. */
	bool recovering;
	/** @internal @brief The window is what limits this side: only then it grows. */
	bool full;
	/** @internal @brief The bytes that can be sent now without waiting (RFC 9002 section 7.7). */
	u64 pace;
	/** @internal @brief When #pace grew for the last time. */
	u64 pace_time;

} QuicCongestion;

/** @internal @brief Starts with the first window. */
CERVER_PRIVATE void quic_congestion_init (QuicCongestion *congestion);

/** @internal @brief Whether another packet fits in the window. */
CERVER_PRIVATE bool quic_congestion_has_room (const QuicCongestion *congestion);

/** @internal @brief The bytes that can be sent grow with the time. @param[in] smoothed the round trip */
CERVER_PRIVATE void quic_congestion_pace (QuicCongestion *congestion, const u64 smoothed, const u64 now);

/** @internal @brief Whether another packet does not have to wait: some of them can go together. */
CERVER_PRIVATE bool quic_congestion_is_paced (const QuicCongestion *congestion);

/** @internal @brief When the next packet can be sent. */
CERVER_PRIVATE u64 quic_congestion_pace_end (const QuicCongestion *congestion, const u64 smoothed);

/** @internal @brief A packet left. */
CERVER_PRIVATE void quic_congestion_sent (QuicCongestion *congestion, const size_t size);

/** @internal @brief A packet in flight was acknowledged. @param[in] time when it was sent */
CERVER_PRIVATE void quic_congestion_acknowledged (QuicCongestion *congestion, const size_t size, const u64 time);

/** @internal @brief A packet is not in flight anymore, it was lost or its keys were discarded: the window stays. */
CERVER_PRIVATE void quic_congestion_removed (QuicCongestion *congestion, const size_t size);

/** @internal @brief Some packets were lost. @param[in] time when the last one of them was sent */
CERVER_PRIVATE void quic_congestion_event (QuicCongestion *congestion, const u64 time, const u64 now);

/** @internal @brief Everything was lost for a long time (RFC 9002 section 7.6). */
CERVER_PRIVATE void quic_congestion_collapse (QuicCongestion *congestion);

/** @internal @brief What a packet carried, to send it again if it is lost. */
typedef struct QuicSentFrame {

	/** @internal @brief The type. */
	QuicFrameType type;
	/** @internal @brief The bytes of a CRYPTO or of a STREAM. */
	u32 length;
	/** @internal @brief The stream, when the frame has one. */
	u64 stream;
	/** @internal @brief Where the bytes start, or the limit that was said. */
	u64 offset;
	/** @internal @brief The STREAM ended. */
	bool end;

} QuicSentFrame;

/** @internal @brief What happened to a packet. */
typedef enum QuicSentState {

	/** @internal @brief Its number was never sent: only a peer that lies acknowledges it (RFC 9000 section 21.4). */
	QUIC_SENT_STATE_SKIPPED				= 0,
	/** @internal @brief It has no answer. */
	QUIC_SENT_STATE_SENT				= 1,
	/** @internal @brief It was acknowledged. */
	QUIC_SENT_STATE_ACKNOWLEDGED		= 2,
	/** @internal @brief It was taken as lost; its acknowledgement can still come. */
	QUIC_SENT_STATE_LOST				= 3,

	/** @internal @brief How many. */
	QUIC_SENT_STATES					= 4

} QuicSentState;

/** @internal @brief A packet that was sent and counts in the network; the ones with only an ACK are not here. */
typedef struct QuicSentPacket {

	/** @internal @brief Its number. */
	u64 number;
	/** @internal @brief When it was sent. */
	u64 time;
	/** @internal @brief The number after the largest one of its ACK, 0 without an ACK. */
	u64 acknowledged;
	/** @internal @brief Its bytes, with its header and its tag. */
	u16 size;
	/** @internal @brief It left with a mark of ECN. */
	bool marked;
	/** @internal @brief The changes of path before it: a mark only says something of its own path. */
	u64 moves;
	/** @internal @brief The window that it counts in, 0 for none: another one does not know it. */
	unsigned int generation;
	/** @internal @brief It asks for an acknowledgement; without it, it only has padding. */
	bool eliciting;
	/** @internal @brief How many #frames. */
	u8 n_frames;
	/** @internal @brief What happened to it. */
	QuicSentState state;
	/** @internal @brief A packet that was between the one before it and this one was acknowledged, and left. */
	bool separated;
	/** @internal @brief What it carried. */
	QuicSentFrame frames[QUIC_SENT_FRAMES_MAX];

} QuicSentPacket;

/** @internal @brief The packets of a level that were sent, in order. */
typedef struct QuicSent {

	/** @internal @brief The level. */
	QuicLevel level;
	/** @internal @brief A ring with room for #size packets, NULL without them. */
	QuicSentPacket *packets;
	/** @internal @brief A power of two, or 0. */
	size_t size;
	/** @internal @brief Where the oldest one is. */
	size_t start;
	/** @internal @brief How many. */
	size_t count;
	/** @internal @brief How many of each #QuicSentState. */
	size_t states[QUIC_SENT_STATES];
	/** @internal @brief The ones that ask for an acknowledgement and have no answer. */
	size_t waiting;
	/** @internal @brief When the last one that asks for it was sent. */
	u64 last_time;
	/** @internal @brief When the next one is taken as lost, #QUIC_TIME_NEVER without one. */
	u64 loss_time;
	/** @internal @brief The number after the largest one that the peer acknowledged, 0 without one. */
	u64 acknowledged;
	/** @internal @brief The packets with a mark of ECN that the last ACK acknowledged for the first time. */
	unsigned int ack_marked;
	/** @internal @brief When the newest packet of the last ACK was sent, 0 when it does not count in the window. */
	u64 ack_time;

} QuicSent;

/** @internal @brief A frame of a packet was acknowledged or lost. */
typedef void (*QuicSentDone) (void *owner, const QuicLevel level, const QuicSentFrame *frame, const bool lost);

/** @internal @brief What the levels of a connection share to know what was lost. */
typedef struct QuicRecovery {

	/** @internal @brief The round trip. */
	QuicRtt rtt;
	/** @internal @brief The congestion. */
	QuicCongestion congestion;
	/** @internal @brief The number of the window: it changes when it starts again. */
	unsigned int generation;
	/** @internal @brief The probe timeouts since the last acknowledgement. */
	unsigned int probes;
	/** @internal @brief The most that the peer waits to acknowledge 1-RTT, in microseconds. */
	u64 max_delay;
	/** @internal @brief Gets each frame that is done. */
	QuicSentDone done;
	/** @internal @brief The first argument of #done. */
	void *owner;

	/** @internal @brief The changes of path. */
	u64 moves;

} QuicRecovery;

/** @internal @brief Starts. */
CERVER_PRIVATE void quic_recovery_init (QuicRecovery *recovery, QuicSentDone done, void *owner);

/** @internal @brief The peer is in another network: nothing that was measured is of it (RFC 9000 section 9.4). */
CERVER_PRIVATE void quic_recovery_restart (QuicRecovery *recovery);

/** @internal @brief Starts the packets of a level. */
CERVER_PRIVATE void quic_sent_init (QuicSent *sent, const QuicLevel level);

/** @internal @brief Releases the packets of a level, that are not in flight anymore (RFC 9002 section 6.4). */
CERVER_PRIVATE void quic_sent_end (QuicSent *sent, QuicRecovery *recovery);

/** @internal @brief Makes room for some packets more. @return 0 on success, 1 without memory or with too many of them */
CERVER_PRIVATE u8 quic_sent_reserve (QuicSent *sent, const size_t count);

/** @internal @brief Adds a packet that was sent, or a number that was skipped; its room was already reserved. */
CERVER_PRIVATE void quic_sent_add (QuicSent *sent, QuicRecovery *recovery, const QuicSentPacket *packet);

/**
 * @internal
 * @brief Takes an ACK, whose largest number was sent.
 *
 * @param[in] delay the time that the peer says that it waited, already limited, in microseconds
 * @param[out] heard the number after the largest one of the ACKs of this side that the peer has now, 0 without one
 * @return 0 on success, 1 when it acknowledges a number that was skipped
 */
CERVER_PRIVATE u8 quic_recovery_ack (
	QuicRecovery *recovery, QuicSent *sent, const QuicAckFrame *ack, const u64 delay, const u64 now, u64 *heard
);

/** @internal @brief Takes as lost the packets that are too old (RFC 9002 section 6.1). */
CERVER_PRIVATE void quic_recovery_detect (QuicRecovery *recovery, QuicSent *sent, const u64 now);

/** @internal @brief Gives again what the oldest packets carried, for a probe: they are not lost (RFC 9002 section 6.2.4). */
CERVER_PRIVATE void quic_recovery_probe (QuicRecovery *recovery, const QuicSent *sent, const unsigned int count);

/** @internal @brief The probe timeout of a level with its backoff. */
CERVER_PRIVATE u64 quic_recovery_timeout (const QuicRecovery *recovery, const QuicLevel level);

#pragma endregion

#pragma region crypto

/**
 * @internal
 * @brief The bytes of the handshake of a level, in both ways.
 */
typedef struct QuicCrypto {

	/** @internal @brief The bytes of the peer from #read, NULL without them. */
	u8 *bytes;
	/** @internal @brief The room of #bytes. */
	size_t size;
	/** @internal @brief The offset of the first byte of #bytes: the ones before were used. */
	u64 read;
	/** @internal @brief The bytes from #read without a gap. */
	size_t ready;
	/** @internal @brief The ones that TLS has now: they do not move until it releases them. */
	size_t lent;
	/** @internal @brief The buffer that TLS has, when it is not #bytes anymore. */
	u8 *lent_bytes;
	/** @internal @brief The pieces after a gap, in order, by their offset from #read; the last one is not included. */
	struct {
		size_t start;
		size_t end;
	} pieces[QUIC_CRYPTO_PIECES_MAX];
	/** @internal @brief How many. */
	size_t n_pieces;

	/** @internal @brief The bytes of this side. */
	QuicOutput output;

} QuicCrypto;

/** @internal @brief The bytes from the first one that was not used to the last one that came. */
CERVER_PRIVATE size_t quic_crypto_held (const QuicCrypto *crypto);

/**
 * @internal
 * @brief Takes some bytes of the peer.
 *
 * @param[in] limit the most bytes that the level can hold
 * @return #QUIC_ERROR_NONE, #QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED, or #QUIC_ERROR_INTERNAL without memory
 */
CERVER_PRIVATE QuicError quic_crypto_receive (
	QuicCrypto *crypto, const u64 offset, const u8 *data, const size_t length, const size_t limit
);

/** @internal @brief Lends the bytes that are ready. @return how many, 0 without them */
CERVER_PRIVATE size_t quic_crypto_lend (QuicCrypto *crypto, const u8 **bytes);

/** @internal @brief The bytes that were lent were used. */
CERVER_PRIVATE void quic_crypto_release (QuicCrypto *crypto);

/** @internal @brief True when it has bytes that can go out now. */
CERVER_PRIVATE bool quic_crypto_waits (const QuicCrypto *crypto);

/** @internal @brief Writes a CRYPTO with the next bytes that fit. @return 0 on success, 1 without bytes or without room */
CERVER_PRIVATE u8 quic_crypto_write (QuicCrypto *crypto, QuicWriter *writer, QuicSentPacket *packet);

/** @internal @brief Releases everything. */
CERVER_PRIVATE void quic_crypto_end (QuicCrypto *crypto);

#pragma endregion

#pragma region streams

/** @internal @brief The most bytes of a stream that wait to be sent or acknowledged: 2^18. */
#define QUIC_STREAM_OUTPUT_MAX					262144

/** @internal @brief The windows of its network that a connection keeps in its streams: one on its way and the next one. */
#define QUIC_STREAMS_OUTPUT_WINDOWS				2

/** @internal @brief The most bytes that they are. */
#define QUIC_STREAMS_OUTPUT_MAX					4194304

/** @internal @brief The kinds of streams: the ones of both ways and the ones of one way. */
#define QUIC_STREAM_KINDS						2

/** @internal @brief The urgencies of the streams: one more than the ones of HTTP, for the streams that are not of a request. */
#define QUIC_STREAM_URGENCIES					9

/** @internal @brief The bit of an id of the streams that a server opens. */
#define QUIC_STREAM_SERVER_BIT					0x01
/** @internal @brief The bit of an id of the streams of one way. */
#define QUIC_STREAM_UNI_BIT						0x02
/** @internal @brief The bits before the index of a stream in its kind. */
#define QUIC_STREAM_INDEX_SHIFT					2

/** @internal @brief Where a direction of a stream is. */
typedef enum QuicStreamState {

	/** @internal @brief It goes on. */
	QUIC_STREAM_STATE_OPEN				= 0,
	/** @internal @brief All its bytes were read, or acknowledged. */
	QUIC_STREAM_STATE_ENDED				= 1,
	/** @internal @brief It was cancelled. */
	QUIC_STREAM_STATE_RESET				= 2,
	/** @internal @brief The stream does not have this direction. */
	QUIC_STREAM_STATE_NONE				= 3

} QuicStreamState;

struct QuicStream;

/** @internal @brief Some streams that wait for the same. */
typedef struct QuicStreamList {

	/** @internal @brief The first one. */
	struct QuicStream *first;
	/** @internal @brief The last one. */
	struct QuicStream *last;

} QuicStreamList;

struct QuicStreams;

/** @internal @brief A stream. */
typedef struct QuicStream {

	/** @internal @brief The streams of its connection. */
	struct QuicStreams *streams;
	/** @internal @brief Its id. */
	u64 id;

	/** @internal @brief This side sends in it. */
	bool sends;
	/** @internal @brief The bytes to send. */
	QuicOutput output;
	/** @internal @brief The offset that the peer lets. */
	u64 send_limit;
	/** @internal @brief The application gave all the bytes. */
	bool end;
	/** @internal @brief The end must be sent, also again. */
	bool end_due;
	/** @internal @brief The end was acknowledged. */
	bool end_acknowledged;
	/** @internal @brief This side cancelled it. */
	bool reset;
	/** @internal @brief Its RESET_STREAM must be sent. */
	bool reset_due;
	/** @internal @brief Its RESET_STREAM was acknowledged. */
	bool reset_acknowledged;
	/** @internal @brief The error of the RESET_STREAM of this side. */
	u64 reset_error;
	/** @internal @brief A STREAM_DATA_BLOCKED must be sent. */
	bool blocked_due;
	/** @internal @brief The last limit that was said to be short, plus 1. */
	u64 blocked_limit;

	/** @internal @brief This side receives in it. */
	bool receives;
	/** @internal @brief The bytes that came. */
	QuicInput input;
	/** @internal @brief The offset after the last byte that came. */
	u64 highest;
	/** @internal @brief The ones that gave their credit back to the connection. */
	u64 consumed;
	/** @internal @brief The offset that this side lets. */
	u64 receive_limit;
	/** @internal @brief How much it lets each time. */
	u64 window;
	/** @internal @brief A MAX_STREAM_DATA must be sent. */
	bool limit_due;
	/** @internal @brief #highest is the size of the stream. */
	bool sized;
	/** @internal @brief The peer cancelled it. */
	bool cancelled;
	/** @internal @brief The error of the RESET_STREAM of the peer. */
	u64 cancel_error;
	/** @internal @brief This side does not want more bytes. */
	bool stopped;
	/** @internal @brief Its STOP_SENDING must be sent. */
	bool stop_due;
	/** @internal @brief The error of the STOP_SENDING. */
	u64 stop_error;

	/** @internal @brief The application does not use it anymore. */
	bool released;
	/** @internal @brief Since when the peer does not confirm enough of it, what it had confirmed then, of all of them too. */
	u64 late_since;
	/** @internal @brief Since when it waits for its peer, whatever it confirmed meanwhile, and the time that it has now. */
	u64 late_first;
	u64 late_time;
	u64 late_base;
	u64 late_confirmed;
	/** @internal @brief The times in a row that it goes on because the others had the turns. */
	unsigned int late_yielded;

	/** @internal @brief Its place before the other ones, 0 the first. */
	u8 urgency;
	/** @internal @brief It sends all that it has before the next one of its urgency, the first one that was opened. */
	bool whole;

	/** @internal @brief The next one of its place in the table. */
	struct QuicStream *next;
	/** @internal @brief The list where it waits to send, NULL without one. */
	QuicStreamList *list;
	/** @internal @brief The one before it in #list. */
	struct QuicStream *list_previous;
	/** @internal @brief The one after it in #list. */
	struct QuicStream *list_next;
	/** @internal @brief The next one that the application did not accept yet. */
	struct QuicStream *accept_next;

} QuicStream;

/** @internal @brief The streams of a kind that this side opens. */
typedef struct QuicStreamsOwn {

	/** @internal @brief How many were opened. */
	u64 opened;
	/** @internal @brief How many the peer lets. */
	u64 limit;
	/** @internal @brief A STREAMS_BLOCKED must be sent. */
	bool blocked_due;
	/** @internal @brief The last limit that was said to be short, plus 1. */
	u64 blocked_limit;

} QuicStreamsOwn;

/** @internal @brief The streams of a kind that the peer opens. */
typedef struct QuicStreamsPeer {

	/** @internal @brief How many were opened: the one with this index was not. */
	u64 opened;
	/** @internal @brief The ones that were opened by a later one, and have nothing yet. */
	QuicSpans missing;
	/** @internal @brief How many this side lets. */
	u64 limit;
	/** @internal @brief How many at the same time. */
	u64 window;
	/** @internal @brief The ones that ended and were released. */
	u64 ended;
	/** @internal @brief A MAX_STREAMS must be sent. */
	bool limit_due;

} QuicStreamsPeer;

/** @internal @brief The streams of a connection. */
typedef struct QuicStreams {

	/** @internal @brief This side is the server. */
	bool server;
	/** @internal @brief The parameters of the peer are known. */
	bool started;

	/** @internal @brief The streams by their id, NULL without them. */
	QuicStream **table;
	/** @internal @brief The places of #table, a power of two. */
	size_t size;
	/** @internal @brief How many. */
	size_t count;

	/** @internal @brief The ones of this side: of both ways and of one way. */
	QuicStreamsOwn own[QUIC_STREAM_KINDS];
	/** @internal @brief The ones of the peer: of both ways and of one way. */
	QuicStreamsPeer peer[QUIC_STREAM_KINDS];

	/** @internal @brief What this side lets in a stream of both ways of its own, of the peer, and in one of one way. */
	u64 windows[3];
	/** @internal @brief What the peer lets, in the same order but from this side. */
	u64 send_limits[3];

	/** @internal @brief The new bytes that were sent in all the streams. */
	u64 sent;
	/** @internal @brief The bytes that the peer confirmed in all the streams, without gaps. */
	u64 confirmed;
	/** @internal @brief The bytes that all the streams keep, until the peer confirms them. */
	u64 held;
	/** @internal @brief The ones that they can keep over #QUIC_STREAM_OUTPUT_MAX each one, as its network takes more. */
	u64 held_max;
	/** @internal @brief The ones that the peer lets. */
	u64 send_limit;
	/** @internal @brief All that the peer added to this limit and to the ones of the streams. */
	u64 granted;
	/** @internal @brief A DATA_BLOCKED must be sent. */
	bool blocked_due;
	/** @internal @brief The last limit that was said to be short, plus 1. */
	u64 blocked_limit;

	/** @internal @brief The sum of the highest offsets of the peer. */
	u64 received;
	/** @internal @brief The ones that were read, or that nobody will read. */
	u64 consumed;
	/** @internal @brief The ones that this side lets. */
	u64 receive_limit;
	/** @internal @brief How many it lets each time. */
	u64 window;
	/** @internal @brief A MAX_DATA must be sent. */
	bool limit_due;

	/** @internal @brief The ones that have something to send, by their urgency: the ones of the first list go first. */
	QuicStreamList waiting[QUIC_STREAM_URGENCIES];
	/** @internal @brief The ones that wait for #send_limit. */
	QuicStreamList blocked;

	/** @internal @brief The first one that the application did not accept yet. */
	QuicStream *accept_first;
	/** @internal @brief The last one. */
	QuicStream *accept_last;

} QuicStreams;

/** @internal @brief Starts the streams with what this side lets. */
CERVER_PRIVATE void quic_streams_init (QuicStreams *streams, const bool server, const QuicParameters *own);

/** @internal @brief The parameters of the peer are known: streams can be opened. */
CERVER_PRIVATE void quic_streams_start (QuicStreams *streams, const QuicParameters *peer);

/** @internal @brief Releases all the streams. */
CERVER_PRIVATE void quic_streams_end (QuicStreams *streams);

/**
 * @internal
 * @brief Takes a frame of a stream or of a limit.
 *
 * @param[out] refused true when the packet of the frame must not be acknowledged, so it comes again
 * @return #QUIC_ERROR_NONE, or the error that ends the connection
 */
CERVER_PRIVATE QuicError quic_streams_receive (QuicStreams *streams, const QuicFrame *frame, bool *refused);

/** @internal @brief Whether there is something to send. */
CERVER_PRIVATE bool quic_streams_wait (const QuicStreams *streams);

/** @internal @brief Writes the frames that fit in a packet, and remembers them in it. */
CERVER_PRIVATE void quic_streams_write (QuicStreams *streams, QuicWriter *writer, QuicSentPacket *packet);

/**
 * @internal
 * @brief A frame that quic_streams_write () wrote was acknowledged or lost.
 *
 * @return 0 on success, 1 without memory: the connection can not go on
 */
CERVER_PRIVATE u8 quic_streams_done (QuicStreams *streams, const QuicSentFrame *frame, const bool lost);

/** @internal @brief Opens a stream. @return the stream, NULL when the peer does not let more or without memory */
CERVER_PRIVATE QuicStream *quic_streams_open (QuicStreams *streams, const bool both_ways);

/** @internal @brief The next stream that the peer opened. @return the stream, NULL without one */
CERVER_PRIVATE QuicStream *quic_streams_accept (QuicStreams *streams);

/**
 * @internal
 * @brief Gives a stream bytes to send, they are copied.
 *
 * @param[in] end they are the last ones; it only counts when all of them fit
 * @return the ones that fit
 */
CERVER_PRIVATE size_t quic_stream_write (QuicStream *stream, const u8 *data, const size_t length, const bool end);

/**
 * @internal
 * @brief The bytes that a stream takes now: up to #QUIC_STREAM_OUTPUT_MAX of its own, or more when the window of its
 * network is larger, that is shared by the streams of the connection.
 */
CERVER_PRIVATE size_t quic_stream_room (const QuicStream *stream);

/** @internal @brief The window of the network changed: the streams keep enough to fill it. */
CERVER_PRIVATE void quic_streams_set_window (QuicStreams *streams, const u64 window);

/** @internal @brief The next bytes of a stream, without a copy, until it is read or changes. @return how many */
CERVER_PRIVATE size_t quic_stream_peek (const QuicStream *stream, const u8 **data);

/** @internal @brief Some of the bytes of quic_stream_peek () were used: the peer can send others. */
CERVER_PRIVATE void quic_stream_read (QuicStream *stream, const size_t length);

/** @internal @brief How long a stream that nobody uses can wait for its peer to confirm what it has. */
typedef struct QuicStreamsPatience {

	/** @internal @brief In the units of the times that are given. */
	u64 timeout;
	/** @internal @brief The bytes of a stream that are enough in that time, and the most times that others count for it. */
	u64 progress;
	unsigned int yields;
	/**
	 * @internal
	 * @brief The bytes of all the streams that are enough in that time too, or the ones of a stream that the peer does not
	 * let send more, 0 for none; and the most time that a stream goes on for them, the last one is shorter.
	 */
	u64 least;
	u64 most;
	/** @internal @brief The one of the RESET_STREAM. */
	u64 error;

} QuicStreamsPatience;

/**
 * @internal
 * @brief Cuts the streams that were released and whose bytes the peer does not take: their memory goes back. The caller
 * looks at them again from time to time.
 * @return how many were cut
 */
CERVER_PRIVATE size_t quic_streams_late_cut (QuicStreams *streams, const QuicStreamsPatience *patience, const u64 now);

/** @internal @brief Its peer was already waited for since a time, 0 for none: it counts for #QuicStreamsPatience::most. */
CERVER_PRIVATE void quic_stream_late_from (QuicStream *stream, const u64 since);

/** @internal @brief Whether the peer opened a stream of both ways that did not end. */
CERVER_HIDDEN bool quic_streams_has_requests (const QuicStreams *streams);

/** @internal @brief Whether the peer confirmed all that was written in the streams: a close loses nothing. */
CERVER_PRIVATE bool quic_streams_are_received (const QuicStreams *streams);

/**
 * @internal
 * @brief Whether a stream that was released still has bytes that never left: its application gave them all, and its peer
 * did not let them yet, or its network did not take them.
 *
 * @param[in] blocked true for only the ones whose peer used all of a window, its own or the one of the connection
 */
CERVER_PRIVATE bool quic_streams_released_send (const QuicStreams *streams, const bool blocked);

/**
 * @internal
 * @brief The bytes of a stream that wait to be read stop using the window of their connection, so they hold back only
 * their own stream: the others go on. What a stream keeps still has its own window as its limit.
 */
CERVER_PRIVATE void quic_stream_set_aside (QuicStream *stream);

/**
 * @internal
 * @brief Changes which bytes of the connection go first: a stream has none, so it is before the others and takes turns.
 *
 * @param[in,out] stream the stream
 * @param[in] urgency the one of the stream, less than #QUIC_STREAM_URGENCIES; a lower one is sent first
 * @param[in] whole all that it has goes before the next one of its urgency, instead of one packet each
 */
CERVER_PRIVATE void quic_stream_prioritize (QuicStream *stream, const u8 urgency, const bool whole);

/** @internal @brief Where what the peer sends is. @param[out] error the one of the peer, only when it was cancelled */
CERVER_PRIVATE QuicStreamState quic_stream_state (const QuicStream *stream, u64 *error);

/** @internal @brief Where what this side sends is. @param[out] error the one that was sent, only when it was cancelled */
CERVER_PRIVATE QuicStreamState quic_stream_send_state (const QuicStream *stream, u64 *error);

/** @internal @brief Cancels what this side sends. */
CERVER_PRIVATE void quic_stream_reset (QuicStream *stream, const u64 error);

/** @internal @brief Asks the peer to not send more: what it already sent is dropped. */
CERVER_PRIVATE void quic_stream_stop (QuicStream *stream, const u64 error);

/**
 * @internal
 * @brief The application does not use a stream anymore; it can not be used after this.
 *
 * What was given to it is still sent. A direction that did not end is cancelled with an error of 0.
 */
CERVER_PRIVATE void quic_stream_release (QuicStream *stream);

#pragma endregion

#pragma region ids

/** @internal @brief The ids that each side keeps of the other one: what is announced, and the most that is given. */
#define QUIC_IDS_MAX							4
/** @internal @brief The ids whose end the peer did not acknowledge: two times the ones that it can give. */
#define QUIC_IDS_RETIRED_MAX					8
/** @internal @brief The most ids that are given in a probe timeout. */
#define QUIC_IDS_GIVEN_MAX						8

/** @internal @brief Who finds a connection by its ids. */
typedef struct QuicIdsOwner {

	/** @internal @brief The first argument of the others. */
	void *owner;
	/** @internal @brief Makes an id and its reset token. @return 0 on success, 1 on error. NULL to have only the first id */
	u8 (*make) (void *owner, QuicConnectionId *id, u8 *token);
	/** @internal @brief An id does not lead to the connection anymore, it can be NULL. */
	void (*retired) (void *owner, const QuicConnectionId *id);

} QuicIdsOwner;

/** @internal @brief An id of this side. */
typedef struct QuicOwnId {

	/** @internal @brief The id. */
	QuicConnectionId id;
	/** @internal @brief Its number. */
	u64 sequence;
	/** @internal @brief The token that ends the connection when this side forgot it. */
	u8 token[QUIC_RESET_TOKEN_SIZE];
	/** @internal @brief The peer can use it. */
	bool active;
	/** @internal @brief The peer must be told. */
	bool due;
	/** @internal @brief The peer knows it. */
	bool acknowledged;

} QuicOwnId;

/** @internal @brief An id of the peer. */
typedef struct QuicPeerId {

	/** @internal @brief The id. */
	QuicConnectionId id;
	/** @internal @brief Its number. */
	u64 sequence;
	/** @internal @brief Its reset token. */
	u8 token[QUIC_RESET_TOKEN_SIZE];
	/** @internal @brief The first id of a client never has one. */
	bool has_token;
	/** @internal @brief It is there. */
	bool active;
	/** @internal @brief A path had it: another one never does. */
	bool used;

} QuicPeerId;

/** @internal @brief An id of the peer that is not used anymore. */
typedef struct QuicRetiredId {

	/** @internal @brief Its number. */
	u64 sequence;
	/** @internal @brief The peer did not acknowledge it. */
	bool active;
	/** @internal @brief The peer must be told. */
	bool due;

} QuicRetiredId;

/** @internal @brief The ids of a connection (RFC 9000 section 5.1). */
typedef struct QuicIds {

	/** @internal @brief Who makes them. */
	QuicIdsOwner owner;

	/** @internal @brief The ones of this side. */
	QuicOwnId own[QUIC_IDS_MAX];
	/** @internal @brief The number of the next one. */
	u64 own_next;
	/** @internal @brief The ones that were given before #give_end. */
	unsigned int given;
	/** @internal @brief When they are counted again. */
	u64 give_end;
	/** @internal @brief When more can be given, #QUIC_TIME_NEVER when none is missing. */
	u64 give_time;

	/** @internal @brief The ones of the peer. */
	QuicPeerId peer[QUIC_IDS_MAX];
	/** @internal @brief The numbers that came, also of the ones that are not used anymore. */
	QuicRanges peer_seen;
	/** @internal @brief The peer does not want the ones before this number. */
	u64 peer_retire;
	/** @internal @brief The ones that are not used anymore. */
	QuicRetiredId retired[QUIC_IDS_RETIRED_MAX];

} QuicIds;

/** @internal @brief Starts with the first id of this side. @param[in] owner it is copied, NULL to have only one */
CERVER_PRIVATE void quic_ids_init (QuicIds *ids, const QuicConnectionId *own, const QuicIdsOwner *owner);

/** @internal @brief No id leads to the connection anymore. */
CERVER_PRIVATE void quic_ids_end (QuicIds *ids);

/** @internal @brief Whether an id is of this side. @param[out] sequence its number, only when it is */
CERVER_PRIVATE bool quic_ids_find (const QuicIds *ids, const QuicConnectionId *id, u64 *sequence);

/**
 * @internal
 * @brief Gives the peer the ids that it lacks.
 *
 * @param[in] limit the ids that the peer keeps
 * @param[in] time the probe timeout: only #QUIC_IDS_GIVEN_MAX are given in it
 */
CERVER_PRIVATE void quic_ids_give (QuicIds *ids, const u64 limit, const u64 now, const u64 time);

/** @internal @brief The peer does not use an id of this side. @param[in] used the number of the id of the packet that said it */
CERVER_PRIVATE QuicError quic_ids_retired (QuicIds *ids, const u64 sequence, const u64 used);

/** @internal @brief Starts the ids of the peer with the one of its handshake and what its parameters say. */
CERVER_PRIVATE void quic_ids_start (QuicIds *ids, const QuicConnectionId *id, const QuicParameters *parameters);

/** @internal @brief Takes a NEW_CONNECTION_ID. @param[in] in_use the id of the peer: with an empty one it can not have others */
CERVER_PRIVATE QuicError quic_ids_receive (QuicIds *ids, const QuicConnectionId *in_use, const QuicIdFrame *frame);

/** @internal @brief Whether an id of the peer can still be used. */
CERVER_PRIVATE bool quic_ids_has (const QuicIds *ids, const u64 sequence);

/** @internal @brief Takes an id of the peer that was never used. @return false without one */
CERVER_PRIVATE bool quic_ids_take (QuicIds *ids, QuicConnectionId *id, u64 *sequence);

/** @internal @brief An id of the peer is not used anymore. @return 0 on success, 1 when too many wait for the peer */
CERVER_PRIVATE u8 quic_ids_leave (QuicIds *ids, const u64 sequence);

/** @internal @brief Whether a datagram ends the connection. @param[in] tail its last bytes @param[in] length its whole length */
CERVER_PRIVATE bool quic_ids_is_reset (const QuicIds *ids, const u8 *tail, const size_t length);

/** @internal @brief Whether something must be said of the ids. */
CERVER_PRIVATE bool quic_ids_wait (const QuicIds *ids);

/** @internal @brief Writes what must be said of the ids. */
CERVER_PRIVATE void quic_ids_write (QuicIds *ids, QuicWriter *writer, QuicSentPacket *packet);

/** @internal @brief A frame of the ids was acknowledged or lost. */
CERVER_PRIVATE void quic_ids_done (QuicIds *ids, const QuicSentFrame *frame, const bool lost);

#pragma endregion

#pragma region paths

/** @internal @brief What is known of the address of a peer. */
typedef enum QuicPathState {

	/** @internal @brief The peer did not prove that it is there: what is sent to it has a limit. */
	QUIC_PATH_STATE_UNKNOWN					= 0,
	/** @internal @brief It did. */
	QUIC_PATH_STATE_VALID					= 1

} QuicPathState;

/** @internal @brief The addresses of a connection: the one in use, the last one that was proved and one more. */
#define QUIC_PATHS_MAX							3
/** @internal @brief The challenges of a path that are remembered, and the ones of the peer that wait for their answer. */
#define QUIC_PATH_CHALLENGES_MAX				3
/** @internal @brief The datagrams that find whether a path keeps the marks of ECN (RFC 9000 appendix A.4). */
#define QUIC_PATH_ECN_TESTS						10

/** @internal @brief Whether a path keeps the marks of ECN. */
typedef enum QuicPathEcn {

	/** @internal @brief Nothing was acknowledged yet. */
	QUIC_PATH_ECN_TESTING					= 0,
	/** @internal @brief It does. */
	QUIC_PATH_ECN_CAPABLE					= 1,
	/** @internal @brief It does not, or the peer does not count them. */
	QUIC_PATH_ECN_FAILED					= 2

} QuicPathEcn;

/** @internal @brief A PATH_CHALLENGE that was sent. */
typedef struct QuicPathChallenge {

	/** @internal @brief Its bytes. */
	u8 data[QUIC_PATH_DATA_SIZE];
	/** @internal @brief Its datagram was not filled. */
	bool small;

} QuicPathChallenge;

/** @internal @brief Two addresses that a connection uses, and what went between them. */
typedef struct QuicPath {

	/** @internal @brief The place has a path. */
	bool used;
	/** @internal @brief Whether the peer proved its address. */
	QuicPathState state;
	/** @internal @brief The address of the peer. */
	struct sockaddr_storage peer;
	/** @internal @brief The one of this side. */
	struct sockaddr_storage local;
	/** @internal @brief The bytes of all the datagrams that came, also of the ones that did not open. */
	u64 received;
	/** @internal @brief The bytes that were sent. */
	u64 sent;

	/** @internal @brief There is an id of the peer for it: without one nothing can be sent. */
	bool has_id;
	/** @internal @brief The id of the peer; the one of the path in use is in the connection. */
	QuicConnectionId id;
	/** @internal @brief Its number. */
	u64 id_sequence;
	/** @internal @brief The number of the id of this side that the peer uses in it. */
	u64 own_sequence;
	/** @internal @brief The peer moved to another one. */
	bool left;
	/** @internal @brief When the peer moved to it, by the count of moves; 0 for the first one, and for one that it only asked about. */
	u64 use;

	/** @internal @brief This side waits for the answer of the peer. */
	bool validating;
	/** @internal @brief A PATH_CHALLENGE must be sent. */
	bool challenge_due;
	/** @internal @brief The ones that were sent. */
	unsigned int challenge_count;
	/** @internal @brief The last ones. */
	QuicPathChallenge challenges[QUIC_PATH_CHALLENGES_MAX];
	/** @internal @brief When the next one is sent. */
	u64 challenge_time;
	/** @internal @brief When the path is given up. */
	u64 challenge_end;
	/** @internal @brief The answer was to a small datagram. */
	bool small;

	/** @internal @brief The answers that must be sent. */
	u8 answers[QUIC_PATH_CHALLENGES_MAX][QUIC_PATH_DATA_SIZE];
	/** @internal @brief How many. */
	size_t n_answers;

	/** @internal @brief Whether it keeps the marks. */
	QuicPathEcn ecn;
	/** @internal @brief The datagrams that were sent with a mark. */
	u64 marked;

} QuicPath;

/** @internal @brief Whether two addresses are the same one, with their ports. */
CERVER_PRIVATE bool quic_address_equal (const struct sockaddr_storage *first, const struct sockaddr_storage *second);

/** @internal @brief Whether an address is of the same machine, or of its link. */
CERVER_PRIVATE bool quic_address_is_inner (const struct sockaddr_storage *address);

/** @internal @brief Starts a path. @param[in] valid the peer already proved its address, or this side is a client */
CERVER_PRIVATE void quic_path_init (
	QuicPath *path, const struct sockaddr_storage *peer, const struct sockaddr_storage *local, const bool valid
);

/** @internal @brief The bytes that can be sent to the peer, up to size: three times what came until it proves its address. */
CERVER_PRIVATE size_t quic_path_room (const QuicPath *path, const size_t size);

/** @internal @brief Whether a datagram of some bytes can be sent. */
CERVER_PRIVATE bool quic_path_has_room (const QuicPath *path, const size_t size);

/** @internal @brief Whether the peer has the same address as another one, with any port. */
CERVER_PRIVATE bool quic_path_same_network (const QuicPath *path, const struct sockaddr_storage *peer);

/** @internal @brief Whether two addresses are of the same client: in version 6 it has all the ones of its first 64 bits. */
CERVER_PRIVATE bool quic_address_same_site (const struct sockaddr_storage *first, const struct sockaddr_storage *second);

/** @internal @brief A number that is the same for all the addresses of a client, see quic_address_same_site (). */
CERVER_PRIVATE unsigned int quic_address_site (const struct sockaddr_storage *address);

/** @internal @brief Asks the peer to prove its address. @param[in] timeout the probe timeout: it has three of them */
CERVER_PRIVATE void quic_path_challenge (QuicPath *path, const u64 now, const u64 timeout);

/** @internal @brief A PATH_RESPONSE came. @return whether it is of a challenge of this path: it is valid now */
CERVER_PRIVATE bool quic_path_answered (QuicPath *path, const u8 *data);

/** @internal @brief A PATH_CHALLENGE came. */
CERVER_PRIVATE void quic_path_asked (QuicPath *path, const u8 *data);

/** @internal @brief Whether the path has a frame of its own to send. */
CERVER_PRIVATE bool quic_path_waits (const QuicPath *path);

/** @internal @brief Writes the frames of the path. @param[in] small the datagram can not be filled @return 0 on success, 1 on error */
CERVER_PRIVATE u8 quic_path_write (QuicPath *path, QuicWriter *writer, const bool small, const u64 now, const u64 timeout);

/** @internal @brief When the path has something to do. */
CERVER_PRIVATE u64 quic_path_deadline (const QuicPath *path);

/** @internal @brief Whether the next datagram has a mark of ECN. */
CERVER_PRIVATE bool quic_path_marks (const QuicPath *path);

#pragma endregion

#pragma region tokens

/** @internal @brief The bytes of each secret of a server. */
#define QUIC_SECRETS_SIZE						32
/** @internal @brief The largest token of a Retry of cerver. */
#define QUIC_TOKEN_SIZE_MAX						128

/** @internal @brief The secrets that all the threads of a server share: they are new each time that it starts. */
typedef struct QuicSecrets {

	/** @internal @brief The one of the reset tokens. */
	u8 reset[QUIC_SECRETS_SIZE];
	/** @internal @brief The one of the tokens of a Retry. */
	u8 token[QUIC_SECRETS_SIZE];
	/** @internal @brief The one of the ids that the clients choose: they can not choose their place in a table. */
	u8 table[QUIC_SECRETS_SIZE];

} QuicSecrets;

/** @internal @brief What a token says. */
typedef enum QuicTokenResult {

	/** @internal @brief It is not of this server, as if there was none. */
	QUIC_TOKEN_RESULT_NONE					= 0,
	/** @internal @brief The client proved its address. */
	QUIC_TOKEN_RESULT_VALID					= 1,
	/** @internal @brief It is of this server, but old, of another address or of another id. */
	QUIC_TOKEN_RESULT_INVALID				= 2

} QuicTokenResult;

/** @internal @brief Makes the secrets. @return 0 on success, 1 on error */
CERVER_PRIVATE u8 quic_secrets_init (QuicSecrets *secrets);

/** @internal @brief Cleans the secrets. */
CERVER_PRIVATE void quic_secrets_end (QuicSecrets *secrets);

/** @internal @brief The stateless reset token of an id (RFC 9000 section 10.3.2). @return 0 on success, 1 on error */
CERVER_PRIVATE u8 quic_secrets_reset (
	const QuicSecrets *secrets, const QuicConnectionId *id, u8 token[QUIC_RESET_TOKEN_SIZE]
);

/** @internal @brief The hash of an id that a client chose, with its address. @return 0 on success, 1 on error */
CERVER_PRIVATE u8 quic_secrets_hash (
	const QuicSecrets *secrets, const QuicConnectionId *id, const struct sockaddr_storage *peer, u64 *hash
);

/**
 * @internal
 * @brief Writes the token of a Retry, that nobody else can read or change.
 *
 * @param[in] original the first id that the client chose
 * @param[in] retry the id that the Retry gives
 * @param[out] length the bytes of the token
 * @return 0 on success, 1 on error
 */
CERVER_PRIVATE u8 quic_token_write (
	const QuicSecrets *secrets, const struct sockaddr_storage *peer,
	const QuicConnectionId *original, const QuicConnectionId *retry, const u64 now,
	u8 token[QUIC_TOKEN_SIZE_MAX], size_t *length
);

/** @internal @brief Reads a token. @param[in] destination the id of its packet @param[out] original only of a valid one */
CERVER_PRIVATE QuicTokenResult quic_token_read (
	const QuicSecrets *secrets, const u8 *token, const size_t length, const struct sockaddr_storage *peer,
	const QuicConnectionId *destination, const u64 now, QuicConnectionId *original
);

#pragma endregion

#pragma region connection

/** @internal @brief Where a connection is. */
typedef enum QuicConnectionState {

	/** @internal @brief The handshake goes on. */
	QUIC_CONNECTION_STATE_HANDSHAKE		= 0,
	/** @internal @brief TLS ended its handshake. */
	QUIC_CONNECTION_STATE_COMPLETE		= 1,
	/** @internal @brief The peer also ended it: the keys can change (RFC 9001 section 4.1.2). */
	QUIC_CONNECTION_STATE_CONFIRMED		= 2,
	/** @internal @brief This side ended it: it says it again to the packets that still come (RFC 9000 section 10.2.1). */
	QUIC_CONNECTION_STATE_CLOSING		= 3,
	/** @internal @brief The peer ended it: nothing else is sent. */
	QUIC_CONNECTION_STATE_DRAINING		= 4,
	/** @internal @brief It can be deleted. */
	QUIC_CONNECTION_STATE_CLOSED		= 5

} QuicConnectionState;

/** @internal @brief The packets with only an ACK that are remembered. */
#define QUIC_ACKS_MAX							16
/** @internal @brief The packets that ask for an acknowledgement before it is sent (RFC 9000 section 13.2.2). */
#define QUIC_ACK_PACKETS						2
/** @internal @brief The packets of a probe (RFC 9002 section 6.2.4). */
#define QUIC_PROBE_PACKETS						2
/** @internal @brief The longest time without packets, also when no side has a limit: 10 minutes. */
#define QUIC_IDLE_TIME_MAX						600000000
/** @internal @brief The longest time without packets of a handshake: 30 seconds. */
#define QUIC_IDLE_TIME_HANDSHAKE				30000000
/** @internal @brief The most that a connection that ended, or its old keys, stay: 30 seconds. */
#define QUIC_END_TIME_MAX						30000000

/** @internal @brief A packet with only an ACK. */
typedef struct QuicAckSent {

	/** @internal @brief The number of the packet. */
	u64 number;
	/** @internal @brief The number after the largest one that it acknowledged, 0 when the place is free. */
	u64 acknowledged;

} QuicAckSent;

/** @internal @brief A level of a connection. */
typedef struct QuicSpace {

	/** @internal @brief The keys that open the packets of the peer. */
	QuicKeys read;
	/** @internal @brief The keys that protect the ones of this side. */
	QuicKeys write;
	/** @internal @brief The bytes of the handshake. */
	QuicCrypto crypto;

	/** @internal @brief The numbers that were received. */
	QuicRanges received;
	/** @internal @brief The number after the largest one that was received, also when it was forgotten. */
	u64 expected;
	/** @internal @brief When the largest one was received. */
	u64 largest_time;
	/** @internal @brief An ACK must be sent now. */
	bool ack_due;
	/** @internal @brief When it must be sent, #QUIC_TIME_NEVER when nothing waits for it. */
	u64 ack_time;
	/** @internal @brief The packets that wait for it. */
	unsigned int ack_packets;
	/** @internal @brief The packets that came with ECT(0), with ECT(1) and with CE. */
	u64 ecn_received[QUIC_ECN_COUNTS];
	/** @internal @brief The ones that the peer says that came to it. */
	u64 ecn_acknowledged[QUIC_ECN_COUNTS];
	/** @internal @brief The packets that were sent with ECT(0). */
	u64 ecn_sent;

	/** @internal @brief The number of the next packet. */
	u64 next_number;
	/** @internal @brief The packets that were sent. */
	QuicSent sent;
	/** @internal @brief The last ones with only an ACK. */
	QuicAckSent acks[QUIC_ACKS_MAX];
	/** @internal @brief The place of the next one. */
	size_t next_ack;
	/** @internal @brief The packets of a probe that must be sent. */
	unsigned int probes_due;

	/** @internal @brief Its keys were discarded: its packets are dropped. */
	bool discarded;

} QuicSpace;

/**
 * @internal
 * @brief A connection.
 */
typedef struct QuicConnection {

	/** @internal @brief True in a server. */
	bool server;
	/** @internal @brief Where it is. */
	QuicConnectionState state;

	/** @internal @brief The TLS: its records are never used, only its session. */
	TlsConnection *tls;
	/** @internal @brief The level of the bytes that TLS writes. */
	QuicLevel write_level;
	/** @internal @brief The level of the bytes that TLS reads. */
	QuicLevel read_level;

	/** @internal @brief The levels. */
	QuicSpace spaces[QUIC_LEVEL_COUNT];
	/** @internal @brief What was lost, and how much can be sent. */
	QuicRecovery recovery;
	/** @internal @brief The streams. */
	QuicStreams streams;
	/** @internal @brief The addresses. */
	QuicPath paths[QUIC_PATHS_MAX];
	/** @internal @brief The one in use. */
	QuicPath *path;
	/** @internal @brief The last one in use that was proved, NULL without one. */
	QuicPath *proved;
	/** @internal @brief The one of the datagram that is read; it has no place while nothing of it was opened. */
	QuicPath *from;
	/** @internal @brief The bits of ECN of the datagram that is read. */
	u8 from_ecn;
	/** @internal @brief The address that the window and the round trip are of. */
	struct sockaddr_storage measured;
	/** @internal @brief Before this time a new address does not take the place of another one. */
	u64 path_time;
	/** @internal @brief The datagram that is written has a mark of ECN. */
	bool marks;
	/** @internal @brief When the rhythm lets something out, #QUIC_TIME_NEVER when nothing waits for it. */
	u64 pace_time;
	/** @internal @brief The ids of the two sides. */
	QuicIds ids;
	/** @internal @brief The number of #peer_id. */
	u64 peer_sequence;
	/** @internal @brief The number of the id of the packet that is read. */
	u64 own_sequence;
	/** @internal @brief The packets that were opened. */
	u64 opened;
	/** @internal @brief The peer forgot the connection. */
	bool reset;
	/** @internal @brief Something came for the streams; the owner cleans it. */
	bool streams_news;
	/** @internal @brief The streams can have more room; the owner cleans it. */
	bool streams_room;

	/** @internal @brief The caller gave a time. */
	bool started;
	/** @internal @brief The last time that the caller gave. */
	u64 now;
	/** @internal @brief When the last packet came, or the first one was sent after it. */
	u64 idle_start;
	/** @internal @brief A packet that asks for an acknowledgement was sent after the last one that came. */
	bool idle_sent;
	/** @internal @brief Its peer was asked if it is there, since the last packet that came: a request waits for its answer. */
	bool keep_sent;
	/** @internal @brief The longest time without packets of this side, 0 without a limit. */
	u64 idle_time;
	/** @internal @brief The most that this side waits to acknowledge 1-RTT. */
	u64 ack_delay;
	/** @internal @brief The exponent of the delays of its ACKs. */
	u64 ack_exponent;
	/** @internal @brief When the keys of the last phase are forgotten, #QUIC_TIME_NEVER without them. */
	u64 forget_time;
	/** @internal @brief When a client without packets in flight probes, so its server can send. */
	u64 probe_start;
	/** @internal @brief The server acknowledged a packet of the handshake: it knows the address of its client. */
	bool validated;

	/** @internal @brief The next number of 1-RTT that is not sent, to find a peer that lies. */
	u64 skip_number;
	/** @internal @brief The state of #skip_number in the tests, 0 for the numbers of the kernel. */
	u32 skip_seed;
	/** @internal @brief The packets that did not open, with any key. */
	u64 failed;

	/** @internal @brief The id of this side. */
	QuicConnectionId own_id;
	/** @internal @brief The id of the peer. */
	QuicConnectionId peer_id;
	/** @internal @brief The first id that the client chose for its server. */
	QuicConnectionId original_id;
	/** @internal @brief The source of the Retry. */
	QuicConnectionId retry_id;
	/** @internal @brief A packet of the peer was opened. */
	bool heard;
	/** @internal @brief There was a Retry. */
	bool retried;
	/** @internal @brief The token of the Retry. */
	u8 *token;
	/** @internal @brief The bytes of #token. */
	size_t token_length;

	/** @internal @brief The parameters of this side, written: TLS does not copy them. */
	u8 parameters[QUIC_PARAMETERS_SIZE_MAX];
	/** @internal @brief The bytes of #parameters. */
	size_t parameters_length;
	/** @internal @brief The ones of the peer: they can be trusted once the handshake is complete. */
	QuicParameters peer_parameters;
	/** @internal @brief They came. */
	bool peer_parameters_read;

	/** @internal @brief A server must send its HANDSHAKE_DONE. */
	bool done_due;
	/** @internal @brief It was acknowledged. */
	bool done_acknowledged;
	/** @internal @brief A PING must be sent. */
	bool ping_due;
	/** @internal @brief The first number that the key in use of 1-RTT protected. */
	u64 phase_number;

	/** @internal @brief Why the connection ended, of this side or of the peer: a #QuicError or an alert of TLS. */
	u64 error;
	/** @internal @brief The type of the frame that caused it, 0 when it is not known. */
	u64 error_frame;
	/** @internal @brief The error is of the application. */
	bool error_application;
	/** @internal @brief The peer closed the connection. */
	bool closed_by_peer;
	/** @internal @brief The close must be sent. */
	bool close_due;
	/** @internal @brief The datagrams that came after the close. */
	u64 close_datagrams;
	/** @internal @brief When the connection stops to answer. */
	u64 close_time;

} QuicConnection;

/** @internal @brief What a connection is made of. */
typedef struct QuicConnectionOptions {

	/** @internal @brief The context of TLS, the connection takes a reference; its ALPN is required. */
	CryptoTlsContext *context;
	/** @internal @brief The only protocol of ALPN of a server, NULL for the ones of the context; it lives more. */
	const char *protocol;
	/** @internal @brief True for a server. */
	bool server;
	/** @internal @brief The name that a client asks for and verifies, NULL in a server. */
	const char *server_name;
	/** @internal @brief The destination of a client for its sessions, NULL without them. */
	const char *destination;

	/** @internal @brief The id of this side. */
	QuicConnectionId own_id;
	/** @internal @brief The first id that the client chose for its server: a client makes it at random. */
	QuicConnectionId original_id;
	/** @internal @brief The source of the first Initial of the client; only in a server. */
	QuicConnectionId peer_id;

	/** @internal @brief The address of the peer. */
	struct sockaddr_storage peer;
	/** @internal @brief The address of this side. */
	struct sockaddr_storage local;
	/** @internal @brief The client already proved its address, with the token of a Retry; only in a server. */
	bool proved;

	/** @internal @brief The client comes from a Retry: #original_id is the one before it; only in a server. */
	bool retried;
	/** @internal @brief The id that the Retry gave. */
	QuicConnectionId retry_id;

	/** @internal @brief Who makes the other ids, NULL to have only #own_id; it is copied. */
	const QuicIdsOwner *ids;
	/** @internal @brief The reset token of #own_id, NULL without it; only in a server. */
	const u8 *reset_token;

	/** @internal @brief The parameters of this side, the connection adds its ids. */
	const QuicParameters *parameters;

	/** @internal @brief Only for the tests: the numbers that are skipped are always the same ones, 0 for random ones. */
	u32 skip_seed;

} QuicConnectionOptions;

/**
 * @internal
 * @brief Makes a connection.
 *
 * @return the connection, NULL without memory, without QUIC in the provider or with options that are not valid
 */
CERVER_PRIVATE QuicConnection *quic_connection_create (const QuicConnectionOptions *options);

/** @internal @brief The id that the first packets of a client go to: the one that it chose, or the one of the Retry. */
CERVER_PRIVATE const QuicConnectionId *quic_connection_first_id (const QuicConnection *connection);

/** @internal @brief Deletes a connection, it can be NULL. */
CERVER_PRIVATE void quic_connection_delete (void *connection_ptr);

/**
 * @internal
 * @brief Gives a connection a datagram of its peer.
 *
 * @param[in,out] datagram the datagram, its packets are opened in their place
 * @param[in] now the time, it never goes back
 */
CERVER_PRIVATE void quic_connection_receive (
	QuicConnection *connection, Datagram *datagram, const u64 now
);

/**
 * @internal
 * @brief Writes the next datagram of a connection.
 *
 * @param[in,out] datagram has the memory of its bytes, and gets its length and its addresses
 * @param[in] size the room of its bytes, at least #QUIC_DATAGRAM_SIZE_MIN: no more is written
 * @param[in] now the time, it never goes back
 * @return true with a datagram, false when there is nothing to send, or when it must wait
 */
CERVER_PRIVATE bool quic_connection_send (
	QuicConnection *connection, Datagram *datagram, const size_t size, const u64 now
);

/** @internal @brief When quic_connection_expire () must be called if nothing comes before, #QUIC_TIME_NEVER without a reason. */
CERVER_PRIVATE u64 quic_connection_deadline (const QuicConnection *connection);

/** @internal @brief Does what its time came; quic_connection_send () can have something after it. */
CERVER_PRIVATE void quic_connection_expire (QuicConnection *connection, const u64 now);

/** @internal @brief Ends a connection with an error of the application. */
CERVER_PRIVATE void quic_connection_close (QuicConnection *connection, const u64 error);

/**
 * @internal
 * @brief Ends a connection with an error: the first one stays.
 *
 * @param[in] error a #QuicError, or #QUIC_ERROR_CRYPTO plus an alert
 * @param[in] frame the type of the frame that caused it, 0 when it is not known
 */
CERVER_PRIVATE void quic_connection_fail (QuicConnection *connection, const u64 error, const u64 frame);

/**
 * @internal
 * @brief Changes the keys of 1-RTT (RFC 9001 section 6.1).
 *
 * @return 0 on success, 1 before the handshake is confirmed, or before the peer acknowledged a packet of this phase
 */
CERVER_PRIVATE u8 quic_connection_update_keys (QuicConnection *connection);

/** @internal @brief Sends a PING, that the peer acknowledges. @return 0 on success, 1 before 1-RTT */
CERVER_PRIVATE u8 quic_connection_ping (QuicConnection *connection);

/**
 * @internal
 * @brief TLS has the secret of a direction of a level.
 *
 * @return 0 on success, 1 on error: the connection failed
 */
CERVER_PRIVATE u8 quic_connection_secret (
	QuicConnection *connection, const QuicLevel level, const bool write, const QuicCipher cipher, const u8 *secret
);

/**
 * @internal
 * @brief TLS has the parameters of the peer.
 *
 * @return 0 on success, 1 when they are not valid: the connection failed
 */
CERVER_PRIVATE u8 quic_connection_parameters (QuicConnection *connection, const u8 *data, const size_t length);

/** @internal @brief Whether the connection did not end. */
CERVER_PRIVATE bool quic_connection_is_open (const QuicConnection *connection);

/** @internal @brief The keys of the Initial packets, again after a Retry. @return 0 on success, 1 on error */
CERVER_HIDDEN u8 quic_connection_initial_keys (QuicConnection *connection, const QuicConnectionId *id);

/** @internal @brief Releases a level that is not used anymore (RFC 9001 section 4.9). */
CERVER_PRIVATE void quic_connection_discard (QuicConnection *connection, const QuicLevel level);

/** @internal @brief Gives the peer the ids that it lacks, once the handshake is confirmed. */
CERVER_HIDDEN void quic_connection_give_ids (QuicConnection *connection);

/** @internal @brief Both sides ended the handshake. */
CERVER_HIDDEN void quic_connection_confirm (QuicConnection *connection);

/** @internal @brief Gives TLS the bytes that came: the handshake, or what a server sends after it. */
CERVER_HIDDEN void quic_connection_advance (QuicConnection *connection);

/** @internal @brief Starts the levels, the clocks and the streams. */
CERVER_HIDDEN void quic_connection_prepare (QuicConnection *connection, const QuicConnectionOptions *options);

#pragma endregion

#pragma region endpoint

/** @internal @brief The bytes of all the ids of a server: the number of its thread, and the rest at random. */
#define QUIC_ENDPOINT_ID_SIZE					9
/** @internal @brief The handshakes of a thread that did not end, after which a client has to prove its address. */
#define QUIC_ENDPOINT_HALF_RETRY				256
/** @internal @brief The hellos that wait for their turn in a thread. */
#define QUIC_ENDPOINT_HELLOS_MAX				256
/** @internal @brief The ones of an address that proved itself, over which it has no more once half of all the places are of them. */
#define QUIC_ENDPOINT_HELLOS_ADDRESS			64
/** @internal @brief The most of them between which the rest of one is looked for: each datagram pays for it. */
#define QUIC_ENDPOINT_HELLOS_LOOK				8
/** @internal @brief The ones that failed in a second, with the same effect. */
#define QUIC_ENDPOINT_FAILED_RETRY				256
/** @internal @brief The ones after which no more of them start. */
#define QUIC_ENDPOINT_HALF_MAX					4096
/** @internal @brief The ones of an address that proved itself with a Retry. */
#define QUIC_ENDPOINT_HALF_ADDRESS				256
/** @internal @brief The time that a client has to end its handshake. */
#define QUIC_ENDPOINT_HALF_TIME					10000000
/** @internal @brief The time that each one has before it can leave its place to another one. */
#define QUIC_ENDPOINT_HALF_AGE					1000000
/** @internal @brief The oldest ones between which the address that has the most is looked for. */
#define QUIC_ENDPOINT_HALF_LOOK					64
/** @internal @brief An address has too many when it has more than one of each of these. */
#define QUIC_ENDPOINT_HALF_SHARE				8
/** @internal @brief The connections that ended and still answer. */
#define QUIC_ENDPOINT_CLOSED_MAX				4096
/** @internal @brief The datagrams that a connection sends before the other ones have their turn. */
#define QUIC_ENDPOINT_TURN						10
/** @internal @brief The answers without a connection that wait to be sent. */
#define QUIC_ENDPOINT_ANSWERS_MAX				64
/** @internal @brief The largest one of them. */
#define QUIC_ENDPOINT_ANSWER_SIZE				256
/** @internal @brief The parts of the ones of each type, so an address does not use the ones of all: each one has its own. */
#define QUIC_ENDPOINT_ANSWERS_PARTS				16
/** @internal @brief The ones of each type and of each part in a second; a Retry has no limit. */
#define QUIC_ENDPOINT_ANSWERS_SECOND			64

/**
 * @internal
 * @brief Who uses the connections, always in their thread. A connection can be closed inside of any of these methods.
 */
typedef struct QuicOwner {

	/** @internal @brief The handshake ended. @return the first argument of the others, NULL to close the connection */
	void *(*opened) (void *endpoint_owner, QuicConnection *connection);
	/**
	 * @internal
	 * @brief The handshake did not end, or its time did: the connection leaves after this, and #opened is never called.
	 * One whose peer closes it with the last bytes of its handshake is one of these too.
	 */
	void (*failed) (void *endpoint_owner, const QuicConnection *connection, const bool late);
	/** @internal @brief Something came for a stream, or there is a new one. */
	void (*readable) (void *owner, QuicConnection *connection);
	/** @internal @brief The streams can have more room. */
	void (*writable) (void *owner, QuicConnection *connection);
	/** @internal @brief The connection ended: its streams can not be used after it. Only after #opened gave an owner. */
	void (*closed) (void *owner, const u64 error, const bool application);

} QuicOwner;

/** @internal @brief How an endpoint works. */
typedef struct QuicEndpointSettings {

	/** @internal @brief The context of TLS, with its ALPN. */
	CryptoTlsContext *context;
	/** @internal @brief Gives the one of each connection instead, with a reference; in the thread of any loop. */
	CryptoTlsContext *(*context_get) (void *owner);
	void *context_owner;
	/** @internal @brief The only protocol of ALPN of the connections, NULL for the ones of the context; it lives more. */
	const char *protocol;
	/** @internal @brief What each connection lets; it is copied. */
	const QuicParameters *parameters;
	/** @internal @brief The secrets of the server, they live more than the endpoint. */
	const QuicSecrets *secrets;
	/** @internal @brief Who uses the connections; it is copied. */
	QuicOwner owner;
	/** @internal @brief The first argument of #QuicOwner opened. */
	void *endpoint_owner;
	/** @internal @brief The number of its thread. */
	u8 loop;
	/** @internal @brief How many threads. */
	u8 n_loops;
	/** @internal @brief The most connections, 0 without a limit. */
	size_t connections_max;
	/** @internal @brief The hellos wait for quic_endpoint_greet (): each one is expensive, and the owner chooses when. */
	bool greets;
	/** @internal @brief Every client proves its address first, and not only when many wait. */
	bool retries;

} QuicEndpointSettings;

/** @internal @brief What an endpoint did with a datagram. */
typedef enum QuicEndpointResult {

	/** @internal @brief It was read, answered or dropped. */
	QUIC_ENDPOINT_RESULT_TAKEN				= 0,
	/** @internal @brief It is of another thread: the first byte of its id is the number of it. */
	QUIC_ENDPOINT_RESULT_OTHER				= 1

} QuicEndpointResult;

struct QuicEntry;

/** @internal @brief An id that leads to a connection. */
typedef struct QuicEntryKey {

	/** @internal @brief The id. */
	QuicConnectionId id;
	/** @internal @brief Its hash. */
	u64 hash;
	/** @internal @brief It is in the table. */
	bool used;
	/** @internal @brief The client chose it: it is only of its address. */
	bool chosen;
	/** @internal @brief Its connection. */
	struct QuicEntry *entry;
	/** @internal @brief The next one of the same place. */
	struct QuicEntryKey *next;

} QuicEntryKey;

/** @internal @brief A list of connections. */
typedef struct QuicEntryList {

	/** @internal @brief The first one. */
	struct QuicEntry *first;
	/** @internal @brief The last one. */
	struct QuicEntry *last;
	/** @internal @brief How many. */
	size_t count;

} QuicEntryList;

/** @internal @brief The place of a connection in a list. */
typedef struct QuicEntryLink {

	/** @internal @brief The one before it. */
	struct QuicEntry *previous;
	/** @internal @brief The one after it. */
	struct QuicEntry *next;
	/** @internal @brief It is in the list. */
	bool linked;

} QuicEntryLink;

/** @internal @brief A connection of an endpoint, or what is left of one that ended. */
typedef struct QuicEntry {

	/** @internal @brief Its endpoint. */
	struct QuicEndpoint *endpoint;
	/** @internal @brief The connection, NULL when it ended. */
	QuicConnection *connection;
	/** @internal @brief The ids of this side, and the one that the client chose. */
	QuicEntryKey keys[QUIC_IDS_MAX + 1];

	/** @internal @brief The address of the client; in a connection, the first one. */
	struct sockaddr_storage peer;
	/** @internal @brief The one of this side. */
	struct sockaddr_storage local;

	/** @internal @brief The owner was told, and gave its data. */
	bool opened;
	/** @internal @brief Its data. */
	void *owner;
	/** @internal @brief The handshake did not end. */
	bool half;
	/** @internal @brief The client proved its address with a Retry. */
	bool proved;
	/** @internal @brief When the handshake is given up. */
	u64 half_end;

	/** @internal @brief Its place in the ones that can have something to send. */
	QuicEntryLink ready;
	/** @internal @brief The datagrams of its turn. */
	unsigned int turn;
	/** @internal @brief Its place in the handshakes, in the ones that work or in the ones that ended. */
	QuicEntryLink group;

	/** @internal @brief Its place in the heap of times, plus 1; 0 when it is not there. */
	size_t place;
	/** @internal @brief Its time. */
	u64 time;

	/** @internal @brief The close that is said again, NULL when the client is the one that closed. */
	u8 *close;
	/** @internal @brief The bytes of #close. */
	size_t close_length;
	/** @internal @brief The datagrams that came after the end. */
	u64 close_count;
	/** @internal @brief Their bytes. */
	u64 close_received;
	/** @internal @brief The bytes of the answers. */
	u64 close_sent;
	/** @internal @brief One must be sent. */
	bool close_due;

} QuicEntry;

/** @internal @brief An answer to a datagram without a connection. */
typedef struct QuicAnswer {

	/** @internal @brief Who gets it. */
	struct sockaddr_storage peer;
	/** @internal @brief The address that it leaves from. */
	struct sockaddr_storage local;
	/** @internal @brief Its bytes. */
	u8 bytes[QUIC_ENDPOINT_ANSWER_SIZE];
	/** @internal @brief How many. */
	size_t length;

} QuicAnswer;

/** @internal @brief The answers of a type, that have a limit for each second. */
typedef struct QuicAnswerLimit {

	/** @internal @brief When the second started. */
	u64 start;
	/** @internal @brief The ones since then. */
	unsigned int count;

} QuicAnswerLimit;

/** @internal @brief A hello that waits, with its bytes after it. */
typedef struct QuicHello {

	/** @internal @brief The next one of its type. */
	struct QuicHello *next;
	/** @internal @brief Its datagram, that points to #bytes. */
	Datagram datagram;
	/** @internal @brief Its bytes. */
	u8 bytes[];

} QuicHello;

/** @internal @brief The hellos of a type that wait, in their order. */
typedef struct QuicHellos {

	/** @internal @brief The first one. */
	QuicHello *first;
	/** @internal @brief The last one. */
	QuicHello *last;

} QuicHellos;

/** @internal @brief The connections of a thread; it does not know its sockets. Only its thread uses it. */
typedef struct QuicEndpoint {

	/** @internal @brief How it works. */
	QuicEndpointSettings settings;
	/** @internal @brief What each connection lets. */
	QuicParameters parameters;
	/** @internal @brief No more connections are taken. */
	bool closing;
	/** @internal @brief The last time that the caller gave. */
	u64 now;

	/** @internal @brief The ids, by their hash. */
	QuicEntryKey **table;
	/** @internal @brief The places of #table, a power of two. */
	size_t table_size;
	/** @internal @brief The ids of the table. */
	size_t table_count;

	/** @internal @brief The connections whose handshake did not end. */
	QuicEntryList half;
	/** @internal @brief How many of them proved their address with a Retry. */
	size_t half_proved;
	/** @internal @brief The connections. */
	QuicEntryList live;
	/** @internal @brief The ones that ended, the oldest one first. */
	QuicEntryList closed;
	/** @internal @brief The ones that can have something to send. */
	QuicEntryList ready;

	/** @internal @brief The entries by their time: the first one is the next. */
	QuicEntry **heap;
	/** @internal @brief The places of #heap; each entry has its own. */
	size_t heap_size;
	/** @internal @brief How many. */
	size_t heap_count;

	/** @internal @brief The answers that wait. */
	QuicAnswer *answers;
	/** @internal @brief The first one. */
	size_t answers_start;
	/** @internal @brief How many. */
	size_t answers_count;
	/** @internal @brief The hellos of the clients that proved their address, that go first. */
	QuicHellos hellos_proved;
	/** @internal @brief The other ones. */
	QuicHellos hellos;
	/** @internal @brief How many wait, of the two. */
	size_t hellos_count;
	/** @internal @brief The ones that had no place. */
	u64 hellos_dropped;
	/** @internal @brief The first packets that did not open, of clients that have no connection. */
	u64 hellos_unopened;
	/** @internal @brief The handshakes that failed in this second. */
	QuicAnswerLimit failed;
	/** @internal @brief The limits of the version negotiations. */
	QuicAnswerLimit negotiations[QUIC_ENDPOINT_ANSWERS_PARTS];
	/** @internal @brief The limits of the closes. */
	QuicAnswerLimit closes[QUIC_ENDPOINT_ANSWERS_PARTS];
	/** @internal @brief The limits of the stateless resets. */
	QuicAnswerLimit resets[QUIC_ENDPOINT_ANSWERS_PARTS];

} QuicEndpoint;

/** @internal @brief Makes an endpoint. @return the endpoint, NULL without memory or without QUIC in the provider */
CERVER_PRIVATE QuicEndpoint *quic_endpoint_create (const QuicEndpointSettings *settings);

/** @internal @brief Deletes an endpoint with its connections, without a word to their peers; it can be NULL. */
CERVER_PRIVATE void quic_endpoint_delete (void *endpoint_ptr);

/** @internal @brief Gives a datagram to its connection, or answers it. @param[in,out] datagram it is opened in its place */
CERVER_PRIVATE QuicEndpointResult quic_endpoint_receive (QuicEndpoint *endpoint, Datagram *datagram, const u64 now);

/** @internal @brief Whether quic_endpoint_greet () would take a hello now: with all the answers in use it waits for them. */
CERVER_PRIVATE bool quic_endpoint_can_greet (const QuicEndpoint *endpoint);

/** @internal @brief Takes the first hello that waits. @return false without one, or when the answers have to be sent first */
CERVER_PRIVATE bool quic_endpoint_greet (QuicEndpoint *endpoint, const u64 now);

/** @internal @brief The next datagram of any connection. It is called until it has none: one that waits for it has no clock. @param[in] size the room of its bytes @return false without one */
CERVER_PRIVATE bool quic_endpoint_send (QuicEndpoint *endpoint, Datagram *datagram, const size_t size, const u64 now);

/** @internal @brief When quic_endpoint_expire () must be called, #QUIC_TIME_NEVER without a reason. */
CERVER_PRIVATE u64 quic_endpoint_deadline (const QuicEndpoint *endpoint);

/** @internal @brief Does what its time came. */
CERVER_PRIVATE void quic_endpoint_expire (QuicEndpoint *endpoint, const u64 now);

/** @internal @brief The owner wrote in a stream, or closed the connection, out of its methods. */
CERVER_PRIVATE void quic_endpoint_wake (QuicEndpoint *endpoint, const QuicConnection *connection);

/** @internal @brief No more connections are taken, and the ones that are there are closed; it is said once. */
CERVER_PRIVATE void quic_endpoint_close (QuicEndpoint *endpoint);

#pragma endregion

#pragma region server

/** @internal @brief The sockets of QUIC of some loops, with an endpoint in each one. */
typedef struct QuicServer QuicServer;

/** @internal @brief How a server of QUIC works. */
typedef struct QuicServerSettings {

	/** @internal @brief The address, with the port 0 the kernel chooses one. */
	const struct sockaddr_storage *address;
	/** @internal @brief The context of TLS, with its ALPN; it lives more than the server. */
	CryptoTlsContext *context;
	/** @internal @brief Gives the one of each connection instead, with a reference; in the thread of any loop. */
	CryptoTlsContext *(*context_get) (void *owner);
	void *context_owner;
	/** @internal @brief The only protocol of ALPN of the connections, NULL for the ones of the context; it lives more. */
	const char *protocol;
	/** @internal @brief What each connection lets; it is copied. */
	const QuicParameters *parameters;
	/** @internal @brief Who uses the connections, in the thread of the loop of each one; it is copied. */
	QuicOwner owner;
	/** @internal @brief The first argument of #QuicOwner opened for each loop, NULL for none. */
	void *const *owners;
	/** @internal @brief The most connections of each loop, 0 without a limit. */
	size_t connections_max;
	/** @internal @brief Every client proves its address first, and not only when many wait. */
	bool retries;
	/** @internal @brief The kernel does not choose the loop of each datagram, for the tests: they go through the mailboxes. */
	bool unfiltered;
	/** @internal @brief The copies of other loops that wait for each one, 0 for the default. */
	unsigned int forwarded;

} QuicServerSettings;

/** @internal @brief What a loop of a server did. */
typedef struct QuicServerStats {

	/** @internal @brief Its socket. */
	DatagramStats socket;
	/** @internal @brief The hellos that had no place. */
	u64 hellos_dropped;
	/** @internal @brief The first packets that did not open. */
	u64 hellos_unopened;
	/** @internal @brief The times that its precise clock could not be armed: the one of its source was. */
	u64 clocks_failed;

} QuicServerStats;

/**
 * @internal
 * @brief Starts QUIC in some loops that share an address.
 *
 * @param[in] loops the loops, that end together, in their order @param[in] n_loops 255 at most
 * @return the server, NULL on error; its connections end with their loops
 * @threadsafety Any thread, while the memory of the loops is valid.
 */
CERVER_PRIVATE QuicServer *quic_server_create (
	EventLoop *const *loops, const unsigned int n_loops, const QuicServerSettings *settings
);

/** @internal @brief The address of a server, with the port that it got. */
CERVER_PRIVATE const struct sockaddr_storage *quic_server_address (const QuicServer *server);

/** @internal @brief Whether the kernel chooses the loop of each datagram. */
CERVER_PRIVATE bool quic_server_is_filtered (const QuicServer *server);

/** @internal @brief The owner wrote in a stream, or closed the connection, out of its methods: it is seen in the next step of the loop. @threadsafety The thread of its loop. */
CERVER_PRIVATE void quic_server_wake (QuicServer *server, const unsigned int loop, const QuicConnection *connection);

/** @internal @brief What a loop did. @threadsafety Any thread. */
CERVER_PRIVATE void quic_server_stats (const QuicServer *server, const unsigned int loop, QuicServerStats *stats);

/** @internal @brief The loop of a datagram, as the filter of the kernel says it (DatagramRoute). */
CERVER_PRIVATE int quic_server_route (const u8 *data, const size_t length, const unsigned int n_loops);

/** @internal @brief Whether nothing of the server is in its loops: it can be deleted. @threadsafety Any thread. */
CERVER_PRIVATE bool quic_server_is_removed (const QuicServer *server);

/** @internal @brief Releases a server that left its loops. @return 0 on success, 1 when it did not leave them */
CERVER_PRIVATE u8 quic_server_delete (QuicServer *server);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
