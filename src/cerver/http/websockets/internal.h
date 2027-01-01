/**
 * @file http/websockets/internal.h
 * @internal
 * @brief What only cerver knows of its WebSocket connections: their settings, the handshake of an upgrade, the
 * fields of a connection and the methods that only cerver calls.
 *
 * This header is not installed, the ones of include/ only have the types and their API.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_INTERNAL_H_
#define _CERVER_HTTP_WEBSOCKETS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/context.h"
#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/message.h"
#include "cerver/http/websockets/output.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/transport.h"
#include "cerver/http/websockets/websocket.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _HttpReceive;
struct CerverHttpWebSocketClient;
struct CerverHttpWebSocketRoom;
struct CerverReceive;

#pragma region settings

/** @internal @brief A setting that a group passes to its subgroups and endpoints: the handlers. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_HANDLERS				(1 << 0)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the max message. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_MAX_MESSAGE			(1 << 1)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the subprotocols. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_PROTOCOLS			(1 << 2)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the compression. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_COMPRESSION			(1 << 3)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the check of the Origin. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_ORIGIN				(1 << 4)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the pings. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_PING					(1 << 5)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the close timeout. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_CLOSE_TIMEOUT		(1 << 6)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the send timeout. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_SEND_TIMEOUT			(1 << 7)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the size of the queue. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_QUEUE_SIZE			(1 << 8)
/** @internal @brief A setting that a group passes to its subgroups and endpoints: the policy of the queue. */
#define CERVER_HTTP_WEB_SOCKET_SETTING_OVERFLOW				(1 << 9)

/**
 * @internal
 * @brief The settings of the WebSocket connections of an HTTP cerver, a group, an endpoint or a client.
 */
struct CerverHttpWebSocketSettings {

	/** @internal @brief The CERVER_HTTP_WEB_SOCKET_SETTING_* flags of the settings that were set. */
	unsigned int set;

	/** @internal @brief The methods of the connections. */
	CerverHttpWebSocketHandlers handlers;

	/** @internal @brief The most bytes of a message, also of each frame. */
	size_t max_message;

	/** @internal @brief The bytes of data that can wait to be sent to a connection. */
	size_t queue_size;
	/** @internal @brief What a send does when its message does not fit in the queue. */
	CerverHttpWebSocketOverflow overflow;

	/**
	 * @internal
	 * @brief The subprotocols, in the order of preference of the server, owned by who set them; the settings
	 * that inherit them and the copy of a connection only keep the reference.
	 */
	char **protocols;
	/** @internal @brief The number of subprotocols. */
	unsigned int n_protocols;

	/** @internal @brief The options of permessage-deflate. */
	CerverHttpWebSocketDeflateOptions compression;

	/** @internal @brief The Origin of the upgrade must be in the origins whitelist of the cerver (403 if not). */
	bool origin_check;

	/** @internal @brief The milliseconds without receiving anything before a ping, 0 disables the pings. */
	unsigned int ping_interval;
	/** @internal @brief The milliseconds to answer a ping. */
	unsigned int pong_timeout;

	/** @internal @brief The milliseconds that wait for the close frame of the peer. */
	unsigned int close_timeout;

	/** @internal @brief The milliseconds of the first frame of the queue, 0 uses the send timeout of the HTTP cerver. */
	unsigned int send_timeout;

};

/**
 * @internal
 * @brief Sets the default settings, with nothing set.
 *
 * @param[out] settings the settings
 */
CERVER_HIDDEN void cerver_http_web_socket_settings_init (CerverHttpWebSocketSettings *settings);

/**
 * @internal
 * @brief Releases what the settings own (their subprotocols).
 *
 * @param[in,out] settings the settings
 */
CERVER_HIDDEN void cerver_http_web_socket_settings_end (CerverHttpWebSocketSettings *settings);

/**
 * @internal
 * @brief Takes from a source the settings that were not set in the resolved ones; the resolved settings only keep
 * references.
 *
 * @param[in,out] resolved the settings that inherit
 * @param[in] source the settings of the group, or of the HTTP cerver
 */
CERVER_HIDDEN void cerver_http_web_socket_settings_inherit (
	CerverHttpWebSocketSettings *resolved, const CerverHttpWebSocketSettings *source
);

#pragma endregion

#pragma region handshake

/**
 * @internal
 * @brief What the server learned in the request of an upgrade, until its connection starts.
 */
typedef struct CerverHttpWebSocketHandshake {

	/** @internal @brief The Sec-WebSocket-Accept of the response. */
	char accept[CERVER_HTTP_WEB_SOCKET_ACCEPT_SIZE];
	/** @internal @brief The subprotocol of the response, NULL for none. */
	char *protocol;

	/** @internal @brief permessage-deflate was negotiated. */
	bool compression;
	/** @internal @brief Its parameters. */
	CerverHttpWebSocketDeflateParameters deflate;

	/** @internal @brief The upgrade holds a place of the registry. */
	bool reserved;

	/** @internal @brief The data of the connection. */
	void *data;
	/** @internal @brief Releases the data of the connection. */
	void (*delete_data)(void *);

	/** @internal @brief The decoded data that the connection adopted. */
	void *decoded_data;
	/** @internal @brief Releases the decoded data. */
	void (*delete_decoded_data)(void *);

	/** @internal @brief The bytes that arrived after the request, the first ones of the connection. */
	u8 *pending;
	/** @internal @brief The number of those bytes. */
	size_t pending_size;

} CerverHttpWebSocketHandshake;

/**
 * @internal
 * @brief Releases the handshake of an upgrade.
 *
 * @param[in] handshake the handshake, it can be NULL
 */
CERVER_HIDDEN void cerver_http_web_socket_handshake_delete (CerverHttpWebSocketHandshake *handshake);

#pragma endregion

#pragma region connection

/** @internal @brief Something asked of the loop of a connection: its queue has frames to send. */
#define CERVER_HTTP_WEB_SOCKET_ASK_OUTPUT				(1 << 0)
/** @internal @brief Something asked of the loop of a connection: the close that the application asked for. */
#define CERVER_HTTP_WEB_SOCKET_ASK_CLOSE				(1 << 1)
/** @internal @brief Something asked of the loop of a connection: the close 1001 of a cerver that ends. */
#define CERVER_HTTP_WEB_SOCKET_ASK_GO_AWAY				(1 << 2)
/** @internal @brief Something asked of the loop of a connection: the end without a closing handshake. */
#define CERVER_HTTP_WEB_SOCKET_ASK_ABORT				(1 << 3)
/** @internal @brief Something asked of the loop of a connection: the close 1008 of a queue that overflowed. */
#define CERVER_HTTP_WEB_SOCKET_ASK_OVERFLOW				(1 << 4)
/** @internal @brief Something asked of the loop of a connection: its end, it failed out of its own methods. */
#define CERVER_HTTP_WEB_SOCKET_ASK_END					(1 << 5)
/** @internal @brief Something asked of the loop of a connection: the job of its handlers ended. */
#define CERVER_HTTP_WEB_SOCKET_ASK_JOB_DONE				(1 << 6)
/** @internal @brief Something asked of the loop of a connection: its pool dropped the job of its handlers. */
#define CERVER_HTTP_WEB_SOCKET_ASK_JOB_DROPPED			(1 << 7)
/** @internal @brief Something asked of the loop of a connection: another turn for the bytes that it has not parsed. */
#define CERVER_HTTP_WEB_SOCKET_ASK_PENDING				(1 << 8)

