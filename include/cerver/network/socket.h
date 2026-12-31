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
struct TlsBlocking;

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
	 * @brief The TLS of the socket, NULL when it is in the clear: its reads and its sends go through it, and it is
	 * deleted with the socket.
	 */
	struct TlsBlocking *tls;

	/**
	 * @brief The next socket in the queue of a SocketReader, with its low bit set while this one is queued; NULL
	 * when it is not. Read and written with `__atomic`.
	 */
	struct _Socket *reader_next;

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
 * @brief The sockets with TLS that a poll thread must read without waiting for their fd: what a session already
 * decrypted, or the records that it keeps, never make the fd ready again.
 *
 * Whoever leaves something to be read in a socket of the thread (its registration, a receive that ended at its
 * limit) pushes it; the thread polls the eventfd after its own fds and reads the sockets that it takes.
 */
typedef struct SocketReader {

	/** @brief Guards the queue. */
	pthread_mutex_t mutex;
	/** @brief The first socket of the queue, linked by Socket.reader_next; each one holds a reference. */
	Socket *first;
	/** @brief The last socket of the queue. */
	Socket *last;
	/** @brief The eventfd that wakes up the thread, -1 when it could not be made. */
	int wake_fd;

} SocketReader;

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
 * It shuts the fd down first and waits for a send of another thread to end (the write mutex). A socket with TLS
 * writes its close_notify before the shutdown, without waiting for the socket to take it, and its TLS lets go of
 * the fd before it is closed.
 *
 * @param[in,out] socket the socket, it can be NULL
 * @return the result of close (), 0 if the socket was NULL or already closed
 * @warning The caller must not hold the write mutex.
 */
CERVER_PUBLIC int socket_close (Socket *socket);

/**
 * @brief Closes the fd of the socket if it is open and sets the new one, with the close mutex.
 *
 * The TLS of the socket was the one of the fd that leaves: it is deleted, after a send of another thread ended,
 * and the new fd starts in the clear.
 *
 * @param[in,out] socket the socket, it can be NULL
 * @param[in] fd the new fd, the socket owns it from now on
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
 * @brief Shuts down a socket that another thread reads, so that thread ends its connection and closes it. With TLS
 * the peer gets its close_notify before, if the socket takes it: it is never waited for.
 *
 * @param[in] socket the socket, with its close mutex held
 * @retval 0 the socket was shut down
 * @retval 1 it was closed, or the shutdown failed
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 socket_end_request (Socket *socket);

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
 * In a socket with TLS the parts are encrypted and sent as records: the flags do not apply, the parts are not
 * modified, and after a failure sent only counts the bytes whose records left whole and the connection can only
 * be closed.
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
 * In a socket with TLS there is no sendfile (): the bytes of the file are read, encrypted and sent as records.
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
 * @since 3.0b-10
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
 * @brief Waits until the socket can be written, while its peer takes bytes.
 *
 * @param[in] sock_fd the socket
 * @param[in] idle the milliseconds that the peer can be without taking a byte, 0 for only the deadline
 * @param[in] deadline the deadline of the whole wait
 * @return true if it can be written
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool socket_wait_writable_idle (
	const int sock_fd, const u32 idle, const struct timespec *deadline
);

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

/**
 * @brief Returns the bytes that the peer of the socket has not taken yet.
 *
 * @param[in] sock_fd the socket
 * @return the bytes, -1 on error
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int socket_get_queued (const int sock_fd);

/**
 * @brief Reads from the socket: recv () when it is in the clear, its plaintext when it has TLS.
 *
 * With TLS a read never waits without a deadline: without `MSG_DONTWAIT` it waits for the SO_RCVTIMEO of the fd,
 * or for #CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT seconds when it has none, counted once from the call: bytes that
 * give no plaintext do not move it. Only `MSG_DONTWAIT` is taken of the flags.
 *
 * @param[in,out] socket the socket
 * @param[out] buffer where the bytes are written
 * @param[in] size the size of buffer, more than 0
 * @param[in] flags the flags of recv ()
 * @return the bytes; 0 when the peer ended; -1 with errno, as recv (): EAGAIN when nothing came in time
 * @note With TLS and `MSG_DONTWAIT`, after EAGAIN the socket can still have records that were already received:
 * socket_pending () tells it, and the fd does not. It is asked before the fd is waited for, also after EAGAIN.
 * @threadsafety One thread reads a socket at a time: the one of its connection.
 * @note A custom receive of a connection (connection_set_custom_receive ()) reads with it, so it also works when
 * the connection has TLS. It reads as the thread of the connection: on a socket with TLS that a poll thread of a
 * cerver reads, it gives EAGAIN and reads nothing.
 * @since 3.0b-28
 */
CERVER_PUBLIC ssize_t socket_receive (Socket *socket, void *buffer, const size_t size, const int flags);

/**
 * @brief Returns whether a read would give something that the fd of the socket will not report: with TLS, early
 * data, bytes that were already decrypted, records that wait or the end of the peer.
 *
 * @param[in,out] socket the socket
 * @return true when the socket is worth a read before its fd is waited for; always false in the clear
 * @threadsafety Safe from any thread that holds a reference to the socket, but not while its TLS is replaced
 * (socket_tls_set (), socket_replace ()): only the thread that reads the socket does that.
 * @since 3.0b-28
 */
