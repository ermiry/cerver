/**
 * @file cerver/network/socket.h
 * @brief The socket of a connection: its references, how it is closed, and how it sends with a deadline.
 */

#ifndef _CERVER_SOCKET_H_
#define _CERVER_SOCKET_H_

#include <stdbool.h>
#include <time.h>

#include <pthread.h>
#include <sys/types.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/collections/freelist.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/handler/receive.h"

/**
 * @defgroup network_socket Socket
 * @ingroup network
 * @brief The socket of a connection.
 * @{
 */

/** @brief The deleted sockets that are kept to be reused. */
#define SOCKET_RECYCLE_LIMIT			FREELIST_RECYCLE_LIMIT (FREELIST_DEFAULT_LIMIT)

/** @brief The milliseconds of a second. */
#define SOCKET_MILLISECONDS_PER_SECOND			1000
/** @brief The microseconds of a millisecond. */
#define SOCKET_MICROSECONDS_PER_MILLISECOND		1000
/** @brief The nanoseconds of a millisecond. */
#define SOCKET_NANOSECONDS_PER_MILLISECOND		1000000
/** @brief The nanoseconds of a second. */
#define SOCKET_NANOSECONDS_PER_SECOND			1000000000L

/** @brief The least bytes that each sendfile () of a blocking socket sends. */
#define SOCKET_SEND_FILE_MIN_ROOM				4096
/** @brief Each sendfile () of a blocking socket sends at most the free space of the send buffer divided by it. */
#define SOCKET_SEND_FILE_ROOM_DIVISOR			2

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;

/**
 * @brief The socket of a connection, with its mutexes and its references.
 */
struct _Socket {

	/** @brief The fd, -1 when it is closed. */
    int sock_fd;

	/** @brief The buffer of a packet that came split in many receives. */
	char *packet_buffer;
	/** @brief The size of the packet buffer. */
	size_t packet_buffer_size;

	/** @brief Points to #read_mutex_storage, so a socket is a single allocation. */
	pthread_mutex_t *read_mutex;
	/** @brief Points to #write_mutex_storage; a sender holds it while it sends. */
	pthread_mutex_t *write_mutex;

	/** @brief The storage of the read mutex. */
	pthread_mutex_t read_mutex_storage;
	/** @brief The storage of the write mutex. */
	pthread_mutex_t write_mutex_storage;

	/**
	 * @brief Serializes the close of the fd with a shutdown from another thread, so a shutdown never reaches an fd
	 * that was closed and given to another connection.
	 */
	pthread_mutex_t close_mutex;

	/**
	 * @brief The references: the connection owns one, and every CerverReceive another one, so a receive thread can
	 * still read the socket after a handler deleted its connection.
	 */
	unsigned int references;

	/** @brief The next deleted socket that waits to be reused. */
	struct _Socket *recycle_next;

	/**
	 * @brief The TLS of the connection, NULL for a plain one: every receive and send of the socket goes through it.
	 * @since 2.1b-22
	 */
	struct _TlsConnection *tls;

	/** @brief A cerver accepted the connection of the socket, so the limit of the sends of its poll applies to it. */
	bool accepted;

	/**
	 * @brief The last send with a limit did not get #write_mutex in time: the next ones do not wait for it until one
	 * gets it. Read and written with `__atomic`.
	 */
	bool send_skipped;

	/**
	 * @brief The sends with a limit that wait for #write_mutex: the ones without a limit let them go first, as the
	 * mutex gives no turns. Read and written with `__atomic`.
	 */
	unsigned int send_waiting;

};

/** @brief The socket of a connection, see struct _Socket. */
typedef struct _Socket Socket;

/** @brief The milliseconds between two looks at the stop of the cerver, in a send that waits. */
#define SOCKET_STOP_MILLISECONDS			128

/**
 * @brief Allocates (or reuses) a socket with one reference, without an fd and without its mutex pointers.
 *
 * @return the new socket, NULL if it could not be allocated
 */
CERVER_PUBLIC Socket *socket_new (void);

/**
 * @brief Releases a reference to the socket; it is deleted (and kept to be reused) with the last one.
 *
 * The last release waits for a send of another thread to end before the socket is reused.
 *
 * @param[in] socket_ptr the socket, it can be NULL
 * @threadsafety Safe from any thread that has a reference, the count is an __atomic.
 */
CERVER_PUBLIC void socket_delete (void *socket_ptr);

/**
 * @brief Takes a new reference to the socket, that must be released with socket_delete ().
 *
 * @param[in,out] socket the socket, it can be NULL
 * @return the same socket
 * @threadsafety Safe from any thread that has a reference, the count is an __atomic.
 */
