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
#include "cerver/connection/end.h"
#include "cerver/connection/internal.h"
#include "cerver/connection/lifecycle.h"
#include "cerver/connection/update.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/receive.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"

#include "cerver/threads/bsem.h"
#include "cerver/threads/jobs.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region connect

// the ip of the connection can be a literal IPv4 or IPv6 address or a host name,
// the family of the socket is the one of the first resolved address,
// use_ipv6 stays as the preferred family for every new resolution
// returns 0 on success, 1 on error
static u8 connection_init_address (Connection *connection) {

	u8 retval = 1;

	if (!network_resolve_address (
		connection->ip, connection->port, connection->use_ipv6, &connection->address
	)) {
		retval = 0;
	}

	else {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_NONE,
			"Connection %s failed to resolve %s!",
			connection->name, connection->ip
		);
	}

	return retval;

}

static int connection_init_socket_type (const Protocol protocol) {

	int type = -1;

	switch (protocol) {
		case IPPROTO_TCP: type = SOCK_STREAM; break;
		case IPPROTO_UDP: type = SOCK_DGRAM; break;

		default:
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_NONE,
				"Unkonw protocol type!"
			);
			break;
	}

	return type;

}

// a datagram is received whole in a single recv (), a smaller buffer would truncate it
static void connection_init_datagram_buffer (Connection *connection) {

	if (
		(connection->protocol == PROTOCOL_UDP)
		&& (connection->receive_packet_buffer_size < MAX_UDP_PACKET_SIZE)
	) {
		connection->receive_packet_buffer_size = MAX_UDP_PACKET_SIZE;
	}

}

// sets up the new connection values
u8 connection_init (Connection *connection) {

	u8 retval = 1;

	if (connection) {
		if (!connection_is_active (connection)) {
			const int type = connection_init_socket_type (connection->protocol);
			if ((type < 0) || connection_init_address (connection)) return 1;

			// init the new connection socket, a socket from an earlier init is closed
			socket_replace (connection->socket, socket (connection->address.ss_family, type, 0));

			if (connection->socket->sock_fd > -1) {
				// a new socket that was not shut down
				__atomic_store_n (&connection->shut_down, false, __ATOMIC_RELEASE);

				connection_init_datagram_buffer (connection);

				retval = 0;     // connection setup was successfull
			}

			else {
				cerver_log (
					LOG_TYPE_ERROR, LOG_TYPE_NONE,
					"Failed to create new socket!"
				);
			}
		}

		else {
			cerver_log (
				LOG_TYPE_WARNING, LOG_TYPE_NONE,
				"Failed to init connection -- it is already active!"
			);
		}

	}

	return retval;

}

// true when the connection must stop its connect backoff:
// it is ending, or its client is being torn down
static bool connection_connect_cancelled (const Connection *connection) {

	// a connect () and a handshake ask it without the mutex of the connection
	return __atomic_load_n (&connection->ending, __ATOMIC_ACQUIRE)
		|| client_teardown_is_requested (__atomic_load_n (&connection->client, __ATOMIC_ACQUIRE));

}

// waits the seconds of a backoff step in the connection's condition,
// connection_wake_connect () and the end of the connection interrupt it
// returns true if the connection can attempt to connect again
// the connection always has its synchronization, see connection_connect_synchronization ()
static bool connection_try_wait (Connection *connection, const u32 seconds) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) seconds;

	(void) pthread_mutex_lock (connection->mutex);

	int result = 0;
	while (!connection_connect_cancelled (connection) && (result != ETIMEDOUT)) {
		result = pthread_cond_timedwait (connection->cond, connection->mutex, &deadline);
	}

	const bool proceed = !connection_connect_cancelled (connection);

	(void) pthread_mutex_unlock (connection->mutex);

	return proceed;

}