/** @internal @brief Something asked of the loop of a connection: a turn for its transport, that has something to tell. */
#define CERVER_HTTP_WEB_SOCKET_ASK_TRANSPORT			(1 << 9)

/** @internal @brief What an application asks: nothing of it is taken once the connection ended. */
#define CERVER_HTTP_WEB_SOCKET_ASK_APPLICATION			(									\
	CERVER_HTTP_WEB_SOCKET_ASK_OUTPUT | CERVER_HTTP_WEB_SOCKET_ASK_CLOSE							\
	| CERVER_HTTP_WEB_SOCKET_ASK_GO_AWAY | CERVER_HTTP_WEB_SOCKET_ASK_ABORT							\
	| CERVER_HTTP_WEB_SOCKET_ASK_OVERFLOW | CERVER_HTTP_WEB_SOCKET_ASK_END							\
)

/** @internal @brief What the end of a connection waits for: the backend ends its operations. */
#define CERVER_HTTP_WEB_SOCKET_WAIT_STOP				(1 << 0)
/** @internal @brief What the end of a connection waits for: the job of its handlers. */
#define CERVER_HTTP_WEB_SOCKET_WAIT_JOB					(1 << 1)
/** @internal @brief What the end of a connection waits for: its loop takes it from its queue. */
#define CERVER_HTTP_WEB_SOCKET_WAIT_GIVEN				(1 << 2)
/** @internal @brief What the end of a connection waits for: a place in its pool for its last events. */
#define CERVER_HTTP_WEB_SOCKET_WAIT_PLACE				(1 << 3)

/**
 * @internal
 * @brief The steps of the end of a connection: each one sets the next before it does its work, so none runs twice.
 */
typedef enum CerverHttpWebSocketEnd {

	/** @internal @brief The connection has not ended. */
	CERVER_HTTP_WEB_SOCKET_END_NONE				= 0,
	/** @internal @brief Next: on_error () and on_close () are given to the application. */
	CERVER_HTTP_WEB_SOCKET_END_EVENTS			= 1,
	/** @internal @brief Next: the connection leaves its rooms and its socket is closed. */
	CERVER_HTTP_WEB_SOCKET_END_LEAVE			= 2,
	/** @internal @brief Next: the connection leaves its loop and its registry. */
	CERVER_HTTP_WEB_SOCKET_END_REMOVE			= 3,
	/** @internal @brief Next: the reference of the loop is released. */
	CERVER_HTTP_WEB_SOCKET_END_RELEASE			= 4

} CerverHttpWebSocketEnd;

/**
 * @internal
 * @brief A message that is sent in pieces.
 */
typedef struct CerverHttpWebSocketStream {

	/** @internal @brief A stream is open: the other messages are not taken. */
	bool open;
	/** @internal @brief The opcode of the message. */
	u8 type;
	/** @internal @brief Its first frame was already taken, the next ones are continuations. */
	bool started;
	/** @internal @brief The message is compressed. */
	bool compressed;
	/** @internal @brief The bytes of the pieces that were taken, without compression. */
	size_t size;

} CerverHttpWebSocketStream;

/**
 * @internal
 * @brief The transport of a connection whose socket carries the records of a TLS (`wss`). Its loop gives its TLS
 * what its socket read, one read of its plaintext in each turn, and sends what its TLS wrote: a frame left when
 * nothing of it waits in its TLS anymore. Only the loop of the connection uses it.
 */
typedef struct CerverHttpWebSocketSecure {

	/** @internal @brief The bytes of the first frame of the output that its TLS took and that were not counted as sent yet. */
	size_t written;
	/** @internal @brief The backend has a block of its TLS: nothing else of it goes to its socket until that send ends. */
	bool lent;
	/** @internal @brief The send of the backend has only what its TLS wrote by itself, no frame. */
	bool flushing;
	/** @internal @brief Its TLS has no whole record to read: its socket is asked, not its TLS again. */
	bool starved;
	/** @internal @brief No frame was half sent when the connection ended: a close_notify would not hide a truncation. */
	bool whole;
	/** @internal @brief Its close_notify was written, once. */
	bool closed;
	/** @internal @brief Its session failed: nothing is read or written anymore, only its alert is left. */
	bool failed;

} CerverHttpWebSocketSecure;

/**
 * @internal
 * @brief A WebSocket connection, of the server or of a client: a source of its event loop.
 */
struct CerverHttpWebSocket {

	/** @internal @brief The source of the loop, first: the loop gives it back as the connection. */
	EventSource source;

	/** @internal @brief What carries its bytes, never NULL. */
	const CerverHttpWebSocketTransport *transport;
	/** @internal @brief The stream of HTTP/2 that carries it, NULL for one with its own socket; only of the loop. */
	struct HttpConnection *tunnel;

	/** @internal @brief The id, that no other connection of the process has. */
	u64 id;
	/** @internal @brief The side of the connection. */
	CerverHttpWebSocketRole role;
	/** @internal @brief The state, a CerverHttpWebSocketState, with __atomic. */
	unsigned int state;
	/** @internal @brief The references: the one of its loop, and the ones of who retained it; with __atomic. */
	unsigned int references;
	/** @internal @brief The first error, a CerverHttpWebSocketError, with __atomic. */
	unsigned int error;

	/** @internal @brief The cerver of a connection of the server, or the one of its client; NULL without one. */
	struct _Cerver *cerver;
	/** @internal @brief The HTTP cerver of a connection of the server. */
	CerverHttp *http;
	/** @internal @brief The endpoint of a connection of the server. */
	const CerverHttpEndpoint *endpoint;
	/** @internal @brief The client of a connection of a client, NULL once the connection ended; with its mutex. */
	struct CerverHttpWebSocketClient *client;
	/** @internal @brief The connection of the peer of a connection of the server, dropped when it ends. */
	Connection *peer;

	/**
	 * @internal @brief The TLS of a connection of the server whose upgrade came through one (`wss`), NULL without it:
	 * the one of its HTTP connection, that gave it with its socket. Only its loop uses it, and deletes it.
	 */
	struct _TlsConnection *tls;
	/** @internal @brief The state of its transport with TLS, only of the loop. */
	CerverHttpWebSocketSecure secure;

