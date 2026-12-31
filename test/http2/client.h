#ifndef _CERVER_TESTS_HTTP2_CLIENT_H_
#define _CERVER_TESTS_HTTP2_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>

#include "../test.h"

// milliseconds that the client waits for a frame that must arrive, with the scale of the run
#define HTTP2_TEST_CLIENT_TIMEOUT						(test_milliseconds (1 << 13))

// milliseconds without frames that show that nothing else is coming, with the scale of the run
#define HTTP2_TEST_CLIENT_QUIET						(test_milliseconds (1 << 8))

// the stream ids that the client keeps a send window for
#define HTTP2_TEST_CLIENT_STREAM_IDS					(1 << 8)

// the settings of the server that the client keeps
#define HTTP2_TEST_CLIENT_MAX_SETTINGS					(1 << 4)

// the fields of a response that the client keeps, and the bytes of each name and value
#define HTTP2_TEST_CLIENT_MAX_FIELDS					(1 << 5)
#define HTTP2_TEST_CLIENT_NAME_SIZE					(1 << 6)
#define HTTP2_TEST_CLIENT_VALUE_SIZE					(1 << 8)

// the frames of a response whose type and flags are kept, in their order
#define HTTP2_TEST_CLIENT_MAX_RECORDED					(1 << 6)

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

	// the length of the longest value: only its start is kept when it does not fit
	size_t longest_value;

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

	// the server runs in the thread of the test: the client asks it for steps while it has nothing to read
	void (*step) (void);

	u8 *buffer;
	size_t used;
	size_t size;

	// the connection ended (EOF or an error)
	bool closed;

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
	// or once it is this much, so its frames do not get as small as the first one that was cut
	u32 window_part;
	u32 window_owed;
	// the milliseconds that the client takes for each part
	unsigned int window_wait;
	// after this much of a response, 0 for never, only this is given back of each part
	size_t window_limit;
	u32 window_crumb;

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

} Http2TestClient;

// connects to the cerver over TCP, nothing is sent
extern void http2_client_open (Http2TestClient *client, const u16 port);

// the client of a server that runs in the thread of the test, with the socket that is already connected to it
extern void http2_client_adopt (Http2TestClient *client, const int fd, void (*step) (void));

extern void http2_client_close (Http2TestClient *client);

extern void http2_client_send_raw (Http2TestClient *client, const void *data, const size_t size);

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

// the next frame is a GOAWAY with the error, and the server ends the connection after it
extern void http2_client_expect_goaway (Http2TestClient *client, const u32 error);

// waits until the server ends the TCP connection, the frames before it are discarded
// returns true when it ended before the timeout
extern bool http2_client_wait_end (Http2TestClient *client, const int timeout);

extern void http2_client_response_init (Http2TestResponse *response, const u32 stream_id);

extern void http2_client_response_end (Http2TestResponse *response);

// the value of a field of a response, NULL without it
extern const char *http2_client_response_field (const Http2TestResponse *response, const char *name);

// takes a frame that http2_client_next () gave as one of a response, whose DATA is given back with auto_window
extern void http2_client_response_frame (Http2TestClient *client, Http2TestResponse *response, const Http2TestFrame *frame);

// reads frames until every response ended (their END_STREAM or their RST_STREAM)
// returns false on a timeout, a GOAWAY or when the connection ended before
extern bool http2_client_collect (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count, const int timeout);

// a request that ends its stream and its whole response
extern void http2_client_get (Http2TestClient *client, const u32 stream_id, const char *path, Http2TestResponse *response);

#endif