CERVER_PUBLIC Socket *socket_reference (Socket *socket);

/**
 * @brief Creates a socket without an fd, with its read and write mutexes.
 *
 * @return the new socket as a void pointer, NULL if it could not be allocated
 */
CERVER_PUBLIC void *socket_create_empty (void);

/**
 * @brief Creates a socket with an fd and its read and write mutexes.
 *
 * @param[in] fd the fd, the socket owns it from now on
 * @return the new socket, NULL if it could not be allocated
 */
CERVER_PUBLIC Socket *socket_create (int fd);

/**
 * @brief Closes the fd of the socket and sets it to -1, with the close mutex.
 *
 * It shuts the fd down first and waits for a send of another thread to end (the write mutex).
 *
 * @param[in,out] socket the socket, it can be NULL
 * @return the result of close (), 0 if the socket was NULL or already closed
 * @warning The caller must not hold the write mutex.
 */
CERVER_PUBLIC int socket_close (Socket *socket);

/**
 * @brief Closes the fd of the socket if it is open and sets the new one, with the close mutex.
 *
 * @param[in,out] socket the socket, it can be NULL
 * @param[in] fd the new fd, the socket owns it from now on
 * @warning The caller must not hold the write mutex.
 */
CERVER_PUBLIC void socket_replace (Socket *socket, const int fd);

/**
 * @brief Shuts down both ways of the fd of the socket if it is still open, with the close mutex.
 *
 * @param[in] socket the socket
 * @retval 0 the fd was shut down
 * @retval 1 the socket is NULL or closed, or shutdown () failed
 * @threadsafety Safe from any thread that has a reference to the socket.
 */
CERVER_PUBLIC u8 socket_shutdown (Socket *socket);

/**
 * @brief Ends what the socket sends: the close_notify of its TLS when it has one, and then shutdown (SHUT_WR).
 *
 * @param[in,out] socket the socket, it can be NULL
 * @note For the internal methods of cerver.
 * @since 2.1b-22
 */
CERVER_PRIVATE void socket_end_writes (Socket *socket);

/**
 * @brief Receives like recv (), through the TLS of the socket when it has one.
 *
 * @param[in,out] socket the socket
 * @param[out] buffer where the bytes are written
 * @param[in] size the size of the buffer
 * @param[in] flags the flags of recv (); with TLS only MSG_DONTWAIT is taken (see socket_peek ())
 * @return the bytes, 0 when the peer closed, -1 with errno
 * @note For the internal methods of cerver.
 * @since 2.1b-22
 */
CERVER_PRIVATE ssize_t socket_receive (Socket *socket, void *buffer, const size_t size, const int flags);

/**
 * @brief Returns whether a receive gives bytes (or the close of the peer) without waiting for the fd: with TLS a
 * record can be decrypted already while the fd is not readable, so it is asked before every poll ().
 *
 * @param[in] socket the socket
 * @return true when the poll () must not be waited; always false without TLS
 * @note For the internal methods of cerver.
 * @since 2.1b-22
 */
CERVER_PRIVATE bool socket_pending (Socket *socket);

/**
 * @brief Looks whether bytes arrived without taking them, like recv () with MSG_PEEK | MSG_DONTWAIT; with TLS
 * the records that arrived count, before they are decrypted.
 *
 * @param[in] socket the socket
 * @return 1 when something arrived, 0 when the peer closed, -1 with errno (EAGAIN when nothing arrived)
 * @note For the internal methods of cerver.
 * @since 2.1b-22
 */
CERVER_PRIVATE int socket_peek (Socket *socket);

/** @} */

/**
 * @defgroup network_send Send
 * @ingroup network
 * @brief The sends of a socket, limited by a deadline.
 * @{
 */

/**
 * @brief Sets the deadline of a send to some seconds from now (CLOCK_MONOTONIC).
 *
 * @param[out] deadline the deadline
 * @param[in] timeout the seconds, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT
 */
CERVER_PUBLIC void socket_deadline_create (
	struct timespec *deadline, const time_t timeout
);

/**
 * @brief Sets the deadline of a send to some milliseconds from now (CLOCK_MONOTONIC).
 *
 * @param[out] deadline the deadline
 * @param[in] timeout the milliseconds, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT seconds
 */
CERVER_PUBLIC void socket_deadline_create_milliseconds (
	struct timespec *deadline, const u32 timeout
);

