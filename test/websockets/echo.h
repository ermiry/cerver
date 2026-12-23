#ifndef _CERVER_TESTS_WEBSOCKETS_ECHO_H_
#define _CERVER_TESTS_WEBSOCKETS_ECHO_H_

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/websockets/codes.h>
#include <cerver/http/websockets/websocket.h>

// an echo that follows the pressure of its connection: a message that the queue does not take is kept, in its
// order, and it is sent when on_drain () tells that the queue has no data again. The methods of a connection
// never run at the same time, so what is kept needs no mutex

// a message that waits, its bytes follow it
typedef struct EchoMessage {

	struct EchoMessage *next;
	CerverHttpWebSocketOpcode type;
	size_t size;

} EchoMessage;

// the messages of a connection that its queue did not take, its data
typedef struct Echo {

	EchoMessage *first;
	EchoMessage *last;

} Echo;

static inline void echo_delete (void *echo_ptr) {

	Echo *echo = (Echo *) echo_ptr;
	if (echo) {
		EchoMessage *message = echo->first;
		while (message) {
			EchoMessage *next = message->next;

			free (message);

			message = next;
		}

		free (echo);
	}

}

// the echo of a connection is made with its first message that waits
static inline Echo *echo_get (CerverHttpWebSocket *web_socket, const bool create) {

	Echo *echo = (Echo *) cerver_http_web_socket_get_data (web_socket);
	if (!echo && create) {
		echo = (Echo *) calloc (1, sizeof (Echo));
		if (echo) cerver_http_web_socket_set_data (web_socket, echo, echo_delete);
	}

	return echo;

}

static inline void echo_keep (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	Echo *echo = echo_get (web_socket, true);
	EchoMessage *message = echo ? (EchoMessage *) malloc (sizeof (EchoMessage) + size) : NULL;
	if (message) {
		message->next = NULL;
		message->type = type;
		message->size = size;
		if (size) (void) memcpy (message + 1, data, size);

		if (echo->last) echo->last->next = message;
		else echo->first = message;

		echo->last = message;
	}

}

// a message that was not taken because the queue had no place, or because a stream was open, waits for
// on_drain (); one of a connection that is closing is of no use
static inline bool echo_waits (const CerverHttpWebSocketSendResult result) {

	return (result == CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) || (result == CERVER_HTTP_WEB_SOCKET_SEND_BUSY);

}

// on_message (): the message goes back, after the ones that already wait
static inline void echo_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	const Echo *echo = echo_get (web_socket, false);

	if (
		(echo && echo->first)
		|| echo_waits (cerver_http_web_socket_send (web_socket, type, data, size))
	) {
		echo_keep (web_socket, type, data, size);
	}

}

// on_drain (): the queue has no data, the messages that waited go back until it is full again
static inline void echo_drain (CerverHttpWebSocket *web_socket) {

	Echo *echo = echo_get (web_socket, false);

	bool sending = (echo != NULL);
	while (sending && echo->first) {
		EchoMessage *message = echo->first;

		const CerverHttpWebSocketSendResult result = cerver_http_web_socket_send (
			web_socket, message->type, message + 1, message->size
		);

		if (echo_waits (result)) {
			sending = false;
		}

		else {
			echo->first = message->next;
			if (!echo->first) echo->last = NULL;

			free (message);
		}
	}

}

#endif