// wakes up the connection that waits in the backoff of connection_connect (),
// it stops waiting if its client was torn down
void connection_wake_connect (Connection *connection) {

	if (connection && connection->mutex && connection->cond) {
		(void) pthread_mutex_lock (connection->mutex);
		(void) pthread_cond_broadcast (connection->cond);
		(void) pthread_mutex_unlock (connection->mutex);
	}

}

// a new socket of the family of the address, in place of the current one,
// a socket whose connect () failed can not be used again
// returns 0 on success, 1 on error
static u8 connection_socket_replace (
	Connection *connection, const struct sockaddr_storage *address
) {

	const int type = connection_init_socket_type (connection->protocol);
	socket_replace (connection->socket, (type < 0) ? -1 : socket (address->ss_family, type, 0));

	return (connection->socket->sock_fd >= 0) ? 0 : 1;

}

// the result of a non blocking connect () that finished
// returns 0 if the socket is connected, 1 on error
static u8 connection_connect_result (const int sock_fd) {

	int error = 0;
	socklen_t length = (socklen_t) sizeof (int);

	return (!getsockopt (sock_fd, SOL_SOCKET, SO_ERROR, &error, &length) && !error) ? 0 : 1;

}

// waits up to the connect timeout for a non blocking connect (),
// in steps of CONNECTION_CONNECT_POLL_INTERVAL ms, so the end of the connection
// or a client teardown stops the wait
// returns 0 if the socket connected, 1 on error, timeout or cancel
static u8 connection_connect_wait (Connection *connection) {

	u8 retval = 1;

	struct pollfd connecting;
	connecting.fd = connection->socket->sock_fd;
	connecting.events = POLLOUT;
	connecting.revents = 0;

	u32 waited = 0;
	bool waiting = true;
	while (waiting) {
		const u32 remaining = (connection->connect_timeout > waited) ?
			(connection->connect_timeout - waited) : 0;
		const u32 step = (remaining < CONNECTION_CONNECT_POLL_INTERVAL) ?
			remaining : CONNECTION_CONNECT_POLL_INTERVAL;

		const int ready = poll (&connecting, 1, (int) step);
		if (ready > 0) {
			retval = connection_connect_result (connecting.fd);
			waiting = false;
		}

		else if ((ready < 0) && (errno != EINTR)) {
			waiting = false;
		}

		else if (ready == 0) {
			waited += step;
			waiting = (waited < connection->connect_timeout)
				&& !connection_connect_cancelled (connection);
		}
	}

	return retval;

}

// one connect () to the address that can take up to the connect timeout,
// the socket is back in blocking mode after it
// returns 0 on success, 1 on error
static u8 connection_connect_address (
	Connection *connection, const struct sockaddr_storage *address
) {

	u8 retval = 1;

	const int sock_fd = connection->socket->sock_fd;
	if (sock_set_blocking (sock_fd, false)) {
		// the real size of the address family, sizeof (struct sockaddr) breaks IPv6
		if (!connect (sock_fd, (const struct sockaddr *) address, sock_address_size (address))) {
			retval = 0;
		}

		else if (errno == EINPROGRESS) {
			retval = connection_connect_wait (connection);
		}

		(void) sock_set_blocking (sock_fd, true);
	}

	return retval;

}

// the addresses of the host are resolved again in every round,
// if the host can not be resolved the last address is tried
static void connection_connect_addresses (
	const Connection *connection, NetworkAddresses *addresses
) {

	if (network_resolve_addresses (
		connection->ip, connection->port,
		connection->use_ipv6, connection->protocol,
		addresses
	)) {
		addresses->addresses[0] = connection->address;
		addresses->count = 1;
	}

}

// the TLS of the TCP connections of a client, with a reference, NULL in the clear
static ClientTls *connection_client_tls_take (const Client *client, const Connection *connection) {

	return (client && (connection->protocol == PROTOCOL_TCP)) ? client_tls_take (client) : NULL;

}

