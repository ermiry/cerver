#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/core/listener.h"
#include "cerver/network/network.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"

#pragma region main

static CerverListener *cerver_listener_next (const CerverListener *listener) {

	return __atomic_load_n (&listener->next, __ATOMIC_SEQ_CST);

}

static CerverListener *cerver_listeners_first (const Cerver *cerver) {

	return __atomic_load_n (&cerver->listeners, __ATOMIC_SEQ_CST);

}

static CerverListener *cerver_listener_create (
	const char *address, const u16 port
) {

	CerverListener *listener = (CerverListener *) calloc (1, sizeof (CerverListener));
	if (listener) {
		listener->sock = -1;
		listener->port = port;
		listener->any_address = !address;

		listener->tls.own = NULL;
		listener->tls.disabled = false;

		if (address) {
			(void) snprintf (listener->bind_address, CERVER_BIND_ADDRESS_SIZE, "%s", address);
		}
	}

	return listener;

}

// the listener is complete before it is linked,
// because cerver_stop_request () can walk the list from a signal handler
static void cerver_listener_link (Cerver *cerver, CerverListener *listener) {

	CerverListener **last = &cerver->listeners;
	while (*last) last = &(*last)->next;

	cerver->n_listeners += 1;
	listener->id = CERVER_LISTENER_MAIN + cerver->n_listeners;

	__atomic_store_n (last, listener, __ATOMIC_SEQ_CST);

}

// returns the reason why the cerver can not have the listener, NULL if it can
static const char *cerver_listener_add_check (
	const Cerver *cerver, const char *address, const u16 port
) {

	const char *error = NULL;
	struct sockaddr_storage parsed;

	if (cerver_is_running (cerver) || (cerver->sock >= 0)) error = "the cerver has already started";
	else if (cerver->protocol != PROTOCOL_TCP) error = "only a TCP cerver can have more listeners";
	else if (address && network_parse_address (address, port, &parsed)) error = "the address is not a valid ip";

	return error;

}

unsigned int cerver_listener_add (
	Cerver *cerver, const char *address, const u16 port, u32 *listener_id
) {

	unsigned int retval = 1;

	if (cerver) {
		const char *error = cerver_listener_add_check (cerver, address, port);

		CerverListener *listener = error ? NULL : cerver_listener_create (address, port);
		if (listener) {
			cerver_listener_link (cerver, listener);

			if (listener_id) *listener_id = listener->id;

			retval = 0;
		}

		else {
			cerver_log_error (
				"cerver_listener_add () - failed to add %s port %u to cerver %s - %s",
				address ? address : "every address", port, cerver->info->name,
				error ? error : "no memory"
			);
		}
	}

	return retval;

}

void cerver_listeners_delete (Cerver *cerver) {

	CerverListener *listener = cerver->listeners;
	cerver->listeners = NULL;
	cerver->n_listeners = 0;

	while (listener) {
		CerverListener *next = listener->next;

		cerver_tls_delete (listener->tls.own);
		free (listener);

		listener = next;
	}

}

#pragma endregion

#pragma region get

u32 cerver_get_n_listeners (const Cerver *cerver) {

	return cerver ? (cerver->n_listeners + 1) : 0;

}

CerverListener *cerver_listener_with_id (
	const Cerver *cerver, const u32 listener_id
) {

	CerverListener *listener = cerver_listeners_first (cerver);
	while (listener && (listener->id != listener_id)) {
		listener = cerver_listener_next (listener);
	}

	return listener;

}

CerverListener *cerver_listener_with_sock (
	const Cerver *cerver, const i32 sock_fd
) {

	CerverListener *listener = cerver_listeners_first (cerver);
	while (listener && (__atomic_load_n (&listener->sock, __ATOMIC_SEQ_CST) != sock_fd)) {
		listener = cerver_listener_next (listener);
	}

	return listener;

}

i32 cerver_listener_get_sock (
	const Cerver *cerver, const u32 listener_id
) {

	if (listener_id == CERVER_LISTENER_MAIN) return __atomic_load_n (&cerver->sock, __ATOMIC_SEQ_CST);

	const CerverListener *listener = cerver_listener_with_id (cerver, listener_id);

	return listener ? __atomic_load_n (&listener->sock, __ATOMIC_SEQ_CST) : -1;

}

const struct sockaddr_storage *cerver_listener_get_address (
	const Cerver *cerver, const u32 listener_id
) {

	if (listener_id == CERVER_LISTENER_MAIN) return &cerver->address;

	const CerverListener *listener = cerver_listener_with_id (cerver, listener_id);

	return listener ? &listener->address : NULL;

}

// the real port, or the one that was asked for before the bind
static u16 cerver_listener_select_port (const u16 *listening_port, const u16 port) {

	const u16 listening = __atomic_load_n (listening_port, __ATOMIC_ACQUIRE);

	return listening ? listening : port;

}

