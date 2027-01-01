/**
 * @file cerver/http/websockets/registry.h
 * @brief The WebSocket connections of an HTTP cerver: their limit, their rooms, their broadcasts and their stats.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_REGISTRY_H_
#define _CERVER_HTTP_WEBSOCKETS_REGISTRY_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/websocket.h"

/**
 * @defgroup http_websockets_registry Registry
 * @ingroup http_websockets
 * @brief The WebSocket connections of an HTTP cerver, a struct that only cerver knows: its limit, its rooms and
 * its stats are reached with the methods of this group.
 *
 * Only the connections of the server are in the registry; the ones of a client are not in any room. A connection
 * is seen by the counts, the broadcasts, the searches and cerver_http_web_socket_for_each () from the moment its
 * on_open () returned until it ended.
 * @{
 */

/** @brief The default most WebSocket connections of an HTTP cerver; an upgrade above it is answered with 503. */
#define CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_CONNECTIONS			(1 << 10)

/** @brief The memory of the compressions of the connections of an HTTP cerver has no limit. */
#define CERVER_HTTP_WEB_SOCKET_COMPRESSION_NO_LIMIT				0

/** @brief The size of the name of a room, with its terminator. */
#define CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE					(1 << 6)

/** @brief The first close code that is counted on its own; the codes from 1000 to 1015 are counted one by one, the others together. */
#define CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST				1000

/** @brief The number of close codes that are counted on their own. */
#define CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_SIZE					16

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the reasons why an upgrade was rejected: the number, the name, the string and the
 * description (with the status) of each one.
 */
#define CERVER_HTTP_WEB_SOCKET_REJECTION_MAP(XX)																\
	XX(0,	VERSION,		Version,		The Sec-WebSocket-Version was not 13 (426))						\
	XX(1,	BAD_REQUEST,	Bad Request,	The request of the upgrade was not valid (400))					\
	XX(2,	UPGRADE,		Upgrade,		The request had no upgrade to WebSocket (426))					\
	XX(3,	ORIGIN,			Origin,			The origin was not in the whitelist (403))						\
	XX(4,	LIMIT,			Limit,			The cerver had its most connections (503))						\
	XX(5,	APPLICATION,	Application,	on_upgrade () rejected it)

/**
 * @brief The reason why an upgrade was rejected, one `CERVER_HTTP_WEB_SOCKET_REJECTION_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_REJECTION_MAP.
 */
typedef enum CerverHttpWebSocketRejection {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_REJECTION_##name = num,
	CERVER_HTTP_WEB_SOCKET_REJECTION_MAP (XX)
	#undef XX

} CerverHttpWebSocketRejection;

/** @brief The number of rejection reasons. */
#define CERVER_HTTP_WEB_SOCKET_REJECTIONS		6

/**
 * @brief Returns the string of a rejection reason.
 *
 * @param[in] rejection the reason
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_REJECTION_MAP, or "Undefined" for a value out of the
 * table; a static string that must not be freed
 * @since 3.0b-21 (it was http_web_socket_rejection_to_string ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_rejection_to_string (const CerverHttpWebSocketRejection rejection);

/**
 * @brief Sets the most memory that the compressions of the WebSocket connections of an HTTP cerver take.
 *
 * The compression of a new connection that does not fit in what is left is negotiated with the parameters that
 * take the least memory, and without compression when it does not fit either; the connections that were already
 * accepted are not touched. The limit is the one of a CerverHttpWebSocketDeflateBudget of the cerver, that the
 * connections of every endpoint share: an endpoint whose options have a budget of their own uses that one.
 *
 * @param[in,out] http the HTTP cerver
 * @param[in] limit the bytes, #CERVER_HTTP_WEB_SOCKET_COMPRESSION_NO_LIMIT (the default) for no limit
 * @threadsafety Any thread, at any time: it applies to the connections that are accepted from then on.
 * @since 3.0b-21
 */
CERVER_EXPORT void cerver_http_set_web_socket_compression_memory (CerverHttp *http, const size_t limit);

/**
 * @brief Returns the memory that the compressions of the WebSocket connections of an HTTP cerver are counted
 * with: an estimate, see cerver_http_web_socket_deflate_cost ().
 *
 * @param[in] http the HTTP cerver
 * @return the bytes, 0 for a NULL cerver
 * @threadsafety Any thread.
 * @since 3.0b-21
 */