CERVER_PUBLIC bool socket_pending (Socket *socket);

/**
 * @brief Reads the plaintext of a socket with TLS without waiting, from the poll thread that owns a reader.
 *
 * @param[in,out] socket the socket, with TLS
 * @param[in] reader the reader of the thread that calls
 * @param[out] buffer where the bytes are written
 * @param[in] size the size of buffer, more than 0
 * @return as socket_receive (); -1 with EAGAIN also when the socket has another reader now, and then nothing of
 * it was read
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE ssize_t socket_receive_reader (
	Socket *socket, const SocketReader *reader, void *buffer, const size_t size
);

/**
 * @brief Reads from the socket as the thread that reads it now, whichever it is: what the handler of a packet
 * uses to read what follows it (the rest of a file), as it runs in that thread. With TLS and in a poll thread,
 * socket_receive () would read nothing.
 *
 * @param[in,out] socket the socket
 * @param[out] buffer where the bytes are written
 * @param[in] size the size of buffer, more than 0
 * @param[in] flags the flags of recv (), as in socket_receive ()
 * @return as socket_receive ()
 * @warning Only from the thread that reads the socket.
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE ssize_t socket_receive_handler (Socket *socket, void *buffer, const size_t size, const int flags);

/**
 * @brief Sets the TLS of the socket and deletes the one that it had.
 *
 * @param[in,out] socket the socket
 * @param[in] blocking the TLS, taken; NULL for none
 * @warning Only the thread that reads the socket calls it, and no other thread reads it meanwhile: a send that
 * is running ends first (the write mutex), a read does not. The same holds for socket_replace (), and while one
 * of them runs no other thread calls socket_pending (), socket_reader_assign (), socket_reader_get () nor
 * socket_reader_claim () on the socket.
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE void socket_tls_set (Socket *socket, struct TlsBlocking *blocking);

/**
 * @brief Makes the queue of a poll thread and its eventfd.
 *
 * @param[out] reader the reader
 * @retval 0 it was made
 * @retval 1 the eventfd failed
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE u8 socket_reader_init (SocketReader *reader);

/**
 * @brief Ends the queue: releases the sockets that still wait in it and closes its eventfd.
 *
 * @param[in,out] reader the reader
 * @warning After its thread ended and nothing can push to it anymore.
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE void socket_reader_end (SocketReader *reader);

/**
 * @brief Wakes up the thread of the reader, so it polls its fds again.
 *
 * @param[in,out] reader the reader
 * @threadsafety Safe from any thread.
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE void socket_reader_wake (SocketReader *reader);

/**
 * @brief Empties the eventfd of the reader, once its thread saw it ready.
 *
 * @param[in,out] reader the reader
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE void socket_reader_drain (SocketReader *reader);

/**
 * @brief Queues the socket for the thread of the reader, with a reference, and wakes it up; a socket that
 * already waits in a queue is not queued again. It never fails.
 *
 * @param[in,out] reader the reader
 * @param[in,out] socket the socket
 * @threadsafety Safe from any thread.
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE void socket_reader_push (SocketReader *reader, Socket *socket);

/**
 * @brief Takes every socket that waits in the queue.
 *
 * @param[in,out] reader the reader
 * @return the first one, to be walked with socket_reader_next (); NULL when the queue is empty
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE Socket *socket_reader_take (SocketReader *reader);

/**
 * @brief Takes a socket out of the list that socket_reader_take () gave: from then on it can be queued again.
 *
 * @param[in,out] socket a socket of the list, that keeps the reference of the queue: its caller releases it
 * with socket_delete () once it read it
 * @return the socket that follows, NULL after the last one
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE Socket *socket_reader_next (Socket *socket);

/**
 * @brief Makes the reader the one that reads a socket with TLS, and queues it there: what the socket already
 * has is read by its new thread, and the one that read it before reads nothing more of it.
 *
 * @param[in,out] socket the socket, with TLS
 * @param[in,out] reader the reader of the poll thread that reads it from now on; NULL for a thread of its own
 * @threadsafety Safe from any thread that holds a reference to the socket, but not while its TLS is replaced,
 * see socket_tls_set ().
 * @note A socket that still waits in the queue of the reader that it had is not queued twice: the thread of that
 * one passes it on when it takes it (socket_reader_claim ()).
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE void socket_reader_assign (Socket *socket, SocketReader *reader);

/**
 * @brief Returns the reader of a socket with TLS.
 *
 * @param[in,out] socket the socket
 * @return its reader; NULL when a thread of its own reads it, or when it is in the clear
 * @warning Not while the TLS of the socket is replaced, see socket_tls_set ().
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE SocketReader *socket_reader_get (Socket *socket);

/**
 * @brief Tells the thread of a reader whether a socket that it took of its queue is still its own to read; one
 * that was given to another reader while it waited here is queued there.
 *
 * @param[in,out] reader the reader of the thread that calls
 * @param[in,out] socket a socket that socket_reader_next () already took out of the list
 * @return true when the thread reads the socket; false when it must not
 * @warning Not while the TLS of the socket is replaced, see socket_tls_set ().
 * @note For the internal methods of cerver.
 * @since 3.0b-28
 */
CERVER_PRIVATE bool socket_reader_claim (SocketReader *reader, Socket *socket);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