// a connection that needs TLS and that has no client to take it from never goes on in the clear
static bool connection_connect_lacks_tls (const Client *client, const Connection *connection) {

	const bool lacks = (connection->protocol == PROTOCOL_TCP)
		&& !(client && __atomic_load_n (&client->tls, __ATOMIC_ACQUIRE))
		&& __atomic_load_n (&connection->tls_required, __ATOMIC_ACQUIRE);

	if (lacks) {
		cerver_log_error (
			"Connection %s does not connect - it needs TLS and it does not belong to a client that has it",
			connection->name
		);
	}

	return lacks;

}

// a client teardown stops the handshake, and so does the end of a connection that connects again
static bool connection_connect_tls_cancelled (void *connection_ptr) {

	return connection_connect_cancelled ((const Connection *) connection_ptr);

}

// a connect () with TLS: the socket gets its TLS while its fd is still not connected, so nothing leaves in the
// clear: a send that already saw the socket without TLS fails with that fd, and it holds the write mutex, that the
// change of the TLS takes, so it ends before the connect () starts
// returns 0 on success, 1 on error
static u8 connection_connect_address_tls (
	Connection *connection, ClientTls *client_tls, const struct sockaddr_storage *address
) {

	u8 retval = client_tls_prepare (client_tls, connection->socket, connection->ip, connection->port);

	if (!retval) retval = connection_connect_address (connection, address);

	if (!retval) {
		const TlsFailure failure = client_tls_handshake (
			client_tls, connection->socket, connection_connect_tls_cancelled, connection
		);

		if (failure != TLS_FAILURE_NONE) {
			// a handshake that was stopped is not an error
			if (!connection_connect_cancelled (connection)) {
				cerver_log_error (
					"Connection %s TLS handshake failed - %s", connection->name, tls_failure_description (failure)
				);
			}

			retval = 1;
		}
	}

	return retval;

}

// one connect () to each resolved address in turn, the first one that connects
// is kept as the address of the connection
// a fresh socket is used for the first address if it has the same family,
// every other attempt gets a new socket
// returns 0 on success, 1 if none of them connected
u8 connection_connect_round (const Client *client, Connection *connection, const bool fresh) {

	u8 retval = 1;

	if (connection_connect_lacks_tls (client, connection)) return retval;

	// the application can replace it meanwhile, the round goes on with the one that it took
	ClientTls *client_tls = connection_client_tls_take (client, connection);
	if (client_tls) __atomic_store_n (&connection->tls_required, true, __ATOMIC_RELEASE);

	NetworkAddresses addresses;
	connection_connect_addresses (connection, &addresses);

	bool reuse = fresh && (connection->socket->sock_fd >= 0);
	for (
		unsigned int index = 0;
		retval && (index < addresses.count) && !connection_connect_cancelled (connection);
		index++
	) {
		const struct sockaddr_storage *address = &addresses.addresses[index];
		const bool same_family = (connection->address.ss_family == address->ss_family);

		if ((reuse && same_family) || !connection_socket_replace (connection, address)) {
			retval = client_tls ?
				connection_connect_address_tls (connection, client_tls, address) :
				connection_connect_address (connection, address);

			if (!retval) connection->address = *address;
		}

		reuse = false;
	}

	client_tls_delete (client_tls);

	return retval;

}

// try to connect a client to the addresses of the cerver with exponential backoff
// between each round, each wait can be interrupted by the end of the connection or a client teardown
static u8 connection_try (const Client *client, Connection *connection) {

	// no wait gives it the TLS that it needs
	if (connection_connect_lacks_tls (client, connection)) return 1;

	// the first attempt is always done, a max sleep smaller than the first wait
	// never attempted to connect
	u32 numsec = CONNECTION_FIRST_RETRY_SECONDS;
	bool fresh = true;
	while (connection_connect_round (client, connection, fresh)) {
		fresh = false;

		if (numsec > connection->max_sleep) return 1;

		if (!connection_try_wait (connection, numsec)) return 1;

		numsec <<= 1;
	}

	return 0;

}