u16 cerver_listener_get_port (
	const Cerver *cerver, const u32 listener_id
) {

	u16 port = 0;

	if (cerver && (listener_id == CERVER_LISTENER_MAIN)) {
		port = cerver_listener_select_port (&cerver->listening_port, cerver->port);
	}

	else if (cerver) {
		const CerverListener *listener = cerver_listener_with_id (cerver, listener_id);
		if (listener) port = cerver_listener_select_port (&listener->listening_port, listener->port);
	}

	return port;

}

// returns the counter of the listener, NULL for an unknown id
static u64 *cerver_listener_accepted_with_id (Cerver *cerver, const u32 listener_id) {

	if (listener_id == CERVER_LISTENER_MAIN) return &cerver->accepted_connections;

	CerverListener *listener = cerver_listener_with_id (cerver, listener_id);

	return listener ? &listener->accepted : NULL;

}

u64 cerver_listener_get_accepted (
	const Cerver *cerver, const u32 listener_id
) {

	const u64 *accepted = cerver ?
		cerver_listener_accepted_with_id ((Cerver *) cerver, listener_id) : NULL;

	return accepted ? __atomic_load_n (accepted, __ATOMIC_RELAXED) : 0;

}

void cerver_listener_accepted_add (Cerver *cerver, const u32 listener_id) {

	u64 *accepted = cerver_listener_accepted_with_id (cerver, listener_id);

	if (accepted) (void) __atomic_add_fetch (accepted, 1, __ATOMIC_RELAXED);

}

#pragma endregion

#pragma region open

static in_port_t cerver_listener_address_port (const struct sockaddr_storage *address) {

	return (address->ss_family == AF_INET6) ?
		((const struct sockaddr_in6 *) address)->sin6_port :
		((const struct sockaddr_in *) address)->sin_port;

}

unsigned int cerver_listener_read_address (
	const i32 sock, struct sockaddr_storage *address, u16 *listening_port
) {

	unsigned int retval = 1;

	struct sockaddr_storage bound;
	(void) memset (&bound, 0, sizeof (struct sockaddr_storage));
	socklen_t length = sizeof (struct sockaddr_storage);

	if (!getsockname (sock, (struct sockaddr *) &bound, &length)) {
		(void) memcpy (address, &bound, sizeof (struct sockaddr_storage));

		__atomic_store_n (listening_port, ntohs (cerver_listener_address_port (&bound)), __ATOMIC_RELEASE);

		retval = 0;
	}

	return retval;

}

// every address of the family that the cerver uses
static void cerver_listener_address_any (
	const Cerver *cerver, CerverListener *listener
) {

	(void) memset (&listener->address, 0, sizeof (struct sockaddr_storage));

	if (cerver->use_ipv6) {
		struct sockaddr_in6 *address = (struct sockaddr_in6 *) &listener->address;
		address->sin6_family = AF_INET6;
		address->sin6_addr = in6addr_any;
		address->sin6_port = htons (listener->port);
	}

	else {
		struct sockaddr_in *address = (struct sockaddr_in *) &listener->address;
		address->sin_family = AF_INET;
		address->sin_addr.s_addr = INADDR_ANY;
		address->sin_port = htons (listener->port);
	}

}

// returns 0 on success, 1 on error
static unsigned int cerver_listener_address_init (
	const Cerver *cerver, CerverListener *listener
) {

	unsigned int retval = 0;

	if (listener->any_address) cerver_listener_address_any (cerver, listener);
	else retval = network_parse_address (listener->bind_address, listener->port, &listener->address);

	return retval;

}

// the options of the cerver for all of its listeners
// returns 0 on success, 1 on error
static unsigned int cerver_listener_socket_configure (
	const Cerver *cerver, const CerverListener *listener, const i32 sock
) {

	unsigned int errors = 0;

	if (listener->address.ss_family == AF_INET6) {
		errors |= (sock_set_ipv6_only (sock, cerver->ipv6_only) != 0);
	}

	if (cerver->reusable) errors |= (sock_set_reusable (sock) != 0);
	if (cerver_network_shares_port (cerver)) errors |= (sock_set_reusable_port (sock) != 0);

	// only the poll () of the cerver waits for its connections
	errors |= !sock_set_blocking (sock, false);

	return errors;

}

static bool cerver_listener_address_is_any (const struct sockaddr_storage *address) {

	return (address->ss_family == AF_INET6) ?
		IN6_IS_ADDR_UNSPECIFIED (&((const struct sockaddr_in6 *) address)->sin6_addr) :
		(((const struct sockaddr_in *) address)->sin_addr.s_addr == htonl (INADDR_ANY));

}

// "::" also takes the IPv4 connections of "0.0.0.0" when it is not only for IPv6
static bool cerver_listener_addresses_overlap (
	const Cerver *cerver,
	const struct sockaddr_storage *a, const struct sockaddr_storage *b
) {

	return !cerver->ipv6_only && (a->ss_family != b->ss_family)
		&& cerver_listener_address_is_any (a) && cerver_listener_address_is_any (b);

}

