#ifndef _CERVER_TESTS_HTTP2_CLIENT_H_
#define _CERVER_TESTS_HTTP2_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>

#include "../tls/tls.h"

// milliseconds that the client waits for a frame that must arrive
#define HTTP2_TEST_CLIENT_TIMEOUT						(1 << 13)

// milliseconds without frames that show that nothing else is coming, with the scale of the run
#define HTTP2_TEST_CLIENT_QUIET						(test_milliseconds (1 << 8))

// the milliseconds that a client that waits for a window waits for the frames of the server, before it looks at
// its windows again
#define HTTP2_TEST_CLIENT_WINDOW_STEP				(1 << 2)

// the stream ids that the client keeps a send window for
#define HTTP2_TEST_CLIENT_STREAM_IDS					(1 << 8)

// the settings of the server that the client keeps
#define HTTP2_TEST_CLIENT_MAX_SETTINGS					(1 << 4)

// the fields of a response that the client keeps, and the bytes of each name and value
#define HTTP2_TEST_CLIENT_MAX_FIELDS					(1 << 5)
#define HTTP2_TEST_CLIENT_NAME_SIZE					(1 << 6)
#define HTTP2_TEST_CLIENT_VALUE_SIZE					(1 << 11)

// the frames of a response whose type and flags are kept, in their order
#define HTTP2_TEST_CLIENT_MAX_RECORDED					(1 << 6)

// the GOAWAY frames that the client keeps
#define HTTP2_TEST_CLIENT_MAX_GOAWAYS					(1 << 2)

// a field of a request, its name and its value end with a NUL
typedef struct Http2TestField {

	const char *name;
	const char *value;

} Http2TestField;

// a frame of the server, its payload is owned by the frame
typedef struct Http2TestFrame {

	Http2Frame header;
	u8 *payload;

} Http2TestFrame;

// what the server sent in a stream
typedef struct Http2TestResponse {

	u32 stream_id;

	unsigned int status;

	unsigned int n_fields;
	char names[HTTP2_TEST_CLIENT_MAX_FIELDS][HTTP2_TEST_CLIENT_NAME_SIZE];
	char values[HTTP2_TEST_CLIENT_MAX_FIELDS][HTTP2_TEST_CLIENT_VALUE_SIZE];

	// the bytes of the header block of the final response
	size_t block_size;

	u8 *body;
	size_t body_size;
	size_t body_capacity;

	unsigned int n_data_frames;
	u32 max_data_frame;

	// the types and the flags of the frames of the stream, in their order
	unsigned int n_recorded;
	u8 types[HTTP2_TEST_CLIENT_MAX_RECORDED];
	u8 flags[HTTP2_TEST_CLIENT_MAX_RECORDED];

	bool ended;
	bool reset;
	u32 reset_error;

} Http2TestResponse;

typedef struct Http2TestClient {

	int fd;
	RawTls *tls;

	u8 *buffer;
	size_t used;
	size_t size;

	// the connection ended (EOF or an error)
	bool closed;

	// what is sent waits here until http2_client_flush ()
	bool holds;
	u8 *held;
	size_t held_size;

	Http2HpackEncoder *encoder;
	Http2HpackDecoder *decoder;

	// the SETTINGS frame of the server, as it came
	unsigned int n_settings;
	u16 setting_ids[HTTP2_TEST_CLIENT_MAX_SETTINGS];
	u32 setting_values[HTTP2_TEST_CLIENT_MAX_SETTINGS];

	u32 server_max_frame_size;
	u32 server_initial_window;

	// what the client can still send
	i64 send_window;
	i64 stream_windows[HTTP2_TEST_CLIENT_STREAM_IDS];

	// the WINDOW_UPDATE frames that the server sent, of the connection and of its streams
	unsigned int n_connection_updates;
	unsigned int n_stream_updates;

	// the DATA of the responses is given back to the server right away
	bool auto_window;

	// the settings were exchanged: the later SETTINGS of the server are handled by the client
	bool started;
	unsigned int n_settings_acks;

	// the header block of the server that is being received
	u8 *block;
	size_t block_used;
	size_t block_capacity;
	u32 block_stream;
	bool block_end_stream;

	// the GOAWAY of the server
	bool goaway;
	u32 goaway_last_stream;
	u32 goaway_error;

	// the GOAWAY and the PING frames of a server that stops are kept instead of being returned
	bool keep_goaways;

	// the client answers the PING frames that it keeps
	bool answer_pings;

	unsigned int n_goaways;
	u32 goaway_streams[HTTP2_TEST_CLIENT_MAX_GOAWAYS];

	unsigned int n_pings;
	u8 ping[HTTP2_FRAME_PING_SIZE];

} Http2TestClient;