// a connection without its mutex or its condition takes the ones that it has embedded,
// so its backoff can always be interrupted by connection_wake_connect () and its end
// a mutex or a condition that was set before is kept
static void connection_connect_synchronization (Connection *connection) {

	if (!connection->mutex) connection->mutex = &connection->mutex_storage;
	if (!connection->cond) connection->cond = &connection->cond_storage;

}

// starts a connection -> connects to the specified ip and port
// every address that the ip resolves to is tried in turn, see connection_set_connect_timeout ()
// a connection without synchronization gets it before it starts, see connection_set_synchronization ()
// sets connection's state based on result
// returns 0 on success, 1 on error
int connection_connect (Connection *connection) {

	int retval = 1;

	if (connection) {
		connection_connect_synchronization (connection);

		connection_set_state (connection, CONNECTION_STATE_CONNECTING);

		// read once: the application can take the connection out of its client meanwhile
		retval = connection_try (__atomic_load_n (&connection->client, __ATOMIC_ACQUIRE), connection);

		// a socket whose connect () failed can not be used again,
		// the next connect starts with a new one
		if (retval) (void) socket_close (connection->socket);

		connection_set_state (
			connection,
			retval ? CONNECTION_STATE_UNAVAILABLE : CONNECTION_STATE_READY
		);
	}

	return retval;

}

// asks the update thread of a connection with attempt reconnect
// to close its socket and to connect again
// returns 0 on success, 1 on error
unsigned int connection_reconnect (Connection *connection) {

	unsigned int retval = 1;

	if (connection && connection->mutex) {
		(void) pthread_mutex_lock (connection->mutex);

		if (connection->attempt_reconnect && connection->updating && !connection->ending) {
			connection_wake_update (connection);
			retval = 0;
		}

		(void) pthread_mutex_unlock (connection->mutex);
	}

	return retval;

}

// the connection is not deleted: only its update thread ends, and the threads that send to it get an error
void connection_reconnect_stop (Connection *connection) {

	// one that never connected does not have a mutex nor an update thread
	if (connection->mutex) {
		(void) pthread_mutex_lock (connection->mutex);

		connection->attempt_reconnect = false;
		connection_wake_update (connection);

		(void) pthread_mutex_unlock (connection->mutex);
	}

}

static unsigned int connection_start_send (Connection *connection) {

	unsigned int retval = 1;

	__atomic_store_n (&connection->send_thread_running, true, __ATOMIC_SEQ_CST);

	pthread_t send_thread_id = 0;
	if (!thread_create_joinable (
		&send_thread_id,
		connection_send_thread,
		connection
	)) {
		__atomic_store_n (&connection->send_thread_id, send_thread_id, __ATOMIC_SEQ_CST);

		// the connection ended after it was checked, and its end did not find the thread
		const bool ended = __atomic_load_n (&connection->ended, __ATOMIC_SEQ_CST);
		if (ended) connection_stop_send (connection);

		retval = ended ? 1 : 0;
	}

	else {
		__atomic_store_n (&connection->send_thread_running, false, __ATOMIC_SEQ_CST);

		cerver_log_error (
			"connection_start () - "
			"Failed to create send thread for connection %s",
			connection->name
		);
	}

	return retval;

}

// starts the threads of a connection that is connected,
// like the send queue thread
// returns 0 on success, 1 on error
unsigned int connection_start (Connection *connection) {

	unsigned int retval = 1;

	if (
		connection && connection_is_active (connection)
		&& !__atomic_load_n (&connection->ended, __ATOMIC_SEQ_CST)
	) {
		retval = 0;

		if (
			__atomic_load_n (&connection->send_queue, __ATOMIC_SEQ_CST)
			&& !__atomic_load_n (&connection->send_thread_running, __ATOMIC_SEQ_CST)
		) {
			retval = connection_start_send (connection);
		}

		if (!retval) connection_set_state (connection, CONNECTION_STATE_WORKING);
	}

	return retval;

}

#pragma endregion
