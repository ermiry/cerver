#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"
#include "cerver/collections/htab.h"

#include "cerver/admin/admin.h"
#include "cerver/auth/auth.h"
#include "cerver/auth/sessions.h"
#include "cerver/client/client.h"
#include "cerver/connection/data.h"
#include "cerver/connection/end.h"
#include "cerver/connection/internal.h"
#include "cerver/connection/lifecycle.h"
#include "cerver/connection/update.h"
#include "cerver/core/cerver.h"
#include "cerver/core/report.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/receive.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"

#include "cerver/threads/bsem.h"
#include "cerver/threads/jobs.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region receiving

// the connection whose received data the current thread handles
static __thread const Connection *connection_receiving = NULL;

const Connection *connection_receiving_start (const Connection *connection) {

	const Connection *previous = connection_receiving;
	connection_receiving = connection;

	return previous;

}

void connection_receiving_end (const Connection *previous) {

	connection_receiving = previous;

}

void connection_receiving_deleted (const Connection *connection) {

	if (connection_receiving == connection) connection_receiving = NULL;

}

bool connection_is_received (Connection *connection) {

	if (!connection->socket) return false;

	(void) pthread_mutex_lock (&connection->socket->close_mutex);
	const bool received = connection->received;
	(void) pthread_mutex_unlock (&connection->socket->close_mutex);

	return received;

}

void connection_release (Connection *connection) {

	if (!connection->socket) return;

	(void) pthread_mutex_lock (&connection->socket->close_mutex);
	connection->received = false;
	(void) pthread_mutex_unlock (&connection->socket->close_mutex);

}

// called with the mutex of the close: the close_notify goes before the end of a TLS that is not cut, without a wait;
// a thread that sends or receives has the mutex of the session, and the shutdown ends what it does
static u8 connection_shutdown (const Socket *socket) {

	if (socket->sock_fd < 0) return 1;

	if (socket->tls) tls_connection_close_try (socket->tls);

	return (u8) (shutdown (socket->sock_fd, SHUT_RDWR) != 0);

}

// returns true when another thread receives from the connection, that is asked to end
static bool connection_end_request (Connection *connection) {

	if (!connection->socket) return false;

	// the thread that receives from the connection can delete it as soon as the shutdown wakes it up
	Socket *socket = socket_reference (connection->socket);

	(void) pthread_mutex_lock (&socket->close_mutex);

	const bool requested = connection->received;
	if (requested) {
		__atomic_store_n (&connection->shut_down, true, __ATOMIC_RELEASE);
		(void) connection_shutdown (socket);
	}

	(void) pthread_mutex_unlock (&socket->close_mutex);

	socket_delete (socket);

	return requested;

}

#pragma endregion

#pragma region end

// the packets that were not sent are deleted
void connection_send_queue_clear (Connection *connection) {

	JobQueue *send_queue = __atomic_load_n (&connection->send_queue, __ATOMIC_SEQ_CST);

	Job *job = NULL;
	while ((job = (Job *) job_queue_pull (send_queue))) {
		packet_delete (job->args);
		job_return (send_queue, job);
	}

}

// waits until the send thread ends, the connection must not be active
void connection_stop_send (Connection *connection) {

	JobQueue *send_queue = connection ? __atomic_load_n (&connection->send_queue, __ATOMIC_SEQ_CST) : NULL;
	if (send_queue) {
		// the thread that starts it and the one that ends the connection can be here, only one joins it
		const pthread_t send_thread_id = __atomic_exchange_n (&connection->send_thread_id, 0, __ATOMIC_SEQ_CST);
		if (send_thread_id) {
			__atomic_store_n (&connection->send_thread_running, false, __ATOMIC_SEQ_CST);
			job_queue_signal (send_queue);

			(void) pthread_join (send_thread_id, NULL);
		}

		connection_send_queue_clear (connection);
	}

}

static void connection_reset_received_data (Connection *connection) {

	if (connection->received_data && connection->received_data_delete) {
		connection->received_data_delete (connection->received_data);
	}

	connection->received_data = NULL;
	connection->received_data_size = 0;

}