/**
 * @brief Returns the milliseconds that are left until the deadline.
 *
 * The deadline of the sends of an HTTP response whose client keeps taking it is written again when it passes (since
 * 2.5, see http_cerver_set_send_progress ()): for that one, what is returned is what it has left after that.
 *
 * @param[in] deadline the deadline
 * @return the milliseconds, 0 if it has expired
 */
CERVER_PUBLIC int socket_deadline_remaining (const struct timespec *deadline);

/**
 * @brief Waits with poll () until a full non blocking socket can be written again.
 *
 * @param[in] sock_fd the socket
 * @param[in] deadline the deadline
 * @return true if it can be written before the deadline
 */
CERVER_PUBLIC bool socket_wait_writable (
	const int sock_fd, const struct timespec *deadline
);

/**
 * @brief Returns whether a send that failed can be retried.
 *
 * An interrupted send (EINTR) is always retried; a full buffer of a non blocking socket (EAGAIN) is retried when it
 * can be written before the deadline; in a blocking socket EAGAIN means that SO_SNDTIMEO expired without any
 * progress, so it is not retried.
 *
 * @param[in] sock_fd the socket
 * @param[in] error the errno of the send
 * @param[in] deadline the deadline
 * @return true to retry the send
 */
CERVER_PUBLIC bool socket_send_can_retry (
	const int sock_fd, const int error, const struct timespec *deadline
);

/**
 * @brief Sends all the parts with as few system calls as the socket takes.
 *
 * It works like writev (), but with MSG_NOSIGNAL, so a reset connection returns EPIPE instead of raising SIGPIPE,
 * and with MSG_DONTWAIT, so the deadline is the limit of every send, also in a blocking socket. Several calls can
 * share the same deadline, so it limits a whole response.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in,out] parts the parts, modified to skip what was sent
 * @param[in] n_parts the number of parts
 * @param[in] flags the flags of sendmsg (), added to MSG_NOSIGNAL and MSG_DONTWAIT
 * @param[in] deadline the deadline
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, EAGAIN when the deadline expired, 0 on success; it can be NULL
 * @retval 0 every part was sent
 * @retval 1 on error
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_PUBLIC u8 socket_send_vector_until (
	const Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const struct timespec *deadline,
	size_t *sent, int *error
);

/**
 * @brief Works as socket_send_vector_until () with a deadline of some seconds from now.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in,out] parts the parts, modified to skip what was sent
 * @param[in] n_parts the number of parts
 * @param[in] flags the flags of sendmsg ()
 * @param[in] timeout the seconds, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, it can be NULL
 * @retval 0 every part was sent
 * @retval 1 on error
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_PUBLIC u8 socket_send_vector (
	const Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const time_t timeout,
	size_t *sent, int *error
);

/**
 * @brief Works as socket_send_vector_until () with a single buffer.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in] buffer the bytes
 * @param[in] size the size of the buffer, 0 sends nothing
 * @param[in] flags the flags of sendmsg ()
 * @param[in] deadline the deadline
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, it can be NULL
 * @retval 0 the buffer was sent
 * @retval 1 on error
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_PUBLIC u8 socket_send_buffer_until (
	const Socket *socket,
	const void *buffer, const size_t size,
	int flags, const struct timespec *deadline,
	size_t *sent, int *error
);

/**
 * @brief Works as socket_send_vector () with a single buffer.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in] buffer the bytes
 * @param[in] size the size of the buffer, 0 sends nothing
 * @param[in] flags the flags of sendmsg ()
 * @param[in] timeout the seconds, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, it can be NULL
 * @retval 0 the buffer was sent
 * @retval 1 on error
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_PUBLIC u8 socket_send_buffer (
	const Socket *socket,
	const void *buffer, const size_t size,
	int flags, const time_t timeout,
	size_t *sent, int *error
);

/**
 * @brief Sends some bytes of a file with sendfile () until every byte was sent or the deadline expires.
 *
 * In a blocking socket, SO_SNDTIMEO is limited to the deadline while the file is sent and restored after it.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in] file_fd the file
 * @param[in,out] offset where the file is read from, moved by what was sent; NULL uses the current offset of the
 * file
 * @param[in] size the bytes to send
 * @param[in] deadline the deadline
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, EAGAIN when the deadline expired, 0 when the file ended before size
 * bytes; it can be NULL
 * @retval 0 every byte was sent
 * @retval 1 on error, or the file ended before size bytes
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_PUBLIC u8 socket_send_file_until (
	const Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const struct timespec *deadline,
	size_t *sent, int *error
);

/**
 * @brief Works as socket_send_file_until () from the current offset of the file, with a deadline of some seconds
 * from now.
 *
 * In a thread whose sends have a limit it also fails when the peer takes no byte in that time.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[in] file_fd the file
 * @param[in] size the bytes to send
 * @param[in] timeout the seconds, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT
 * @param[out] sent every byte that was sent, it can be NULL
 * @param[out] error the errno of a failure, it can be NULL
 * @retval 0 every byte was sent
 * @retval 1 on error, or the file ended before size bytes
 * @threadsafety The caller must hold the write mutex of the socket.
 */