	/** @internal @brief A copy of the settings that the connection started with. */
	CerverHttpWebSocketSettings settings;

	/** @internal @brief The address of the peer. */
	char ip[CONNECTION_IP_SIZE];
	/** @internal @brief The path of the request of the upgrade. */
	String *path;
	/** @internal @brief Its query, NULL without one. */
	String *query;
	/** @internal @brief The subprotocol that was agreed, NULL for none. */
	char *protocol;

	/** @internal @brief The data of the application. */
	void *data;
	/** @internal @brief Releases the data of the application. */
	void (*delete_data)(void *);
	/** @internal @brief The decoded data that the connection adopted in on_upgrade (). */
	void *decoded_data;
	/** @internal @brief Releases the decoded data. */
	void (*delete_decoded_data)(void *);

	/** @internal @brief The receiver of the frames, only of the loop. */
	CerverHttpWebSocketReceiver receiver;
	/**
	 * @internal @brief The bytes that the connection has and has not parsed: the ones that arrived with the
	 * handshake, or what was left of a read when its turn ended. Nothing is read while there are some.
	 */
	u8 *pending;
	/** @internal @brief The number of those bytes. */
	size_t pending_size;
	/** @internal @brief The ones of them that were parsed: a turn goes on from here, nothing is copied again. */
	size_t pending_offset;
	/** @internal @brief The events that the handlers were told in the turn of the loop that runs, only of the loop. */
	unsigned int turn;
	/** @internal @brief The backend was asked for a read. */
	bool reading;
	/** @internal @brief The peer broke the protocol: what it sends is not parsed anymore, until it ends. */
	bool discarding;

	/** @internal @brief The frames that wait to be sent. */
	CerverHttpWebSocketOutput output;

	/** @internal @brief What the application is told, and where. */
	CerverHttpWebSocketEvents events;

	/** @internal @brief Protects the compressor and the stream, for each call of a send. */
	pthread_mutex_t message_mutex;
	/** @internal @brief The compression that was negotiated, NULL without it. */
	CerverHttpWebSocketDeflate *deflate;
	/** @internal @brief The message that is sent in pieces. */
	CerverHttpWebSocketStream stream;

	/** @internal @brief The close frame of this side is in the queue or was sent, only of the loop. */
	bool closing;
	/** @internal @brief The close frame was sent whole, only of the loop. */
	bool close_sent;
	/** @internal @brief The ping of the loop waits in the queue: the time of its pong starts when it was sent. */
	bool ping_sending;
	/** @internal @brief The close frame of the peer arrived, only of the loop. */
	bool close_received;
	/**
	 * @internal @brief The close frame that answers the peer waits for the handlers of the messages that came before
	 * it, so what they send leaves first, only of the loop.
	 */
	bool close_waits;
	/** @internal @brief The code of that close frame, 0 for one without a code. */
	u16 close_waits_code;
	/** @internal @brief The cerver ends: the connection is closed with 1001. */
	bool going_away;
	/** @internal @brief The code that on_close () reports. */
	u16 close_code;
	/** @internal @brief The reason that on_close () reports. */
	char close_reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1];
	/** @internal @brief The bytes of the reason. */
	size_t close_reason_length;

	/** @internal @brief When the next ping is sent, in the milliseconds of the loop; 0 for never. */
	u64 ping_at;
	/** @internal @brief Until when the pong of a ping is waited for, 0 without one. */
	u64 pong_until;
	/** @internal @brief Until when the end of the closing handshake is waited for, 0 without one. */
	u64 close_until;
	/** @internal @brief Until when the first frame of the queue can be sent, 0 with an empty queue. */
	u64 output_until;
	/** @internal @brief When the time of the first frame of the queue started. @since 3.0b-50 */
	u64 output_from;
	/** @internal @brief What its loop had worked by then, event_loop_busy_time (). @since 3.0b-50 */
	u64 output_busy;
	/** @internal @brief The bytes that its socket took, of every frame. @since 3.0b-50 */
	u64 output_bytes;
	/** @internal @brief #output_bytes when the time of the first frame started, or ended the last time. @since 3.0b-50 */
	u64 output_seen;
	/** @internal @brief The time of the first frame already ended once: it goes on only while its socket takes bytes. @since 3.0b-50 */
	bool output_again;
	/** @internal @brief When the job of the handlers is given again to a pool that had no place, 0 without one. */
	u64 retry_at;
	/** @internal @brief The time that the timer of the source is armed for, 0 when it is not. */
	u64 timer_at;
	/**
	 * @internal @brief What was left of #pong_until when the reads stopped, for a job of a pool or for bytes that
	 * wait for their turn, 0 without one.
	 */
	u64 pong_left;
	/** @internal @brief What was left of #close_until when the reads stopped, 0 without one. */
	u64 close_left;
	/**
	 * @internal @brief The reads wait, for the handlers of a pool or for the bytes that were read and wait for
	 * their turn: #pong_left and #close_left hold their times.
	 */
	bool held;
	/**
	 * @internal @brief Something was read after the close frame left, or the one that answers the peer waits for the
	 * handlers: the reads that wait do not hold the time of the closing handshake anymore.
	 */
	bool unheld;

	/** @internal @brief The code of the close that the application asked for, with the mutex of the queue. */
	u16 asked_code;
	/** @internal @brief The reason of that close, with the mutex of the queue. */
	char asked_reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1];
	/** @internal @brief The bytes of that reason. */
	size_t asked_reason_length;

	/** @internal @brief The CERVER_HTTP_WEB_SOCKET_ASK_* flags that wait for the loop, with the mutex of the queue. */
	unsigned int asked;
	/** @internal @brief The source waits in the queue of its loop, with the mutex of the queue. */
	bool given;
	/** @internal @brief The source left its loop: nothing is asked anymore, with the mutex of the queue. */
	bool gone;

	/** @internal @brief The methods of the source that are running, only of the loop. */
	unsigned int depth;
	/** @internal @brief The connection ends when its outermost method returns, only of the loop. */
	bool ending;
	/** @internal @brief The next step of its end, only of the loop. */
	CerverHttpWebSocketEnd end;
	/** @internal @brief The CERVER_HTTP_WEB_SOCKET_WAIT_* flags that the end waits for, only of the loop. */
	unsigned int waits;

	/** @internal @brief The previous connection of the list of the registry, with its mutex. */
	struct CerverHttpWebSocket *previous;
	/** @internal @brief The next connection of the list of the registry, with its mutex. */
	struct CerverHttpWebSocket *next;
	/** @internal @brief The connection is in the list of the registry, with its mutex. */
	bool listed;
	/** @internal @brief on_open () returned: the broadcasts and the searches see it, with the mutex of the registry. */
	bool visible;
	/**
	 * @internal @brief The end of the connection is in the stats, with the mutex of the registry: before its
	 * on_close (), so the application never sees as open a connection whose end it was told.
	 */
	bool counted;
	/** @internal @brief The connection left its rooms for good, with the mutex of the registry. */
	bool left;
	/** @internal @brief The rooms of the connection, with the mutex of the registry. */
	struct CerverHttpWebSocketRoom **rooms;
	/** @internal @brief The number of rooms. */
	unsigned int n_rooms;
	/** @internal @brief The places of #rooms. */
	unsigned int rooms_capacity;

	/** @internal @brief The data messages that were received, the same that its cerver counts; with __atomic. */
	u64 n_messages_received;
	/** @internal @brief The data messages that were sent; with __atomic. */
	u64 n_messages_sent;
	/** @internal @brief The bytes of the received messages, without compression; with __atomic. */
	u64 n_bytes_received;
	/** @internal @brief The bytes of the sent messages, without compression; with __atomic. */
	u64 n_bytes_sent;
	/** @internal @brief The pings that were sent. */
	u64 n_pings;

};

