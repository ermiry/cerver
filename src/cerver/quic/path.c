#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/crypto/random.h"

#include "cerver/network/datagram.h"

#include "cerver/quic/internal.h"

// an address that did not prove who it is gets at most these times what came from it (RFC 9000 section 8.1)
#define QUIC_PATH_AMPLIFICATION				3

// 127.0.0.0/8 and 169.254.0.0/16
#define QUIC_PATH_LOOPBACK_NET				0x7f000000
#define QUIC_PATH_LOOPBACK_MASK				0xff000000
#define QUIC_PATH_LINK_NET					0xa9fe0000
#define QUIC_PATH_LINK_MASK					0xffff0000
// 0.0.0.0/8: a system can take it as itself
#define QUIC_PATH_THIS_NET					0x00000000
#define QUIC_PATH_THIS_MASK					0xff000000

// where an address of version 4 is inside one of version 6
#define QUIC_PATH_MAPPED_OFFSET				12
// the bytes of an address of version 6 that are of its network
#define QUIC_PATH_SITE_SIZE					8
// what its number starts with, and what it is multiplied by
#define QUIC_PATH_SITE_START				2166136261U
#define QUIC_PATH_SITE_PRIME				16777619U

// a datagram with this many bytes left has room for a packet with only a frame of a path
#define QUIC_PATH_ROOM_MIN					64

#pragma region addresses

static bool quic_address_same_host (const struct sockaddr_storage *first, const struct sockaddr_storage *second) {

	bool same = (first->ss_family == second->ss_family);

	if (same && (first->ss_family == AF_INET)) {
		same = ((const struct sockaddr_in *) first)->sin_addr.s_addr == ((const struct sockaddr_in *) second)->sin_addr.s_addr;
	}

	else if (same && (first->ss_family == AF_INET6)) {
		const struct sockaddr_in6 *one = (const struct sockaddr_in6 *) first;
		const struct sockaddr_in6 *other = (const struct sockaddr_in6 *) second;

		same = (one->sin6_scope_id == other->sin6_scope_id)
			&& !memcmp (&one->sin6_addr, &other->sin6_addr, sizeof (struct in6_addr));
	}

	return same;

}

bool quic_address_same_site (const struct sockaddr_storage *first, const struct sockaddr_storage *second) {

	bool same = quic_address_same_host (first, second);

	if (!same && (first->ss_family == AF_INET6) && (second->ss_family == AF_INET6)) {
		const struct in6_addr *one = &((const struct sockaddr_in6 *) first)->sin6_addr;
		const struct in6_addr *other = &((const struct sockaddr_in6 *) second)->sin6_addr;

		// the ones of version 4 have the same first bytes, and each one is another client
		same = !IN6_IS_ADDR_V4MAPPED (one) && !memcmp (one->s6_addr, other->s6_addr, QUIC_PATH_SITE_SIZE);
	}

	return same;

}

unsigned int quic_address_site (const struct sockaddr_storage *address) {

	const u8 *bytes = NULL;
	size_t size = sizeof (struct in_addr);

	if (address->ss_family == AF_INET6) {
		const struct in6_addr *host = &((const struct sockaddr_in6 *) address)->sin6_addr;
		const bool mapped = IN6_IS_ADDR_V4MAPPED (host);

		bytes = mapped ? (host->s6_addr + sizeof (struct in6_addr) - sizeof (struct in_addr)) : host->s6_addr;
		if (!mapped) size = QUIC_PATH_SITE_SIZE;
	}

	else bytes = (const u8 *) &((const struct sockaddr_in *) address)->sin_addr;

	// FNV-1a
	u32 site = QUIC_PATH_SITE_START;
	for (size_t i = 0; i < size; i++) site = (site ^ bytes[i]) * QUIC_PATH_SITE_PRIME;

	return site;

}

static in_port_t quic_address_port (const struct sockaddr_storage *address) {

	in_port_t port = 0;

	if (address->ss_family == AF_INET) port = ((const struct sockaddr_in *) address)->sin_port;
	else if (address->ss_family == AF_INET6) port = ((const struct sockaddr_in6 *) address)->sin6_port;

	return port;

}

bool quic_address_equal (const struct sockaddr_storage *first, const struct sockaddr_storage *second) {

	return quic_address_same_host (first, second) && (quic_address_port (first) == quic_address_port (second));

}

static bool quic_address_4_is_inner (const u32 address) {

	return ((address & QUIC_PATH_LOOPBACK_MASK) == QUIC_PATH_LOOPBACK_NET)
		|| ((address & QUIC_PATH_LINK_MASK) == QUIC_PATH_LINK_NET)
		|| ((address & QUIC_PATH_THIS_MASK) == QUIC_PATH_THIS_NET);

}

// an address of the same machine or of its link: services without a password can be there (RFC 9000 section 21.5.6)
bool quic_address_is_inner (const struct sockaddr_storage *address) {

	bool inner = false;

	if (address->ss_family == AF_INET) {
		inner = quic_address_4_is_inner (ntohl (((const struct sockaddr_in *) address)->sin_addr.s_addr));
	}

	else if (address->ss_family == AF_INET6) {
		const struct in6_addr *bytes = &((const struct sockaddr_in6 *) address)->sin6_addr;

		if (IN6_IS_ADDR_V4MAPPED (bytes)) {
			u32 mapped = 0;
			(void) memcpy (&mapped, bytes->s6_addr + QUIC_PATH_MAPPED_OFFSET, sizeof (mapped));
			inner = quic_address_4_is_inner (ntohl (mapped));
		}

		else inner = IN6_IS_ADDR_UNSPECIFIED (bytes) || IN6_IS_ADDR_LOOPBACK (bytes) || IN6_IS_ADDR_LINKLOCAL (bytes);
	}

	return inner;

}

