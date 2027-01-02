/**
 * @file network/internal.h
 * @internal
 * @brief The sends that another thread can cancel, and what the UDP peers share with the clients, never exported by
 * libcerver.so.
 */

#ifndef _CERVER_NETWORK_INTERNAL_H_
#define _CERVER_NETWORK_INTERNAL_H_

#include <pthread.h>

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _Client;
struct _Connection;
struct _Socket;

/**
 * @internal
 * @brief The bytes that a socket still has to send, or that the other end did not acknowledge.
 *
 * @param[in] sock_fd the file descriptor of a socket of TCP
 * @return the bytes, -1 on error
 */
CERVER_HIDDEN int socket_get_queued (const int sock_fd);

/**
 * @internal
 * @brief The bytes that the other end acknowledges at least between two calls of socket_still_receives ().
 */
#define SOCKET_RECEIVES_MIN_SIZE		(1 << 14)

/**
 * @internal
 * @brief If the other end still receives what the socket had: it is called once in each wait of the caller.
 *
 * What the socket has is at most its send buffer, and each call that returns true after the first one takes
 * #SOCKET_RECEIVES_MIN_SIZE bytes of it, so the calls that return true have an end.
 *
 * @param[in] sock_fd the file descriptor of a socket of TCP
 * @param[in,out] before what the socket had in the last call, 0 for the first one, that only needs something pending
 * @return false when nothing is pending, or when too little of it was acknowledged since the last call
 */
CERVER_HIDDEN bool socket_still_receives (const int sock_fd, int *before);

/**
 * @internal
 * @brief Waits until a full socket can be written again, its deadline ends or another thread sets a flag.
 *
 * The flag only ends the wait of a socket that is still full: the client of any other one is reading.
 *
 * @param[in] sock_fd the socket
 * @param[in] deadline the deadline, it must not be NULL
 * @param[in] cancelled the flag, set with an atomic store; it can be NULL
 * @return true when it can be written
 */
CERVER_HIDDEN bool socket_wait_writable_or_cancelled (
	const int sock_fd, const struct timespec *deadline, const bool *cancelled
);

/**
 * @internal
 * @brief Works as socket_wait_writable_or_cancelled (), while the peer takes some bytes every idle milliseconds.
 *
 * @param[in] sock_fd the socket
 * @param[in] idle the milliseconds, 0 to wait until the deadline
 * @param[in] deadline the deadline of the whole wait, it must not be NULL
 * @param[in] cancelled the flag, set with an atomic store; it can be NULL
 * @return true when it can be written
 */
CERVER_HIDDEN bool socket_wait_writable_idle (
	const int sock_fd, const u32 idle, const struct timespec *deadline, const bool *cancelled
);

/**
 * @internal
 * @brief Someone that looks at the waits of a thread for a full socket, and can end them.
 *
 * A thread sets one for the sends that share a deadline: while it waits for its client in one of them, its watch is
 * asked before each part of the wait, and told when the wait ends. The wait is ended by the thread that waits, never
 * from another one.
 */
typedef struct SocketWaitWatch {

	/** @brief The deadline of the sends that are watched: the waits with any other one are not. */
	const struct timespec *deadline;

	/**
	 * @brief Called before each part of a wait; true ends the wait, as a deadline that passed. A watch that finds in
	 * the first one that the wait is not its own sets its #deadline to NULL, and it is not called for it any more.
	 */
	bool (*tick) (struct SocketWaitWatch *watch, const int sock_fd);

	/** @brief Called once when a wait that was asked about ends, however it ended. */
	void (*leave) (struct SocketWaitWatch *watch);

	/** @brief The bytes that the sends with that deadline gave to the kernel, or to the TLS of the connection. */
	u64 written;

	/** @brief The bytes that the TLS of the connection kept in its last wait: the kernel did not take them. */
	u64 kept;

} SocketWaitWatch;

/**
 * @internal
 * @brief Sets the watch of the waits of the thread that calls, NULL for none.
 *
 * @param[in] watch the watch, that must outlive the waits of the thread; it is never released here
 */
CERVER_HIDDEN void socket_wait_watch_set (SocketWaitWatch *watch);

/**
 * @internal
 * @brief Counts bytes that the thread that calls sent with a deadline, for its watch: nothing without one.
 *
 * @param[in] deadline the deadline of the send
 * @param[in] written the bytes
 */
CERVER_HIDDEN void socket_wait_watch_written (const struct timespec *deadline, const size_t written);

/**
 * @internal
 * @brief Says what the TLS of a connection keeps before a wait of the thread that calls, for its watch.
 *
 * @param[in] deadline the deadline of the wait
 * @param[in] kept the bytes
 */
CERVER_HIDDEN void socket_wait_watch_kept (const struct timespec *deadline, const size_t kept);

/**
 * @internal
 * @brief How a thread renews one deadline of its sends when it passes: socket_deadline_remaining () asks it.
 */
typedef struct SocketDeadlineRenew {

	/** @brief The deadline that can be renewed: any other one is never asked about. */
	const struct timespec *deadline;

	/**
	 * @brief Called each time that what is left of #deadline is asked, with whether it passed. True means that it was
	 * written again and has time left. It can be called while a mutex is held: it must not log or take another one.
	 */
	bool (*renew) (struct SocketDeadlineRenew *renew, const bool passed);

} SocketDeadlineRenew;