// resets connection values to be able to connect it again,
// the connection must not have an update thread
void connection_reset (Connection *connection) {

	if (connection) {
		if (connection_is_active (connection)) connection_close (connection);

		connection_stop_send (connection);

		// the socket of an init that never connected is closed too
		(void) socket_close (connection->socket);

		(void) memset (&connection->address, 0, sizeof (struct sockaddr_storage));

		connection_set_state (connection, CONNECTION_STATE_NONE);

		connection->connected_timestamp = 0;

		cerver_report_delete (
			__atomic_exchange_n (&connection->cerver_report, NULL, __ATOMIC_ACQ_REL)
		);

		if (connection->mutex) (void) pthread_mutex_lock (connection->mutex);
		connection->updating = false;
		connection->update_closes = false;
		connection->started_again = false;
		__atomic_store_n (&connection->ending, false, __ATOMIC_RELEASE);
		connection->end_deferred = false;
		if (connection->mutex) (void) pthread_mutex_unlock (connection->mutex);

		connection->auth_tries = CONNECTION_DEFAULT_MAX_AUTH_TRIES;
		connection->bad_packets = 0;

		// a packet that was only partially received
		receive_handle_end (&connection->receive_handle);

		connection->update_thread_id = 0;

		connection_reset_received_data (connection);

		connection->authenticated = false;

		// a connection that connects again authenticates again
		connection_clear_datagram_token (connection);

		connection->reconnect_attempts = 0;

		// a new socket and the address of the cerver
		(void) connection_init (connection);
	}

}

// ends a connection, only once when two threads end it at the same time
void connection_close (Connection *connection) {

	if (connection) {
		if (connection_take_end (connection)) {
			#ifdef CONNECTION_DEBUG
			cerver_log_with_date (
				LOG_TYPE_DEBUG, LOG_TYPE_CONNECTION,
				"connection_close () - close fd %d - %s:%u",
				connection->socket->sock_fd,
				connection->ip, (unsigned int) connection->port
			);
			#endif

			// with the close mutex, so a shutdown from another thread
			// never reaches the fd after it is closed and reused
			(void) pthread_mutex_lock (&connection->socket->close_mutex);
			const int sock_fd = connection->socket->sock_fd;
			(void) pthread_mutex_unlock (&connection->socket->close_mutex);

			if (socket_close (connection->socket)) {
				cerver_log_with_date (
					LOG_TYPE_WARNING, LOG_TYPE_CONNECTION,
					"connection_close () - close () failed - fd %d - errno %d",
					sock_fd, errno
				);
			}

			connection_set_state (connection, CONNECTION_STATE_DISCONNECTED);
		}
	}

}

// returns true when the update thread of a connection of a client closes its socket: it can be reading it, and another
// connection could take its fd. The connection is not active since here, and its update thread is woken up
static bool connection_update_end_request (Connection *connection) {

	// one that never connected does not have a mutex nor an update thread
	if (!connection->mutex || connection_is_update_thread (connection)) return false;

	(void) pthread_mutex_lock (connection->mutex);

	const bool requested = connection->update_closes;
	if (requested && connection_take_end (connection)) {
		(void) connection_drop_request (connection);
		connection_set_state (connection, CONNECTION_STATE_DISCONNECTED);
	}

	(void) pthread_mutex_unlock (connection->mutex);

	return requested;

}

// only the thread that receives from a connection closes it, any other one asks for it
void connection_end (Connection *connection) {

	if (connection && ((connection_receiving == connection) || (
		!connection_end_request (connection) && !connection_update_end_request (connection)
	))) {
		connection_close (connection);
	}

}

void connection_drop (Cerver *cerver, Connection *connection) {

	(void) cerver;

	if (connection) {
		// close the socket
		connection_close (connection);

		// every connection owns its socket, so it is deleted with it
		connection_delete (connection);
	}

}

// only shuts down the socket, the fd is closed by the receive loop when it removes the connection,
// so it can not be reused while the handler or the loop still use it
u8 connection_drop_request (Connection *connection) {

	u8 retval = 1;

	if (connection && connection->socket) {
		__atomic_store_n (&connection->shut_down, true, __ATOMIC_RELEASE);

		// the thread that receives from the connection can delete it as soon as the shutdown wakes it up
		Socket *socket = socket_reference (connection->socket);

		(void) pthread_mutex_lock (&socket->close_mutex);
		retval = connection_shutdown (socket);
		(void) pthread_mutex_unlock (&socket->close_mutex);

		socket_delete (socket);
	}

	return retval;

}

#pragma endregion