/**
 * @internal
 * @brief Returns whether a close can be sent: its code is one that an endpoint sends, and its reason fits and is
 * UTF-8.
 *
 * @param[in] code the code
 * @param[in] reason the reason, NULL for none
 * @return true if it can be sent
 */
CERVER_HIDDEN bool cerver_http_web_socket_close_is_valid (const u16 code, const char *reason);

/**
 * @internal
 * @brief Creates a connection with a copy of its settings and one reference, the one of its loop.
 *
 * @param[in] role the role of the connection
 * @param[in] settings the settings
 * @return the new connection, NULL if it could not be created
 */
CERVER_PRIVATE CerverHttpWebSocket *cerver_http_web_socket_create (
	const CerverHttpWebSocketRole role, const CerverHttpWebSocketSettings *settings
);

/**
 * @internal
 * @brief Sets the compression that was negotiated.
 *
 * @param[in,out] web_socket the connection
 * @param[in] parameters the parameters that were agreed
 * @param[in] options the options
 * @retval 0 the compression was set
 * @retval 1 it could not be created
 */
CERVER_HIDDEN u8 cerver_http_web_socket_set_compression (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketDeflateParameters *parameters,
	const CerverHttpWebSocketDeflateOptions *options
);

/**
 * @internal
 * @brief Sets the first error of a connection, the one that on_error () reports.
 *
 * @param[in,out] web_socket the connection
 * @param[in] error the error
 * @threadsafety Any thread: only the first one is kept.
 */
CERVER_HIDDEN void cerver_http_web_socket_set_error (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketError error
);

/**
 * @internal
 * @brief Sets the code and the reason that on_close () reports.
 *
 * @param[in,out] web_socket the connection
 * @param[in] code the code
 * @param[in] reason the reason, it can be NULL
 * @param[in] length the bytes of the reason
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_set_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason, const size_t length
);

/**
 * @internal
 * @brief Counts some data messages whose last frames were sent together.
 *
 * @param[in,out] web_socket the connection
 * @param[in] messages how many
 * @param[in] size the bytes of all of them, without compression
 */
CERVER_HIDDEN void cerver_http_web_socket_count_sent (
	CerverHttpWebSocket *web_socket, const u32 messages, const size_t size
);

/**
 * @internal
 * @brief Counts the bytes of a message that was received, and the message when it ended.
 *
 * @param[in,out] web_socket the connection
 * @param[in] size the bytes
 * @param[in] message true for the end of a data message
 */
CERVER_HIDDEN void cerver_http_web_socket_count_received (
	CerverHttpWebSocket *web_socket, const size_t size, const bool message
);

/**
 * @internal
 * @brief Counts a message that the queue of a connection did not take.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_count_rejected (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Queues a control frame of a connection.
 *
 * @param[in,out] web_socket the connection
 * @param[in] opcode a ping, a pong or a close
 * @param[in] payload the payload, it can be NULL with a size of 0
 * @param[in] size the bytes of the payload
 * @return true when the frame waits to be sent
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool cerver_http_web_socket_send_control (
	CerverHttpWebSocket *web_socket, const u8 opcode, const u8 *payload, const size_t size
);

/**
 * @internal
 * @brief Queues the close frame of a connection, after everything that it took.
 *
 * @param[in,out] web_socket the connection
 * @param[in] code the code, 0 for a frame without a payload
 * @param[in] reason the reason, it can be NULL
 * @param[in] length the bytes of the reason
 * @return true when the frame waits to be sent
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN bool cerver_http_web_socket_send_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason, const size_t length
);

/**
 * @internal
 * @brief Creates the connection of the server of an upgraded request, with what its handshake learned.
 *
 * @param[in] cr the receive of the connection
 * @param[in] http_receive the receive of the request
 * @param[in,out] handshake the handshake, the connection takes its data, its protocol and its pending bytes
 * @return the new connection, NULL if it could not be created
 */
CERVER_HIDDEN CerverHttpWebSocket *cerver_http_web_socket_server_create (
	struct CerverReceive *cr, struct _HttpReceive *http_receive, CerverHttpWebSocketHandshake *handshake
);

#pragma endregion

#pragma region loop

/**
 * @internal
 * @brief Starts the connection of the server of an upgraded request in the event loop of its request: it takes
 * its socket, the connection of its peer and the place that its upgrade reserved.
 *
 * @param[in,out] loop the loop of the request, the current one
 * @param[in,out] cr the receive of the connection
 * @param[in,out] http_receive the receive of the request
 * @param[in,out] tls the TLS that the socket of the request carries, NULL without one: it is of the connection
 * when it started, that deletes it in its loop, and still of the caller when it did not
 * @return true when it started, also when the connection already ended: the caller must not drop the connection
 * of the peer
 */
CERVER_PRIVATE bool cerver_http_web_socket_start (
	EventLoop *loop, struct CerverReceive *cr, struct _HttpReceive *http_receive, struct _TlsConnection *tls
);

/**
 * @internal
 * @brief Starts the connection of the server of a request that asked for a WebSocket in a stream of HTTP/2, once its
 * response was sent: it takes the stream, whose client can go on with others.
 *
 * @param[in,out] tunnel the stream, in its loop, with the request
 * @return true when it started, also when the connection already ended: the stream ends with it
 */
CERVER_HIDDEN bool cerver_http_web_socket_start_tunnel (struct HttpConnection *tunnel);