/**
 * @internal
 * @brief Sets how the thread that calls renews one deadline of its sends, NULL for none.
 *
 * @param[in] renew it must outlive the waits of the thread; it is never released here
 */
CERVER_HIDDEN void socket_deadline_renew_set (SocketDeadlineRenew *renew);

/**
 * @internal
 * @brief Waits for the write mutex of a socket a moment, and takes it as soon as another thread leaves it. A system
 * that can not wait like that does not wait.
 *
 * @param[in] mutex the write mutex
 * @param[in] milliseconds the most time that it waits
 * @return true with the mutex locked
 * @since 2.5
 */
CERVER_HIDDEN bool socket_send_lock_moment (pthread_mutex_t *mutex, const unsigned int milliseconds);

/** @internal @brief The state of a file that is sent with sendfile (), that has no MSG_DONTWAIT. */
typedef struct SocketFileSend {

	/** @brief The socket. */
	int sock_fd;

	/** @brief The milliseconds that the peer has to take some bytes, 0 for only the deadline. */
	u32 idle;

	/** @brief The calls to sendfile () can wait: each one has a limit of time and of bytes. */
	bool blocking;

	/** @brief #timeout has the send timeout that the socket gets back at the end. */
	bool restore;

	/** @brief The send timeout of the socket before the file. */
	struct timeval timeout;

} SocketFileSend;

/**
 * @internal
 * @brief Starts to send a file: keeps the send timeout of its socket if it is a blocking one.
 *
 * @param[out] send the state, socket_file_send_end () ends it
 * @param[in] sock_fd the socket
 * @param[in] idle the milliseconds that the peer has to take some bytes, 0 for only the deadline
 */
CERVER_HIDDEN void socket_file_send_start (SocketFileSend *send, const int sock_fd, const u32 idle);

/**
 * @internal
 * @brief Returns how many bytes the next sendfile () can send without waiting for a client that does not read.
 *
 * Waits until a blocking socket can be written, and limits its send timeout to what is left of the deadline.
 *
 * @param[in] send the state
 * @param[in] deadline the deadline, it must not be NULL
 * @param[in] cancelled the flag of another thread, set with an atomic store; it can be NULL
 * @param[in] pending the bytes that are left
 * @return the bytes, 0 when the deadline ended or the flag was set
 */
CERVER_HIDDEN size_t socket_file_send_ready (
	const SocketFileSend *send,
	const struct timespec *deadline, const bool *cancelled, const size_t pending
);

/**
 * @internal
 * @brief Gives its send timeout back to the socket.
 *
 * @param[in] send the state
 */
CERVER_HIDDEN void socket_file_send_end (const SocketFileSend *send);

/**
 * @internal
 * @brief Works as socket_send_vector_until (), until another thread sets a flag.
 *
 * The flag is only read when the socket is full: then the send fails like when its deadline ends (EAGAIN), at most 250
 * milliseconds after the flag was set.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in,out] parts the parts, modified to skip what was sent
 * @param[in] n_parts the number of parts
 * @param[in] flags the flags of sendmsg ()
 * @param[in] deadline the deadline
 * @param[in] cancelled the flag, set with an atomic store; it can be NULL
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, it can be NULL
 * @retval 0 every part was sent
 * @retval 1 on error
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_HIDDEN u8 socket_send_vector_until_cancelled (
	const struct _Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const struct timespec *deadline, const bool *cancelled,
	size_t *sent, int *error
);

/**
 * @internal
 * @brief Works as socket_send_file_until (), until another thread sets a flag, like in
 * socket_send_vector_until_cancelled ().
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in] file_fd the file
 * @param[in,out] offset where the file starts, NULL for its current offset
 * @param[in] size the bytes to send
 * @param[in] deadline the deadline
 * @param[in] cancelled the flag, set with an atomic store; it can be NULL
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, it can be NULL
 * @retval 0 every byte was sent
 * @retval 1 on error, or the file ended before
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_HIDDEN u8 socket_send_file_until_cancelled (
	const struct _Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const struct timespec *deadline, const bool *cancelled,
	size_t *sent, int *error
);

/**
 * @internal
 * @brief Asks the receive loop of an UDP cerver to remove every peer of a client, that is deleted with the last one.
 *
 * Only that thread changes the peers, and it can be using the client: it removes them after the datagram that it
 * handles, or when its poll ends.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client
 * @return true if they will be removed, false when the client is not the one of a peer
 * @threadsafety Safe from any thread.
 */
CERVER_HIDDEN bool udp_client_drop (struct _Cerver *cerver, struct _Client *client);

/**
 * @internal
 * @brief Asks the receive loop of an UDP cerver to remove the peer of a connection, that uses it until then.
 *
 * @param[in,out] cerver the cerver
 * @param[in,out] client the client
 * @param[in,out] connection the connection
 * @return true if it was asked, false if the cerver is not an UDP one or the client does not have the connection
 */
CERVER_HIDDEN bool udp_connection_drop (
	struct _Cerver *cerver, struct _Client *client, struct _Connection *connection
);

#ifdef __cplusplus
}
#endif

#endif
