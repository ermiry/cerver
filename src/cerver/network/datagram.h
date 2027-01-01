/**
 * @file network/datagram.h
 * @internal
 * @brief The datagrams of the event loops: a socket of UDP as a source of a loop, that reads and sends in batches;
 * never installed.
 *
 * The methods that the tests use are exported (#CERVER_PRIVATE), the rest are hidden.
 */

#ifndef _CERVER_NETWORK_DATAGRAM_H_
#define _CERVER_NETWORK_DATAGRAM_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @defgroup network_datagram Datagrams
 * @brief A socket of UDP in a loop: its datagrams arrive in batches to the method of its owner, in the thread of
 * the loop, each one with the address of who sent it, the local one that received it and its ECN bits.
 * @{
 */

/** @internal @brief The datagrams that a socket reads or sends with one call to the kernel, by default. @since 3.0b-52 */
#define DATAGRAM_BATCH_DEFAULT				(1u << 6)

/** @internal @brief The most datagrams of a batch. @since 3.0b-52 */
#define DATAGRAM_BATCH_MOST					(1u << 10)

/** @internal @brief The bytes of the largest datagram that a socket reads, by default. @since 3.0b-52 */
#define DATAGRAM_SIZE_DEFAULT				((size_t) 1 << 11)

/** @internal @brief The bytes of the largest datagram of UDP. @since 3.0b-52 */
#define DATAGRAM_SIZE_MOST					((size_t) 65535)

/** @internal @brief The batches that a socket reads at most each time that it can be read, by default. @since 3.0b-52 */
#define DATAGRAM_READS_DEFAULT				(1u << 2)

/** @internal @brief The bits of ECN of the traffic class of a datagram. @since 3.0b-52 */
#define DATAGRAM_ECN_MASK					0x03

/** @internal @brief A datagram: one that was received, or one to send. @since 3.0b-52 */
typedef struct Datagram {

	/** @internal @brief The address of who sent it, or of who it is sent to. */
	struct sockaddr_storage peer;
	/**
	 * @internal
	 * @brief The local address that received it: its answer leaves from it. With the family AF_UNSPEC the kernel
	 * did not tell it, or chooses it for one that is sent.
	 */
	struct sockaddr_storage local;
	/** @internal @brief Its bytes; the ones of a datagram that was received can be changed in their place. */
	u8 *data;
	/** @internal @brief The length of #data. */
	size_t length;
	/** @internal @brief The two bits of ECN of its IP header. */
	u8 ecn;

} Datagram;

/**
 * @internal
 * @brief Called with the datagrams that a socket received, by the thread of its loop.
 *
 * @param[in] owner the owner of the socket
 * @param[in,out] datagrams the datagrams, valid with their bytes until the method returns
 * @param[in] count how many they are, never 0
 * @param[in] now the nanoseconds of CLOCK_MONOTONIC when they were read (event_clock_nanoseconds ())
 * @since 3.0b-52
 */
typedef void (*DatagramReceived) (void *owner, Datagram *datagrams, const size_t count, const u64 now);

/**
 * @internal
 * @brief Called when a socket that did not take all the datagrams of a send can be written again, by the thread
 * of its loop.
 *
 * @param[in] owner the owner of the socket
 * @since 3.0b-52
 */
typedef void (*DatagramWritable) (void *owner);

/** @internal @brief How a socket of datagrams works, 0 for the default of each size. @since 3.0b-52 */
typedef struct DatagramSettings {

	/** @internal @brief Gets what the socket receives, never NULL. */
	DatagramReceived received;
	/** @internal @brief Told when the socket can be written again, it can be NULL. */
	DatagramWritable writable;
	/** @internal @brief The datagrams of a batch, #DATAGRAM_BATCH_MOST at most. */
	unsigned int batch;
	/** @internal @brief The bytes of the largest datagram that is read: a larger one is dropped and counted. */
	size_t size;
	/** @internal @brief The batches that are read at most before the loop goes on with its other sockets. */
	unsigned int reads;

} DatagramSettings;

/** @internal @brief What a socket of datagrams has done. @since 3.0b-52 */
typedef struct DatagramStats {

	/** @internal @brief The datagrams that its owner received. */
	u64 received;
	/** @internal @brief The ones that were dropped because they were larger than what the socket reads. */
	u64 truncated;
	/** @internal @brief The reads that failed. */
	u64 errors;
	/** @internal @brief The datagrams that the kernel took. */
	u64 sent;
	/** @internal @brief The ones that the kernel refused: too large, or without a route. */
	u64 refused;
	/** @internal @brief The sends that the kernel did not take whole: the socket waited to be written. */
	u64 blocked;

} DatagramStats;

/** @internal @brief A socket of datagrams of a loop. @since 3.0b-52 */
typedef struct DatagramSocket DatagramSocket;

/**
 * @internal
 * @brief Creates a socket of UDP that is bound to an address, with SO_REUSEPORT, and gives it to a loop: it
 * tells the local address and the ECN bits of what it receives, and what it sends is never fragmented.
 *
 * @param[in,out] loop the loop, it counts the socket as one of its sources
 * @param[in] address the address to bind, of AF_INET or AF_INET6; with the port 0 the kernel chooses one
 * (datagram_socket_address ())
 * @param[in] settings how it works
 * @param[in] owner passed to its methods
 * @return the socket, NULL on error or for a loop that ends
 * @threadsafety Any thread, while the memory of the loop is valid.
 * @since 3.0b-52
 */
CERVER_PRIVATE DatagramSocket *datagram_socket_create (
	EventLoop *loop, const struct sockaddr_storage *address, const DatagramSettings *settings, void *owner
);

/**
 * @internal
 * @brief Returns the address that a socket is bound to, with the port that it got.
 *
 * @param[in] socket the socket
 * @return the address, NULL for a NULL socket
 * @since 3.0b-52
 */
CERVER_PRIVATE const struct sockaddr_storage *datagram_socket_address (const DatagramSocket *socket);

/**
 * @internal
 * @brief Sends datagrams, without waiting and without keeping any of them.
 *
 * @param[in,out] socket the socket
 * @param[in] datagrams the datagrams: each one leaves from its local address when it has one, with its ECN bits
 * @param[in] count how many they are
 * @return the ones that left, in their order; less than count when the socket is full: the rest are still of who
 * sends, that is told when the socket can be written again (DatagramWritable). One that the kernel refuses counts
 * as one that left and is dropped (DatagramStats::refused): it does not stop the ones after it
 * @threadsafety The thread of the loop.
 * @since 3.0b-52
 */
CERVER_PRIVATE size_t datagram_socket_send (DatagramSocket *socket, const Datagram *datagrams, const size_t count);

/**
 * @internal
 * @brief Closes a socket: it receives and sends nothing more and it stops counting for its loop, now or when
 * its operations ended. The loop that ends closes its sockets.
 *
 * @param[in,out] socket the socket
 * @threadsafety The thread of the loop. Its method that receives can call it: the socket leaves its loop after
 * that method returns, never inside it.
 * @since 3.0b-52
 */
CERVER_PRIVATE void datagram_socket_close (DatagramSocket *socket);

/**
 * @internal
 * @brief Whether a socket left its loop: it can be deleted.
 *
 * @param[in] socket the socket
 * @return true once it was closed and it does not count for its loop
 * @threadsafety Any thread.
 * @since 3.0b-52
 */
CERVER_PRIVATE bool datagram_socket_is_removed (const DatagramSocket *socket);

/**
 * @internal
 * @brief Copies what a socket has done.
 *
 * @param[in] socket the socket
 * @param[out] stats its counters, all 0 for a NULL socket
 * @threadsafety Any thread.
 * @since 3.0b-52
 */
CERVER_PRIVATE void datagram_socket_stats (const DatagramSocket *socket, DatagramStats *stats);

/**
 * @internal
 * @brief Releases a socket that left its loop.
 *
 * @param[in] socket the socket
 * @return 0 on success, 1 when it still counts for its loop: it is not released
 * @since 3.0b-52
 */
CERVER_PRIVATE unsigned int datagram_socket_delete (DatagramSocket *socket);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