/**
 * @internal
 * @brief An operation of a transport without a backend ended, in the turn of the transport.
 *
 * @param[in,out] web_socket the connection
 * @param[in] completion the completion
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_transport_completed (
	CerverHttpWebSocket *web_socket, const EventCompletion *completion
);

/**
 * @internal
 * @brief Adds an open connection to a loop, as a source with its socket, and tells its application that it opened.
 *
 * @param[in,out] loop the loop, the current one
 * @param[in,out] web_socket the connection, with its reference of the loop
 * @param[in] fd its socket, that no source of the backend has, -1 for a stream of HTTP/2
 * @return true when it was added; false for a loop that ends: the caller still owns the connection and its socket
 * @threadsafety Only the thread of the loop.
 */
CERVER_HIDDEN bool cerver_http_web_socket_loop_add (
	EventLoop *loop, CerverHttpWebSocket *web_socket, const int fd
);

/**
 * @internal
 * @brief Returns whether the current thread is the one of the loop of a connection.
 *
 * @param[in] web_socket the connection
 * @return true in the thread of its loop
 */
CERVER_HIDDEN bool cerver_http_web_socket_loop_is_current (const CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Asks the loop of a connection for something: its source is given once, the next ones only add their
 * flags while it waits in the queue of its loop.
 *
 * What an application asks is not taken once the connection ended; nothing is, once it left its loop.
 *
 * @param[in,out] web_socket the connection
 * @param[in] flags the CERVER_HTTP_WEB_SOCKET_ASK_* flags
 * @return true when the loop will see the flags
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool cerver_http_web_socket_loop_ask (CerverHttpWebSocket *web_socket, const unsigned int flags);

/**
 * @internal
 * @brief cerver_http_web_socket_loop_ask () for a thread that has the mutex of the queue of the connection.
 *
 * @param[in,out] web_socket the connection
 * @param[in] flags the CERVER_HTTP_WEB_SOCKET_ASK_* flags
 * @return true when the loop will see the flags
 */
CERVER_HIDDEN bool cerver_http_web_socket_loop_ask_locked (
	CerverHttpWebSocket *web_socket, const unsigned int flags
);

/**
 * @internal
 * @brief A connection failed: its first error is kept and it ends when the outermost method of its source
 * returns, never under a handler.
 *
 * @param[in,out] web_socket the connection
 * @param[in] error the error
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_failed (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketError error
);

/**
 * @internal
 * @brief The queue of a connection that closes when it overflows did not take a message: the data that waits
 * and was not started is dropped, and the close with 1008 follows the frame that the backend has. Out of the
 * methods of the connection, in a handler of another one of its loop, it only asks its loop to do it in the turn
 * of the connection.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_overflowed (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The backend got the first bytes of the first frame of the queue: its time starts.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_output_started (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The time of the first frame of the queue counts from a time of its loop: its send timeout ends after it,
 * without what its loop works meanwhile.
 *
 * @param[in,out] web_socket the connection
 * @param[in] from the time, EventLoop::now when it was read
 * @param[in] busy what its loop had worked at that time, event_loop_busy_time () read with it
 * @threadsafety Only the thread of the event loop of the connection.
 * @since 3.0b-50
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_output_from (
	CerverHttpWebSocket *web_socket, const u64 from, const u64 busy
);

/**
 * @internal
 * @brief The queue has no frames: no time runs for it.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_output_rested (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief A ping of the connection was sent whole: the time of the pong of the one of its loop starts.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_ping_sent (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The close frame of the connection was sent whole: the closing handshake goes on.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_close_sent (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The reads of a connection stop while a job of its handlers runs, and go on after it: the times that
 * only what the peer sends can end are held meanwhile.
 *
 * @param[in,out] web_socket the connection
 * @param[in] held true when the job starts, false when it ended
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_loop_reads_held (CerverHttpWebSocket *web_socket, const bool held);

#pragma endregion

#pragma region registry

/** @internal @brief The lists of the rooms of a registry: a room is in the one of the hash of its name. */
#define CERVER_HTTP_WEB_SOCKET_ROOMS_BUCKETS			256

/**
 * @internal
 * @brief A room: the connections that joined it.
 */
typedef struct CerverHttpWebSocketRoom {

	/** @internal @brief The name of the room. */
	char name[CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE];
	/** @internal @brief The next room with the same hash. */
	struct CerverHttpWebSocketRoom *next;

	/** @internal @brief The connections of the room. */
	CerverHttpWebSocket **members;
	/** @internal @brief The number of connections. */
	unsigned int n_members;
	/** @internal @brief The places of #members. */
	unsigned int capacity;

} CerverHttpWebSocketRoom;

/**
 * @internal
 * @brief The WebSocket connections of an HTTP cerver, and their stats.
 */
typedef struct CerverHttpWebSocketRegistry {

	/** @internal @brief Protects the list, the counts and the rooms. */
	pthread_mutex_t mutex;
	/** @internal @brief Tells the drain of the cerver that a connection or a reserved place left, with the monotonic clock. */
	pthread_cond_t cond;

	/** @internal @brief Every connection, from its creation until it left its loop; the ones that the application sees are visible. */
	CerverHttpWebSocket *first;
	/** @internal @brief The number of connections of the list. */
	unsigned int count;
	/** @internal @brief The connections of the list whose end was not counted: the ones that the stats tell as open. */
	unsigned int open;
	/** @internal @brief The places of the upgrades that have not started their connection. */
	unsigned int reserved;
	/** @internal @brief The most connections, with the reserved places. */
	unsigned int max_connections;

	/**
	 * @internal @brief The memory that the compressions of the connections of the cerver share, without a limit
	 * until one is set; of the registry from its creation, so it is read without its mutex.
	 */
	CerverHttpWebSocketDeflateBudget *compression_budget;

	/** @internal @brief The cerver ends: no place is reserved, and a connection that opens is closed with 1001. */
	bool stopping;

	/** @internal @brief The clients that the event loops of the cerver run: they are closed with it. */
	struct CerverHttpWebSocketClient *clients;

	/** @internal @brief The rooms, by the hash of their name. */
	CerverHttpWebSocketRoom *rooms[CERVER_HTTP_WEB_SOCKET_ROOMS_BUCKETS];

	/** @internal @brief The connections that were opened. */
	u64 n_opened;
	/** @internal @brief The connections that ended. */
	u64 n_closed;
	/** @internal @brief The upgrades that were rejected, by their reason. */
	u64 n_rejected[CERVER_HTTP_WEB_SOCKET_REJECTIONS];
	/** @internal @brief The data messages that were received. */
	u64 n_messages_received;
	/** @internal @brief The data messages that were sent. */
	u64 n_messages_sent;
	/** @internal @brief The bytes of the received messages, without compression. */
	u64 n_bytes_received;
	/** @internal @brief The bytes of the sent messages, without compression. */
	u64 n_bytes_sent;
	/** @internal @brief The connections that failed because a frame was not sent in time, or its send failed. */
	u64 n_slow;
	/** @internal @brief The messages that the queue of their connection did not take. */
	u64 n_overflows;
	/** @internal @brief The connections that ended with an error. */
	u64 n_errors;
	/** @internal @brief The connections that ended with each close code from #CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST. */
	u64 n_closes[CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_SIZE];
	/** @internal @brief The connections that ended with any other close code. */
	u64 n_closes_other;

} CerverHttpWebSocketRegistry;

/**
 * @internal
 * @brief Creates the registry of an HTTP cerver.
 *
 * @return the registry, NULL without memory
 */
CERVER_HIDDEN CerverHttpWebSocketRegistry *cerver_http_web_socket_registry_create (void);

/**
 * @internal
 * @brief Releases a registry that has no connections.
 *
 * @param[in] registry the registry, it can be NULL
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_delete (CerverHttpWebSocketRegistry *registry);

/**
 * @internal
 * @brief Takes a place for the connection of an upgrade, before its 101.
 *
 * @param[in,out] registry the registry
 * @return true when the place was taken; false with the most connections, or with a cerver that ends
 */
CERVER_HIDDEN bool cerver_http_web_socket_registry_reserve (CerverHttpWebSocketRegistry *registry);

/**
 * @internal
 * @brief Gives back the place of an upgrade that will not start its connection.
 *
 * @param[in,out] registry the registry
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_unreserve (CerverHttpWebSocketRegistry *registry);

/**
 * @internal
 * @brief A connection that started takes the place that its upgrade reserved: the cerver reaches it from here,
 * the application once its on_open () returned.
 *
 * @param[in,out] web_socket the connection; one of a client is in no registry
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_enter (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The on_open () of a connection returned: the application sees it in its counts, its broadcasts and
 * its searches; with a cerver that ends, it is closed with 1001 instead.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_opened (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief A connection ended: the application does not see it anymore.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_hide (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The on_close () of a connection returned: it leaves its rooms, and joins no other one.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_leave (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief A connection left its loop: it leaves its registry, that counts how it ended and tells the drain of
 * its cerver; the one of a client tells its client.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_remove (CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The cerver ends: nothing new is taken, and every connection is asked for its close with 1001. It does
 * not wait.
 *
 * @param[in,out] registry the registry, it can be NULL
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_go_away (CerverHttpWebSocketRegistry *registry);

/**
 * @internal
 * @brief Waits until the registry has no connections and no reserved places; with abort, the connections that
 * are left are cut first.
 *
 * @param[in,out] registry the registry, it can be NULL
 * @param[in] abort true to cut the connections that are left
 * @param[in] deadline until when, in the milliseconds of the monotonic clock of the loops; 0 waits without a
 * limit, and with abort it does not wait
 * @return true when nothing is left
 */
CERVER_HIDDEN bool cerver_http_web_socket_registry_drain (
	CerverHttpWebSocketRegistry *registry, const bool abort, const u64 deadline
);

/**
 * @internal
 * @brief The WebSockets of a web cerver that drains are asked for their close with 1001, without waiting: nothing
 * new is taken after it.
 *
 * @param[in,out] cerver the cerver
 */
CERVER_PRIVATE void cerver_http_web_sockets_go_away (struct _Cerver *cerver);

/**
 * @internal
 * @brief Waits for the WebSockets of a web cerver that drains; with abort, the ones that are left are cut first.
 *
 * @param[in,out] cerver the cerver
 * @param[in] abort true for the pass that cuts
 * @param[in] deadline until when, in the milliseconds of the monotonic clock of the loops; 0 waits without a
 * limit, and with abort it does not wait
 * @return true when none is left
 */
CERVER_HIDDEN bool cerver_http_web_sockets_drain (struct _Cerver *cerver, const bool abort, const u64 deadline);

/**
 * @internal
 * @brief Gives the options of the compression of a connection of an HTTP cerver: the ones of its endpoint, that
 * take their memory from the budget of the cerver when they have none of their own.
 *
 * @param[in] http the HTTP cerver
 * @param[in] source the options of the endpoint
 * @param[out] options the options to negotiate and to create the compression with
 */
CERVER_HIDDEN void cerver_http_web_sockets_compression_options (
	const struct _HttpCerver *http,
	const CerverHttpWebSocketDeflateOptions *source, CerverHttpWebSocketDeflateOptions *options
);

/**
 * @internal
 * @brief Counts what the drain of a web cerver waits for of its WebSockets: its connections, the upgrades that
 * reserved the place of one, and its clients that have a connection or an attempt.
 *
 * @param[in] cerver the cerver
 * @return that count, 0 for a cerver that is not a web one
 */
CERVER_PRIVATE unsigned int cerver_http_web_sockets_left (const struct _Cerver *cerver);

/**
 * @internal
 * @brief Returns whether a web cerver has WebSockets, or upgrades that reserved the place of one.
 *
 * @param[in] cerver the cerver
 * @return true when its drain has something to wait for
 */
CERVER_PRIVATE bool cerver_http_web_sockets_alive (const struct _Cerver *cerver);

/**
 * @internal
 * @brief Counts an upgrade that was rejected.
 *
 * @param[in,out] registry the registry
 * @param[in] rejection the reason
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_count_rejection (
	CerverHttpWebSocketRegistry *registry, const CerverHttpWebSocketRejection rejection
);

/**
 * @internal
 * @brief Counts some data messages of a connection that were sent.
 *
 * @param[in] web_socket the connection
 * @param[in] messages how many
 * @param[in] size the bytes of all of them, without compression
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_count_sent (
	const CerverHttpWebSocket *web_socket, const u32 messages, const size_t size
);

/**
 * @internal
 * @brief Counts the bytes of a message of a connection that was received, and the message when it ended.
 *
 * @param[in] web_socket the connection
 * @param[in] size the bytes
 * @param[in] message true for the end of a data message
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_count_received (
	const CerverHttpWebSocket *web_socket, const size_t size, const bool message
);

/**
 * @internal
 * @brief Counts a connection whose send failed or did not end in time.
 *
 * @param[in] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_count_slow (const CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Counts a message that the queue of its connection did not take.
 *
 * @param[in] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_count_overflow (const CerverHttpWebSocket *web_socket);

#pragma endregion

#pragma region client

struct addrinfo;

/**
 * @internal
 * @brief What a client learned of the response of the server.
 */
typedef struct CerverHttpWebSocketClientResponse {

	/** @internal @brief The status of the response. */
	int status;
	/** @internal @brief The head of the response ended. */
	bool complete;
	/** @internal @brief The response is not one of HTTP, or a header that is checked came more than once. */
	bool invalid;

	/** @internal @brief The Upgrade of the response. */
	char upgrade[CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	/** @internal @brief The Connection of the response. */
	char connection[CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	/** @internal @brief The Sec-WebSocket-Accept of the response. */
	char accept[CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	/** @internal @brief The Sec-WebSocket-Protocol of the response. */
	char protocol[CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	/** @internal @brief The Sec-WebSocket-Extensions of the response. */
	char extensions[CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];

	/** @internal @brief The response had a Sec-WebSocket-Protocol. */
	bool has_protocol;
	/** @internal @brief The response had a Sec-WebSocket-Extensions. */
	bool has_extensions;

	/** @internal @brief The bytes of the head of the response. */
	size_t size;

} CerverHttpWebSocketClientResponse;

/** @internal @brief The head of the response ended. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_COMPLETE		0
/** @internal @brief The head of the response has not ended. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_PARTIAL		1
/** @internal @brief The response is not valid. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_INVALID		2

/**
 * @internal
 * @brief Parses the response of the server of a handshake.
 *
 * @param[in] data the bytes that were received
 * @param[in] size the number of bytes
 * @param[out] response what was learned
 * @return one of CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_*
 */
CERVER_PRIVATE u8 cerver_http_web_socket_client_response_parse (
	const char *data, const size_t size,
	CerverHttpWebSocketClientResponse *response
);

/**
 * @internal
 * @brief Checks the response of a handshake against what the client asked for.
 *
 * @param[in] response the response
 * @param[in] key the key of the request
 * @param[in] protocols the subprotocols that were offered
 * @param[in] n_protocols the number of subprotocols
 * @param[in] options the options of permessage-deflate that were offered
 * @param[out] protocol the subprotocol that the server chose, NULL for none
 * @param[out] compression whether permessage-deflate was agreed
 * @param[out] parameters its parameters
 * @return true when the response is a valid upgrade
 */
CERVER_PRIVATE bool cerver_http_web_socket_client_response_check (
	const CerverHttpWebSocketClientResponse *response, const char *key,
	char * const *protocols, const unsigned int n_protocols,
	const CerverHttpWebSocketDeflateOptions *options,
	const char **protocol, bool *compression, CerverHttpWebSocketDeflateParameters *parameters
);

/**
 * @internal
 * @brief Returns the milliseconds before the next reconnection: the first wait doubled after each failure, up
 * to the longest one, with some jitter.
 *
 * @param[in] min the first wait
 * @param[in] max the longest wait
 * @param[in] n_failures the failures in a row
 * @param[in] random a random number, of the jitter
 * @return the milliseconds
 */
CERVER_PRIVATE unsigned int cerver_http_web_socket_client_backoff_delay (
	const unsigned int min, const unsigned int max,
	const unsigned int n_failures, const unsigned int random
);

/** @internal @brief Nothing is asked of the loop of a client: its source only takes its first turn. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_NONE				0
/** @internal @brief Something asked of the loop of a client: to start to connect. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT			(1 << 0)
/** @internal @brief Something asked of the loop of a client: to stop, and to close its connection. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CLOSE				(1 << 1)
/** @internal @brief Something asked of the loop of a client: the addresses of its server were looked for. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_RESOLVED			(1 << 2)
/** @internal @brief Something asked of the loop of a client: to take its source out, the client is deleted. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_REMOVE			(1 << 3)

/**
 * @internal
 * @brief What a client is doing, in its event loop.
 */
typedef enum CerverHttpWebSocketClientState {

	/** @internal @brief It has no connection and it makes none. */
	CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE			= 0,
	/** @internal @brief A thread looks for the addresses of its server. */
	CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_RESOLVING		= 1,
	/** @internal @brief It connects to one of the addresses. */
	CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_CONNECTING		= 2,
	/** @internal @brief It sent its request and waits for the response. */
	CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE		= 3,
	/** @internal @brief It has a connection. */
	CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_OPEN			= 4,
	/** @internal @brief It waits before it connects again. */
	CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_WAITING			= 5

} CerverHttpWebSocketClientState;

/**
 * @internal
 * @brief A WebSocket client: a source of its event loop, that connects and reconnects; each connection that
 * opens is a source of its own.
 */
struct CerverHttpWebSocketClient {

	/** @internal @brief The source of the loop, first: the loop gives it back as the client. */
	EventSource source;

	/** @internal @brief The host of the url. */
	char host[CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE];
	/** @internal @brief The port of the url. */
	u16 port;
	/** @internal @brief The path and the query of the url. */
	char path[CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE];
	/** @internal @brief The headers that the request adds, lines of "name: value". */
	DoubleList *headers;

	/** @internal @brief The settings of its connections. */
	CerverHttpWebSocketSettings settings;

	/** @internal @brief The milliseconds of the connect () of each address. */
	unsigned int connect_timeout;
	/** @internal @brief The milliseconds of the handshake. */
	unsigned int handshake_timeout;
	/** @internal @brief It connects again when its connection ends without a close of the client. */
	bool reconnect;
	/** @internal @brief The first wait between reconnections. */
	unsigned int reconnect_min;
	/** @internal @brief The longest wait between reconnections. */
	unsigned int reconnect_max;

	/** @internal @brief The cerver whose loops run the client, NULL for the loop that the clients share. */
	struct _Cerver *cerver;
	/** @internal @brief The registry of that cerver, that closes the client with it; NULL without one. */
	struct CerverHttpWebSocketRegistry *registry;
	/** @internal @brief The previous client of the list of the registry, with its mutex. */
	struct CerverHttpWebSocketClient *registry_previous;
	/** @internal @brief The next client of the list of the registry, with its mutex. */
	struct CerverHttpWebSocketClient *registry_next;
	/** @internal @brief Its loop. */
	EventLoop *loop;

	/** @internal @brief Protects the fields that follow, up to the count of its connections. */
	pthread_mutex_t mutex;
	/** @internal @brief Tells who waits for the client that it stopped, or that its source left its loop. */
	pthread_cond_t cond;
	/** @internal @brief The connection of now, with a reference of the client; NULL without one. */
	CerverHttpWebSocket *web_socket;
	/** @internal @brief What the client is doing, a CerverHttpWebSocketClientState. */
	CerverHttpWebSocketClientState state;
	/** @internal @brief The client was closed: it does not reconnect. */
	bool stopping;
	/** @internal @brief The CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_* flags that wait for the loop. */
	unsigned int asked;
	/**
	 * @internal @brief The connects that were asked: the loop only forgets the one that it took, a newer one
	 * stays asked.
	 */
	unsigned int connects;
	/** @internal @brief The source waits in the queue of its loop. */
	bool given;
	/** @internal @brief The source left its loop: nothing is asked anymore. */
	bool gone;
	/** @internal @brief Its loop does not use the client anymore: who deletes it can release it. */
	bool removed;
	/** @internal @brief The code of the close that was asked for. */
	u16 close_code;
	/** @internal @brief The reason of that close. */
	char close_reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1];
	/** @internal @brief The connections that the client opened. */
	unsigned int n_connections;

	/** @internal @brief The source is in the list of its loop, only of the loop like the fields that follow. */
	bool attached;
	/** @internal @brief The client is being deleted: its source leaves its loop when it has nothing in course. */
	bool removing;
	/** @internal @brief The methods of the loop that are working with the client, one inside the other. */
	unsigned int depth;
	/** @internal @brief What follows when the backend ended the operations of the socket of an attempt. */
	unsigned int after_stop;
	/** @internal @brief The error of the attempt that ended, when that is what follows. */
	CerverHttpWebSocketError after_error;
	/** @internal @brief A thread looks for the addresses: the source does not leave its loop meanwhile. */
	bool resolving;
	/** @internal @brief The host that the thread looks for: its own, the url can change meanwhile. */
	char resolve_host[CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE];
	/** @internal @brief The port that the thread looks for. */
	u16 resolve_port;
	/** @internal @brief The result of getaddrinfo (), written by that thread before it gives the source. */
	int resolve_code;
	/** @internal @brief The addresses of the server. */
	struct addrinfo *addresses;
	/** @internal @brief The address that the client connects to. */
	struct addrinfo *address;
	/** @internal @brief The key of the request of the handshake. */
	char key[CERVER_HTTP_WEB_SOCKET_KEY_SIZE];
	/** @internal @brief The request of the handshake. */
	char *request;
	/** @internal @brief The bytes of the request. */
	size_t request_size;
	/** @internal @brief The bytes of the request that were sent. */
	size_t request_sent;
	/** @internal @brief What was received of the response of the handshake. */
	char *response;
	/** @internal @brief The bytes of the response. */
	size_t response_size;
	/**
	 * @internal @brief The bytes of the read that ended the response that its buffer had no place for: they are
	 * of the backend, and of the connection only while its completion runs.
	 */
	const u8 *response_rest;
	/** @internal @brief The size of those bytes. */
	size_t response_rest_size;
	/** @internal @brief The attempts that failed in a row, and the connections that ended too soon. */
	unsigned int n_failures;
	/** @internal @brief Until when a connection that ends counts as a failure, in the milliseconds of the loop. */
	u64 stable_until;
	/** @internal @brief The seed of the jitter of the reconnections. */
	unsigned int seed;

	/** @internal @brief The data of the application. */
	void *data;
	/** @internal @brief Releases the data of the application. */
	void (*delete_data)(void *);

};

/**
 * @internal
 * @brief Writes the request of the handshake of a client.
 *
 * @param[in] client the client
 * @param[in] key the key of the request
 * @param[out] request where it is written, #CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE bytes
 * @return its length, 0 when it does not fit
 */
CERVER_HIDDEN size_t cerver_http_web_socket_client_request (
	const CerverHttpWebSocketClient *client, const char *key, char *request
);

/**
 * @internal
 * @brief The response of the server is checked, and the connection takes what it decided: its compression, its
 * subprotocol and the bytes that followed the response.
 *
 * @param[in] client the client
 * @param[in,out] web_socket the connection that opens
 * @param[in] response the bytes that were received
 * @param[in] size the number of bytes
 * @param[in] parsed what was learned of the response
 * @param[in] key the key of the request
 * @return CERVER_HTTP_WEB_SOCKET_ERROR_NONE, CERVER_HTTP_WEB_SOCKET_ERROR_HANDSHAKE for a response that is not
 * the upgrade that was asked for, or CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY
 */
CERVER_HIDDEN CerverHttpWebSocketError cerver_http_web_socket_client_accepted (
	const CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket,
	const char *response, const size_t size,
	const CerverHttpWebSocketClientResponse *parsed, const char *key
);

/**
 * @internal
 * @brief Asks the loop of a client for something, like cerver_http_web_socket_loop_ask () does with a connection.
 *
 * @param[in,out] client the client
 * @param[in] flags the CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_* flags
 * @return true when the loop will see the flags
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool cerver_http_web_socket_client_ask (CerverHttpWebSocketClient *client, const unsigned int flags);

/**
 * @internal
 * @brief Adds the source of a new client to its loop.
 *
 * @param[in,out] client the client, with its loop
 * @return true when it was added; false for a loop that ends
 */
CERVER_HIDDEN bool cerver_http_web_socket_client_source_add (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief The cerver of a client ends: the client stops, and its connection is asked for its close with 1001.
 *
 * @param[in,out] client the client
 * @threadsafety Any thread.
 */
CERVER_HIDDEN void cerver_http_web_socket_client_go_away (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief Returns whether a client has a connection, or an attempt or a reconnection in course.
 *
 * @param[in,out] client the client
 * @return true when the drain of its cerver waits for it
 */
CERVER_HIDDEN bool cerver_http_web_socket_client_is_busy (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief Adds a client to the registry of its cerver, that closes it when the cerver ends.
 *
 * @param[in,out] cerver the cerver, of any type: only a web one has a registry
 * @param[in,out] client the client
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_client_add (
	struct _Cerver *cerver, CerverHttpWebSocketClient *client
);

/**
 * @internal
 * @brief Asks the loop of a client for its connect, unless its cerver asked its connections to go away: the
 * clients of a cerver that drains connect no more.
 *
 * @param[in,out] client the client
 * @return true when the connect was asked, false when its cerver is stopping or the client is not at rest
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool cerver_http_web_socket_registry_client_connect (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief Asks the loop of a client for its connect when the client is at rest, in one step with its mutex.
 *
 * @param[in,out] client the client
 * @return true when the connect was asked, false for a client that is gone, that has a connection or an attempt,
 * or whose connect was already asked
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool cerver_http_web_socket_client_ask_connect (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief Takes a client that is deleted out of the registry of its cerver.
 *
 * @param[in,out] client the client
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_client_remove (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief A client of the registry of a cerver stopped: its drain looks again.
 *
 * @param[in,out] client the client
 */
CERVER_HIDDEN void cerver_http_web_socket_registry_client_changed (CerverHttpWebSocketClient *client);

/**
 * @internal
 * @brief Returns the event loop that the clients without a cerver share, with one more client: the first one
 * starts it.
 *
 * @return the loop, NULL if it could not be started
 */
CERVER_HIDDEN EventLoop *cerver_http_web_socket_clients_loop_take (void);

/**
 * @internal
 * @brief A client leaves the event loop that the clients without a cerver share: the last one ends it.
 *
 * @threadsafety Never the thread of that loop.
 */
CERVER_HIDDEN void cerver_http_web_socket_clients_loop_give_back (void);

/**
 * @internal
 * @brief The connection of a client left its loop: its client has no connection, and it reconnects or stops.
 *
 * @param[in,out] client the client
 * @param[in] web_socket the connection that ended
 * @threadsafety Only the thread of the event loop of the client.
 */
CERVER_HIDDEN void cerver_http_web_socket_client_ended (
	struct CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket
);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
