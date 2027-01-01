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

#ifdef __cplusplus
}
#endif

#endif
