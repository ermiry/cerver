/**
 * @file packets/internal.h
 * @internal
 * @brief The protocol of the process and the methods that the parts of the packets share, never exported by
 * libcerver.so.
 */

#ifndef _CERVER_PACKETS_INTERNAL_H_
#define _CERVER_PACKETS_INTERNAL_H_

#include <stddef.h>

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/packets/header.h"
#include "cerver/packets/packets.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief The protocol id of the packets of the process, set with packets_set_protocol_id (). */
CERVER_HIDDEN ProtocolID protocol_id;
/** @internal @brief The protocol version of the packets of the process, set with packets_set_protocol_version (). */
CERVER_HIDDEN ProtocolVersion protocol_version;

/**
 * @internal
 * @brief Initializes a header with its values and the local protocol.
 *
 * It is zeroed first, so headers can be compared and copied as a whole.
 *
 * @param[out] header the header, it must not be NULL
 * @param[in] packet_type the packet type
 * @param[in] packet_size the total size of the packet (header and data)
 * @param[in] req_type the request type
 */
CERVER_HIDDEN void packet_header_init (
	PacketHeader *header,
	const PacketType packet_type,
	const size_t packet_size,
	const u32 req_type
);

/**
 * @internal
 * @brief A TCP connection that gets a packet without the lock that protects it: it can end while it is sent.
 */
struct _PacketTarget {

	/** @internal @brief The socket of the connection, with a reference. */
	struct _Socket *socket;
	/** @internal @brief The seconds that the send can wait, the send_timeout of the connection. */
	time_t send_timeout;

	/** @internal @brief The bytes that were sent. */
	size_t sent;
	/** @internal @brief The packet could not be sent. */
	bool failed;

};

/** @internal @brief A connection that gets a packet without its lock, see struct _PacketTarget. */
typedef struct _PacketTarget PacketTarget;

/**
 * @internal
 * @brief Works as packet_send_to (), but it does not wait after a deadline: neither for the socket to take the packet,
 * nor for another thread that sends to the connection.
 *
 * @param[in] packet the packet
 * @param[in] deadline the deadline (CLOCK_MONOTONIC), many sends can share it: with one that expired the packet is
 * sent when the connection takes it at once
 * @param[in,out] cerver the cerver, it can be NULL
 * @param[in,out] client the client, it can be NULL
 * @param[in,out] connection the connection
 * @return 0 on success, 1 on error
 * @note A connection that took only a part of the packet is shut down.
 */
CERVER_HIDDEN u8 packet_send_to_until (
	const Packet *packet, const struct timespec *deadline,
	struct _Cerver *cerver, struct _Client *client, struct _Connection *connection
);

/**
 * @internal
 * @brief Sends a packet to a target, and counts it in the stats of the cerver and of the lobby.
 *
 * @param[in] packet the packet
 * @param[in,out] target the target, it gets the result
 * @param[in] flags the flags of the send
 * @param[in,out] cerver the cerver, it can be NULL
 * @param[in,out] lobby the lobby, it can be NULL
 */
CERVER_HIDDEN void packet_target_send (
	const Packet *packet, PacketTarget *target, const int flags,
	struct _Cerver *cerver, struct _Lobby *lobby
);

/**
 * @internal
 * @brief Counts a packet that was sent to a target in the stats of its client and of its connection.
 *
 * @param[in] packet the packet
 * @param[in] target the target
 * @param[in,out] client the client
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void packet_target_count (
	const Packet *packet, const PacketTarget *target,
	struct _Client *client, struct _Connection *connection
);

#ifdef __cplusplus
}
#endif

#endif