CERVER_PUBLIC u8 socket_send_file (
	const Socket *socket,
	const int file_fd, const size_t size,
	const time_t timeout,
	size_t *sent, int *error
);

/**
 * @brief Shuts down both ways of the socket of a send that failed because its deadline expired.
 *
 * A send that waited for space until its deadline (EAGAIN) leaves the peer with a part of what was sent, and a peer
 * that did not read in all that time is taken as gone: the thread that receives the socket ends its connection, and
 * every send after it fails at once (EPIPE) instead of waiting for its own deadline. The sends of packets, files and
 * the balancer call it after a failure.
 *
 * @param[in,out] socket the socket, it can be NULL
 * @param[in] error the errno of the send that failed
 * @return true if the send timed out and the socket was shut down
 * @threadsafety Safe with the write mutex of the socket held: it only takes its close mutex (socket_shutdown ()).
 * @note For the internal methods of cerver.
 * @since 1.9
 */
CERVER_PRIVATE bool socket_end_on_send_timeout (Socket *socket, const int error);

/**
 * @brief Limits how long the sends of the current thread wait for a client: the poll of a cerver handles every
 * client in one thread.
 *
 * Only for the sockets that a cerver accepted; see cerver_set_poll_send_timeout_milliseconds ().
 *
 * @param[in] limit the milliseconds, 0 for no limit
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void socket_send_set_limit (const u32 limit);

/**
 * @brief Makes the sends of the current thread end some time after a cerver stops.
 *
 * The time counts from when the thread sees the stop, that is at most #SOCKET_STOP_MILLISECONDS after it.
 *
 * @param[in] stopped set with `__atomic` when the cerver stops, it must live until this method is called again; NULL
 * for no stop
 * @param[in] timeout the seconds, 0 for only the deadlines of the sends
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void socket_send_set_stop (const bool *stopped, const u32 timeout);

/**
 * @brief Tells if the time of the sends of the current thread ended, see socket_send_set_stop ().
 *
 * @return true if no send must wait more
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool socket_send_stop_expired (void);

/**
 * @brief Returns the limit that the sends of the current thread have in the socket.
 *
 * @param[in] socket the socket, it must not be NULL
 * @return the milliseconds, 0 without a limit
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u32 socket_send_get_limit (const Socket *socket);

/**
 * @brief Sets the deadline of a send: some seconds from now, or the limit of the current thread when it is less.
 *
 * @param[in] socket the socket, it must not be NULL
 * @param[out] deadline the deadline
 * @param[in] timeout the seconds, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void socket_send_deadline (
	const Socket *socket, struct timespec *deadline, const time_t timeout
);

/**
 * @brief Takes the write mutex of the socket for a send.
 *
 * Without a limit it waits until it has it. With one it waits at most that time, also for a client that reads, and once
 * it was not enough the next sends with a limit only try, until one of them gets it: the client keeps its connection,
 * as another thread is sending to it.
 *
 * A send without a limit lets the ones that have it and wait go first, at most one second.
 *
 * @param[in,out] socket the socket, it must not be NULL
 * @param[in] timeout the seconds of the send, 0 uses #CERVER_DEFAULT_SEND_TIMEOUT
 * @return true with the write mutex locked
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool socket_send_lock (Socket *socket, const time_t timeout);

/**
 * @brief Lets the sends with a limit that wait for the write mutex go first.
 *
 * A thread that sends one packet after another takes the mutex again before the thread that it woke up runs. It is
 * called without the mutex, before a lock that does not use socket_send_lock ().
 *
 * It waits at most one second, or until the stop of the cerver ends the sends of this thread.
 *
 * @param[in] socket the socket, it must not be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void socket_send_give_turn (const Socket *socket);

/**
 * @brief Sets the deadline of a piece of a wait: idle milliseconds from now, never after the one of the whole wait.
 *
 * @param[out] piece the deadline of the piece
 * @param[in] idle the milliseconds
 * @param[in] deadline the deadline of the whole wait
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void socket_deadline_piece (
	struct timespec *piece, const u32 idle, const struct timespec *deadline
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