// connects to the cerver over TCP, nothing is sent
extern void http2_client_open (Http2TestClient *client, const u16 port);

// works over a connection that the test opened, with the options of its socket that it needs
extern void http2_client_open_fd (Http2TestClient *client, const int fd);

// works over a connection of TLS that was already negotiated
extern void http2_client_open_tls (Http2TestClient *client, RawTls *tls);

extern void http2_client_close (Http2TestClient *client);

extern void http2_client_send_raw (Http2TestClient *client, const void *data, const size_t size);

// what the client sends from now on leaves in one write, with http2_client_flush ()
extern void http2_client_hold (Http2TestClient *client);

extern void http2_client_flush (Http2TestClient *client);

extern void http2_client_send_frame (
	Http2TestClient *client, const u8 type, const u8 flags, const u32 stream_id,
	const void *payload, const size_t length
);

extern void http2_client_send_settings (
	Http2TestClient *client, const u16 *ids, const u32 *values, const unsigned int count
);

extern void http2_client_send_word (Http2TestClient *client, const u8 type, const u32 stream_id, const u32 value);

// sends the preface and the settings, reads the SETTINGS of the server, acknowledges them, and reads the ACK of its own
extern void http2_client_start (
	Http2TestClient *client, const u16 *ids, const u32 *values, const unsigned int count
);

// reads the SETTINGS frame that the server sends first, for a client that did not start
extern void http2_client_skip_settings (Http2TestClient *client);

// opens and starts a connection without settings
extern void http2_client_connect (Http2TestClient *client, const u16 port);

// encodes a header block with the encoder of the client, returns its bytes
extern const u8 *http2_client_block (
	Http2TestClient *client, const Http2TestField *fields, const unsigned int count, size_t *size
);

// sends a header block in a HEADERS frame and the CONTINUATION frames that it needs
extern void http2_client_send_headers (
	Http2TestClient *client, const u32 stream_id, const Http2TestField *fields, const unsigned int count, const bool end_stream
);

// a request with its four pseudo-headers and the extra fields
extern void http2_client_request (
	Http2TestClient *client, const u32 stream_id, const char *method, const char *path,
	const Http2TestField *extra, const unsigned int n_extra, const bool end_stream
);

// sends DATA in the frames that the windows of the server and its max frame size take, waiting for its updates
extern void http2_client_send_data (
	Http2TestClient *client, const u32 stream_id, const void *data, const size_t length, const bool end_stream
);

// takes the next frame of the server, waiting up to timeout milliseconds; the WINDOW_UPDATE frames are applied
// and counted, and the SETTINGS frames are acknowledged, without being returned
// returns false on a timeout or when the connection ended without it
extern bool http2_client_next (Http2TestClient *client, Http2TestFrame *frame, const int timeout);

// the next frame must arrive
extern void http2_client_expect (Http2TestClient *client, Http2TestFrame *frame);

extern void http2_client_frame_delete (Http2TestFrame *frame);

// true when the server sends nothing else for some milliseconds
extern bool http2_client_quiet (Http2TestClient *client, const int timeout);

// the next frame is a RST_STREAM of the stream with the error
extern void http2_client_expect_reset (Http2TestClient *client, const u32 stream_id, const u32 error);

// reads until the client, that keeps them, has a number of GOAWAY frames without an error; no other frame is expected
extern void http2_client_wait_goaways (Http2TestClient *client, const unsigned int expected);

// answers the last PING that the client kept
extern void http2_client_answer_ping (Http2TestClient *client);

// the next frame is a GOAWAY with the error, and the server ends the connection after it
extern void http2_client_expect_goaway (Http2TestClient *client, const u32 error);

// waits until the server ends the TCP connection, the frames before it are discarded
// returns true when it ended before the timeout
extern bool http2_client_wait_end (Http2TestClient *client, const int timeout);

extern void http2_client_response_init (Http2TestResponse *response, const u32 stream_id);

extern void http2_client_response_end (Http2TestResponse *response);

// the value of a field of a response, NULL without it
extern const char *http2_client_response_field (const Http2TestResponse *response, const char *name);

// reads frames until every response ended (their END_STREAM or their RST_STREAM)
// returns false on a timeout, a GOAWAY or when the connection ended before
extern bool http2_client_collect (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count, const int timeout);

// reads the frames that already arrived, without waiting for more of them
// returns true when every response ended
extern bool http2_client_collect_arrived (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count);

// reads only the head of a response. Its fields are decoded, although the test does not use them: a block can add some to
// the dynamic table, and the next ones have their indexes
extern void http2_client_head (Http2TestClient *client, Http2TestResponse *response);

// a request that ends its stream and its whole response
extern void http2_client_get (Http2TestClient *client, const u32 stream_id, const char *path, Http2TestResponse *response);

#endif