// with SO_REUSEPORT the same address could be bound twice, also as an IPv4 inside IPv6,
// and its connections would not go to the id that the application expects
static bool cerver_listener_is_repeated (
	const Cerver *cerver, const CerverListener *listener
) {

	bool repeated = false;

	const in_port_t port = cerver_listener_address_port (&listener->address);

	for (u32 id = CERVER_LISTENER_MAIN; port && (id < listener->id) && !repeated; id++) {
		const struct sockaddr_storage *other = cerver_listener_get_address (cerver, id);

		repeated = other && (cerver_listener_address_port (other) == port) && (
			sock_ip_equal ((const struct sockaddr *) other, (const struct sockaddr *) &listener->address)
			|| cerver_listener_addresses_overlap (cerver, other, &listener->address)
		);
	}

	return repeated;

}

static void cerver_listener_open_failed (
	const Cerver *cerver, const CerverListener *listener, const char *reason
) {

	const int error = errno;

	char description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_error (
		"Cerver %s can not listen in %s port %u - %s - errno %d (%s)",
		cerver->info->name,
		listener->any_address ? "every address" : listener->bind_address, listener->port,
		reason, error, strerror_r (error, description, sizeof (description))
	);

	errno = error;

}

// the socket is stored with __atomic, cerver_stop_request () can read it from another thread
// returns 0 on success, 1 on error
static unsigned int cerver_listener_open (
	const Cerver *cerver, CerverListener *listener
) {

	const char *failed = NULL;

	if (cerver_listener_address_init (cerver, listener)) {
		failed = "its address is not valid";
	}

	else if (cerver_listener_is_repeated (cerver, listener)) {
		errno = EADDRINUSE;
		failed = "another listener has its address";
	}

	else {
		const i32 sock = socket (listener->address.ss_family, SOCK_STREAM, 0);
		__atomic_store_n (&listener->sock, sock, __ATOMIC_SEQ_CST);

		if (sock < 0) failed = "failed to create its socket";
		else if (cerver_listener_socket_configure (cerver, listener, sock)) failed = "failed to configure its socket";
		else if (
			bind (sock, (const struct sockaddr *) &listener->address, sock_address_size (&listener->address))
		) failed = "failed to bind its socket";
		else if (
			cerver_listener_read_address (sock, &listener->address, &listener->listening_port)
		) failed = "failed to read its address";
	}

	if (failed) cerver_listener_open_failed (cerver, listener, failed);

	return failed ? 1 : 0;

}

unsigned int cerver_listeners_open (Cerver *cerver) {

	unsigned int errors = 0;

	CerverListener *listener = cerver_listeners_first (cerver);

	// the protocol can change after the listeners were added
	if (listener && (cerver->protocol != PROTOCOL_TCP)) {
		cerver_log_error (
			"Cerver %s can not have more listeners without TCP!",
			cerver->info->name
		);

		errors = 1;
	}

	while (listener && !errors) {
		errors = cerver_listener_open (cerver, listener);
		listener = cerver_listener_next (listener);
	}

	return errors;

}

// a response that follows another one (a pipelined request, a stream) would wait for the ACK of the first, that its
// client delays: the connections take the option from the socket that accepts them, without a system call for each one
int cerver_socket_listen (const Cerver *cerver, const i32 sock) {

	if (cerver->type == CERVER_TYPE_WEB) {
		const int enabled = 1;
		(void) setsockopt (sock, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (int));
	}

	return listen (sock, cerver->connection_queue);

}

// returns 0 on success, 1 on error
static unsigned int cerver_listeners_listen_added (const Cerver *cerver) {

	unsigned int errors = 0;

	const CerverListener *listener = cerver_listeners_first (cerver);
	while (listener && !errors) {
		if (cerver_socket_listen (cerver, listener->sock)) {
			cerver_listener_open_failed (cerver, listener, "listen () failed");
			errors = 1;
		}

		listener = cerver_listener_next (listener);
	}

	return errors;

}

unsigned int cerver_listeners_listen (Cerver *cerver) {

	unsigned int retval = 1;

	if (cerver_socket_listen (cerver, cerver->sock)) {
		cerver_log (
			LOG_TYPE_ERROR, LOG_TYPE_CERVER,
			"Failed to listen in cerver %s socket!",
			cerver->info->name
		);
	}

	else {
		retval = cerver_listeners_listen_added (cerver);
	}

	if (retval) cerver_close_socket (cerver);

	return retval;

}

#pragma endregion

#pragma region end

// only uses atomics and shutdown (), it is called from signal handlers
void cerver_listeners_shutdown (const Cerver *cerver) {

	const CerverListener *listener = cerver_listeners_first (cerver);
	while (listener) {
		const i32 sock = __atomic_load_n (&listener->sock, __ATOMIC_SEQ_CST);
		if (sock >= 0) (void) shutdown (sock, SHUT_RDWR);

		listener = cerver_listener_next (listener);
	}

}

void cerver_listeners_close (Cerver *cerver) {

	CerverListener *listener = cerver_listeners_first (cerver);
	while (listener) {
		const i32 sock = __atomic_exchange_n (&listener->sock, -1, __ATOMIC_SEQ_CST);
		if ((sock >= 0) && close (sock)) {
			cerver_log_error (
				"Failed to close the listener %u of cerver %s!",
				listener->id, cerver->info->name
			);
		}

		listener = cerver_listener_next (listener);
	}

}

#pragma endregion