CERVER_EXPORT size_t cerver_http_get_web_socket_compression_memory (const CerverHttp *http);

/**
 * @brief Sets the most WebSocket connections of an HTTP cerver.
 *
 * @param[in,out] http the HTTP cerver
 * @param[in] max_connections the connections, 0 for #CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_CONNECTIONS (the default)
 * @since 3.0b-21 (it was http_cerver_set_web_socket_max_connections ())
 */
CERVER_EXPORT void cerver_http_set_web_socket_max_connections (
	CerverHttp *http, const unsigned int max_connections
);

/**
 * @brief The connections that a count, a broadcast or cerver_http_web_socket_for_each () reaches: the ones
 * that fit every field that is set.
 *
 * @since 3.0b-21
 */
typedef struct CerverHttpWebSocketTarget {

	/** @brief Only the connections of this room, NULL for the ones of any room and of none. */
	const char *room;
	/** @brief Only the connections of this endpoint, NULL for the ones of any. */
	const CerverHttpEndpoint *endpoint;
	/** @brief A connection that is left out, NULL for none. */
	const CerverHttpWebSocket *except;

} CerverHttpWebSocketTarget;

/**
 * @brief Returns the WebSocket connections of a target that are open.
 *
 * @param[in] http the HTTP cerver
 * @param[in] target the target, NULL for every connection
 * @return the number of connections, 0 for a NULL cerver
 * @since 3.0b-21 (it was http_cerver_web_socket_count (), that took a room)
 */
CERVER_EXPORT unsigned int cerver_http_web_socket_count (
	CerverHttp *http, const CerverHttpWebSocketTarget *target
);

/**
 * @brief A copy of the counters of the WebSocket connections of an HTTP cerver, the ones of its metrics.
 */
typedef struct CerverHttpWebSocketStats {

	/** @brief The connections that are open. */
	u64 n_connections;
	/** @brief The connections that were opened. */
	u64 n_opened;
	/** @brief The connections that ended. */
	u64 n_closed;

	/** @brief The upgrades that were rejected, by their CerverHttpWebSocketRejection. */
	u64 n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTIONS];

	/** @brief The data messages that were received. */
	u64 n_messages_received;
	/**
	 * @brief The data messages that were sent.
	 *
	 * The small ones that share a buffer are counted together, when all of it was sent. When a connection ends while
	 * a buffer is being sent, the messages of that buffer that already left whole are not counted.
	 */
	u64 n_messages_sent;
	/** @brief The bytes of the received messages, without compression. */
	u64 n_bytes_received;
	/** @brief The bytes of the sent messages, without compression: they are counted when their messages are. */
	u64 n_bytes_sent;

	/** @brief The connections that failed because a frame was not sent in time, or its send failed. */
	u64 n_slow;
	/** @brief The connections that ended with an error. */
	u64 n_errors;

	/**
	 * @brief The connections that ended with each close code from #CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST (1006
	 * without a close).
	 */
	u64 n_closes[CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_SIZE];
	/** @brief The connections that ended with any other close code. */
	u64 n_closes_other;

	/**
	 * @brief The messages that the queue of their connection did not take.
	 *
	 * @since 3.0b-21, at the end: the fields before it are where they were
	 */
	u64 n_overflows;

} CerverHttpWebSocketStats;

/**
 * @brief Copies the stats of the WebSocket connections of an HTTP cerver.
 *
 * @param[in] http the HTTP cerver
 * @param[out] stats where the stats are copied
 * @retval 0 the stats were copied
 * @retval 1 a NULL argument or a cerver without a registry
 * @since 3.0b-21 (it was http_cerver_web_socket_get_stats ())
 */
CERVER_EXPORT u8 cerver_http_web_sockets_get_stats (
	const CerverHttp *http, CerverHttpWebSocketStats *stats
);

