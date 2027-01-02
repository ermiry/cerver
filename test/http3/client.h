#ifndef _CERVER_TESTS_HTTP3_CLIENT_H_
#define _CERVER_TESTS_HTTP3_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>

#include <cerver/types/types.h>

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

#include "../tls/tls.h"

#define H3_CLIENT_EXCHANGES				128
#define H3_CLIENT_FIELD_SIZE			128
#define H3_CLIENT_SETTINGS_SIZE			64

// a request of a client and what it got
typedef struct H3Exchange {

	QuicStream *stream;
	// what is still to be sent of its body
	const u8 *body;
	size_t body_left;
	// its body goes on with h3_client_say ()
	bool keeps;
	// the frame that arrives, and what is left of it
	Http3Header header;
	bool in_frame;
	u64 frame_type;
	u64 frame_left;
	// the fields of the frame that arrives
	u8 *section;
	size_t section_length;
	unsigned int n_heads;

	unsigned int status;
	char alt_svc[H3_CLIENT_FIELD_SIZE];
	char *received;
	size_t length;
	bool ended;
	bool cancelled;
	u64 error;

} H3Exchange;

// a client of HTTP/3 of one thread, over its own socket
typedef struct H3Client {

	QuicConnection *connection;
	int fd;
	struct sockaddr_storage address;
	QuicStream *control;
	// the one of its server: its type came, and what is left of a frame
	QuicStream *server_control;
	Http3Header header;
	bool typed;
	u64 skip;
	// the settings of its server, as they came
	bool in_settings;
	u8 settings[H3_CLIENT_SETTINGS_SIZE];
	size_t settings_length;
	// it reads nothing of the responses
	bool stopped;
	// it reads only the bytes that it has in this budget
	bool paced;
	size_t budget;
	bool goaway;
	// the fields more that its requests have, and the bytes of the value of each one
	size_t extra;
	size_t extra_size;
	// its turns, the ones that did not wait, and the datagrams that it received
	unsigned long n_steps;
	unsigned long n_expired;
	unsigned long n_datagrams;

	H3Exchange exchanges[H3_CLIENT_EXCHANGES];
	size_t count;

} H3Client;

extern void h3_client_context_create (const TestCertificates *certificates, const bool certificate);

extern void h3_client_context_delete (void);

// connects, and waits until its handshake ends
extern H3Client *h3_client_create (const u16 port);

// the same with a window for each response, that opens again when half of it was read
extern H3Client *h3_client_create_window (const u16 port, const u64 window);

// one that is far away: its handshake takes the round trips, in microseconds
extern H3Client *h3_client_create_far (const u16 port, const u64 window, const unsigned int round_trip);

// takes and sends what there is, a round trip after it was sent
extern void h3_client_far_step (H3Client *client, const unsigned int round_trip);

// one that only sends its first bytes
extern H3Client *h3_client_begin (const u16 port);

// tells its server that it leaves
extern void h3_client_delete (H3Client *client);

// said: the content-length that it says, -1 for none, -2 for none and a stream that does not end
extern H3Exchange *h3_client_ask (
	H3Client *client, const char *method, const char *path, const void *body, const size_t length, const long said
);

// asks for a WebSocket, whose bytes are the ones of the response
extern H3Exchange *h3_client_tunnel (H3Client *client, const char *path);

// sends some bytes in one frame
extern void h3_client_say (H3Client *client, H3Exchange *exchange, const void *bytes, const size_t length);

// sends what there is, and takes nothing
extern void h3_client_send_only (H3Client *client);

// takes and sends what there is, or waits a little
extern void h3_client_step (H3Client *client);

// until all of its requests ended
extern void h3_client_wait (H3Client *client);

// until its connection ended
extern void h3_client_wait_end (H3Client *client);

extern void h3_client_leave (H3Exchange *exchange);

#endif