#pragma endregion

#pragma region path

void quic_path_init (
	QuicPath *path, const struct sockaddr_storage *peer, const struct sockaddr_storage *local, const bool valid
) {

	(void) memset (path, 0, sizeof (QuicPath));

	path->used = true;
	path->state = valid ? QUIC_PATH_STATE_VALID : QUIC_PATH_STATE_UNKNOWN;
	path->peer = *peer;
	path->local = *local;

}

size_t quic_path_room (const QuicPath *path, const size_t size) {

	size_t room = size;

	if (path->state != QUIC_PATH_STATE_VALID) {
		const u64 limit = path->received * QUIC_PATH_AMPLIFICATION;
		const u64 left = (limit > path->sent) ? (limit - path->sent) : 0;

		if (left < room) room = (size_t) left;
	}

	return room;

}

bool quic_path_has_room (const QuicPath *path, const size_t size) {

	return path->has_id && (quic_path_room (path, size) == size);

}

void quic_path_challenge (QuicPath *path, const u64 now, const u64 timeout) {

	path->validating = true;
	path->challenge_due = true;
	path->challenge_count = 0;
	path->challenge_time = QUIC_TIME_NEVER;
	path->challenge_end = now + (QUIC_TIMEOUTS_LONG * timeout);

}

bool quic_path_answered (QuicPath *path, const u8 *data) {

	bool found = false;

	const unsigned int count = (path->challenge_count < QUIC_PATH_CHALLENGES_MAX)
		? path->challenge_count : QUIC_PATH_CHALLENGES_MAX;

	for (unsigned int i = 0; path->validating && (i < count) && !found; i++) {
		found = !memcmp (path->challenges[i].data, data, QUIC_PATH_DATA_SIZE);

		if (found) {
			path->state = QUIC_PATH_STATE_VALID;
			path->validating = false;
			path->challenge_due = false;

			// a small datagram proves the address, and not that the large ones arrive (RFC 9000 section 8.2.1)
			path->small = path->challenges[i].small;
		}
	}

	return found;

}

void quic_path_asked (QuicPath *path, const u8 *data) {

	// the last ones stay
	if (path->n_answers == QUIC_PATH_CHALLENGES_MAX) {
		(void) memmove (path->answers[0], path->answers[1], (QUIC_PATH_CHALLENGES_MAX - 1) * QUIC_PATH_DATA_SIZE);
		path->n_answers -= 1;
	}

	(void) memcpy (path->answers[path->n_answers], data, QUIC_PATH_DATA_SIZE);
	path->n_answers += 1;

}

bool quic_path_waits (const QuicPath *path) {

	return path->used && path->has_id && (path->n_answers || (path->validating && path->challenge_due))
		&& (quic_path_room (path, QUIC_DATAGRAM_SIZE_MIN) >= QUIC_PATH_ROOM_MIN);

}

// every answer that waits goes in the same datagram: the peer has to send more to get more
u8 quic_path_write (QuicPath *path, QuicWriter *writer, const bool small, const u64 now, const u64 timeout) {

	u8 retval = 0;

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));

	bool written = true;
	while (path->n_answers && written) {
		frame.type = QUIC_FRAME_TYPE_PATH_RESPONSE;
		(void) memcpy (frame.as.path, path->answers[0], QUIC_PATH_DATA_SIZE);

		written = !quic_frame_write (writer, &frame);
		if (written) {
			path->n_answers -= 1;
			(void) memmove (path->answers[0], path->answers[1], path->n_answers * QUIC_PATH_DATA_SIZE);
		}
	}

	if (path->validating && path->challenge_due) {
		QuicPathChallenge *challenge = &path->challenges[path->challenge_count % QUIC_PATH_CHALLENGES_MAX];

		frame.type = QUIC_FRAME_TYPE_PATH_CHALLENGE;
		if (cerver_crypto_random_bytes (frame.as.path, QUIC_PATH_DATA_SIZE)) {
			if (!quic_frame_write (writer, &frame)) {
				(void) memcpy (challenge->data, frame.as.path, QUIC_PATH_DATA_SIZE);
				challenge->small = small;

				// each one waits more than the one before it, as an Initial does
				const unsigned int shift = (path->challenge_count < QUIC_PROBES_SHIFT_MAX) ? path->challenge_count : QUIC_PROBES_SHIFT_MAX;
				path->challenge_time = now + (timeout << shift);
				path->challenge_count += 1;
				path->challenge_due = false;
			}
		}

		else retval = 1;
	}

	return retval;

}

u64 quic_path_deadline (const QuicPath *path) {

	u64 time = QUIC_TIME_NEVER;

	if (path->used && path->validating) {
		time = path->challenge_end;
		if (!path->challenge_due && (path->challenge_time < time)) time = path->challenge_time;
	}

	return time;

}

bool quic_path_same_network (const QuicPath *path, const struct sockaddr_storage *peer) {

	return quic_address_same_host (&path->peer, peer);

}

#pragma endregion

#pragma region ecn

bool quic_path_marks (const QuicPath *path) {

	return (path->ecn == QUIC_PATH_ECN_CAPABLE)
		|| ((path->ecn == QUIC_PATH_ECN_TESTING) && (path->marked < QUIC_PATH_ECN_TESTS));

}

#pragma endregion
