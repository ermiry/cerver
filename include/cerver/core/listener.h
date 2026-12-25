/**
 * @file cerver/core/listener.h
 * @brief The other addresses and ports where a cerver listens.
 */

#ifndef _CERVER_CORE_LISTENER_H_
#define _CERVER_CORE_LISTENER_H_

#include <stdbool.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup core_listener Listeners
 * @ingroup core
 * @brief A TCP cerver always listens in its main listener, the address of cerver_set_bind_address () and the port of
 * the cerver, and it can listen in more addresses and ports.
 *
 * The ids of the listeners are consecutive: #CERVER_LISTENER_MAIN is the first one and the others follow it in the
 * order that they were added. They do not change after cerver_start ().
 * @{
 */

/** @brief The id of the main listener: the address of cerver_set_bind_address () and the port of the cerver. */
#define CERVER_LISTENER_MAIN		0

/**
 * @brief A listener that was added to a cerver; the main one is in the fields of the cerver.
 */
struct _CerverListener {

	/** @brief The id of the listener, from 1. */
	u32 id;

	/** @brief The socket, -1 when it is not open; read and written with __atomic. */
	i32 sock;

	/** @brief The port that was asked for, 0 for any free one. */
	u16 port;
	/** @brief The port where it listens, 0 before the cerver starts; read and written with __atomic. */
	u16 listening_port;

	/** @brief It listens in every address of the family of the cerver, without a #bind_address. */
	bool any_address;
	/** @brief The literal address that it binds. */
	char bind_address[CERVER_BIND_ADDRESS_SIZE];
	/** @brief The address that the socket is bound to, with its real port. */
	struct sockaddr_storage address;

	/** @brief The connections that it accepted; read and written with __atomic. */
	u64 accepted;

	/** @brief The next listener, NULL in the last one; read and written with __atomic. */
	struct _CerverListener *next;

	/**
	 * @brief What the listener does with TLS, see cerver_listener_set_tls ().
	 * @since 3.0b-24
	 */
	CerverListenerTls tls;

};

/** @brief A listener that was added to a cerver, see struct _CerverListener. */
typedef struct _CerverListener CerverListener;

/**
 * @brief Adds another address where a TCP cerver listens.
 *
 * The backlog, SO_REUSEADDR, SO_REUSEPORT and IPV6_V6ONLY are the ones of the cerver when it starts, for all of its
 * listeners. The start is all or nothing: if a listener can not bind its address or listen, the cerver does not start.
 *
 * @param[in,out] cerver the cerver
 * @param[in] address the literal IPv4 or IPv6 address, NULL for every address of the family that the cerver uses when
 * it starts, which cerver_set_bind_address () also sets
 * @param[in] port the port, 0 for any free one, see cerver_listener_get_port ()
 * @param[out] listener_id the id of the new listener, it can be NULL
 * @retval 0 the listener was added
 * @retval 1 the cerver is NULL, has already started or uses UDP, the address is not a valid ip, or the listener could
 * not be allocated
 * @note Call it before cerver_start (), from only one thread at a time.
 * @note With it, CERVER_HANDLER_TYPE_THREADS waits in a poll (), as CERVER_HANDLER_TYPE_POLL: any signal that has a
 * handler and arrives to the thread of cerver_start () stops the cerver, also with SA_RESTART.
 * @warning "0.0.0.0" and "::" in the same port need cerver_set_ipv6_only (): without it the IPv6 one also takes the
 * IPv4 connections, and the cerver does not start.
 * @warning A cerver with CERVER_HANDLER_TYPE_EVENTS and more than one I/O thread (cerver_set_io_threads ()), or one
 * for each processor, the default of a web cerver, also in a machine with only one, sets SO_REUSEPORT in the
 * sockets of all its listeners, also when the cerver did not ask for it: each loop binds its own socket to the
 * address of each listener. With it the
 * kernel lets two listeners bind addresses that overlap in the same port ("0.0.0.0" and "127.0.0.1"), that without
 * it would stop the start: the cerver starts, and the kernel decides which listener takes a connection to an
 * address that both cover.
 * @since 1.9.6
 */
CERVER_EXPORT unsigned int cerver_listener_add (
	Cerver *cerver, const char *address, const u16 port, u32 *listener_id
);

/**
 * @brief Returns how many listeners a cerver has, with the main one.
 *
 * @param[in] cerver the cerver
 * @return the listeners, 1 without cerver_listener_add (), 0 for a NULL cerver
 * @since 1.9.6
 */
CERVER_EXPORT u32 cerver_get_n_listeners (const Cerver *cerver);

/**
 * @brief Returns the port of a listener: the real one after the cerver bound it, also when it asked for the port 0.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the id, #CERVER_LISTENER_MAIN for the port of the cerver
 * @return the port, the one that was asked for before the cerver starts; 0 for a NULL cerver or an unknown id
 * @threadsafety Safe from any thread, the real port is already set in CERVER_EVENT_STARTED.
 * @since 1.9.6
 */
CERVER_EXPORT u16 cerver_listener_get_port (
	const Cerver *cerver, const u32 listener_id
);

/**
 * @brief Returns how many connections a listener has accepted, also the ones that the cerver rejected after it,
 * but not the ones that it closed because the process had no more file descriptors.
 *
 * @param[in] cerver the cerver
 * @param[in] listener_id the id, #CERVER_LISTENER_MAIN for the main one
 * @return the connections, 0 for a NULL cerver or an unknown id
 * @threadsafety Safe from any thread.
 * @since 1.9.6
 */
CERVER_EXPORT u64 cerver_listener_get_accepted (
	const Cerver *cerver, const u32 listener_id
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