/**
 * @brief Copies the stats of one connection, of the server or of a client: its messages and its bytes; the other
 * values are the ones of a cerver and stay in zero.
 *
 * @param[in] web_socket the connection
 * @param[out] stats where the stats are copied
 * @retval 0 the stats were copied
 * @retval 1 a NULL argument
 * @note A message is counted as sent when its last frame left the queue of its connection. The small ones that share
 * a buffer leave it together: see CerverHttpWebSocketStats::n_messages_sent.
 * @since 3.0b-21 (it was http_web_socket_get_stats ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_get_stats (
	const CerverHttpWebSocket *web_socket, CerverHttpWebSocketStats *stats
);

/**
 * @brief Returns a connection of an HTTP cerver by its id.
 *
 * @param[in] http the HTTP cerver
 * @param[in] id the id of the connection (cerver_http_web_socket_get_id ())
 * @return the connection with a reference that the caller releases (cerver_http_web_socket_release ()), NULL
 * when no open connection has the id
 * @since 3.0b-21
 */
CERVER_EXPORT CerverHttpWebSocket *cerver_http_web_socket_get_with_id (CerverHttp *http, const u64 id);

/**
 * @brief Adds a connection to a room; the room is made with its first connection.
 *
 * @param[in,out] web_socket the connection of the server
 * @param[in] room the name, shorter than #CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE
 * @retval 0 the connection is in the room (also when it already was)
 * @retval 1 a NULL argument, a connection of a client or one that ended, a name that is empty or too long, or
 * no memory
 * @note A connection can join from its on_open (): the broadcasts of its room reach it once that method returned.
 * @since 3.0b-21 (it was http_web_socket_join (); a connection had 16 rooms at most)
 */
CERVER_EXPORT u8 cerver_http_web_socket_join (CerverHttpWebSocket *web_socket, const char *room);

/**
 * @brief Removes a connection from a room; a room without connections is released.
 *
 * @param[in,out] web_socket the connection
 * @param[in] room the name
 * @retval 0 the connection left the room
 * @retval 1 it was not in the room, or a NULL argument
 * @since 3.0b-21 (it was http_web_socket_leave ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_leave (CerverHttpWebSocket *web_socket, const char *room);

/**
 * @brief Removes a connection from every room; cerver does it after the on_close () of a connection.
 *
 * @param[in,out] web_socket the connection, it can be NULL
 * @since 3.0b-21
 */
CERVER_EXPORT void cerver_http_web_socket_leave_all (CerverHttpWebSocket *web_socket);

/**
 * @brief Returns whether a connection is in a room.
 *
 * @param[in] web_socket the connection
 * @param[in] room the name
 * @return true when the connection is in the room
 * @since 3.0b-21 (it was http_web_socket_in_room ())
 */
CERVER_EXPORT bool cerver_http_web_socket_in_room (CerverHttpWebSocket *web_socket, const char *room);

/**
 * @brief Returns the number of rooms of a connection.
 *
 * @param[in] web_socket the connection
 * @return its rooms, 0 for a NULL connection
 * @since 3.0b-21
 */
CERVER_EXPORT unsigned int cerver_http_web_socket_get_rooms_count (CerverHttpWebSocket *web_socket);

/**
 * @brief Sends a message to every connection of a target: it goes to the queue of each one, with its policy and
 * its own compression, without waiting for any of them.
 *
 * @param[in] http the HTTP cerver
 * @param[in] target the target, NULL for every connection
 * @param[in] type CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT or CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY
 * @param[in] data the payload
 * @param[in] size the bytes of the payload
 * @return the connections that took it (cerver_http_web_socket_send_result_taken ()); the ones whose queue had
 * no place, the ones with a stream that is open and the ones that are closing are not counted
 * @since 3.0b-21 (it was http_cerver_web_socket_broadcast () and http_endpoint_web_socket_broadcast (), that sent
 * to one connection after the other and waited for each one up to the broadcast timeout)
 */
CERVER_EXPORT unsigned int cerver_http_web_socket_broadcast (
	CerverHttp *http, const CerverHttpWebSocketTarget *target,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
);

/**
 * @brief Calls a method with every connection of a target, outside of the mutex of the registry, with a reference
 * to each one that is released after its call.
 *
 * @param[in] http the HTTP cerver
 * @param[in] target the target, NULL for every connection
 * @param[in] method the method
 * @param[in] args the arguments of the method
 * @since 3.0b-21 (it was http_cerver_web_socket_for_each (), that took a room)
 */
CERVER_EXPORT void cerver_http_web_socket_for_each (
	CerverHttp *http, const CerverHttpWebSocketTarget *target,
	void (*method)(CerverHttpWebSocket *web_socket, void *args), void *args
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
