#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>

#ifdef __linux__
#include <linux/sock_diag.h>
#endif
#include <unistd.h>

#include <openssl/ssl.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include "cerver/events/internal.h"
#include <cerver/network/socket.h>

#include <cerver/threads/thpool.h>

#include <cerver/http/core/after.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/limiter.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include "cerver/http/http2/connection.h"
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/http2.h>
#include "cerver/http/http2/internal.h"
#include <cerver/http/http2/priority.h>
#include <cerver/http/http2/stream.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/conditional.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/middleware.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include "cerver/tls/internal.h"
#include <cerver/tls/tls.h>

// what this program asks the kernel for is counted, and can be hidden
static bool server_test_tcp_before (const int level, const int name);
#define TEST_FAR_BEFORE						server_test_tcp_before

#include "../far.h"
#include "../late.h"
#include "../test.h"
#include "../tls/tls.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// a real web cerver with HTTP/2 in a thread of the test, and a raw client of HTTP/2 that checks the frames
// that RFC 9113 asks for

// the ports of the servers, after the ones of the TLS suite
#define SERVER_TEST_PORT_BASE				((1 << 13) + (1 << 12) + (1 << 10))
#define SERVER_TEST_PARTS_PORT_BASE			(3 << 13)
#define SERVER_TEST_PARTS_PORTS				(1 << 11)

#define SERVER_TEST_THREADS					4

// the event loops of the cervers that have more than one
#define SERVER_TEST_IO_THREADS				4

// the clients that never open their windows, more than the threads of the pool, and the streams of each one
#define SERVER_TEST_HELD_CLIENTS			(SERVER_TEST_THREADS * 2)
#define SERVER_TEST_HELD_STREAMS			(1 << 3)

// the milliseconds of a send to a client that does not take it
#define SERVER_TEST_SEND_TIMEOUT			(1 << 9)

// the seconds that a request waits for a place in the pool
#define SERVER_TEST_POOL_WAIT				1

// the milliseconds that a connection waits for its next request, and the ones that wait together
#define SERVER_TEST_IDLE_TIMEOUT			(1 << 9)

// the milliseconds of the WebSockets that send pings
#define SERVER_TUNNEL_PING_INTERVAL			(1 << 7)
#define SERVER_TUNNEL_PONG_TIMEOUT			(1 << 8)
#define SERVER_TEST_IDLE_CLIENTS			3

// the most connections of a cerver that is at its limit
#define SERVER_TEST_MAX_CONNECTIONS			2

// the requests of a pool, one more than its part for a connection
#define SERVER_TEST_POOL_STREAMS			3

// the bodies that are uploaded at once, the bytes of each one and of the pieces that take turns, and the limit of
// what their connection keeps
#define SERVER_TEST_UPLOADS					8
#define SERVER_TEST_UPLOAD_SIZE				(1 << 18)
#define SERVER_TEST_UPLOAD_PIECE			(1 << 13)
#define SERVER_TEST_BUFFERED				(1 << 18)

// the milliseconds of an upload that does not go on
#define SERVER_TEST_UPLOAD_TIMEOUT			(1 << 11)

// the milliseconds that the client waits for a frame between its pieces
#define SERVER_TEST_UPLOAD_WAIT				(1 << 3)

// a limit that one piece fills, and that piece: more than a half of the window of its stream
#define SERVER_TEST_BUFFERED_SMALL			((1 << 15) + (1 << 13))
#define SERVER_TEST_BUFFERED_PIECE			((1 << 15) + (1 << 13))

// the milliseconds that a header block has, the blocks that take longer than it together, and the bytes of two pieces
#define SERVER_TEST_BLOCK_TIMEOUT			(1 << 9)
#define SERVER_TEST_BLOCK_STREAMS			4
#define SERVER_TEST_BLOCK_BYTES				(1 << 9)

// the microseconds of a millisecond
#define SERVER_TEST_MICROSECONDS			1000

// the milliseconds of the sends to a client that does not read, and the ones that its responses take to fill the sockets
#define SERVER_TEST_UNREAD_SEND_TIMEOUT		(1 << 15)
#define SERVER_TEST_UNREAD_PAUSE			(1 << 9)
#define SERVER_TEST_UNREAD_FILE_SIZE		(1 << 20)
#define SERVER_TEST_UNREAD_STREAMS			(1u << 5)

// the clients of one event loop that do not read and send a record that is not valid: the responses of each one are
// larger than the buffers of its two sockets
#define SERVER_TEST_INVALID_CLIENTS			(1u << 4)
#define SERVER_TEST_INVALID_STREAMS			(1u << 4)
#define SERVER_TEST_INVALID_RECORD_SIZE		37
#define SERVER_TEST_INVALID_PAUSE			(1 << 14)

// the milliseconds between the pieces of a response without an end
#define SERVER_TEST_ENDLESS_PAUSE			(1 << 5)

// a guard for a test that hangs
#define SERVER_TEST_ALARM					(1 << 9)

#define SERVER_TEST_EMPTY_PATH_SIZE			(1 << 6)

static const char *server_test_json = { "{\"message\":\"hello\"}" };
static const char *server_test_released = { "released" };
static const char *server_test_pool = { "slow" };

// the pieces of the streamed response
static const char *server_test_pieces[] = { "first piece, ", "second piece, ", "last piece" };
#define SERVER_TEST_N_PIECES				3
static const char *server_test_streamed = { "first piece, second piece, last piece" };

// the bodies of the large response, of the echoes and of the request that is too large
#define SERVER_TEST_LARGE_SIZE				((1 << 18) + (1 << 15) + (1 << 14))
#define SERVER_TEST_ECHO_SIZE				((1 << 15) + (1 << 14) + 1000)
#define SERVER_TEST_BIG_ECHO_SIZE			((1 << 17) + (1 << 16) + (1 << 13))
#define SERVER_TEST_ALPHABET				26

// what POST /described answers: the trailers of its request, the version of HTTP/2 and the scheme of the request
#define SERVER_TEST_DESCRIBED_SIZE			128
static const char *server_test_request_trailer = { "X-Checksum" };
static const char *server_test_described_trailers = { "2|abc123|3|http" };
static const char *server_test_described_plain = { "0||3|http" };

// the sizes of the table of HPACK that a cerver announces, above and below the default one of 4096, the table
// size updates that say them (RFC 7541 section 6.3: 001 and the size with a prefix of 5 bits), and the fields
// of GET /json without indexing: :method GET, :scheme http, :path /json and :authority localhost
#define SERVER_TEST_TABLE_LARGE				8192
#define SERVER_TEST_TABLE_SMALL				1024
#define SERVER_TEST_TABLE_BLOCK_SIZE		32
static const u8 server_test_table_update_large[] = { 0x3F, 0xE1, 0x3F };
static const u8 server_test_table_update_small[] = { 0x3F, 0xE1, 0x07 };
static const u8 server_test_table_fields[] = {
	0x82, 0x86,
	0x04, 0x05, '/', 'j', 's', 'o', 'n',
	0x01, 0x09, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't'
};

// the fds of the process of the tests are below it
#define SERVER_TEST_MAX_FD					(1 << 8)

// a body that its handler reads by pieces: larger than the window of a stream, so its client only sends all of
// it when the handler reads; and the limit of the endpoint that takes a small one, with a body over it
#define SERVER_TEST_PIECE_SIZE				4096
#define SERVER_TEST_PIECES_SIZE				((1 << 18) + 777)
#define SERVER_TEST_PIECES_LIMIT			1000
#define SERVER_TEST_PIECES_OVER				5000

// the file that a handler sends: larger than the piece that is read of it at once, for streams whose window
// only takes a part of a piece, that their client resets while the rest of the piece waits
#define SERVER_TEST_FILE_TEMPLATE			"/tmp/cerver-http2-XXXXXX.json"
#define SERVER_TEST_FILE_SUFFIX_LENGTH		5
// more than one piece of the ones that are read at once
#define SERVER_TEST_FILE_SIZE				(1 << 18)
#define SERVER_TEST_FILE_BYTE				'f'
#define SERVER_TEST_FILE_WINDOW				(1 << 10)
#define SERVER_TEST_FILE_STREAMS			(1 << 6)

// the trailer that a handler reads while its client sends more of them, the microseconds between two of its
// reads, and the blocks of trailers that the client sends after the ones that ended the body
#define SERVER_TEST_HELD_PAUSE				(1 << 7)
#define SERVER_TEST_HELD_BLOCKS				(1 << 5)
static const char *server_test_held_name = { "x-checksum" };

// the seconds that a cerver that stops gives to its connections, the ones after which it must have ended (with
// the grace that follows them), and a request of HTTP/1.1 whose body never arrives whole
#define SERVER_TEST_DRAIN_TIMEOUT			2
// the microseconds that the handlers of a cerver that stops still take
#define SERVER_TEST_RELEASE_DELAY			500000
#define SERVER_TEST_DRAIN_LIMIT				(SERVER_TEST_DRAIN_TIMEOUT + CERVER_DRAIN_GRACE_TIMEOUT)
static const char *server_test_http1_unfinished = {
	"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\nshort"
};

// a request of HTTP/1.1 that fits with its body in one record of TLS, and the seconds in which it is answered
#define SERVER_TEST_TLS_REQUEST_SIZE		(1 << 14)
#define SERVER_TEST_TLS_BODY_SIZE			((1 << 13) + (1 << 12) + (1 << 11))
#define SERVER_TEST_TLS_BODY_BYTE			'b'
#define SERVER_TEST_TLS_SECONDS				4
#define SERVER_TEST_TLS_HEAD_FORMAT			"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: %d\r\n\r\n"

// the responses whose head is the same over HTTP/1.1 and over HTTP/2: what their handlers set, and the headers of
// a connection of HTTP/1.1 and the date, that are not compared
#define SERVER_TEST_HEADS_SERVER			"heads"
#define SERVER_TEST_HEADS_RAW_FORMAT		\
	"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nX-Raw: yes\r\nSet-Cookie: raw=1\r\n\r\n"
#define SERVER_TEST_HEADS_REQUEST_FORMAT	"GET %s HTTP/1.1\r\nHost: localhost\r\n%s%s%s%s\r\n"
#define SERVER_TEST_HEADS_ZIP_SIZE			(1 << 12)
#define SERVER_TEST_HEADS_ZIP_BYTE			'z'
#define SERVER_TEST_N_HEADS					6
#define SERVER_TEST_N_HEADS_SKIPPED			4
static const char *server_test_heads_paths[SERVER_TEST_N_HEADS] = {
	"/heads/own", "/heads/raw", "/json", "/pieces/unread", "/heads/zip", "/heads/tagged"
};

// the header that a request adds, the status of its response, and whether its body is text that is compared
static const Http2TestField server_test_heads_fields[SERVER_TEST_N_HEADS] = {
	{ NULL, NULL }, { NULL, NULL }, { NULL, NULL }, { "if-none-match", "*" }, { "accept-encoding", "gzip" },
	{ "accept-encoding", "gzip" }
};
static const unsigned int server_test_heads_statuses[SERVER_TEST_N_HEADS] = { 200, 200, 200, 304, 200, 200 };
static const bool server_test_heads_text[SERVER_TEST_N_HEADS] = { true, true, true, true, false, false };
static const char *server_test_heads_skipped[SERVER_TEST_N_HEADS_SKIPPED] = {
	"connection", "keep-alive", "transfer-encoding", "date"
};

// a status that is not one, and a request of HTTP/1.1 that is answered with a 304 whose body, that its handler
// does not read, is the text of another request
#define SERVER_TEST_BAD_STATUS				99
#define SERVER_TEST_HTTP1_UNREAD_FORMAT		"GET /pieces/unread HTTP/1.1\r\nHost: localhost\r\nIf-None-Match: *\r\nContent-Length: %zu\r\n\r\n%s"
static const char *server_test_http1_status = { "HTTP/1.1 " };

// the requests whose body is the text of another request and that are answered before the body was read: by a
// handler that reads a part of it, with a 204, the one of a HEAD, the one over the limit of its endpoint, and
// the one to an endpoint that keeps its body, that does read it; an expectation that is not known is not one
// of them: cerver does not answer it with a 417, the request is handled like without it
#define SERVER_TEST_HTTP1_HIDDEN_FORMAT		"%s HTTP/1.1\r\nHost: localhost\r\n%sContent-Length: %zu\r\n\r\n%s%s"
#define SERVER_TEST_N_HIDDEN				5
static const char *server_test_hidden_targets[SERVER_TEST_N_HIDDEN] = {
	"POST /pieces/first", "POST /pieces/nothing", "HEAD /pieces/unread", "POST /pieces/small", "GET /json"
};
static const char *server_test_hidden_fields[SERVER_TEST_N_HIDDEN] = {
	"", "", "", "", "Connection: close\r\n"
};

// a chunked body whose trailers are more than the headers that a request can have, to a handler that answers
// after it read the body to its end, whatever its read said
#define SERVER_TEST_HTTP1_TRAILERS_HEAD		"POST /pieces/drained HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nsh\r\n0\r\n"
#define SERVER_TEST_HTTP1_TRAILER_FORMAT	"x-t%u: v\r\n"
#define SERVER_TEST_HTTP1_N_TRAILERS		(HTTP_CERVER_DEFAULT_MAX_HEADERS + (1 << 4))
#define SERVER_TEST_HTTP1_TRAILER_SIZE		16
static const size_t server_test_hidden_padding[SERVER_TEST_N_HIDDEN] = { 0, 0, 0, SERVER_TEST_PIECES_LIMIT, 0 };
static const char *server_test_http1_not_modified = { "HTTP/1.1 304" };
static const char *server_test_http1_hidden = { "GET /json HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// a body much larger than what a stream keeps of it, in blocks, and the kilobytes that the process can grow while
// its handler reads it: what was read is not kept
#define SERVER_TEST_MEMORY_BLOCK			(1 << 16)
#define SERVER_TEST_MEMORY_BLOCKS			(1 << 9)
#define SERVER_TEST_MEMORY_LIMIT			(1 << 13)

// the frames of a body whose data is a few bytes with the most padding that a frame takes: together they are more
// than the window of a stream, and their data much less
#define SERVER_TEST_PADDED_FRAMES			300
#define SERVER_TEST_PADDED_DATA				4
#define SERVER_TEST_PADDED_PADDING			255
#define SERVER_TEST_PADDED_BYTE				'p'

// the responses that are cut in the middle of a send, and the window of their streams, that none of them fits in
#define SERVER_TEST_N_CUT_PATHS				4
#define SERVER_TEST_CUT_WINDOW				(1 << 3)
static const char *server_test_cut_paths[SERVER_TEST_N_CUT_PATHS] = { "/large", "/stream", "/trailers", "/file" };

// the frames of a response with an interim head: the 100 Continue, the head of the response and its data
#define SERVER_TEST_INTERIM_FRAMES			2

// the bodies that a handler could not read to their end, and the handlers that started to read one
static unsigned int server_pieces_failed = 0;
static unsigned int server_pieces_reading = 0;

// the same handler reads the body of a request of HTTP/1.1 by pieces: one with its length, and a chunked one
// with a trailer; the sum of the bytes of "short" is 560
static const char *server_test_http1_pieces_length = {
	"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: 5\r\n\r\nshort"
};
static const char *server_test_http1_pieces_chunked = {
	"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n"
	"2\r\nsh\r\n3\r\nort\r\n0\r\nX-Checksum: abc123\r\n\r\n"
};
static const char *server_test_http1_pieces_plain = { "5|560|0|0|1" };
static const char *server_test_http1_pieces_trailer = { "5|560|0|1|1" };

// the body of a request of HTTP/1.1 that arrives after its headers, in several pieces, larger than the buffer
// of its reader and than what a connection receives at once
#define SERVER_TEST_HTTP1_BODY				((1 << 16) + 333)
#define SERVER_TEST_HTTP1_BODY_PIECES		7
#define SERVER_TEST_HTTP1_HEAD_FORMAT		\
	"POST %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: %zu\r\n%s\r\n"
static const char *server_test_http1_ok = { "HTTP/1.1 200" };
static const char *server_test_http1_too_large = { "HTTP/1.1 413" };
static const char *server_test_http1_expect = { "Expect: 100-continue\r\n" };
static const char *server_test_http1_continue = { "HTTP/1.1 100 Continue" };

// a request whose body is read by pieces and the one that follows it in the same bytes: the connection is
// kept after a body that its handler read to its end
static const char *server_test_http1_pipelined = {
	"POST /pieces/sum HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nshort"
	"GET /json HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// a chunked body over the limit of its endpoint, that the handler finds while it reads
static const char *server_test_http1_over = {
	"POST /pieces/small HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
};
#define SERVER_TEST_HTTP1_CHUNK				2048
static const char *server_test_http1_chunk_head = { "800\r\n" };
static const char *server_test_http1_chunk_end = { "\r\n0\r\n\r\n" };

// the handler that reads the first bytes of a body and answers: its connection is closed, and its response says it
#define SERVER_TEST_PIECES_FIRST			4
static const char *server_test_http1_first = {
	"POST /pieces/first HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4096\r\n\r\nfirst bytes of a body that never ends"
};
static const char *server_test_http1_first_body = { "firs" };

// a chunk that is valid and one that is not, in the same bytes: the handler reads the bytes of the first one
// before the read that tells it that the body is not valid
static const char *server_test_http1_invalid = {
	"POST /pieces/first HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nsh\r\nzz\r\n"
};
static const char *server_test_http1_invalid_body = { "\r\n\r\nsh" };
static const char *server_test_http1_close = { "Connection: close" };

// the same request over HTTP/1.1, with a chunked body and its trailers after the last chunk
static const char *server_test_http1_described = {
	"POST /described HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n"
	"5\r\nshort\r\n0\r\nX-Checksum: abc123\r\nX-Pieces: 1\r\n\r\n"
};
static const char *server_test_http1_described_trailers = { "2|abc123|2|http" };

// the bytes of a body that does not match its content-length
#define SERVER_TEST_SHORT_BODY				5
static const char *server_test_short_body = { "short" };
static const char *server_test_long_length = { "10" };
static const char *server_test_small_length = { "3" };

// the windows that the client opens after it held a response
#define SERVER_TEST_OPEN_WINDOW				((1 << 18) + (1 << 16))

// the data that an output takes before it is written
#define SERVER_TEST_EXACT_SIZE				(1 << 18)
#define SERVER_TEST_EXACT_TIMEOUT			(1 << 10)

// the connections that fill the threads of the pool with their requests, and the ones that fill its queue
#define SERVER_TEST_HEAD_THREADS			(SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING)
#define SERVER_TEST_HEAD_CLIENTS			(SERVER_TEST_HEAD_THREADS * 3)
#define SERVER_TEST_HEAD_QUEUE				((SERVER_TEST_HEAD_CLIENTS - SERVER_TEST_HEAD_THREADS) * SERVER_TEST_MAX_RUNNING)

// a socket that does not take an output at once
#define SERVER_TEST_SMALL_BUFFER			(1 << 12)

// more than a tick of the timers of a loop, in milliseconds
#define SERVER_TEST_LATE_STEP				(EVENT_WHEEL_TICK + (1u << 5))

// a client whose windows never keep a response, and more of them than what its socket takes
#define SERVER_TEST_STUCK_WINDOW			((1u << 30) - 1)
#define SERVER_TEST_STUCK_STREAMS			(1u << 6)
#define SERVER_TEST_SMALL_WINDOW			(1 << 10)

// a max frame size of the client larger than the default one
#define SERVER_TEST_CLIENT_FRAME_SIZE		((1 << 14) + (1 << 12))
#define SERVER_TEST_CLIENT_WINDOW			(1 << 20)

// a cerver whose streams take a small window, and that takes large frames
#define SERVER_TEST_STREAM_WINDOW			1000
#define SERVER_TEST_LARGE_FRAME_SIZE		(1 << 17)

// the largest DATA frame of a response, also for a client that takes larger ones
#define SERVER_TEST_DATA_FRAME_SIZE			(1 << 16)

// 25 fields of 1 KB, that only a cerver with a larger limit sends
#define SERVER_TEST_WIDE_FIELDS				25
#define SERVER_TEST_WIDE_VALUE				(1 << 10)
// milliseconds, and the microseconds between two looks at the places of a limiter
#define SERVER_TEST_LIMITER_HOUR			(60 * 60 * 1000)
#define SERVER_TEST_LIMITER_WAIT			1000
#define SERVER_TEST_LIMITER_TIMEOUT			8

#define SERVER_TEST_WIDE_NAME				"x-wide-"
#define SERVER_TEST_WIDE_NAME_SIZE			16
#define SERVER_TEST_WIDE_LIMIT				(1 << 16)

// the small limits of the cervers of the limits and of the defenses
#define SERVER_TEST_MAX_STREAMS				2
#define SERVER_TEST_MAX_REQUEST				(1 << 10)
#define SERVER_TEST_MAX_LIST				(1 << 10)
#define SERVER_TEST_TOO_LARGE_BODY			((1 << 11) + 1)

// the requests that are answered before their end, more than twice the streams of the cerver of the limits,
// and the step between the streams of a client
#define SERVER_TEST_EARLY_REQUESTS			((2 * SERVER_TEST_MAX_STREAMS) + 1)
#define SERVER_TEST_STREAM_STEP				2

// the bytes that a stream keeps before its WebSocket started: the window of a stream of the protocol
#define SERVER_TEST_TUNNEL_WINDOW			65535
#define SERVER_TEST_LARGE_FIELD				((1 << 10) + (1 << 9))
#define SERVER_TEST_MAX_RESETS				4
#define SERVER_TEST_MAX_CONTROL				8
#define SERVER_TEST_FLOOD					(SERVER_TEST_MAX_CONTROL + 2)
#define SERVER_TEST_SETTINGS_TIMEOUT		1

// the PING ACK that arrive before the GOAWAY of a flood: the SETTINGS of the client counts as one control frame
#define SERVER_TEST_FLOOD_PINGS				SERVER_TEST_MAX_CONTROL
#define SERVER_TEST_FLOOD_SETTINGS			(SERVER_TEST_MAX_CONTROL - 1)

// the size of the fragments of a header block that grows over its limit, and the CONTINUATION frames after its
// HEADERS that pass the limit of an attack: four times the largest list with a frame
#define SERVER_TEST_FRAGMENT_SIZE			HTTP2_FRAME_DEFAULT_MAX_SIZE
#define SERVER_TEST_ABUSE_FRAGMENTS			5

// a field that is larger than the list of the server and than a frame, but not an attack
#define SERVER_TEST_HUGE_FIELD				((1 << 15) + (1 << 13))

// the milliseconds of a request whose turn in the queue does not come
#define SERVER_TEST_QUEUE_TIMEOUT			(1 << 9)

// the pieces of a header block that is sent in CONTINUATION frames
#define SERVER_TEST_BLOCK_PIECES			3

// a stream id after the ones that a test used, and the most streams that a retry opens
#define SERVER_TEST_RETRIES					(1 << 6)
#define SERVER_TEST_RETRY_NANOSECONDS		(1L << 22)

// a frame type that RFC 9113 does not define, and its payload
#define SERVER_TEST_UNKNOWN_TYPE			0xFA
#define SERVER_TEST_UNKNOWN_SIZE			10

// the payload of a PRIORITY frame: the stream it depends on and its weight
#define SERVER_TEST_PRIORITY_WEIGHT			15

// an index that is in no table of an empty decoder: the first one of its dynamic table
#define SERVER_TEST_INVALID_INDEX			(0x80 | (HTTP2_HPACK_STATIC_ENTRIES + 1))

// the bytes of the memory that a new HttpCerver can take
#define SERVER_TEST_POISON					0x63

// the blocks of the size of an HttpCerver that are poisoned before one is created
#define SERVER_TEST_POISON_BLOCKS			8

// the WINDOW_UPDATE frames that a client can send without any DATA, and the small responses whose updates pass them
#define SERVER_TEST_UPDATES_GRACE			(1 << 6)
#define SERVER_TEST_SMALL_RESPONSES			((1 << 6) + (1 << 4))

// the requests of one connection that the pool handles at once: half of its threads
#define SERVER_TEST_MAX_RUNNING				(SERVER_TEST_THREADS / 2)

// how long a response that waits is watched, and the most seconds of processor that the process uses meanwhile
#define SERVER_EVENTS_QUIET_MICROSECONDS	500000
#define SERVER_EVENTS_QUIET_CPU				0.1
#define SERVER_EVENTS_QUIET_STREAMS			SERVER_TEST_MAX_RUNNING
#define SERVER_EVENTS_NANOSECONDS			1000000000.0

// the requests that one connection sends while its handlers are blocked, more than the ones that run
#define SERVER_TEST_QUEUED					6

// a limit of streams that is over the ones that run, so a stream can wait inside it
#define SERVER_TEST_QUEUE_STREAMS			(SERVER_TEST_MAX_RUNNING + 1)

// the seconds that a request of another connection takes at most while one connection has its handlers blocked
#define SERVER_TEST_PROMPT_SECONDS			2

// the bytes of a response of HTTP/1.1 with its chunks and its trailers
#define SERVER_TEST_HTTP1_SIZE				(1 << 12)

#define SERVER_TEST_MILLISECONDS_PER_SECOND	1000.0

static const u8 server_test_ping_payload[HTTP2_FRAME_PING_SIZE] = { 'c', 'e', 'r', 'v', 'e', 'r', 'h', '2' };

// a PRIORITY_UPDATE of stream 1 with its field value
static const u8 server_test_priority_update[] = { 0, 0, 0, 1, 'u', '=', '1' };

// a preface whose last bytes are not the ones of HTTP/2
static const char *server_test_bad_preface = { "PRI * HTTP/2.0\r\n\r\nXX\r\n\r\n" };

static const char *server_test_http1_request = { "GET /json HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// the trailers of a streamed response, with names in mixed case that HTTP/2 sends in lower case
static const char *server_test_checksum_name = { "X-Checksum" };
static const char *server_test_checksum_field = { "x-checksum" };
static const char *server_test_checksum_value = { "c3e4f00d" };
static const char *server_test_pieces_name = { "X-Pieces" };
static const char *server_test_pieces_field = { "x-pieces" };
static const char *server_test_pieces_value = { "3" };

static const char *server_test_http1_trailers = {
	"GET /trailers HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *server_test_http1_no_trailers = {
	"GET /trailers-null HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

// the chunked body of the pieces over HTTP/1.1, with its trailers after the last chunk and without them
static const char *server_test_chunked_trailers = {
	"d\r\nfirst piece, \r\ne\r\nsecond piece, \r\na\r\nlast piece\r\n0\r\nX-Checksum: c3e4f00d\r\nX-Pieces: 3\r\n\r\n"
};

static const char *server_test_chunked_plain = {
	"d\r\nfirst piece, \r\ne\r\nsecond piece, \r\na\r\nlast piece\r\n0\r\n\r\n"
};

static const char *server_test_head_end = { "\r\n\r\n" };

static const unsigned char server_test_alpn_both[] = { 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
static const unsigned char server_test_alpn_http1[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
static const char *server_test_own_alpn = { "h2,http/1.1" };
static const char *server_test_h2 = { "h2" };

// the fields that a response of HTTP/2 never has (RFC 9113 section 8.2.2)
static const char *server_test_connection_fields[] = {
	"connection", "transfer-encoding", "keep-alive", "upgrade", "proxy-connection"
};

#define SERVER_TEST_N_CONNECTION_FIELDS		5

// the code of a WebSocket that closed
#define SERVER_TUNNEL_NORMAL				1000

// the messages that a client sends before it leaves, and the time that each one takes
#define SERVER_TUNNEL_LAST_MESSAGES			10
#define SERVER_TUNNEL_MESSAGE_WAIT			20000
#define SERVER_TUNNEL_SMALL_SIZE			(1 << 6)

// the pings of a client that does not open its windows, the limit of the queue, and the windows that take all of it
#define SERVER_TUNNEL_PINGS					(1 << 8)
#define SERVER_TUNNEL_PINGS_QUEUE			(1 << 12)
#define SERVER_TUNNEL_PINGS_WINDOW			(1 << 20)

// the times that a stream ends while another thread sends in its WebSocket
#define SERVER_TUNNEL_SENDER_ROUNDS			10

// the window of the streams when only the one of the connection holds them
#define SERVER_TUNNEL_STREAM_WINDOW			(1 << 20)

// the messages before the close of the server, and a window with place for a part of one
#define SERVER_TUNNEL_BYE_MESSAGES			5
#define SERVER_TUNNEL_SMALL_WINDOW			(1 << 3)

static u16 server_test_port = SERVER_TEST_PORT_BASE;

// the parts of the suite that test/run.sh runs at the same time: each model of the server, with its own ports. The part
// that is not here has everything else
typedef struct ServerTestPart {

	const char *name;
	CerverHandlerType handler_type;
	unsigned int io_threads;
	u16 port;

} ServerTestPart;

static const ServerTestPart server_test_parts[] = {
	{ "threads", CERVER_HANDLER_TYPE_THREADS, 0, SERVER_TEST_PARTS_PORT_BASE },
	{ "loop", CERVER_HANDLER_TYPE_EVENTS, 1, SERVER_TEST_PARTS_PORT_BASE + SERVER_TEST_PARTS_PORTS },
	{ "loops", CERVER_HANDLER_TYPE_EVENTS, SERVER_TEST_IO_THREADS, SERVER_TEST_PARTS_PORT_BASE + (2 * SERVER_TEST_PARTS_PORTS) }
};

// how the cervers of the tests handle their connections
static CerverHandlerType server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;
static unsigned int server_test_io_threads = 0;

static u8 *server_test_large = NULL;

typedef struct ServerTest {

	Cerver *cerver;
	HttpCerver *http_cerver;
	pthread_t thread;
	u16 port;

	unsigned int fds;

} ServerTest;

#pragma region gate

static pthread_mutex_t server_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool server_gate_open = false;

// the handlers that wait at the gate, and what their responses did
static unsigned int server_blocked = 0;
static unsigned int server_block_sent = 0;
static unsigned int server_block_failed = 0;
static unsigned int server_block_ended = 0;

static void server_gate_reset (void) {

	(void) pthread_mutex_lock (&server_gate_mutex);
	server_gate_open = false;
	(void) pthread_mutex_unlock (&server_gate_mutex);

	__atomic_store_n (&server_blocked, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_block_sent, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_block_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_block_ended, 0, __ATOMIC_SEQ_CST);

}

static void server_gate_release (void) {

	(void) pthread_mutex_lock (&server_gate_mutex);
	server_gate_open = true;
	(void) pthread_mutex_unlock (&server_gate_mutex);

}

static void server_gate_wait_blocked (const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (&server_blocked, expected, TEST_WAIT_SECONDS), expected, NULL);

}

static bool server_gate_is_open (void) {

	(void) pthread_mutex_lock (&server_gate_mutex);
	const bool open = server_gate_open;
	(void) pthread_mutex_unlock (&server_gate_mutex);

	return open;

}

// the handlers of the queue that run at once, the most that ever did, and the ones that started
static unsigned int server_queue_running = 0;
static unsigned int server_queue_peak = 0;
static unsigned int server_queue_started = 0;

// the handlers that look at their client: the ones that started, the ones whose client left and that saw it,
// and the ones whose client stayed and that saw it gone
static unsigned int server_gone_started = 0;
static unsigned int server_gone_seen = 0;
static unsigned int server_watch_gone = 0;

// the handlers of the counted large response that started and that ended, and the ones whose response failed
static unsigned int server_large_started = 0;
static unsigned int server_large_ended = 0;
static unsigned int server_large_failed = 0;

// the ends of a stream with trailers that failed
static unsigned int server_trailers_failed = 0;

static void server_counters_reset (void) {

	__atomic_store_n (&server_queue_running, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_queue_peak, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_queue_started, 0, __ATOMIC_SEQ_CST);

	__atomic_store_n (&server_gone_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_gone_seen, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_watch_gone, 0, __ATOMIC_SEQ_CST);

	__atomic_store_n (&server_large_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_large_ended, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_large_failed, 0, __ATOMIC_SEQ_CST);

	__atomic_store_n (&server_trailers_failed, 0, __ATOMIC_SEQ_CST);

}

#pragma endregion

#pragma region handlers

// GET /json
static void server_test_json_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_render_json (http_receive, HTTP_STATUS_OK, server_test_json, strlen (server_test_json));

}

// POST /echo, the body as it came
static void server_test_echo_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *body = http_request_get_body (request);

	(void) http_response_render_text (
		http_receive, HTTP_STATUS_OK, (body && body->len) ? body->str : "", (body && body->len) ? body->len : 0
	);

}

// POST /described, what the request says of itself after its body: the number of its trailers, the value of one
// of them, the version of its protocol and its scheme
static void server_test_described_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	size_t length = 0;
	const char *checksum = http_request_get_trailer (request, server_test_request_trailer, &length);

	char described[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	const int written = snprintf (
		described, sizeof (described), "%u|%.*s|%d|%s",
		http_request_get_trailers_count (request),
		(int) length, checksum ? checksum : "",
		(int) http_request_get_protocol_version (request),
		http_request_get_scheme (request)
	);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, described, (written > 0) ? (size_t) written : 0);

}

static char server_test_file[] = SERVER_TEST_FILE_TEMPLATE;

// GET /file, the file of the test
static void server_test_file_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send_file (http_receive, HTTP_STATUS_OK, server_test_file);

}

typedef size_t (*ServerFileEtag) (const struct stat *status, char *buffer);

// the size of the file of the test after its status is read, only once; a negative one does not change it
static off_t server_test_file_next_size = -1;

// the library calls this one after it reads the status of the file that it opened, and before it reads its contents:
// it is the only way to change a file between them
size_t http_etag_from_file (const struct stat *status, char *buffer) {

	const off_t size = __atomic_exchange_n (&server_test_file_next_size, -1, __ATOMIC_SEQ_CST);
	if (size > -1) test_check_int_eq (truncate (server_test_file, size), 0, NULL);

	ServerFileEtag next = NULL;

	// a function pointer can not be converted from a void * in ISO C, its bytes are copied
	void *symbol = dlsym (RTLD_NEXT, "http_etag_from_file");
	(void) memcpy (&next, &symbol, sizeof (ServerFileEtag));

	return next (status, buffer);

}

// GET /nothing, the file of the test with a status that has no body
static void server_test_file_nothing_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send_file (http_receive, HTTP_STATUS_NO_CONTENT, server_test_file);

}

// GET /video, the ranges of the file of the test
static void server_test_file_video_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_handle_video (http_receive, server_test_file);

}

#pragma region held

// a thread that stops right after it leaves the socket of its connection: what it did not do before that, the other
// responses of the connection wait for. The runtime of a sanitizer has the unlock, so its builds do not hold any

// more than the time that the client waits for the other response
#define SERVER_HELD_SECONDS					8

#define SERVER_HELD_TIMEOUT					(1 << 11)

#define SERVER_HELD_STEP_NANOSECONDS		(1000 * 1000)

// a file of one piece that does not leave with its head, and the largest one that does
#define SERVER_HELD_FILE_SIZE				((1 << 15) + 1)
#define SERVER_HELD_SMALL_SIZE				(1 << 15)

#if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
	#define SERVER_HELD_SANITIZED
#elif defined (__has_feature)
	#if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
		#define SERVER_HELD_SANITIZED
	#endif
#endif

// the head of a file leaves the socket before its contents
#define SERVER_HELD_FILE_SKIPPED			1

// the mutex whose unlock stops the thread, after the ones that are skipped
static __thread pthread_mutex_t *server_held_mutex = NULL;
static __thread unsigned int server_held_skipped = 0;

// with __atomic
static bool server_held_reached = false;
static bool server_held_released = false;

// the mutex that this thread gives to another one each time that it unlocks it, and whether that one has to take it,
// with __atomic
static __thread pthread_mutex_t *server_given_mutex = NULL;
static bool server_given = false;

#ifndef SERVER_HELD_SANITIZED

// the definition matches the declaration of glibc, that does not throw in C++
#ifdef __cplusplus
#define SERVER_HELD_NO_THROW				noexcept (true)
#define SERVER_HELD_LINKAGE					extern "C"
#else
#define SERVER_HELD_NO_THROW
#define SERVER_HELD_LINKAGE
#endif

typedef int (*ServerHeldUnlock) (pthread_mutex_t *mutex);

static void server_held_wait (void) {

	static const struct timespec step = { 0, SERVER_HELD_STEP_NANOSECONDS };

	__atomic_store_n (&server_held_reached, true, __ATOMIC_SEQ_CST);

	const double deadline = test_wait_now () + (double) (SERVER_HELD_SECONDS * test_time_scale ());
	while (!__atomic_load_n (&server_held_released, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) {
		(void) nanosleep (&step, NULL);
	}

}

// until the other thread took it
static void server_given_wait (void) {

	__atomic_store_n (&server_given, true, __ATOMIC_SEQ_CST);

	const double deadline = test_wait_now () + (double) test_time_scale ();
	while (__atomic_load_n (&server_given, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) (void) sched_yield ();

}

// the one of the system, the one after this program
static ServerHeldUnlock server_held_unlock_next (void) {

	static ServerHeldUnlock next = NULL;

	ServerHeldUnlock found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		// a function pointer can not be converted from a void * in ISO C, its bytes are copied
		void *symbol = dlsym (RTLD_NEXT, "pthread_mutex_unlock");
		(void) memcpy (&found, &symbol, sizeof (ServerHeldUnlock));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

SERVER_HELD_LINKAGE int pthread_mutex_unlock (pthread_mutex_t *mutex) SERVER_HELD_NO_THROW {

	const bool watched = (mutex == server_held_mutex);
	const bool held = watched && !server_held_skipped;

	if (held) server_held_mutex = NULL;
	else if (watched) server_held_skipped -= 1;

	ServerHeldUnlock next = server_held_unlock_next ();
	const int result = next ? next (mutex) : EINVAL;

	if (held) server_held_wait ();
	if (server_given_mutex && (mutex == server_given_mutex)) server_given_wait ();

	return result;

}

// the waits of the threads with a deadline last longer while this is set: a stream that nobody wakes up does not go
// on by itself; with __atomic
static bool server_waits_long = false;
static unsigned int server_waits_woken = 0;

// more than the time that the client waits for a frame
#define SERVER_WAITS_SECONDS				32

typedef int (*ServerWaitsTimed) (pthread_cond_t *condition, pthread_mutex_t *mutex, const struct timespec *deadline);

// the one of the system: the first version of some machines has another condition, and it is the one of dlsym ()
static ServerWaitsTimed server_waits_next (void) {

	static ServerWaitsTimed next = NULL;

	ServerWaitsTimed found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlvsym (RTLD_NEXT, "pthread_cond_timedwait", "GLIBC_2.3.2");
		if (!symbol) symbol = dlsym (RTLD_NEXT, "pthread_cond_timedwait");
		(void) memcpy (&found, &symbol, sizeof (ServerWaitsTimed));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

SERVER_HELD_LINKAGE int pthread_cond_timedwait (
	pthread_cond_t *condition, pthread_mutex_t *mutex, const struct timespec *deadline
) {

	const bool waits_long = __atomic_load_n (&server_waits_long, __ATOMIC_SEQ_CST);

	struct timespec until = *deadline;
	if (waits_long) until.tv_sec += SERVER_WAITS_SECONDS;

	const int result = server_waits_next () (condition, mutex, &until);
	if (waits_long && !result) (void) __atomic_add_fetch (&server_waits_woken, 1, __ATOMIC_SEQ_CST);

	return result;

}

#endif

// waits until the thread of the response stopped
static void server_held_expect (void) {

	#ifndef SERVER_HELD_SANITIZED
	static const struct timespec step = { 0, SERVER_HELD_STEP_NANOSECONDS };

	const double deadline = test_wait_now () + (double) test_time_scale ();
	while (!__atomic_load_n (&server_held_reached, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) {
		(void) nanosleep (&step, NULL);
	}

	test_check_true (__atomic_load_n (&server_held_reached, __ATOMIC_SEQ_CST));
	#endif

}

// GET /held, a small response
static void server_held_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	server_held_skipped = 0;
	server_held_mutex = http_receive->cr->socket->write_mutex;

	server_test_json_handler (http_receive, request);

}

// GET /piece, a file of one piece
static void server_held_file_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	server_held_skipped = SERVER_HELD_FILE_SKIPPED;
	server_held_mutex = http_receive->cr->socket->write_mutex;

	server_test_file_handler (http_receive, request);

}

// GET /small, a file whose thread stops the first time that it leaves the socket
static void server_held_small_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	server_held_skipped = 0;
	server_held_mutex = http_receive->cr->socket->write_mutex;

	server_test_file_handler (http_receive, request);

}

#pragma endregion

static void server_test_pieces_handler (
	const HttpReceive *http_receive, const HttpRequest *request
);

// POST /pieces/held, the body read to its end and its trailers read again and again until the gate opens
static void server_test_pieces_held_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	HttpRequest *streamed = (HttpRequest *) request;

	u8 piece[SERVER_TEST_PIECE_SIZE];
	while (http_request_body_read (streamed, piece, sizeof (piece)) > 0);

	test_counter_add (&server_blocked);

	unsigned int found = 0;
	const double limit = test_wait_limit ();
	while (!server_gate_is_open ()) {
		test_wait_check (limit, "server_gate_is_open ()");

		size_t length = 0;
		if (http_request_get_trailer (request, server_test_held_name, &length)) found += 1;

		(void) usleep (SERVER_TEST_HELD_PAUSE);
	}

	test_check (found > 0, "the trailers did not reach the handler that holds them");
	test_check_unsigned_eq (http_request_get_trailers_count (request), 1, NULL);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released));

}

// GET /pieces/unread, answered without reading the body of its request, by an endpoint whose responses have an
// entity tag: a request that has it already is answered with a 304
static void server_test_pieces_unread_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released));

}

// POST /pieces/drained, answered once its body was read to its end or to its error
static void server_test_pieces_drained_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	u8 piece[SERVER_TEST_PIECE_SIZE];
	while (http_request_body_read ((HttpRequest *) request, piece, sizeof (piece)) > 0);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released));

}

// POST /pieces/nothing, answered with a 204 without reading the body of its request
static void server_test_pieces_nothing_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_create_and_send (HTTP_STATUS_NO_CONTENT, NULL, 0, http_receive);

}

// GET /heads/own, a response with headers of its own: one with any name, two with the same name, and one that
// replaces the one that cerver adds
static void server_test_heads_own_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_header (response, HTTP_HEADER_CONTENT_TYPE, "text/plain");
	(void) http_response_add_content_length_header (response, strlen (server_test_released));
	(void) http_response_add_header (response, HTTP_HEADER_SERVER, SERVER_TEST_HEADS_SERVER);
	(void) http_response_header_add_with_name (response, "X-Own", "yes");
	(void) http_response_header_add_with_name (response, "Set-Cookie", "first=1; Path=/");
	(void) http_response_header_add_with_name (response, "Set-Cookie", "second=2; Path=/");
	(void) http_response_set_data_ref (response, server_test_released, strlen (server_test_released));
	(void) http_response_send (response, http_receive);
	http_response_return (response);

}

// GET /encoded, a response with the Transfer-Encoding and the Content-Length of its handler
static void server_test_encoded_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_header (response, HTTP_HEADER_TRANSFER_ENCODING, "chunked");
	(void) http_response_add_header (response, HTTP_HEADER_CONNECTION, "keep-alive");
	(void) http_response_add_content_length_header (response, strlen (server_test_released));
	(void) http_response_set_data_ref (response, server_test_released, strlen (server_test_released));
	(void) http_response_send (response, http_receive);
	http_response_return (response);

}

// GET /heads/zip, a response that its endpoint compresses for a client that takes it
static void server_test_heads_zip_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	char text[SERVER_TEST_HEADS_ZIP_SIZE];
	(void) memset (text, SERVER_TEST_HEADS_ZIP_BYTE, sizeof (text));

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, text, sizeof (text));

}

// GET /heads/tagged, the same with the Vary and the entity tag of its application
static void server_test_heads_tagged_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	char text[SERVER_TEST_HEADS_ZIP_SIZE];
	(void) memset (text, SERVER_TEST_HEADS_ZIP_BYTE, sizeof (text));

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_header (response, HTTP_HEADER_CONTENT_TYPE, "text/plain");
	(void) http_response_add_content_length_header (response, sizeof (text));
	(void) http_response_header_add_with_name (response, "Vary", "Cookie");
	(void) http_response_add_header (response, HTTP_HEADER_ETAG, "\"own-1\"");
	(void) http_response_set_data_ref (response, text, sizeof (text));
	(void) http_response_send (response, http_receive);
	http_response_return (response);

}

// GET /heads/raw, a response whose header is the bytes that its handler wrote
static void server_test_heads_raw_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	char header[SERVER_TEST_DESCRIBED_SIZE * 2] = { 0 };
	const int length = snprintf (header, sizeof (header), SERVER_TEST_HEADS_RAW_FORMAT, strlen (server_test_released));

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	http_response_set_header (response, strdup (header), (size_t) length);
	(void) http_response_set_data_ref (response, server_test_released, strlen (server_test_released));
	(void) http_response_send (response, http_receive);
	http_response_return (response);

}

// GET /status, a response with a status that no response can have
static void server_test_status_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_render_text (
		http_receive, (http_status) SERVER_TEST_BAD_STATUS, server_test_released, strlen (server_test_released)
	);

}

static void server_test_empty_stream (const HttpReceive *http_receive, const http_status status) {

	HttpResponse *response = http_response_create (status, NULL, 0);
	test_check_ptr (response);

	test_check_unsigned_eq (http_response_stream_begin (http_receive, response), 0, NULL);
	test_check_unsigned_eq (
		http_response_stream_write (http_receive, server_test_released, strlen (server_test_released)), 0, NULL
	);
	test_check_unsigned_eq (http_response_stream_end (http_receive), 0, NULL);

	http_response_delete (response);

}

// GET /endless, a response that only ends when a piece of it fails
static void server_test_endless_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_ptr (response);

	test_check_unsigned_eq (http_response_stream_begin (http_receive, response), 0, NULL);
	const double limit = test_wait_limit ();
	while (!http_response_stream_write (http_receive, server_test_released, strlen (server_test_released))) {
		test_wait_check (limit, "the end of the stream of a client that left");

		(void) usleep (SERVER_TEST_ENDLESS_PAUSE * SERVER_TEST_MICROSECONDS);
	}

	test_check_false (http_response_stream_is_active (http_receive));
	test_check_unsigned_eq (CERVER_STATS_GET (http_receive->http_cerver->n_failed_responses), 1, NULL);

	http_response_delete (response);

}

// GET /empty/:kind/:status, a body with a status that can be one of the ones that do not have it
static void server_test_empty_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	const char *kind = http_request_get_param_at_idx (request, 0)->str;
	const http_status status = (http_status) atoi (http_request_get_param_at_idx (request, 1)->str);

	if (!strcmp (kind, "text")) {
		test_check_unsigned_eq (http_response_render_text (
			http_receive, status, server_test_released, strlen (server_test_released)
		), 0, NULL);
	}

	else if (!strcmp (kind, "file")) {
		test_check_unsigned_eq (http_response_send_file (http_receive, status, "./test/web/public/index.html"), 0, NULL);
	}

	else server_test_empty_stream (http_receive, status);

}

// POST /pieces/gated, the body read by pieces once the gate opens: until then its handler reads nothing of it
static void server_test_pieces_gated_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) pthread_mutex_lock (&server_gate_mutex);
	test_counter_add (&server_blocked);
	test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
	(void) pthread_mutex_unlock (&server_gate_mutex);

	server_test_pieces_handler (http_receive, request);

}

// POST /pieces/first, the first bytes of the body, and the handler answers without reading the rest
static void server_test_pieces_first_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	char first[SERVER_TEST_PIECES_FIRST + 1] = { 0 };

	const ssize_t bytes = http_request_body_read ((HttpRequest *) request, first, SERVER_TEST_PIECES_FIRST);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, first, (bytes > 0) ? (size_t) bytes : 0);

}

// POST /pieces/sum and /pieces/small, the body read by pieces: how many bytes it had, the sum of them, whether the
// request kept a body, and the number of its trailers; a body that could not be read to its end is not answered
// here, cerver answers it
static void server_test_pieces_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	HttpRequest *streamed = (HttpRequest *) request;

	u8 piece[SERVER_TEST_PIECE_SIZE];
	size_t total = 0;
	u64 sum = 0;

	test_counter_add (&server_pieces_reading);

	ssize_t bytes = 0;
	while ((bytes = http_request_body_read (streamed, piece, sizeof (piece))) > 0) {
		for (ssize_t index = 0; index < bytes; index++) sum += piece[index];

		total += (size_t) bytes;
	}

	// a connection that can not give the body by pieces has it in memory
	const String *body = http_request_get_body (request);
	if ((bytes < 0) && !http_request_body_is_streaming (request) && body) {
		for (unsigned int index = 0; index < body->len; index++) sum += (u8) body->str[index];

		total = body->len;
		bytes = 0;
	}

	if (bytes < 0) {
		test_counter_add (&server_pieces_failed);
		return;
	}

	char described[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	const int written = snprintf (
		described, sizeof (described), "%zu|%llu|%d|%u|%d",
		total, (unsigned long long) sum,
		http_request_get_body (request) ? 1 : 0,
		http_request_get_trailers_count (request),
		http_request_body_is_streaming (request) ? 1 : 0
	);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, described, (written > 0) ? (size_t) written : 0);

}

// GET /large
static void server_test_large_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, (const char *) server_test_large, SERVER_TEST_LARGE_SIZE);

}

#define SERVER_TEST_PARTS						200
#define SERVER_TEST_PART_SIZE					(1 << 11)
#define SERVER_TEST_PARTS_LAST					4
#define SERVER_TEST_PART_INTERVAL				20000000L

// GET /parts, a stream of small pieces for some seconds, that fit in the windows of its client, and some large ones
// that do not
static void server_test_parts_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_large_started);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	u8 result = http_response_stream_begin (http_receive, response);
	http_response_return (response);

	const struct timespec interval = { 0, SERVER_TEST_PART_INTERVAL };
	for (unsigned int index = 0; !result && (index < SERVER_TEST_PARTS); index++) {
		result = http_response_stream_write (http_receive, server_test_large, SERVER_TEST_PART_SIZE);
		(void) nanosleep (&interval, NULL);
	}

	for (unsigned int index = 0; !result && (index < SERVER_TEST_PARTS_LAST); index++) {
		result = http_response_stream_write (http_receive, server_test_large, SERVER_TEST_LARGE_SIZE);
	}

	if (!result) result = http_response_stream_end (http_receive);

	if (result) test_counter_add (&server_large_failed);

	test_counter_add (&server_large_ended);

}

// GET /counted, the large response of a handler that counts its start, its end and its failure
static void server_test_counted_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_large_started);

	if (http_response_render_text (http_receive, HTTP_STATUS_OK, (const char *) server_test_large, SERVER_TEST_LARGE_SIZE)) {
		test_counter_add (&server_large_failed);
	}

	test_counter_add (&server_large_ended);

}

#define SERVER_TEST_WHOLE_SIZE					(1 << 20)

static u8 server_test_whole[SERVER_TEST_WHOLE_SIZE];

#define SERVER_TEST_TAIL_SIZE					(1 << 17)

// 1 while the handlers of GET /tail wait for the loop to be in its first write, so that none of them is in it
static int server_test_tail_waits = 0;

// GET /tail, a response that fits in what a stream keeps to send: its handler returns before its client takes it
static void server_test_tail_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_large_started);

	const double limit = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (__atomic_load_n (&server_test_tail_waits, __ATOMIC_SEQ_CST) && (test_wait_now () < limit)) {
		(void) usleep (SERVER_TEST_MICROSECONDS);
	}

	const u8 result = http_response_render_text (
		http_receive, HTTP_STATUS_OK, (const char *) server_test_whole, SERVER_TEST_TAIL_SIZE
	);

	if (result) test_counter_add (&server_large_failed);

	test_counter_add (&server_large_ended);

}

// GET /whole, a response that is larger than what a stream keeps to send, that its handler gives in one call
static void server_test_whole_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_large_started);

	if (http_response_render_text (http_receive, HTTP_STATUS_OK, (const char *) server_test_whole, SERVER_TEST_WHOLE_SIZE)) {
		test_counter_add (&server_large_failed);
	}

	test_counter_add (&server_large_ended);

}

// GET /huge, a response that the buffers of a socket do not keep: its thread waits for the socket of its client
#define SERVER_TEST_HUGE_SIZE					(1 << 24)

static u8 server_test_huge[SERVER_TEST_HUGE_SIZE];

// this thread is the one that sends it: it also asks the kernel for what its client confirmed, while it waits
static __thread bool server_test_huge_sends = false;

static void server_test_huge_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_huge_sends = true;

	test_counter_add (&server_large_started);

	if (http_response_render_text (
		http_receive, HTTP_STATUS_OK, (const char *) server_test_huge, SERVER_TEST_HUGE_SIZE
	)) {
		test_counter_add (&server_large_failed);
	}

	test_counter_add (&server_large_ended);

	server_test_huge_sends = false;

}

// the requests that a connection of a cerver with an event loop runs at a time: half of the threads of its pool
#define SERVER_TEST_TOGETHER					(SERVER_TEST_THREADS / 2)

static unsigned int server_together_inside = 0;

// GET /together, that waits until as many of them run at a time as a connection has places: one that waited alone
// says that there is no service
static void server_test_together_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_together_inside);

	const double start = test_wait_now ();
	const double patience = ((double) TEST_WAIT_SECONDS * (double) test_time_scale ()) / 2;

	bool all = false;
	while (!all && ((test_wait_now () - start) < patience)) {
		all = (__atomic_load_n (&server_together_inside, __ATOMIC_SEQ_CST) >= SERVER_TEST_TOGETHER);
		if (!all) (void) usleep (SERVER_TEST_MICROSECONDS * 10);
	}

	(void) http_response_json_msg_send (
		http_receive, all ? HTTP_STATUS_OK : HTTP_STATUS_SERVICE_UNAVAILABLE, "together"
	);

}

#define SERVER_TEST_FOUR_SIZE					(1 << 22)

// GET /four, the first 4 MiB of that response
static void server_test_four_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_large_started);

	if (http_response_render_text (
		http_receive, HTTP_STATUS_OK, (const char *) server_test_huge, SERVER_TEST_FOUR_SIZE
	)) {
		test_counter_add (&server_large_failed);
	}

	test_counter_add (&server_large_ended);

}

// the first piece of the stream with a pause: little for the time of the pause, and more than its socket takes at
// once with the buffer to send that its handler gives it, when its client has a small one to receive
#define SERVER_TEST_PAUSE_FIRST					(1 << 15)
#define SERVER_TEST_PAUSE_BUFFER				(1 << 13)

// the handler of a stream gives its socket a small buffer to send: its thread waits for its client with few bytes
static void server_test_narrow (const HttpReceive *http_receive) {

	const int size = SERVER_TEST_PAUSE_BUFFER;
	(void) setsockopt (http_receive_get_sock_fd (http_receive), SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));

}

// the pieces of the stream of /narrow: each one is a turn of its stream in the socket of its connection
#define SERVER_TEST_NARROW_PIECES				256
#define SERVER_TEST_NARROW_PIECE				(1 << 12)

// GET /narrow, a stream of small pieces through a socket with a small buffer to send: two of them in a connection
// take turns in its socket
static void server_test_narrow_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_narrow (http_receive);

	test_counter_add (&server_large_started);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	u8 result = http_response_stream_begin (http_receive, response);
	http_response_return (response);

	for (unsigned int index = 0; !result && (index < SERVER_TEST_NARROW_PIECES); index++) {
		result = http_response_stream_write (http_receive, server_test_whole, SERVER_TEST_NARROW_PIECE);
	}

	if (!result) result = http_response_stream_end (http_receive);

	if (result) test_counter_add (&server_large_failed);

	test_counter_add (&server_large_ended);

}

// GET /pause, a stream: a first piece, nothing until the test opens the gate, as a handler that works on what comes
// next, and some large pieces
static void server_test_pause_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_large_started);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	u8 result = http_response_stream_begin (http_receive, response);
	http_response_return (response);

	server_test_narrow (http_receive);

	if (!result) result = http_response_stream_write (http_receive, server_test_large, SERVER_TEST_PAUSE_FIRST);

	(void) pthread_mutex_lock (&server_gate_mutex);
	test_counter_add (&server_blocked);
	test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
	(void) pthread_mutex_unlock (&server_gate_mutex);

	for (unsigned int index = 0; !result && (index < SERVER_TEST_PARTS_LAST); index++) {
		result = http_response_stream_write (http_receive, server_test_large, SERVER_TEST_LARGE_SIZE);
	}

	if (!result) result = http_response_stream_end (http_receive);

	if (result) test_counter_add (&server_large_failed);

	test_counter_add (&server_large_ended);

}

// GET /block waits until the test opens the gate
static void server_test_block_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) pthread_mutex_lock (&server_gate_mutex);
	test_counter_add (&server_blocked);
	test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
	(void) pthread_mutex_unlock (&server_gate_mutex);

	if (http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released))) {
		test_counter_add (&server_block_failed);
	}

	else test_counter_add (&server_block_sent);

	test_counter_add (&server_block_ended);

}

// GET /stream, a body without a length in pieces
static void server_test_stream_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		for (unsigned int index = 0; index < SERVER_TEST_N_PIECES; index++) {
			(void) http_response_stream_write (http_receive, server_test_pieces[index], strlen (server_test_pieces[index]));
		}

		(void) http_response_stream_end (http_receive);
	}

	http_response_return (response);

}

// GET /queue counts the handlers of the pool that run at once, and waits at the gate
static void server_test_queue_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) pthread_mutex_lock (&server_gate_mutex);

	// the peak is only written with the mutex of the gate
	const unsigned int running = __atomic_add_fetch (&server_queue_running, 1, __ATOMIC_SEQ_CST);
	if (running > __atomic_load_n (&server_queue_peak, __ATOMIC_SEQ_CST)) {
		__atomic_store_n (&server_queue_peak, running, __ATOMIC_SEQ_CST);
	}

	test_counter_add (&server_queue_started);

	test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
	(void) pthread_mutex_unlock (&server_gate_mutex);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released));

	// the handler leaves the count only after its response, when the next one can take its place
	(void) __atomic_sub_fetch (&server_queue_running, 1, __ATOMIC_SEQ_CST);

}

// streams the pieces and ends them with the trailers
static void server_test_trailers_send (const HttpReceive *http_receive, const HttpResponse *trailers) {

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		for (unsigned int index = 0; index < SERVER_TEST_N_PIECES; index++) {
			(void) http_response_stream_write (http_receive, server_test_pieces[index], strlen (server_test_pieces[index]));
		}

		if (http_response_stream_end_with_trailers (http_receive, trailers)) test_counter_add (&server_trailers_failed);
	}

	http_response_return (response);

}

// GET /trailers, a body in pieces that ends with two trailers
static void server_test_trailers_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *trailers = http_response_get ();
	test_check_unsigned_eq (http_response_header_add_with_name (trailers, server_test_checksum_name, server_test_checksum_value), 0, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (trailers, server_test_pieces_name, server_test_pieces_value), 0, NULL);

	server_test_trailers_send (http_receive, trailers);

	http_response_return (trailers);

}

// more bytes than the ones that the headers of a response have by default
static void server_test_wide_add (HttpResponse *response) {

	char value[SERVER_TEST_WIDE_VALUE + 1];
	(void) memset (value, 'w', SERVER_TEST_WIDE_VALUE);
	value[SERVER_TEST_WIDE_VALUE] = '\0';

	char name[SERVER_TEST_WIDE_NAME_SIZE];
	for (unsigned int index = 0; index < SERVER_TEST_WIDE_FIELDS; index++) {
		(void) snprintf (name, SERVER_TEST_WIDE_NAME_SIZE, SERVER_TEST_WIDE_NAME "%u", index);
		test_check_unsigned_eq (http_response_header_add_with_name (response, name, value), 0, NULL);
	}

}

// GET /aborted, a handler that can not produce the rest of its body
static void server_test_aborted_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	test_check_ptr (response);
	http_response_set_status (response, HTTP_STATUS_OK);

	test_check_unsigned_eq (http_response_stream_abort (http_receive), 1, NULL);
	test_check_unsigned_eq (http_response_stream_begin (http_receive, response), 0, NULL);
	(void) http_response_stream_write (http_receive, server_test_streamed, strlen (server_test_streamed));
	test_check_unsigned_eq (http_response_stream_abort (http_receive), 0, NULL);
	test_check_unsigned_eq (http_response_stream_abort (http_receive), 0, NULL);
	test_check_unsigned_eq (http_response_stream_end (http_receive), 1, NULL);

	http_response_return (response);

}

// GET /wide, a response with wide headers
static void server_test_wide_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, server_test_json, strlen (server_test_json));
	test_check_ptr (response);

	server_test_wide_add (response);
	http_response_add_json_headers (response, strlen (server_test_json));

	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

// GET /compiled, a json response that is compiled before it is sent
static void server_test_compiled_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_json_key_value (HTTP_STATUS_OK, "oki", "doki");
	test_check_ptr (response);

	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

// GET /trailers-wide, pieces that end with wide trailers
static void server_test_wide_trailers_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *trailers = http_response_get ();
	test_check_ptr (trailers);

	server_test_wide_add (trailers);
	server_test_trailers_send (http_receive, trailers);

	http_response_return (trailers);

}

// GET /trailers-null ends its pieces without trailers
static void server_test_null_trailers_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_trailers_send (http_receive, NULL);

}

// GET /trailers-empty ends its pieces with a response that has no headers
static void server_test_empty_trailers_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *trailers = http_response_get ();

	server_test_trailers_send (http_receive, trailers);

	http_response_return (trailers);

}

static void server_test_pause (void) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	(void) nanosleep (&interval, NULL);

}

// GET /gone waits, a bounded time, until its client is gone
static void server_test_gone_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_gone_started);

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	bool gone = http_receive_is_client_gone (http_receive);
	while (!gone && (test_wait_now () < deadline)) {
		server_test_pause ();
		gone = http_receive_is_client_gone (http_receive);
	}

	if (gone) test_counter_add (&server_gone_seen);

}

// GET /left aborts its response once its client reset the stream
static void server_test_left_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	HttpResponse *response = http_response_get ();
	test_check_ptr (response);
	http_response_set_status (response, HTTP_STATUS_OK);

	test_check_unsigned_eq (http_response_stream_begin (http_receive, response), 0, NULL);

	server_test_gone_handler (http_receive, request);

	test_check_unsigned_eq (http_response_stream_abort (http_receive), 0, NULL);

	http_response_return (response);

}

// GET /watch looks at its client, that stays, until the gate opens
static void server_test_watch_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_counter_add (&server_gone_started);

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	bool gone = false;
	while (!server_gate_is_open () && (test_wait_now () < deadline)) {
		if (http_receive_is_client_gone (http_receive)) gone = true;
		server_test_pause ();
	}

	if (gone) test_counter_add (&server_watch_gone);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released));

}

#pragma region tunnels

// the WebSockets over the streams of HTTP/2 (RFC 8441): their openings, their closes and the code of the last one
static unsigned int server_tunnel_opens = 0;
static unsigned int server_tunnel_messages = 0;
static unsigned int server_tunnel_closes = 0;
static unsigned int server_tunnel_errors = 0;
static unsigned int server_tunnel_close_code = 0;

static void server_tunnel_counters_reset (void) {

	__atomic_store_n (&server_tunnel_opens, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_tunnel_messages, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_tunnel_closes, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_tunnel_close_code, 0, __ATOMIC_SEQ_CST);

}

static void server_tunnel_on_open (HttpWebSocket *web_socket) {

	(void) web_socket;

	test_counter_add (&server_tunnel_opens);

}

static void server_tunnel_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) http_web_socket_send (web_socket, type, data, size);

}

static void server_tunnel_on_close (
	HttpWebSocket *web_socket, const u16 code, const char *reason, const size_t length
) {

	(void) web_socket;
	(void) reason;
	(void) length;

	__atomic_store_n (&server_tunnel_close_code, (unsigned int) code, __ATOMIC_SEQ_CST);
	test_counter_add (&server_tunnel_closes);

}

static const HttpWebSocketHandlers server_tunnel_handlers = {
	NULL, server_tunnel_on_open, server_tunnel_on_message, NULL,
	NULL, NULL, server_tunnel_on_close, NULL, NULL
};

// a WebSocket that only counts what it receives, each message takes a moment
static void server_tunnel_count_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

	(void) usleep (SERVER_TUNNEL_MESSAGE_WAIT);
	test_counter_add (&server_tunnel_messages);

}

static void server_tunnel_count_on_error (HttpWebSocket *web_socket, const HttpWebSocketError error) {

	(void) web_socket;
	(void) error;

	test_counter_add (&server_tunnel_errors);

}

static const HttpWebSocketHandlers server_tunnel_count_handlers = {
	NULL, server_tunnel_on_open, server_tunnel_count_on_message, NULL,
	NULL, NULL, server_tunnel_on_close, server_tunnel_count_on_error, NULL
};

// a WebSocket that answers some times and closes: its last messages are still in its queue when it does
static void server_tunnel_bye_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	for (unsigned int index = 0; index < SERVER_TUNNEL_BYE_MESSAGES; index++) {
		(void) http_web_socket_send (web_socket, type, data, size);
	}

	(void) http_web_socket_close (web_socket, SERVER_TUNNEL_NORMAL, NULL);

}

static const HttpWebSocketHandlers server_tunnel_bye_handlers = {
	NULL, server_tunnel_on_open, server_tunnel_bye_on_message, NULL,
	NULL, NULL, server_tunnel_on_close, NULL, NULL
};

// a WebSocket that starts over its stream only when the gate opens: the data of its stream that arrives before
// waits for it
static void server_tunnel_late_on_open (HttpWebSocket *web_socket) {

	server_tunnel_on_open (web_socket);

	(void) pthread_mutex_lock (&server_gate_mutex);
	test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
	(void) pthread_mutex_unlock (&server_gate_mutex);

}

static const HttpWebSocketHandlers server_tunnel_late_handlers = {
	NULL, server_tunnel_late_on_open, server_tunnel_on_message, NULL,
	NULL, NULL, server_tunnel_on_close, NULL, NULL
};

// a WebSocket that another thread uses until it ends: the thread keeps it, and its stream can end at any time
static void *server_tunnel_sender (void *web_socket_ptr) {

	HttpWebSocket *web_socket = (HttpWebSocket *) web_socket_ptr;

	test_wait_until_with (http_web_socket_send (web_socket, HTTP_WEB_SOCKET_OPCODE_TEXT, "sent", 4), (void) sched_yield ());

	http_web_socket_release (web_socket);
	test_counter_add (&server_tunnel_messages);

	return NULL;

}

static void server_tunnel_sent_on_open (HttpWebSocket *web_socket) {

	server_tunnel_on_open (web_socket);

	pthread_t thread;
	if (!pthread_create (&thread, NULL, server_tunnel_sender, http_web_socket_retain (web_socket))) {
		(void) pthread_detach (thread);
	}

}

static const HttpWebSocketHandlers server_tunnel_sent_handlers = {
	NULL, server_tunnel_sent_on_open, server_tunnel_on_message, NULL,
	NULL, NULL, server_tunnel_on_close, NULL, NULL
};

static void server_tunnel_routes (HttpCerver *http_cerver) {

	HttpGroup *ws = http_cerver_group_create (http_cerver, "ws");
	test_check_ptr (ws);

	http_group_set_web_socket_handlers (ws, &server_tunnel_handlers);
	test_check_ptr (http_group_web_socket_add (ws, "echo", NULL));
	test_check_ptr (http_group_web_socket_add (ws, "late", &server_tunnel_late_handlers));
	test_check_ptr (http_group_web_socket_add (ws, "count", &server_tunnel_count_handlers));
	test_check_ptr (http_group_web_socket_add (ws, "bye", &server_tunnel_bye_handlers));
	test_check_ptr (http_group_web_socket_add (ws, "sent", &server_tunnel_sent_handlers));

	HttpEndpoint *ping = http_group_web_socket_add (ws, "ping", NULL);
	test_check_ptr (ping);
	http_web_socket_settings_set_ping_milliseconds (
		http_endpoint_get_web_socket_settings (ping),
		test_milliseconds (SERVER_TUNNEL_PING_INTERVAL), test_milliseconds (SERVER_TUNNEL_PONG_TIMEOUT)
	);

}

#pragma endregion

#pragma region order handlers

// the requests of the queue that started, and the place of the last one of them
static unsigned int server_order_started = 0;
static unsigned int server_order_last = 0;

static void server_order_reset (void) {

	__atomic_store_n (&server_order_started, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_order_last, 0, __ATOMIC_SEQ_CST);

}

// GET /order/next
static void server_order_next_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) __atomic_add_fetch (&server_order_started, 1, __ATOMIC_SEQ_CST);
	server_test_json_handler (http_receive, request);

}

// GET /order/last keeps its place
static void server_order_last_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const unsigned int started = __atomic_add_fetch (&server_order_started, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_order_last, started, __ATOMIC_SEQ_CST);
	server_test_json_handler (http_receive, request);

}

// GET /order/late, a large response that says that it is the least urgent one
static void server_order_late_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_create (
		HTTP_STATUS_OK, server_test_large, SERVER_TEST_LARGE_SIZE
	);

	if (response) {
		(void) http_response_set_priority (response, HTTP2_PRIORITY_URGENCIES - 1, false);
		(void) http_response_compile (response);
		(void) http_response_send (response, http_receive);
		http_response_delete (response);
	}

}

// a large response whose priority header has only one member
static void server_order_member_send (const HttpReceive *http_receive, const char *member) {

	HttpResponse *response = http_response_create (
		HTTP_STATUS_OK, server_test_large, SERVER_TEST_LARGE_SIZE
	);

	if (response) {
		(void) http_response_header_set_with_name (response, "priority", member);
		(void) http_response_compile (response);
		(void) http_response_send (response, http_receive);
		http_response_delete (response);
	}

}

// GET /order/turns
static void server_order_turns_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_order_member_send (http_receive, "i");

}

// GET /order/least
static void server_order_least_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_order_member_send (http_receive, "u=7");

}

static void server_order_routes (HttpCerver *http_cerver) {

	HttpGroup *order = http_cerver_group_create (http_cerver, "order");
	test_check_ptr (order);

	test_check_ptr (http_group_get (order, "next", server_order_next_handler));
	test_check_ptr (http_group_get (order, "last", server_order_last_handler));

	HttpEndpoint *urgent = http_group_get (order, "urgent", server_test_large_handler);
	test_check_ptr (urgent);
	http_endpoint_set_priority (urgent, 0, false);

	HttpEndpoint *shared = http_group_get (order, "shared", server_test_large_handler);
	test_check_ptr (shared);
	http_endpoint_set_priority (shared, HTTP2_PRIORITY_DEFAULT_URGENCY, true);

	test_check_ptr (http_group_get (order, "turns", server_order_turns_handler));
	test_check_ptr (http_group_get (order, "least", server_order_least_handler));

	HttpEndpoint *late = http_group_get (order, "late", server_order_late_handler);
	test_check_ptr (late);
	http_endpoint_set_priority (late, 0, false);

}

#pragma endregion

// the endpoints whose handler reads the body of its requests by pieces, one of them with a small limit
static void server_pieces_routes (HttpCerver *http_cerver) {

	HttpGroup *pieces = http_cerver_group_create (http_cerver, "pieces");
	test_check_ptr (pieces);

	http_group_set_body_streaming (pieces, true);

	test_check_ptr (http_group_post (pieces, "sum", server_test_pieces_handler));
	test_check_ptr (http_group_post (pieces, "first", server_test_pieces_first_handler));
	test_check_ptr (http_group_post (pieces, "gated", server_test_pieces_gated_handler));
	test_check_ptr (http_group_post (pieces, "held", server_test_pieces_held_handler));
	test_check_ptr (http_group_post (pieces, "nothing", server_test_pieces_nothing_handler));
	test_check_ptr (http_group_post (pieces, "drained", server_test_pieces_drained_handler));

	HttpEndpoint *unread = http_group_get (pieces, "unread", server_test_pieces_unread_handler);
	test_check_ptr (unread);
	http_endpoint_set_etag (unread, true);

	HttpEndpoint *small = http_group_post (pieces, "small", server_test_pieces_handler);
	test_check_ptr (small);

	http_endpoint_set_max_body_size (small, SERVER_TEST_PIECES_LIMIT);

	// an endpoint that keeps the body of its requests, with a small limit
	HttpGroup *limited = http_cerver_group_create (http_cerver, "limited");
	test_check_ptr (limited);

	HttpEndpoint *echo = http_group_post (limited, "echo", server_test_echo_handler);
	test_check_ptr (echo);

	http_endpoint_set_max_body_size (echo, SERVER_TEST_MAX_REQUEST);

}

static void server_test_routes (HttpCerver *http_cerver) {

	server_tunnel_routes (http_cerver);
	server_pieces_routes (http_cerver);

	server_order_routes (http_cerver);

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "json", server_test_json_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "echo", server_test_echo_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "upload", server_test_json_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "upload-queue", server_test_queue_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "described", server_test_described_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "file", server_test_file_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "nothing", server_test_file_nothing_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "video", server_test_file_video_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "held", server_held_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "piece", server_held_file_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "small", server_held_small_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "status", server_test_status_handler));

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "endless", server_test_endless_handler));

	HttpGroup *empty = http_cerver_group_create (http_cerver, "empty");
	test_check_ptr (empty);
	test_check_ptr (http_group_get (empty, ":kind/:status", server_test_empty_handler));

	HttpGroup *heads = http_cerver_group_create (http_cerver, "heads");
	test_check_ptr (heads);
	test_check_ptr (http_group_get (heads, "own", server_test_heads_own_handler));
	test_check_ptr (http_group_get (heads, "raw", server_test_heads_raw_handler));

	HttpEndpoint *zip = http_group_get (heads, "zip", server_test_heads_zip_handler);
	test_check_ptr (zip);
	http_endpoint_set_compression (zip, true);

	HttpEndpoint *tagged = http_group_get (heads, "tagged", server_test_heads_tagged_handler);
	test_check_ptr (tagged);
	http_endpoint_set_compression (tagged, true);

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "large", server_test_large_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "counted", server_test_counted_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "encoded", server_test_encoded_handler));

	(void) memset (server_test_whole, 'a', SERVER_TEST_WHOLE_SIZE);
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "whole", server_test_whole_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "huge", server_test_huge_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "tail", server_test_tail_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "four", server_test_four_handler));
	http_cerver_route_register (
		http_cerver, http_route_create (REQUEST_METHOD_GET, "together", server_test_together_handler)
	);
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "parts", server_test_parts_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "block", server_test_block_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "pause", server_test_pause_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "narrow", server_test_narrow_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "stream", server_test_stream_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "queue", server_test_queue_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "trailers", server_test_trailers_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "wide", server_test_wide_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "aborted", server_test_aborted_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "compiled", server_test_compiled_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "trailers-wide", server_test_wide_trailers_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "trailers-null", server_test_null_trailers_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "trailers-empty", server_test_empty_trailers_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "gone", server_test_gone_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "left", server_test_left_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "watch", server_test_watch_handler));

	// the paths without a route are answered with 404 instead of the catch all
	http_cerver_set_not_found_handler (http_cerver);

}

#pragma endregion

#pragma region server

static void *server_test_thread (void *server_ptr) {

	ServerTest *server = (ServerTest *) server_ptr;

	(void) cerver_start (server->cerver);

	return NULL;

}

// a web cerver with HTTP/2, not started
static Cerver *server_test_cerver (const u16 port, const CerverHandlerType handler_type, const bool http2) {

	Cerver *cerver = cerver_create_web ("http2-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, handler_type);
	cerver_set_reusable_address_flags (cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (cerver, SERVER_TEST_THREADS);
	if (server_test_io_threads) cerver_set_io_threads (cerver, server_test_io_threads);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	if (http2) test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);

	server_test_routes (http_cerver);

	return cerver;

}

// a server that has not started, to set the values that its threads read without a lock
static ServerTest *server_test_create (const Http2Settings *settings, TlsSettings *tls) {

	ServerTest *server = (ServerTest *) calloc (1, sizeof (ServerTest));
	test_check_ptr (server);

	server->fds = raw_open_fds ();
	server->port = server_test_port++;

	server->cerver = server_test_cerver (server->port, server_test_handler_type, true);
	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;

	if (settings) test_check_unsigned_eq (http_cerver_set_http2_settings (server->http_cerver, settings), 0, NULL);
	if (tls) test_check_unsigned_eq (cerver_set_tls (server->cerver, tls), 0, NULL);

	return server;

}

// the relief of the pools is off by default: a test that asks for no cuts would pass without it
static void server_test_relieve (ServerTest *server) {

	http_cerver_set_send_pressure_relief (server->http_cerver, true);
	test_check_true (http_cerver_get_send_pressure_relief (server->http_cerver));

}

static void server_test_run (ServerTest *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, server_test_thread, server), 0, NULL);

	// the first connection waits until it listens, it ends without sending anything
	(void) close (raw_connect (server->port));

}

static ServerTest *server_test_start_tls (const Http2Settings *settings, TlsSettings *tls) {

	ServerTest *server = server_test_create (settings, tls);
	server_test_run (server);

	return server;

}

static ServerTest *server_test_start (const Http2Settings *settings) {

	return server_test_start_tls (settings, NULL);

}

static void server_test_end (ServerTest *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

// every connection and its thread ended with the cerver
static void server_test_check_fds (ServerTest *server) {

	if (raw_open_fds () != server->fds) raw_print_fds ();
	test_check_unsigned_eq (raw_open_fds (), server->fds, NULL);

	free (server);

}

static void server_test_stop (ServerTest *server) {

	server_test_end (server);
	server_test_check_fds (server);

}

static void *server_test_stopper (void *server_ptr) {

	server_test_end ((ServerTest *) server_ptr);

	return NULL;

}

static Http2Stats server_test_stats (const ServerTest *server) {

	Http2Stats stats;
	http_cerver_get_http2_stats (server->http_cerver, &stats);

	return stats;

}

// waits until the connections of HTTP/2 that are open are the expected ones
static u64 server_test_wait_active (const ServerTest *server, const u64 expected) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	u64 active = server_test_stats (server).n_active_connections;
	while ((active != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		active = server_test_stats (server).n_active_connections;
	}

	return active;

}

static void server_test_settings (Http2Settings *settings) {

	http2_settings_init (settings);

}

// a server that sends only its last GOAWAY
static ServerTest *server_test_start_single (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.goaway_timeout = 0;

	return server_test_start (&settings);

}

#pragma endregion

#pragma region checks

static void server_test_fill (u8 *buffer, const size_t size) {

	for (size_t index = 0; index < size; index++) buffer[index] = (u8) ('a' + (index % SERVER_TEST_ALPHABET));

}

static u8 *server_test_body (const size_t size) {

	u8 *body = (u8 *) malloc (size);
	test_check_ptr (body);

	server_test_fill (body, size);

	return body;

}

static void server_test_check_body (const Http2TestResponse *response, const void *expected, const size_t size) {

	test_check_unsigned_eq (response->body_size, size, NULL);
	test_check (!size || !memcmp (response->body, expected, size), "the body is not the one that was expected");

}

// the names of a response are in lower case, and it has none of the fields of a connection
static void server_test_check_fields (const Http2TestResponse *response) {

	for (unsigned int index = 0; index < response->n_fields; index++) {
		const char *name = response->names[index];

		for (const char *byte = name; *byte; byte++) test_check (!((*byte >= 'A') && (*byte <= 'Z')), name);

		for (unsigned int field = 0; field < SERVER_TEST_N_CONNECTION_FIELDS; field++) {
			test_check (strcmp (name, server_test_connection_fields[field]), name);
		}
	}

	test_check_str_eq (response->names[0], ":status", "the status is not the first field");

}

// a response of HEADERS (without the end of the stream) and DATA, the last one ends the stream
static void server_test_check_frames (const Http2TestResponse *response) {

	test_check (response->n_recorded >= 2, "the response is not HEADERS and DATA");
	test_check_unsigned_eq (response->types[0], HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (response->flags[0], HTTP2_FRAME_FLAG_END_HEADERS, NULL);

	for (unsigned int index = 1; index < response->n_recorded; index++) {
		test_check_unsigned_eq (response->types[index], HTTP2_FRAME_TYPE_DATA, NULL);

		const bool last = (index == (response->n_recorded - 1));
		test_check_unsigned_eq (response->flags[index], last ? HTTP2_FRAME_FLAG_END_STREAM : 0, NULL);
	}

	test_check_false (response->reset);

}

// a response that the connection sent by itself: one HEADERS that ends the stream
static void server_test_check_head_only (const Http2TestResponse *response, const unsigned int status) {

	test_check_unsigned_eq (response->status, status, NULL);
	test_check_unsigned_eq (response->n_recorded, 1, NULL);
	test_check_unsigned_eq (response->types[0], HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (response->flags[0], HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM, NULL);
	test_check_unsigned_eq (response->n_data_frames, 0, NULL);

}

static void server_test_check_json (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, "/json", &response);

	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_frames (&response);
	server_test_check_body (&response, server_test_json, strlen (server_test_json));

	http2_client_response_end (&response);

}

// a request whose stream the server resets
static void server_test_check_reset (
	Http2TestClient *client, const u32 stream_id, const Http2TestField *fields, const unsigned int count, const u32 error
) {

	http2_client_send_headers (client, stream_id, fields, count, true);
	http2_client_expect_reset (client, stream_id, error);

}

// a request that the connection answers by itself, and the reset of its stream with NO_ERROR
static void server_test_check_status (Http2TestClient *client, const u32 stream_id, const unsigned int status) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	server_test_check_head_only (&response, status);
	http2_client_response_end (&response);

	http2_client_expect_reset (client, stream_id, HTTP2_ERROR_NO_ERROR);

}

// sends a GET until a stream is not refused: the place of a stream is given back after its handler ends
static void server_test_get_eventually (Http2TestClient *client, u32 *stream_id, const char *path, Http2TestResponse *response) {

	const struct timespec interval = { 0, SERVER_TEST_RETRY_NANOSECONDS };

	bool accepted = false;
	for (unsigned int retry = 0; !accepted && (retry < SERVER_TEST_RETRIES); retry++) {
		http2_client_get (client, *stream_id, path, response);
		*stream_id += 2;

		accepted = !response->reset;
		if (!accepted) {
			test_check_unsigned_eq (response->reset_error, HTTP2_ERROR_REFUSED_STREAM, NULL);
			http2_client_response_end (response);
			(void) nanosleep (&interval, NULL);
		}
	}

	test_check (accepted, "the stream was never accepted");

}

static void server_test_send_goaway (Http2TestClient *client, const u32 error) {

	u8 payload[HTTP2_FRAME_GOAWAY_MIN_SIZE];
	http2_frame_word_write (payload, 0);
	http2_frame_word_write (payload + HTTP2_FRAME_WORD_SIZE, error);

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, payload, HTTP2_FRAME_GOAWAY_MIN_SIZE);

}

#pragma endregion

#pragma region tests

// the HttpCerver is in one of the blocks that were poisoned
static bool server_test_in_poison (const HttpCerver *http_cerver, const uintptr_t *blocks) {

	const uintptr_t address = (uintptr_t) http_cerver;

	bool found = false;
	for (unsigned int index = 0; !found && (index < SERVER_TEST_POISON_BLOCKS); index++) {
		found = (address >= blocks[index]) && (address < (blocks[index] + sizeof (HttpCerver)));
	}

	return found;

}

// a new web cerver does not serve HTTP/2 until it is asked for it, whatever its memory had before
static void test_server_uninitialized (void) {

	// more poisoned blocks than the allocations of its size that come before the one of the HttpCerver, freed in
	// the order that glibc gives them back last in, first out
	void *poison[SERVER_TEST_POISON_BLOCKS];
	uintptr_t blocks[SERVER_TEST_POISON_BLOCKS];
	for (unsigned int index = 0; index < SERVER_TEST_POISON_BLOCKS; index++) {
		poison[index] = malloc (sizeof (HttpCerver));
		test_check_ptr (poison[index]);
		(void) memset (poison[index], SERVER_TEST_POISON, sizeof (HttpCerver));
		blocks[index] = (uintptr_t) poison[index];
	}

	for (unsigned int index = SERVER_TEST_POISON_BLOCKS; index > 0; index--) free (poison[index - 1]);

	Cerver *cerver = cerver_create_web ("http2-poison", server_test_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	// a sanitizer and valgrind (the runs with a time scale) keep the freed blocks away: only glibc reuses them
	if (test_time_scale () == 1) {
		test_check (server_test_in_poison (http_cerver, blocks), "the HttpCerver did not take a poisoned block");
	}

	test_check_null_ptr (http_cerver->http2);
	test_check_false (http_cerver_get_http2 (http_cerver));

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// if the fd is the end of the cerver in a connection of that port
static bool server_test_is_accepted (const int fd, const u16 port) {

	struct sockaddr_storage local;
	struct sockaddr_storage peer;
	socklen_t local_size = sizeof (struct sockaddr_storage);
	socklen_t peer_size = sizeof (struct sockaddr_storage);

	const bool connected = !getsockname (fd, (struct sockaddr *) &local, &local_size)
		&& !getpeername (fd, (struct sockaddr *) &peer, &peer_size);

	return connected && (local.ss_family == AF_INET) && (ntohs (((const struct sockaddr_in *) &local)->sin_port) == port);

}

// the only connection that a cerver has does not hold its small writes
static void server_test_check_no_delay (const u16 port) {

	unsigned int n_accepted = 0;
	for (int fd = 0; fd < SERVER_TEST_MAX_FD; fd++) {
		if (server_test_is_accepted (fd, port)) {
			int enabled = 0;
			socklen_t size = sizeof (int);
			test_check_int_eq (getsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &enabled, &size), 0, NULL);
			test_check (enabled, "a small response waits for the acknowledgement of its client");
			n_accepted += 1;
		}
	}

	test_check_unsigned_eq (n_accepted, 1, NULL);

}

static void test_server_no_delay (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_check_json (&client, 1);

	server_test_check_no_delay (server->port);

	http2_client_close (&client);
	server_test_stop (server);

}

// the preface and the settings, the stats of the connection, and its end with a GOAWAY of its client
static void test_server_start (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u16 ids[] = {
		HTTP2_SETTING_HEADER_TABLE_SIZE, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, HTTP2_SETTING_INITIAL_WINDOW_SIZE,
		HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_SETTING_MAX_HEADER_LIST_SIZE, HTTP2_SETTING_NO_RFC7540_PRIORITIES,
		HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL
	};

	static const u32 values[] = {
		HTTP2_HPACK_DEFAULT_TABLE_SIZE, HTTP2_DEFAULT_MAX_CONCURRENT_STREAMS, HTTP2_WINDOW_DEFAULT_SIZE,
		HTTP2_FRAME_DEFAULT_MAX_SIZE, HTTP2_DEFAULT_MAX_HEADER_LIST_SIZE, 1, 1
	};

	const unsigned int n_ids = sizeof (ids) / sizeof (ids[0]);

	test_check_unsigned_eq (client.n_settings, n_ids, NULL);
	for (unsigned int index = 0; index < client.n_settings; index++) {
		test_check_unsigned_eq (client.setting_ids[index], ids[index], NULL);
		test_check_unsigned_eq (client.setting_values[index], values[index], NULL);
	}

	test_check_unsigned_eq (server_test_wait_active (server, 1), 1, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_connections, 1, NULL);

	// the connection answers with its own GOAWAY, and ends
	server_test_send_goaway (&client, HTTP2_ERROR_NO_ERROR);
	http2_client_expect_goaway (&client, HTTP2_ERROR_NO_ERROR);
	test_check_unsigned_eq (client.goaway_last_stream, 0, NULL);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_connection_errors, 0, NULL);

	http2_client_close (&client);

	server_test_stop (server);

}

// GET and HEAD, a 404, a body without a length, and HTTP/1.1 on the same port
static void test_server_requests (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/json", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_frames (&response);
	server_test_check_fields (&response);
	server_test_check_body (&response, server_test_json, strlen (server_test_json));

	const char *length = http2_client_response_field (&response, "content-length");
	if (length) test_check_unsigned_eq (strtoul (length, NULL, 10), strlen (server_test_json), NULL);
	http2_client_response_end (&response);

	// the head of the response of a GET, without its body
	http2_client_response_init (&response, 3);
	http2_client_request (&client, 3, "HEAD", "/json", NULL, 0, true);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	server_test_check_head_only (&response, 200);
	server_test_check_fields (&response);
	http2_client_response_end (&response);

	http2_client_get (&client, 5, "/missing", &response);
	test_check_unsigned_eq (response.status, 404, NULL);
	server_test_check_fields (&response);
	test_check_false (response.reset);
	http2_client_response_end (&response);

	// the pieces of a stream are the data of the response, without its chunks
	http2_client_get (&client, 7, "/stream", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_frames (&response);
	server_test_check_fields (&response);
	server_test_check_body (&response, server_test_streamed, strlen (server_test_streamed));
	http2_client_response_end (&response);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");

	// a connection without the preface speaks HTTP/1.1
	const int fd = raw_connect (server->port);
	char reply[RAW_RESPONSE_SIZE];
	test_check_int_eq (raw_request (fd, server_test_http1_request, strlen (server_test_http1_request), reply), 200, NULL);
	(void) close (fd);

	http2_client_close (&client);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_streams, 4, NULL);

	server_test_stop (server);

}

// sends a POST with its body and checks its echo
static void server_test_echo (
	Http2TestClient *client, const u32 stream_id, const u8 *body, const size_t size, const bool with_length
) {

	char length[RAW_RESPONSE_SIZE];
	(void) snprintf (length, sizeof (length), "%zu", size);
	const Http2TestField field = { "content-length", length };

	http2_client_request (client, stream_id, "POST", "/echo", &field, with_length ? 1 : 0, false);
	http2_client_send_data (client, stream_id, body, size, true);

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the echo did not arrive");

	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_frames (&response);
	server_test_check_body (&response, body, size);

	http2_client_response_end (&response);

}

// a body in many DATA frames, with its length and without it, and a body that does not match its length
static void test_server_bodies (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	u8 *body = server_test_body (SERVER_TEST_ECHO_SIZE);

	server_test_echo (&client, 1, body, SERVER_TEST_ECHO_SIZE, true);
	server_test_echo (&client, 3, body, SERVER_TEST_ECHO_SIZE, false);

	// fewer bytes than its length when the stream ends, and more than its length
	const Http2TestField longer = { "content-length", server_test_long_length };
	http2_client_request (&client, 5, "POST", "/echo", &longer, 1, false);
	http2_client_send_data (&client, 5, server_test_short_body, SERVER_TEST_SHORT_BODY, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_PROTOCOL_ERROR);

	const Http2TestField shorter = { "content-length", server_test_small_length };
	http2_client_request (&client, 7, "POST", "/echo", &shorter, 1, false);
	http2_client_send_data (&client, 7, server_test_short_body, SERVER_TEST_SHORT_BODY, true);
	http2_client_expect_reset (&client, 7, HTTP2_ERROR_PROTOCOL_ERROR);

	server_test_check_json (&client, 9);

	free (body);
	http2_client_close (&client);

	server_test_stop (server);

}

// streams that are open at the same time, and the dynamic tables of both sides
static void test_server_interleaved (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const char *echoed = { "interleaved" };
	char length[RAW_RESPONSE_SIZE];
	(void) snprintf (length, sizeof (length), "%zu", strlen (echoed));
	const Http2TestField field = { "content-length", length };

	// the body of the first stream arrives after the requests of the others
	http2_client_request (&client, 1, "POST", "/echo", &field, 1, false);
	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);
	http2_client_request (&client, 5, "GET", "/stream", NULL, 0, true);
	http2_client_send_data (&client, 1, echoed, strlen (echoed), true);

	Http2TestResponse responses[3];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);
	http2_client_response_init (&responses[2], 5);
	test_check (http2_client_collect (&client, responses, 3, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive");

	server_test_check_body (&responses[0], echoed, strlen (echoed));
	server_test_check_body (&responses[1], server_test_json, strlen (server_test_json));
	server_test_check_body (&responses[2], server_test_streamed, strlen (server_test_streamed));
	// the threads of the pool answer in any order: the largest head is the one that found the table empty
	size_t first_json_block = 0;
	for (unsigned int index = 0; index < 3; index++) {
		if (responses[index].block_size > first_json_block) first_json_block = responses[index].block_size;

		test_check_unsigned_eq (responses[index].status, 200, NULL);
		server_test_check_frames (&responses[index]);
		http2_client_response_end (&responses[index]);
	}

	// the same request twice: its second block takes the fields from the dynamic table of the server
	static const Http2TestField extra = { "x-table", "a value that the dynamic table keeps" };

	size_t first_size = 0;
	http2_client_request (&client, 7, "GET", "/json", &extra, 1, true);
	(void) http2_hpack_encoder_block (client.encoder, &first_size);

	Http2TestResponse first;
	http2_client_response_init (&first, 7);
	test_check (http2_client_collect (&client, &first, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the first response did not arrive");

	size_t second_size = 0;
	http2_client_request (&client, 9, "GET", "/json", &extra, 1, true);
	(void) http2_hpack_encoder_block (client.encoder, &second_size);

	Http2TestResponse second;
	http2_client_response_init (&second, 9);
	test_check (http2_client_collect (&client, &second, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the second response did not arrive");

	test_check (second_size < first_size, "the second block of the client did not use the table");
	test_check_unsigned_eq (first.status, 200, NULL);
	test_check_unsigned_eq (second.status, 200, NULL);
	server_test_check_body (&second, server_test_json, strlen (server_test_json));

	// the responses of the server: its second head has the fields in its table
	// the responses of the server: the head of its first JSON response had the fields that the next ones take from
	// its table
	test_check (http2_hpack_decoder_table_entries (client.decoder) > 0, "the server never indexed a field");
	test_check (first.block_size < first_json_block, "the later blocks of the server did not use the table");
	test_check (second.block_size < first_json_block, "the later blocks of the server did not use the table");

	http2_client_response_end (&first);
	http2_client_response_end (&second);
	http2_client_close (&client);

	server_test_stop (server);

}

// the large response stops at the windows of the client until it opens them
static void server_test_held_response (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	http2_client_request (&client, 1, "GET", "/large", NULL, 0, true);

	// the response stops at the 65 535 bytes of the windows
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more than the window");
	test_check_unsigned_eq (response.body_size, HTTP2_WINDOW_DEFAULT_SIZE, NULL);
	test_check (response.max_data_frame <= HTTP2_FRAME_DEFAULT_MAX_SIZE, "a DATA frame is larger than the max frame size");

	// the window of the stream alone does not open the one of the connection
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_OPEN_WINDOW);
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more than the window of the connection");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_OPEN_WINDOW);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the rest of the response did not arrive");

	server_test_check_frames (&response);
	server_test_check_body (&response, server_test_large, SERVER_TEST_LARGE_SIZE);
	test_check (response.max_data_frame <= HTTP2_FRAME_DEFAULT_MAX_SIZE, "a DATA frame is larger than the max frame size");

	http2_client_response_end (&response);
	http2_client_close (&client);

}

// a window of 0 holds the data of the responses until a WINDOW_UPDATE or a new SETTINGS opens it
static void server_test_closed_window (const u16 port) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 closed[] = { 0 };
	static const u32 opened[] = { HTTP2_WINDOW_DEFAULT_SIZE };

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, ids, closed, 1);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);

	Http2TestResponse responses[2];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);

	// the heads arrive, the data waits
	test_check_false (http2_client_collect (&client, responses, 2, HTTP2_TEST_CLIENT_QUIET));
	for (unsigned int index = 0; index < 2; index++) {
		test_check_unsigned_eq (responses[index].status, 200, NULL);
		test_check_unsigned_eq (responses[index].n_data_frames, 0, NULL);
	}

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_SMALL_WINDOW);
	test_check (http2_client_collect (&client, &responses[1], 1, HTTP2_TEST_CLIENT_TIMEOUT), "the window update did not open the stream");
	test_check_false (responses[0].ended);

	http2_client_send_settings (&client, ids, opened, 1);
	test_check (http2_client_collect (&client, responses, 2, HTTP2_TEST_CLIENT_TIMEOUT), "the settings did not open the stream");

	for (unsigned int index = 0; index < 2; index++) {
		server_test_check_frames (&responses[index]);
		server_test_check_body (&responses[index], server_test_json, strlen (server_test_json));
		http2_client_response_end (&responses[index]);
	}

	// the ACK can leave after the data that the new window let go
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	test_check_unsigned_eq (client.n_settings_acks, 1, "the new settings were not acknowledged");

	http2_client_close (&client);

}

// a SETTINGS frame can have the same setting many times: the last value is the one of the streams
static void server_test_repeated_window (const u16 port) {

	static const u16 ids[] = {
		HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE
	};
	static const u32 closed[] = { 0, HTTP2_WINDOW_DEFAULT_SIZE, 0 };
	static const u32 opened[] = { HTTP2_WINDOW_DEFAULT_SIZE, 0, SERVER_TEST_SMALL_WINDOW };
	static const u32 overflows[] = { 0, HTTP2_WINDOW_DEFAULT_SIZE, 0 };

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, ids, closed, 3);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	http2_client_request (&client, 1, "GET", "/large", NULL, 0, true);

	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.body_size, 0, NULL);

	http2_client_send_settings (&client, ids, closed, 3);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.body_size, 0, NULL);

	http2_client_send_settings (&client, ids, opened, 3);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.body_size, SERVER_TEST_SMALL_WINDOW, NULL);
	http2_client_response_end (&response);

	// a value that does not fit in the window of a stream is an error, also when another one follows it
	// its stream waits for the body of the request, so no data takes from the window before the last settings
	http2_client_send_settings (&client, ids, closed, 1);
	http2_client_request (&client, 3, "POST", "/echo", NULL, 0, false);
	http2_client_send_word (
		&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE + 1
	);
	http2_client_send_settings (&client, ids, overflows, 3);
	bool ended = false;
	Http2TestFrame frame;
	while (!ended && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		ended = (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);
		if (ended) {
			test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_FLOW_CONTROL_ERROR, NULL);
		}

		http2_client_frame_delete (&frame);
	}
	test_check (ended, "a window that does not fit was taken");

	http2_client_close (&client);

}

// the DATA frames take the max frame size of the client
static void server_test_client_frame_size (const u16 port) {

	static const u16 ids[] = { HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_TEST_CLIENT_FRAME_SIZE, SERVER_TEST_CLIENT_WINDOW };

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, ids, values, 2);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_CLIENT_WINDOW);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/large", &response);

	server_test_check_frames (&response);
	server_test_check_body (&response, server_test_large, SERVER_TEST_LARGE_SIZE);
	test_check (response.max_data_frame <= SERVER_TEST_CLIENT_FRAME_SIZE, "a DATA frame is larger than the max frame size");
	test_check (response.max_data_frame > HTTP2_FRAME_DEFAULT_MAX_SIZE, "the max frame size of the client was not used");

	http2_client_response_end (&response);
	http2_client_close (&client);

}

// a client that takes larger frames gets them up to the size that keeps the turns of the other streams
static void server_test_client_large_frame_size (const u16 port) {

	static const u16 ids[] = { HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_TEST_LARGE_FRAME_SIZE, SERVER_TEST_CLIENT_WINDOW };

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, ids, values, 2);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_CLIENT_WINDOW);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/large", &response);

	server_test_check_frames (&response);
	server_test_check_body (&response, server_test_large, SERVER_TEST_LARGE_SIZE);
	test_check_unsigned_eq (response.max_data_frame, SERVER_TEST_DATA_FRAME_SIZE, NULL);

	http2_client_response_end (&response);
	http2_client_close (&client);

}

// a response that waits for the window of its client when the client resets it: its handler stops right away
// and nothing else of the stream arrives
static void server_test_reset_held (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	http2_client_request (&client, 1, "GET", "/large", NULL, 0, true);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.body_size, HTTP2_WINDOW_DEFAULT_SIZE, NULL);
	http2_client_response_end (&response);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	// the window of the connection is given back: the next response only needs it
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
	server_test_check_json (&client, 3);
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");

	http2_client_close (&client);

}

// a response by pieces: the first one leaves, and what is after it waits at the gate
static void server_test_gated_send (const HttpReceive *http_receive, const bool more) {

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		(void) http_response_stream_write (http_receive, server_test_released, strlen (server_test_released));

		(void) pthread_mutex_lock (&server_gate_mutex);
		test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
		(void) pthread_mutex_unlock (&server_gate_mutex);

		if (more) (void) http_response_stream_write (http_receive, server_test_released, strlen (server_test_released));

		(void) http_response_stream_end (http_receive);
	}

	http_response_return (response);

}

static void server_test_gated_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_gated_send (http_receive, false);

}

static void server_test_gated_more_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	server_test_gated_send (http_receive, true);

}

// opens a stream whose first piece arrived, and leaves its window under 0 with the settings of the client
static void server_test_window_negative_open (Http2TestClient *client, const u16 port, const char *path, Http2TestResponse *response) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 closed[] = { 0 };

	server_gate_reset ();

	http2_client_connect (client, port);
	http2_client_request (client, 1, "GET", path, NULL, 0, true);

	http2_client_response_init (response, 1);
	test_check_false (http2_client_collect (client, response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response->n_data_frames, 1, NULL);

	http2_client_send_settings (client, ids, closed, 1);

	// the server took the settings when it answers what comes after them
	Http2TestResponse after;
	http2_client_response_init (&after, 3);
	http2_client_request (client, 3, "HEAD", "/missing", NULL, 0, true);
	test_check (http2_client_collect (client, &after, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the settings were not taken");
	http2_client_response_end (&after);

	server_gate_release ();

}

// the settings of a client leave the window of a stream under 0 when it already sent a part of its response (RFC 9113
// section 6.9.2): the frame that only ends it does not need a window, and its data waits until the window is over 0
static void test_server_window_negative (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_route_register (server->http_cerver, http_route_create (REQUEST_METHOD_GET, "gated", server_test_gated_handler));
	http_cerver_route_register (server->http_cerver, http_route_create (REQUEST_METHOD_GET, "gated-more", server_test_gated_more_handler));
	server_test_run (server);

	const size_t length = strlen (server_test_released);

	Http2TestClient client;
	Http2TestResponse response;
	server_test_window_negative_open (&client, server->port, "/gated", &response);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not end");
	server_test_check_body (&response, server_test_released, length);
	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_window_negative_open (&client, server->port, "/gated-more", &response);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));

	// the window is 0 again, that is not enough
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, (u32) length);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.n_data_frames, 1, "the data did not wait for the window");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, (u32) length);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not end");
	test_check_unsigned_eq (response.body_size, 2 * length, NULL);
	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_response_flow (void) {

	ServerTest *server = server_test_start (NULL);

	server_test_held_response (server->port);
	server_test_reset_held (server->port);
	server_test_closed_window (server->port);
	server_test_repeated_window (server->port);
	server_test_client_frame_size (server->port);
	server_test_client_large_frame_size (server->port);

	server_test_stop (server);

}

// the windows of the requests: the server gives them back, and a client that sends beyond them is stopped
static void test_server_request_flow (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	u8 *body = server_test_body (SERVER_TEST_BIG_ECHO_SIZE);
	server_test_echo (&client, 1, body, SERVER_TEST_BIG_ECHO_SIZE, true);

	test_check (client.n_connection_updates > 0, "the server never gave back the window of the connection");
	test_check (client.n_stream_updates > 0, "the server never gave back the window of the stream");

	http2_client_close (&client);
	server_test_stop (server);

	// a stream window smaller than the frames that the cerver takes
	Http2Settings settings;
	server_test_settings (&settings);
	settings.initial_window_size = SERVER_TEST_STREAM_WINDOW;
	settings.max_frame_size = SERVER_TEST_LARGE_FRAME_SIZE;

	server = server_test_start (&settings);

	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "POST", "/echo", NULL, 0, false);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, body, SERVER_TEST_STREAM_WINDOW + 1);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_FLOW_CONTROL_ERROR);
	server_test_check_json (&client, 3);
	http2_client_close (&client);

	// one frame larger than the window of the connection
	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "POST", "/echo", NULL, 0, false);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, body, HTTP2_WINDOW_DEFAULT_SIZE + 1);
	http2_client_expect_goaway (&client, HTTP2_ERROR_FLOW_CONTROL_ERROR);
	http2_client_close (&client);

	free (body);
	server_test_stop (server);

}

// a header block in pieces, and the frames that can not come in the middle of one
static void test_server_continuation (void) {

	ServerTest *server = server_test_start (NULL);

	static const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" },
		{ "x-first", "the first field of a block in pieces" }, { "x-second", "the second field of a block in pieces" }
	};

	static const unsigned int n_fields = sizeof (fields) / sizeof (fields[0]);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	size_t size = 0;
	const u8 *block = http2_client_block (&client, fields, n_fields, &size);
	const size_t piece = size / SERVER_TEST_BLOCK_PIECES;

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, block, piece);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, block + piece, piece);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, 1, block + (2 * piece), size - (2 * piece));

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, server_test_json, strlen (server_test_json));
	http2_client_response_end (&response);

	// another frame in the middle of the block
	block = http2_client_block (&client, fields, n_fields, &size);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 3, block, size / 2);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);
	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);
	http2_client_close (&client);

	// the CONTINUATION of another stream
	http2_client_connect (&client, server->port);
	block = http2_client_block (&client, fields, n_fields, &size);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, block, size / 2);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, 3, block + (size / 2), size - (size / 2));
	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);
	http2_client_close (&client);

	// a CONTINUATION without a block
	http2_client_connect (&client, server->port);
	block = http2_client_block (&client, fields, n_fields, &size);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, 1, block, size);
	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);
	http2_client_close (&client);

	server_test_stop (server);

}

// what a client that uploads some bodies at once sent, and what the server did not answer yet
typedef struct ServerTestUploads {

	size_t sent[SERVER_TEST_UPLOADS];
	bool ended[SERVER_TEST_UPLOADS];

	unsigned int n_ended;
	size_t peak;

} ServerTestUploads;

// one piece of a body, as much as its windows let
// returns the bytes that were sent
static size_t server_uploads_send (Http2TestClient *client, ServerTestUploads *uploads, const unsigned int index) {

	static const u8 piece[SERVER_TEST_UPLOAD_PIECE] = { 0 };

	const u32 id = (index * 2) + 1;
	const size_t left = SERVER_TEST_UPLOAD_SIZE - uploads->sent[index];

	size_t length = (left < sizeof (piece)) ? left : sizeof (piece);
	if (client->send_window < (i64) length) length = (client->send_window > 0) ? (size_t) client->send_window : 0;
	if (client->stream_windows[id] < (i64) length) {
		length = (client->stream_windows[id] > 0) ? (size_t) client->stream_windows[id] : 0;
	}

	if (length) {
		http2_client_send_data (client, id, piece, length, length == left);
		uploads->sent[index] += length;
	}

	return length;

}

// the bytes of the bodies that the server took and did not answer
static void server_uploads_measure (ServerTestUploads *uploads) {

	size_t held = 0;
	for (unsigned int index = 0; index < SERVER_TEST_UPLOADS; index++) {
		if (!uploads->ended[index]) held += uploads->sent[index];
	}

	if (held > uploads->peak) uploads->peak = held;

}

// sends every body in turns until each one is answered with its END_STREAM
static void server_uploads_run (Http2TestClient *client, ServerTestUploads *uploads) {

	double progress = test_wait_now ();

	while (uploads->n_ended < SERVER_TEST_UPLOADS) {
		size_t sent = 0;
		for (unsigned int index = 0; index < SERVER_TEST_UPLOADS; index++) {
			if (!uploads->ended[index]) sent += server_uploads_send (client, uploads, index);
		}

		server_uploads_measure (uploads);

		// the windows that arrive are taken by the client, that only returns the other frames
		Http2TestFrame frame;
		const bool arrived = http2_client_next (client, &frame, SERVER_TEST_UPLOAD_WAIT);

		if (sent || arrived) progress = test_wait_now ();
		test_check ((test_wait_now () - progress) < TEST_WAIT_SECONDS, "the uploads do not go on");

		if (arrived) {
			test_check (frame.header.type != HTTP2_FRAME_TYPE_RST_STREAM, "an upload was reset");
			test_check (frame.header.type != HTTP2_FRAME_TYPE_GOAWAY, "the connection ended");

			const bool answers = (frame.header.type == HTTP2_FRAME_TYPE_DATA) || (frame.header.type == HTTP2_FRAME_TYPE_HEADERS);
			if (answers && (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM)) {
				uploads->ended[(frame.header.stream_id - 1) / 2] = true;
				uploads->n_ended += 1;
			}

			http2_client_frame_delete (&frame);
		}
	}

}

// opens the uploads and sends them in turns, returns the most bytes that the server kept
static size_t server_test_uploads (const size_t max_buffered_size) {

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_buffered_size = max_buffered_size;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (unsigned int index = 0; index < SERVER_TEST_UPLOADS; index++) {
		http2_client_request (&client, (index * 2) + 1, "POST", "/upload", NULL, 0, false);
	}

	ServerTestUploads uploads;
	(void) memset (&uploads, 0, sizeof (ServerTestUploads));
	server_uploads_run (&client, &uploads);

	// every window was given back: the connection goes on
	test_check_unsigned_eq (server_test_wait_active (server, 1), 1, NULL);

	http2_client_close (&client);
	server_test_stop (server);

	return uploads.peak;

}

// over the limit of what a connection keeps only the oldest body gets more window: all of them end, and the server
// does not keep more than the limit, a window for each stream, and what the oldest one still needs
static void test_server_buffered (void) {

	const size_t most = SERVER_TEST_BUFFERED + (SERVER_TEST_UPLOADS * HTTP2_WINDOW_DEFAULT_SIZE) + SERVER_TEST_UPLOAD_SIZE;

	test_check (server_test_uploads (SERVER_TEST_BUFFERED) <= most, "the connection kept more than its limit");

	// the same client fills the server without the limit, so the check above can see it
	test_check (server_test_uploads (0) > most, "the uploads did not go at once");

}

// waits until the server gave back the whole window of a stream that nothing else answers
static void server_uploads_wait_window (Http2TestClient *client, const u32 stream_id) {

	const double started = test_wait_now ();
	while (
		(client->stream_windows[stream_id] < (i64) HTTP2_WINDOW_DEFAULT_SIZE)
		&& ((test_wait_now () - started) < TEST_WAIT_SECONDS)
	) {
		test_check (http2_client_quiet (client, SERVER_TEST_UPLOAD_WAIT), "an upload was answered");
	}

	test_check_int_eq ((int) client->stream_windows[stream_id], HTTP2_WINDOW_DEFAULT_SIZE, "the window was not given back");

}

// the oldest body leaves without its end, and the next one gets the window that was held
static void test_server_buffered_reset (void) {

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SMALL;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u8 piece[SERVER_TEST_BUFFERED_PIECE] = { 0 };

	http2_client_request (&client, 1, "POST", "/upload", NULL, 0, false);
	http2_client_request (&client, 3, "POST", "/upload", NULL, 0, false);

	// the oldest one keeps the limit by itself
	http2_client_send_data (&client, 1, piece, SERVER_TEST_BUFFERED_SMALL, false);
	http2_client_send_data (&client, 3, piece, sizeof (piece), false);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "an upload was answered");
	test_check (client.stream_windows[3] < (i64) HTTP2_WINDOW_DEFAULT_SIZE / 2, "a window over the limit was given back");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	server_uploads_wait_window (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// a header block in pieces has the time of the head of a request: the connection of a client that does not send the
// rest of it ends, although its other frames could not be taken either
static void test_server_block_timeout (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_headers_timeout_milliseconds (server->http_cerver, SERVER_TEST_BLOCK_TIMEOUT);
	server_test_run (server);

	static const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }
	};

	static const unsigned int n_fields = sizeof (fields) / sizeof (fields[0]);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	size_t size = 0;
	const u8 *block = http2_client_block (&client, fields, n_fields, &size);
	const double started = test_wait_now ();

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, block, size / 2);
	http2_client_expect_goaway (&client, HTTP2_ERROR_CANCEL);

	const double elapsed = test_wait_now () - started;
	test_check (elapsed >= ((double) SERVER_TEST_BLOCK_TIMEOUT / SERVER_TEST_MILLISECONDS_PER_SECOND), "the connection ended before its time");

	http2_client_close (&client);
	server_test_stop (server);

}

// without the time of a head, a header block in pieces waits for its rest
static void test_server_block_no_timeout (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_headers_timeout_milliseconds (server->http_cerver, 0);
	server_test_run (server);

	static const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }
	};

	static const unsigned int n_fields = sizeof (fields) / sizeof (fields[0]);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	size_t size = 0;
	const u8 *block = http2_client_block (&client, fields, n_fields, &size);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, block, size / 2);
	test_check (http2_client_quiet (&client, SERVER_TEST_BLOCK_TIMEOUT), "the connection did not wait for the block");

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, 1, block + (size / 2), size - (size / 2));

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// each block has its own time, also when one ends and the next one starts in the same bytes
static void test_server_block_times (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_headers_timeout_milliseconds (server->http_cerver, SERVER_TEST_BLOCK_TIMEOUT);
	server_test_run (server);

	static const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }
	};

	static const unsigned int n_fields = sizeof (fields) / sizeof (fields[0]);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u8 bytes[SERVER_TEST_BLOCK_BYTES] = { 0 };
	size_t rest = 0;

	for (u32 index = 0; index <= SERVER_TEST_BLOCK_STREAMS; index++) {
		const u32 id = (index * 2) + 1;
		size_t length = 0;

		// the rest of the block before it goes with the first piece of this one
		if (index) {
			const Http2Frame end = { (u32) rest, HTTP2_FRAME_TYPE_CONTINUATION, HTTP2_FRAME_FLAG_END_HEADERS, id - 2 };
			(void) memmove (bytes + HTTP2_FRAME_HEADER_SIZE, bytes, rest);
			http2_frame_header_write (bytes, &end);
			length = HTTP2_FRAME_HEADER_SIZE + rest;
		}

		size_t size = 0;
		const u8 *block = NULL;

		if (index < SERVER_TEST_BLOCK_STREAMS) {
			block = http2_client_block (&client, fields, n_fields, &size);

			const Http2Frame first = { (u32) (size / 2), HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, id };
			http2_frame_header_write (bytes + length, &first);
			(void) memcpy (bytes + length + HTTP2_FRAME_HEADER_SIZE, block, size / 2);
			length += HTTP2_FRAME_HEADER_SIZE + (size / 2);
		}

		http2_client_send_raw (&client, bytes, length);

		if (block) {
			rest = size - (size / 2);
			(void) memcpy (bytes, block + (size / 2), rest);

			(void) usleep ((SERVER_TEST_BLOCK_TIMEOUT / 2) * SERVER_TEST_MICROSECONDS);
		}
	}

	Http2TestResponse responses[SERVER_TEST_BLOCK_STREAMS];
	for (u32 index = 0; index < SERVER_TEST_BLOCK_STREAMS; index++) http2_client_response_init (&responses[index], (index * 2) + 1);

	test_check (
		http2_client_collect (&client, responses, SERVER_TEST_BLOCK_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT),
		"a block did not have its own time"
	);

	for (u32 index = 0; index < SERVER_TEST_BLOCK_STREAMS; index++) {
		test_check_unsigned_eq (responses[index].status, 200, NULL);
		http2_client_response_end (&responses[index]);
	}

	http2_client_close (&client);
	server_test_stop (server);

}

// the client resets a stream while its handler runs: its place is kept until the handler ends,
// nothing of it arrives after the reset, and the connection goes on
static void test_server_reset_running (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_concurrent_streams = SERVER_TEST_MAX_STREAMS;

	ServerTest *server = server_test_start (&settings);
	server_gate_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	// any frame of stream 1 fails the collects that follow
	server_test_check_json (&client, 3);

	http2_client_request (&client, 5, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (2);

	// the stream that was reset still has its place while its handler runs
	http2_client_request (&client, 7, "GET", "/json", NULL, 0, true);
	http2_client_expect_reset (&client, 7, HTTP2_ERROR_REFUSED_STREAM);

	server_gate_release ();

	Http2TestResponse response;
	http2_client_response_init (&response, 5);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the blocked response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, server_test_released, strlen (server_test_released));
	http2_client_response_end (&response);

	test_check_unsigned_eq (test_wait_counter (&server_block_ended, 2, TEST_WAIT_SECONDS), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_block_failed, __ATOMIC_SEQ_CST), 1, NULL);

	u32 stream_id = 9;
	server_test_get_eventually (&client, &stream_id, "/json", &response);
	server_test_check_body (&response, server_test_json, strlen (server_test_json));
	http2_client_response_end (&response);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	test_check (server_test_stats (server).n_reset_streams >= 1, "the reset was not counted");

	http2_client_close (&client);
	server_test_stop (server);

}

// the streams over SETTINGS_MAX_CONCURRENT_STREAMS are refused, until one of them ends
static void test_server_max_streams (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_concurrent_streams = SERVER_TEST_MAX_STREAMS;

	ServerTest *server = server_test_start (&settings);
	server_gate_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	test_check_unsigned_eq (client.setting_ids[1], HTTP2_SETTING_MAX_CONCURRENT_STREAMS, NULL);
	test_check_unsigned_eq (client.setting_values[1], SERVER_TEST_MAX_STREAMS, NULL);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (SERVER_TEST_MAX_STREAMS);

	http2_client_request (&client, 5, "GET", "/json", NULL, 0, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_REFUSED_STREAM);
	test_check_unsigned_eq (server_test_stats (server).n_refused_streams, 1, NULL);

	server_gate_release ();

	Http2TestResponse responses[SERVER_TEST_MAX_STREAMS];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);
	test_check (http2_client_collect (&client, responses, SERVER_TEST_MAX_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT), "the blocked responses did not arrive");
	for (unsigned int index = 0; index < SERVER_TEST_MAX_STREAMS; index++) {
		test_check_unsigned_eq (responses[index].status, 200, NULL);
		http2_client_response_end (&responses[index]);
	}

	Http2TestResponse response;
	u32 stream_id = 7;
	server_test_get_eventually (&client, &stream_id, "/json", &response);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// a body over the limit of its endpoint is answered with the 413 of cerver, like in HTTP/1.1, and the rest of
// the request is not wanted: the stream is reset without an error once it was answered
static void server_test_check_too_large (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	test_check_unsigned_eq (response.status, 413, NULL);
	http2_client_response_end (&response);

	http2_client_expect_reset (client, stream_id, HTTP2_ERROR_NO_ERROR);

}

static void server_test_file_create (const size_t size) {

	(void) strcpy (server_test_file, SERVER_TEST_FILE_TEMPLATE);

	const int file = mkstemps (server_test_file, SERVER_TEST_FILE_SUFFIX_LENGTH);
	test_check (file > -1, "mkstemps () failed");

	if (size) {
		char *contents = (char *) malloc (size);
		test_check_ptr (contents);
		(void) memset (contents, SERVER_TEST_FILE_BYTE, size);
		test_check (write (file, contents, size) == (ssize_t) size, "failed to write the test file");
		free (contents);
	}

	(void) close (file);

}

// a stream that is reset while its file is sent leaves no frame that points to the piece that was read
static void server_test_file_reset (const size_t size) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_TEST_FILE_WINDOW };

	server_test_file_create (size);
	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);

	u32 stream_id = 1;
	for (unsigned int index = 0; index < SERVER_TEST_FILE_STREAMS; index++) {
		http2_client_request (&client, stream_id, "GET", "/file", NULL, 0, true);

		// the first frame of the piece fits in the window of the stream, the rest waits
		Http2TestFrame frame;
		do {
			http2_client_expect (&client, &frame);
			if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
				test_check_unsigned_eq (frame.payload[0], SERVER_TEST_FILE_BYTE, NULL);
			}

			http2_client_frame_delete (&frame);
		} while ((frame.header.type != HTTP2_FRAME_TYPE_HEADERS) || (frame.header.stream_id != stream_id));

		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);
		stream_id += SERVER_TEST_STREAM_STEP;
	}

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

static void test_server_file_reset (void) {

	server_test_file_reset (SERVER_TEST_FILE_SIZE);
	server_test_file_reset (SERVER_HELD_SMALL_SIZE);

}

// a response that ended leaves its place between the ones that send before it leaves the socket: the next response of
// the connection does not wait for its thread
static void test_server_place_before_socket (void) {

	static const char *paths[] = { "/held", "/piece" };

	server_test_file_create (SERVER_HELD_FILE_SIZE);

	for (unsigned int index = 0; index < (sizeof (paths) / sizeof (paths[0])); index++) {
		__atomic_store_n (&server_held_reached, false, __ATOMIC_SEQ_CST);
		__atomic_store_n (&server_held_released, false, __ATOMIC_SEQ_CST);

		ServerTest *server = server_test_start (NULL);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		Http2TestResponse response;
		http2_client_get (&client, 1, paths[index], &response);
		test_check_unsigned_eq (response.status, 200, NULL);
		http2_client_response_end (&response);

		server_held_expect ();
		http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);

		http2_client_response_init (&response, 3);
		test_check (
			http2_client_collect (&client, &response, 1, (int) test_milliseconds (SERVER_HELD_TIMEOUT)),
			"the response waited for the thread of the one before it"
		);
		test_check_unsigned_eq (response.status, 200, NULL);
		http2_client_response_end (&response);

		__atomic_store_n (&server_held_released, true, __ATOMIC_SEQ_CST);

		http2_client_close (&client);
		server_test_stop (server);
	}

	(void) unlink (server_test_file);

}

// a small file leaves with its head: all of it arrives before its thread does anything else
static void test_server_file_small (void) {

	server_test_file_create (SERVER_HELD_SMALL_SIZE);

	__atomic_store_n (&server_held_reached, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_held_released, false, __ATOMIC_SEQ_CST);

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/small", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (
		http2_client_collect (&client, &response, 1, (int) test_milliseconds (SERVER_HELD_TIMEOUT)),
		"the file did not leave with its head"
	);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (response.body_size, SERVER_HELD_SMALL_SIZE, NULL);
	http2_client_response_end (&response);

	server_held_expect ();
	__atomic_store_n (&server_held_released, true, __ATOMIC_SEQ_CST);

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

// the files around the size of the ones that leave with their head arrive whole
static void test_server_file_sizes (void) {

	static const size_t sizes[] = { 0, 1, SERVER_HELD_SMALL_SIZE - 1, SERVER_HELD_SMALL_SIZE, SERVER_HELD_FILE_SIZE };

	for (unsigned int index = 0; index < (sizeof (sizes) / sizeof (sizes[0])); index++) {
		server_test_file_create (sizes[index]);
		ServerTest *server = server_test_start (NULL);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		Http2TestResponse response;
		http2_client_get (&client, 1, "/file", &response);
		test_check_unsigned_eq (response.status, 200, NULL);
		test_check_unsigned_eq (response.body_size, sizes[index], NULL);

		size_t same = 0;
		while ((same < response.body_size) && ((u8) response.body[same] == SERVER_TEST_FILE_BYTE)) same += 1;
		test_check_unsigned_eq (same, sizes[index], NULL);
		test_check_false (response.reset);

		http2_client_response_end (&response);

		http2_client_close (&client);
		server_test_stop (server);

		(void) unlink (server_test_file);
	}

}

#define SERVER_TEST_FILE_CHANGE				100

static void server_test_file_next (const off_t size) {

	__atomic_store_n (&server_test_file_next_size, size, __ATOMIC_SEQ_CST);

}

// a file that is shorter than its status said does not end as if it were whole, and with the threads one that is
// longer has the bytes that its head says; the connection serves the next request
static void test_server_file_changed (void) {

	server_test_file_create (SERVER_HELD_SMALL_SIZE);
	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	server_test_file_next (SERVER_HELD_SMALL_SIZE - SERVER_TEST_FILE_CHANGE);
	http2_client_get (&client, 1, "/file", &response);
	test_check_true (response.reset);
	http2_client_response_end (&response);

	if (server_test_handler_type == CERVER_HANDLER_TYPE_THREADS) {
		server_test_file_next (SERVER_HELD_SMALL_SIZE);
		http2_client_get (&client, 3, "/file", &response);
		test_check_unsigned_eq (response.status, 200, NULL);
		test_check_false (response.reset);
		test_check_unsigned_eq (response.body_size, SERVER_HELD_SMALL_SIZE - SERVER_TEST_FILE_CHANGE, NULL);
		http2_client_response_end (&response);
	}

	http2_client_get (&client, 5, "/json", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

typedef struct ServerTestFileRequest {

	const char *method;
	const char *path;
	Http2TestField field;

	unsigned int status;
	size_t body_size;

} ServerTestFileRequest;

#define SERVER_TEST_FILE_REQUESTS_SIZE		(1 << 12)
#define SERVER_TEST_FILE_RANGE_SIZE			16

static const ServerTestFileRequest server_test_file_requests[] = {
	{ "GET", "/file", { NULL, NULL }, 200, SERVER_TEST_FILE_REQUESTS_SIZE },
	{ "HEAD", "/file", { NULL, NULL }, 200, 0 },
	{ "GET", "/file", { "if-none-match", "*" }, 304, 0 },
	{ "GET", "/file", { "accept-encoding", "gzip" }, 200, SERVER_TEST_FILE_REQUESTS_SIZE },
	{ "GET", "/file", { "range", "bytes=0-15" }, 206, SERVER_TEST_FILE_RANGE_SIZE },
	{ "HEAD", "/file", { "range", "bytes=0-15" }, 200, 0 },
	{ "GET", "/file", { "range", "bytes=4096-" }, 416, 0 },
	{ "GET", "/nothing", { NULL, NULL }, 204, 0 },
	{ "GET", "/video", { "range", "bytes=0-15" }, 206, SERVER_TEST_FILE_RANGE_SIZE },
	{ "HEAD", "/video", { NULL, NULL }, 200, 0 }
};

#define SERVER_TEST_N_FILE_REQUESTS			(sizeof (server_test_file_requests) / sizeof (server_test_file_requests[0]))

// the requests of a small file that do not get all of it, and the ones that do not change it
static void test_server_file_requests (void) {

	server_test_file_create (SERVER_TEST_FILE_REQUESTS_SIZE);
	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u32 stream_id = 1;
	for (size_t index = 0; index < SERVER_TEST_N_FILE_REQUESTS; index++) {
		const ServerTestFileRequest *request = &server_test_file_requests[index];

		http2_client_request (
			&client, stream_id, request->method, request->path, &request->field, request->field.name ? 1 : 0, true
		);

		Http2TestResponse response;
		http2_client_response_init (&response, stream_id);
		test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
		test_check_unsigned_eq (response.status, request->status, NULL);
		test_check_unsigned_eq (response.body_size, request->body_size, NULL);
		test_check (request->body_size || !response.n_data_frames, "a response without a body has DATA");
		test_check_false (response.reset);
		test_check_null_ptr (http2_client_response_field (&response, "content-encoding"));
		http2_client_response_end (&response);

		stream_id += SERVER_TEST_STREAM_STEP;
	}

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

static void server_test_cut_connect (Http2TestClient *client, const ServerTest *server) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_TEST_CUT_WINDOW };

	http2_client_open (client, server->port);
	http2_client_start (client, ids, values, 1);

}

// asks for a response and reads until its first data arrived: the rest of it waits for the window of its stream,
// with its handler in the middle of a send
static void server_test_cut_request (Http2TestClient *client, const u32 stream_id, const char *path) {

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

	bool data = false;
	while (!data) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);
		data = (frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.stream_id == stream_id);
		http2_client_frame_delete (&frame);
	}

}

static void server_test_cut_goaway (Http2TestClient *client) {

	bool goaway = false;
	while (!goaway) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);
		goaway = (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);
		http2_client_frame_delete (&frame);
	}

}

// each kind of response (a whole one, one by pieces, one with trailers, a file) is cut in the middle of a send
// by the reset of its stream, by the close of its connection and by the stop of its cerver: the connection of the
// reset goes on, every handler ends, and nothing that was sent points to memory that is gone
static void test_server_response_interrupted (void) {

	server_test_file_create (SERVER_TEST_FILE_SIZE);

	for (unsigned int index = 0; index < SERVER_TEST_N_CUT_PATHS; index++) {
		const char *path = server_test_cut_paths[index];

		ServerTest *server = server_test_start (NULL);

		Http2TestClient client;
		server_test_cut_connect (&client, server);

		server_test_cut_request (&client, 1, path);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

		server_test_cut_request (&client, 3, path);
		http2_client_close (&client);

		server_test_cut_connect (&client, server);
		server_test_cut_request (&client, 1, path);

		pthread_t stopper;
		test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, server), 0, NULL);

		server_test_cut_goaway (&client);
		http2_client_close (&client);

		test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);
		server_test_check_fds (server);
	}

	(void) unlink (server_test_file);

}

// a response without a length whose client does not open the window of its stream, until the time of a send
// ends: what left of it is not ended like a whole response, its stream is reset
static void test_server_response_cut (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_QUEUE_TIMEOUT));
	server_test_run (server);

	Http2TestClient client;
	server_test_cut_connect (&client, server);

	http2_client_request (&client, 1, "GET", "/stream", NULL, 0, true);

	bool reset = false;
	while (!reset) {
		Http2TestFrame frame;
		http2_client_expect (&client, &frame);

		const bool data = (frame.header.type == HTTP2_FRAME_TYPE_DATA);
		test_check (
			!data || !(frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM), "a response that was cut ended like a whole one"
		);

		reset = (frame.header.type == HTTP2_FRAME_TYPE_RST_STREAM);
		if (reset) test_check_unsigned_eq (http2_frame_word_read (frame.payload), HTTP2_ERROR_INTERNAL_ERROR, NULL);

		http2_client_frame_delete (&frame);
	}

	http2_client_close (&client);
	server_test_stop (server);

}

static int server_test_http1_read (
	const u16 port, const char *request, const size_t body_size, char *buffer, const char **body
);

static bool server_test_heads_skips (const char *name, const size_t length) {

	bool skips = false;

	for (unsigned int index = 0; !skips && (index < SERVER_TEST_N_HEADS_SKIPPED); index++) {
		skips = (strlen (server_test_heads_skipped[index]) == length)
			&& !strncasecmp (name, server_test_heads_skipped[index], length);
	}

	return skips;

}

// the times that the fields of a response of HTTP/2 have a name with a value
static unsigned int server_test_heads_count (
	const Http2TestResponse *response, const char *name, const size_t name_length, const char *value, const size_t value_length
) {

	unsigned int count = 0;

	for (unsigned int index = 0; index < response->n_fields; index++) {
		const bool same = (strlen (response->names[index]) == name_length)
			&& !strncasecmp (response->names[index], name, name_length)
			&& (strlen (response->values[index]) == value_length)
			&& !strncmp (response->values[index], value, value_length);

		if (same) count += 1;
	}

	return count;

}

// every header of the head of HTTP/1.1 is a field of the one of HTTP/2, with its value, and the head of HTTP/2 has
// no other field than its status and its date
static void server_test_heads_compare (const char *path, const char *head, const Http2TestResponse *response) {

	unsigned int compared = 0;

	// the first line is the status
	const char *line = strstr (head, "\r\n");
	while (line && strncmp (line, server_test_head_end, strlen (server_test_head_end))) {
		line += strlen ("\r\n");

		const char *colon = strchr (line, ':');
		const char *end = strstr (line, "\r\n");
		test_check (colon && end && (colon < end), "a header of HTTP/1.1 has no value");

		const size_t name_length = (size_t) (colon - line);
		const char *value = colon + 1;
		while (*value == ' ') value += 1;

		if (!server_test_heads_skips (line, name_length)) {
			const unsigned int found = server_test_heads_count (response, line, name_length, value, (size_t) (end - value));
			if (!found) (void) fprintf (stderr, "%s: not in the head of HTTP/2: %.*s\n", path, (int) (end - line), line);

			test_check (found > 0, "a header of HTTP/1.1 is not in the head of HTTP/2");
			compared += 1;
		}

		line = end;
	}

	unsigned int fields = 0;
	for (unsigned int index = 0; index < response->n_fields; index++) {
		const char *name = response->names[index];
		if ((name[0] != ':') && !server_test_heads_skips (name, strlen (name))) fields += 1;
	}

	if (fields != compared) (void) fprintf (stderr, "%s: %u fields over HTTP/2, %u headers over HTTP/1.1\n", path, fields, compared);
	test_check_unsigned_eq (fields, compared, "the head of HTTP/2 has fields that the one of HTTP/1.1 does not");

}

// the fields of the connection that a handler sets are not in the head of HTTP/2, that keeps the length of its body
static void test_server_encoded (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/encoded", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	server_test_check_fields (&response);
	test_check_ptr (http2_client_response_field (&response, "content-length"));
	server_test_check_body (&response, server_test_released, strlen (server_test_released));
	http2_client_response_end (&response);

	// the connection goes on
	server_test_check_json (&client, 1 + SERVER_TEST_STREAM_STEP);

	http2_client_close (&client);
	server_test_stop (server);

}

// the statuses without a body end with their HEADERS, whatever the handler sends
static void test_server_empty (void) {

	static const char *kinds[] = { "text", "file", "stream" };
	static const unsigned int statuses[] = { HTTP_STATUS_NO_CONTENT, HTTP_STATUS_NOT_MODIFIED, HTTP_STATUS_OK };

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u32 stream_id = 1;
	for (size_t kind = 0; kind < (sizeof (kinds) / sizeof (kinds[0])); kind++) {
		for (size_t index = 0; index < (sizeof (statuses) / sizeof (statuses[0])); index++) {
			char path[SERVER_TEST_EMPTY_PATH_SIZE] = { 0 };
			(void) snprintf (path, sizeof (path), "/empty/%s/%u", kinds[kind], statuses[index]);

			Http2TestResponse response;
			http2_client_get (&client, stream_id, path, &response);
			test_check_unsigned_eq (response.status, statuses[index], NULL);
			test_check_true ((response.body_size > 0) == (statuses[index] == HTTP_STATUS_OK));

			if (statuses[index] == HTTP_STATUS_NO_CONTENT) {
				test_check_null_ptr (http2_client_response_field (&response, "content-length"));
			}

			http2_client_response_end (&response);
			stream_id += 2;
		}
	}

	http2_client_close (&client);
	server_test_stop (server);

}

// the head of a response is the same over both protocols: the headers that its handler set (one of any name, two
// of the same name, one that replaces the one of cerver), the ones of a header that the handler wrote as bytes,
// the ones that cerver adds, the ones of a 304 and the ones of a response that was compressed
static void test_server_heads (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u32 stream_id = 1;
	for (unsigned int index = 0; index < SERVER_TEST_N_HEADS; index++) {
		const char *path = server_test_heads_paths[index];

		const Http2TestField *field = &server_test_heads_fields[index];
		const unsigned int status = server_test_heads_statuses[index];

		char request[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
		(void) snprintf (
			request, sizeof (request), SERVER_TEST_HEADS_REQUEST_FORMAT, path,
			field->name ? field->name : "", field->name ? ": " : "",
			field->name ? field->value : "", field->name ? "\r\n" : ""
		);

		// a 304 has no body to wait for
		char buffer[SERVER_TEST_HTTP1_SIZE];
		const char *body = NULL;
		test_check_int_eq (
			server_test_http1_read (server->port, request, (status == 200) ? 1 : 0, buffer, &body), (int) status, NULL
		);
		test_check_ptr (body);

		http2_client_request (&client, stream_id, "GET", path, field->name ? field : NULL, field->name ? 1 : 0, true);

		Http2TestResponse response;
		http2_client_response_init (&response, stream_id);
		test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
		test_check_unsigned_eq (response.status, status, NULL);

		server_test_heads_compare (path, buffer, &response);

		// the same body, too: the one that was compressed has the length that both heads say
		if (server_test_heads_text[index]) server_test_check_body (&response, body, strlen (body));

		else {
			const char *length = http2_client_response_field (&response, "content-length");
			test_check_ptr (length);
			test_check_unsigned_eq (response.body_size, (size_t) atoi (length), NULL);

			// without zlib a cerver does not compress
			#ifdef CERVER_ZLIB
			test_check_ptr (http2_client_response_field (&response, "content-encoding"));
			#endif
		}

		http2_client_response_end (&response);

		stream_id += SERVER_TEST_STREAM_STEP;
	}

	http2_client_close (&client);
	server_test_stop (server);

}

// what a response can not be: a file without bytes is a whole response, with the end of its stream; a status
// that is not one fails its stream alone; and the trailers that do not fit, of a request that its handler
// already answers, reset its stream without a second head
static void test_server_response_guards (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_header_list_size = SERVER_TEST_MAX_LIST;

	server_test_file_create (0);
	ServerTest *server = server_test_start (&settings);
	server_gate_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/file", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the empty file did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, "", 0);
	http2_client_response_end (&response);

	http2_client_request (&client, 3, "GET", "/status", NULL, 0, true);
	http2_client_expect_reset (&client, 3, HTTP2_ERROR_INTERNAL_ERROR);

	server_test_check_json (&client, 5);

	char *large = (char *) malloc (SERVER_TEST_LARGE_FIELD + 1);
	test_check_ptr (large);
	(void) memset (large, 'v', SERVER_TEST_LARGE_FIELD);
	large[SERVER_TEST_LARGE_FIELD] = '\0';

	const Http2TestField field = { "x-large", large };

	http2_client_request (&client, 7, "POST", "/pieces/gated", NULL, 0, false);
	server_gate_wait_blocked (1);

	http2_client_send_headers (&client, 7, &field, 1, true);
	http2_client_expect_reset (&client, 7, HTTP2_ERROR_PROTOCOL_ERROR);

	server_gate_release ();

	server_test_check_json (&client, 9);

	free (large);

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

// a request that is answered before its client ended it gives its place back: a client that never ends its
// requests can open more of them than the streams that the connection takes at once
static void test_server_early_response (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_concurrent_streams = SERVER_TEST_MAX_STREAMS;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	char length[RAW_RESPONSE_SIZE];
	(void) snprintf (length, sizeof (length), "%d", SERVER_TEST_TOO_LARGE_BODY);
	const Http2TestField field = { "content-length", length };

	u32 stream_id = 1;
	for (unsigned int index = 0; index < SERVER_TEST_EARLY_REQUESTS; index++) {
		http2_client_request (&client, stream_id, "POST", "/limited/echo", &field, 1, false);
		server_test_check_too_large (&client, stream_id);

		stream_id += SERVER_TEST_STREAM_STEP;
	}

	server_test_check_json (&client, stream_id);

	http2_client_close (&client);
	server_test_stop (server);

}

// the requests over the limits are answered by the connection, which goes on
static void test_server_limits (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_header_list_size = SERVER_TEST_MAX_LIST;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// the limit of the body of an endpoint: a body that says a length over it is answered with its head,
	// and one without a length when its data passes it
	u8 *body = server_test_body (SERVER_TEST_TOO_LARGE_BODY);
	char length[RAW_RESPONSE_SIZE];
	(void) snprintf (length, sizeof (length), "%d", SERVER_TEST_TOO_LARGE_BODY);
	const Http2TestField field = { "content-length", length };

	http2_client_request (&client, 1, "POST", "/limited/echo", &field, 1, false);
	server_test_check_too_large (&client, 1);

	http2_client_request (&client, 3, "POST", "/limited/echo", NULL, 0, false);
	http2_client_send_data (&client, 3, body, SERVER_TEST_TOO_LARGE_BODY, false);
	server_test_check_too_large (&client, 3);

	server_test_check_json (&client, 5);

	// a field larger than the list of fields that the server takes
	char *large = (char *) malloc (SERVER_TEST_LARGE_FIELD + 1);
	test_check_ptr (large);
	(void) memset (large, 'v', SERVER_TEST_LARGE_FIELD);
	large[SERVER_TEST_LARGE_FIELD] = '\0';

	const Http2TestField large_field = { "x-large", large };
	http2_client_request (&client, 7, "GET", "/json", &large_field, 1, true);
	server_test_check_status (&client, 7, 431);

	// a block larger than the list and a frame is decoded whole: a 431, and the connection goes on
	char *huge = (char *) malloc (SERVER_TEST_HUGE_FIELD + 1);
	test_check_ptr (huge);
	(void) memset (huge, 'v', SERVER_TEST_HUGE_FIELD);
	huge[SERVER_TEST_HUGE_FIELD] = '\0';

	const Http2TestField huge_field = { "x-huge", huge };
	http2_client_request (&client, 9, "GET", "/json", &huge_field, 1, true);
	server_test_check_status (&client, 9, 431);

	static const Http2TestField connect[] = { { ":method", "CONNECT" }, { ":authority", "localhost:443" } };
	http2_client_send_headers (&client, 11, connect, 2, true);
	server_test_check_status (&client, 11, 501);

	server_test_check_json (&client, 13);

	free (huge);
	free (large);
	free (body);
	http2_client_close (&client);

	server_test_stop (server);

}

// the requests that RFC 9113 section 8.1.1 calls malformed reset their streams
static void test_server_malformed (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const Http2TestField upper[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }, { "X-Upper", "1" }
	};

	static const Http2TestField connection[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }, { "connection", "close" }
	};

	static const Http2TestField no_path[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":authority", "localhost" }
	};

	static const Http2TestField late_pseudo[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { "x-regular", "1" }, { ":path", "/json" }, { ":authority", "localhost" }
	};

	static const Http2TestField te[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }, { "te", "gzip" }
	};

	static const Http2TestField spaced[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/a b" }, { ":authority", "localhost" }
	};

	server_test_check_reset (&client, 1, upper, 5, HTTP2_ERROR_PROTOCOL_ERROR);
	server_test_check_reset (&client, 3, connection, 5, HTTP2_ERROR_PROTOCOL_ERROR);
	server_test_check_reset (&client, 5, no_path, 3, HTTP2_ERROR_PROTOCOL_ERROR);
	server_test_check_reset (&client, 7, late_pseudo, 5, HTTP2_ERROR_PROTOCOL_ERROR);
	server_test_check_reset (&client, 9, te, 5, HTTP2_ERROR_PROTOCOL_ERROR);
	server_test_check_reset (&client, 11, spaced, 4, HTTP2_ERROR_PROTOCOL_ERROR);

	// trailers that do not end their stream
	static const Http2TestField trailer = { "x-trailer", "1" };
	http2_client_request (&client, 13, "POST", "/echo", NULL, 0, false);
	http2_client_send_data (&client, 13, server_test_short_body, SERVER_TEST_SHORT_BODY, false);
	http2_client_send_headers (&client, 13, &trailer, 1, false);
	http2_client_expect_reset (&client, 13, HTTP2_ERROR_PROTOCOL_ERROR);

	// te: trailers is the only te that a request can have
	static const Http2TestField trailers = { "te", "trailers" };
	Http2TestResponse response;
	http2_client_response_init (&response, 15);
	http2_client_request (&client, 15, "GET", "/json", &trailers, 1, true);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq (server_test_stats (server).n_stream_errors, 7, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

#pragma endregion

#pragma region queue

// a PING and its ACK: the server handled every frame that was sent before it
static void server_test_sync (Http2TestClient *client) {

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);

	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
	http2_client_frame_delete (&frame);

}

static void server_test_request_queue (Http2TestClient *client, const u32 *ids, const unsigned int count) {

	for (unsigned int index = 0; index < count; index++) {
		http2_client_request (client, ids[index], "GET", "/queue", NULL, 0, true);
	}

}

// the streams that waited are answered once the gate opens, in any order, each one with 200
static void server_test_check_released (Http2TestClient *client, const u32 *ids, const unsigned int count) {

	Http2TestResponse responses[SERVER_TEST_QUEUED];
	test_check (count <= SERVER_TEST_QUEUED, "too many streams for the check");

	for (unsigned int index = 0; index < count; index++) http2_client_response_init (&responses[index], ids[index]);

	test_check (http2_client_collect (client, responses, count, HTTP2_TEST_CLIENT_TIMEOUT), "the streams that waited were not answered");

	for (unsigned int index = 0; index < count; index++) {
		test_check_false (responses[index].reset);
		test_check_unsigned_eq (responses[index].status, 200, NULL);
		server_test_check_frames (&responses[index]);
		server_test_check_body (&responses[index], server_test_released, strlen (server_test_released));
		http2_client_response_end (&responses[index]);
	}

}

static void server_test_wait_started (const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (&server_queue_started, expected, TEST_WAIT_SECONDS), expected, NULL);

}

// while one connection has its handlers blocked, a request of another connection of HTTP/2 and one of HTTP/1.1
// are answered right away: one connection does not take the whole pool
static void server_test_check_prompt (const u16 port) {

	const double started = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, port);
	server_test_check_json (&other, 1);
	http2_client_close (&other);

	const int fd = raw_connect (port);
	char reply[RAW_RESPONSE_SIZE];
	test_check_int_eq (raw_request (fd, server_test_http1_request, strlen (server_test_http1_request), reply), 200, NULL);
	(void) close (fd);

	const double elapsed = test_wait_now () - started;
	test_check (elapsed < (double) (SERVER_TEST_PROMPT_SECONDS * test_time_scale ()), "the other connections waited for the pool");

}

// the requests of one connection over the part of the pool that it can use wait in its queue: only that part runs
// at once, the others are neither refused nor reset, and every one is answered when the handlers are released
static void test_server_queue (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u32 ids[SERVER_TEST_QUEUED];
	for (unsigned int index = 0; index < SERVER_TEST_QUEUED; index++) ids[index] = (2 * index) + 1;

	server_test_request_queue (&client, ids, SERVER_TEST_QUEUED);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	// the ones that wait get nothing, and no other handler starts
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "a stream that waits was answered");
	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, NULL);

	server_test_check_prompt (server->port);
	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, NULL);

	server_gate_release ();
	server_test_check_released (&client, ids, SERVER_TEST_QUEUED);

	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_QUEUED, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_queue_peak, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_refused_streams, 0, NULL);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");

	http2_client_close (&client);
	server_test_stop (server);

}

static void *server_test_release_late (void *args) {

	(void) args;

	(void) usleep (SERVER_TEST_RELEASE_DELAY);
	server_gate_release ();

	return NULL;

}

// a cerver that stops with requests that wait for their turn: once the handlers of the connection end, the ones that
// the thpool does not take anymore do not keep the cerver for the time of its drain
static void server_test_queue_stop (const CerverDrainPolicy policy) {

	static const u32 streams[] = { 1, 3, 5, 7, 9, 11 };

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_drain_timeout (server->cerver, SERVER_TEST_DRAIN_TIMEOUT);
	cerver_set_drain_policy (server->cerver, policy);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_request_queue (&client, streams, sizeof (streams) / sizeof (u32));
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	// the handlers end when the cerver is already being drained
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_release_late, NULL), 0, NULL);

	const double start = test_wait_now ();
	server_test_end (server);
	const double elapsed = test_wait_now () - start;

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	if (elapsed >= SERVER_TEST_DRAIN_TIMEOUT) (void) fprintf (stderr, "the cerver ended after %.3f seconds\n", elapsed);
	test_check (elapsed < SERVER_TEST_DRAIN_TIMEOUT, "the requests that waited kept the cerver that stopped");

	http2_client_close (&client);
	server_test_check_fds (server);

}

static void test_server_queue_stop (void) {

	server_test_queue_stop (CERVER_DRAIN_POLICY_RUN);
	server_test_queue_stop (CERVER_DRAIN_POLICY_REJECT);

}

// a request that waits for its turn longer than the time of a request is refused, and its client can send it again;
// the ones that run are not touched
static void test_server_queue_timeout (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_request_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_QUEUE_TIMEOUT));
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 running[] = { 1, 3 };
	static const u32 waiting[] = { 5 };

	server_test_request_queue (&client, running, SERVER_TEST_MAX_RUNNING);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	server_test_request_queue (&client, waiting, 1);
	http2_client_expect_reset (&client, waiting[0], HTTP2_ERROR_REFUSED_STREAM);

	server_gate_release ();
	server_test_check_released (&client, running, SERVER_TEST_MAX_RUNNING);

	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, "the stream that was refused ran");
	test_check_unsigned_eq (server_test_stats (server).n_refused_streams, 1, NULL);

	server_test_check_json (&client, 7);

	http2_client_close (&client);
	server_test_stop (server);

}

// every request of the queue that waits too long is refused, one after the other, and the queue that they leave
// empty takes the next request, that runs when the handlers are released
static void test_server_queue_timeouts (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_request_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_QUEUE_TIMEOUT));
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 running[] = { 1, 3 };
	static const u32 waiting[] = { 5, 7 };
	static const u32 next[] = { 9 };
	static const u32 answered[] = { 1, 3, 9 };

	server_test_request_queue (&client, running, SERVER_TEST_MAX_RUNNING);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	server_test_request_queue (&client, waiting, 2);
	http2_client_expect_reset (&client, waiting[0], HTTP2_ERROR_REFUSED_STREAM);
	http2_client_expect_reset (&client, waiting[1], HTTP2_ERROR_REFUSED_STREAM);

	server_test_request_queue (&client, next, 1);
	server_test_sync (&client);

	server_gate_release ();
	server_test_check_released (&client, answered, 3);

	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), 3, "a stream that was refused ran");
	test_check_unsigned_eq (server_test_stats (server).n_refused_streams, 2, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// a stream that its client resets while it waits in the queue never runs its handler, and the connection goes on
static void test_server_queue_reset (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 running[] = { 1, 3 };
	static const u32 waiting[] = { 5, 7 };
	static const u32 answered[] = { 1, 3, 7 };

	server_test_request_queue (&client, running, SERVER_TEST_MAX_RUNNING);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	server_test_request_queue (&client, waiting, 2);
	server_test_sync (&client);

	// the reset is handled before the gate opens: the PING after it was answered
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, waiting[0], HTTP2_ERROR_CANCEL);
	server_test_sync (&client);

	server_gate_release ();
	server_test_check_released (&client, answered, 3);

	// the stream that was reset came before the last one in the queue: it would have started before it
	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), 3, "the handler of a stream that was reset ran");
	test_check_unsigned_eq (server_test_stats (server).n_reset_streams, 1, NULL);

	server_test_check_json (&client, 9);
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");

	http2_client_close (&client);
	server_test_stop (server);

}

// the streams that wait in the queue count against SETTINGS_MAX_CONCURRENT_STREAMS
static void test_server_queue_limit (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_concurrent_streams = SERVER_TEST_QUEUE_STREAMS;

	ServerTest *server = server_test_start (&settings);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 ids[] = { 1, 3, 5 };

	server_test_request_queue (&client, ids, SERVER_TEST_MAX_RUNNING);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	server_test_request_queue (&client, &ids[SERVER_TEST_MAX_RUNNING], 1);
	server_test_sync (&client);
	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, NULL);

	// only two handlers run, but three streams are open
	http2_client_request (&client, 7, "GET", "/json", NULL, 0, true);
	http2_client_expect_reset (&client, 7, HTTP2_ERROR_REFUSED_STREAM);

	server_gate_release ();
	server_test_check_released (&client, ids, SERVER_TEST_QUEUE_STREAMS);

	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_QUEUE_STREAMS, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_refused_streams, 1, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

#pragma endregion

#pragma region trailers

// HEADERS without the end of the stream, DATA without it, and the trailers in a last HEADERS that ends the stream:
// only the trailer fields in lower case, without a status
static void server_test_check_trailers (const Http2TestResponse *response) {

	test_check_false (response->reset);
	test_check_unsigned_eq (response->status, 200, NULL);
	server_test_check_body (response, server_test_streamed, strlen (server_test_streamed));

	test_check (response->n_recorded >= 3, "the response is not HEADERS, DATA and HEADERS");
	test_check_unsigned_eq (response->types[0], HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (response->flags[0], HTTP2_FRAME_FLAG_END_HEADERS, NULL);

	const unsigned int last = response->n_recorded - 1;
	for (unsigned int index = 1; index < last; index++) {
		test_check_unsigned_eq (response->types[index], HTTP2_FRAME_TYPE_DATA, NULL);
		test_check_unsigned_eq (response->flags[index], 0, NULL);
	}

	test_check_unsigned_eq (response->types[last], HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (response->flags[last], HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM, NULL);

	// the fields of the response are the ones of its last block, the trailers
	test_check_unsigned_eq (response->n_fields, 2, NULL);
	test_check_null_ptr (http2_client_response_field (response, ":status"));
	test_check_str_eq (response->names[0], server_test_checksum_field, NULL);
	test_check_str_eq (response->values[0], server_test_checksum_value, NULL);
	test_check_str_eq (response->names[1], server_test_pieces_field, NULL);
	test_check_str_eq (response->values[1], server_test_pieces_value, NULL);

}

// the response ends like one of http_response_stream_end (): the last DATA ends the stream
static void server_test_check_plain_end (Http2TestClient *client, const u32 stream_id, const char *path) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, path, &response);

	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_frames (&response);
	server_test_check_fields (&response);
	server_test_check_body (&response, server_test_streamed, strlen (server_test_streamed));

	http2_client_response_end (&response);

}

// sends a request of HTTP/1.1 and reads its response until the connection ends or the body has its bytes
// returns the status, and the body in body
static int server_test_http1_read (
	const u16 port, const char *request, const size_t body_size, char *buffer, const char **body
) {

	const int fd = raw_connect (port);
	raw_send (fd, request, strlen (request));

	const double deadline = test_wait_now () + ((double) HTTP2_TEST_CLIENT_TIMEOUT / SERVER_TEST_MILLISECONDS_PER_SECOND);

	size_t used = 0;
	buffer[0] = '\0';

	*body = NULL;
	bool complete = false;
	while (!complete && (used < (SERVER_TEST_HTTP1_SIZE - 1)) && (test_wait_now () < deadline)) {
		struct pollfd descriptor = { fd, POLLIN, 0 };
		if (poll (&descriptor, 1, (int) HTTP2_TEST_CLIENT_QUIET) != 1) continue;

		const ssize_t received = recv (fd, buffer + used, SERVER_TEST_HTTP1_SIZE - 1 - used, 0);
		if (received <= 0) break;

		used += (size_t) received;
		buffer[used] = '\0';

		const char *end = strstr (buffer, server_test_head_end);
		if (end) *body = end + strlen (server_test_head_end);

		complete = *body && ((size_t) ((buffer + used) - *body) >= body_size);
	}

	(void) close (fd);

	int status = 0;
	(void) sscanf (buffer, "HTTP/1.1 %d", &status);

	return status;

}

static void server_test_check_http1_chunked (const u16 port, const char *request, const char *expected) {

	char buffer[SERVER_TEST_HTTP1_SIZE];
	const char *body = NULL;

	test_check_int_eq (server_test_http1_read (port, request, strlen (expected), buffer, &body), 200, NULL);
	test_check_ptr (body);

	if (strcmp (body, expected)) (void) fprintf (stderr, "the response of HTTP/1.1 was:\n%s\n", buffer);
	test_check_str_eq (body, expected, "the chunked body of HTTP/1.1 is not the one that was expected");

}

// sends a request with a body to POST /described, with trailers after it or without them, and checks what its
// handler found in it
static void server_test_check_described (
	Http2TestClient *client, const u32 stream_id, const bool trailers, const char *expected
) {

	static const Http2TestField fields[] = { { "x-checksum", "abc123" }, { "x-pieces", "1" } };

	http2_client_request (client, stream_id, "POST", "/described", NULL, 0, false);
	http2_client_send_data (client, stream_id, server_test_short_body, SERVER_TEST_SHORT_BODY, !trailers);

	if (trailers) http2_client_send_headers (client, stream_id, fields, 2, true);

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, expected, strlen (expected));

	http2_client_response_end (&response);

}

// sends GET /json in a block that is written by hand, with a table size update before its fields or without it:
// the fields are not indexed, so only the update changes the table of the server
static void server_test_table_request (
	Http2TestClient *client, const u32 stream_id, const u8 *update, const size_t update_size
) {

	u8 block[SERVER_TEST_TABLE_BLOCK_SIZE];

	if (update_size) (void) memcpy (block, update, update_size);
	(void) memcpy (block + update_size, server_test_table_fields, sizeof (server_test_table_fields));

	http2_client_send_frame (
		client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM, stream_id,
		block, update_size + sizeof (server_test_table_fields)
	);

}

static void server_test_check_table_response (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	test_check_unsigned_eq (response.status, 200, NULL);

	http2_client_response_end (&response);

}

// the table of HPACK of a client has the size that the cerver announced in its settings, once the client
// acknowledged them: a larger one can be used whole, and a smaller one is the limit, that the client says it
// follows with an update at the start of its next block (RFC 7541 section 4.2)
static void test_server_table_size (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.header_table_size = SERVER_TEST_TABLE_LARGE;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_table_request (&client, 1, server_test_table_update_large, sizeof (server_test_table_update_large));
	server_test_check_table_response (&client, 1);

	http2_client_close (&client);
	server_test_stop (server);

	server_test_settings (&settings);
	settings.header_table_size = SERVER_TEST_TABLE_SMALL;

	server = server_test_start (&settings);

	http2_client_connect (&client, server->port);

	server_test_table_request (&client, 1, server_test_table_update_small, sizeof (server_test_table_update_small));
	server_test_check_table_response (&client, 1);

	http2_client_close (&client);

	// a client that goes on with the table of before the settings is one that the cerver can not follow
	http2_client_connect (&client, server->port);

	server_test_table_request (&client, 1, NULL, 0);
	http2_client_expect_goaway (&client, HTTP2_ERROR_COMPRESSION_ERROR);

	http2_client_close (&client);
	server_test_stop (server);

}

// the trailers of a request reach its handler, that finds one by its name in any case; and the version of the
// protocol of the request and its scheme
static void test_server_request_trailers (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_check_described (&client, 1, true, server_test_described_trailers);
	server_test_check_described (&client, 3, false, server_test_described_plain);
	server_test_check_described (&client, 5, true, server_test_described_trailers);

	http2_client_close (&client);

	// the trailers of a chunked body of HTTP/1.1 reach the same handler
	char buffer[SERVER_TEST_HTTP1_SIZE];
	const char *body = NULL;

	test_check_int_eq (
		server_test_http1_read (
			server->port, server_test_http1_described, strlen (server_test_http1_described_trailers), buffer, &body
		), 200, NULL
	);

	test_check_ptr (body);
	test_check_str_eq (body, server_test_http1_described_trailers, "the trailers of HTTP/1.1 did not reach the handler");

	server_test_stop (server);

}

// sends a body to an endpoint whose handler reads it by pieces, and checks what the handler read
static void server_test_check_pieces (
	Http2TestClient *client, const u32 stream_id, const u8 *body, const size_t size, const bool trailers
) {

	static const Http2TestField fields[] = { { "x-checksum", "abc123" } };

	u64 sum = 0;
	for (size_t index = 0; index < size; index++) sum += body[index];

	char expected[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	(void) snprintf (
		expected, sizeof (expected), "%zu|%llu|0|%u|1", size, (unsigned long long) sum, trailers ? 1u : 0u
	);

	http2_client_request (client, stream_id, "POST", "/pieces/sum", NULL, 0, false);
	http2_client_send_data (client, stream_id, body, size, !trailers);

	if (trailers) http2_client_send_headers (client, stream_id, fields, 1, true);

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, expected, strlen (expected));

	http2_client_response_end (&response);

}

// sends a request of HTTP/1.1 to the endpoint whose handler reads its body by pieces, and checks what it read
static void server_test_check_http1_pieces (const u16 port, const char *request, const char *expected) {

	char buffer[SERVER_TEST_HTTP1_SIZE];
	const char *body = NULL;

	test_check_int_eq (server_test_http1_read (port, request, strlen (expected), buffer, &body), 200, NULL);
	test_check_ptr (body);

	if (strcmp (body, expected)) (void) fprintf (stderr, "the response of HTTP/1.1 was:\n%s\n", buffer);
	test_check_str_eq (body, expected, "the handler did not read the body of HTTP/1.1 by pieces");

}

// a handler that does not read the body of its request does not give the window of its stream back: its client
// can send what the window takes and no more, while the window of the connection does go back, so the other
// streams of the connection go on; once the handler reads, the rest of the body arrives
static void test_server_body_backpressure (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const size_t size = 2 * (size_t) HTTP2_WINDOW_DEFAULT_SIZE;
	u8 *body = server_test_body (size);

	u64 sum = 0;
	for (size_t index = 0; index < size; index++) sum += body[index];

	char expected[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	(void) snprintf (expected, sizeof (expected), "%zu|%llu|0|0|1", size, (unsigned long long) sum);

	// all the window of the stream
	http2_client_request (&client, 1, "POST", "/pieces/gated", NULL, 0, false);
	http2_client_send_data (&client, 1, body, HTTP2_WINDOW_DEFAULT_SIZE, false);

	server_gate_wait_blocked (1);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	test_check_unsigned_eq (client.n_stream_updates, 0, "the window of the stream went back before its handler read");

	// the connection is not stopped by the stream that waits
	server_test_check_json (&client, 3);

	server_gate_release ();

	http2_client_send_data (&client, 1, body + HTTP2_WINDOW_DEFAULT_SIZE, HTTP2_WINDOW_DEFAULT_SIZE, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, expected, strlen (expected));
	http2_client_response_end (&response);

	test_check (client.n_stream_updates > 0, "the window of the stream never went back");
	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), 0, NULL);

	free (body);
	http2_client_close (&client);

	server_test_stop (server);

}

// the most memory that the process had, in kilobytes
static long server_test_memory (void) {

	struct rusage usage;
	(void) memset (&usage, 0, sizeof (struct rusage));
	(void) getrusage (RUSAGE_SELF, &usage);

	return usage.ru_maxrss;

}

// a body of 2^25 bytes that its handler reads by pieces: the stream keeps what its window takes, never what was
// already read, so the process does not grow with the body
static void test_server_body_memory (void) {

	ServerTest *server = server_test_start (NULL);
	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u8 *block = server_test_body (SERVER_TEST_MEMORY_BLOCK);

	const long before = server_test_memory ();

	http2_client_request (&client, 1, "POST", "/pieces/sum", NULL, 0, false);
	for (unsigned int index = 0; index < SERVER_TEST_MEMORY_BLOCKS; index++) {
		http2_client_send_data (&client, 1, block, SERVER_TEST_MEMORY_BLOCK, index == (SERVER_TEST_MEMORY_BLOCKS - 1));
	}

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);

	char total[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	const int length = snprintf (total, sizeof (total), "%zu|", (size_t) SERVER_TEST_MEMORY_BLOCK * SERVER_TEST_MEMORY_BLOCKS);
	test_check (
		(response.body_size > (size_t) length) && !memcmp (response.body, total, (size_t) length),
		"the handler did not read the whole body"
	);

	http2_client_response_end (&response);

	const long grown = server_test_memory () - before;

	// a sanitizer keeps the memory that was released for a while: the process grows with what the test sends
	#ifndef SERVER_HELD_SANITIZED
	if (grown >= SERVER_TEST_MEMORY_LIMIT) (void) fprintf (stderr, "the process grew %ld kilobytes\n", grown);
	test_check (grown < SERVER_TEST_MEMORY_LIMIT, "the stream kept the body that its handler already read");
	#else
	(void) grown;
	#endif

	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), 0, NULL);

	free (block);

	http2_client_close (&client);
	server_test_stop (server);

}

// the padding of the data of a body that its handler reads by pieces is not a part of the body, and its window
// goes back when it arrives: it is not what the handler reads, so nothing else would give it back
static void test_server_body_padded (void) {

	ServerTest *server = server_test_start (NULL);
	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u8 payload[1 + SERVER_TEST_PADDED_DATA + SERVER_TEST_PADDED_PADDING] = { 0 };
	payload[0] = SERVER_TEST_PADDED_PADDING;
	(void) memset (payload + 1, SERVER_TEST_PADDED_BYTE, SERVER_TEST_PADDED_DATA);

	http2_client_request (&client, 1, "POST", "/pieces/sum", NULL, 0, false);

	// the client does not wait for a window: the one of the cerver is open if the padding went back
	for (unsigned int index = 0; index < SERVER_TEST_PADDED_FRAMES; index++) {
		const bool last = (index == (SERVER_TEST_PADDED_FRAMES - 1));

		http2_client_send_frame (
			&client, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED | (last ? HTTP2_FRAME_FLAG_END_STREAM : 0), 1,
			payload, sizeof (payload)
		);
	}

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);

	const size_t size = (size_t) SERVER_TEST_PADDED_FRAMES * SERVER_TEST_PADDED_DATA;

	char expected[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	(void) snprintf (
		expected, sizeof (expected), "%zu|%llu|0|0|1", size, (unsigned long long) size * SERVER_TEST_PADDED_BYTE
	);

	server_test_check_body (&response, expected, strlen (expected));

	http2_client_response_end (&response);

	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_check_json (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// the trailers that ended a body are with the handler that read it: the blocks of fields that its client still
// sends for the stream are refused, and nothing of them is added to the ones that the handler reads
static void test_server_trailers_held (void) {

	static const Http2TestField fields[] = { { "x-checksum", "abc123" } };
	static const Http2TestField late[] = { { "x-late", "one" }, { "x-later", "two" }, { "x-latest", "three" } };

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "POST", "/pieces/held", NULL, 0, false);
	http2_client_send_data (&client, 1, server_test_short_body, SERVER_TEST_SHORT_BODY, false);
	http2_client_send_headers (&client, 1, fields, 1, true);

	server_gate_wait_blocked (1);

	// the first one is the error of the stream; the ones after it are of a stream that the cerver reset
	for (unsigned int index = 0; index < SERVER_TEST_HELD_BLOCKS; index++) {
		http2_client_send_headers (&client, 1, late, 3, true);
	}

	http2_client_expect_reset (&client, 1, HTTP2_ERROR_STREAM_CLOSED);

	server_gate_release ();

	server_test_check_json (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// starts a request whose handler reads its body by pieces and sends a part of the body: the handler reads it and
// waits for the rest
static void server_test_body_wait (Http2TestClient *client, const u32 stream_id, const unsigned int reading) {

	http2_client_request (client, stream_id, "POST", "/pieces/sum", NULL, 0, false);
	http2_client_send_data (client, stream_id, server_test_short_body, SERVER_TEST_SHORT_BODY, false);

	test_check_unsigned_eq (test_wait_counter (&server_pieces_reading, reading, TEST_WAIT_SECONDS), reading, NULL);

}

// the handler of a request waits for the bytes of its body, and its client resets the stream, or closes its
// connection, or the cerver stops: each time the read ends with an error and the handler is done, the connection
// of a stream that was reset goes on, and the cerver that stops ends once the read gave up
static void test_server_body_interrupted (void) {

	ServerTest *server = server_test_start (NULL);
	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_pieces_reading, 0, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_body_wait (&client, 1, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	test_check_unsigned_eq (test_wait_counter (&server_pieces_failed, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_check_json (&client, 3);

	server_test_body_wait (&client, 5, 2);
	http2_client_close (&client);
	test_check_unsigned_eq (test_wait_counter (&server_pieces_failed, 2, TEST_WAIT_SECONDS), 2, NULL);

	server_test_stop (server);

	// a cerver that stops drains: the read goes on until the time of the request ends, and the cerver ends after it
	server = server_test_create (NULL, NULL);
	http_cerver_set_request_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_QUEUE_TIMEOUT));
	server_test_run (server);

	http2_client_connect (&client, server->port);

	server_test_body_wait (&client, 1, 3);
	server_test_end (server);
	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), 3, NULL);

	http2_client_close (&client);
	server_test_check_fds (server);

}

static ServerTest *server_test_drain_start (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_drain_timeout (server->cerver, SERVER_TEST_DRAIN_TIMEOUT);
	server_test_run (server);

	return server;

}

// stops a cerver whose handler waits for a body: the handler had the time of the drain, and not the one of a
// request, that is much longer
static void server_test_drain_end (ServerTest *server, const unsigned int failed) {

	const double start = test_wait_now ();
	server_test_end (server);
	const double elapsed = test_wait_now () - start;

	if ((elapsed < SERVER_TEST_DRAIN_TIMEOUT) || (elapsed >= SERVER_TEST_DRAIN_LIMIT)) {
		(void) fprintf (stderr, "the cerver ended after %.3f seconds\n", elapsed);
	}

	test_check (elapsed >= SERVER_TEST_DRAIN_TIMEOUT, "the cerver did not give the time of its drain to a body");
	test_check (elapsed < SERVER_TEST_DRAIN_LIMIT, "the cerver waited for a body after the time of its drain");

	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), failed, NULL);

}

// a cerver that stops gives the time of its drain to the body that a handler waits for, over HTTP/2 and over
// HTTP/1.1; when it is over the read fails and the cerver ends, without the time of a request
static void test_server_body_drain (void) {

	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_pieces_reading, 0, __ATOMIC_SEQ_CST);

	ServerTest *server = server_test_drain_start ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_body_wait (&client, 1, 1);

	server_test_drain_end (server, 1);

	http2_client_close (&client);
	server_test_check_fds (server);

	server = server_test_drain_start ();

	const int fd = raw_connect (server->port);
	raw_send (fd, server_test_http1_unfinished, strlen (server_test_http1_unfinished));
	test_check_unsigned_eq (test_wait_counter (&server_pieces_reading, 2, TEST_WAIT_SECONDS), 2, NULL);

	server_test_drain_end (server, 2);

	(void) close (fd);
	server_test_check_fds (server);

	// and the handler of a response that waits for the window of its stream, that its client does not open
	server = server_test_drain_start ();

	server_test_cut_connect (&client, server);
	server_test_cut_request (&client, 1, server_test_cut_paths[0]);

	server_test_drain_end (server, 2);

	http2_client_close (&client);
	server_test_check_fds (server);

}

// reads what a server of HTTP/1.1 sends, after what the buffer already has, until the buffer has a text (NULL
// waits for the end of the connection) or the time of the test ends
// returns true when the text arrived, or the connection ended when no text is waited for
static bool server_test_http1_receive (const int fd, char *buffer, size_t *used, const char *text) {

	const double deadline = test_wait_now () + ((double) HTTP2_TEST_CLIENT_TIMEOUT / SERVER_TEST_MILLISECONDS_PER_SECOND);

	bool found = text && strstr (buffer, text);
	bool ended = false;

	while (!found && !ended && (*used < (SERVER_TEST_HTTP1_SIZE - 1)) && (test_wait_now () < deadline)) {
		struct pollfd descriptor = { fd, POLLIN, 0 };
		if (poll (&descriptor, 1, (int) HTTP2_TEST_CLIENT_QUIET) != 1) continue;

		const ssize_t received = recv (fd, buffer + *used, SERVER_TEST_HTTP1_SIZE - 1 - *used, 0);
		if (received <= 0) ended = true;

		else {
			*used += (size_t) received;
			buffer[*used] = '\0';

			found = text && strstr (buffer, text);
		}
	}

	return text ? found : ended;

}

// the times that a text is in another one
static unsigned int server_test_count (const char *text, const char *wanted) {

	unsigned int count = 0;

	for (const char *found = strstr (text, wanted); found; found = strstr (found + 1, wanted)) count += 1;

	return count;

}

// a body of HTTP/1.1 that arrives after its headers, in pieces: the handler reads it while it arrives, from the
// bytes that came with the headers and from the ones that it receives; with Expect, the client waits for the
// 100 Continue before it sends the body
static void server_test_http1_body_pieces (const u16 port, const bool expect) {

	const struct timespec interval = { 0, SERVER_TEST_RETRY_NANOSECONDS };

	u8 *body = server_test_body (SERVER_TEST_HTTP1_BODY);

	u64 sum = 0;
	for (size_t index = 0; index < SERVER_TEST_HTTP1_BODY; index++) sum += body[index];

	char expected[SERVER_TEST_DESCRIBED_SIZE] = { 0 };
	(void) snprintf (
		expected, sizeof (expected), "%zu|%llu|0|0|1", (size_t) SERVER_TEST_HTTP1_BODY, (unsigned long long) sum
	);

	char head[SERVER_TEST_HTTP1_SIZE] = { 0 };
	(void) snprintf (
		head, sizeof (head), SERVER_TEST_HTTP1_HEAD_FORMAT,
		"/pieces/sum", (size_t) SERVER_TEST_HTTP1_BODY, expect ? server_test_http1_expect : ""
	);

	char buffer[SERVER_TEST_HTTP1_SIZE] = { 0 };
	size_t used = 0;

	const int fd = raw_connect (port);
	raw_send (fd, head, strlen (head));

	if (expect) {
		test_check (
			server_test_http1_receive (fd, buffer, &used, server_test_http1_continue),
			"the 100 Continue did not arrive before the body"
		);
	}

	const size_t piece = SERVER_TEST_HTTP1_BODY / SERVER_TEST_HTTP1_BODY_PIECES;
	for (size_t offset = 0; offset < SERVER_TEST_HTTP1_BODY; offset += piece) {
		const size_t left = SERVER_TEST_HTTP1_BODY - offset;

		raw_send (fd, body + offset, (left < piece) ? left : piece);

		(void) nanosleep (&interval, NULL);
	}

	test_check (server_test_http1_receive (fd, buffer, &used, NULL), "the connection did not end");

	(void) close (fd);

	if (!strstr (buffer, expected)) (void) fprintf (stderr, "the response of HTTP/1.1 was:\n%s\n", buffer);
	test_check_ptr (strstr (buffer, server_test_http1_ok));
	test_check_ptr (strstr (buffer, expected));

	free (body);

}

// sends the bytes of some requests of HTTP/1.1 and reads until their connection ends
static void server_test_http1_exchange (const u16 port, const char *request, char *buffer) {

	size_t used = 0;
	buffer[0] = '\0';

	const int fd = raw_connect (port);
	raw_send (fd, request, strlen (request));

	test_check (server_test_http1_receive (fd, buffer, &used, NULL), "the connection did not end");

	(void) close (fd);

}

// a request whose body is the text of another request gets one response, and the text is never answered
static void server_test_http1_hidden_check (const u16 port, const unsigned int index) {

	char padding[SERVER_TEST_PIECES_LIMIT + 1] = { 0 };
	(void) memset (padding, 'x', server_test_hidden_padding[index]);

	char request[SERVER_TEST_HTTP1_SIZE] = { 0 };
	(void) snprintf (
		request, sizeof (request), SERVER_TEST_HTTP1_HIDDEN_FORMAT,
		server_test_hidden_targets[index], server_test_hidden_fields[index],
		strlen (server_test_http1_hidden) + server_test_hidden_padding[index], server_test_http1_hidden, padding
	);

	char buffer[SERVER_TEST_HTTP1_SIZE];
	server_test_http1_exchange (port, request, buffer);

	const unsigned int responses = server_test_count (buffer, server_test_http1_status);
	if (responses != 1) {
		(void) fprintf (stderr, "the responses to %s were:\n%s\n", server_test_hidden_targets[index], buffer);
	}

	test_check_unsigned_eq (responses, 1, "the body of a request was handled as a request");

}

// the trailers that a request can not have are the error of the read of its handler, that is the only one that
// answers its request
static void server_test_http1_trailers_check (const u16 port) {

	char request[SERVER_TEST_HTTP1_SIZE] = { 0 };
	size_t used = (size_t) snprintf (request, sizeof (request), "%s", SERVER_TEST_HTTP1_TRAILERS_HEAD);

	for (unsigned int index = 0; index < SERVER_TEST_HTTP1_N_TRAILERS; index++) {
		used += (size_t) snprintf (request + used, SERVER_TEST_HTTP1_TRAILER_SIZE, SERVER_TEST_HTTP1_TRAILER_FORMAT, index);
	}

	(void) snprintf (request + used, sizeof (request) - used, "\r\n");

	char buffer[SERVER_TEST_HTTP1_SIZE];
	server_test_http1_exchange (port, request, buffer);

	const unsigned int responses = server_test_count (buffer, server_test_http1_status);
	if (responses != 1) (void) fprintf (stderr, "the responses to the trailers were:\n%s\n", buffer);

	test_check_unsigned_eq (responses, 1, "a request was answered twice");
	test_check_ptr (strstr (buffer, server_test_http1_ok));

}

// the body of a request of HTTP/1.1 read by pieces: one that arrives after its headers, with and without
// Expect; a request that follows it in the same bytes, in the connection that is kept; a chunked one over the
// limit of its endpoint; and a handler that answers before the end of the body, that closes its connection
static void test_server_body_pieces_http1 (void) {

	// a cerver whose connections have a thread only keeps them when it is told to
	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_keep_alive (server->http_cerver, true);
	server_test_run (server);

	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);

	server_test_http1_body_pieces (server->port, false);
	server_test_http1_body_pieces (server->port, true);

	char buffer[SERVER_TEST_HTTP1_SIZE];

	server_test_http1_exchange (server->port, server_test_http1_pipelined, buffer);
	if (server_test_count (buffer, server_test_http1_ok) != 2) (void) fprintf (stderr, "the responses of HTTP/1.1 were:\n%s\n", buffer);
	test_check_unsigned_eq (server_test_count (buffer, server_test_http1_ok), 2, "the request that followed was not answered");
	test_check_ptr (strstr (buffer, server_test_http1_pieces_plain));
	test_check_ptr (strstr (buffer, server_test_json));

	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), 0, NULL);

	// a chunk of 2048 bytes for an endpoint that takes 1000
	char *over = (char *) calloc (SERVER_TEST_HTTP1_SIZE, sizeof (char));
	test_check_ptr (over);

	size_t length = (size_t) snprintf (over, SERVER_TEST_HTTP1_SIZE, "%s%s", server_test_http1_over, server_test_http1_chunk_head);
	(void) memset (over + length, 'v', SERVER_TEST_HTTP1_CHUNK);
	length += SERVER_TEST_HTTP1_CHUNK;
	(void) snprintf (over + length, SERVER_TEST_HTTP1_SIZE - length, "%s", server_test_http1_chunk_end);

	server_test_http1_exchange (server->port, over, buffer);
	test_check_ptr (strstr (buffer, server_test_http1_too_large));
	test_check_unsigned_eq (test_wait_counter (&server_pieces_failed, 1, TEST_WAIT_SECONDS), 1, NULL);

	free (over);

	server_test_http1_exchange (server->port, server_test_http1_first, buffer);
	test_check_ptr (strstr (buffer, server_test_http1_ok));
	test_check_ptr (strstr (buffer, server_test_http1_close));
	test_check_ptr (strstr (buffer, server_test_http1_first_body));

	server_test_http1_exchange (server->port, server_test_http1_invalid, buffer);
	if (!strstr (buffer, server_test_http1_invalid_body)) (void) fprintf (stderr, "the response of HTTP/1.1 was:\n%s\n", buffer);
	test_check_ptr (strstr (buffer, server_test_http1_ok));
	test_check_ptr (strstr (buffer, server_test_http1_invalid_body));

	// a body that its handler did not read is not the request that follows, also when its response is a 304
	char unread[SERVER_TEST_HTTP1_SIZE] = { 0 };
	(void) snprintf (
		unread, sizeof (unread), SERVER_TEST_HTTP1_UNREAD_FORMAT, strlen (server_test_http1_hidden), server_test_http1_hidden
	);

	server_test_http1_exchange (server->port, unread, buffer);
	if (server_test_count (buffer, server_test_http1_status) != 1) (void) fprintf (stderr, "the responses of HTTP/1.1 were:\n%s\n", buffer);
	test_check_ptr (strstr (buffer, server_test_http1_not_modified));
	test_check_unsigned_eq (server_test_count (buffer, server_test_http1_status), 1, "the body of a request was handled as a request");
	test_check (!strstr (buffer, server_test_json), "the body of a request was answered");

	for (unsigned int index = 0; index < SERVER_TEST_N_HIDDEN; index++) server_test_http1_hidden_check (server->port, index);

	server_test_http1_trailers_check (server->port);

	server_test_stop (server);

}

// the handler of an endpoint reads the body of its request by pieces while it arrives: a body larger than the
// window of its stream arrives whole, because what the handler reads goes back to the window; its trailers are
// there after its end; and a body over the limit of its endpoint is answered with a 413 by cerver
static void test_server_body_pieces (void) {

	ServerTest *server = server_test_start (NULL);
	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u8 *body = server_test_body (SERVER_TEST_PIECES_SIZE);

	server_test_check_pieces (&client, 1, body, SERVER_TEST_PIECES_SIZE, false);
	server_test_check_pieces (&client, 3, body, SERVER_TEST_PIECES_SIZE, true);
	server_test_check_pieces (&client, 5, body, SERVER_TEST_SHORT_BODY, false);

	test_check_unsigned_eq (__atomic_load_n (&server_pieces_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_check_json (&client, 7);

	Http2TestResponse response;

	// a client that waits for it gets a 100 Continue, an interim head of its stream, before the response
	static const Http2TestField expect = { "expect", "100-continue" };
	http2_client_request (&client, 9, "POST", "/pieces/sum", &expect, 1, false);
	http2_client_send_data (&client, 9, body, SERVER_TEST_SHORT_BODY, true);

	http2_client_response_init (&response, 9);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check (response.n_recorded > SERVER_TEST_INTERIM_FRAMES, "the response has no interim head");
	test_check_unsigned_eq (response.types[0], HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (response.types[1], HTTP2_FRAME_TYPE_HEADERS, "the 100 Continue did not come before the response");
	http2_client_response_end (&response);

	// over the limit of its endpoint: the handler gets an error and does not answer, cerver does
	http2_client_request (&client, 11, "POST", "/pieces/small", NULL, 0, false);
	http2_client_send_data (&client, 11, body, SERVER_TEST_PIECES_OVER, true);

	http2_client_response_init (&response, 11);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 413, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq (test_wait_counter (&server_pieces_failed, 1, TEST_WAIT_SECONDS), 1, NULL);

	free (body);
	http2_client_close (&client);

	// the body of a request of HTTP/1.1, with its length and in chunks with a trailer
	server_test_check_http1_pieces (server->port, server_test_http1_pieces_length, server_test_http1_pieces_plain);

	server_test_check_http1_pieces (server->port, server_test_http1_pieces_chunked, server_test_http1_pieces_trailer);

	server_test_stop (server);

}

// a body that does not fit in what its connection keeps is answered with a 413, with its head when it says its length:
// the connection goes on, and one of the largest size is handled
static void test_server_buffered_limit (void) {

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SMALL;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u8 body[SERVER_TEST_BUFFERED_SMALL + 1] = { 0 };

	char length[RAW_RESPONSE_SIZE];
	(void) snprintf (length, sizeof (length), "%zu", sizeof (body));
	const Http2TestField field = { "content-length", length };

	http2_client_request (&client, 1, "POST", "/upload", &field, 1, false);
	server_test_check_too_large (&client, 1);

	http2_client_request (&client, 3, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (&client, 3, body, sizeof (body), false);
	server_test_check_too_large (&client, 3);

	Http2TestResponse response;
	http2_client_request (&client, 5, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (&client, 5, body, SERVER_TEST_BUFFERED_SMALL, true);
	http2_client_response_init (&response, 5);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// a body that is complete is released by its handler: over the limit the ones that are not wait for it
static void test_server_buffered_complete (void) {

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SMALL;

	ServerTest *server = server_test_start (&settings);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u8 piece[SERVER_TEST_BUFFERED_PIECE] = { 0 };
	static const u32 running[] = { 1 };

	http2_client_request (&client, 1, "POST", "/upload-queue", NULL, 0, false);
	http2_client_send_data (&client, 1, piece, SERVER_TEST_BUFFERED_SMALL, true);
	server_test_wait_started (1);

	http2_client_request (&client, 3, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (&client, 3, piece, sizeof (piece), false);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "an upload was answered");
	test_check (client.stream_windows[3] < (i64) HTTP2_WINDOW_DEFAULT_SIZE / 2, "a window over the limit was given back");

	server_gate_release ();
	server_test_check_released (&client, running, 1);

	server_uploads_wait_window (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// the oldest body does not arrive in the time of a request: nothing else happens in its connection, and the window that
// it held leaves right away, before the time of the next one ends too
static void test_server_buffered_timeout (void) {

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SMALL;

	ServerTest *server = server_test_create (&settings, NULL);
	http_cerver_set_request_timeout_milliseconds (server->http_cerver, SERVER_TEST_UPLOAD_TIMEOUT);
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u8 piece[SERVER_TEST_BUFFERED_PIECE] = { 0 };

	http2_client_request (&client, 1, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (&client, 1, piece, SERVER_TEST_BUFFERED_SMALL, false);

	test_check (http2_client_quiet (&client, SERVER_TEST_UPLOAD_TIMEOUT / 2), "an upload was answered");

	http2_client_request (&client, 3, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (&client, 3, piece, sizeof (piece), false);

	http2_client_expect_reset (&client, 1, HTTP2_ERROR_CANCEL);
	server_uploads_wait_window (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// a body that its handler reads by pieces is not one that waits in memory: it arrives whole although an older one keeps
// its connection over its limit
static void test_server_buffered_pieces (void) {

	Http2Settings settings;
	http2_settings_init (&settings);
	settings.max_buffered_size = SERVER_TEST_BUFFERED_SMALL;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	u8 *body = server_test_body (SERVER_TEST_PIECES_SIZE);

	http2_client_request (&client, 1, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (&client, 1, body, SERVER_TEST_BUFFERED_SMALL, false);

	server_test_check_pieces (&client, 3, body, SERVER_TEST_PIECES_SIZE, false);

	free (body);
	http2_client_close (&client);
	server_test_stop (server);

}

static unsigned int server_test_count_fields (const Http2TestResponse *response, const char *prefix) {

	unsigned int count = 0;
	for (unsigned int index = 0; index < response->n_fields; index++) {
		if (!strncmp (response->names[index], prefix, strlen (prefix))) count += 1;
	}

	return count;

}

static void server_test_wait_gone_started (const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (&server_gone_started, expected, TEST_WAIT_SECONDS), expected, NULL);

}

static void server_test_wait_gone_seen (const unsigned int expected) {

	test_check_unsigned_eq (
		test_wait_counter (&server_gone_seen, expected, TEST_WAIT_SECONDS), expected, "the handler did not see its client leave"
	);

}

// a response that its handler aborts fails once, and only its stream ends
static void test_server_stream_aborted (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	server_counters_reset ();
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	const size_t n_failed = CERVER_STATS_GET (server->http_cerver->n_failed_responses);

	// only the stream is reset, the connection goes on
	Http2TestResponse response;
	for (u32 idx = 0; idx < 2; idx++) {
		http2_client_get (&client, (idx * 4) + 1, "/aborted", &response);
		test_check_true (response.reset);
		test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_INTERNAL_ERROR, NULL);
		http2_client_response_end (&response);

		http2_client_get (&client, (idx * 4) + 3, "/compiled", &response);
		test_check_unsigned_eq (response.status, 200, NULL);
		test_check_false (response.reset);
		http2_client_response_end (&response);
	}

	test_check_unsigned_eq (CERVER_STATS_GET (server->http_cerver->n_failed_responses), n_failed + 2, NULL);

	// its client reset the stream first
	http2_client_request (&client, 9, "GET", "/left", NULL, 0, true);
	server_test_wait_gone_started (1);

	http2_client_response_init (&response, 9);
	http2_client_head (&client, &response);
	http2_client_response_end (&response);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 9, HTTP2_ERROR_CANCEL);
	server_test_wait_gone_seen (1);

	http2_client_get (&client, 11, "/compiled", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	test_check_unsigned_eq (CERVER_STATS_GET (server->http_cerver->n_failed_responses), n_failed + 3, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// each stream is a request for the limiters, and a rejected one does not end its connection
static void test_server_limiter (void) {

	ServerTest *server = server_test_create (NULL, NULL);

	HttpLimiter *rate = http_cerver_limiter_create (server->http_cerver, "rate");
	test_check_ptr (rate);
	http_limiter_set_rate (rate, 1, SERVER_TEST_LIMITER_HOUR, 2);
	http_limiter_set_max_concurrent (rate, 1);
	http_cerver_set_limiter (server->http_cerver, rate);

	server_counters_reset ();
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	for (u32 idx = 0; idx < 4; idx++) {
		http2_client_get (&client, (idx * 2) + 1, "/compiled", &response);
		test_check_unsigned_eq (response.status, (idx < 2) ? 200 : 429, NULL);
		if (idx > 1) test_check_str_eq (http2_client_response_field (&response, "retry-after"), "3600", NULL);
		http2_client_response_end (&response);

		test_wait_until (!__atomic_load_n (&rate->n_concurrent, __ATOMIC_SEQ_CST));
	}

	test_check_unsigned_eq (CERVER_STATS_GET (rate->n_limited), 2, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (rate->n_saturated), 0, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

static void server_test_limiter_wait (const HttpLimiter *limiter, const size_t expected) {

	const double start = test_wait_now ();
	while (
		(__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST) != expected)
		&& ((test_wait_now () - start) < SERVER_TEST_LIMITER_TIMEOUT)
	) {
		(void) usleep (SERVER_TEST_LIMITER_WAIT);
	}

	test_check_unsigned_eq (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST), expected, NULL);

}

// the streams of a connection take their places one by one, and the ones that their client resets give them back once
static void test_server_limiter_streams (void) {

	ServerTest *server = server_test_create (NULL, NULL);

	HttpLimiter *places = http_cerver_limiter_create (server->http_cerver, "places");
	test_check_ptr (places);
	http_limiter_set_max_concurrent (places, 1);
	http_cerver_set_limiter (server->http_cerver, places);

	server_counters_reset ();
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	// a request without a place is answered while the handler of the other one runs
	http2_client_request (&client, 1, "GET", "/gone", NULL, 0, true);
	server_test_wait_gone_started (1);
	server_test_limiter_wait (places, 1);

	Http2TestResponse response;
	http2_client_get (&client, 3, "/compiled", &response);
	test_check_unsigned_eq (response.status, 503, NULL);
	test_check_str_eq (http2_client_response_field (&response, "retry-after"), "1", NULL);
	http2_client_response_end (&response);
	server_test_limiter_wait (places, 1);

	// the place is given back when the handler of the reset stream returns
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	server_test_wait_gone_seen (1);
	server_test_limiter_wait (places, 0);

	http2_client_get (&client, 5, "/compiled", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);
	server_test_limiter_wait (places, 0);

	// a request takes its place when its body is complete, so this one leaves it to another
	http2_client_request (&client, 7, "POST", "/echo", NULL, 0, false);
	http2_client_get (&client, 9, "/compiled", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 7, HTTP2_ERROR_CANCEL);
	server_test_limiter_wait (places, 0);

	// also when the connection ends with its request
	http2_client_request (&client, 11, "GET", "/gone", NULL, 0, true);
	server_test_wait_gone_started (2);
	server_test_limiter_wait (places, 1);
	http2_client_close (&client);
	server_test_limiter_wait (places, 0);

	test_check_unsigned_eq (CERVER_STATS_GET (places->n_saturated), 1, NULL);

	server_test_stop (server);

}

// a cerver that lets its responses have more headers sends them all, and its default header only once
static void test_server_wide_headers (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_max_response_headers_size (server->http_cerver, SERVER_TEST_WIDE_LIMIT);
	test_check_unsigned_eq (http_cerver_add_responses_header_with_name (server->http_cerver, "x-default", "1"), 0, NULL);
	server_counters_reset ();
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/wide", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (server_test_count_fields (&response, SERVER_TEST_WIDE_NAME), SERVER_TEST_WIDE_FIELDS, NULL);
	test_check_unsigned_eq (server_test_count_fields (&response, "content-type"), 1, NULL);
	server_test_check_body (&response, server_test_json, strlen (server_test_json));
	http2_client_response_end (&response);

	http2_client_get (&client, 3, "/trailers-wide", &response);
	test_check_false (response.reset);
	test_check_unsigned_eq (server_test_count_fields (&response, SERVER_TEST_WIDE_NAME), SERVER_TEST_WIDE_FIELDS, NULL);
	server_test_check_body (&response, server_test_streamed, strlen (server_test_streamed));
	http2_client_response_end (&response);

	// a response that was compiled before it is sent
	http2_client_get (&client, 5, "/compiled", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (server_test_count_fields (&response, "x-default"), 1, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	test_check_unsigned_eq (__atomic_load_n (&server_trailers_failed, __ATOMIC_SEQ_CST), 0, NULL);
	server_test_stop (server);

}

// the trailers of a stream over HTTP/2 and over HTTP/1.1, and the ends without them
static void test_server_trailers (void) {

	ServerTest *server = server_test_start (NULL);
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/trailers", &response);
	server_test_check_trailers (&response);
	http2_client_response_end (&response);

	server_test_check_plain_end (&client, 3, "/trailers-null");
	server_test_check_plain_end (&client, 5, "/trailers-empty");

	// the dynamic table of the server took the trailers: the second time they come from it
	http2_client_get (&client, 7, "/trailers", &response);
	server_test_check_trailers (&response);
	http2_client_response_end (&response);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	http2_client_close (&client);

	server_test_check_http1_chunked (server->port, server_test_http1_trailers, server_test_chunked_trailers);
	server_test_check_http1_chunked (server->port, server_test_http1_no_trailers, server_test_chunked_plain);

	test_check_unsigned_eq (__atomic_load_n (&server_trailers_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

#pragma endregion

#pragma region gone

// a handler of HTTP/2 sees its client gone when its stream is reset, while another stream of the same connection
// that runs at the same time does not; and when the client closes the whole connection
static void test_server_client_gone (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/gone", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/watch", NULL, 0, true);
	server_test_wait_gone_started (2);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
	server_test_wait_gone_seen (1);

	server_gate_release ();

	// nothing arrives for the stream that was reset: any frame of it fails the collect
	Http2TestResponse response;
	http2_client_response_init (&response, 3);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the watched response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, server_test_released, strlen (server_test_released));
	http2_client_response_end (&response);

	test_check_unsigned_eq (__atomic_load_n (&server_watch_gone, __ATOMIC_SEQ_CST), 0, "a stream whose client stayed saw it gone");
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	http2_client_close (&client);

	// the client closes the whole connection while the handler looks at it
	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "GET", "/gone", NULL, 0, true);
	server_test_wait_gone_started (3);

	http2_client_close (&client);
	server_test_wait_gone_seen (2);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);

	server_test_stop (server);

}

#pragma endregion

#pragma region errors

// what a client sends to make an error of the connection
typedef void (*ServerTestSender) (Http2TestClient *client);

typedef struct ServerTestConnectionError {

	const char *name;

	// the client exchanged the settings before it sends
	bool started;

	ServerTestSender sender;
	u32 error;

} ServerTestConnectionError;

static void server_test_send_ping_first (Http2TestClient *client) {

	http2_client_send_raw (client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);

}

static void server_test_send_odd_settings (Http2TestClient *client) {

	static const u8 payload[HTTP2_FRAME_SETTING_SIZE + 1] = { 0 };

	http2_client_send_raw (client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, payload, sizeof (payload));

}

static void server_test_send_one_setting (Http2TestClient *client, const u16 id, const u32 value) {

	http2_client_send_raw (client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (client, &id, &value, 1);

}

static void server_test_send_push_setting (Http2TestClient *client) {

	server_test_send_one_setting (client, HTTP2_SETTING_ENABLE_PUSH, 2);

}

static void server_test_send_priorities_setting (Http2TestClient *client) {

	server_test_send_one_setting (client, HTTP2_SETTING_NO_RFC7540_PRIORITIES, 2);

}

static void server_test_send_large_window_setting (Http2TestClient *client) {

	server_test_send_one_setting (client, HTTP2_SETTING_INITIAL_WINDOW_SIZE, ((u32) HTTP2_WINDOW_MAX_SIZE) + 1);

}

static void server_test_send_small_frame_setting (Http2TestClient *client) {

	server_test_send_one_setting (client, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_DEFAULT_MAX_SIZE - 1);

}

static void server_test_send_window_overflow (Http2TestClient *client) {

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_MAX_SIZE);

}

static void server_test_send_empty_update (Http2TestClient *client) {

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0);

}

static void server_test_send_large_frame (Http2TestClient *client) {

	u8 *payload = (u8 *) calloc (1, HTTP2_FRAME_DEFAULT_MAX_SIZE + 1);
	test_check_ptr (payload);

	http2_client_request (client, 1, "POST", "/echo", NULL, 0, false);
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_DATA, 0, 1, payload, HTTP2_FRAME_DEFAULT_MAX_SIZE + 1);

	free (payload);

}

static void server_test_send_connection_data (Http2TestClient *client) {

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, 0, server_test_short_body, SERVER_TEST_SHORT_BODY);

}

static void server_test_send_even_stream (Http2TestClient *client) {

	http2_client_request (client, 2, "GET", "/json", NULL, 0, true);

}

static void server_test_send_closed_stream (Http2TestClient *client) {

	server_test_check_json (client, 1);
	http2_client_request (client, 1, "GET", "/json", NULL, 0, true);

}

static void server_test_send_invalid_index (Http2TestClient *client) {

	static const u8 block[] = { SERVER_TEST_INVALID_INDEX };

	http2_client_send_frame (
		client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM, 1, block, sizeof (block)
	);

}

static void server_test_send_push_promise (Http2TestClient *client) {

	u8 payload[HTTP2_FRAME_WORD_SIZE];
	http2_frame_word_write (payload, 2);

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PUSH_PROMISE, HTTP2_FRAME_FLAG_END_HEADERS, 1, payload, sizeof (payload));

}

static const ServerTestConnectionError server_test_connection_errors[] = {
	{ "first frame not SETTINGS", false, server_test_send_ping_first, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "SETTINGS of 7 bytes", false, server_test_send_odd_settings, HTTP2_ERROR_FRAME_SIZE_ERROR },
	{ "SETTINGS_ENABLE_PUSH of 2", false, server_test_send_push_setting, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "SETTINGS_NO_RFC7540_PRIORITIES of 2", false, server_test_send_priorities_setting, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "SETTINGS_INITIAL_WINDOW_SIZE over 2^31 - 1", false, server_test_send_large_window_setting, HTTP2_ERROR_FLOW_CONTROL_ERROR },
	{ "SETTINGS_MAX_FRAME_SIZE under 2^14", false, server_test_send_small_frame_setting, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "WINDOW_UPDATE of 0 on stream 0", true, server_test_send_empty_update, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "WINDOW_UPDATE over 2^31 - 1 on stream 0", true, server_test_send_window_overflow, HTTP2_ERROR_FLOW_CONTROL_ERROR },
	{ "a frame over the max frame size", true, server_test_send_large_frame, HTTP2_ERROR_FRAME_SIZE_ERROR },
	{ "DATA on stream 0", true, server_test_send_connection_data, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "an even stream", true, server_test_send_even_stream, HTTP2_ERROR_PROTOCOL_ERROR },
	{ "HEADERS on a closed stream", true, server_test_send_closed_stream, HTTP2_ERROR_STREAM_CLOSED },
	{ "an index out of the tables", true, server_test_send_invalid_index, HTTP2_ERROR_COMPRESSION_ERROR },
	{ "PUSH_PROMISE from the client", true, server_test_send_push_promise, HTTP2_ERROR_PROTOCOL_ERROR }
};

#define SERVER_TEST_N_CONNECTION_ERRORS		(sizeof (server_test_connection_errors) / sizeof (server_test_connection_errors[0]))

static void server_test_connection_error (const u16 port, const ServerTestConnectionError *error) {

	(void) printf ("\t\t%s\n", error->name);

	Http2TestClient client;
	http2_client_open (&client, port);

	if (error->started) http2_client_start (&client, NULL, NULL, 0);

	error->sender (&client);

	if (!error->started) http2_client_skip_settings (&client);

	http2_client_expect_goaway (&client, error->error);
	http2_client_close (&client);

}

// a stream lower than one that was opened: RFC 9113 section 5.1.1 asks for a PROTOCOL_ERROR
static void server_test_lower_stream (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	server_test_check_json (&client, 5);
	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);

	// a stream below the last one that was never opened is not a closed one (RFC 9113 section 5.1.1)
	test_check_unsigned_eq (
		http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_PROTOCOL_ERROR, NULL
	);

	http2_client_frame_delete (&frame);
	test_check (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT), "the server did not end the connection");
	http2_client_close (&client);

}

// a preface that is not the one of HTTP/2 is a request of HTTP/1.1, that is not valid
static void server_test_plain_bad_preface (const u16 port) {

	const int fd = raw_connect (port);

	char reply[RAW_RESPONSE_SIZE];
	const int status = raw_request (fd, server_test_bad_preface, strlen (server_test_bad_preface), reply);
	(void) printf ("\t\ta bad preface without TLS got the status %d\n", status);
	test_check (status != 200, "a bad preface was served");

	(void) close (fd);

}

// each error of the connection is a GOAWAY with its code, and the end of the connection
static void test_server_connection_errors (void) {

	ServerTest *server = server_test_start (NULL);

	for (unsigned int index = 0; index < SERVER_TEST_N_CONNECTION_ERRORS; index++) {
		server_test_connection_error (server->port, &server_test_connection_errors[index]);
	}

	server_test_lower_stream (server->port);
	server_test_plain_bad_preface (server->port);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check (server_test_stats (server).n_connection_errors >= SERVER_TEST_N_CONNECTION_ERRORS, "the errors were not counted");

	server_test_stop (server);

}

// PING, the frames that are ignored, and the priorities that depend on themselves
static void test_server_control (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
	test_check_unsigned_eq (frame.header.stream_id, 0, NULL);
	test_check_unsigned_eq (frame.header.length, HTTP2_FRAME_PING_SIZE, NULL);
	test_check (!memcmp (frame.payload, server_test_ping_payload, HTTP2_FRAME_PING_SIZE), "the payload of the PING ACK is not the one of the PING");
	http2_client_frame_delete (&frame);

	// an unknown type, a PRIORITY and a PRIORITY_UPDATE get nothing: the next frame is the ACK of the next PING
	u8 unknown[SERVER_TEST_UNKNOWN_SIZE] = { 0 };
	http2_client_send_frame (&client, SERVER_TEST_UNKNOWN_TYPE, 0, 0, unknown, SERVER_TEST_UNKNOWN_SIZE);
	http2_client_send_frame (&client, SERVER_TEST_UNKNOWN_TYPE, 0, 1, unknown, SERVER_TEST_UNKNOWN_SIZE);

	u8 priority[HTTP2_FRAME_PRIORITY_SIZE];
	http2_frame_word_write (priority, 0);
	priority[HTTP2_FRAME_WORD_SIZE] = SERVER_TEST_PRIORITY_WEIGHT;
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PRIORITY, 0, 3, priority, HTTP2_FRAME_PRIORITY_SIZE);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PRIORITY_UPDATE, 0, 0, server_test_priority_update, sizeof (server_test_priority_update));

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_PING, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
	http2_client_frame_delete (&frame);

	// a PRIORITY that depends on its own stream
	http2_frame_word_write (priority, 5);
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PRIORITY, 0, 5, priority, HTTP2_FRAME_PRIORITY_SIZE);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_PROTOCOL_ERROR);

	// the HEADERS of a request whose priority depends on its own stream
	static const Http2TestField fields[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/json" }, { ":authority", "localhost" }
	};

	size_t size = 0;
	const u8 *block = http2_client_block (&client, fields, 4, &size);

	u8 *payload = (u8 *) malloc (HTTP2_FRAME_PRIORITY_SIZE + size);
	test_check_ptr (payload);
	http2_frame_word_write (payload, 7);
	payload[HTTP2_FRAME_WORD_SIZE] = SERVER_TEST_PRIORITY_WEIGHT;
	(void) memcpy (payload + HTTP2_FRAME_PRIORITY_SIZE, block, size);

	http2_client_send_frame (
		&client, HTTP2_FRAME_TYPE_HEADERS,
		HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM | HTTP2_FRAME_FLAG_PRIORITY,
		7, payload, HTTP2_FRAME_PRIORITY_SIZE + size
	);

	http2_client_expect_reset (&client, 7, HTTP2_ERROR_PROTOCOL_ERROR);
	free (payload);

	// a WINDOW_UPDATE of an open stream over 2^31 - 1, and one of 0: errors of the stream
	http2_client_request (&client, 9, "POST", "/echo", NULL, 0, false);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 9, HTTP2_WINDOW_MAX_SIZE);
	http2_client_expect_reset (&client, 9, HTTP2_ERROR_FLOW_CONTROL_ERROR);

	http2_client_request (&client, 11, "POST", "/echo", NULL, 0, false);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 11, 0);
	http2_client_expect_reset (&client, 11, HTTP2_ERROR_PROTOCOL_ERROR);

	server_test_check_json (&client, 13);

	http2_client_close (&client);
	server_test_stop (server);

}

// reads the ACK frames of a flood until its GOAWAY
// returns the ACK frames that arrived
static unsigned int server_test_flood_acks (Http2TestClient *client, const u8 type) {

	unsigned int acks = 0;

	Http2TestFrame frame;
	http2_client_expect (client, &frame);
	while (frame.header.type == type) {
		test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
		acks += 1;

		http2_client_frame_delete (&frame);
		http2_client_expect (client, &frame);
	}

	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL);
	http2_client_frame_delete (&frame);

	test_check (http2_client_wait_end (client, HTTP2_TEST_CLIENT_TIMEOUT), "the server did not end the connection");

	return acks;

}

static void server_test_reset_flood (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	for (unsigned int index = 0; index <= SERVER_TEST_MAX_RESETS; index++) {
		const u32 stream_id = (2 * index) + 1;
		http2_client_request (&client, stream_id, "POST", "/echo", NULL, 0, false);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);
	http2_client_close (&client);

}

static void server_test_ping_flood (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	for (unsigned int index = 0; index < SERVER_TEST_FLOOD; index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);
	}

	test_check_unsigned_eq (server_test_flood_acks (&client, HTTP2_FRAME_TYPE_PING), SERVER_TEST_FLOOD_PINGS, NULL);
	http2_client_close (&client);

}

static void server_test_empty_data_flood (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	http2_client_request (&client, 1, "POST", "/echo", NULL, 0, false);
	for (unsigned int index = 0; index < SERVER_TEST_FLOOD; index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 1, NULL, 0);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);
	http2_client_close (&client);

}

static void server_test_settings_flood (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	for (unsigned int index = 0; index < SERVER_TEST_FLOOD; index++) http2_client_send_settings (&client, NULL, NULL, 0);

	// the client counts the ACK of its settings by itself, they do not reach the loop
	test_check_unsigned_eq (server_test_flood_acks (&client, HTTP2_FRAME_TYPE_SETTINGS), 0, NULL);
	test_check_unsigned_eq (client.n_settings_acks, SERVER_TEST_FLOOD_SETTINGS, NULL);
	http2_client_close (&client);

}

// the frames that ask for nothing are counted too: no answer comes before the GOAWAY
static void server_test_silent_flood (
	const u16 port, const u8 type, const u8 flags, const void *payload, const size_t length, const unsigned int count
) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	for (unsigned int index = 0; index < count; index++) {
		http2_client_send_frame (&client, type, flags, 0, payload, length);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);
	http2_client_close (&client);

}

static void server_test_silent_floods (const u16 port) {

	u8 increment[HTTP2_FRAME_WORD_SIZE];
	http2_frame_word_write (increment, 1);

	server_test_silent_flood (
		port, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, increment, sizeof (increment), SERVER_TEST_UPDATES_GRACE + SERVER_TEST_FLOOD
	);
	server_test_silent_flood (
		port, SERVER_TEST_UNKNOWN_TYPE, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE, SERVER_TEST_FLOOD
	);
	server_test_silent_flood (port, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, NULL, 0, SERVER_TEST_FLOOD);
	server_test_silent_flood (
		port, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, server_test_ping_payload, HTTP2_FRAME_PING_SIZE, SERVER_TEST_FLOOD
	);

}

// a client that gives back the window of each small DATA is not an attack
static void server_test_small_updates (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);
	client.auto_window = true;

	for (unsigned int index = 0; index < SERVER_TEST_SMALL_RESPONSES; index++) {
		server_test_check_json (&client, (2 * index) + 1);
	}

	http2_client_close (&client);

}

// the fragments of a header block that never ends
static void server_test_block_flood (const u16 port) {

	u8 *fragment = (u8 *) calloc (1, SERVER_TEST_FRAGMENT_SIZE);
	test_check_ptr (fragment);

	Http2TestClient client;
	http2_client_connect (&client, port);

	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_STREAM, 1, fragment, SERVER_TEST_FRAGMENT_SIZE);
	for (unsigned int index = 0; index < SERVER_TEST_ABUSE_FRAGMENTS; index++) {
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_CONTINUATION, 0, 1, fragment, SERVER_TEST_FRAGMENT_SIZE);
	}

	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);
	http2_client_close (&client);

	free (fragment);

}

// a client that never acknowledges the settings of the server
static void server_test_silent_settings (const u16 port) {

	Http2TestClient client;
	http2_client_open (&client, port);

	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_skip_settings (&client);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_SETTINGS, NULL);
	test_check_unsigned_eq (frame.header.flags, HTTP2_FRAME_FLAG_ACK, NULL);
	http2_client_frame_delete (&frame);

	http2_client_expect_goaway (&client, HTTP2_ERROR_SETTINGS_TIMEOUT);
	http2_client_close (&client);

}

// the attacks end their connections with ENHANCE_YOUR_CALM, and a silent client with SETTINGS_TIMEOUT
static void test_server_defenses (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_resets = SERVER_TEST_MAX_RESETS;
	settings.max_control_frames = SERVER_TEST_MAX_CONTROL;
	settings.max_header_list_size = SERVER_TEST_MAX_LIST;
	settings.settings_timeout = SERVER_TEST_SETTINGS_TIMEOUT;

	ServerTest *server = server_test_start (&settings);

	server_test_reset_flood (server->port);
	server_test_ping_flood (server->port);
	server_test_empty_data_flood (server->port);
	server_test_settings_flood (server->port);
	server_test_block_flood (server->port);
	server_test_silent_floods (server->port);
	server_test_small_updates (server->port);
	server_test_silent_settings (server->port);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check (server_test_stats (server).n_abuse_connections >= 9, "the attacks were not counted");

	server_test_stop (server);

}

// the shutdown with an idle connection, and with a stream whose handler runs
static void test_server_shutdown (void) {

	ServerTest *server = server_test_start_single ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, server), 0, NULL);

	http2_client_expect_goaway (&client, HTTP2_ERROR_NO_ERROR);
	test_check_unsigned_eq (client.goaway_last_stream, 0, NULL);

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);
	http2_client_close (&client);
	server_test_check_fds (server);

	server = server_test_start_single ();
	server_gate_reset ();

	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (1);

	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, server), 0, NULL);

	// the GOAWAY arrives while the stream runs: it keeps the stream that the connection took
	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload) & HTTP2_STREAM_ID_MAX, 1, NULL);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_NO_ERROR, NULL);
	http2_client_frame_delete (&frame);

	server_gate_release ();

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the blocked response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	server_test_check_body (&response, server_test_released, strlen (server_test_released));
	http2_client_response_end (&response);

	test_check (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not end");
	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_block_sent, __ATOMIC_SEQ_CST), 1, NULL);

	http2_client_close (&client);
	server_test_check_fds (server);

}

static void server_test_check_start_fails (Cerver *cerver) {

	test_check_unsigned_eq (cerver_start (cerver), 1, NULL);
	(void) cerver_teardown (cerver);

}

static TlsSettings *server_test_tls_settings (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL);

	return settings;

}

static RawTls *server_test_tls_connect (const u16 port, const TestCertificates *certificates, const unsigned char *alpn, const unsigned int alpn_size) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;
	options.alpn = alpn;
	options.alpn_size = alpn_size;

	RawTls *raw = raw_tls_connect (port, &options);
	test_check (raw->connected, "the handshake failed");

	return raw;

}

// a request of HTTP/1.1 whose body arrives whole in one record of TLS, to a handler that reads it by pieces: the
// bytes that follow the first piece are with the socket, not in its descriptor, and no read waits for them
static void server_test_tls_pieces (RawTls *raw) {

	char request[SERVER_TEST_TLS_REQUEST_SIZE] = { 0 };

	const int head = snprintf (request, sizeof (request), SERVER_TEST_TLS_HEAD_FORMAT, SERVER_TEST_TLS_BODY_SIZE);
	test_check (head > 0, "snprintf () failed");
	(void) memset (request + head, SERVER_TEST_TLS_BODY_BYTE, SERVER_TEST_TLS_BODY_SIZE);

	const double start = test_wait_now ();
	test_check_unsigned_eq (raw_tls_request (raw, request, NULL, 0), 200, NULL);
	const double elapsed = test_wait_now () - start;

	if (elapsed >= SERVER_TEST_TLS_SECONDS) (void) fprintf (stderr, "the body was read in %.3f seconds\n", elapsed);
	test_check (elapsed < SERVER_TEST_TLS_SECONDS, "a read waited for bytes that the socket already had");

}

static unsigned int server_unread_released = 0;

// the data of a cerver is only released when it was drained
static void server_unread_release (void *released_ptr) {

	(void) __atomic_add_fetch ((unsigned int *) released_ptr, 1, __ATOMIC_SEQ_CST);

}

// a cerver that stops ends the connection of a client that has open windows and does not read, although the time of
// its sends is longer than the drain and its grace; the client can also ask for new keys of TLS after the socket fills
static void server_test_drain_unread (
	const TestCertificates *certificates, const char *path, const bool ktls, const bool update
) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 open[] = { SERVER_TEST_STUCK_WINDOW };

	TlsSettings *settings = certificates ? server_test_tls_settings (certificates) : NULL;
	if (settings) tls_settings_set_ktls (settings, ktls);

	ServerTest *server = server_test_create (NULL, settings);
	http_cerver_set_custom_data (server->http_cerver, &server_unread_released);
	http_cerver_set_delete_custom_data (server->http_cerver, server_unread_release);
	cerver_set_drain_timeout (server->cerver, SERVER_TEST_DRAIN_TIMEOUT);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_UNREAD_SEND_TIMEOUT));
	server_test_run (server);

	Http2TestClient client;
	if (certificates) {
		http2_client_open_tls (&client, server_test_tls_connect (
			server->port, certificates, server_test_alpn_both, sizeof (server_test_alpn_both)
		));
	}

	else http2_client_open (&client, server->port);

	http2_client_start (&client, ids, open, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);

	for (unsigned int index = 0; index < SERVER_TEST_STUCK_STREAMS; index++) {
		http2_client_request (&client, (2 * index) + 1, "GET", path, NULL, 0, true);
	}

	// the socket fills
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_TEST_UNREAD_PAUSE) * SERVER_TEST_MICROSECONDS));

	if (certificates) {
		TlsStats stats;
		test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
		test_check_true ((stats.ktls_send > 0) == ktls);
	}

	if (update) {
		test_check_int_eq (SSL_key_update (client.tls->ssl, SSL_KEY_UPDATE_REQUESTED), 1, NULL);
		test_check_int_eq (SSL_do_handshake (client.tls->ssl), 1, NULL);
		(void) usleep ((useconds_t) (test_milliseconds (SERVER_TEST_UNREAD_PAUSE) * SERVER_TEST_MICROSECONDS));
	}
	test_check_unsigned_eq (server_test_stats (server).n_active_connections, 1, NULL);

	const unsigned int released = __atomic_load_n (&server_unread_released, __ATOMIC_SEQ_CST);
	server_test_end (server);
	test_check_unsigned_eq (
		__atomic_load_n (&server_unread_released, __ATOMIC_SEQ_CST), released + 1,
		"the cerver was not drained: it still sends to a client that does not read"
	);

	http2_client_close (&client);
	server_test_check_fds (server);

}

// a response without an end does not keep a cerver that stops, although its client reads all of it: its stream is reset
static void test_server_drain_endless (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_custom_data (server->http_cerver, &server_unread_released);
	http_cerver_set_delete_custom_data (server->http_cerver, server_unread_release);
	cerver_set_drain_timeout (server->cerver, SERVER_TEST_DRAIN_TIMEOUT);
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "GET", "/endless", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));

	const unsigned int released = __atomic_load_n (&server_unread_released, __ATOMIC_SEQ_CST);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_stopper, server), 0, NULL);

	// the client knows that the body is not complete
	u32 error = HTTP2_ERROR_NO_ERROR;
	Http2TestFrame frame;
	while ((error == HTTP2_ERROR_NO_ERROR) && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_RST_STREAM) error = http2_frame_word_read (frame.payload);
		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (error, HTTP2_ERROR_INTERNAL_ERROR, NULL);

	(void) http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (
		__atomic_load_n (&server_unread_released, __ATOMIC_SEQ_CST), released + 1,
		"the cerver was not drained: a handler still sends a response that never ends"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);
	server_test_check_fds (server);

}

// a client with open windows
static void server_test_unread_open (
	Http2TestClient *client, const ServerTest *server, const TestCertificates *certificates
) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 open[] = { SERVER_TEST_STUCK_WINDOW };

	http2_client_open_tls (client, server_test_tls_connect (
		server->port, certificates, server_test_alpn_both, sizeof (server_test_alpn_both)
	));
	http2_client_start (client, ids, open, 1);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);

}

static unsigned int server_counted_runs = 0;

// tells how many of its requests ran, the status of a response does not
static void server_test_counted (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) __atomic_add_fetch (&server_counted_runs, 1, __ATOMIC_SEQ_CST);
	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "counted");

}

// a request without the certificate that its endpoint requires gets only its 403, and its handler never runs
static void server_test_certificate_refused (const TestCertificates *certificates) {

	static const char *const methods[] = { "GET", "POST", "POST" };
	static const char *const paths[] = { "/certified/endpoint", "/certified/endpoint", "/certified/group/pieces" };

	TlsSettings *settings = server_test_tls_settings (certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);

	ServerTest *server = server_test_create (NULL, settings);
	HttpGroup *certified = http_cerver_group_create (server->http_cerver, "certified");
	http_endpoint_set_client_certificate (http_group_get (certified, "endpoint", server_test_counted), HTTP_CLIENT_CERTIFICATE_REQUIRED);
	http_endpoint_set_client_certificate (http_group_post (certified, "endpoint", server_test_counted), HTTP_CLIENT_CERTIFICATE_REQUIRED);

	HttpGroup *group = http_group_create (certified, "group");
	http_group_set_client_certificate (group, HTTP_CLIENT_CERTIFICATE_REQUIRED);
	http_endpoint_set_body_streaming (http_group_post (group, "pieces", server_test_counted), true);
	server_test_run (server);

	__atomic_store_n (&server_counted_runs, 0, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < (sizeof (paths) / sizeof (const char *)); idx++) {
		Http2TestClient client;
		http2_client_open_tls (&client, server_test_tls_connect (
			server->port, certificates, server_test_alpn_both, sizeof (server_test_alpn_both)
		));
		http2_client_start (&client, NULL, NULL, 0);
		http2_client_request (&client, 1, methods[idx], paths[idx], NULL, 0, !idx);
		if (idx) http2_client_send_data (&client, 1, "body", strlen ("body"), true);

		Http2TestResponse response;
		http2_client_response_init (&response, 1);
		test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
		test_check_unsigned_eq (response.status, HTTP_STATUS_FORBIDDEN, NULL);
		http2_client_response_end (&response);

		// nothing else of the stream comes after its response
		Http2TestFrame frame;
		while (http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_QUIET)) {
			test_check_false (frame.header.type == HTTP2_FRAME_TYPE_HEADERS);
			test_check_false (frame.header.type == HTTP2_FRAME_TYPE_DATA);
			http2_client_frame_delete (&frame);
		}

		http2_client_close (&client);
	}

	server_test_stop (server);
	test_check_unsigned_eq (__atomic_load_n (&server_counted_runs, __ATOMIC_SEQ_CST), 0, "the handler of a refused request ran");

}

// a client that asks for new keys of TLS while its responses fill the socket gets all of them when it reads again
static void server_test_update_unread (const TestCertificates *certificates, const bool ktls) {

	TlsSettings *settings = server_test_tls_settings (certificates);
	tls_settings_set_ktls (settings, ktls);
	ServerTest *server = server_test_start_tls (NULL, settings);

	Http2TestClient client;
	server_test_unread_open (&client, server, certificates);

	for (unsigned int index = 0; index < SERVER_TEST_UNREAD_STREAMS; index++) {
		http2_client_request (&client, (2 * index) + 1, "GET", "/file", NULL, 0, true);
	}

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_TEST_UNREAD_PAUSE) * SERVER_TEST_MICROSECONDS));
	test_check_int_eq (SSL_key_update (client.tls->ssl, SSL_KEY_UPDATE_REQUESTED), 1, NULL);
	test_check_int_eq (SSL_do_handshake (client.tls->ssl), 1, NULL);
	(void) usleep ((useconds_t) (test_milliseconds (SERVER_TEST_UNREAD_PAUSE) * SERVER_TEST_MICROSECONDS));

	unsigned int ended = 0;
	Http2TestFrame frame;
	while ((ended < SERVER_TEST_UNREAD_STREAMS) && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if ((frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM)) ended++;
		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (ended, SERVER_TEST_UNREAD_STREAMS, "a response was not complete");

	http2_client_close (&client);
	server_test_stop (server);

}

// the socket of a client that does not read is full: it has a part of its responses, and no more arrives
static void server_test_check_full (const Http2TestClient *client) {

	int first = 0, second = 0;
	test_check_int_eq (ioctl (client->tls->fd, FIONREAD, &first), 0, NULL);
	(void) usleep (SERVER_TEST_INVALID_PAUSE);
	test_check_int_eq (ioctl (client->tls->fd, FIONREAD, &second), 0, NULL);

	test_check_true (first > 0);
	test_check_int_eq (first, second, NULL);
	test_check_true ((unsigned int) second < (SERVER_TEST_INVALID_STREAMS * SERVER_TEST_UNREAD_FILE_SIZE));

}

// the alerts for clients that do not read do not stop the other connections of their event loop
static void server_test_invalid_unread (const TestCertificates *certificates) {

	// the header of a record of data, what follows does not decrypt
	static const u8 record[SERVER_TEST_INVALID_RECORD_SIZE] = { 0x17, 0x03, 0x03, 0x00, 0x20 };

	TlsSettings *settings = server_test_tls_settings (certificates);
	tls_settings_set_ktls (settings, true);
	ServerTest *server = server_test_create (NULL, settings);

	// each response has a thread until it is sent
	cerver_set_thpool_n_threads (
		server->cerver, (SERVER_TEST_INVALID_CLIENTS * SERVER_TEST_INVALID_STREAMS) + SERVER_TEST_THREADS
	);
	server_test_run (server);

	Http2TestClient stuck[SERVER_TEST_INVALID_CLIENTS];
	for (unsigned int index = 0; index < SERVER_TEST_INVALID_CLIENTS; index++) {
		server_test_unread_open (&stuck[index], server, certificates);
		for (unsigned int stream = 0; stream < SERVER_TEST_INVALID_STREAMS; stream++) {
			http2_client_request (&stuck[index], (2 * stream) + 1, "GET", "/file", NULL, 0, true);
		}
	}

	Http2TestClient client;
	server_test_unread_open (&client, server, certificates);

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_TEST_UNREAD_PAUSE) * SERVER_TEST_MICROSECONDS));

	for (unsigned int index = 0; index < SERVER_TEST_INVALID_CLIENTS; index++) server_test_check_full (&stuck[index]);

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
	test_check_true (stats.ktls_send > SERVER_TEST_INVALID_CLIENTS);

	for (unsigned int index = 0; index < SERVER_TEST_INVALID_CLIENTS; index++) {
		test_check_int_eq ((int) send (stuck[index].tls->fd, record, sizeof (record), MSG_NOSIGNAL), (int) sizeof (record), NULL);
	}

	const double start = test_wait_now ();
	Http2TestResponse response;
	http2_client_get (&client, 1, "/json", &response);
	const unsigned int elapsed = (unsigned int) ((test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND);
	http2_client_response_end (&response);

	(void) printf ("\t\tkTLS with %u clients that do not read: answered in %u ms\n", SERVER_TEST_INVALID_CLIENTS, elapsed);

	// the kernel still takes most of the alerts, one that waits is enough
	if (test_time_scale () == 1) test_check_true (elapsed < TLS_CLOSE_TIMEOUT_MILLISECONDS);

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_INVALID_CLIENTS; index++) http2_client_close (&stuck[index]);
	server_test_stop (server);

}

static void server_test_drain_unread_tls (const TestCertificates *certificates) {

	server_test_file_create (SERVER_TEST_UNREAD_FILE_SIZE);

	server_test_drain_unread (certificates, "/large", false, false);
	server_test_drain_unread (certificates, "/file", false, false);
	server_test_update_unread (certificates, false);

	if (test_ktls_check ("a client of HTTP/2 that does not read, in the drain")) {
		server_test_drain_unread (certificates, "/large", true, false);
		server_test_drain_unread (certificates, "/file", true, false);
		server_test_drain_unread (certificates, "/file", true, true);
		server_test_update_unread (certificates, true);
		if (server_test_io_threads == 1) server_test_invalid_unread (certificates);
	}

	(void) unlink (server_test_file);

}

static void test_server_drain_unread (void) {

	server_test_drain_unread (NULL, "/large", false, false);

}

// ALPN chooses h2 and the requests work over TLS; a bad preface there is an error of HTTP/2
static void server_test_tls (const TestCertificates *certificates) {

	ServerTest *server = server_test_start_tls (NULL, server_test_tls_settings (certificates));

	RawTls *raw = server_test_tls_connect (server->port, certificates, server_test_alpn_both, sizeof (server_test_alpn_both));

	const unsigned char *selected = NULL;
	unsigned int selected_size = 0;
	SSL_get0_alpn_selected (raw->ssl, &selected, &selected_size);
	test_check_unsigned_eq (selected_size, strlen (server_test_h2), NULL);
	test_check (!memcmp (selected, server_test_h2, selected_size), "the cerver did not choose h2");

	Http2TestClient client;
	http2_client_open_tls (&client, raw);
	http2_client_start (&client, NULL, NULL, 0);
	server_test_check_json (&client, 1);
	server_test_check_json (&client, 3);
	server_test_check_no_delay (server->port);
	http2_client_close (&client);

	// a client that offers only HTTP/1.1 gets it
	raw = server_test_tls_connect (server->port, certificates, server_test_alpn_http1, sizeof (server_test_alpn_http1));
	test_check_unsigned_eq (raw_tls_request (raw, server_test_http1_request, NULL, 0), 200, NULL);
	raw_tls_close (raw);

	raw = server_test_tls_connect (server->port, certificates, server_test_alpn_http1, sizeof (server_test_alpn_http1));
	server_test_tls_pieces (raw);
	raw_tls_close (raw);

	raw = server_test_tls_connect (server->port, certificates, server_test_alpn_both, sizeof (server_test_alpn_both));
	http2_client_open_tls (&client, raw);
	http2_client_send_raw (&client, server_test_bad_preface, strlen (server_test_bad_preface));
	http2_client_skip_settings (&client);
	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);
	http2_client_close (&client);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_connections, 2, NULL);

	server_test_stop (server);

}

static void server_test_check_route (
	Http2TestClient *client, const u32 stream_id, const char *path, const unsigned int expected
) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, path, &response);
	test_check_unsigned_eq (response.status, expected, path);
	http2_client_response_end (&response);

}

// the streams of a connection only find the routes of the listener that accepted it
static void server_test_listeners_routes (const TestCertificates *certificates) {

	ServerTest *server = server_test_create (NULL, NULL);

	test_check_unsigned_eq (cerver_listener_add (server->cerver, test_address (), 0, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, server_test_tls_settings (certificates)), 0, NULL);

	HttpGroup *plain = http_cerver_group_create (server->http_cerver, "");
	http_group_set_listener (plain, CERVER_LISTENER_MAIN);
	(void) http_group_get (plain, "plain", server_test_json_handler);

	HttpGroup *secure = http_cerver_group_create (server->http_cerver, "");
	http_group_set_listener (secure, 1);
	(void) http_group_get (secure, "secure", server_test_json_handler);

	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_check_route (&client, 1, "/plain", 200);
	server_test_check_route (&client, 3, "/secure", 404);
	http2_client_close (&client);

	const u16 port = cerver_listener_get_port (server->cerver, 1);
	(void) close (raw_connect (port));

	http2_client_open_tls (
		&client, server_test_tls_connect (port, certificates, server_test_alpn_both, sizeof (server_test_alpn_both))
	);
	http2_client_start (&client, NULL, NULL, 0);
	server_test_check_route (&client, 1, "/plain", 404);
	server_test_check_route (&client, 3, "/secure", 200);
	http2_client_close (&client);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);

	server_test_stop (server);

}

// h2 with ALPN in the listener with its own TLS, and h2 with its preface in the one in clear text
// and in another one that sends its clients to https
static void server_test_listeners (const TestCertificates *certificates) {

	ServerTest *server = server_test_create (NULL, NULL);
	Cerver *cerver = server->cerver;

	test_check_unsigned_eq (cerver_listener_add (cerver, test_address (), 0, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_add (cerver, test_address (), 0, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (cerver, 1, server_test_tls_settings (certificates)), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_https_redirect (server->http_cerver, 2, "example.com", 0), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (server->http_cerver, 60, false, false), 0, NULL);

	server_test_run (server);

	(void) close (raw_connect (cerver_listener_get_port (cerver, 1)));

	RawTls *raw = server_test_tls_connect (
		cerver_listener_get_port (cerver, 1), certificates, server_test_alpn_both, sizeof (server_test_alpn_both)
	);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open_tls (&client, raw);
	http2_client_start (&client, NULL, NULL, 0);
	http2_client_get (&client, 1, "/json", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_str_eq (http2_client_response_field (&response, "strict-transport-security"), "max-age=60", NULL);
	http2_client_response_end (&response);
	http2_client_close (&client);

	http2_client_connect (&client, server->port);
	http2_client_get (&client, 1, "/json", &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_null_ptr (http2_client_response_field (&response, "strict-transport-security"));
	http2_client_response_end (&response);
	http2_client_close (&client);

	// each stream has its own redirect, and none of them ends the connection
	http2_client_connect (&client, cerver_listener_get_port (cerver, 2));
	for (u32 stream_id = 1; stream_id < 6; stream_id += 2) {
		http2_client_get (&client, stream_id, "/json?a=b", &response);
		test_check_unsigned_eq (response.status, 308, NULL);
		test_check_str_eq (http2_client_response_field (&response, "location"), "https://example.com/json?a=b", NULL);
		http2_client_response_end (&response);
	}
	http2_client_close (&client);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);

	server_test_stop (server);

}

// the cervers that can not serve what they were asked for do not start
static void test_server_start_guards (void) {

	// a cerver that polls its connections does not serve HTTP/2
	server_test_check_start_fails (server_test_cerver (server_test_port++, CERVER_HANDLER_TYPE_POLL, true));

	TestCertificates certificates;
	test_certificates_create (&certificates);

	server_test_tls (&certificates);
	server_test_certificate_refused (&certificates);
	server_test_drain_unread_tls (&certificates);
	server_test_listeners (&certificates);
	server_test_listeners_routes (&certificates);

	// h2 in the own ALPN of a cerver that does not serve HTTP/2
	Cerver *cerver = server_test_cerver (server_test_port++, server_test_handler_type, false);
	TlsSettings *settings = server_test_tls_settings (&certificates);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, server_test_own_alpn), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);
	server_test_check_start_fails (cerver);

	// nor in the one of a listener
	cerver = server_test_cerver (server_test_port++, CERVER_HANDLER_TYPE_THREADS, false);
	settings = server_test_tls_settings (&certificates);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, server_test_own_alpn), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (cerver, CERVER_LISTENER_MAIN, settings), 0, NULL);
	server_test_check_start_fails (cerver);

	test_certificates_delete (&certificates);

}

#pragma endregion

#pragma region tunnels

// the bytes of a frame of a WebSocket that the tests send, and of the large message that is echoed
#define SERVER_TUNNEL_FRAME_SIZE			(1 << 8)
#define SERVER_TUNNEL_HEAD_SIZE				2
#define SERVER_TUNNEL_LARGE_SIZE			((1 << 17) + 7)

// the header of a frame of a WebSocket with a payload of 64 bits, and the first byte of a final frame
#define SERVER_TUNNEL_LARGE_HEADER			10
#define SERVER_TUNNEL_FINAL					0x80

// the pongs of a client that no ping asked for
#define SERVER_TUNNEL_PONG_SIZE				100
#define SERVER_TUNNEL_PONGS					(1 << 11)

// the code of a close without its handshake (RFC 6455 section 7.4.1)
#define SERVER_TUNNEL_ABNORMAL				1006

static const char *server_tunnel_path = { "/ws/echo" };
static const char *server_tunnel_late_path = { "/ws/late" };
static const char *server_tunnel_count_path = { "/ws/count" };
static const char *server_tunnel_bye_path = { "/ws/bye" };
static const char *server_tunnel_sent_path = { "/ws/sent" };
static const char *server_tunnel_hello = { "hello over a stream" };

static const u8 server_tunnel_normal_close[] = { 0x03, 0xE8 };

static const char *server_tunnel_status_name = { ":status" };

static int server_tunnel_head_field (void *data, const Http2HpackField *field) {

	unsigned int *status = (unsigned int *) data;

	if ((field->name_length == strlen (server_tunnel_status_name)) && !memcmp (field->name, server_tunnel_status_name, field->name_length)) {
		char value[HTTP2_TEST_CLIENT_NAME_SIZE] = { 0 };
		(void) memcpy (value, field->value, (field->value_length < sizeof (value)) ? field->value_length : sizeof (value) - 1);
		*status = (unsigned int) atoi (value);
	}

	return 0;

}

// the status of a HEADERS frame of the server, decoded with the table of the client
static unsigned int server_tunnel_status (Http2TestClient *client, const Http2TestFrame *frame) {

	unsigned int status = 0;

	test_check_unsigned_eq (
		http2_hpack_decode (client->decoder, frame->payload, frame->header.length, 0, server_tunnel_head_field, &status),
		HTTP2_HPACK_ERROR_NONE, NULL
	);

	return status;

}

// the extended CONNECT of a WebSocket of a path, and its 200 without the end of its stream
static void server_tunnel_open_path (Http2TestClient *client, const u32 stream_id, const char *path) {

	static const Http2TestField extra[] = { { ":protocol", "websocket" }, { "sec-websocket-version", "13" } };
	http2_client_request (client, stream_id, "CONNECT", path, extra, 2, false);

	Http2TestFrame frame;
	http2_client_expect (client, &frame);

	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.header.stream_id, stream_id, NULL);
	test_check (!(frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM), "the 200 of the WebSocket ended its stream");
	test_check_unsigned_eq (server_tunnel_status (client, &frame), 200, NULL);

	http2_client_frame_delete (&frame);

	test_check_unsigned_eq (test_wait_counter (&server_tunnel_opens, 1, TEST_WAIT_SECONDS), 1, "the WebSocket did not open");

}

static void server_tunnel_open (Http2TestClient *client, const u32 stream_id) {

	server_tunnel_open_path (client, stream_id, server_tunnel_path);

}

// a frame of a client, masked, as data of the stream, that can end the side of the client of the stream
static void server_tunnel_send_frame (
	Http2TestClient *client, const u32 stream_id, const u8 opcode, const void *payload, const size_t size,
	const bool end_stream
) {

	u8 *buffer = (u8 *) malloc (size + SERVER_TUNNEL_FRAME_SIZE);
	test_check_ptr (buffer);

	const size_t length = raw_frame (buffer, true, false, opcode, payload, size, true);
	http2_client_send_data (client, stream_id, buffer, length, end_stream);

	free (buffer);

}

static void server_tunnel_send (
	Http2TestClient *client, const u32 stream_id, const u8 opcode, const void *payload, const size_t size
) {

	server_tunnel_send_frame (client, stream_id, opcode, payload, size, false);

}

// the last frame that was read ended its stream: an event loop sends the end with the last data
static bool server_tunnel_ended = false;

// the data of the stream until it has some bytes; the frames of other streams are not expected
static void server_tunnel_read (Http2TestClient *client, const u32 stream_id, u8 *bytes, const size_t size) {

	size_t read = 0;
	while (read < size) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);

		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
		test_check_unsigned_eq (frame.header.stream_id, stream_id, NULL);
		test_check ((read + frame.header.length) <= size, "the stream has more data than the frame");

		// the clients of the tests never change their SETTINGS_MAX_FRAME_SIZE
		test_check (frame.header.length <= HTTP2_FRAME_DEFAULT_MAX_SIZE, "the frame is larger than the client takes");

		if (frame.header.length) (void) memcpy (bytes + read, frame.payload, frame.header.length);
		read += frame.header.length;
		server_tunnel_ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);

		// the windows of the data are given back as it arrives, like the responses that are collected
		if (client->auto_window && frame.header.length) {
			http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, frame.header.length);
			http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, frame.header.length);
		}

		http2_client_frame_delete (&frame);
	}

}

// a frame of the server, never masked: its first byte, its length and its payload
static void server_tunnel_expect (
	Http2TestClient *client, const u32 stream_id, const u8 opcode, const void *payload, const size_t size
) {

	u8 bytes[SERVER_TUNNEL_FRAME_SIZE];
	test_check ((size + 2) <= sizeof (bytes), "the frame is too large for the check");

	server_tunnel_read (client, stream_id, bytes, size + 2);

	test_check_unsigned_eq (bytes[0], SERVER_TUNNEL_FINAL | opcode, NULL);
	test_check_unsigned_eq (bytes[1], size, NULL);
	test_check (!memcmp (bytes + 2, payload, size), "the payload of the frame is not the one that was sent");

}

// the end of the side of the cerver of a stream: it came with the last DATA, or an empty one follows it
static void server_tunnel_expect_closed (Http2TestClient *client, const u32 stream_id) {

	if (!server_tunnel_ended) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);

		test_check_unsigned_eq (frame.header.stream_id, stream_id, NULL);
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
		test_check_unsigned_eq (frame.header.length, 0, NULL);
		test_check (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM, "the stream of the WebSocket did not end");

		http2_client_frame_delete (&frame);
	}

	server_tunnel_ended = false;

}

// the stream of a client that did not end its side is also reset, without an error (RFC 9113 section 8.1)
static void server_tunnel_expect_end (Http2TestClient *client, const u32 stream_id) {

	server_tunnel_expect_closed (client, stream_id);
	http2_client_expect_reset (client, stream_id, HTTP2_ERROR_NO_ERROR);

}

static void server_tunnel_wait_close (const unsigned int code) {

	test_check_unsigned_eq (test_wait_counter (&server_tunnel_closes, 1, TEST_WAIT_SECONDS), 1, "the WebSocket did not close");
	test_check_unsigned_eq (__atomic_load_n (&server_tunnel_close_code, __ATOMIC_SEQ_CST), code, NULL);

}

// the cerver says that it takes the extended CONNECT (RFC 8441 section 3)
static void test_server_tunnel_settings (void) {

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	bool found = false;
	for (unsigned int index = 0; index < client.n_settings; index++) {
		if (client.setting_ids[index] == HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL) {
			test_check_unsigned_eq (client.setting_values[index], 1, NULL);
			found = true;
		}
	}

	test_check (found, "the SETTINGS of the cerver do not have SETTINGS_ENABLE_CONNECT_PROTOCOL");

	http2_client_close (&client);
	server_test_stop (server);

}

// a message goes and comes back over the stream, and the connection serves other streams meanwhile
static void test_server_tunnel_echo (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open (&client, 1);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	server_test_check_json (&client, 3);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	http2_client_close (&client);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	server_test_stop (server);

}

// the pings of a client that does not open the windows of its stream: their pongs respect the limit of the queue, and
// the last one arrives when it opens them
static void test_server_tunnel_pings (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_web_socket_queue (server->http_cerver, SERVER_TUNNEL_PINGS_QUEUE, HTTP_WEB_SOCKET_OVERFLOW_DROP);
	server_test_run (server);
	server_tunnel_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window = SERVER_TUNNEL_SMALL_WINDOW;

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, &window, 1);

	server_tunnel_open (&client, 1);

	u8 data[HTTP_WEB_SOCKET_CONTROL_MAX_SIZE] = { 0 };
	for (u32 number = 0; number < SERVER_TUNNEL_PINGS; number++) {
		(void) memcpy (data, &number, sizeof (number));
		server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_PING, data, sizeof (data));
	}

	// the echo of the last message has no place, so all the pings were read
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_BINARY, server_test_large, SERVER_TUNNEL_PINGS_QUEUE);

	HttpWebSocketStats stats;
	(void) memset (&stats, 0, sizeof (stats));
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;
	while (!stats.n_dropped && (test_wait_now () < deadline)) {
		// valgrind runs one thread at a time: the ones of the cerver need their turn
		server_test_pause ();
		test_check_unsigned_eq (http_cerver_web_socket_get_stats (server->http_cerver, &stats), 0, NULL);
	}

	test_check_unsigned_eq (stats.n_dropped, 1, NULL);
	test_check (stats.n_queued_bytes <= (SERVER_TUNNEL_PINGS_QUEUE << 1), "the pongs passed the limit of the queue");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TUNNEL_PINGS_WINDOW);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TUNNEL_PINGS_WINDOW);

	// the last pong is the end of what arrives
	u8 last[sizeof (data) + HTTP2_FRAME_DEFAULT_MAX_SIZE] = { 0 };
	while (memcmp (last, data, sizeof (data))) {
		Http2TestFrame frame;
		http2_client_expect (&client, &frame);
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
		test_check (frame.header.length <= HTTP2_FRAME_DEFAULT_MAX_SIZE, "the frame is larger than the client takes");

		(void) memcpy (last + sizeof (data), frame.payload, frame.header.length);
		(void) memmove (last, last + frame.header.length, sizeof (data));

		http2_client_frame_delete (&frame);
	}

	http2_client_close (&client);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	server_test_stop (server);

}

// a message larger than the windows of the client waits for their updates in the queue of the WebSocket
static void test_server_tunnel_flow (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	server_tunnel_open (&client, 1);

	u8 *large = (u8 *) malloc (SERVER_TUNNEL_LARGE_SIZE);
	u8 *echoed = (u8 *) malloc (SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_LARGE_HEADER);
	test_check_ptr (large);
	test_check_ptr (echoed);

	for (size_t index = 0; index < SERVER_TUNNEL_LARGE_SIZE; index++) large[index] = (u8) (index % UINT8_MAX);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_BINARY, large, SERVER_TUNNEL_LARGE_SIZE);
	server_tunnel_read (&client, 1, echoed, SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_LARGE_HEADER);

	test_check_unsigned_eq (echoed[0], SERVER_TUNNEL_FINAL | HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check (!memcmp (echoed + SERVER_TUNNEL_LARGE_HEADER, large, SERVER_TUNNEL_LARGE_SIZE), "the large message came back changed");

	free (large);
	free (echoed);

	http2_client_close (&client);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	server_test_stop (server);

}

// a client that takes larger frames gets the ones of a WebSocket with the size of the ones of a response
static void test_server_tunnel_large_frames (void) {

	static const u16 ids[] = { HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_TEST_LARGE_FRAME_SIZE, SERVER_TEST_CLIENT_WINDOW };

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 2);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_CLIENT_WINDOW);

	server_tunnel_open (&client, 1);

	u8 *large = (u8 *) calloc (SERVER_TUNNEL_LARGE_SIZE, sizeof (u8));
	test_check_ptr (large);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_BINARY, large, SERVER_TUNNEL_LARGE_SIZE);
	free (large);

	size_t read = 0;
	u32 largest = 0;
	while (read < (SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_LARGE_HEADER)) {
		Http2TestFrame frame;
		http2_client_expect (&client, &frame);
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);

		read += frame.header.length;
		if (frame.header.length > largest) largest = frame.header.length;

		http2_client_frame_delete (&frame);
	}

	// an event loop takes a smaller part of the queue of the WebSocket each time
	const bool events = (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS);
	test_check_unsigned_eq (largest, events ? HTTP2_FRAME_DEFAULT_MAX_SIZE : SERVER_TEST_DATA_FRAME_SIZE, NULL);

	http2_client_close (&client);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	server_test_stop (server);

}

// the padding of the DATA of a WebSocket is not a message: its window goes back when it arrives
static void test_server_tunnel_padded (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_tunnel_open (&client, 1);

	// a pong that nobody asked for, that is not answered
	u8 payload[1 + SERVER_TUNNEL_FRAME_SIZE + SERVER_TEST_PADDED_PADDING] = { 0 };
	payload[0] = SERVER_TEST_PADDED_PADDING;
	const size_t length = raw_frame (payload + 1, true, false, HTTP_WEB_SOCKET_OPCODE_PONG, NULL, 0, true);

	for (unsigned int index = 0; index < SERVER_TEST_PADDED_FRAMES; index++) {
		http2_client_send_frame (
			&client, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_PADDED, 1, payload, 1 + length + SERVER_TEST_PADDED_PADDING
		);
	}

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	http2_client_close (&client);
	server_test_stop (server);

}

// the messages that a WebSocket does not answer give back their window too: nothing else writes in the connection
static void test_server_tunnel_quiet (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_tunnel_open (&client, 1);

	// pongs that nobody asked for, more than two windows of them
	const u8 payload[SERVER_TUNNEL_PONG_SIZE] = { 0 };
	u8 *pongs = (u8 *) malloc (SERVER_TUNNEL_PONGS * SERVER_TUNNEL_FRAME_SIZE);
	test_check_ptr (pongs);

	size_t length = 0;
	for (unsigned int index = 0; index < SERVER_TUNNEL_PONGS; index++) {
		length += raw_frame (pongs + length, true, false, HTTP_WEB_SOCKET_OPCODE_PONG, payload, SERVER_TUNNEL_PONG_SIZE, true);
	}

	http2_client_send_data (&client, 1, pongs, length, false);
	free (pongs);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	http2_client_close (&client);
	server_test_stop (server);

}

// a message that is larger than the output of its stream goes on when its client takes a part of it
static void test_server_tunnel_output (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 closed[] = { 0 };

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, closed, 1);
	server_tunnel_open (&client, 1);

	const size_t size = SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_LARGE_HEADER;
	u8 *large = (u8 *) calloc (SERVER_TUNNEL_LARGE_SIZE, 1);
	u8 *echoed = (u8 *) malloc (size);
	test_check_ptr (large);
	test_check_ptr (echoed);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_BINARY, large, SERVER_TUNNEL_LARGE_SIZE);
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "data was sent over the window of the stream");

	// both windows open at once: no other frame of the client tells the cerver to go on
	client.auto_window = false;
	const double opened = test_wait_now ();
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) size);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, (u32) size);
	server_tunnel_read (&client, 1, echoed, size);
	test_check (
		(test_wait_now () - opened) < (SERVER_TEST_PROMPT_SECONDS * test_time_scale ()), "the rest of the message waited for something else"
	);
	test_check (!memcmp (echoed + SERVER_TUNNEL_LARGE_HEADER, large, SERVER_TUNNEL_LARGE_SIZE), "the large message came back changed");

	free (large);
	free (echoed);

	http2_client_close (&client);
	server_test_stop (server);

}

// new settings leave the window of the stream under zero: its end takes no window, so it leaves
static void test_server_tunnel_negative_window (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 closed[] = { 0 };

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_tunnel_open (&client, 1);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	http2_client_send_settings (&client, ids, closed, 1);
	server_test_sync (&client);

	http2_client_send_data (&client, 1, NULL, 0, true);
	server_tunnel_expect_closed (&client, 1);
	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);

	http2_client_close (&client);
	server_test_stop (server);

}

// the closing handshake ends the stream, not the connection
static void test_server_tunnel_close (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open (&client, 1);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_tunnel_normal_close, sizeof (server_tunnel_normal_close));
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_tunnel_normal_close, sizeof (server_tunnel_normal_close));
	server_tunnel_expect_end (&client, 1);

	server_tunnel_wait_close (SERVER_TUNNEL_NORMAL);

	server_test_check_json (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// a reset of the stream closes its WebSocket without its handshake, and the connection goes on
static void test_server_tunnel_reset (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open (&client, 1);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);

	server_test_check_json (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// the frames of a WebSocket and the request of another stream can come in the same read
static void test_server_tunnel_one_write (void) {

	ServerTest *server = server_test_start (NULL);

	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_tunnel_open (&client, 1);

	http2_client_hold (&client);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	http2_client_request (&client, 3, "HEAD", "/missing", NULL, 0, true);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_BINARY, server_tunnel_hello, strlen (server_tunnel_hello));
	http2_client_flush (&client);

	Http2TestResponse response;
	http2_client_response_init (&response, 3);

	// the echoes and the response arrive in any order
	size_t echoed = 0;
	bool answered = false;
	while (!answered || (echoed < (2 * (strlen (server_tunnel_hello) + 2)))) {
		Http2TestFrame frame;
		http2_client_expect (&client, &frame);

		if (frame.header.stream_id == 1) echoed += frame.header.length;
		else answered = answered || (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);

		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (echoed, 2 * (strlen (server_tunnel_hello) + 2), NULL);

	http2_client_response_end (&response);
	http2_client_close (&client);
	server_test_stop (server);

}

// the thread that keeps a WebSocket sends while the client resets its stream: its next send fails
static void test_server_tunnel_sender (void) {

	ServerTest *server = server_test_start (NULL);

	for (unsigned int round = 0; round < SERVER_TUNNEL_SENDER_ROUNDS; round++) {
		server_tunnel_counters_reset ();

		Http2TestClient client;
		http2_client_connect (&client, server->port);
		client.auto_window = true;
		server_tunnel_open_path (&client, 1, server_tunnel_sent_path);

		Http2TestFrame frame;
		http2_client_expect (&client, &frame);
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
		http2_client_frame_delete (&frame);

		if (round % 2) http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
		else http2_client_close (&client);

		server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
		test_check_unsigned_eq (test_wait_counter (&server_tunnel_messages, 1, TEST_WAIT_SECONDS), 1, "the thread still sends");

		if (round % 2) http2_client_close (&client);
	}

	server_test_stop (server);

}

// a client that leaves before the on_open () of its WebSocket ended has both of its methods, in their order
static void test_server_tunnel_late_reset (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open_path (&client, 1, server_tunnel_late_path);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	// the reset was read when the request that follows it is answered
	server_test_check_json (&client, 3);
	test_check_unsigned_eq (__atomic_load_n (&server_tunnel_closes, __ATOMIC_SEQ_CST), 0, "it closed before it opened");

	server_gate_release ();
	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	test_check_unsigned_eq (__atomic_load_n (&server_tunnel_opens, __ATOMIC_SEQ_CST), 1, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// sends some messages, and a close after them, in the same DATA
static void server_tunnel_send_messages (
	Http2TestClient *client, const u32 stream_id, const unsigned int count, const bool closes
) {

	u8 buffer[(SERVER_TUNNEL_LAST_MESSAGES + 1) * SERVER_TUNNEL_SMALL_SIZE];
	size_t length = 0;

	for (unsigned int index = 0; index < count; index++) {
		length += raw_frame (
			buffer + length, true, false, HTTP_WEB_SOCKET_OPCODE_TEXT,
			server_tunnel_hello, strlen (server_tunnel_hello), true
		);
	}

	if (closes) {
		length += raw_frame (
			buffer + length, true, false, HTTP_WEB_SOCKET_OPCODE_CLOSE,
			server_tunnel_normal_close, sizeof (server_tunnel_normal_close), true
		);
	}

	http2_client_send_data (client, stream_id, buffer, length, false);

}

static void server_tunnel_check_messages (const unsigned int code) {

	server_tunnel_wait_close (code);
	test_check_unsigned_eq (
		__atomic_load_n (&server_tunnel_messages, __ATOMIC_SEQ_CST), SERVER_TUNNEL_LAST_MESSAGES, "the last messages were lost"
	);

}

// what a client sent before it left gets to its WebSocket, with the way in which it left
static void test_server_tunnel_last_messages (void) {

	ServerTest *server = server_test_start (NULL);

	// it closes its WebSocket and its connection
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_tunnel_open_path (&client, 1, server_tunnel_count_path);
	server_tunnel_send_messages (&client, 1, SERVER_TUNNEL_LAST_MESSAGES, true);
	http2_client_close (&client);

	server_tunnel_check_messages (SERVER_TUNNEL_NORMAL);

	// it resets its stream
	server_tunnel_counters_reset ();

	http2_client_connect (&client, server->port);
	server_tunnel_open_path (&client, 1, server_tunnel_count_path);
	server_tunnel_send_messages (&client, 1, SERVER_TUNNEL_LAST_MESSAGES, false);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	server_tunnel_check_messages (SERVER_TUNNEL_ABNORMAL);

	http2_client_close (&client);
	server_test_stop (server);

}

// the frames of the WebSocket can come together in a DATA, or in pieces: all their bytes are compared
static void server_tunnel_expect_bye (Http2TestClient *client, const u32 stream_id) {

	u8 expected[(SERVER_TUNNEL_BYE_MESSAGES + 1) * SERVER_TUNNEL_SMALL_SIZE];
	size_t length = 0;

	for (unsigned int index = 0; index < SERVER_TUNNEL_BYE_MESSAGES; index++) {
		length += raw_frame (
			expected + length, true, false, HTTP_WEB_SOCKET_OPCODE_TEXT,
			server_tunnel_hello, strlen (server_tunnel_hello), false
		);
	}

	length += raw_frame (
		expected + length, true, false, HTTP_WEB_SOCKET_OPCODE_CLOSE,
		server_tunnel_normal_close, sizeof (server_tunnel_normal_close), false
	);

	u8 bytes[sizeof (expected)];
	server_tunnel_read (client, stream_id, bytes, length);
	test_check (!memcmp (bytes, expected, length), "the messages and the close are not in their order");

}

// the messages of the queue, the close and the end of the stream leave in that order, also through a small window
static void server_tunnel_check_bye (const u16 port, const u32 window) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };

	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, ids, &window, 1);
	client.auto_window = true;

	server_tunnel_open_path (&client, 1, server_tunnel_bye_path);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	server_tunnel_expect_bye (&client, 1);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_tunnel_normal_close, sizeof (server_tunnel_normal_close));
	server_tunnel_expect_end (&client, 1);

	server_tunnel_wait_close (SERVER_TUNNEL_NORMAL);

	server_test_check_json (&client, 3);
	http2_client_close (&client);

}

static void test_server_tunnel_bye (void) {

	ServerTest *server = server_test_start (NULL);

	server_tunnel_check_bye (server->port, HTTP2_WINDOW_DEFAULT_SIZE);
	server_tunnel_check_bye (server->port, SERVER_TUNNEL_SMALL_WINDOW);

	server_test_stop (server);

}

// the answers of the messages that came in the same DATA as the close of the client go before the one of its close
static void test_server_tunnel_last_answers (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open (&client, 1);
	server_tunnel_send_messages (&client, 1, SERVER_TUNNEL_BYE_MESSAGES, true);
	server_tunnel_expect_bye (&client, 1);
	server_tunnel_expect_end (&client, 1);

	server_tunnel_wait_close (SERVER_TUNNEL_NORMAL);

	http2_client_close (&client);
	server_test_stop (server);

}

// a stream that is reset while the close of its client waits for the methods: all of them run, and the WebSocket ends
// with the code of its client, without an error
static void test_server_tunnel_last_reset (void) {

	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		ServerTest *server = server_test_start (NULL);
		server_tunnel_counters_reset ();
		__atomic_store_n (&server_tunnel_errors, 0, __ATOMIC_SEQ_CST);

		Http2TestClient client;
		http2_client_connect (&client, server->port);
		server_tunnel_open_path (&client, 1, server_tunnel_count_path);
		server_tunnel_send_messages (&client, 1, SERVER_TUNNEL_LAST_MESSAGES, true);
		(void) test_wait_counter (&server_tunnel_messages, 1, TEST_WAIT_SECONDS);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

		server_tunnel_check_messages (SERVER_TUNNEL_NORMAL);
		test_check_unsigned_eq (__atomic_load_n (&server_tunnel_errors, __ATOMIC_SEQ_CST), 0, NULL);

		http2_client_close (&client);
		server_test_stop (server);
	}

}

// the last messages of a WebSocket wait for the window of the connection, that another response used, and leave in
// their order when it opens
static void test_server_tunnel_closed_connection (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_TUNNEL_STREAM_WINDOW };

	ServerTest *server = server_test_start (NULL);

	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);
	server_tunnel_open_path (&client, 1, server_tunnel_bye_path);

	Http2TestResponse response;
	http2_client_response_init (&response, 3);
	http2_client_request (&client, 3, "GET", "/large", NULL, 0, true);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.body_size, HTTP2_WINDOW_DEFAULT_SIZE, NULL);
	http2_client_response_end (&response);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_CANCEL);

	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));

	Http2TestFrame frame;
	test_check (!http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_QUIET), "a frame left without a window");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
	server_tunnel_expect_bye (&client, 1);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_tunnel_normal_close, sizeof (server_tunnel_normal_close));
	server_tunnel_expect_end (&client, 1);
	server_tunnel_wait_close (SERVER_TUNNEL_NORMAL);

	server_test_check_json (&client, 5);

	http2_client_close (&client);
	server_test_stop (server);

}

// a stream that carries a WebSocket only takes DATA: a header block does not run its request again
static void server_tunnel_check_fields (const u16 port, const char *value, const bool end_stream) {

	const Http2TestField trailer = { "x-trailer", value };

	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, port);

	server_tunnel_open (&client, 1);

	http2_client_send_headers (&client, 1, &trailer, 1, end_stream);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_PROTOCOL_ERROR);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	test_check_unsigned_eq (__atomic_load_n (&server_tunnel_opens, __ATOMIC_SEQ_CST), 1, "the request of the tunnel ran again");

	server_test_check_json (&client, 3);

	http2_client_close (&client);

}

// the header block arrives while the WebSocket is starting, or while its request still waits for a thread
static void server_tunnel_check_early_fields (const u16 port, const bool queued) {

	static const u32 running[] = { 1, 3 };
	static const Http2TestField extra[] = { { ":protocol", "websocket" }, { "sec-websocket-version", "13" } };
	static const Http2TestField trailer = { "x-trailer", "value" };
	const u32 id = 5;

	server_tunnel_counters_reset ();
	server_counters_reset ();
	server_gate_reset ();

	Http2TestClient client;
	http2_client_connect (&client, port);

	if (queued) {
		server_test_request_queue (&client, running, SERVER_TEST_MAX_RUNNING);
		server_test_wait_started (SERVER_TEST_MAX_RUNNING);

		http2_client_request (&client, id, "CONNECT", server_tunnel_path, extra, 2, false);
	}

	else server_tunnel_open_path (&client, id, server_tunnel_late_path);

	http2_client_send_headers (&client, id, &trailer, 1, true);
	http2_client_expect_reset (&client, id, HTTP2_ERROR_PROTOCOL_ERROR);

	server_gate_release ();

	if (queued) server_test_check_released (&client, running, SERVER_TEST_MAX_RUNNING);
	else server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);

	server_test_check_json (&client, 7);
	test_check_unsigned_eq (
		__atomic_load_n (&server_tunnel_opens, __ATOMIC_SEQ_CST), queued ? 0 : 1, "the request of the tunnel ran again"
	);

	http2_client_close (&client);

}

static void test_server_tunnel_fields (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_header_list_size = SERVER_TEST_MAX_LIST;

	ServerTest *server = server_test_start (&settings);

	char large[SERVER_TEST_MAX_LIST + 1];
	(void) memset (large, 'x', SERVER_TEST_MAX_LIST);
	large[SERVER_TEST_MAX_LIST] = '\0';

	server_tunnel_check_fields (server->port, "value", true);
	server_tunnel_check_fields (server->port, "value", false);
	server_tunnel_check_fields (server->port, large, true);
	server_tunnel_check_early_fields (server->port, false);
	server_tunnel_check_early_fields (server->port, true);

	server_test_stop (server);

}

// a CONNECT that is not the one of a WebSocket is answered with a 501, and a path without a WebSocket by its
// handler, without a WebSocket
static void test_server_tunnel_refused (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const Http2TestField other[] = { { ":protocol", "chat" } };
	http2_client_request (&client, 1, "CONNECT", server_tunnel_path, other, 1, false);
	server_test_check_status (&client, 1, 501);

	Http2TestResponse response;

	static const Http2TestField web_socket[] = { { ":protocol", "websocket" }, { "sec-websocket-version", "13" } };
	http2_client_request (&client, 3, "CONNECT", "/json", web_socket, 2, false);

	http2_client_response_init (&response, 3);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check (response.ended || response.reset, "the stream without a WebSocket did not end");

	// the response is complete and the client did not end its side: the rest of its request is not wanted
	// (RFC 9113 section 8.1), and the stream leaves its place
	if (!response.reset) http2_client_expect_reset (&client, 3, HTTP2_ERROR_NO_ERROR);

	http2_client_response_end (&response);

	test_check_unsigned_eq (__atomic_load_n (&server_tunnel_opens, __ATOMIC_SEQ_CST), 0, "a WebSocket opened");

	server_test_check_json (&client, 5);

	http2_client_close (&client);
	server_test_stop (server);

}

// a client that ends its side of the stream without the closing handshake: its message is echoed, and its WebSocket
// is closed without the handshake (1006), only the stream ends
static void test_server_tunnel_peer_end (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open (&client, 1);

	server_tunnel_send_frame (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello), true);
	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect_closed (&client, 1);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);

	server_test_check_json (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// the data of the stream, and the end of its side, that arrive before the WebSocket started wait for it: the
// WebSocket gets them when it starts
static void test_server_tunnel_early_end (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open_path (&client, 1, server_tunnel_late_path);

	server_tunnel_send_frame (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello), true);
	server_test_sync (&client);

	server_gate_release ();

	server_tunnel_expect (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_expect_closed (&client, 1);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);

	server_test_check_json (&client, 3);

	http2_client_close (&client);
	server_test_stop (server);

}

// the data that waits for the WebSocket takes the window of its stream, that does not go back until the WebSocket
// has it: a client that keeps to its window never sends more than what can wait, and what it sends after the
// WebSocket started arrives whole
static void test_server_tunnel_early_limit (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	server_tunnel_open_path (&client, 1, server_tunnel_late_path);

	u8 *large = (u8 *) malloc (SERVER_TUNNEL_LARGE_SIZE);
	u8 *frame = (u8 *) malloc (SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_FRAME_SIZE);
	u8 *echoed = (u8 *) malloc (SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_LARGE_HEADER);
	test_check_ptr (large);
	test_check_ptr (frame);
	test_check_ptr (echoed);

	for (size_t index = 0; index < SERVER_TUNNEL_LARGE_SIZE; index++) large[index] = (u8) (index % UINT8_MAX);

	const size_t length = raw_frame (frame, true, false, HTTP_WEB_SOCKET_OPCODE_BINARY, large, SERVER_TUNNEL_LARGE_SIZE, true);

	// the start of the message is the whole window of the stream: it waits, and its window with it
	http2_client_send_data (&client, 1, frame, SERVER_TEST_TUNNEL_WINDOW, false);
	server_test_sync (&client);
	test_check_unsigned_eq (client.n_stream_updates, 0, "the window of the data that waits went back");

	server_gate_release ();

	// the rest of the message needs the window that the WebSocket gave back
	http2_client_send_data (&client, 1, frame + SERVER_TEST_TUNNEL_WINDOW, length - SERVER_TEST_TUNNEL_WINDOW, false);
	test_check (client.n_stream_updates > 0, "the window of the data that waited did not go back");

	server_tunnel_read (&client, 1, echoed, SERVER_TUNNEL_LARGE_SIZE + SERVER_TUNNEL_LARGE_HEADER);

	test_check_unsigned_eq (echoed[0], SERVER_TUNNEL_FINAL | HTTP_WEB_SOCKET_OPCODE_BINARY, NULL);
	test_check (!memcmp (echoed + SERVER_TUNNEL_LARGE_HEADER, large, SERVER_TUNNEL_LARGE_SIZE), "the large message came back changed");

	free (large);
	free (frame);
	free (echoed);

	http2_client_close (&client);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	server_test_stop (server);

}

// the WebSockets of the streams end with their connection
static void test_server_tunnel_connection_end (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_tunnel_open (&client, 1);

	http2_client_close (&client);

	server_tunnel_wait_close (SERVER_TUNNEL_ABNORMAL);
	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);

	server_test_stop (server);

}

#pragma endregion

#pragma region events

// a client whose streams start without a window: the heads of its responses arrive, their data waits
static void server_events_open_closed (Http2TestClient *client, const u16 port) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 closed[] = { 0 };

	http2_client_open (client, port);
	http2_client_start (client, ids, closed, 1);

}

static void server_events_open_window (Http2TestClient *client, const u32 stream_id) {

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_OPEN_WINDOW);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, SERVER_TEST_OPEN_WINDOW);

}

// the preface that comes byte by byte, and a request of HTTP/1.1 whose first bytes are the ones of the preface
static void test_server_events_preface (void) {

	static const char *request = { "PUT /json HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n" };

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const char *preface = HTTP2_CLIENT_PREFACE;
	for (size_t index = 0; index < HTTP2_CLIENT_PREFACE_SIZE; index++) {
		http2_client_send_raw (&client, &preface[index], 1);

		// the settings of the cerver can arrive right after the last byte
		if (index < (HTTP2_CLIENT_PREFACE_SIZE - 1)) (void) http2_client_quiet (&client, 2);
	}

	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_skip_settings (&client);
	http2_client_close (&client);

	const int fd = raw_connect (server->port);
	for (size_t index = 0; index < strlen (request); index++) {
		test_check_int_eq ((int) send (fd, &request[index], 1, MSG_NOSIGNAL), 1, NULL);
	}

	char reply[SERVER_TEST_HTTP1_SIZE] = { 0 };
	size_t received = 0;
	ssize_t result = 1;
	while ((result > 0) && (received < (sizeof (reply) - 1))) {
		result = recv (fd, reply + received, sizeof (reply) - 1 - received, 0);
		if (result > 0) received += (size_t) result;
	}

	test_check (!strncmp (reply, "HTTP/1.1 404", strlen ("HTTP/1.1 404")), "the request of HTTP/1.1 was not answered");
	(void) close (fd);

	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_connections, 1, NULL);

	server_test_stop (server);

}

// a response that fits in the queue of its stream does not keep its handler, and it arrives when the window opens
static void test_server_events_output (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_gate_release ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);

	test_check_unsigned_eq (test_wait_counter (&server_block_ended, 1, TEST_WAIT_SECONDS), 1, "the handler waited for the window");
	test_check_unsigned_eq (__atomic_load_n (&server_block_sent, __ATOMIC_SEQ_CST), 1, NULL);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (response.n_data_frames, 0, NULL);

	server_events_open_window (&client, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	server_test_check_body (&response, server_test_released, strlen (server_test_released));
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// a response that is larger than the queue of its stream keeps its handler until the client takes a part of it
static void test_server_events_output_full (void) {

	ServerTest *server = server_test_start (NULL);
	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	http2_client_request (&client, 1, "GET", "/counted", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST), 0, "the queue has no limit");

	server_events_open_window (&client, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	server_test_check_body (&response, server_test_large, SERVER_TEST_LARGE_SIZE);
	http2_client_response_end (&response);

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// a client that never opens its window: the handler that waits for it is released at the end of the time of a send,
// the stream is reset, and so is the one whose response only waits in the queue
static void test_server_events_output_timeout (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_SEND_TIMEOUT));
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	http2_client_request (&client, 1, "GET", "/counted", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);

	Http2TestResponse responses[2];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);
	test_check (http2_client_collect (&client, responses, 2, HTTP2_TEST_CLIENT_TIMEOUT), "the streams were not reset");

	for (unsigned int index = 0; index < 2; index++) {
		test_check (responses[index].reset, "a response without a window ended");
		http2_client_response_end (&responses[index]);
	}

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 1, NULL);

	// the one whose handler failed, and the one that only waited in the queue
	test_check_unsigned_eq (
		(unsigned int) CERVER_STATS_GET (server->http_cerver->n_failed_responses), 2, "a response that was not taken did not fail"
	);

	// the connection goes on
	Http2TestResponse response;
	http2_client_response_init (&response, 5);
	http2_client_request (&client, 5, "HEAD", "/missing", NULL, 0, true);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not go on");
	test_check_unsigned_eq (response.status, 404, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

static const char *server_test_exact_trailer = { "x-exact" };

// a response of the size of an output, and its trailers
static void server_events_exact_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		(void) http_response_stream_write (http_receive, server_test_large, SERVER_TEST_EXACT_SIZE);

		HttpResponse *trailers = http_response_get ();
		(void) http_response_header_add_with_name (trailers, server_test_exact_trailer, server_test_released);
		(void) http_response_stream_end_with_trailers (http_receive, trailers);
		http_response_return (trailers);
	}

	http_response_return (response);

	test_counter_add (&server_large_ended);

}

// the data of a response takes the whole output and the whole window of the connection: its trailers leave in the next one
static void test_server_events_window_exact (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_route_register (server->http_cerver, http_route_create (REQUEST_METHOD_GET, "exact", server_events_exact_handler));
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	http2_client_request (&client, 1, "GET", "/exact", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);

	http2_client_send_word (
		&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_EXACT_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
	);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_OPEN_WINDOW);

	// the client gives no more window: a WINDOW_UPDATE would bring the loop back to the connection
	size_t received = 0;
	bool ended = false;
	while (!ended) {
		// the timers of the connection come later, and they also bring the loop back to it
		Http2TestFrame frame;
		test_check (http2_client_next (&client, &frame, SERVER_TEST_EXACT_TIMEOUT), "the end of the response did not arrive");

		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;
		else test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, "the response did not end");

		ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);
		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (received, SERVER_TEST_EXACT_SIZE, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// of the loop: its connection has a small buffer, a response does not fit in it
static void server_events_small_buffer (EventTask *task) {

	const int size = SERVER_TEST_SMALL_BUFFER;

	const Http2Connection *connection = ((EventLoop *) task->owner)->http2_connections;
	if (connection && !setsockopt (connection->socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (size))) {
		test_counter_add (&server_large_started);
	}

}

// the window that arrives while the last output of a response is written, to a client that sends nothing else: the
// rest of the response leaves when that output does
static void test_server_events_window_writing (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 half[] = { SERVER_TEST_EXACT_SIZE / 2 };

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_io_threads (server->cerver, 1);
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, half, 1);

	static EventTask task;
	(void) memset (&task, 0, sizeof (EventTask));
	task.owner = server->cerver->event_loops->loops[0];
	task.run = server_events_small_buffer;
	event_loop_task_push (server->cerver->event_loops->loops[0], &task);
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);
	http2_client_request (&client, 1, "GET", "/large", NULL, 0, true);

	// the output waits for the client, that opens the window before it reads
	(void) usleep ((useconds_t) (HTTP2_TEST_CLIENT_QUIET * SERVER_TEST_MICROSECONDS));
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_LARGE_SIZE);
	(void) usleep ((useconds_t) (HTTP2_TEST_CLIENT_QUIET * SERVER_TEST_MICROSECONDS));

	size_t received = 0;
	bool ended = false;
	while (!ended) {
		Http2TestFrame frame;
		test_check (http2_client_next (&client, &frame, SERVER_TEST_EXACT_TIMEOUT), "the rest of the response did not arrive");

		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;
		else test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, "the response did not end");

		ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);
		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (received, SERVER_TEST_LARGE_SIZE, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// the whole response is in the queue before the handler ends
static void server_events_late_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, server_test_released, strlen (server_test_released));

	test_counter_add (&server_large_started);

	(void) pthread_mutex_lock (&server_gate_mutex);
	test_wait_until_with (server_gate_open, test_wait_pause_unlocked (&server_gate_mutex));
	(void) pthread_mutex_unlock (&server_gate_mutex);

}

static size_t server_events_wait_failed (const ServerTest *server) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	size_t failed = CERVER_STATS_GET (server->http_cerver->n_failed_responses);
	while (!failed && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		failed = CERVER_STATS_GET (server->http_cerver->n_failed_responses);
	}

	return failed;

}

// a client resets the stream of a response that waits in the queue, before its handler ends: it failed, once
static void test_server_events_output_reset (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_route_register (server->http_cerver, http_route_create (REQUEST_METHOD_GET, "late", server_events_late_handler));
	server_test_run (server);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);
	http2_client_request (&client, 1, "GET", "/late", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	// its head does not need a window
	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	// the server took the reset when it answers what comes after it
	Http2TestResponse after;
	http2_client_response_init (&after, 3);
	http2_client_request (&client, 3, "HEAD", "/missing", NULL, 0, true);
	test_check (http2_client_collect (&client, &after, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the reset was not taken");
	http2_client_response_end (&after);

	server_gate_release ();
	test_check_unsigned_eq ((unsigned int) server_events_wait_failed (server), 1, "the response that was reset did not fail");

	// the jobs of the connection are over when it is
	http2_client_close (&client);
	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, NULL);
	test_check_unsigned_eq (
		(unsigned int) CERVER_STATS_GET (server->http_cerver->n_failed_responses), 1, "the response was counted again"
	);

	server_test_stop (server);

}

// a client that always has something ready for the loop does not keep its connection from its times
static void test_server_events_busy_timeout (void) {

	const unsigned int timeout = test_milliseconds (SERVER_TEST_SEND_TIMEOUT);

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, timeout);
	cerver_set_io_threads (server->cerver, 1);
	server_test_run (server);

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);
	http2_client_request (&client, 3, "POST", "/pieces/sum", NULL, 0, false);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);

	// in each step where a timer is due, the connection has bytes
	const unsigned int steps = (timeout * 2) / SERVER_TEST_LATE_STEP;
	for (unsigned int step = 0; (step < steps) && !server_test_stats (server).n_stream_errors; step++) {
		test_late_begin (server->cerver->event_loops->loops[0]);
		http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 3, "busy", strlen ("busy"));
		test_late_end (SERVER_TEST_LATE_STEP);
	}

	test_check_unsigned_eq (server_test_stats (server).n_stream_errors, 1, "the time of the response did not end");
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the stream was not reset");
	test_check_true (response.reset);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// without a time to wait for a place in its pool, a request still waits for its turn in the connection: the pool has
// free threads
static void test_server_events_queue_turn (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_overload_wait_timeout (server->cerver, 0);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 streams[] = { 1, 3, 5 };
	server_test_request_queue (&client, streams, SERVER_TEST_POOL_STREAMS);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	// more than a tick of the timers of the loop
	test_check (http2_client_quiet (&client, SERVER_TEST_LATE_STEP * 2), "a request that waits for its turn was answered");

	server_gate_release ();
	server_test_check_released (&client, streams, SERVER_TEST_POOL_STREAMS);

	http2_client_close (&client);
	server_test_stop (server);

}

// a client with open windows that does not read: its connection ends after the time of a send, and each response that
// it did not take counts as failed
static void test_server_events_output_stuck (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 open[] = { SERVER_TEST_STUCK_WINDOW };

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_SEND_TIMEOUT));
	server_test_run (server);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, open, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);

	for (unsigned int index = 0; index < SERVER_TEST_STUCK_STREAMS; index++) {
		http2_client_request (&client, (2 * index) + 1, "GET", "/large", NULL, 0, true);
	}

	// nothing is read: the socket fills, and the connection ends without a frame that says it
	test_check_unsigned_eq (server_test_wait_active (server, 0), 0, "the connection did not end");
	test_check (
		CERVER_STATS_GET (server->http_cerver->n_failed_responses) > 0, "the responses that were not taken did not fail"
	);

	http2_client_close (&client);
	server_test_stop (server);

}

// more clients than threads that do not take their responses do not keep the pool from the others
static void test_server_events_held_clients (void) {

	ServerTest *server = server_test_start (NULL);
	server_gate_reset ();
	server_gate_release ();

	Http2TestClient clients[SERVER_TEST_HELD_CLIENTS];

	for (unsigned int index = 0; index < SERVER_TEST_HELD_CLIENTS; index++) {
		server_events_open_closed (&clients[index], server->port);

		for (u32 stream = 0; stream < SERVER_TEST_HELD_STREAMS; stream++) {
			http2_client_request (&clients[index], (2 * stream) + 1, "GET", "/block", NULL, 0, true);
		}
	}

	const unsigned int expected = SERVER_TEST_HELD_CLIENTS * SERVER_TEST_HELD_STREAMS;
	test_check_unsigned_eq (test_wait_counter (&server_block_ended, expected, TEST_WAIT_SECONDS), expected, NULL);

	server_test_check_prompt (server->port);

	for (unsigned int index = 0; index < SERVER_TEST_HELD_CLIENTS; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// a request that waits longer than the time of its pool is answered with 503, like one of HTTP/1.1
static void test_server_events_queue_wait (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_overload_wait_timeout (server->cerver, SERVER_TEST_POOL_WAIT);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 running[] = { 1, 3 };
	static const u32 waiting[] = { 5 };

	server_test_request_queue (&client, running, SERVER_TEST_MAX_RUNNING);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	server_test_request_queue (&client, waiting, 1);

	Http2TestResponse response;
	http2_client_response_init (&response, waiting[0]);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the request that waited was not answered");
	test_check_unsigned_eq (response.status, 503, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq (
		(unsigned int) CERVER_STATS_GET (server->cerver->stats->total_rejected_connections), 1, "the 503 was not counted"
	);

	server_gate_release ();
	server_test_check_released (&client, running, SERVER_TEST_MAX_RUNNING);
	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, NULL);

	server_test_check_json (&client, 7);

	http2_client_close (&client);
	server_test_stop (server);

}

// a WebSocket that ended leaves its last messages in its stream: a client that never opens its window for them has the
// time of a response, and the connection goes on
static void test_server_events_tunnel_timeout (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_SEND_TIMEOUT));
	server_test_run (server);

	server_tunnel_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	server_tunnel_open_path (&client, 1, server_tunnel_bye_path);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_tunnel_normal_close, sizeof (server_tunnel_normal_close));

	server_tunnel_wait_close (SERVER_TUNNEL_NORMAL);
	http2_client_expect_reset (&client, 1, HTTP2_ERROR_CANCEL);

	Http2TestResponse response;
	http2_client_response_init (&response, 3);
	http2_client_request (&client, 3, "HEAD", "/missing", NULL, 0, true);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not go on");
	test_check_unsigned_eq (response.status, 404, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// a pool that is full and does not wait answers the head of an upload: its client does not send the body
static void test_server_events_queue_head (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_thpool_queue_size (server->cerver, SERVER_TEST_HEAD_QUEUE);
	cerver_set_overload_policy (server->cerver, CERVER_OVERLOAD_POLICY_REJECT);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	// the threads take the first requests before the other ones fill the queue, so none of them is rejected
	Http2TestClient clients[SERVER_TEST_HEAD_CLIENTS];
	for (unsigned int index = 0; index < SERVER_TEST_HEAD_CLIENTS; index++) {
		http2_client_connect (&clients[index], server->port);
		for (u32 stream_id = 1; stream_id < (SERVER_TEST_MAX_RUNNING * 2); stream_id += 2) {
			http2_client_request (&clients[index], stream_id, "GET", "/queue", NULL, 0, true);
		}

		if (index < SERVER_TEST_HEAD_THREADS) server_test_wait_started ((index + 1) * SERVER_TEST_MAX_RUNNING);
	}

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (!thpool_is_full (server->cerver->thpool) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);
	test_check_true (thpool_is_full (server->cerver->thpool));

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "POST", "/upload", NULL, 0, false);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the head of the upload was not answered");
	test_check_unsigned_eq (response.status, 503, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq ((unsigned int) CERVER_STATS_GET (server->cerver->stats->total_rejected_connections), 1, NULL);

	server_gate_release ();
	for (unsigned int index = 0; index < SERVER_TEST_HEAD_CLIENTS; index++) http2_client_close (&clients[index]);

	http2_client_close (&client);
	server_test_stop (server);

}

// the time of the drain ends the responses that still wait for the window of their client
static void test_server_events_drain_output (void) {

	__atomic_store_n (&server_pieces_failed, 0, __ATOMIC_SEQ_CST);

	ServerTest *server = server_test_drain_start ();
	server_gate_reset ();
	server_gate_release ();
	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);
	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_block_ended, 1, TEST_WAIT_SECONDS), 1, NULL);

	server_test_drain_end (server, 0);

	http2_client_close (&client);
	server_test_check_fds (server);

}

// a handler that still works when the time of the drain ends has the grace of the cerver: its client gets the response
static void test_server_events_drain_grace (void) {

	ServerTest *server = server_test_drain_start ();
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.keep_goaways = true;
	client.answer_pings = true;
	http2_client_request (&client, 1, "GET", "/queue", NULL, 0, true);
	server_test_wait_started (1);

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, server), 0, NULL);

	// the two GOAWAY of a connection that ends without an error
	http2_client_wait_goaways (&client, 2);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (!http_cerver_drain_is_expired (server->http_cerver) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);
	test_check_true (http_cerver_drain_is_expired (server->http_cerver));

	// the loop saw the end of the time before the handler answers
	(void) usleep ((useconds_t) (HTTP2_TEST_CLIENT_QUIET * SERVER_TEST_MICROSECONDS));
	server_gate_release ();

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response of the grace did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	http2_client_close (&client);
	server_test_check_fds (server);

}

// the responses that wait in their queues when the cerver stops arrive before the connection ends
static void test_server_events_shutdown_output (void) {

	ServerTest *server = server_test_start_single ();
	server_gate_reset ();
	server_gate_release ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);
	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_block_ended, 1, TEST_WAIT_SECONDS), 1, NULL);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check_false (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_QUIET));

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, server_test_stopper, server), 0, NULL);

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);
	http2_client_frame_delete (&frame);

	server_events_open_window (&client, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response was lost");
	server_test_check_body (&response, server_test_released, strlen (server_test_released));
	http2_client_response_end (&response);

	test_check (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not end");
	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	http2_client_close (&client);
	server_test_check_fds (server);

}

// a task that keeps the thread of a loop until the test lets it go
typedef struct ServerTestHold {

	EventTask task;
	EventLoopGroup *group;

	// 1 when the loop runs the task, and when the test lets it go; with __atomic
	unsigned int held;
	unsigned int released;

	// 1 when the group said that its loops are quiet
	unsigned int quiet;

} ServerTestHold;

static void server_events_hold (EventTask *task) {

	ServerTestHold *hold = (ServerTestHold *) task->owner;

	__atomic_store_n (&hold->held, 1, __ATOMIC_SEQ_CST);
	test_wait_until_with (__atomic_load_n (&hold->released, __ATOMIC_SEQ_CST), (void) sched_yield ());

}

static void *server_events_quiesce (void *hold_ptr) {

	ServerTestHold *hold = (ServerTestHold *) hold_ptr;

	test_check_true (event_loop_group_quiesce (hold->group, false, EVENT_LOOP_GROUP_NO_DEADLINE));
	__atomic_store_n (&hold->quiet, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

// the pools of a cerver that stops wait until each loop told its clients that their connections end: before that,
// a client can send a request that needs a thread
static void test_server_events_shutdown_seen (void) {

	ServerTest *server = server_test_start_single ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	ServerTestHold hold;
	(void) memset (&hold, 0, sizeof (ServerTestHold));
	hold.group = server->cerver->event_loops;
	hold.task.owner = &hold;
	hold.task.run = server_events_hold;

	event_loop_task_push (hold.group->loops[0], &hold.task);
	test_wait_until_with (__atomic_load_n (&hold.held, __ATOMIC_SEQ_CST), (void) sched_yield ());

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_events_quiesce, &hold), 0, NULL);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "a loop that is held sent a frame");
	test_check_unsigned_eq (__atomic_load_n (&hold.quiet, __ATOMIC_SEQ_CST), 0, "a loop that did not see the stop is quiet");

	__atomic_store_n (&hold.released, 1, __ATOMIC_SEQ_CST);
	http2_client_expect_goaway (&client, HTTP2_ERROR_NO_ERROR);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	http2_client_close (&client);
	server_test_stop (server);

}

// the next request of an idle connection arrives when its loop fell behind, after the time that the connection
// waits: it is handled
static void test_server_events_late_idle (void) {

	const unsigned int timeout = test_milliseconds (SERVER_TEST_IDLE_TIMEOUT);

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_keep_alive_timeout_milliseconds (server->http_cerver, timeout);
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_test_check_json (&client, 1);

	test_late_begin (server->cerver->event_loops->loops[0]);
	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);
	test_late_end (timeout * 2);

	Http2TestResponse response;
	http2_client_response_init (&response, 3);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the late request was not answered");
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// the end of a body arrives when its loop fell behind, after the time of its request: it is handled
static void test_server_events_late_body (void) {

	const unsigned int timeout = test_milliseconds (SERVER_TEST_IDLE_TIMEOUT);

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_request_timeout_milliseconds (server->http_cerver, timeout);
	server_test_run (server);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	http2_client_request (&client, 1, "POST", "/echo", NULL, 0, false);

	// the loop has the head of the request
	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 3);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the first request was not answered");
	http2_client_response_end (&response);

	test_late_begin (server->cerver->event_loops->loops[0]);
	http2_client_send_data (&client, 1, (const u8 *) "late", strlen ("late"), true);
	test_late_end (timeout * 2);

	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the late body was not answered");
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);
	server_test_stop (server);

}

// a ping of the cerver in the stream of a WebSocket, returns the size of its payload
static size_t server_tunnel_read_ping (Http2TestClient *client, const u32 stream_id, u8 *payload) {

	Http2TestFrame frame;
	http2_client_expect (client, &frame);

	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
	test_check_unsigned_eq (frame.header.stream_id, stream_id, NULL);
	test_check (frame.header.length >= SERVER_TUNNEL_HEAD_SIZE, "the ping has no head");
	test_check_unsigned_eq (frame.payload[0], SERVER_TUNNEL_FINAL | HTTP_WEB_SOCKET_OPCODE_PING, NULL);

	const size_t size = frame.header.length - SERVER_TUNNEL_HEAD_SIZE;
	test_check_unsigned_eq (frame.payload[1], size, "the ping is not whole in its frame");
	test_check (size <= SERVER_TUNNEL_FRAME_SIZE, "the ping is larger than expected");
	if (size) (void) memcpy (payload, frame.payload + SERVER_TUNNEL_HEAD_SIZE, size);

	http2_client_frame_delete (&frame);

	return size;

}

// the pong of the client of a WebSocket arrives when its loop fell behind, after the time that it has: it lives
static void test_server_events_late_pong (void) {

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	server_tunnel_open_path (&client, 1, "/ws/ping");

	u8 payload[SERVER_TUNNEL_FRAME_SIZE];
	size_t size = server_tunnel_read_ping (&client, 1, payload);

	test_late_begin (server->cerver->event_loops->loops[0]);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_PONG, payload, size);
	test_late_end (test_milliseconds (SERVER_TUNNEL_PONG_TIMEOUT) * 2);

	// the next one is only sent by a WebSocket that is open
	size = server_tunnel_read_ping (&client, 1, payload);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_PONG, payload, size);

	http2_client_close (&client);
	server_test_stop (server);

}

// connections that wait for nothing end together when their time ends, and one that has a request does not
static void test_server_events_idle (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.goaway_timeout = 0;

	ServerTest *server = server_test_create (&settings, NULL);
	http_cerver_set_keep_alive_timeout_milliseconds (server->http_cerver, SERVER_TEST_IDLE_TIMEOUT);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient busy;
	http2_client_connect (&busy, server->port);

	static const u32 running[] = { 1 };
	server_test_request_queue (&busy, running, 1);
	server_test_wait_started (1);

	Http2TestClient idle[SERVER_TEST_IDLE_CLIENTS];
	for (unsigned int index = 0; index < SERVER_TEST_IDLE_CLIENTS; index++) http2_client_connect (&idle[index], server->port);

	for (unsigned int index = 0; index < SERVER_TEST_IDLE_CLIENTS; index++) {
		http2_client_expect_goaway (&idle[index], HTTP2_ERROR_NO_ERROR);
		http2_client_close (&idle[index]);
	}

	test_check_unsigned_eq (server_test_wait_active (server, 1), 1, "the connection with a request ended");

	server_gate_release ();
	server_test_check_released (&busy, running, 1);

	// its time starts when its last stream ended
	http2_client_expect_goaway (&busy, HTTP2_ERROR_NO_ERROR);
	http2_client_close (&busy);

	server_test_stop (server);

}

// at the limit of connections, a new one takes the place of the one that has been idle the longest
static void test_server_events_evict (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_io_threads (server->cerver, 1);
	cerver_set_max_connections (server->cerver, SERVER_TEST_MAX_CONNECTIONS);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient busy;
	http2_client_connect (&busy, server->port);

	static const u32 running[] = { 1 };
	server_test_request_queue (&busy, running, 1);
	server_test_wait_started (1);

	Http2TestClient first;
	http2_client_connect (&first, server->port);
	server_test_check_json (&first, 1);

	Http2TestClient second;
	http2_client_connect (&second, server->port);
	server_test_check_json (&second, 1);

	http2_client_expect_goaway (&first, HTTP2_ERROR_NO_ERROR);
	http2_client_close (&first);

	server_test_check_json (&second, 3);

	server_gate_release ();
	server_test_check_released (&busy, running, 1);

	http2_client_close (&second);
	http2_client_close (&busy);
	server_test_stop (server);

}

// a connection uses a part of the threads of each pool: the requests that fill its part of one of them do not keep
// the ones of the other pool from their threads
static void test_server_events_pools (void) {

	ServerTest *server = server_test_create (NULL, NULL);

	test_check_ptr (http_cerver_pool_create (server->http_cerver, server_test_pool, SERVER_TEST_THREADS));

	HttpGroup *group = http_cerver_group_create (server->http_cerver, server_test_pool);
	test_check_ptr (group);
	http_group_set_pool (group, server_test_pool);
	test_check_ptr (http_group_get (group, "queue", server_test_queue_handler));

	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	static const u32 slow[] = { 1, 3, 5 };
	for (unsigned int index = 0; index < SERVER_TEST_POOL_STREAMS; index++) {
		http2_client_request (&client, slow[index], "GET", "/slow/queue", NULL, 0, true);
	}

	server_test_wait_started (SERVER_TEST_MAX_RUNNING);
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "a stream that waits was answered");
	test_check_unsigned_eq (__atomic_load_n (&server_queue_started, __ATOMIC_SEQ_CST), SERVER_TEST_MAX_RUNNING, NULL);

	// the default pool is free for the same connection
	server_test_check_json (&client, 7);

	server_gate_release ();
	server_test_check_released (&client, slow, SERVER_TEST_POOL_STREAMS);

	http2_client_close (&client);
	server_test_stop (server);

}

// the listeners in an event loop: the ALPN of the one with its own TLS, the preface of the one in clear text, and the
// one that redirects each stream
static void test_server_events_listeners (void) {

	TestCertificates certificates;
	test_certificates_create (&certificates);

	server_test_listeners (&certificates);
	server_test_listeners_routes (&certificates);

	test_certificates_delete (&certificates);

}

// the time of processor of every thread of the process
static double server_events_cpu (void) {

	struct timespec used = { 0, 0 };
	(void) clock_gettime (CLOCK_PROCESS_CPUTIME_ID, &used);

	return (double) used.tv_sec + ((double) used.tv_nsec / SERVER_EVENTS_NANOSECONDS);

}

// a thread that waits for a place in the queue of its stream sleeps, and so does the loop: the client gives no window
static void test_server_events_output_quiet (void) {

	ServerTest *server = server_test_start (NULL);
	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	Http2TestResponse responses[SERVER_EVENTS_QUIET_STREAMS];
	for (unsigned int index = 0; index < SERVER_EVENTS_QUIET_STREAMS; index++) {
		http2_client_response_init (&responses[index], (2 * index) + 1);
		http2_client_request (&client, responses[index].stream_id, "GET", "/counted", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_EVENTS_QUIET_STREAMS, TEST_WAIT_SECONDS), SERVER_EVENTS_QUIET_STREAMS, NULL
	);
	(void) usleep (SERVER_EVENTS_QUIET_MICROSECONDS);

	const double before = server_events_cpu ();
	(void) usleep (SERVER_EVENTS_QUIET_MICROSECONDS);
	const double used = server_events_cpu () - before;

	test_check_unsigned_eq (__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST), 0, "the response did not wait");
	if (used > SERVER_EVENTS_QUIET_CPU) (void) fprintf (stderr, "%.3f seconds of processor were used\n", used);
	test_check (used <= SERVER_EVENTS_QUIET_CPU, "a response that waits uses the processor");

	// the threads that sleep are woken when the window opens
	for (unsigned int index = 0; index < SERVER_EVENTS_QUIET_STREAMS; index++) {
		server_events_open_window (&client, responses[index].stream_id);
	}

	test_check (
		http2_client_collect (&client, responses, SERVER_EVENTS_QUIET_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive"
	);

	for (unsigned int index = 0; index < SERVER_EVENTS_QUIET_STREAMS; index++) {
		server_test_check_body (&responses[index], server_test_large, SERVER_TEST_LARGE_SIZE);
		http2_client_response_end (&responses[index]);
	}

	http2_client_close (&client);
	server_test_stop (server);

}

#pragma endregion

#pragma region order

// the DATA frames of a turn whose streams are checked, and the bytes that let them out
#define SERVER_ORDER_FRAMES					8
#define SERVER_ORDER_WINDOW					(SERVER_ORDER_FRAMES * HTTP2_FRAME_DEFAULT_MAX_SIZE)

// the frames in a row of a stream in its turn: a thread sends some before it wakes up the one of the next stream
#define SERVER_ORDER_TURN_LOOP				1
#define SERVER_ORDER_TURN_THREADS			2

// a piece of a file can be in two frames
#define SERVER_ORDER_MAX_FRAMES				(SERVER_ORDER_FRAMES * 3)

// less than what a WebSocket and a response have to send, so one of them could take it all
#define SERVER_ORDER_SHARED_WINDOW			(SERVER_ORDER_WINDOW >> 1)
#define SERVER_ORDER_SHARED_FRAMES			3

// the window of the streams: only the one of the connection holds them
#define SERVER_ORDER_STREAM_WINDOW			(1 << 20)

#define SERVER_ORDER_STREAMS				2

// the streams that are queued after the one with the lowest priority
#define SERVER_ORDER_QUEUED					4

// the responses that wait at once in a connection, that uses a half of the threads
#define SERVER_ORDER_MANY					6
#define SERVER_ORDER_MANY_THREADS			(SERVER_ORDER_MANY * 2)

// some turns of each response, and the most threads that wake up in them: one in each turn, and all of them with the
// window, with a margin that is less than what turns of one frame need
#define SERVER_ORDER_WAKES_TURNS			(SERVER_ORDER_MANY * 4)
#define SERVER_ORDER_WAKES_WINDOW			(SERVER_ORDER_WAKES_TURNS * SERVER_ORDER_TURN_THREADS * HTTP2_FRAME_DEFAULT_MAX_SIZE)
#define SERVER_ORDER_WAKES_MAX				(SERVER_ORDER_WAKES_TURNS + (SERVER_ORDER_MANY * 3))

// the times that a WebSocket waits behind a small response, how many can be late, and after how long
#define SERVER_ORDER_REST_ROUNDS			16
#define SERVER_ORDER_REST_LATE				1
#define SERVER_ORDER_REST_SECONDS			0.128

// the ids of the two streams of a check
#define SERVER_ORDER_FIRST					1
#define SERVER_ORDER_SECOND					3

// two large responses that share a connection, and which one gets its window
typedef struct ServerOrder {

	const char *name;

	// the path and the priority header of the requests, NULL without it
	const char *paths[SERVER_ORDER_STREAMS];
	const char *priorities[SERVER_ORDER_STREAMS];

	// a PRIORITY_UPDATE of a stream before the requests, and one while both responses wait
	u32 updated;
	const char *early;
	const char *late;

	// the stream that gets every frame, 0 when they take turns
	u32 expected;

} ServerOrder;

// each order whose winner is one stream is also checked the other way: the same stream never wins both
static const ServerOrder server_orders[] = {
	{ "urgency", { "/large", "/large" }, { "u=5", "u=1" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "urgency, the other way", { "/large", "/large" }, { "u=1", "u=5" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "urgency of a file", { "/large", "/file" }, { "u=5", "u=1" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "urgency of a file, the other way", { "/file", "/large" }, { "u=1", "u=5" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "serial files", { "/file", "/file" }, { "u=3", "u=3" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "urgency of incremental ones", { "/large", "/large" }, { "u=5, i", "u=1, i" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "urgency of incremental ones, the other way", { "/large", "/large" }, { "u=1, i", "u=5, i" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "early update", { "/large", "/large" }, { NULL, NULL }, SERVER_ORDER_SECOND, "u=0", NULL, SERVER_ORDER_SECOND },
	{ "early update, the other way", { "/large", "/large" }, { NULL, NULL }, SERVER_ORDER_FIRST, "u=0", NULL, SERVER_ORDER_FIRST },
	{ "early update over the header", { "/large", "/large" }, { "u=2", "u=7" }, SERVER_ORDER_SECOND, "u=0", NULL, SERVER_ORDER_SECOND },
	{ "early update over the header, the other way", { "/large", "/large" }, { "u=7", "u=2" }, SERVER_ORDER_FIRST, "u=0", NULL, SERVER_ORDER_FIRST },
	{ "late update", { "/large", "/large" }, { "u=1", "u=5" }, SERVER_ORDER_SECOND, NULL, "u=0", SERVER_ORDER_SECOND },
	{ "late update, the other way", { "/large", "/large" }, { "u=5", "u=1" }, SERVER_ORDER_FIRST, NULL, "u=0", SERVER_ORDER_FIRST },
	{ "late update of a file", { "/file", "/file" }, { "u=1", "u=5" }, SERVER_ORDER_SECOND, NULL, "u=0", SERVER_ORDER_SECOND },
	{ "late update of a file, the other way", { "/file", "/file" }, { "u=5", "u=1" }, SERVER_ORDER_FIRST, NULL, "u=0", SERVER_ORDER_FIRST },
	{ "route over the client", { "/large", "/order/urgent" }, { "u=2", "u=7" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "route over the client, the other way", { "/order/urgent", "/large" }, { "u=7", "u=2" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "response over the route", { "/order/late", "/large" }, { "u=0", "u=5" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "response over the route, the other way", { "/large", "/order/late" }, { "u=5", "u=0" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "incremental route", { "/order/shared", "/order/shared" }, { "u=3", "u=3" }, 0, NULL, NULL, 0 },
	{ "response without an urgency", { "/order/turns", "/large" }, { "u=5", "u=1" }, 0, NULL, NULL, SERVER_ORDER_SECOND },
	{ "response without an urgency, the other way", { "/large", "/order/turns" }, { "u=1", "u=5" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "incremental response", { "/order/turns", "/order/turns" }, { "u=3", "u=3" }, 0, NULL, NULL, 0 },
	{ "response with only an urgency", { "/order/least", "/order/least" }, { "i", "i" }, 0, NULL, NULL, 0 },
	{ "serial", { "/large", "/large" }, { "u=3", "u=3" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "one signal", { "/large", "/large" }, { NULL, "u=3" }, 0, NULL, NULL, SERVER_ORDER_FIRST },
	{ "incremental", { "/large", "/large" }, { "i", "i" }, 0, NULL, NULL, 0 },
	{ "without a signal", { "/large", "/large" }, { NULL, NULL }, 0, NULL, NULL, 0 },
	{ "late update to incremental", { "/large", "/large" }, { "i", "u=3" }, SERVER_ORDER_SECOND, NULL, "i", 0 }
};

#define SERVER_ORDER_COUNT					(sizeof (server_orders) / sizeof (server_orders[0]))

// the connection of the last request, it lives until its client closes it
static Http2Connection *server_order_connection = NULL;

static HttpMiddlewareResult server_order_before (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	__atomic_store_n (&server_order_connection, http_receive->http2->connection, __ATOMIC_SEQ_CST);

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

static unsigned int server_order_queued (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);
	const unsigned int queued = connection->scheduler.n_queued;
	(void) pthread_mutex_unlock (&connection->mutex);

	return queued;

}

// a response whose head arrived can still read its file: the window of the connection opens once each one waits for it
static void server_order_wait_queued (const unsigned int expected, const double deadline) {

	Http2Connection *connection = __atomic_load_n (&server_order_connection, __ATOMIC_SEQ_CST);
	test_check_ptr (connection);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	while ((server_order_queued (connection) < expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	test_check_unsigned_eq (server_order_queued (connection), expected, "a response does not wait for the window");

}

static void server_order_request (
	Http2TestClient *client, const u32 stream_id, const char *path, const char *priority
) {

	const Http2TestField field = { "priority", priority };
	http2_client_request (client, stream_id, "GET", path, &field, priority ? 1 : 0, true);

}

static void server_order_update (Http2TestClient *client, const u32 stream_id, const char *priority) {

	u8 payload[HTTP2_FRAME_WORD_SIZE + HTTP2_PRIORITY_VALUE_SIZE];
	const size_t length = strlen (priority);

	http2_frame_word_write (payload, stream_id);
	(void) memcpy (payload + HTTP2_FRAME_WORD_SIZE, priority, length);

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PRIORITY_UPDATE, 0, 0, payload, HTTP2_FRAME_WORD_SIZE + length);

}

// waits for the heads of the responses and the whole window of the connection, and then for all of them in the queue
static void server_order_wait (Http2TestClient *client, Http2TestResponse *responses, const unsigned int count) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	bool arrived = false;
	while (!arrived && (test_wait_now () < deadline)) {
		test_check_false (http2_client_collect (client, responses, count, HTTP2_TEST_CLIENT_QUIET));

		size_t received = 0;
		unsigned int heads = 0;
		for (unsigned int index = 0; index < count; index++) {
			received += responses[index].body_size;
			if (responses[index].status) heads += 1;
		}

		arrived = (heads == count) && (received >= HTTP2_WINDOW_DEFAULT_SIZE);
	}

	size_t received = 0;
	for (unsigned int index = 0; index < count; index++) {
		test_check_unsigned_eq (responses[index].status, 200, "the head of a response did not arrive");
		received += responses[index].body_size;
	}

	test_check_unsigned_eq (received, HTTP2_WINDOW_DEFAULT_SIZE, "the data is not the window of the connection");

	server_order_wait_queued (count, deadline);

}

// opens the window of the connection for some frames, and checks the stream of each one
static void server_order_check_frames (Http2TestClient *client, const ServerOrder *order) {

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_ORDER_WINDOW);

	u32 streams[SERVER_ORDER_MAX_FRAMES];

	// the frames of a file end where its pieces do
	bool right = true;
	size_t received = 0;
	unsigned int count = 0;
	unsigned int in_row = 0;
	const unsigned int turn = (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) ?
		SERVER_ORDER_TURN_LOOP : SERVER_ORDER_TURN_THREADS;
	while ((received < SERVER_ORDER_WINDOW) && (count < SERVER_ORDER_MAX_FRAMES)) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_DATA, NULL);
		if (!order->expected) test_check_unsigned_eq (frame.header.length, HTTP2_FRAME_DEFAULT_MAX_SIZE, NULL);

		received += frame.header.length;
		streams[count] = frame.header.stream_id;
		http2_client_frame_delete (&frame);

		if (order->expected) right = right && (streams[count] == order->expected);

		else {
			in_row = (count && (streams[count] == streams[count - 1])) ? (in_row + 1) : 1;
			right = right && (in_row <= turn);
		}

		count += 1;
	}

	test_check_unsigned_eq (received, SERVER_ORDER_WINDOW, NULL);

	if (!right) {
		(void) fprintf (stderr, "the order of \"%s\" is", order->name);
		for (unsigned int index = 0; index < count; index++) (void) fprintf (stderr, " %u", streams[index]);
		(void) fprintf (stderr, "\n");
	}

	test_check (right, "the DATA frames are not in the order of their priorities");

}

static void server_order_check (const u16 port, const ServerOrder *order) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_ORDER_STREAM_WINDOW };

	Http2TestClient client;
	http2_client_open (&client, port);
	http2_client_start (&client, ids, values, 1);

	if (order->early) server_order_update (&client, order->updated, order->early);

	Http2TestResponse responses[SERVER_ORDER_STREAMS];
	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) {
		http2_client_response_init (&responses[index], (2 * index) + 1);
		server_order_request (&client, (2 * index) + 1, order->paths[index], order->priorities[index]);
	}

	// both responses wait for the window of the connection
	client.auto_window = false;
	server_order_wait (&client, responses, SERVER_ORDER_STREAMS);

	if (order->late) {
		server_order_update (&client, order->updated, order->late);
		server_test_sync (&client);
	}

	server_order_check_frames (&client, order);

	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) http2_client_response_end (&responses[index]);
	http2_client_close (&client);

}

// the DATA of the responses of a connection leaves in the order of their priorities (RFC 9218 section 10)
static void test_server_order (void) {

	server_test_file_create (SERVER_TEST_LARGE_SIZE);
	ServerTest *server = server_test_create (NULL, NULL);
	test_check_unsigned_eq (http_cerver_add_before (server->http_cerver, server_order_before), 0, NULL);
	server_test_run (server);

	for (size_t index = 0; index < SERVER_ORDER_COUNT; index++) server_order_check (server->port, &server_orders[index]);

	server_test_stop (server);

	(void) unlink (server_test_file);

}

// a response that waits for the window of its own stream does not hold the ones that are less urgent
static void test_server_order_closed_stream (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { 0 };

	ServerTest *server = server_test_start (NULL);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);

	server_order_request (&client, SERVER_ORDER_FIRST, "/json", "u=0");
	server_order_request (&client, SERVER_ORDER_SECOND, "/json", "u=7");

	Http2TestResponse responses[SERVER_ORDER_STREAMS];
	http2_client_response_init (&responses[0], SERVER_ORDER_FIRST);
	http2_client_response_init (&responses[1], SERVER_ORDER_SECOND);
	test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, SERVER_ORDER_SECOND, SERVER_TEST_SMALL_WINDOW);
	test_check (
		http2_client_collect (&client, &responses[1], 1, HTTP2_TEST_CLIENT_TIMEOUT),
		"a stream without a window held a less urgent one"
	);
	test_check_false (responses[0].ended);

	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) http2_client_response_end (&responses[index]);
	http2_client_close (&client);
	server_test_stop (server);

}

// a cerver with a thread for each one of the responses that wait at once
static ServerTest *server_order_start_many (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_thpool_n_threads (server->cerver, SERVER_ORDER_MANY_THREADS);
	test_check_unsigned_eq (http_cerver_add_before (server->http_cerver, server_order_before), 0, NULL);
	server_test_run (server);

	return server;

}

// many responses whose heads arrived and whose data waits for the window of the connection
static void server_order_wait_many (Http2TestClient *client, const u16 port, const char *path, const char *priority) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_ORDER_STREAM_WINDOW };

	http2_client_open (client, port);
	http2_client_start (client, ids, values, 1);
	client->auto_window = false;

	Http2TestResponse responses[SERVER_ORDER_MANY];
	http2_client_response_init (&responses[0], SERVER_ORDER_FIRST);
	server_order_request (client, SERVER_ORDER_FIRST, "/large", "i");
	server_order_wait (client, responses, 1);

	for (unsigned int index = 1; index < SERVER_ORDER_MANY; index++) {
		http2_client_response_init (&responses[index], (2 * index) + 1);
		server_order_request (client, (2 * index) + 1, path, priority);
	}

	server_order_wait (client, responses, SERVER_ORDER_MANY);
	for (unsigned int index = 0; index < SERVER_ORDER_MANY; index++) http2_client_response_end (&responses[index]);

}

// the responses that end before their turn does were served too: a large one of their urgency is not left behind them
static void test_server_order_small_serial (void) {

	server_test_file_create (HTTP2_FRAME_DEFAULT_MAX_SIZE);
	ServerTest *server = server_order_start_many ();

	Http2TestClient client;
	server_order_wait_many (&client, server->port, "/file", "u=3");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_ORDER_SHARED_WINDOW);

	bool served = false;
	size_t received = 0;
	while (received < SERVER_ORDER_SHARED_WINDOW) {
		Http2TestFrame frame;
		http2_client_expect (&client, &frame);
		received += frame.header.length;
		served = served || (frame.header.length && (frame.header.stream_id == SERVER_ORDER_FIRST));
		http2_client_frame_delete (&frame);
	}

	test_check (served, "the small responses took every turn");

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

// each turn wakes up the thread of the next stream and not the others, and no stream needs the end of its wait to go on
static void test_server_order_wakes (void) {

	ServerTest *server = server_order_start_many ();

	Http2TestClient client;
	server_order_wait_many (&client, server->port, "/large", "i");

	#ifndef SERVER_HELD_SANITIZED
	__atomic_store_n (&server_waits_woken, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_waits_long, true, __ATOMIC_SEQ_CST);
	#endif

	// the threads that already waited go on with the long waits
	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET * 2), "a frame arrived without a window");

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_ORDER_WAKES_WINDOW);

	size_t received = 0;
	while (received < SERVER_ORDER_WAKES_WINDOW) {
		Http2TestFrame frame;
		http2_client_expect (&client, &frame);
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) received += frame.header.length;
		http2_client_frame_delete (&frame);
	}

	#ifndef SERVER_HELD_SANITIZED
	const unsigned int woken = __atomic_load_n (&server_waits_woken, __ATOMIC_SEQ_CST);
	if (woken > SERVER_ORDER_WAKES_MAX) (void) fprintf (stderr, "%u threads woke up\n", woken);
	test_check (woken <= SERVER_ORDER_WAKES_MAX, "the turns woke up more threads than the ones of the next streams");
	#endif

	// the streams that still wait end with their connection
	http2_client_close (&client);
	server_test_stop (server);

	#ifndef SERVER_HELD_SANITIZED
	__atomic_store_n (&server_waits_long, false, __ATOMIC_SEQ_CST);
	#endif

}

// the requests that wait for the pool start by their urgency, not only by their arrival
static void server_order_check_queue (const u16 port, const char *first, const char *others, const char *update) {

	server_gate_reset ();
	server_order_reset ();

	Http2TestClient client;
	http2_client_connect (&client, port);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	http2_client_request (&client, 3, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (SERVER_TEST_MAX_RUNNING);

	server_order_request (&client, 5, "/order/last", first);
	for (unsigned int index = 0; index < SERVER_ORDER_QUEUED; index++) {
		server_order_request (&client, 7 + (2 * index), "/order/next", others);
	}

	if (update) server_order_update (&client, 5, update);

	server_test_sync (&client);
	server_gate_release ();

	Http2TestResponse responses[SERVER_ORDER_QUEUED + SERVER_TEST_MAX_RUNNING + 1];
	const unsigned int count = SERVER_ORDER_QUEUED + SERVER_TEST_MAX_RUNNING + 1;
	for (unsigned int index = 0; index < count; index++) http2_client_response_init (&responses[index], (2 * index) + 1);
	test_check (http2_client_collect (&client, responses, count, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive");
	for (unsigned int index = 0; index < count; index++) http2_client_response_end (&responses[index]);

	// another one can start together with the last one, on the other thread of the connection
	const unsigned int position = __atomic_load_n (&server_order_last, __ATOMIC_SEQ_CST);
	test_check (position >= SERVER_ORDER_QUEUED, "the least urgent request started before the others");

	http2_client_close (&client);

}

static void test_server_order_queue (void) {

	ServerTest *server = server_test_start (NULL);

	server_order_check_queue (server->port, "u=7", "u=0", NULL);

	// the request was before the others, and an update sends it behind them while it waits
	server_order_check_queue (server->port, "u=3", "u=3", "u=7");

	server_test_stop (server);

}

// the messages of a WebSocket share the connection with a response of their urgency, whatever its client asked for
static void test_server_order_tunnel (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_ORDER_STREAM_WINDOW };

	ServerTest *server = server_test_start (NULL);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);

	server_tunnel_open (&client, SERVER_ORDER_FIRST);

	// a signal of the client: its other streams are not incremental
	server_order_update (&client, SERVER_ORDER_FIRST, "u=3");

	u8 *large = (u8 *) calloc (SERVER_TUNNEL_LARGE_SIZE, 1);
	test_check_ptr (large);
	server_tunnel_send (&client, SERVER_ORDER_FIRST, HTTP_WEB_SOCKET_OPCODE_BINARY, large, SERVER_TUNNEL_LARGE_SIZE);
	free (large);

	server_order_request (&client, SERVER_ORDER_SECOND, "/large", "u=3");

	client.auto_window = false;
	Http2TestResponse responses[SERVER_ORDER_STREAMS];
	http2_client_response_init (&responses[0], SERVER_ORDER_FIRST);
	http2_client_response_init (&responses[1], SERVER_ORDER_SECOND);

	// the head of the WebSocket was read when it opened
	responses[0].n_fields = 1;

	test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));
	test_check_unsigned_eq (responses[1].status, 200, NULL);

	const size_t tunnel = responses[0].body_size;
	const size_t large_size = responses[1].body_size;

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_ORDER_SHARED_WINDOW);
	test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));

	test_check (responses[0].body_size > tunnel, "the WebSocket had no part of the window");
	test_check (responses[1].body_size > large_size, "the response had no part of the window");

	// with a window of a frame each time they take turns
	const size_t tunnel_before = responses[0].body_size;
	const size_t large_before = responses[1].body_size;
	for (unsigned int index = 0; index < SERVER_ORDER_SHARED_FRAMES; index++) {
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_FRAME_DEFAULT_MAX_SIZE);
		test_check_false (http2_client_collect (&client, responses, SERVER_ORDER_STREAMS, HTTP2_TEST_CLIENT_QUIET));
	}

	test_check (responses[0].body_size > tunnel_before, "the WebSocket had no turn");
	test_check (responses[1].body_size > large_before, "the response had no turn");

	for (unsigned int index = 0; index < SERVER_ORDER_STREAMS; index++) http2_client_response_end (&responses[index]);
	http2_client_close (&client);
	server_test_stop (server);

}

// what the client gets until nothing else arrives
static void server_order_take_all (Http2TestClient *client) {

	Http2TestFrame frame;
	while (http2_client_next (client, &frame, HTTP2_TEST_CLIENT_QUIET)) http2_client_frame_delete (&frame);

}

// waits for a frame of DATA of the stream
static void server_order_take_data (Http2TestClient *client, const u32 stream_id) {

	bool taken = false;
	while (!taken) {
		Http2TestFrame frame;
		http2_client_expect (client, &frame);
		taken = (frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.stream_id == stream_id);
		http2_client_frame_delete (&frame);
	}

}

// a WebSocket that left its turn to a small response gets the rest of the window as soon as the response leaves
static void test_server_order_tunnel_rest (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 values[] = { SERVER_ORDER_STREAM_WINDOW };

	ServerTest *server = server_test_start (NULL);

	unsigned int late = 0;
	for (unsigned int index = 0; index < SERVER_ORDER_REST_ROUNDS; index++) {
		server_tunnel_counters_reset ();

		Http2TestClient client;
		http2_client_open (&client, server->port);
		http2_client_start (&client, ids, values, 1);
		server_tunnel_open (&client, SERVER_ORDER_FIRST);

		u8 *large = (u8 *) calloc (SERVER_TUNNEL_LARGE_SIZE, 1);
		test_check_ptr (large);
		server_tunnel_send (&client, SERVER_ORDER_FIRST, HTTP_WEB_SOCKET_OPCODE_BINARY, large, SERVER_TUNNEL_LARGE_SIZE);
		free (large);

		// the WebSocket takes the whole window, then the response waits for it too
		client.auto_window = false;
		server_order_take_all (&client);
		server_order_request (&client, SERVER_ORDER_SECOND, "/json", NULL);
		server_order_take_all (&client);

		const double opened = test_wait_now ();
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_FRAME_DEFAULT_MAX_SIZE);
		server_order_take_data (&client, SERVER_ORDER_FIRST);
		if ((test_wait_now () - opened) > (SERVER_ORDER_REST_SECONDS * test_time_scale ())) late += 1;

		http2_client_close (&client);
	}

	// a machine that is busy can delay some of them
	test_check (late <= SERVER_ORDER_REST_LATE, "the WebSocket waited with an open window");

	server_test_stop (server);

}

// a PRIORITY_UPDATE of a stream that ended changes nothing, one of the stream 0 is an error of the connection, and
// too many of them are an attack
static void test_server_order_updates (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_control_frames = SERVER_TEST_MAX_CONTROL;

	ServerTest *server = server_test_start (&settings);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	server_test_check_json (&client, 1);
	server_order_update (&client, 1, "u=0");
	server_test_check_json (&client, 3);

	server_order_update (&client, 0, "u=0");
	http2_client_expect_goaway (&client, HTTP2_ERROR_PROTOCOL_ERROR);
	http2_client_close (&client);

	http2_client_connect (&client, server->port);
	for (unsigned int index = 0; index < SERVER_TEST_FLOOD; index++) server_order_update (&client, 1, "u=0");
	http2_client_expect_goaway (&client, HTTP2_ERROR_ENHANCE_YOUR_CALM);
	http2_client_close (&client);

	server_test_stop (server);

}

#pragma endregion

// the connection has nothing to do for a while
static void server_test_quiet (Http2TestClient *client) {

	Http2TestFrame frame;
	test_check (!http2_client_next (client, &frame, HTTP2_TEST_CLIENT_QUIET), "a frame arrived in a quiet connection");

}

#pragma region levels

// the most bytes of the queues: two of the large responses do not fit
#define SERVER_EVENTS_LEVEL_OUTPUT			(1 << 19)

// what the client gets until nothing else arrives: the heads of the responses, their data has no window
static void server_events_take_heads (Http2TestClient *client) {

	Http2TestFrame frame;
	while (http2_client_next (client, &frame, HTTP2_TEST_CLIENT_QUIET)) {
		test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
		http2_client_frame_delete (&frame);
	}

}

// the place in the queue of a connection is by urgency: the less urgent responses do not take the one of the others
static void test_server_events_output_urgent (void) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_stream_output = SERVER_EVENTS_LEVEL_OUTPUT;
	settings.max_output = SERVER_EVENTS_LEVEL_OUTPUT;

	ServerTest *server = server_test_start (&settings);

	server_counters_reset ();

	Http2TestClient client;
	server_events_open_closed (&client, server->port);

	// the second one waits for a place: the queue is full
	server_order_request (&client, 1, "/counted", "u=7");
	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);
	server_order_request (&client, 3, "/counted", "u=7");
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 2, TEST_WAIT_SECONDS), 2, NULL);
	server_events_take_heads (&client);
	test_check_unsigned_eq (__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST), 1, "the queue has no limit");

	// a more urgent one does not wait for them
	server_order_request (&client, 5, "/counted", "u=0");
	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 2, TEST_WAIT_SECONDS), 2, "the less urgent ones took its place");

	// the ones of every urgency have a limit together
	server_order_request (&client, 7, "/counted", "u=0");
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 4, TEST_WAIT_SECONDS), 4, NULL);
	server_order_update (&client, 5, "u=7");
	server_events_take_heads (&client);
	test_check_unsigned_eq (__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST), 2, "the queue has no limit for every urgency");

	http2_client_close (&client);

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 4, TEST_WAIT_SECONDS), 4, NULL);

	server_test_stop (server);

}

#pragma endregion

#pragma region drain

// a time that a test never reaches: only the answer of the client ends the first part of the drain
#define SERVER_DRAIN_LONG_TIMEOUT			(1 << 14)

// a time that the tests wait for
#define SERVER_DRAIN_SHORT_TIMEOUT			(1 << 9)

// the most seconds that a frame that waits for nothing can take
#define SERVER_DRAIN_PROMPT_SECONDS			2.0

// the seconds of a drain that ends before the milliseconds that a response has, and the most that it takes
#define SERVER_DRAIN_CUT_SECONDS			1
#define SERVER_DRAIN_UPLOAD_SECONDS			8
#define SERVER_DRAIN_SEND_TIMEOUT			(1 << 14)
#define SERVER_DRAIN_CUT_LIMIT				6.0

// the milliseconds until an idle connection ends
#define SERVER_DRAIN_IDLE_TIMEOUT			(1 << 9)
#define SERVER_DRAIN_SLOW_TIMEOUT			(1 << 11)

// the socket of a client that takes little, the bytes that it reads before a WINDOW_UPDATE, the milliseconds after
// each of its frames, and the ones that the cerver needs to end the connection of a client that reads nothing
#define SERVER_DRAIN_RECEIVE_BUFFER			(1 << 14)
#define SERVER_DRAIN_RECEIVE_UPDATE			(1 << 17)
#define SERVER_DRAIN_RECEIVE_PAUSE			(1 << 7)
#define SERVER_DRAIN_UNREAD_PAUSE			(3 << 10)

// the clients that send requests while the cerver stops, and the requests that each one has at once
#define SERVER_DRAIN_CLIENTS				4
#define SERVER_DRAIN_REQUESTS				4

// the clients whose requests take every thread of the pool
#define SERVER_DRAIN_BLOCKERS				(SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING)

// the cerver looks at a connection whose client left before it stops
#define SERVER_DRAIN_GONE_MICROSECONDS		(1 << 19)

// the last stream of the first GOAWAY: any stream is still taken (RFC 9113 section 6.8)
#define SERVER_DRAIN_ANY_STREAM				HTTP2_STREAM_ID_MAX

static const u8 server_drain_other_ping[HTTP2_FRAME_PING_SIZE] = { 'o', 't', 'h', 'e', 'r', 0, 0, 0 };

static const u8 server_drain_going_away[] = { 0x03, 0xE9 };

#define SERVER_DRAIN_GOING_AWAY				1001

static ServerTest *server_drain_create (const unsigned int goaway_timeout) {

	Http2Settings settings;
	server_test_settings (&settings);
	settings.goaway_timeout = goaway_timeout;

	return server_test_create (&settings, NULL);

}

static ServerTest *server_drain_start (const unsigned int goaway_timeout) {

	ServerTest *server = server_drain_create (goaway_timeout);
	server_test_run (server);

	return server;

}

static void server_drain_connect (Http2TestClient *client, const u16 port) {

	http2_client_connect (client, port);
	client->keep_goaways = true;

}

static void server_drain_stop (ServerTest *server, pthread_t *stopper) {

	test_check_int_eq (pthread_create (stopper, NULL, server_test_stopper, server), 0, NULL);

}

// the connection and its cerver end
static void server_drain_end (ServerTest *server, Http2TestClient *client, const pthread_t stopper) {

	test_check (http2_client_wait_end (client, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not end");
	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

	http2_client_close (client);
	server_test_check_fds (server);

}

static void server_drain_check_response (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

}

// a stream that its client opened before it knew that the cerver stops has its response, and one after the last
// GOAWAY is refused
static void test_server_drain_streams (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_LONG_TIMEOUT);
	server_gate_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (1);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	http2_client_wait_goaways (&client, 1);
	test_check_unsigned_eq (client.goaway_streams[0], SERVER_DRAIN_ANY_STREAM, NULL);

	http2_client_request (&client, 3, "GET", "/json", NULL, 0, true);
	server_drain_check_response (&client, 3);
	test_check_unsigned_eq (client.n_goaways, 1, NULL);
	test_check_unsigned_eq (client.n_pings, 1, NULL);

	// nothing else happens in the connection when the answer arrives: the last GOAWAY leaves by itself
	server_test_quiet (&client);

	const double answered = test_wait_now ();
	http2_client_answer_ping (&client);
	http2_client_wait_goaways (&client, 2);
	test_check ((test_wait_now () - answered) < (SERVER_DRAIN_PROMPT_SECONDS * test_time_scale ()), "the last GOAWAY waited for something else");
	test_check_unsigned_eq (client.goaway_streams[1], 3, NULL);

	http2_client_request (&client, 5, "GET", "/json", NULL, 0, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_REFUSED_STREAM);

	server_gate_release ();
	server_drain_check_response (&client, 1);

	server_drain_end (server, &client, stopper);

}

// the ACK of another PING does not end the first part of the drain
static void test_server_drain_other_ping (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_LONG_TIMEOUT);

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	http2_client_wait_goaways (&client, 1);

	http2_client_send_frame (
		&client, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, server_drain_other_ping, HTTP2_FRAME_PING_SIZE
	);

	test_check (http2_client_quiet (&client, HTTP2_TEST_CLIENT_QUIET), "the ACK of another PING was answered");
	test_check_unsigned_eq (client.n_goaways, 1, NULL);
	test_check_unsigned_eq (client.n_pings, 1, NULL);

	http2_client_answer_ping (&client);
	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], 0, NULL);

	server_drain_end (server, &client, stopper);

}

// a client that never answers the PING has the time of the settings
static void test_server_drain_timeout (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_SHORT_TIMEOUT);

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	http2_client_wait_goaways (&client, 1);
	test_check_unsigned_eq (client.goaway_streams[0], SERVER_DRAIN_ANY_STREAM, NULL);

	const double started = test_wait_now ();
	http2_client_wait_goaways (&client, 2);
	const double waited = (test_wait_now () - started) * SERVER_TEST_MILLISECONDS_PER_SECOND;

	test_check_unsigned_eq (client.goaway_streams[1], 0, NULL);
	test_check (waited > (SERVER_DRAIN_SHORT_TIMEOUT / 2), "the last GOAWAY did not wait for the client");

	server_drain_end (server, &client, stopper);

}

// a server that sends only the last GOAWAY: without the time of the first one, or that rejects what is queued
static void server_drain_check_single (ServerTest *server) {

	server_gate_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (1);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	http2_client_wait_goaways (&client, 1);
	test_check_unsigned_eq (client.goaway_streams[0], 1, NULL);

	server_gate_release ();
	server_drain_check_response (&client, 1);
	test_check_unsigned_eq (client.n_pings, 0, NULL);

	server_drain_end (server, &client, stopper);

}

static void test_server_drain_single (void) {

	server_drain_check_single (server_drain_start (0));

	ServerTest *server = server_drain_create (SERVER_DRAIN_LONG_TIMEOUT);
	cerver_set_drain_policy (server->cerver, CERVER_DRAIN_POLICY_REJECT);
	server_test_run (server);
	server_drain_check_single (server);

}

// a stream that is refused after the last GOAWAY is not in the one of an error that follows it
static void test_server_drain_error (void) {

	ServerTest *server = server_drain_start (0);
	server_gate_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	http2_client_request (&client, 1, "GET", "/block", NULL, 0, true);
	server_gate_wait_blocked (1);

	pthread_t stopper;
	server_drain_stop (server, &stopper);
	http2_client_wait_goaways (&client, 1);

	http2_client_request (&client, 5, "GET", "/json", NULL, 0, true);
	http2_client_expect_reset (&client, 5, HTTP2_ERROR_REFUSED_STREAM);

	// a frame of DATA always has a stream
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_DATA, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);
	client.keep_goaways = false;

	Http2TestFrame frame;
	http2_client_expect (&client, &frame);
	test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_GOAWAY, NULL);
	test_check_unsigned_eq (client.goaway_streams[0], 1, NULL);
	test_check_unsigned_eq (http2_frame_word_read (frame.payload), 1, "the last stream of the connection grew");
	test_check_unsigned_eq (http2_frame_word_read (frame.payload + HTTP2_FRAME_WORD_SIZE), HTTP2_ERROR_PROTOCOL_ERROR, NULL);
	http2_client_frame_delete (&frame);

	server_gate_release ();
	server_drain_end (server, &client, stopper);

}

// the handlers of a client that left do not delay the rejection of the requests that wait in the pool
static void test_server_drain_reject_gone (void) {

	ServerTest *server = server_drain_create (SERVER_DRAIN_LONG_TIMEOUT);
	cerver_set_drain_policy (server->cerver, CERVER_DRAIN_POLICY_REJECT);
	server_test_run (server);
	server_gate_reset ();

	// its connection starts while the pool still has threads
	Http2TestClient waiting;
	server_drain_connect (&waiting, server->port);

	Http2TestClient clients[SERVER_DRAIN_BLOCKERS];
	for (unsigned int index = 0; index < SERVER_DRAIN_BLOCKERS; index++) {
		server_drain_connect (&clients[index], server->port);

		for (unsigned int request = 0; request < SERVER_TEST_MAX_RUNNING; request++) {
			http2_client_request (&clients[index], (2 * request) + 1, "GET", "/block", NULL, 0, true);
		}

		server_gate_wait_blocked ((index + 1) * SERVER_TEST_MAX_RUNNING);
	}

	http2_client_request (&waiting, 1, "GET", "/json", NULL, 0, true);
	server_test_sync (&waiting);

	http2_client_close (&clients[0]);
	(void) usleep (SERVER_DRAIN_GONE_MICROSECONDS);

	pthread_t stopper;
	server_drain_stop (server, &stopper);
	http2_client_expect_reset (&waiting, 1, HTTP2_ERROR_REFUSED_STREAM);

	server_gate_release ();
	http2_client_close (&waiting);
	server_drain_end (server, &clients[1], stopper);

}

// the request that crosses the end of an idle connection has its response
static void test_server_drain_idle (void) {

	ServerTest *server = server_drain_create (SERVER_DRAIN_LONG_TIMEOUT);
	http_cerver_set_idle_timeout_milliseconds (server->http_cerver, SERVER_DRAIN_IDLE_TIMEOUT);
	http_cerver_set_keep_alive_timeout_milliseconds (server->http_cerver, SERVER_DRAIN_IDLE_TIMEOUT);
	server_test_run (server);

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	http2_client_wait_goaways (&client, 1);
	test_check_unsigned_eq (client.goaway_streams[0], SERVER_DRAIN_ANY_STREAM, NULL);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);
	server_drain_check_response (&client, 1);

	http2_client_answer_ping (&client);
	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], 1, NULL);

	test_check (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not end");
	http2_client_close (&client);
	server_test_stop (server);

}

// the time of an idle connection starts when its last request ends, also when its handler took longer than that time
static void test_server_drain_idle_slow (void) {

	const unsigned int idle = SERVER_DRAIN_SLOW_TIMEOUT;

	ServerTest *server = server_drain_create (SERVER_DRAIN_LONG_TIMEOUT);
	http_cerver_set_idle_timeout_milliseconds (server->http_cerver, idle);
	http_cerver_set_keep_alive_timeout_milliseconds (server->http_cerver, idle);
	server_test_run (server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);

	static const u32 ids[] = { 1 };
	server_test_request_queue (&client, ids, 1);
	server_test_wait_started (1);

	test_check (http2_client_quiet (&client, (int) (idle + (idle / 2))), "a connection with a request that runs is not idle");

	const double released = test_wait_now ();
	server_gate_release ();
	server_test_check_released (&client, ids, 1);

	http2_client_wait_goaways (&client, 1);
	test_check (((test_wait_now () - released) * SERVER_TEST_MILLISECONDS_PER_SECOND) >= idle, "the connection was idle before its last request ended");

	http2_client_close (&client);
	server_test_stop (server);

}

static ServerTest *server_drain_receives_start (void) {

	ServerTest *server = server_drain_create (SERVER_DRAIN_SHORT_TIMEOUT);
	http_cerver_set_idle_timeout_milliseconds (server->http_cerver, SERVER_DRAIN_IDLE_TIMEOUT);
	http_cerver_set_keep_alive_timeout_milliseconds (server->http_cerver, SERVER_DRAIN_IDLE_TIMEOUT);
	server_test_run (server);

	return server;

}

// a client with big windows, whose socket takes little: most of the response waits in the one of the cerver
static void server_drain_receives_request (Http2TestClient *client, const u16 port) {

	server_drain_connect (client, port);

	const int buffer = SERVER_DRAIN_RECEIVE_BUFFER;
	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (int)), 0, NULL);

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_LARGE_SIZE);
	http2_client_request (client, 1, "GET", "/large", NULL, 0, true);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_LARGE_SIZE);

}

// reads the response with a pause after each frame of its body, returns the bytes that arrived
static size_t server_drain_receives_read (Http2TestClient *client, const unsigned int pause, const bool updates) {

	size_t received = 0;
	size_t updated = 0;

	bool ended = false;
	Http2TestFrame frame;
	while (!ended && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			received += frame.header.length;
			ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);

			if (updates && !ended && ((received - updated) >= SERVER_DRAIN_RECEIVE_UPDATE)) {
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) (received - updated));
				updated = received;
			}

			if (pause) (void) usleep ((useconds_t) (pause * SERVER_TEST_MICROSECONDS));
		}

		http2_client_frame_delete (&frame);
	}

	return received;

}

// a slow client that still receives its last response is not idle: it has all of it
static void test_server_drain_idle_receives (void) {

	ServerTest *server = server_drain_receives_start ();

	Http2TestClient client;
	server_drain_receives_request (&client, server->port);

	test_check_unsigned_eq (
		server_drain_receives_read (&client, SERVER_DRAIN_RECEIVE_PAUSE, true), SERVER_TEST_LARGE_SIZE,
		"the end of the response was lost"
	);

	http2_client_close (&client);
	server_test_stop (server);

}

// one that reads nothing does not keep its connection: it ended before the client reads what its socket had
static void test_server_drain_idle_unread (void) {

	ServerTest *server = server_drain_receives_start ();

	Http2TestClient client;
	server_drain_receives_request (&client, server->port);

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_DRAIN_UNREAD_PAUSE) * SERVER_TEST_MICROSECONDS));

	test_check_unsigned_eq (server_drain_receives_read (&client, 0, false), SERVER_TEST_LARGE_SIZE, NULL);
	test_check (
		http2_client_wait_end (&client, (int) test_milliseconds (SERVER_DRAIN_IDLE_TIMEOUT / 2)),
		"a client that reads nothing keeps its connection"
	);

	http2_client_close (&client);
	server_test_stop (server);

}

// how a client connects to a cerver that ends its connection while it receives a response
typedef enum ServerTailTls {

	SERVER_TAIL_TLS_NONE		= 0,
	SERVER_TAIL_TLS_USER		= 1,
	SERVER_TAIL_TLS_KERNEL		= 2

} ServerTailTls;

// a cerver whose response is still in its socket after the stream ended, and its client
typedef struct ServerTail {

	ServerTest *server;
	Http2TestClient client;
	TestCertificates certificates;
	ServerTailTls tls;

} ServerTail;

// the milliseconds that a client stops in the middle, the ones that one that reads nothing keeps its connection at
// least and at most, three limits of the wait, the second one shorter than the first update of a client and the third
// one enough for all of them, and the bytes of the socket of a client that takes all of it
#define SERVER_TAIL_STOP					(1 << 11)
#define SERVER_TAIL_UNREAD_LEAST			(3 << 10)
#define SERVER_TAIL_UNREAD_MOST				(6 << 10)
#define SERVER_TAIL_LIMIT					(1 << 10)
#define SERVER_TAIL_SHORT					(1 << 8)
#define SERVER_TAIL_LONG					(1 << 15)
#define SERVER_TAIL_BUFFER					(1 << 20)
#define SERVER_TAIL_CLIENTS					8

static void server_tail_create (ServerTail *tail, const ServerTailTls tls) {

	(void) memset (tail, 0, sizeof (ServerTail));
	tail->tls = tls;

	Http2Settings settings;
	server_test_settings (&settings);
	settings.goaway_timeout = SERVER_DRAIN_SHORT_TIMEOUT;

	TlsSettings *tls_settings = NULL;
	if (tls != SERVER_TAIL_TLS_NONE) {
		test_certificates_create (&tail->certificates);
		tls_settings = server_test_tls_settings (&tail->certificates);
		tls_settings_set_ktls (tls_settings, tls == SERVER_TAIL_TLS_KERNEL);
	}

	tail->server = server_test_create (&settings, tls_settings);

}

// the whole response is in the socket of the cerver, or in the one of the client when it is a big one
static void server_tail_request (ServerTail *tail, Http2TestClient *client, const int buffer) {

	if (tail->tls != SERVER_TAIL_TLS_NONE) {
		http2_client_open_tls (client, server_test_tls_connect (
			tail->server->port, &tail->certificates, server_test_alpn_both, sizeof (server_test_alpn_both)
		));
	}

	else http2_client_open (client, tail->server->port);

	client->keep_goaways = true;
	http2_client_start (client, NULL, NULL, 0);

	test_check_int_eq (setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof (int)), 0, NULL);

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_LARGE_SIZE);
	http2_client_request (client, 1, "GET", "/large", NULL, 0, true);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_LARGE_SIZE);

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_DRAIN_RECEIVE_PAUSE) * SERVER_TEST_MICROSECONDS));

}

// a client that takes no more streams: its connection ends once the ones that it has were answered
static void server_tail_goaway (Http2TestClient *client) {

	static const u8 goaway[HTTP2_FRAME_GOAWAY_MIN_SIZE] = { 0 };

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, goaway, sizeof (goaway));

}

// reads the response slowly, with the updates of a client that still wants more, and stops once in the middle
// returns true when all of it arrived, with its end
static bool server_tail_read (Http2TestClient *client, const unsigned int stop) {

	size_t received = 0;
	size_t updated = 0;

	bool ended = false;
	bool stopped = false;
	Http2TestFrame frame;
	while (!ended && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) {
			received += frame.header.length;
			ended = (frame.header.flags & HTTP2_FRAME_FLAG_END_STREAM);

			if (!ended && ((received - updated) >= SERVER_DRAIN_RECEIVE_UPDATE)) {
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, (u32) (received - updated));
				updated = received;
			}

			const bool stops = stop && !stopped && (received >= SERVER_DRAIN_RECEIVE_UPDATE);
			if (stops) stopped = true;

			// the pauses are never scaled: the cerver waits the same time for an update of the client in every run
			(void) usleep ((useconds_t) ((stops ? stop : SERVER_DRAIN_RECEIVE_PAUSE) * SERVER_TEST_MICROSECONDS));
		}

		http2_client_frame_delete (&frame);
	}

	const bool complete = ended && (received == SERVER_TEST_LARGE_SIZE);
	if (!complete) (void) fprintf (stderr, "%zu bytes of the response arrived, end %d\n", received, ended);

	return complete;

}

static void server_tail_delete (ServerTail *tail) {

	if (tail->tls != SERVER_TAIL_TLS_NONE) test_certificates_delete (&tail->certificates);

}

// the client closes, and its cerver is the last one that ends
static void server_tail_stop (ServerTail *tail, Http2TestClient *client) {

	http2_client_close (client);
	server_test_stop (tail->server);
	server_tail_delete (tail);

}

// a slow client that still receives its last response when the cerver stops has all of it
static void server_test_tail_stop (const ServerTailTls tls) {

	ServerTail tail;
	server_tail_create (&tail, tls);
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, SERVER_DRAIN_RECEIVE_BUFFER);

	pthread_t stopper;
	server_drain_stop (tail.server, &stopper);

	test_check (server_tail_read (&tail.client, 0), "the end of the response was lost");

	server_drain_end (tail.server, &tail.client, stopper);
	server_tail_delete (&tail);

}

static void server_test_tail_goaway (const ServerTailTls tls, const int buffer, const unsigned int stop) {

	ServerTail tail;
	server_tail_create (&tail, tls);
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, buffer);

	server_tail_goaway (&tail.client);

	test_check (server_tail_read (&tail.client, stop), "the end of the response was lost");

	server_tail_stop (&tail, &tail.client);

}

static void test_server_tail_stop (void) {

	server_test_tail_stop (SERVER_TAIL_TLS_NONE);
	server_test_tail_stop (SERVER_TAIL_TLS_USER);
	server_test_tail_stop (SERVER_TAIL_TLS_KERNEL);

}

// a client that sends its GOAWAY takes no more streams, but it still receives the last one
static void test_server_tail_goaway (void) {

	server_test_tail_goaway (SERVER_TAIL_TLS_NONE, SERVER_DRAIN_RECEIVE_BUFFER, 0);
	server_test_tail_goaway (SERVER_TAIL_TLS_USER, SERVER_DRAIN_RECEIVE_BUFFER, 0);
	server_test_tail_goaway (SERVER_TAIL_TLS_KERNEL, SERVER_DRAIN_RECEIVE_BUFFER, 0);

}

// one that stops for a moment goes on, and one whose socket took everything still has to read it
static void test_server_tail_slow (void) {

	server_test_tail_goaway (SERVER_TAIL_TLS_NONE, SERVER_DRAIN_RECEIVE_BUFFER, SERVER_TAIL_STOP);
	server_test_tail_goaway (SERVER_TAIL_TLS_NONE, SERVER_TAIL_BUFFER, 0);

}

// one that read everything is not waited for, also when it keeps its side open and it did not give back all the window
static void test_server_tail_read (void) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, SERVER_TAIL_BUFFER);
	test_check_true (server_tail_read (&tail.client, 0));

	tail.client.answer_pings = true;

	const double start = test_wait_now ();

	pthread_t stopper;
	server_drain_stop (tail.server, &stopper);
	http2_client_wait_goaways (&tail.client, 2);
	server_drain_end (tail.server, &tail.client, stopper);

	const double elapsed = (test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;
	if (elapsed > (double) test_milliseconds (SERVER_TAIL_STOP)) {
		(void) fprintf (stderr, "the cerver stopped after %.0f milliseconds\n", elapsed);
	}

	test_check_true (elapsed <= (double) test_milliseconds (SERVER_TAIL_STOP));

	server_tail_delete (&tail);

}

// a client that reads nothing keeps its connection only for a while
static void test_server_tail_unread (void) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, SERVER_DRAIN_RECEIVE_BUFFER);

	server_tail_goaway (&tail.client);

	const double start = test_wait_now ();
	test_check_unsigned_eq (server_test_wait_active (tail.server, 0), 0, NULL);
	const double elapsed = (test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;

	if ((elapsed < SERVER_TAIL_UNREAD_LEAST) || (elapsed > (double) test_milliseconds (SERVER_TAIL_UNREAD_MOST))) {
		(void) fprintf (stderr, "the connection ended after %.0f milliseconds\n", elapsed);
	}

	test_check_true (elapsed >= SERVER_TAIL_UNREAD_LEAST);
	test_check_true (elapsed <= (double) test_milliseconds (SERVER_TAIL_UNREAD_MOST));

	server_tail_stop (&tail, &tail.client);

}

// the ones of the connections that end with an error are not waited for
static void test_server_tail_error (void) {

	static const u8 ping[HTTP2_FRAME_WORD_SIZE] = { 0 };

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	server_test_run (tail.server);

	Http2TestClient clients[SERVER_TAIL_CLIENTS];
	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) {
		server_tail_request (&tail, &clients[index], SERVER_DRAIN_RECEIVE_BUFFER);
	}

	const double start = test_wait_now ();

	// a PING has 8 bytes
	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) {
		http2_client_send_frame (&clients[index], HTTP2_FRAME_TYPE_PING, 0, 0, ping, sizeof (ping));
	}

	test_check_unsigned_eq (server_test_wait_active (tail.server, 0), 0, NULL);

	const double elapsed = (test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;
	if (elapsed > (double) test_milliseconds (SERVER_TAIL_STOP)) {
		(void) fprintf (stderr, "the connections ended after %.0f milliseconds\n", elapsed);
	}

	test_check_unsigned_eq (server_test_stats (tail.server).n_connection_errors, SERVER_TAIL_CLIENTS, NULL);
	test_check_true (elapsed <= (double) test_milliseconds (SERVER_TAIL_STOP));

	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) http2_client_close (&clients[index]);
	server_test_stop (tail.server);

}

// a cerver that stops waits for a client that reads nothing until its drain ends, or, when that has no end, for the
// time of a send
static void server_test_tail_unread_stop (const time_t drain) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	cerver_set_drain_timeout (tail.server->cerver, drain);
	http_cerver_set_send_timeout_milliseconds (tail.server->http_cerver, SERVER_TAIL_LIMIT);
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, SERVER_DRAIN_RECEIVE_BUFFER);

	const double start = test_wait_now ();
	server_test_end (tail.server);
	const double elapsed = (test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;

	if (elapsed > (double) test_milliseconds (SERVER_TAIL_UNREAD_LEAST)) {
		(void) fprintf (stderr, "the cerver stopped after %.0f milliseconds\n", elapsed);
	}

	test_check_true (elapsed <= (double) test_milliseconds (SERVER_TAIL_UNREAD_LEAST));

	http2_client_close (&tail.client);
	server_test_check_fds (tail.server);

}

static void test_server_tail_unread_stop (void) {

	server_test_tail_unread_stop (1);
	server_test_tail_unread_stop (0);

}

// the wait has a limit, also for a client that goes on: with a thread, it is the time of a send
static void server_test_tail_limit (const unsigned int limit, const bool arrives) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	http_cerver_set_send_timeout_milliseconds (tail.server->http_cerver, limit);
	tail.server->http_cerver->http2->tail_limit = limit;
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, SERVER_DRAIN_RECEIVE_BUFFER);

	server_tail_goaway (&tail.client);

	test_check_true (server_tail_read (&tail.client, 0) == arrives);

	server_tail_stop (&tail, &tail.client);

}

// a longer one is enough for the same client
static void test_server_tail_limit (void) {

	server_test_tail_limit (SERVER_TAIL_SHORT, false);
	server_test_tail_limit (SERVER_TAIL_LONG, true);

}

// each client that is waited for keeps the thread of its connection, and only for a while
static void test_server_tail_threads (void) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	server_test_run (tail.server);

	Http2TestClient clients[SERVER_TAIL_CLIENTS];
	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) {
		server_tail_request (&tail, &clients[index], SERVER_DRAIN_RECEIVE_BUFFER);
	}

	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) server_tail_goaway (&clients[index]);

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_TAIL_LIMIT) * SERVER_TEST_MICROSECONDS));
	test_check_unsigned_eq (thread_group_alive (&tail.server->cerver->connection_threads), SERVER_TAIL_CLIENTS, NULL);

	// they do not keep another client from its response
	Http2TestClient other;
	http2_client_connect (&other, tail.server->port);
	server_test_check_json (&other, 1);
	http2_client_close (&other);

	test_check_unsigned_eq (server_test_wait_active (tail.server, 0), 0, NULL);

	for (unsigned int index = 0; index < SERVER_TAIL_CLIENTS; index++) http2_client_close (&clients[index]);
	server_test_stop (tail.server);

}

// at the limit of connections, the one that still receives its last response is not the one that gives its place
static void server_test_tail_evict (const ServerTailTls tls) {

	ServerTail tail;
	server_tail_create (&tail, tls);
	cerver_set_io_threads (tail.server->cerver, 1);
	cerver_set_max_connections (tail.server->cerver, SERVER_TEST_MAX_CONNECTIONS);
	server_test_run (tail.server);
	server_tail_request (&tail, &tail.client, SERVER_DRAIN_RECEIVE_BUFFER);

	Http2TestClient idle;
	server_tail_request (&tail, &idle, SERVER_TAIL_BUFFER);
	test_check_true (server_tail_read (&idle, 0));

	Http2TestClient other;
	server_tail_request (&tail, &other, SERVER_TAIL_BUFFER);

	test_check (server_tail_read (&tail.client, 0), "the end of the response was lost");
	test_check_true (server_tail_read (&other, 0));

	http2_client_close (&idle);
	http2_client_close (&other);
	server_tail_stop (&tail, &tail.client);

}

static void test_server_tail_evict (void) {

	server_test_tail_evict (SERVER_TAIL_TLS_NONE);

}

// the clients that are waited for, and the idle ones that read nothing, do not keep a new one out at the limit
static void server_test_tail_evict_full (const bool goaway) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	cerver_set_io_threads (tail.server->cerver, 1);
	cerver_set_max_connections (tail.server->cerver, SERVER_TEST_MAX_CONNECTIONS);
	server_test_run (tail.server);

	Http2TestClient clients[SERVER_TEST_MAX_CONNECTIONS];
	for (unsigned int index = 0; index < SERVER_TEST_MAX_CONNECTIONS; index++) {
		server_tail_request (&tail, &clients[index], SERVER_DRAIN_RECEIVE_BUFFER);
		if (goaway) server_tail_goaway (&clients[index]);
	}

	const double start = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, tail.server->port);
	server_test_check_json (&other, 1);

	const double elapsed = (test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;
	test_check (elapsed < (double) test_milliseconds (SERVER_TAIL_LIMIT), "a new client waited for the others");

	for (unsigned int index = 0; index < SERVER_TEST_MAX_CONNECTIONS; index++) http2_client_close (&clients[index]);
	server_tail_stop (&tail, &other);

}

static void test_server_tail_evict_full (void) {

	server_test_tail_evict_full (true);
	server_test_tail_evict_full (false);

}

// a connection that ends while a handler of it still runs keeps its place, so another one gives it to a new client
static void test_server_tail_evict_busy (void) {

	ServerTail tail;
	server_tail_create (&tail, SERVER_TAIL_TLS_NONE);
	cerver_set_io_threads (tail.server->cerver, 1);
	cerver_set_max_connections (tail.server->cerver, SERVER_TEST_MAX_CONNECTIONS);
	server_test_run (tail.server);

	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient busy;
	server_tail_request (&tail, &busy, SERVER_DRAIN_RECEIVE_BUFFER);

	static const u32 running[] = { 3 };
	server_test_request_queue (&busy, running, 1);
	server_test_wait_started (1);

	// an update of nothing is an error of the connection
	http2_client_send_word (&busy, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 0);

	server_tail_request (&tail, &tail.client, SERVER_DRAIN_RECEIVE_BUFFER);
	server_tail_goaway (&tail.client);

	(void) usleep ((useconds_t) (test_milliseconds (SERVER_DRAIN_RECEIVE_PAUSE) * SERVER_TEST_MICROSECONDS));

	const double start = test_wait_now ();

	Http2TestClient other;
	http2_client_connect (&other, tail.server->port);
	server_test_check_json (&other, 1);

	test_check_unsigned_eq (
		server_test_wait_active (tail.server, SERVER_TEST_MAX_CONNECTIONS), SERVER_TEST_MAX_CONNECTIONS, NULL
	);

	const double elapsed = (test_wait_now () - start) * SERVER_TEST_MILLISECONDS_PER_SECOND;
	test_check (elapsed < (double) test_milliseconds (SERVER_TAIL_LIMIT), "the limit of connections was exceeded");

	server_gate_release ();

	http2_client_close (&busy);
	http2_client_close (&other);
	server_tail_stop (&tail, &tail.client);

}

// a WebSocket over a stream is told that the cerver goes away, and its connection ends after it
static void test_server_drain_tunnel (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_LONG_TIMEOUT);
	server_tunnel_counters_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);
	client.answer_pings = true;

	server_tunnel_open (&client, 1);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	server_tunnel_expect (
		&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_drain_going_away, sizeof (server_drain_going_away)
	);

	server_tunnel_send (
		&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_drain_going_away, sizeof (server_drain_going_away)
	);
	server_tunnel_expect_end (&client, 1);
	server_tunnel_wait_close (SERVER_DRAIN_GOING_AWAY);

	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], 1, NULL);

	server_drain_end (server, &client, stopper);

}

// the WebSocket ends while the request of another stream of its connection still runs, and both end well
static void test_server_drain_tunnel_handler (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_LONG_TIMEOUT);
	server_tunnel_counters_reset ();
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);
	client.answer_pings = true;

	server_tunnel_open (&client, 1);

	static const u32 ids[] = { 3 };
	server_test_request_queue (&client, ids, 1);
	server_test_wait_started (1);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	server_tunnel_expect (
		&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_drain_going_away, sizeof (server_drain_going_away)
	);

	server_tunnel_send (
		&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_drain_going_away, sizeof (server_drain_going_away)
	);
	server_tunnel_expect_end (&client, 1);
	server_tunnel_wait_close (SERVER_DRAIN_GOING_AWAY);

	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], 3, NULL);

	const double released = test_wait_now ();
	server_gate_release ();
	server_test_check_released (&client, ids, 1);

	server_drain_end (server, &client, stopper);
	test_check ((test_wait_now () - released) < (SERVER_DRAIN_PROMPT_SECONDS * test_time_scale ()), "the cerver waited for more than its last request");

}

// the requests that wait for their turn when the cerver stops are answered too
static void test_server_drain_queue (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_LONG_TIMEOUT);
	server_gate_reset ();
	server_counters_reset ();

	Http2TestClient client;
	server_drain_connect (&client, server->port);
	client.answer_pings = true;

	u32 ids[SERVER_TEST_QUEUED];
	for (unsigned int index = 0; index < SERVER_TEST_QUEUED; index++) ids[index] = (2 * index) + 1;

	server_test_request_queue (&client, ids, SERVER_TEST_QUEUED);
	server_test_wait_started (SERVER_TEST_MAX_RUNNING);

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], ids[SERVER_TEST_QUEUED - 1], NULL);

	server_gate_release ();
	server_test_check_released (&client, ids, SERVER_TEST_QUEUED);

	server_drain_end (server, &client, stopper);

}

// what a client that sends requests until its server ends saw
typedef struct ServerDrainClient {

	u16 port;
	pthread_t thread;

	unsigned int n_answered;
	unsigned int n_lost;

} ServerDrainClient;

static unsigned int server_drain_busy = 0;

// every stream has its response: its client opened it before it read the first GOAWAY
static void server_drain_count (ServerDrainClient *drain, const Http2TestResponse *responses) {

	for (unsigned int index = 0; index < SERVER_DRAIN_REQUESTS; index++) {
		const Http2TestResponse *response = &responses[index];

		if (response->ended && !response->reset && (response->status == 200)) drain->n_answered += 1;
		else drain->n_lost += 1;
	}

}

static void *server_drain_client (void *drain_ptr) {

	ServerDrainClient *drain = (ServerDrainClient *) drain_ptr;

	Http2TestClient client;
	server_drain_connect (&client, drain->port);
	client.answer_pings = true;
	client.auto_window = true;

	u32 stream_id = 1;
	bool goes_on = true;
	while (goes_on) {
		Http2TestResponse responses[SERVER_DRAIN_REQUESTS];
		for (unsigned int index = 0; index < SERVER_DRAIN_REQUESTS; index++) {
			http2_client_request (&client, stream_id, "GET", "/json", NULL, 0, true);
			http2_client_response_init (&responses[index], stream_id);
			stream_id += 2;
		}

		goes_on = http2_client_collect (&client, responses, SERVER_DRAIN_REQUESTS, HTTP2_TEST_CLIENT_TIMEOUT)
			&& !client.n_goaways;

		server_drain_count (drain, responses);
		for (unsigned int index = 0; index < SERVER_DRAIN_REQUESTS; index++) http2_client_response_end (&responses[index]);

		if (stream_id == ((SERVER_DRAIN_REQUESTS * 2) + 1)) test_counter_add (&server_drain_busy);
	}

	// the last GOAWAY has every stream that the client opened
	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], stream_id - 2, NULL);

	http2_client_close (&client);

	return NULL;

}

// a WebSocket that ended leaves its last frames in its stream: the time of the drain ends them, not the one of a send
static void test_server_drain_tunnel_closed (void) {

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 closed[] = { 0 };

	ServerTest *server = server_drain_create (SERVER_DRAIN_SHORT_TIMEOUT);
	cerver_set_drain_timeout (server->cerver, SERVER_DRAIN_CUT_SECONDS);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_DRAIN_SEND_TIMEOUT);
	server_test_run (server);

	server_tunnel_counters_reset ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, closed, 1);
	client.keep_goaways = true;
	client.answer_pings = true;

	server_tunnel_open_path (&client, 1, server_tunnel_bye_path);
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_TEXT, server_tunnel_hello, strlen (server_tunnel_hello));
	server_tunnel_send (&client, 1, HTTP_WEB_SOCKET_OPCODE_CLOSE, server_tunnel_normal_close, sizeof (server_tunnel_normal_close));

	// its WebSocket ended, and its last frames wait for the window of the stream
	server_tunnel_wait_close (SERVER_TUNNEL_NORMAL);

	const double stopped = test_wait_now ();

	pthread_t stopper;
	server_drain_stop (server, &stopper);

	// the event loop ends the whole connection
	server_drain_end (server, &client, stopper);

	test_check ((test_wait_now () - stopped) < (SERVER_DRAIN_CUT_LIMIT * test_time_scale ()), "the drain waited for the time of the sends");

}

// a request whose body still arrives when the cerver stops has the time of the drain to be complete
static void server_drain_check_upload (const bool ends) {

	ServerTest *server = server_drain_create (SERVER_DRAIN_SHORT_TIMEOUT);
	cerver_set_drain_timeout (server->cerver, ends ? SERVER_DRAIN_UPLOAD_SECONDS : SERVER_DRAIN_CUT_SECONDS);
	server_test_run (server);

	Http2TestClient client;
	server_drain_connect (&client, server->port);
	client.answer_pings = true;

	http2_client_request (&client, 1, "POST", "/echo", NULL, 0, false);
	http2_client_send_data (&client, 1, server_tunnel_hello, strlen (server_tunnel_hello), false);

	const double stopped = test_wait_now ();

	pthread_t stopper;
	server_drain_stop (server, &stopper);
	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], 1, NULL);

	if (ends) {
		http2_client_send_data (&client, 1, server_tunnel_hello, strlen (server_tunnel_hello), true);
		server_drain_check_response (&client, 1);
	}

	else http2_client_expect_reset (&client, 1, HTTP2_ERROR_REFUSED_STREAM);

	server_drain_end (server, &client, stopper);

	test_check ((test_wait_now () - stopped) < (SERVER_DRAIN_CUT_LIMIT * test_time_scale ()), "the drain waited for more than its time");

}

static void test_server_drain_upload (void) {

	server_drain_check_upload (true);
	server_drain_check_upload (false);

}

// clients that never stop sending requests lose none of them when the cerver stops
static void test_server_drain_busy (void) {

	ServerTest *server = server_drain_start (SERVER_DRAIN_LONG_TIMEOUT);
	__atomic_store_n (&server_drain_busy, 0, __ATOMIC_SEQ_CST);

	ServerDrainClient clients[SERVER_DRAIN_CLIENTS];
	(void) memset (clients, 0, sizeof (clients));
	for (unsigned int index = 0; index < SERVER_DRAIN_CLIENTS; index++) {
		clients[index].port = server->port;
		test_check_int_eq (pthread_create (&clients[index].thread, NULL, server_drain_client, &clients[index]), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_drain_busy, SERVER_DRAIN_CLIENTS, TEST_WAIT_SECONDS), SERVER_DRAIN_CLIENTS, NULL
	);

	server_test_end (server);

	for (unsigned int index = 0; index < SERVER_DRAIN_CLIENTS; index++) {
		test_check_int_eq (pthread_join (clients[index].thread, NULL), 0, NULL);
		test_check_unsigned_eq (clients[index].n_lost, 0, "requests were lost when the cerver stopped");
		test_check_unsigned_gt (clients[index].n_answered, 0);
	}

	server_test_check_fds (server);

}

#pragma endregion

#pragma region pressure

// a send timeout that no test waits for
#define SERVER_TEST_PRESSURE_SEND_TIMEOUT		30000

// each thread of the pool waits for a client that never opens the window of its stream: for its turn and its
// window with a thread for each connection, for room in what its loop sends with event loops. None of them waits
// for its socket. A request of another client is answered long before the send timeout: one of the streams ends
static void test_server_pressure (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		server_events_open_closed (&clients[index], server->port);
		http2_client_request (&clients[index], 1, "GET", "/counted", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without pressure"
	);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (
		http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT),
		"a request waited for the send timeout of the streams whose windows are closed"
	);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");
	test_check (test_wait_counter (&server_large_failed, 1, TEST_WAIT_SECONDS) >= 1, "no response failed");

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// the window of each stream of a client that keeps its connection, and the seconds that a request waits for it: less
// than what its response would pay for if it was taken
#define SERVER_TEST_PRESSURE_KEPT_WINDOW		((1 << 20) - 1)
#define SERVER_TEST_PRESSURE_KEPT_SOON			8.0
#define SERVER_TEST_PRESSURE_SPENT_STREAMS		(1 << 28)

// a least speed whose silence costs twice as much, the microseconds in which what a whole response pays passes, and the
// milliseconds that a connection without requests is kept, that are more
#define SERVER_TEST_PRESSURE_KEPT_RATE			16384
#define SERVER_TEST_PRESSURE_KEPT_PASSED		9000000L
#define SERVER_TEST_PRESSURE_KEPT_IDLE			60000

#define SERVER_TEST_PRESSURE_KEPT_SPENT			200000
#define SERVER_TEST_PRESSURE_KEPT_BUFFER		(1 << 16)

// clients that took a whole response, that ask for another one in the same connection and that do not read it: what
// left the stream is still in this machine, whatever the connection took before. They pay for nothing, and one of
// them ends as soon as one of a new connection
static void server_test_pressure_kept (const bool open, const bool socket) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	if (open) {
		http_cerver_set_send_pressure_min_rate (server->http_cerver, SERVER_TEST_PRESSURE_KEPT_RATE);

		http_cerver_set_idle_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_KEPT_IDLE);
		http_cerver_set_keep_alive_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_KEPT_IDLE);
	}

	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 window[] = { (u32) (open ? SERVER_TEST_PRESSURE_SPENT_STREAMS : SERVER_TEST_PRESSURE_KEPT_WINDOW) };

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);

		// a small buffer: what it does not read stays in this machine
		const int size = SERVER_TEST_PRESSURE_KEPT_BUFFER;
		(void) setsockopt (clients[index].fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

		http2_client_start (&clients[index], ids, window, 1);
		http2_client_send_word (
			&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0,
			(open && !socket) ? SERVER_TEST_WHOLE_SIZE : SERVER_TEST_STUCK_WINDOW
		);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_OPEN_WINDOW);

		Http2TestResponse whole;
		http2_client_response_init (&whole, 1);
		test_check (http2_client_collect (&clients[index], &whole, 1, HTTP2_TEST_CLIENT_TIMEOUT), "no whole response");
		test_check_unsigned_eq (whole.body_size, SERVER_TEST_WHOLE_SIZE, NULL);
		http2_client_response_end (&whole);
	}

	server_counters_reset ();

	// with its window open, what it took of its connection pays from when it took it
	if (open) (void) usleep (SERVER_TEST_PRESSURE_KEPT_PASSED);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_request (&clients[index], 3, "GET", "/huge", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	// each one spent its window: what is left of its response waits for it
	(void) usleep (SERVER_TEST_PRESSURE_KEPT_SPENT);

	// with a thread for each connection, it is the new one that waits
	const double start = test_wait_now ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "a request was not answered");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	const double took = test_wait_now () - start;
	(void) fprintf (stderr, "KEPT a stream ended in %.2f s\n", took);

	test_check (
		took < (SERVER_TEST_PRESSURE_KEPT_SOON * test_time_scale ()), "a client paid with what it did not take"
	);
	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

static void test_server_pressure_kept (void) {

	server_test_pressure_kept (false, false);

}

// with the windows of the new streams open and the one of the connection spent, when the time that it paid with the
// whole response passed
static void test_server_pressure_kept_open (void) {

	server_test_pressure_kept (true, false);

}

// with every window open: what waits in the socket did not leave this machine, and pays for nothing
static void test_server_pressure_kept_socket (void) {

	server_test_pressure_kept (true, true);

}

// the window of a connection, that pays for twelve seconds; the microseconds that nothing can end in, more than what
// the half of that window pays for; the milliseconds for the streams to take it; and the microseconds that a client
// uses what it took before it asks for more
#define SERVER_TEST_PRESSURE_SPENT_WINDOW		(12 << 16)
#define SERVER_TEST_PRESSURE_SPENT_PAID		8000000L
#define SERVER_TEST_PRESSURE_SPENT_TAKES		500
#define SERVER_TEST_PRESSURE_SPENT_USES		1000000L

// reads what the window of the connection lets its streams send, and counts it
static size_t server_test_pressure_window_take (Http2TestClient *client) {

	size_t taken = 0;

	Http2TestFrame frame;
	while (http2_client_next (client, &frame, SERVER_TEST_PRESSURE_SPENT_TAKES)) {
		if (frame.header.type == HTTP2_FRAME_TYPE_DATA) taken += frame.header.length;
		http2_client_frame_delete (&frame);
	}

	return taken;

}

typedef enum ServerTestPressureWindow {

	SERVER_TEST_PRESSURE_WINDOW_TOGETHER,
	SERVER_TEST_PRESSURE_WINDOW_LATE,
	SERVER_TEST_PRESSURE_WINDOW_BEHIND,
	SERVER_TEST_PRESSURE_WINDOW_ENDED,
	SERVER_TEST_PRESSURE_WINDOW_CLOSED

} ServerTestPressureWindow;

// a response takes what the window of its connection lets it and ends without a wait
static void server_test_pressure_window_spend (Http2TestClient *client, const u32 stream_id) {

	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_WHOLE_SIZE);

	Http2TestResponse whole;
	http2_client_response_init (&whole, stream_id);
	http2_client_request (client, stream_id, "GET", "/whole", NULL, 0, true);
	test_check (http2_client_collect (client, &whole, 1, HTTP2_TEST_CLIENT_TIMEOUT), "no whole response");
	test_check_unsigned_eq (whole.body_size, SERVER_TEST_WHOLE_SIZE, NULL);
	http2_client_response_end (&whole);

}

// two responses of each connection wait for its window: they spent it together, the first one spent it, and its own one,
// before the other one started, or another one did, that was asked for after them and that they waited for, or that
// ended when they were asked for and that its client still uses. Their client is the same, and none of them
// ends in the time that it paid for with all of it. One whose own window its client closed only has its own time
static void server_test_pressure_window (const ServerTestPressureWindow spent) {

	const bool ended = (spent == SERVER_TEST_PRESSURE_WINDOW_ENDED);
	const bool behind = ended || (spent == SERVER_TEST_PRESSURE_WINDOW_BEHIND);
	const bool closed = (spent == SERVER_TEST_PRESSURE_WINDOW_CLOSED);
	const bool late = closed || (spent == SERVER_TEST_PRESSURE_WINDOW_LATE);

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 none[] = { 0 };
	const u32 window[] = { (u32) (late ? SERVER_TEST_PRESSURE_SPENT_WINDOW : SERVER_TEST_PRESSURE_SPENT_STREAMS) };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], ids, window, 1);

		if (ended) {
			server_test_pressure_window_spend (&clients[index], 1);
			(void) usleep (SERVER_TEST_PRESSURE_SPENT_USES);
		}

		// their requests are not complete until the other one ended
		const bool complete = ended || !behind;
		const u32 id = ended ? 3 : 1;
		http2_client_request (&clients[index], id, "GET", "/huge", NULL, 0, complete);
		if (!late) http2_client_request (&clients[index], id + 2, "GET", "/huge", NULL, 0, complete);

		if (!complete) {
			server_test_pressure_window_spend (&clients[index], id + 4);

			http2_client_send_data (&clients[index], id, NULL, 0, true);
			http2_client_send_data (&clients[index], id + 2, NULL, 0, true);
		}
	}

	// the counter has the whole ones too
	const unsigned int all = SERVER_TEST_THREADS + (behind ? n_clients : 0);
	const unsigned int first = late ? n_clients : all;
	test_check_unsigned_eq (test_wait_counter (&server_large_started, first, TEST_WAIT_SECONDS), first, NULL);

	if (!behind) {
		for (unsigned int index = 0; index < n_clients; index++) {
			http2_client_send_word (
				&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0,
				SERVER_TEST_PRESSURE_SPENT_WINDOW - HTTP2_WINDOW_DEFAULT_SIZE
			);
		}
	}

	for (unsigned int index = 0; index < n_clients; index++) {
		test_check_unsigned_eq (
			server_test_pressure_window_take (&clients[index]),
			behind ? HTTP2_WINDOW_DEFAULT_SIZE : SERVER_TEST_PRESSURE_SPENT_WINDOW, NULL
		);

		if (closed) http2_client_send_settings (&clients[index], ids, none, 1);
		if (late) http2_client_request (&clients[index], 3, "GET", "/huge", NULL, 0, true);
	}

	test_check_unsigned_eq (test_wait_counter (&server_large_started, all, TEST_WAIT_SECONDS), all, NULL);

	// a request waits for a thread in all that time
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	(void) usleep (SERVER_TEST_PRESSURE_SPENT_PAID);

	const u64 cuts = http_cerver_get_send_pressure_cuts (server->http_cerver);
	if (closed) test_check (cuts >= 1, "a response whose own window is closed had the time of another one");
	else test_check_unsigned_eq (cuts, 0, "a response ended in the time that its client paid for");

	http2_client_close (&client);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

static void test_server_pressure_window (void) {

	server_test_pressure_window (SERVER_TEST_PRESSURE_WINDOW_TOGETHER);

}

static void test_server_pressure_window_late (void) {

	server_test_pressure_window (SERVER_TEST_PRESSURE_WINDOW_LATE);

}

static void test_server_pressure_window_behind (void) {

	server_test_pressure_window (SERVER_TEST_PRESSURE_WINDOW_BEHIND);

}

static void test_server_pressure_window_ended (void) {

	server_test_pressure_window (SERVER_TEST_PRESSURE_WINDOW_ENDED);

}

static void test_server_pressure_window_closed (void) {

	server_test_pressure_window (SERVER_TEST_PRESSURE_WINDOW_CLOSED);

}

// the microseconds that a whole response is held before its client takes it, almost all that it pays for with the least
// speed of a client that kept its connection, and the ones after it that nothing can end in, less than what it pays for
#define SERVER_TEST_PRESSURE_HELD_HELD			7000000L
#define SERVER_TEST_PRESSURE_HELD_PAID			5000000L

// a whole response that left and that did not arrive for a while, as in a network that stops, while the only ones that
// wait in its connection have their own windows closed: it pays from when it arrived, not from when it left, and the
// other ones have that time when they open their windows
static void test_server_pressure_window_held (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	http_cerver_set_send_pressure_min_rate (server->http_cerver, SERVER_TEST_PRESSURE_KEPT_RATE);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 none[] = { 0 };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);

		const int size = SERVER_TEST_PRESSURE_KEPT_BUFFER;
		(void) setsockopt (clients[index].fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

		// the connection has room for the whole response and for nothing more
		http2_client_start (&clients[index], ids, none, 1);
		http2_client_send_word (
			&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_WHOLE_SIZE - HTTP2_WINDOW_DEFAULT_SIZE
		);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_WHOLE_SIZE);

		http2_client_request (&clients[index], 3, "GET", "/huge", NULL, 0, true);
		http2_client_request (&clients[index], 5, "GET", "/huge", NULL, 0, true);
	}

	// the whole ones ended, all of them are in this machine, and the other ones took their threads
	const unsigned int all = SERVER_TEST_THREADS + n_clients;
	test_check_unsigned_eq (test_wait_counter (&server_large_started, all, TEST_WAIT_SECONDS), all, NULL);

	(void) usleep (SERVER_TEST_PRESSURE_HELD_HELD);

	for (unsigned int index = 0; index < n_clients; index++) {
		test_check_unsigned_eq (server_test_pressure_window_take (&clients[index]), SERVER_TEST_WHOLE_SIZE, NULL);

		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_OPEN_WINDOW);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 5, SERVER_TEST_OPEN_WINDOW);
	}

	// a request waits for a thread from here
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	(void) usleep (SERVER_TEST_PRESSURE_HELD_PAID);

	test_check_unsigned_eq (
		http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response that arrived late did not pay for its time"
	);

	http2_client_close (&client);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// reads the frames of a client until one of its streams took some bytes
static void server_test_pressure_window_until (Http2TestClient *client, const u32 stream_id, const size_t bytes) {

	size_t taken = 0;

	Http2TestFrame frame;
	while ((taken < bytes) && http2_client_next (client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		if ((frame.header.type == HTTP2_FRAME_TYPE_DATA) && (frame.header.stream_id == stream_id)) {
			taken += frame.header.length;
		}

		http2_client_frame_delete (&frame);
	}

	test_check_unsigned_eq (taken, bytes, NULL);

}

// the part of the window that is given first, that pays for six seconds, and the microseconds that nothing can end in,
// less than what it pays for
#define SERVER_TEST_PRESSURE_OTHERS_PART		(SERVER_TEST_PRESSURE_SPENT_WINDOW / 2)
#define SERVER_TEST_PRESSURE_OTHERS_PAID		4500000L

// a response whose client took all that its window let it, and gives it back later, while another one of its connection
// fills the socket behind it, or also between its bytes, that arrived only in part: what waits there of the other one
// is not of the first one, that has the time of what arrived of it
static void server_test_pressure_window_others (const bool between) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window[] = { SERVER_TEST_PRESSURE_OTHERS_PART };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	// each step has the time to leave: the bytes are in this machine in the order of the steps
	for (unsigned int step = 0; step < 4; step++) {
		for (unsigned int index = 0; index < n_clients; index++) {
			Http2TestClient *client = &clients[index];

			if (!step) {
				http2_client_open (client, server->port);

				const int size = SERVER_TEST_PRESSURE_KEPT_BUFFER;
				(void) setsockopt (client->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

				http2_client_start (client, ids, window, 1);
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);

				http2_client_request (client, 1, "GET", "/huge", NULL, 0, true);
			}

			else if (step == 1) http2_client_request (client, 3, "GET", "/huge", NULL, 0, true);

			else if (step == 2) {
				if (between) {
					http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_OTHERS_PART);
				}
			}

			else http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_PRESSURE_SPENT_STREAMS);
		}

		(void) usleep (SERVER_TEST_PRESSURE_KEPT_SPENT);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	// the clients take the first part and nothing after it
	for (unsigned int index = 0; index < n_clients; index++) {
		server_test_pressure_window_until (&clients[index], 1, SERVER_TEST_PRESSURE_OTHERS_PART);
	}

	// a request waits for a thread in all that time
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	(void) usleep (SERVER_TEST_PRESSURE_OTHERS_PAID);

	test_check_unsigned_eq (
		http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "what waits of another response was taken from a client"
	);

	http2_client_close (&client);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

static void test_server_pressure_window_others (void) {

	server_test_pressure_window_others (false);

}

static void test_server_pressure_window_between (void) {

	server_test_pressure_window_others (true);

}

// the least speed of the ones that take more than what the places of a stream keep, that makes it pay for less time,
// and what they take; and the microseconds in which that time passes. What they take after it pays with the least
// speed by default, as in the test before this one
#define SERVER_TEST_PRESSURE_LONG_RATE			65536
#define SERVER_TEST_PRESSURE_LONG_RATE_AFTER	8192
#define SERVER_TEST_PRESSURE_LONG_TAKEN			((1 << 22) + (1 << 18))
#define SERVER_TEST_PRESSURE_LONG_PASSED		10000000L

// the same after more bytes than what the places of a stream keep: the last ones are the ones that count
static void test_server_pressure_window_long (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	http_cerver_set_send_pressure_min_rate (server->http_cerver, SERVER_TEST_PRESSURE_LONG_RATE);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window[] = { SERVER_TEST_PRESSURE_OTHERS_PART };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);

		const int size = SERVER_TEST_PRESSURE_KEPT_BUFFER;
		(void) setsockopt (clients[index].fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

		http2_client_start (&clients[index], ids, window, 1);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);

		http2_client_request (&clients[index], 1, "GET", "/huge", NULL, 0, true);
		http2_client_send_word (
			&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1,
			SERVER_TEST_PRESSURE_LONG_TAKEN - SERVER_TEST_PRESSURE_OTHERS_PART
		);

		server_test_pressure_window_until (&clients[index], 1, SERVER_TEST_PRESSURE_LONG_TAKEN);
	}

	(void) usleep (SERVER_TEST_PRESSURE_LONG_PASSED);

	http_cerver_set_send_pressure_min_rate (server->http_cerver, SERVER_TEST_PRESSURE_LONG_RATE_AFTER);

	// each step has the time to leave: the bytes are in this machine in the order of the steps
	for (unsigned int step = 0; step < 4; step++) {
		for (unsigned int index = 0; index < n_clients; index++) {
			Http2TestClient *client = &clients[index];

			if (step == 1) http2_client_request (client, 3, "GET", "/huge", NULL, 0, true);

			else if (step < 3) {
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_OTHERS_PART);
			}

			else http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_PRESSURE_SPENT_STREAMS);
		}

		(void) usleep (SERVER_TEST_PRESSURE_KEPT_SPENT);
	}

	for (unsigned int index = 0; index < n_clients; index++) {
		server_test_pressure_window_until (&clients[index], 1, SERVER_TEST_PRESSURE_OTHERS_PART);
	}

	// a request waits for a thread in all that time
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	(void) usleep (SERVER_TEST_PRESSURE_OTHERS_PAID);

	test_check_unsigned_eq (
		http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "the last bytes of a long response did not count"
	);

	http2_client_close (&client);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// two responses of each connection whose own windows are closed, that take the same part of it: the second one starts
// a second after the first one took its own. They share what the silence costs, so each one has twice the time that
// it would have alone, and the first one has it from when the other one waits too. After that time one of them ends
static void test_server_pressure_window_shares (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window[] = { SERVER_TEST_PRESSURE_OTHERS_PART };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], ids, window, 1);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);
	}

	for (u32 id = 1; id <= 3; id += 2) {
		for (unsigned int index = 0; index < n_clients; index++) {
			http2_client_request (&clients[index], id, "GET", "/huge", NULL, 0, true);
			server_test_pressure_window_until (&clients[index], id, SERVER_TEST_PRESSURE_OTHERS_PART);
		}

		if (id == 1) (void) usleep (SERVER_TEST_PRESSURE_SPENT_USES);
	}

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	client.started = true;
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	(void) usleep (SERVER_TEST_PRESSURE_SPENT_PAID);

	test_check_unsigned_eq (
		http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "two responses of a client paid as two clients"
	);

	bool answered = false;
	Http2TestFrame frame;
	while (!answered && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		answered = (frame.header.type == HTTP2_FRAME_TYPE_HEADERS) && (frame.header.stream_id == 1);
		http2_client_frame_delete (&frame);
	}

	test_check (answered, "a response had more time than what it paid for");

	http2_client_close (&client);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// the secs in which a response ends after the one that shared its cost was cancelled, less than what both of them had
#define SERVER_TEST_PRESSURE_LEAVES_SOON		10.0

// two responses of each connection that share what the silence costs, and one of them is cancelled: what is left of the
// time of the other one is the one that it has alone. Other clients, that paid for longer, take the threads
static void test_server_pressure_window_leaves (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window[] = { SERVER_TEST_PRESSURE_OTHERS_PART };
	static const u32 longer[] = { SERVER_TEST_PRESSURE_SPENT_WINDOW };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], ids, window, 1);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);
	}

	for (u32 id = 1; id <= 3; id += 2) {
		for (unsigned int index = 0; index < n_clients; index++) {
			http2_client_request (&clients[index], id, "GET", "/huge", NULL, 0, true);
			server_test_pressure_window_until (&clients[index], id, SERVER_TEST_PRESSURE_OTHERS_PART);
		}
	}

	const double start = test_wait_now ();

	// both of them are looked at while they share it
	(void) usleep (SERVER_TEST_PRESSURE_SPENT_USES);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_CANCEL);
	}

	Http2TestClient others[SERVER_TEST_THREADS - (SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING)];
	const unsigned int n_others = sizeof (others) / sizeof (others[0]);

	for (unsigned int index = 0; index < n_others; index++) {
		http2_client_open (&others[index], server->port);
		http2_client_start (&others[index], ids, longer, 1);
		http2_client_send_word (&others[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_STUCK_WINDOW);

		http2_client_request (&others[index], 1, "GET", "/huge", NULL, 0, true);
		server_test_pressure_window_until (&others[index], 1, SERVER_TEST_PRESSURE_SPENT_WINDOW);
	}

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
	http2_client_send_settings (&client, NULL, NULL, 0);
	client.started = true;
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	bool answered = false;
	Http2TestFrame frame;
	while (!answered && http2_client_next (&client, &frame, HTTP2_TEST_CLIENT_TIMEOUT)) {
		answered = (frame.header.type == HTTP2_FRAME_TYPE_HEADERS) && (frame.header.stream_id == 1);
		http2_client_frame_delete (&frame);
	}

	const double took = test_wait_now () - start;
	test_check (answered, "a request was not answered");
	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");
	test_check (
		took < (SERVER_TEST_PRESSURE_LEAVES_SOON * test_time_scale ()), "a response kept the time of the one that left"
	);

	http2_client_close (&client);
	for (unsigned int index = 0; index < n_others; index++) http2_client_close (&others[index]);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// the streams of each connection, more than the ones that run at once; the requests that are answered, more than the
// responses that waited first; the milliseconds for the first one, more than what was paid; and the secs for the
// others after it, less than it
#define SERVER_TEST_PRESSURE_TURNS_STREAMS		6
#define SERVER_TEST_PRESSURE_TURNS_REQUESTS		(SERVER_TEST_THREADS + 2)
#define SERVER_TEST_PRESSURE_TURNS_PAID			40000
#define SERVER_TEST_PRESSURE_TURNS_SOON			12.0

// one response took all the window of its connection and ended, and many others wait behind it for their turn: what it
// took pays once, and the ones that start when that time passed end as any that took nothing
static void test_server_pressure_window_turns (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (
		server->http_cerver, (unsigned int) (SERVER_TEST_PRESSURE_TURNS_PAID * test_time_scale ())
	);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window[] = { SERVER_TEST_PRESSURE_SPENT_STREAMS };

	Http2TestClient clients[SERVER_TEST_THREADS / SERVER_TEST_MAX_RUNNING];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], ids, window, 1);

		// their requests are not complete until the other response ended
		for (unsigned int turn = 0; turn < SERVER_TEST_PRESSURE_TURNS_STREAMS; turn++) {
			http2_client_request (&clients[index], (turn * 2) + 1, "GET", "/huge", NULL, 0, false);
		}

		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_WHOLE_SIZE);

		Http2TestResponse whole;
		http2_client_response_init (&whole, (SERVER_TEST_PRESSURE_TURNS_STREAMS * 2) + 1);
		http2_client_request (&clients[index], whole.stream_id, "GET", "/whole", NULL, 0, true);
		test_check (http2_client_collect (&clients[index], &whole, 1, HTTP2_TEST_CLIENT_TIMEOUT), "no whole response");
		http2_client_response_end (&whole);

		for (unsigned int turn = 0; turn < SERVER_TEST_PRESSURE_TURNS_STREAMS; turn++) {
			http2_client_send_data (&clients[index], (turn * 2) + 1, NULL, 0, true);
		}
	}

	const unsigned int first = SERVER_TEST_THREADS + n_clients;
	test_check_unsigned_eq (test_wait_counter (&server_large_started, first, TEST_WAIT_SECONDS), first, NULL);

	double paid = 0;
	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_TURNS_REQUESTS; index++) {
		Http2TestClient client;
		http2_client_open (&client, server->port);
		http2_client_send_raw (&client, HTTP2_CLIENT_PREFACE, HTTP2_CLIENT_PREFACE_SIZE);
		http2_client_send_settings (&client, NULL, NULL, 0);

		// with event loops the settings of the cerver arrive before a thread is free, and it waits for their answer
		client.started = true;

		http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

		const int waits = (int) (SERVER_TEST_PRESSURE_TURNS_PAID * test_time_scale ());

		bool answered = false;
		Http2TestFrame frame;
		while (!answered && http2_client_next (&client, &frame, waits)) {
			answered = (frame.header.type == HTTP2_FRAME_TYPE_HEADERS) && (frame.header.stream_id == 1);
			http2_client_frame_delete (&frame);
		}

		test_check (answered, "a request was not answered");
		http2_client_close (&client);

		if (!index) paid = test_wait_now ();
	}

	const double took = test_wait_now () - paid;
	(void) fprintf (stderr, "TURNS the others ended in %.2f s\n", took);
	test_check (took < (SERVER_TEST_PRESSURE_TURNS_SOON * test_time_scale ()), "the same bytes paid for each turn");
	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");

	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// the window that each stream starts with; the microseconds in which all that the other response paid passes; what the
// last client takes, that pays for longer than the test; and the secs in which a response has to end after it opened
// its window, less than what the other one paid for
#define SERVER_TEST_PRESSURE_TWICE_WINDOW		(1 << 15)
#define SERVER_TEST_PRESSURE_TWICE_PASSED		17000000L
#define SERVER_TEST_PRESSURE_TWICE_TAKES		(1 << 21)
#define SERVER_TEST_PRESSURE_TWICE_SOON			8.0

// a response waits with its own window closed while its client takes another one of its connection, and its window
// opens when the time that the other one paid passed: the same bytes do not pay again
static void test_server_pressure_window_twice (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 window[] = { SERVER_TEST_PRESSURE_TWICE_WINDOW };

	// a thread is free for the other responses
	Http2TestClient clients[SERVER_TEST_THREADS - 1];
	const unsigned int n_clients = sizeof (clients) / sizeof (clients[0]);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], ids, window, 1);
		http2_client_request (&clients[index], 1, "GET", "/huge", NULL, 0, true);

		test_check_unsigned_eq (
			server_test_pressure_window_take (&clients[index]), SERVER_TEST_PRESSURE_TWICE_WINDOW, NULL
		);
	}

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_WHOLE_SIZE);
		http2_client_request (&clients[index], 3, "GET", "/whole", NULL, 0, true);
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_WHOLE_SIZE);

		test_check_unsigned_eq (server_test_pressure_window_take (&clients[index]), SERVER_TEST_WHOLE_SIZE, NULL);
	}

	(void) usleep (SERVER_TEST_PRESSURE_TWICE_PASSED);

	// the last thread has a client that paid for longer
	Http2TestClient last;
	http2_client_open (&last, server->port);
	http2_client_start (&last, ids, window, 1);
	http2_client_send_word (&last, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_TWICE_TAKES);
	http2_client_request (&last, 1, "GET", "/huge", NULL, 0, true);
	http2_client_send_word (&last, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_TWICE_TAKES);
	test_check_unsigned_eq (
		server_test_pressure_window_take (&last),
		SERVER_TEST_PRESSURE_TWICE_TAKES + SERVER_TEST_PRESSURE_TWICE_WINDOW, NULL
	);

	for (unsigned int index = 0; index < n_clients; index++) {
		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_SPENT_STREAMS);
	}

	const double start = test_wait_now ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);
	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "a request was not answered");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	const double took = test_wait_now () - start;
	(void) fprintf (stderr, "TWICE a stream ended in %.2f s\n", took);

	test_check (took < (SERVER_TEST_PRESSURE_TWICE_SOON * test_time_scale ()), "the same bytes paid twice");
	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");

	http2_client_close (&client);
	http2_client_close (&last);
	for (unsigned int index = 0; index < n_clients; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// a round trip that no client has, in microseconds; the secs of the test, that are more than it takes; and the ones in
// which a stream ends: the most that a distance counts, and what its client can be watched after it
#define SERVER_TEST_PRESSURE_FAR				10000000
#define SERVER_TEST_PRESSURE_FAR_TIME			600.0
#define SERVER_TEST_PRESSURE_FAR_LEAST			2.2
#define SERVER_TEST_PRESSURE_FAR_MOST			6.0

// the clients are far away and never open the windows of their streams, that wait for nothing else: their distance is
// asked too, it puts off when one of them ends, and one of them ends all the same
static void test_server_pressure_far (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	test_far_start (SERVER_TEST_PRESSURE_FAR, true, SERVER_TEST_PRESSURE_FAR_TIME);

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		server_events_open_closed (&clients[index], server->port);
		http2_client_request (&clients[index], 1, "GET", "/counted", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	const double start = test_wait_now ();

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), NULL);

	const double took = test_wait_now () - start;
	(void) fprintf (stderr, "FAR the stream ended in %.2f s\n", took);

	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check (took >= SERVER_TEST_PRESSURE_FAR_LEAST, "the distance of a client that closed its window did not count");
	test_check (
		took <= (SERVER_TEST_PRESSURE_FAR_MOST * test_time_scale ()), "a client that is far away kept its thread"
	);
	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);

	test_far_end ();

	server_test_stop (server);

}

// the same in a pool of its own, the one of a group of routes: each of its threads waits for a client that never
// opens the window of its stream, and a request for that pool waits. The threads of the default pool are free, and
// they are not the ones that it needs: one of the streams ends, and the request is answered
static void test_server_pressure_pool (void) {

	// a pool of its own is of the event loops
	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);

	test_check_ptr (http_cerver_pool_create (server->http_cerver, server_test_pool, SERVER_TEST_THREADS));

	HttpGroup *group = http_cerver_group_create (server->http_cerver, server_test_pool);
	test_check_ptr (group);
	http_group_set_pool (group, server_test_pool);
	test_check_ptr (http_group_get (group, "counted", server_test_counted_handler));
	test_check_ptr (http_group_get (group, "json", server_test_json_handler));

	server_test_run (server);
	server_counters_reset ();

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		server_events_open_closed (&clients[index], server->port);
		http2_client_request (&clients[index], 1, "GET", "/slow/counted", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without pressure"
	);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	http2_client_request (&client, 1, "GET", "/slow/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (
		http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT),
		"a request waited for the send timeout of the streams of its pool"
	);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");
	test_check (test_wait_counter (&server_large_failed, 1, TEST_WAIT_SECONDS) >= 1, "no response failed");

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

#define SERVER_TEST_PRESSURE_CONNECTIONS		(SERVER_TEST_THREADS / 2)
#define SERVER_TEST_PRESSURE_STEPS				80
#define SERVER_TEST_PRESSURE_STEP				50
#define SERVER_TEST_PRESSURE_STEP_WINDOW		(1 << 12)

// the steps before which the stream that the client takes is far from complete: no thread is free by it. And the
// ones in which the client takes it before a request waits, for longer than the time before a response is judged
#define SERVER_TEST_PRESSURE_STEPS_SOON			30
#define SERVER_TEST_PRESSURE_STEPS_BEFORE		30

// each connection keeps two threads of the pool: its client takes one stream slowly, faster than the least that
// is asked, and never opens the window of the other one. The stream that it takes does not speak for the one whose
// window it closed: with a request of another client waiting, one of those ends
static void test_server_pressure_closed (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient clients[SERVER_TEST_PRESSURE_CONNECTIONS];
	Http2TestResponse taken[SERVER_TEST_PRESSURE_CONNECTIONS][2];
	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_CONNECTIONS; index++) {
		server_events_open_closed (&clients[index], server->port);
		http2_client_request (&clients[index], 1, "GET", "/counted", NULL, 0, true);
		http2_client_request (&clients[index], 3, "GET", "/counted", NULL, 0, true);

		http2_client_response_init (&taken[index][0], 1);
		http2_client_response_init (&taken[index][1], 3);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	// each client takes one of its streams for a while: when the request arrives, they are the ones that are taken
	for (unsigned int step = 0; step < SERVER_TEST_PRESSURE_STEPS_BEFORE; step++) {
		for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_CONNECTIONS; index++) {
			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_STEP_WINDOW);
			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_STEP_WINDOW);

			(void) http2_client_collect (&clients[index], taken[index], 2, SERVER_TEST_PRESSURE_STEP / 2);
		}
	}

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without pressure"
	);

	// with a thread for each connection, the one of this client already waits for a thread
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	bool answered = false;
	unsigned int steps = 0;
	for (; !answered && (steps < SERVER_TEST_PRESSURE_STEPS); steps++) {
		for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_CONNECTIONS; index++) {
			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_STEP_WINDOW);
			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_STEP_WINDOW);

			(void) http2_client_collect (&clients[index], taken[index], 2, SERVER_TEST_PRESSURE_STEP / 2);
		}

		answered = http2_client_collect (&client, &response, 1, SERVER_TEST_PRESSURE_STEP);
	}

	test_check (answered, "a request waited for the streams whose windows are closed");

	// it was one of those that ended, and not the ones that their clients take, that are not complete either
	test_check (steps <= SERVER_TEST_PRESSURE_STEPS_SOON, "a request waited for a stream that its client takes to be complete");
	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_CONNECTIONS; index++) {
		test_check_false (taken[index][0].reset);
		test_check_false (taken[index][0].ended);
	}
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	// an event loop can keep what is left of those responses and free their threads by itself
	if (server_test_handler_type == CERVER_HANDLER_TYPE_THREADS) {
		test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");
	}

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_CONNECTIONS; index++) {
		http2_client_response_end (&taken[index][0]);
		http2_client_response_end (&taken[index][1]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

// longer than the time before a response is looked at, and less than the most that is added to it
#define SERVER_TEST_PRESSURE_STOPPED			2500

// the windows of a client that takes the small pieces of a stream and nothing more: none of their bytes is on its
// way when the large one waits. And the ones that it opens later for the rest
#define SERVER_TEST_PRESSURE_WINDOW				(SERVER_TEST_PARTS * SERVER_TEST_PART_SIZE)
#define SERVER_TEST_PRESSURE_REST				(1 << 21)

// a pool with a single thread: its client took the small pieces of a stream for some seconds without making the
// thread wait, and stops when the large one arrives, with a request of another client waiting. The first wait of
// the stream is that one, and the time that its response went on before counts: it does not end, and it arrives
static void test_server_pressure_first_wait (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	cerver_set_thpool_n_threads (server->cerver, 1);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	// its connection is there before the only thread of the pool is taken
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	// windows that take the small pieces and nothing of the large ones
	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 windows[] = { SERVER_TEST_PRESSURE_WINDOW };

	Http2TestClient taker;
	http2_client_open (&taker, server->port);
	http2_client_start (&taker, ids, windows, 1);
	http2_client_send_word (
		&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_WINDOW - HTTP2_WINDOW_DEFAULT_SIZE
	);

	http2_client_request (&taker, 1, "GET", "/parts", NULL, 0, true);

	// the small pieces arrive; the large one does not fit in its windows
	Http2TestResponse stream;
	http2_client_response_init (&stream, 1);
	test_check_false (
		http2_client_collect (
			&taker, &stream, 1, (SERVER_TEST_PARTS * (int) (SERVER_TEST_PART_INTERVAL / 1000000L)) + HTTP2_TEST_CLIENT_QUIET
		)
	);
	test_check_false (stream.reset);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	// it stops
	test_check_false (http2_client_collect (&taker, &stream, 1, SERVER_TEST_PRESSURE_STOPPED));
	test_check_false (stream.reset);
	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "the stream of a client that took it ended"
	);

	http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_REST);
	http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_REST);
	test_check (http2_client_collect (&taker, &stream, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the stream did not arrive");
	test_check_false (stream.reset);
	http2_client_response_end (&stream);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the short response did not arrive");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_close (&client);
	http2_client_close (&taker);

	server_test_stop (server);

}

// a client that opens its windows once in a while: when it does it first, every how long, and for how long
#define SERVER_TEST_PRESSURE_STEADY_FIRST		0.2
#define SERVER_TEST_PRESSURE_STEADY_EVERY		1.5
#define SERVER_TEST_PRESSURE_STEADY_SECONDS		12.0
#define SERVER_TEST_PRESSURE_STEADY_STEP		20

// how long after the window of a stream the one of its connection opens, when they open apart
#define SERVER_TEST_PRESSURE_STEADY_APART		0.1

// a send timeout that the clients that take their responses slowly do not reach
#define SERVER_TEST_PRESSURE_STEADY_TIMEOUT		60000

// each thread of the pool sends a response in one call, larger than what a stream keeps, to a client that takes
// it slowly: all that its windows have, once in a while, five times the least that is asked, so they have no room
// most of the time, as when its response is first looked at. Other requests wait for a thread all that time, and
// no response ends: what left of each one is counted as it leaves, and from that first look
// With the windows apart, the one of the stream opens first and the one of the connection a moment later: what its
// stream waits for changes each time, and nothing of what leaves between two of those changes is lost
static void server_test_pressure_steady (const unsigned int waiting, const bool apart) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_STEADY_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	// its connection is there before the threads of the pool are taken: only its requests wait for one
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	for (unsigned int index = 0; index < waiting; index++) {
		http2_client_request (&client, 1 + (index * 2), "GET", "/json", NULL, 0, true);
	}

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	const double start = test_wait_now ();
	double next = start + SERVER_TEST_PRESSURE_STEADY_FIRST;

	// when the window of the connection follows the one of the stream, 0 with none that waits
	double follows = 0;

	bool answered = false;
	while ((test_wait_now () - start) < SERVER_TEST_PRESSURE_STEADY_SECONDS) {
		if (test_wait_now () >= next) {
			for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
				if (!apart) http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, HTTP2_WINDOW_DEFAULT_SIZE);
			}

			if (apart) follows = next + SERVER_TEST_PRESSURE_STEADY_APART;

			next += SERVER_TEST_PRESSURE_STEADY_EVERY;
		}

		if ((follows > 0) && (test_wait_now () >= follows)) {
			for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
			}

			follows = 0;
		}

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			(void) http2_client_collect (&clients[index], &taken[index], 1, SERVER_TEST_PRESSURE_STEADY_STEP);
		}

		if (!answered) answered = http2_client_collect (&client, &response, 1, SERVER_TEST_PRESSURE_STEADY_STEP);
	}

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0,
		"the response of a client that takes it slowly ended"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		test_check_false (taken[index].reset);
		test_check (taken[index].body_size > HTTP2_WINDOW_DEFAULT_SIZE, "the client took nothing after its first window");
	}

	http2_client_response_end (&response);
	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

static void test_server_pressure_steady (void) {

	server_test_pressure_steady (1, false);

}

static void test_server_pressure_steady_apart (void) {

	server_test_pressure_steady (1, true);

}

// with twice as many requests waiting as the pool has threads its clients are looked at sooner, and no response
// ends either
static void test_server_pressure_steady_heavy (void) {

	server_test_pressure_steady (SERVER_TEST_THREADS * 2, false);

}

// the parts of a turn of a client that opens a byte of the window of its stream and then one of its connection,
// in milliseconds, and the seconds in which a request is answered
#define SERVER_TEST_PRESSURE_TOGGLE_BETWEEN		100
#define SERVER_TEST_PRESSURE_TOGGLE_TAKE		10
#define SERVER_TEST_PRESSURE_TOGGLE_REST		560
#define SERVER_TEST_PRESSURE_TOGGLE_SECONDS		10.0

// with a thread for each connection: each thread of the pool waits for a client that spent its windows and opens
// a byte of the one of its stream and then a byte of the one of its connection, again and again. What its stream
// waits for changes each time, and its response does not start again by it: it is the one of a client that takes
// nothing, and it ends for the request that waits
static void test_server_pressure_toggle (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_THREADS) return;

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	// its connection is there before the threads of the pool are taken: only its requests wait for one
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);

		http2_client_request (&clients[index], 1, "GET", "/counted", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	// all that their windows had
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		test_check_false (http2_client_collect (&clients[index], &taken[index], 1, HTTP2_TEST_CLIENT_QUIET));
		test_check_unsigned_eq ((unsigned int) taken[index].body_size, HTTP2_WINDOW_DEFAULT_SIZE, NULL);
	}

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	const double start = test_wait_now ();

	bool answered = false;
	while (!answered && ((test_wait_now () - start) < SERVER_TEST_PRESSURE_TOGGLE_SECONDS)) {
		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			if (!taken[index].reset) http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, 1);
		}

		answered = http2_client_collect (&client, &response, 1, SERVER_TEST_PRESSURE_TOGGLE_BETWEEN);

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, 1);
			(void) http2_client_collect (&clients[index], &taken[index], 1, SERVER_TEST_PRESSURE_TOGGLE_TAKE);
		}

		if (!answered) answered = http2_client_collect (&client, &response, 1, SERVER_TEST_PRESSURE_TOGGLE_REST);
	}

	test_check (answered, "a request waited for the clients that open their windows a byte at a time");
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

// a client that opens its windows a little at a time, again and again: every how many milliseconds, the bytes
// that are less than the least that is asked and the ones that are more, and for how long
#define SERVER_TEST_PRESSURE_DRIP_EVERY			250
#define SERVER_TEST_PRESSURE_DRIP_SLOW			768
#define SERVER_TEST_PRESSURE_DRIP_ENOUGH		3072

// the same for one that opens them many times between two looks at its response
#define SERVER_TEST_PRESSURE_DRIP_OFTEN			20
#define SERVER_TEST_PRESSURE_DRIP_OFTEN_SLOW	61
#define SERVER_TEST_PRESSURE_DRIP_OFTEN_ENOUGH	246
#define SERVER_TEST_PRESSURE_DRIP_SECONDS		10.0
#define SERVER_TEST_PRESSURE_DRIP_HEALTHY		6.0

// the times that each client opens its windows before a request waits
#define SERVER_TEST_PRESSURE_DRIP_BEFORE		2

// one client under the least with the other ones well over it: the milliseconds between the first window of each
// one, the seconds before the request waits, and the milliseconds of each turn of the test
#define SERVER_TEST_PRESSURE_MIXED_APART		62
#define SERVER_TEST_PRESSURE_MIXED_BEFORE		4.0
#define SERVER_TEST_PRESSURE_MIXED_TURN			2
#define SERVER_TEST_PRESSURE_MIXED_SLOW			3
#define SERVER_TEST_PRESSURE_MIXED_HEALTHY		32

// the bytes that a client opens each time to take so many KiB in a second, at a pace in milliseconds
#define SERVER_TEST_PRESSURE_DRIP_BYTES(kib, every)		((u32) (((kib) * 1024 * (every)) / 1000))

// the window of a stream that never has to open again
#define SERVER_TEST_PRESSURE_DRIP_OPEN			(1 << 24)

// waits for the time of a turn since the first one: the pace of the clients is the one of the clock, whatever it took
// to read them
static void server_test_pressure_drip_wait (const double first, const unsigned int turn, const int step) {

	const double left = first + (((double) (turn + 1) * step) / SERVER_TEST_MILLISECONDS_PER_SECOND) - test_wait_now ();

	if (left > 0) (void) usleep ((useconds_t) (left * SERVER_TEST_MILLISECONDS_PER_SECOND * SERVER_TEST_MICROSECONDS));

}

// each thread of the pool waits for a client that spends its windows and opens a little of them again and again
// from the start, each client at its own pace: each time ends the wait of its thread, and the next one is of the same
// response, also for the other threads, that count the ones that wait. Under the least that is asked, a response
// ends for the request that waits, whether its client opens the windows of its stream and of its connection or
// only the one of its connection; over it, none ends
static void server_test_pressure_drip (
	const u32 bytes, const int every, const bool connection_only, const bool ends
) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	// its connection is there before the threads of the pool are taken: only its request waits for one
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 open[] = { SERVER_TEST_PRESSURE_DRIP_OPEN };

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		if (connection_only) http2_client_start (&clients[index], ids, open, 1);
		else http2_client_start (&clients[index], NULL, NULL, 0);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	// one client in each step, so none of them opens its windows with another
	const int step = every / SERVER_TEST_THREADS;

	// they take their responses at their pace for a while before a request waits: when it arrives, each one is
	// already the client that it is, and none of their responses ended without it
	unsigned int turn = 0;

	const double first = test_wait_now ();
	const double before = first
		+ (((double) every * SERVER_TEST_PRESSURE_DRIP_BEFORE) / SERVER_TEST_MILLISECONDS_PER_SECOND);
	for (; test_wait_now () < before; turn++) {
		const unsigned int index = turn % SERVER_TEST_THREADS;

		http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, bytes);
		if (!connection_only) http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, bytes);

		(void) http2_client_collect_arrived (&clients[index], &taken[index], 1);
		(void) http2_client_collect_arrived (&client, &response, 1);

		server_test_pressure_drip_wait (first, turn, step);
	}

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without pressure"
	);

	http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);

	const double start = test_wait_now ();
	const double seconds = ends ? SERVER_TEST_PRESSURE_DRIP_SECONDS : SERVER_TEST_PRESSURE_DRIP_HEALTHY;

	bool answered = false;
	for (; !answered && ((test_wait_now () - start) < seconds); turn++) {
		const unsigned int index = turn % SERVER_TEST_THREADS;

		if (!taken[index].reset) {
			http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, bytes);
			if (!connection_only) http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, bytes);

			(void) http2_client_collect_arrived (&clients[index], &taken[index], 1);
		}

		answered = http2_client_collect_arrived (&client, &response, 1);

		if (!answered) server_test_pressure_drip_wait (first, turn, step);
	}

	// the clients did read what they opened after their first windows, and their pace was the one that the test
	// says: the bytes that each one opened in a second are on its side of the least
	const u64 pace = (u64) (((double) bytes * turn) / SERVER_TEST_THREADS / (test_wait_now () - first));
	const u64 least = http_cerver_get_send_pressure_min_rate (server->http_cerver);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		test_check (taken[index].body_size > HTTP2_WINDOW_DEFAULT_SIZE, "a client did not read what it opened");
	}

	if (ends) test_check (pace < least, "the clients opened their windows faster than the least");
	else test_check (pace > least, "the clients opened their windows slower than the least");

	if (ends) {
		test_check (answered, "a request waited for the clients that open their windows a little at a time");
		test_check_unsigned_eq (response.status, 200, NULL);

		test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");
	}

	else {
		// the relief is off from here: the clients do not open their windows while what is left on its way to them
		// is read, with the request still waiting, and a response that ended then would be right to end
		http_cerver_set_send_pressure_relief (server->http_cerver, false);

		test_check_false (answered);
		test_check_unsigned_eq (
			(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0,
			"the response of a client that takes more than the least ended"
		);

		// what is left on its way to them is read: a stream that ended to free its thread was reset
		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			(void) http2_client_collect (&clients[index], &taken[index], 1, HTTP2_TEST_CLIENT_QUIET);

			test_check_false (taken[index].reset);
		}
	}

	http2_client_response_end (&response);
	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

static void test_server_pressure_drip (void) {

	server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_SLOW, SERVER_TEST_PRESSURE_DRIP_EVERY, false, true);

}

static void test_server_pressure_drip_connection (void) {

	server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_SLOW, SERVER_TEST_PRESSURE_DRIP_EVERY, true, true);

}

static void test_server_pressure_drip_enough (void) {

	server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_ENOUGH, SERVER_TEST_PRESSURE_DRIP_EVERY, false, false);

}

static void test_server_pressure_drip_often (void) {

	server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_OFTEN_SLOW, SERVER_TEST_PRESSURE_DRIP_OFTEN, false, true);

}

static void test_server_pressure_drip_often_enough (void) {

	server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_OFTEN_ENOUGH, SERVER_TEST_PRESSURE_DRIP_OFTEN, false, false);

}

// what the clients of the mixed test did, when it fails
static void server_test_pressure_mixed_print (
	const ServerTest *server, const Http2TestResponse *taken, const u64 *opened, const double *last, const double first
) {

	(void) fprintf (
		stderr, "MIXED cuts %u after %.3f s\n",
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), test_wait_now () - first
	);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		(void) fprintf (
			stderr, "MIXED client %u reset %d error %u ended %d opened %lu read %zu frames %u last window at %.3f s\n",
			index, taken[index].reset, taken[index].reset_error, taken[index].ended,
			(unsigned long) opened[index], taken[index].body_size, taken[index].n_data_frames, last[index] - first
		);
	}

}

// the first client opens its windows under the least and the other ones well over it, each one at its own time, and
// they do it for a while before a request waits: the response that ends for it is the one of the slow client, and
// the ones of the other clients go on
static void test_server_pressure_drip_mixed (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	// its connection is there before the threads of the pool are taken: only its request waits for one
	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	const double every = (double) SERVER_TEST_PRESSURE_DRIP_EVERY / SERVER_TEST_MILLISECONDS_PER_SECOND;
	const double first = test_wait_now ();

	u32 bytes[SERVER_TEST_THREADS];
	u64 opened[SERVER_TEST_THREADS];
	double next[SERVER_TEST_THREADS];
	double last[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		bytes[index] = SERVER_TEST_PRESSURE_DRIP_BYTES (
			index ? SERVER_TEST_PRESSURE_MIXED_HEALTHY : SERVER_TEST_PRESSURE_MIXED_SLOW, SERVER_TEST_PRESSURE_DRIP_EVERY
		);

		opened[index] = 0;
		next[index] = first
			+ (((double) index * SERVER_TEST_PRESSURE_MIXED_APART) / SERVER_TEST_MILLISECONDS_PER_SECOND);
		last[index] = first;
	}

	bool asked = false;
	bool answered = false;
	const double most = SERVER_TEST_PRESSURE_MIXED_BEFORE + SERVER_TEST_PRESSURE_DRIP_SECONDS;
	while (!answered && ((test_wait_now () - first) < most)) {
		const double now = test_wait_now ();

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			if (!taken[index].reset && (now >= next[index])) {
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, bytes[index]);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, bytes[index]);

				opened[index] += bytes[index];
				next[index] += every;
				last[index] = now;
			}

			(void) http2_client_collect_arrived (&clients[index], &taken[index], 1);
		}

		if (!asked && ((now - first) >= SERVER_TEST_PRESSURE_MIXED_BEFORE)) {
			test_check_unsigned_eq (
				(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0,
				"a response ended without pressure"
			);

			http2_client_request (&client, 1, "GET", "/json", NULL, 0, true);
			asked = true;
		}

		answered = http2_client_collect_arrived (&client, &response, 1);

		if (!answered) (void) usleep ((useconds_t) (SERVER_TEST_PRESSURE_MIXED_TURN * SERVER_TEST_MICROSECONDS));
	}

	// what is left on its way to them is read: a stream that ended to free a thread was reset. The relief is off
	// first: they do not open their windows while they are read
	http_cerver_set_send_pressure_relief (server->http_cerver, false);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		(void) http2_client_collect (&clients[index], &taken[index], 1, HTTP2_TEST_CLIENT_QUIET);
	}

	bool healthy = true;
	for (unsigned int index = 1; index < SERVER_TEST_THREADS; index++) {
		if (taken[index].reset) healthy = false;
	}

	if (!answered || !taken[0].reset || !healthy) server_test_pressure_mixed_print (server, taken, opened, last, first);

	test_check (answered, "a request waited for a client that opens its windows a little at a time");
	test_check_unsigned_eq (response.status, 200, NULL);

	test_check (taken[0].reset, "the response of the slow client did not end");
	test_check (healthy, "the response of a client that takes more than the least ended");

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 1,
		"more than the response of the slow client ended"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

// the bytes that a client opens of its windows each time, the milliseconds between two of them, the requests that
// wait and the seconds that they do
#define SERVER_TEST_PRESSURE_WINDOW_BYTES		32768
#define SERVER_TEST_PRESSURE_WINDOW_EVERY		640
#define SERVER_TEST_PRESSURE_WINDOW_WAITING		12
#define SERVER_TEST_PRESSURE_WINDOW_SECONDS		3.5

// every thread of a pool waits for a client that spent the window that its stream started with before its thread
// waited for it, and that opens half of it again each time that it read that much, well over the minimum: the first
// time is after the response settled, so nothing left its stream since the first wait when it is looked at then.
// With more than twice as many requests waiting as the pool has threads, it is watched for its two seconds all the
// same, and none of their responses ends
static void test_server_pressure_window_reader (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	// their connections are there before the threads of the pool are taken: only their requests wait for one, and
	// each one has its own, as a connection only has a part of the pool for its streams
	Http2TestClient waiting[SERVER_TEST_PRESSURE_WINDOW_WAITING];
	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_WINDOW_WAITING; index++) {
		http2_client_open (&waiting[index], server->port);
		http2_client_start (&waiting[index], NULL, NULL, 0);
	}

	Http2TestClient clients[SERVER_TEST_THREADS];
	Http2TestResponse taken[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_response_init (&taken[index], 1);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	Http2TestResponse responses[SERVER_TEST_PRESSURE_WINDOW_WAITING];
	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_WINDOW_WAITING; index++) {
		http2_client_request (&waiting[index], 1, "GET", "/json", NULL, 0, true);
		http2_client_response_init (&responses[index], 1);
	}

	const double every = (double) SERVER_TEST_PRESSURE_WINDOW_EVERY / SERVER_TEST_MILLISECONDS_PER_SECOND;
	const double first = test_wait_now ();

	double next = first + every;
	while ((test_wait_now () - first) < SERVER_TEST_PRESSURE_WINDOW_SECONDS) {
		const bool opens = (test_wait_now () >= next);
		if (opens) next += every;

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			if (opens && !taken[index].reset) {
				const u32 bytes = SERVER_TEST_PRESSURE_WINDOW_BYTES;

				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, bytes);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, bytes);
			}

			(void) http2_client_collect_arrived (&clients[index], &taken[index], 1);
		}

		for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_WINDOW_WAITING; index++) {
			(void) http2_client_collect_arrived (&waiting[index], &responses[index], 1);
		}

		(void) usleep ((useconds_t) (SERVER_TEST_PRESSURE_MIXED_TURN * SERVER_TEST_MICROSECONDS));
	}

	// the relief is off from here: the clients do not open their windows while what is left on its way to them is
	// read, with the requests still waiting
	http_cerver_set_send_pressure_relief (server->http_cerver, false);

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0,
		"the response of a client that takes more than the least ended"
	);

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		(void) http2_client_collect (&clients[index], &taken[index], 1, HTTP2_TEST_CLIENT_QUIET);

		test_check_false (taken[index].reset);
		test_check (taken[index].body_size > HTTP2_WINDOW_DEFAULT_SIZE, "a client did not read what it opened");
	}

	for (unsigned int index = 0; index < SERVER_TEST_PRESSURE_WINDOW_WAITING; index++) {
		http2_client_response_end (&responses[index]);
		http2_client_close (&waiting[index]);
	}

	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_response_end (&taken[index]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

// at any pace, faster and slower than the looks at a response and than what makes two of them follow each other:
// under the least that is asked no client keeps its thread, and over it none loses it. What a client takes at
// once every second and a half is counted in windows of two seconds: it is over the least in all of them with
// four times as much
static void test_server_pressure_drip_paces (void) {

	static const int paces[] = { 100, 400, 600, 750, 900, 1500 };

	for (unsigned int index = 0; index < (sizeof (paces) / sizeof (paces[0])); index++) {
		server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_BYTES (3, paces[index]), paces[index], false, true);
	}

}

static void test_server_pressure_drip_paces_enough (void) {

	static const int paces[] = { 100, 600, 1500 };

	for (unsigned int index = 0; index < (sizeof (paces) / sizeof (paces[0])); index++) {
		server_test_pressure_drip (SERVER_TEST_PRESSURE_DRIP_BYTES (32, paces[index]), paces[index], false, false);
	}

}

// the buffer to receive of a client whose socket is what limits it
#define SERVER_TEST_PRESSURE_SMALL_BUFFER		4096

// a client with a small buffer to receive, that has to be set before it connects
static void server_test_pressure_open_small (Http2TestClient *client, const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	const int size = SERVER_TEST_PRESSURE_SMALL_BUFFER;
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	struct sockaddr_in target;
	(void) memset (&target, 0, sizeof (struct sockaddr_in));
	target.sin_family = AF_INET;
	target.sin_port = htons (port);
	(void) inet_pton (AF_INET, "127.0.0.1", &target.sin_addr);
	test_check_int_eq (
		connect (fd, (const struct sockaddr *) &target, sizeof (struct sockaddr_in)), 0,
		"failed to connect to the test cerver"
	);

	http2_client_open_fd (client, fd);

}

// the seconds that the handler of a stream takes between two of its pieces, the ones that the test goes on after
// them, and what its client opens of its windows every quarter of a second then, some times the least that is asked
#define SERVER_TEST_PRESSURE_PAUSE_SECONDS		8.0
#define SERVER_TEST_PRESSURE_PAUSE_AFTER		8.0
#define SERVER_TEST_PRESSURE_PAUSE_EVERY		0.25
#define SERVER_TEST_PRESSURE_PAUSE_BYTES		12800

// a longer pause for the stream whose first piece waits in its socket, where a little more is taken at once, and
// the seconds that its client keeps its window closed after it
#define SERVER_TEST_PRESSURE_PAUSE_LONG			12.0
#define SERVER_TEST_PRESSURE_PAUSE_WINDOW		1.0

// the milliseconds before the client of the stream opens its window for its first piece: its thread waits for it
// for longer than a response is given to settle
#define SERVER_TEST_PRESSURE_PAUSE_FIRST		800

// a client takes the first piece of a stream after a moment, and the handler of the stream takes some seconds before
// the next ones, while the other threads of the pool send to clients that take their responses slowly, more than
// the least. A request waits when the stream goes on. The time that its handler took is not of its client: one that
// takes the rest slowly keeps its thread, and one that takes nothing more ends as any other
// When its first piece waits in its socket, its windows have room for it and its client does not read for a moment;
// after the pause, the next piece waits first for the window of its stream and then in its socket: the pause is
// taken off the waits of the socket too, that were the ones before it
static void server_test_pressure_pause (const bool takes, const bool in_socket) {

	if (in_socket && (server_test_handler_type != CERVER_HANDLER_TYPE_THREADS)) return;

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_STEADY_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();
	server_gate_reset ();

	// the stream starts without a window: its first piece waits for its client, that takes it a moment later. The
	// cerver asks the connections that are quiet for some seconds whether they are there: these clients keep those
	// frames, and answer them
	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 first[] = { SERVER_TEST_PAUSE_FIRST };

	Http2TestClient taker;
	if (in_socket) {
		server_test_pressure_open_small (&taker, server->port);
		http2_client_start (&taker, ids, first, 1);
	}

	else server_events_open_closed (&taker, server->port);

	taker.keep_goaways = true;
	taker.answer_pings = true;
	http2_client_request (&taker, 1, "GET", "/pause", NULL, 0, true);

	Http2TestResponse stream;
	http2_client_response_init (&stream, 1);

	// its client does not read its socket, or does not open its window, for a moment
	if (in_socket) (void) poll (NULL, 0, SERVER_TEST_PRESSURE_PAUSE_FIRST);

	else {
		test_check_false (http2_client_collect (&taker, &stream, 1, SERVER_TEST_PRESSURE_PAUSE_FIRST));

		http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PAUSE_FIRST);
	}

	if (in_socket) (void) http2_client_collect (&taker, &stream, 1, HTTP2_TEST_CLIENT_QUIET);
	server_gate_wait_blocked (1);

	(void) http2_client_collect (&taker, &stream, 1, HTTP2_TEST_CLIENT_QUIET);
	test_check_unsigned_eq ((unsigned int) stream.body_size, SERVER_TEST_PAUSE_FIRST, NULL);

	// the other threads: clients that take all that their windows have, once in a while. The request that waits
	// when the handler goes on is another stream of the first one: a connection that is quiet for the seconds of
	// the pause is ended, and with a thread for each connection a new one waits for a thread to start
	Http2TestClient clients[SERVER_TEST_THREADS - 1];
	Http2TestResponse taken[SERVER_TEST_THREADS - 1][2];
	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);
		clients[index].keep_goaways = true;
		clients[index].answer_pings = true;

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_response_init (&taken[index][0], 1);
		http2_client_response_init (&taken[index][1], 3);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	const double start = test_wait_now ();
	const double goes = start + (in_socket ? SERVER_TEST_PRESSURE_PAUSE_LONG : SERVER_TEST_PRESSURE_PAUSE_SECONDS);
	const double ends = goes + SERVER_TEST_PRESSURE_PAUSE_AFTER;

	double next = start + SERVER_TEST_PRESSURE_STEADY_FIRST;
	double opens = goes + (in_socket ? SERVER_TEST_PRESSURE_PAUSE_WINDOW : 0);
	bool opened = false;
	bool gone = false;

	// what is read of its socket once its windows are open, some times the least that is asked, without its frames
	static u8 drained[SERVER_TEST_PRESSURE_PAUSE_BYTES];

	while (test_wait_now () < ends) {
		const double now = test_wait_now ();

		if (now >= next) {
			for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) {
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, HTTP2_WINDOW_DEFAULT_SIZE);
			}

			next += SERVER_TEST_PRESSURE_STEADY_EVERY;
		}

		// the handler goes on, with a request that waits for a thread
		if (!gone && (now >= goes)) {
			test_check_unsigned_eq (
				(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without pressure"
			);

			http2_client_request (&clients[0], 3, "GET", "/json", NULL, 0, true);

			server_gate_release ();

			gone = true;
		}

		// its windows open a little at a time; or all at once after a moment, and what limits it is its socket
		if (gone && takes && !in_socket && (now >= opens)) {
			http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_PAUSE_BYTES);
			http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_PAUSE_BYTES);

			opens += SERVER_TEST_PRESSURE_PAUSE_EVERY;
		}

		if (gone && takes && in_socket && !opened && (now >= opens)) {
			http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_DRIP_OPEN);
			http2_client_send_word (&taker, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_PRESSURE_DRIP_OPEN);

			opened = true;
		}

		if (opened && (now >= opens)) {
			(void) recv (taker.fd, drained, SERVER_TEST_PRESSURE_PAUSE_BYTES, MSG_DONTWAIT);

			opens += SERVER_TEST_PRESSURE_PAUSE_EVERY;
		}

		for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) {
			(void) http2_client_collect (&clients[index], taken[index], 2, SERVER_TEST_PRESSURE_TOGGLE_TAKE);
		}

		// the frames of the stream are read until its socket is what is taken slowly
		if (!opened) (void) http2_client_collect (&taker, &stream, 1, SERVER_TEST_PRESSURE_TOGGLE_TAKE);
		else (void) poll (NULL, 0, SERVER_TEST_PRESSURE_TOGGLE_TAKE);
	}

	test_check_true (gone);

	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) test_check_false (taken[index][0].reset);

	if (takes) {
		if (!in_socket) test_check_false (stream.reset);
		test_check_unsigned_eq (
			(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0,
			"a stream ended for the time that its handler took"
		);
		test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);
	}

	else {
		test_check (stream.reset, "the stream of a client that stopped taking it kept its thread");
		test_check_unsigned_eq (
			(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 1, "another response ended"
		);
	}

	http2_client_response_end (&stream);
	http2_client_close (&taker);
	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) {
		http2_client_response_end (&taken[index][0]);
		http2_client_response_end (&taken[index][1]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

static void test_server_pressure_pause (void) {

	server_test_pressure_pause (true, false);

}

static void test_server_pressure_pause_stopped (void) {

	server_test_pressure_pause (false, false);

}

static void test_server_pressure_pause_socket (void) {

	server_test_pressure_pause (true, true);

}

// what a client reads of its socket each time, four times in a second: less than the least that is asked in all;
// the seconds that it reads before a request waits, and the ones in which one of its responses ends
#define SERVER_TEST_PRESSURE_SHARED_BYTES		1280
#define SERVER_TEST_PRESSURE_SHARED_EVERY		250
#define SERVER_TEST_PRESSURE_SHARED_BEFORE		3.0
#define SERVER_TEST_PRESSURE_SHARED_SECONDS		10.0

// with a thread for each connection: two streams of one client share its socket, that has a small buffer, and
// their client reads less than the least that is asked. While one of their threads writes, the other one waits
// for the socket: that time is of their client, that takes what it takes of its whole connection, and it is not
// taken off as the pause of a handler. With a request that waits, one of them ends
static void test_server_pressure_shared (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_THREADS) return;

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_STEADY_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	static const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	static const u32 open[] = { SERVER_TEST_PRESSURE_DRIP_OPEN };

	// its windows never limit it: its socket does
	Http2TestClient slow;
	server_test_pressure_open_small (&slow, server->port);
	http2_client_start (&slow, ids, open, 1);
	http2_client_send_word (&slow, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_PRESSURE_DRIP_OPEN);

	http2_client_request (&slow, 1, "GET", "/narrow", NULL, 0, true);
	http2_client_request (&slow, 3, "GET", "/narrow", NULL, 0, true);

	// the other threads: clients that take all that their windows have, once in a while
	Http2TestClient clients[SERVER_TEST_THREADS - 2];
	Http2TestResponse taken[SERVER_TEST_THREADS - 2][2];
	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 2); index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);

		http2_client_request (&clients[index], 1, "GET", "/whole", NULL, 0, true);
		http2_client_response_init (&taken[index][0], 1);
		http2_client_response_init (&taken[index][1], 3);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS, TEST_WAIT_SECONDS), SERVER_TEST_THREADS, NULL
	);

	static u8 drained[SERVER_TEST_PRESSURE_SHARED_BYTES];

	const double start = test_wait_now ();
	const double waits = start + SERVER_TEST_PRESSURE_SHARED_BEFORE;
	const double ends = waits + SERVER_TEST_PRESSURE_SHARED_SECONDS;

	double next = start + SERVER_TEST_PRESSURE_STEADY_FIRST;
	double reads = start;
	bool waiting = false;

	while ((test_wait_now () < ends) && !http_cerver_get_send_pressure_cuts (server->http_cerver)) {
		const double now = test_wait_now ();

		if (now >= next) {
			for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 2); index++) {
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_WINDOW_DEFAULT_SIZE);
				http2_client_send_word (&clients[index], HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, HTTP2_WINDOW_DEFAULT_SIZE);
			}

			next += SERVER_TEST_PRESSURE_STEADY_EVERY;
		}

		// the bytes of its two streams are not told apart: they are only taken from its socket
		if (now >= reads) {
			(void) recv (slow.fd, drained, SERVER_TEST_PRESSURE_SHARED_BYTES, MSG_DONTWAIT);

			reads += ((double) SERVER_TEST_PRESSURE_SHARED_EVERY / SERVER_TEST_MILLISECONDS_PER_SECOND);
		}

		if (!waiting && (now >= waits)) {
			test_check_unsigned_eq (
				(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0, "a response ended without pressure"
			);

			http2_client_request (&clients[0], 3, "GET", "/json", NULL, 0, true);

			waiting = true;
		}

		for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 2); index++) {
			(void) http2_client_collect (&clients[index], taken[index], 2, SERVER_TEST_PRESSURE_TOGGLE_TAKE);
		}
	}

	test_check_true (waiting);
	test_check (
		http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1,
		"the streams of a client that reads too little kept their threads"
	);

	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 2); index++) test_check_false (taken[index][0].reset);

	http2_client_close (&slow);
	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 2); index++) {
		http2_client_response_end (&taken[index][0]);
		http2_client_response_end (&taken[index][1]);
		http2_client_close (&clients[index]);
	}

	server_test_stop (server);

}

#define SERVER_TEST_PRESSURE_ROUNDS				24

// each thread of the pool sends a large response to a client that reads it at once, again and again, while another
// client asks for short ones: the waits of those threads are woken up many times in an instant, requests wait for
// an instant too, and no response ends
static void test_server_pressure_healthy (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, SERVER_TEST_PRESSURE_SEND_TIMEOUT);
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient clients[SERVER_TEST_THREADS];
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
		http2_client_open (&clients[index], server->port);
		http2_client_start (&clients[index], NULL, NULL, 0);
	}

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	for (unsigned int round = 0; round < SERVER_TEST_PRESSURE_ROUNDS; round++) {
		const u32 stream_id = 1 + (round * 2);

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			http2_client_request (&clients[index], stream_id, "GET", "/counted", NULL, 0, true);
			server_events_open_window (&clients[index], stream_id);
		}

		http2_client_request (&client, stream_id, "GET", "/json", NULL, 0, true);

		for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) {
			Http2TestResponse large;
			http2_client_response_init (&large, stream_id);
			test_check (
				http2_client_collect (&clients[index], &large, 1, HTTP2_TEST_CLIENT_TIMEOUT), "a large response did not arrive"
			);
			server_test_check_body (&large, server_test_large, SERVER_TEST_LARGE_SIZE);
			http2_client_response_end (&large);
		}

		Http2TestResponse response;
		http2_client_response_init (&response, stream_id);
		test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "a short response did not arrive");
		test_check_unsigned_eq (response.status, 200, NULL);
		http2_client_response_end (&response);
	}

	test_check_unsigned_eq (
		(unsigned int) http_cerver_get_send_pressure_cuts (server->http_cerver), 0,
		"the response of a client that reads ended"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_close (&client);
	for (unsigned int index = 0; index < SERVER_TEST_THREADS; index++) http2_client_close (&clients[index]);

	server_test_stop (server);

}

// the send deadline of a response of HTTP/2 is renewed while its client takes it. The tests use a send timeout of two
// seconds that counts as the default one, that nobody chose: only that one is renewed, and it is 32 seconds, so they
// write the fields; no function of the library does that, on purpose. Their clients are far from the least rate, the
// 8 KiB per second of the default: 16 KiB in a send timeout
#define SERVER_TEST_RENEW_TIMEOUT				2000
// what a client opens of its windows each time, and the milliseconds between two of them: 128 KiB per second
#define SERVER_TEST_RENEW_OPEN					32768
#define SERVER_TEST_RENEW_EVERY					250
// the milliseconds between two looks of a client at what arrived
#define SERVER_TEST_RENEW_TURN					10
#define SERVER_TEST_RENEW_SLOW_TURN				50
// what a client that opened its windows once takes each time that it looks, each 50 milliseconds
#define SERVER_TEST_RENEW_PIECE					104858

// the largest piece that one of them takes each time
#define SERVER_TEST_RENEW_MOST_PIECE			(1 << 18)

// the most seconds of a client
#define SERVER_TEST_RENEW_PATIENCE				90.0

// the threads of the pool of the next cerver of these tests, 0 for the usual ones
static unsigned int server_test_renew_pool = 0;

// the seconds that the requests of the next cerver of these tests wait for a thread, 0 for the ones of the default
static unsigned int server_test_renew_wait = 0;

// the client of the next cerver of these tests takes its response a little over the least rate: it takes less each
// second when the times are scaled, so the least rate is scaled with them
static bool server_test_renew_rate_scaled = false;

// the next cerver of these tests has the relief of the pools on, or as it is by default, off: nothing is renewed then
static bool server_test_renew_relieved = true;

static void server_test_renew_relieve (ServerTest *server) {

	if (server_test_renew_relieved) {
		server_test_relieve (server);
	}

	else {
		test_check_true (http_cerver_get_send_progress (server->http_cerver));
		test_check_false (http_cerver_get_send_pressure_relief (server->http_cerver));
	}

}

static ServerTest *server_test_renew_start (const bool renewed, const unsigned int max) {

	ServerTest *server = server_test_create (NULL, NULL);

	server->http_cerver->send_timeout = test_milliseconds (SERVER_TEST_RENEW_TIMEOUT);
	server->http_cerver->send_timeout_set = false;
	server->cerver->send_timeout_set = false;
	server_test_renew_relieve (server);

	if (!renewed) http_cerver_set_send_progress (server->http_cerver, false);
	if (max) http_cerver_set_send_max_milliseconds (server->http_cerver, test_milliseconds (max));

	if (server_test_renew_pool) cerver_set_thpool_n_threads (server->cerver, server_test_renew_pool);

	if (server_test_renew_rate_scaled) {
		http_cerver_set_send_pressure_min_rate (
			server->http_cerver, http_cerver_get_send_pressure_min_rate (server->http_cerver) / test_time_scale ()
		);
	}

	// the requests that wait for their turn behind a response wait longer when the times are scaled
	if (server_test_renew_wait) {
		cerver_set_overload_wait_timeout (server->cerver, server_test_renew_wait * test_time_scale ());
	}

	else if (test_time_scale () > 1) {
		cerver_set_overload_wait_timeout (server->cerver, CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT * test_time_scale ());
	}

	server_test_run (server);
	server_counters_reset ();

	return server;

}

static double server_test_renew_timeout (void) {

	return (double) test_milliseconds (SERVER_TEST_RENEW_TIMEOUT) / SERVER_TEST_MILLISECONDS_PER_SECOND;

}

// what the client of a test of the renewal does with a stream
typedef struct ServerTestRenew {

	// what it opens of the window of the stream and of the one of the connection each time, 0 for nothing
	u32 stream_open;
	u32 connection_open;

	// what it opens of the two once, a moment after it asked, when its stream already waits with the window that it
	// started with closed; 0 for nothing
	u32 once;

	// it reads what arrives; one that does not only waits
	bool reads;

	// the seconds until its response ended, whole or not; until its cerver gave it up, 0 if it did not; and until
	// its last bytes
	double ended;
	double failed;
	double last;

	// the bytes that it took of its connection, when it opened its windows once: it takes them a piece each time,
	// without looking at their frames, so that what it takes does not depend on the buffers of the machine
	size_t taken;

	// the piece that it takes each time when it opened its windows once, 0 for the usual one; and the send timeouts
	// after which it stops looking, with its response as it is, 0 for none
	size_t piece;
	double stop;

} ServerTestRenew;

// the cerver that a client of a test of the renewal stops while it takes its response, NULL for none; the send
// timeouts after which it stops it; and the seconds that its stop took
static ServerTest *server_test_renew_stops = NULL;
static double server_test_renew_stops_at = 0;
static double server_test_renew_stopped = 0;
static bool server_test_renew_stop_alive = false;

// a client asks for a path and takes its response as it was told, until the response ends, its handler fails or the
// patience of the test does. Its looks are farther apart with the scale of the run, as its send timeout is longer
static void server_test_renew_take (
	Http2TestClient *client, Http2TestResponse *response, const char *path, ServerTestRenew *renew
) {

	http2_client_request (client, 1, "GET", path, NULL, 0, true);
	http2_client_response_init (response, 1);

	renew->ended = 0;
	renew->failed = 0;
	renew->last = 0;
	renew->taken = 0;

	static char piece[SERVER_TEST_RENEW_MOST_PIECE];

	const double scale = (double) test_time_scale ();

	const double start = test_wait_now ();
	const double every = ((double) SERVER_TEST_RENEW_EVERY * scale) / SERVER_TEST_MILLISECONDS_PER_SECOND;
	const double patience = SERVER_TEST_RENEW_PATIENCE * scale;

	// one that opened all its window takes a piece each time that it looks, 2 MiB per second: a response of 16 MiB
	// in four send timeouts
	const unsigned int turn = renew->once ? SERVER_TEST_RENEW_SLOW_TURN : SERVER_TEST_RENEW_TURN;

	if (renew->once) {
		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_EVERY * SERVER_TEST_MICROSECONDS * test_time_scale ()));

		http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, renew->once);
		http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, renew->once);
	}

	double next = start + every;
	size_t taken = 0;
	bool done = false;
	bool closed = false;
	int closed_errno = 0;

	bool stopping = false;
	double stopped = 0;
	pthread_t stopper;
	while (!done && ((test_wait_now () - start) < patience)) {
		if (test_wait_now () >= next) {
			next += every;

			if (renew->connection_open) {
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, renew->connection_open);
			}

			if (renew->stream_open) {
				http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, renew->stream_open);
			}
		}

		if (renew->reads && renew->once) {
			size_t left = renew->piece ? renew->piece : SERVER_TEST_RENEW_PIECE;
			while (left && !done) {
				const ssize_t bytes = recv (client->fd, piece, left, MSG_DONTWAIT);
				if (bytes > 0) {
					renew->taken += (size_t) bytes;
					renew->last = test_wait_now () - start;
					left -= (size_t) bytes;
				}

				else {
					if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) {
						closed = true;
						closed_errno = bytes ? errno : 0;
						done = true;
					}

					left = 0;
				}
			}

			// all the body, with its frames: its handler says if the response left whole. A connection that ended
			// with all of it taken is one whose response arrived too
			const bool returned = __atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST)
				&& !__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST);
			if ((renew->taken >= renew->once) && returned) {
				renew->ended = test_wait_now () - start;
				done = true;
			}

			// what it saw, each time: a run that passes says it too
			if (done) {
				(void) printf (
					"its client took %zu bytes in %.1f seconds: %s, its connection %s (errno %d), "
					"handlers ended %u, failed %u\n",
					renew->taken, test_wait_now () - start, (renew->ended > 0) ? "whole" : "NOT WHOLE",
					closed ? "ended in the look of its last bytes" : "stayed open", closed_errno,
					__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST),
					__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)
				);
			}
		}

		else if (renew->reads) {
			const bool ended = http2_client_collect_arrived (client, response, 1);

			if (response->body_size > taken) {
				taken = response->body_size;
				renew->last = test_wait_now () - start;
			}

			if (ended || client->closed) {
				renew->ended = test_wait_now () - start;
				done = true;
			}
		}

		if (!done && __atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)) {
			renew->failed = test_wait_now () - start;
			done = true;

			if (renew->once && renew->reads) {
				(void) printf ("its handler failed after %zu bytes, %.1f seconds\n", renew->taken, renew->failed);
			}
		}

		const double stop = renew->stop * server_test_renew_timeout ();
		if (!done && (renew->stop > 0) && ((test_wait_now () - start) >= stop)) done = true;

		// its cerver stops in another thread, and the client goes on as it was
		if (
			server_test_renew_stops && !stopping
			&& ((test_wait_now () - start) >= (server_test_renew_stops_at * server_test_renew_timeout ()))
		) {
			stopping = true;
			stopped = test_wait_now ();
			server_test_renew_stop_alive = !__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST);
			test_check_int_eq (
				pthread_create (&stopper, NULL, server_test_stopper, server_test_renew_stops), 0, NULL
			);
		}

		if (!done) (void) usleep ((useconds_t) (turn * SERVER_TEST_MICROSECONDS * test_time_scale ()));
	}

	if (stopping) {
		test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);
		server_test_renew_stopped = test_wait_now () - stopped;
	}

	// a response that its cerver gave up is one whose handler failed, or whose stream was reset or left without its
	// end: the client can know before the counter of the handler says it
	if (!renew->once && (renew->failed <= 0) && (renew->ended > 0) && (response->reset || !response->ended)) {
		renew->failed = renew->ended;
	}

}

// a client that opens its windows a little at a time, well over the least rate, has all its response, that takes four
// send timeouts
static void test_server_renew_whole (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { SERVER_TEST_RENEW_OPEN, SERVER_TEST_RENEW_OPEN, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/whole", &renew);

	test_check (
		response.ended && !response.reset, "the response of a client that opened its windows did not end"
	);
	test_check_unsigned_eq ((unsigned int) response.body_size, SERVER_TEST_WHOLE_SIZE, NULL);
	test_check (
		renew.ended > (2.0 * server_test_renew_timeout ()),
		"the response did not take more than two send timeouts: the test did not need its deadline to be renewed"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the handler of a response fails in a part of the send timeouts of the test
static void server_test_renew_fails (
	const ServerTestRenew *renew, const double least, const double most, const char *message
) {

	test_check (renew->failed > 0, message);
	test_check (renew->failed >= (least * server_test_renew_timeout ()), "the response ended before its send timeout");
	test_check (renew->failed < (most * server_test_renew_timeout ()), message);

}

// the same client, with the renewal off: its response ends after its send timeout, as before
static void test_server_renew_off (void) {

	ServerTest *server = server_test_renew_start (false, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { SERVER_TEST_RENEW_OPEN, SERVER_TEST_RENEW_OPEN, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/whole", &renew);

	server_test_renew_fails (
		&renew, 0.9, 1.8, "a response that takes four send timeouts did not end without the renewal"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the same client, of a cerver with its defaults: the renewal is on but the relief of the pools is not, and no deadline
// is renewed without it
static void test_server_renew_default (void) {

	server_test_renew_relieved = false;
	ServerTest *server = server_test_renew_start (true, 0);
	server_test_renew_relieved = true;

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { SERVER_TEST_RENEW_OPEN, SERVER_TEST_RENEW_OPEN, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/whole", &renew);

	server_test_renew_fails (
		&renew, 0.9, 1.8, "a response that takes four send timeouts did not end without the relief of the pools"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// a client that never opens its windows: its stream waits with its window closed and nothing leaves it after the
// window that it started with, 64 KiB. With an event loop that one can leave the queue of the stream after its first
// wait, when its count starts, and in this test it is more than the least rate asks for in a send timeout of two
// seconds, 16 KiB: the response is renewed once, and ends in its second send timeout at the latest. With the 32
// seconds of the default the least is 256 KiB, and a window of 64 KiB does not reach it
static void test_server_renew_closed (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { 0, 0, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/whole", &renew);

	server_test_renew_fails (
		&renew, 0.9, 2.8, "the response of a client that does not open its windows was renewed twice"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the same client with a window to start with under the least of a send timeout, 8 KiB: what leaves in it does not
// renew the deadline, and the response ends after its first send timeout, as one of the default does with a window
// of 64 KiB
#define SERVER_TEST_RENEW_SMALL_WINDOW			8192

static void test_server_renew_closed_small (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_SMALL_WINDOW };

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);

	ServerTestRenew renew = { 0, 0, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/whole", &renew);

	server_test_renew_fails (
		&renew, 0.9, 1.8, "the response of a client with a small window that it does not open was renewed"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the window of the stream is open and the one of the connection is not: what counts is what the client confirmed of
// its connection, that is nothing after the window that it started with. Its kernel can confirm that one after the
// first wait of the stream, when its count starts, so the response ends in its second send timeout at the latest
static void test_server_renew_connection_closed (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { SERVER_TEST_RENEW_OPEN, 0, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/whole", &renew);

	server_test_renew_fails (
		&renew, 0.9, 2.8, "the response of a client that does not open the window of its connection was renewed twice"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// a stream waits once with its window closed, the one that it started with; then its client opens all of it at once
// and reads, slower than the response is sent: from there its thread only waits for the socket, and what left the
// stream when it waited is old. It has all its response
static void test_server_renew_opened (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_HUGE_SIZE, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	test_check (
		(renew.ended > 0) && (renew.taken >= SERVER_TEST_HUGE_SIZE),
		"the response of a client that reads ended with what left it before"
	);
	test_check (
		renew.ended > (2.0 * server_test_renew_timeout ()), "the response did not take more than two send timeouts"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the same stream, whose client opens all its window and does not read anymore: it ends in its second send timeout
// at the latest
static void test_server_renew_opened_unread (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_HUGE_SIZE, false, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	server_test_renew_fails (
		&renew, 0.9, 2.8, "the response of a client that opened its window and does not read was renewed twice"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// a client opens a part of its window and reads: its deadline is renewed while its thread waits for the socket; then
// the window ends, the client does not open it again, and the response ends in the send timeout after the one in
// which something left the stream, and not one later: what left the stream is known each time that it takes window
#define SERVER_TEST_RENEW_PART					(1 << 22)

static void test_server_renew_part (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_RENEW_PART, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	test_check (renew.failed > 0, "the response of a client that does not open its window again did not end");
	test_check (
		renew.failed > (1.5 * server_test_renew_timeout ()), "the deadline of the response was not renewed in its socket"
	);
	test_check (
		(renew.failed - renew.last) < (2.3 * server_test_renew_timeout ()),
		"the response was renewed with what had left its stream before"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// all the time of a response ends it, also while its client opens its windows
#define SERVER_TEST_RENEW_MAX					5000

static void test_server_renew_max (void) {

	ServerTest *server = server_test_renew_start (true, SERVER_TEST_RENEW_MAX);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { SERVER_TEST_RENEW_OPEN, SERVER_TEST_RENEW_OPEN, 0, true, 0, 0, 0, 0, 0, 0 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	const double max = (double) test_milliseconds (SERVER_TEST_RENEW_MAX) / SERVER_TEST_MILLISECONDS_PER_SECOND;

	test_check (
		renew.failed >= (2.0 * server_test_renew_timeout ()),
		"the deadline of the response was not renewed before all its time"
	);
	test_check (
		renew.failed < (max + (0.8 * server_test_renew_timeout ())), "the response did not end with all its time"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the largest frame that a client can ask for: a response leaves its stream in one frame, as far as its window goes
#define SERVER_TEST_RENEW_FRAME					16777215

// 256 KiB per second, well over the least rate, and 2.4 MiB per second
#define SERVER_TEST_RENEW_SLOW_PIECE			13107
#define SERVER_TEST_RENEW_FAST_PIECE			125829

// a stream waits with its window closed, and then its client opens it whole and takes the response slowly, well over
// the least rate, in frames as large as they can be: all that is left of the response leaves the stream at once, and
// its thread sends that frame for many send timeouts. Nothing more leaves the stream, and the response goes on
// because of what its client confirms: the stream does not wait with its window closed anymore
static void test_server_renew_opened_slow (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	const u16 ids[] = { HTTP2_SETTING_MAX_FRAME_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_FRAME };

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_HUGE_SIZE, true, 0, 0, 0, 0, SERVER_TEST_RENEW_SLOW_PIECE, 3.5 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	test_check (
		renew.failed <= 0, "the response of a client that takes one large frame, over the least rate, was ended"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);
	test_check (
		renew.last > (3.0 * server_test_renew_timeout ()),
		"the client did not take its response for three send timeouts"
	);
	test_check (
		renew.taken < SERVER_TEST_HUGE_SIZE,
		"the client took all the response: the test did not need its deadline to be renewed three times"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the same client, of a cerver whose send timeout somebody chose: nothing is renewed, and the response ends with
// its send timeout, or with the one of the output of its connection, as it did before
static void test_server_renew_opened_slow_chosen (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_RENEW_TIMEOUT));
	server_test_relieve (server);
	server_test_run (server);
	server_counters_reset ();

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_HUGE_SIZE, true, 0, 0, 0, 0, SERVER_TEST_RENEW_SLOW_PIECE, 3.5 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	server_test_renew_fails (
		&renew, 0.9, 2.8, "the response of a cerver whose send timeout was chosen was renewed"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// 4 KiB per second, half of the least rate
#define SERVER_TEST_RENEW_UNDER_PIECE			205

// the same client, that takes its response under the least rate: it is not one that takes it, and the response ends
// in its second send timeout at the latest, with what its kernel confirmed at the start
static void test_server_renew_opened_under (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_HUGE_SIZE, true, 0, 0, 0, 0, SERVER_TEST_RENEW_UNDER_PIECE, 3.5 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	server_test_renew_fails (
		&renew, 0.9, 2.8, "the response of a client that takes it under the least rate was renewed"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the cerver of that client stops while it takes its response, with the output of its connection full. Returns the
// seconds that its stop took
static double server_test_renew_stop_takes (const bool renewed, const bool endless) {

	ServerTest *server = server_test_renew_start (renewed, 0);

	// a drain without a time: only the times of each connection end it
	if (endless) cerver_set_drain_timeout (server->cerver, 0);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	server_test_renew_stops = server;
	server_test_renew_stops_at = 0.5;
	server_test_renew_stopped = 0;
	server_test_renew_stop_alive = false;

	// with a drain without a time the client does not stop reading while the test looks
	ServerTestRenew renew = {
		0, 0, SERVER_TEST_HUGE_SIZE, true, 0, 0, 0, 0, SERVER_TEST_RENEW_SLOW_PIECE, endless ? 20.0 : 8.0
	};
	server_test_renew_take (&client, &response, "/huge", &renew);

	server_test_renew_stops = NULL;

	(void) printf (
		"the stop of its cerver, %s%s, took %.2f send timeouts; its client took %zu bytes, the last ones after %.2f\n",
		renewed ? "with the renewal" : "without the renewal", endless ? " and a drain without a time" : "",
		server_test_renew_stopped / server_test_renew_timeout (),
		renew.taken, renew.last / server_test_renew_timeout ()
	);

	test_check (
		(server_test_renew_stopped > 0) && server_test_renew_stop_alive,
		"the cerver did not stop while its client took its response"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_check_fds (server);

	return server_test_renew_stopped;

}

// the most of the stop of a cerver with event loops: two send timeouts and two of the steps in which a connection
// that ends waits for its client, 4096 milliseconds each one, that are not scaled with the times of the tests. Its
// time changes from a run to another one, also without the renewal, so the two of them are not compared
#define SERVER_TEST_RENEW_STOP_TIMEOUTS			2
#define SERVER_TEST_RENEW_STOP_STEPS			8192

static void server_test_renew_stop_check (const double without, const double with, const char *waited) {

	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		const double most = (SERVER_TEST_RENEW_STOP_TIMEOUTS * server_test_renew_timeout ())
			+ ((double) SERVER_TEST_RENEW_STOP_STEPS / SERVER_TEST_MILLISECONDS_PER_SECOND);
		test_check (without < most, "the stop of a cerver with event loops took too long without the renewal");
		test_check (with < most, waited);
	}

	else {
		test_check (with < (without + (0.5 * server_test_renew_timeout ())), waited);
	}

}

// nothing is renewed for a cerver that stops: its stop takes what it takes without the renewal, when a response ends
// with the send timeout that runs, and not what a client that takes its response slowly would
static void test_server_renew_stop (void) {

	const double without = server_test_renew_stop_takes (false, false);
	const double with = server_test_renew_stop_takes (true, false);

	server_test_renew_stop_check (
		without, with, "the stop of a cerver waited for a client that takes its response slowly"
	);

}

// the same with a drain without a time, and a client that does not stop reading: the stop does not wait for all the
// time that a response can be renewed for
static void test_server_renew_stop_endless (void) {

	const double without = server_test_renew_stop_takes (false, true);
	const double with = server_test_renew_stop_takes (true, true);

	server_test_renew_stop_check (
		without, with,
		"the stop of a cerver without a time for its drain waited for a client that takes its response slowly"
	);

}

// what a client opens once before it never opens its windows again: more than the buffers of the machine keep
#define SERVER_TEST_RENEW_LATE					(9 << 20)
#define SERVER_TEST_RENEW_LATE_BUFFER			65536

// a client with a small buffer to receive opens 9 MiB of its windows once and takes them at 2.4 MiB per second: its
// thread still sends them when the first send timeout passes, and the deadline is renewed there by what the client
// confirmed. A while later the window of the stream is closed and nobody opens it: the response ends, before four
// send timeouts. When the last of what the window allowed left the stream after that renewal, it is given one send
// timeout more and ends in the third one: that depends on the buffers of the machine, and a run in which it does
// not happen says so and checks only that the response ends
static void test_server_renew_part_late (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	const u16 ids[] = { HTTP2_SETTING_MAX_FRAME_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_FRAME };

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_LATE_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	http2_client_start (&client, ids, values, 1);

	ServerTestRenew renew = { 0, 0, SERVER_TEST_RENEW_LATE, true, 0, 0, 0, 0, SERVER_TEST_RENEW_FAST_PIECE, 0 };
	server_test_renew_take (&client, &response, "/huge", &renew);

	const double timeouts = renew.failed / server_test_renew_timeout ();

	test_check (renew.failed > 0, "the response of a client whose window ran out was not ended");
	test_check (timeouts < 4.0, "the response of a client whose window ran out was given its send timeout again");

	// renewed in its socket, and once more by what left its stream after that
	if ((timeouts >= 2.8) && (timeouts < 3.6)) {
		test_check (renew.taken >= SERVER_TEST_RENEW_LATE, "the client did not take what it opened");
	}

	else {
		(void) printf (
			"Skipped the check of a window that closes after a renewal: the response ended after %.2f send "
			"timeouts, the buffers of this machine did not give its condition\n", timeouts
		);
	}

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

#define SERVER_TEST_RENEW_STREAMS				3

// what the client of a test of the renewal does with some streams of one connection, and with a request of another
typedef struct ServerTestRenewStreams {

	// its streams, 1, 3 and 5, and what it opens of the window of each one each time, 0 for nothing
	unsigned int count;
	u32 opens[SERVER_TEST_RENEW_STREAMS];

	// what it opens of the window of its connection each time
	u32 connection_open;

	// another client, that asks for a short response a moment after the streams were asked; NULL for none
	Http2TestClient *other;

	// the seconds until all its streams ended or were reset, until the first handler failed, and until the short
	// response of the other client arrived; 0 if they did not
	double ended;
	double failed;
	double answered;

} ServerTestRenewStreams;

// the send timeouts after which the client of some streams opens its windows less each time, 0 for never, and what
// it opens then
static double server_test_renew_slows_after = 0;
static u32 server_test_renew_slows_open = 0;

// a client asks for the same path in its streams and takes them as it was told, until each one ended or was reset
// and the other client was answered, or the patience of the test ends
static void server_test_renew_take_streams (
	Http2TestClient *client, Http2TestResponse *responses, const char *path, ServerTestRenewStreams *streams
) {

	for (unsigned int index = 0; index < streams->count; index++) {
		const u32 stream_id = 1 + (index * 2);
		http2_client_request (client, stream_id, "GET", path, NULL, 0, true);
		http2_client_response_init (&responses[index], stream_id);
	}

	streams->ended = 0;
	streams->failed = 0;
	streams->answered = 0;

	const double scale = (double) test_time_scale ();

	const double start = test_wait_now ();
	const double every = ((double) SERVER_TEST_RENEW_EVERY * scale) / SERVER_TEST_MILLISECONDS_PER_SECOND;
	const double patience = SERVER_TEST_RENEW_PATIENCE * scale;

	Http2TestResponse answer;
	if (streams->other) {
		// its request arrives after the ones of the streams, that already have their threads
		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_EVERY * SERVER_TEST_MICROSECONDS * test_time_scale ()));

		http2_client_request (streams->other, 1, "GET", "/json", NULL, 0, true);
		http2_client_response_init (&answer, 1);
	}

	double next = start + every;
	bool done = false;
	while (!done && ((test_wait_now () - start) < patience)) {
		if (test_wait_now () >= next) {
			next += every;

			const bool slows = (server_test_renew_slows_after > 0)
				&& ((test_wait_now () - start) >= (server_test_renew_slows_after * server_test_renew_timeout ()));

			if (streams->connection_open) {
				http2_client_send_word (
					client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0,
					slows ? server_test_renew_slows_open : streams->connection_open
				);
			}

			for (unsigned int index = 0; index < streams->count; index++) {
				if (streams->opens[index] && !responses[index].ended && !responses[index].reset) {
					http2_client_send_word (
						client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1 + (index * 2),
						slows ? server_test_renew_slows_open : streams->opens[index]
					);
				}
			}
		}

		(void) http2_client_collect_arrived (client, responses, streams->count);

		if (streams->other && (streams->answered <= 0)) {
			if (http2_client_collect_arrived (streams->other, &answer, 1)) {
				streams->answered = test_wait_now () - start;
			}
		}

		if ((streams->failed <= 0) && __atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)) {
			streams->failed = test_wait_now () - start;
		}

		unsigned int finished = 0;
		for (unsigned int index = 0; index < streams->count; index++) {
			if (responses[index].ended || responses[index].reset) finished += 1;
		}

		if (((finished == streams->count) || client->closed) && (!streams->other || (streams->answered > 0))) {
			streams->ended = test_wait_now () - start;
			done = true;
		}

		if (!done) {
			(void) usleep ((useconds_t) (SERVER_TEST_RENEW_TURN * SERVER_TEST_MICROSECONDS * test_time_scale ()));
		}
	}

	if (streams->other) {
		if (streams->answered > 0) test_check_unsigned_eq (answer.status, 200, NULL);
		http2_client_response_end (&answer);
	}

}

// what the client of a response that its handler already gave opens each time, 32 KiB per second
#define SERVER_TEST_RENEW_TAIL_OPEN				8192

// a response that fits in what its stream keeps: its handler returns at once, and its client, that started with its
// windows closed, opens them over the least rate and takes the response in two send timeouts. The end of the
// response is not lost because its handler is not there to wait for it
static void test_server_renew_tail (void) {

	server_test_renew_rate_scaled = true;
	ServerTest *server = server_test_renew_start (true, 0);
	server_test_renew_rate_scaled = false;

	Http2TestClient client;
	Http2TestResponse response;
	server_events_open_closed (&client, server->port);

	ServerTestRenewStreams streams = {
		1, { SERVER_TEST_RENEW_TAIL_OPEN, 0, 0 }, SERVER_TEST_RENEW_TAIL_OPEN, NULL, 0, 0, 0
	};
	server_test_renew_take_streams (&client, &response, "/tail", &streams);

	test_check (
		response.ended && !response.reset,
		"the end of a response that its handler already gave, of a client that takes it, was lost"
	);
	test_check_unsigned_eq ((unsigned int) response.body_size, SERVER_TEST_TAIL_SIZE, NULL);
	test_check (
		streams.ended > (1.5 * server_test_renew_timeout ()),
		"the response did not take more than a send timeout: the test did not need a deadline to be renewed"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the same response, of a cerver with its defaults: what its handler left is not given the send timeout again
static void test_server_renew_default_tail (void) {

	server_test_renew_rate_scaled = true;
	server_test_renew_relieved = false;
	ServerTest *server = server_test_renew_start (true, 0);
	server_test_renew_relieved = true;
	server_test_renew_rate_scaled = false;

	Http2TestClient client;
	Http2TestResponse response;
	server_events_open_closed (&client, server->port);

	ServerTestRenewStreams streams = {
		1, { SERVER_TEST_RENEW_TAIL_OPEN, 0, 0 }, SERVER_TEST_RENEW_TAIL_OPEN, NULL, 0, 0, 0
	};
	server_test_renew_take_streams (&client, &response, "/tail", &streams);

	test_check (
		response.reset && (response.body_size < SERVER_TEST_TAIL_SIZE),
		"what was left of a response did not end without the relief of the pools"
	);
	test_check (
		streams.ended >= (0.9 * server_test_renew_timeout ()), "what was left of a response ended before its send timeout"
	);
	test_check (
		streams.ended < (1.6 * server_test_renew_timeout ()),
		"what was left of a response was given the send timeout again without the relief of the pools"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the most time of all the sends of the next test, two send timeouts and a half; what its client opens each time
// at first, 200 KiB per second; and after how many send timeouts it opens less
#define SERVER_TEST_RENEW_TAIL_MAX				5000
#define SERVER_TEST_RENEW_TAIL_FAST				51200
#define SERVER_TEST_RENEW_TAIL_AFTER			1.9

// the most time of all the sends of a response counts from its first one, also for what its handler left in the
// queue of its stream: a client takes a megabyte fast enough for its handler to return in the second send timeout,
// and then takes what is left slowly, over the least rate. The most time passes in the third send timeout: what is
// left is not given another one, and the response ends there, not two send timeouts later
static void test_server_renew_tail_max (void) {

	server_test_renew_rate_scaled = true;
	ServerTest *server = server_test_renew_start (true, SERVER_TEST_RENEW_TAIL_MAX);
	server_test_renew_rate_scaled = false;

	Http2TestClient client;
	Http2TestResponse response;
	server_events_open_closed (&client, server->port);

	server_test_renew_slows_after = SERVER_TEST_RENEW_TAIL_AFTER;
	server_test_renew_slows_open = SERVER_TEST_RENEW_TAIL_OPEN;

	ServerTestRenewStreams streams = {
		1, { SERVER_TEST_RENEW_TAIL_FAST, 0, 0 }, SERVER_TEST_RENEW_TAIL_FAST, NULL, 0, 0, 0
	};
	server_test_renew_take_streams (&client, &response, "/whole", &streams);

	server_test_renew_slows_after = 0;

	(void) printf (
		"its response ended after %.2f send timeouts, with %zu bytes; reset %d; handlers ended %u, failed %u\n",
		streams.ended / server_test_renew_timeout (), response.body_size, (int) response.reset,
		__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST),
		__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)
	);

	test_check (
		response.reset && (response.body_size < SERVER_TEST_WHOLE_SIZE),
		"a response that passed the most time of all its sends was not ended"
	);
	test_check (
		streams.ended > (2.4 * server_test_renew_timeout ()),
		"the response ended before the most time of all its sends"
	);
	test_check (
		streams.ended < (4.2 * server_test_renew_timeout ()),
		"the most time of what a response left in its queue did not count from its first send"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// the times that this program asked the kernel for the state of a TCP connection
static unsigned int server_test_tcp_asked = 0;

// the kernel does not say the state of a TCP connection to this program
static bool server_test_tcp_unknown = false;

// it does not say it once, the next time that a thread that is not the one of a large response asks for it
static bool server_test_tcp_unknown_once = false;

// where the loop of the test of a write that is taken whole is: the calls to send () with the socket of its cerver
typedef enum ServerTestWhole {

	SERVER_TEST_WHOLE_NONE,

	// its next write, the one of the answer to a PING, waits until the handlers ended, so that the output is only
	// written once with their responses
	SERVER_TEST_WHOLE_HOLD,
	SERVER_TEST_WHOLE_HELD,

	// the first output is taken in part, and then the socket is full
	SERVER_TEST_WHOLE_PARTED,

	// the next time that the kernel is asked for what the client confirmed is in the first deadline of the response
	SERVER_TEST_WHOLE_WAITS,

	// the write that follows is taken whole, and then the socket is full again
	SERVER_TEST_WHOLE_RENEWED,
	SERVER_TEST_WHOLE_TAKEN,

	// the test did not get to its state: a write was not taken as it asks, or the count of the responses already started
	// in one before it
	SERVER_TEST_WHOLE_FAILED

} ServerTestWhole;

static int server_test_send_whole = SERVER_TEST_WHOLE_NONE;

// the port of the cerver of that test: its client has its own writes in this program
static u16 server_test_send_port = 0;

// when the last write of that loop ended, and the seconds after it in which the kernel is asked for the counts that start
// in that write, and not for the ones of a deadline
static double server_test_send_last = 0;
#define SERVER_TEST_WHOLE_COUNTS				0.02

// the microseconds between the write that is taken whole and the next one, 0 without one
static u64 server_test_send_after = 0;

// what the socket took since the handlers ended
static u64 server_test_send_total = 0;

static void server_test_send_whole_set (const ServerTestWhole state) {

	__atomic_store_n (&server_test_send_whole, (int) state, __ATOMIC_SEQ_CST);

}

static ServerTestWhole server_test_send_whole_get (void) {

	return (ServerTestWhole) __atomic_load_n (&server_test_send_whole, __ATOMIC_SEQ_CST);

}

// what a client confirmed is asked for in a deadline, before the write that follows; only the loop asks for it
static void server_test_whole_asked (void) {

	if (server_test_send_whole_get () == SERVER_TEST_WHOLE_WAITS) {
		const bool counts = (test_wait_now () - server_test_send_last) < SERVER_TEST_WHOLE_COUNTS;

		server_test_send_whole_set (counts ? SERVER_TEST_WHOLE_FAILED : SERVER_TEST_WHOLE_RENEWED);
	}

}

// before the kernel answers (test/far.h): false hides what it says
static bool server_test_tcp_before (const int level, const int name) {

	if ((level == IPPROTO_TCP) && (name == TCP_INFO)) {
		(void) __atomic_add_fetch (&server_test_tcp_asked, 1, __ATOMIC_SEQ_CST);

		server_test_whole_asked ();

		if (
			(!server_test_huge_sends && __atomic_exchange_n (&server_test_tcp_unknown_once, false, __ATOMIC_SEQ_CST))
			|| __atomic_load_n (&server_test_tcp_unknown, __ATOMIC_SEQ_CST)
		) {
			return false;
		}
	}

	return true;

}

// the streams that the client of the next test asks for together, and the times that it does
#define SERVER_TEST_RENEW_ASKED_STREAMS			8
#define SERVER_TEST_RENEW_ASKED_TURNS			100

// with threads, the part of these responses that can wait for their socket long enough to ask: one of each 10
#define SERVER_TEST_RENEW_ASKED_PART			10

// where a thread can not wait for a mutex until a time, a response that has to wait for its socket asks at once
#ifdef __GLIBC_PREREQ
	#if __GLIBC_PREREQ (2, 30)
		#define SERVER_TEST_CLOCK_LOCK
	#endif
#endif

// the responses that leave whole at once do not cost a call to the kernel each one to know what their client
// confirmed; and one that has to wait for its client does ask for it, so the count of the test is not of nothing
static void test_server_renew_asked (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	const unsigned int before = __atomic_load_n (&server_test_tcp_asked, __ATOMIC_SEQ_CST);

	u32 stream_id = 1;
	unsigned int whole = 0;
	for (unsigned int turn = 0; turn < SERVER_TEST_RENEW_ASKED_TURNS; turn++) {
		Http2TestResponse responses[SERVER_TEST_RENEW_ASKED_STREAMS];

		for (unsigned int index = 0; index < SERVER_TEST_RENEW_ASKED_STREAMS; index++) {
			http2_client_request (&client, stream_id, "GET", "/json", NULL, 0, true);
			http2_client_response_init (&responses[index], stream_id);
			stream_id += 2;
		}

		(void) http2_client_collect (&client, responses, SERVER_TEST_RENEW_ASKED_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT);

		for (unsigned int index = 0; index < SERVER_TEST_RENEW_ASKED_STREAMS; index++) {
			if (responses[index].ended && (responses[index].status == 200)) whole += 1;
			http2_client_response_end (&responses[index]);
		}
	}

	const unsigned int asked = __atomic_load_n (&server_test_tcp_asked, __ATOMIC_SEQ_CST) - before;

	(void) printf ("%u whole responses asked the kernel %u times for what their client confirmed\n", whole, asked);

	test_check_unsigned_eq (whole, SERVER_TEST_RENEW_ASKED_STREAMS * SERVER_TEST_RENEW_ASKED_TURNS, NULL);

	// with a thread for each connection, one that waits for the socket more than a moment starts its count there
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		test_check_unsigned_eq (asked, 0, "responses that left whole asked the kernel for what their client confirmed");
	}

	else {
		#ifdef SERVER_TEST_CLOCK_LOCK
		const unsigned int most = whole / SERVER_TEST_RENEW_ASKED_PART;
		#else
		const unsigned int most = whole;
		#endif

		test_check (
			asked <= most,
			"responses that waited a moment for the socket asked the kernel for what their client confirmed"
		);
	}

	http2_client_close (&client);

	Http2TestResponse response;
	server_events_open_closed (&client, server->port);

	ServerTestRenewStreams streams = {
		1, { SERVER_TEST_RENEW_TAIL_FAST, 0, 0 }, SERVER_TEST_RENEW_TAIL_FAST, NULL, 0, 0, 0
	};
	server_test_renew_take_streams (&client, &response, "/tail", &streams);

	test_check (response.ended && !response.reset, "the response that waited for its client was lost");
	test_check (
		(__atomic_load_n (&server_test_tcp_asked, __ATOMIC_SEQ_CST) - before) > asked,
		"a response that waited for its client did not ask for what it confirmed"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

// what the client of the next test takes each 50 milliseconds, 64 KiB per second: over the least rate, and less than an
// output of the connection in a send timeout, so what waits in it is not given more time by its turn. Its kernel
// confirms in steps of about its buffer to receive: with a larger one a step can take longer than a send timeout
#define SERVER_TEST_RENEW_COUNTED_PIECE			3277
#define SERVER_TEST_RENEW_COUNTED_BUFFER		32768
#define SERVER_TEST_RENEW_COUNTED_WINDOW		(1 << 30)

// the end of the cerver in its only connection has more to send than its buffer can have now: it takes nothing else until
// its client reads almost all of it, whatever the buffers of the machine are
static void server_test_renew_counted_fill (const u16 port) {

	const int size = SERVER_TEST_PAUSE_BUFFER;

	unsigned int n_accepted = 0;
	for (int fd = 0; fd < SERVER_TEST_MAX_FD; fd++) {
		if (server_test_is_accepted (fd, port)) {
			test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int)), 0, NULL);
			n_accepted += 1;
		}
	}

	test_check_unsigned_eq (n_accepted, 1, NULL);

}

// a client with all its windows open takes a large response slowly, and a short one, whose handler ended, waits behind
// it for the socket; when it is not counted, the kernel does not say what the client confirmed to the write that left it
// there, and only to it: the output of the connection and the large one keep their counts. Returns the send timeouts
// after which its cerver gave up the short one, 0 when it did not in two and a half
static double server_test_renew_counted_ends (const bool counted) {

	server_test_renew_rate_scaled = true;
	ServerTest *server = server_test_renew_start (true, 0);
	server_test_renew_rate_scaled = false;

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_COUNTED_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	http2_client_start (&client, NULL, NULL, 0);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_COUNTED_WINDOW);
	http2_client_request (&client, 1, "GET", "/huge", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_RENEW_COUNTED_WINDOW);

	// the socket is full when the short one is asked for
	(void) usleep ((useconds_t) (SERVER_TEST_RENEW_EVERY * SERVER_TEST_MICROSECONDS * test_time_scale ()));

	// the last write can be one that filled it without a byte left: the answer of a PING is one that it does not take, so
	// the output of the connection has its count before the short response has to have its own
	http2_client_send_frame (&client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);
	(void) usleep ((useconds_t) (SERVER_TEST_RENEW_EVERY * SERVER_TEST_MICROSECONDS * test_time_scale ()));

	server_test_renew_counted_fill (server->port);

	__atomic_store_n (&server_test_tcp_unknown_once, !counted, __ATOMIC_SEQ_CST);

	http2_client_request (&client, 3, "GET", "/tail", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_RENEW_COUNTED_WINDOW);

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);

	static char piece[SERVER_TEST_RENEW_COUNTED_PIECE];

	const double start = test_wait_now ();
	double passed = 0;
	double ended = 0;
	bool closed = false;
	while (!closed && (ended <= 0) && (passed < 2.5)) {
		const ssize_t bytes = recv (client.fd, piece, SERVER_TEST_RENEW_COUNTED_PIECE, MSG_DONTWAIT);
		closed = !bytes || ((bytes < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK));

		passed = (test_wait_now () - start) / server_test_renew_timeout ();

		if (server_test_stats (server).n_stream_errors) ended = passed;

		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_SLOW_TURN * SERVER_TEST_MICROSECONDS * test_time_scale ()));
	}

	(void) printf (
		"a short response behind a large one: given up after %.2f send timeouts, stream errors %u, failed %u\n",
		ended, (unsigned int) server_test_stats (server).n_stream_errors,
		__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)
	);

	test_check (!closed, "the connection of a client that takes it ended");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, "the large response ended");
	test_check_unsigned_eq ((unsigned int) server_test_stats (server).n_stream_errors, counted ? 0 : 1, NULL);
	test_check (
		!__atomic_exchange_n (&server_test_tcp_unknown_once, false, __ATOMIC_SEQ_CST),
		"nobody asked for what the client confirmed when the short response was left"
	);

	http2_client_close (&client);

	server_test_stop (server);

	return ended;

}

// what is left of a response whose handler ended counts what its client confirms after the write that left it there
static void test_server_renew_counted (void) {

	// with a thread for each connection a handler does not end before its response left
	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) {
		(void) printf ("Skipped: only an event loop keeps what is left of a response\n");
		return;
	}

	test_check (
		server_test_renew_counted_ends (true) <= 0,
		"a response that waited in its queue, of a client that takes its connection, was given up"
	);

}

// without what the client confirmed, a response with its windows open ends in its send timeout, and one that waits for
// its windows is still given more time by what leaves its stream
static void test_server_renew_uncounted (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) {
		(void) printf ("Skipped: only an event loop keeps what is left of a response\n");
		return;
	}

	const double ended = server_test_renew_counted_ends (false);
	test_check (ended > 0, "a response was given more time without knowing what its client confirmed");
	test_check ((ended >= 0.9) && (ended < 1.6), "a response did not end in its send timeout");

	__atomic_store_n (&server_test_tcp_unknown, true, __ATOMIC_SEQ_CST);

	test_server_renew_tail ();

	__atomic_store_n (&server_test_tcp_unknown, false, __ATOMIC_SEQ_CST);

}

// where the kernel keeps what the other end of a connection confirmed, in its TCP_INFO
#define SERVER_TEST_TCP_ACKED					120

// the bytes that the only connection of a cerver gave to its socket so far: what its client confirmed and what the
// kernel still has; 0 when it does not say it
static u64 server_test_socket_written (const u16 port) {

	u64 written = 0;
	for (int fd = 0; fd < SERVER_TEST_MAX_FD; fd++) {
		if (server_test_is_accepted (fd, port)) {
			char info[SERVER_TEST_TCP_ACKED + sizeof (u64)] = { 0 };
			socklen_t length = sizeof (info);
			int waiting = 0;

			// a confirmation between the two is counted twice, or in none: they are asked until nothing changed
			u64 before = 0;
			u64 acked = 1;
			while (before != acked) {
				(void) syscall (SYS_getsockopt, fd, IPPROTO_TCP, TCP_INFO, info, &length);
				(void) memcpy (&before, info + SERVER_TEST_TCP_ACKED, sizeof (u64));
				(void) ioctl (fd, TIOCOUTQ, &waiting);
				(void) syscall (SYS_getsockopt, fd, IPPROTO_TCP, TCP_INFO, info, &length);
				(void) memcpy (&acked, info + SERVER_TEST_TCP_ACKED, sizeof (u64));
			}

			written = acked ? (acked + (u64) waiting) : 0;
		}
	}

	return written;

}

// the responses of the next test: the first output of their connection has the first two, and the last one waits for it
#define SERVER_TEST_RENEW_WHOLE_STREAMS			3

// a connection runs at a time the requests that fit in half of the pool: all of these ones
#define SERVER_TEST_RENEW_WHOLE_POOL			8

// what the socket has when it takes a part of that output, and when it takes all of what is left of it. The kernel
// doubles them, and the last one is more than what a machine gives without its limits changed: it is its largest one
#define SERVER_TEST_RENEW_WHOLE_PART			(90 * 1024)
#define SERVER_TEST_RENEW_WHOLE_BUFFER			(1 << 20)

// what the socket of its client keeps, and what that client takes each 50 milliseconds, 48 KiB per second: in a send
// timeout, more than what its socket had when it started and the least of the cerver
#define SERVER_TEST_RENEW_WHOLE_RECEIVE			8192
#define SERVER_TEST_RENEW_WHOLE_PIECE			2458

// the milliseconds that the last handler has to leave its response, once it rendered it: few, so that the deadlines of
// the responses and the one of the output pass together
#define SERVER_TEST_RENEW_WHOLE_LEAVES			10

// the send timeouts in which another write is the one that comes at once: less than what the responses wait for it
#define SERVER_TEST_WHOLE_SOON					0.015

// the times that the test can miss its state: the loop can wake up between those deadlines
#define SERVER_TEST_RENEW_WHOLE_TRIES			6

typedef ssize_t (*ServerTestSend) (int fd, const void *data, size_t size, int flags);

static ServerTestSend server_test_send_next (void) {

	static ServerTestSend next = NULL;

	ServerTestSend found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "send");

		(void) memcpy (&found, &symbol, sizeof (ServerTestSend));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found;

}

// one write with a buffer, and then the socket has more than what it can have: it takes nothing else until its client
// reads almost all of it
static ssize_t server_test_send_with (
	ServerTestSend next, int fd, const void *data, size_t size, int flags, const int buffer
) {

	const int full = SERVER_TEST_PAUSE_BUFFER;

	(void) setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (int));
	const ssize_t sent = next (fd, data, size, flags);
	const int error = errno;
	(void) setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &full, sizeof (int));
	errno = error;

	return sent;

}

TEST_FAR_LINKAGE ssize_t send (int fd, const void *data, size_t size, int flags) {

	ServerTestSend next = server_test_send_next ();

	ServerTestWhole state = server_test_send_whole_get ();
	if ((state != SERVER_TEST_WHOLE_NONE) && !server_test_is_accepted (fd, server_test_send_port)) {
		state = SERVER_TEST_WHOLE_NONE;
	}

	ssize_t sent = -1;
	if (!next) errno = ENOSYS;

	else if (state == SERVER_TEST_WHOLE_HOLD) {
		server_test_send_whole_set (SERVER_TEST_WHOLE_HELD);
		__atomic_store_n (&server_test_tail_waits, 0, __ATOMIC_SEQ_CST);

		(void) test_wait_counter (&server_large_ended, SERVER_TEST_RENEW_WHOLE_STREAMS, TEST_WAIT_SECONDS);
		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_WHOLE_LEAVES * SERVER_TEST_MICROSECONDS * test_time_scale ()));

		sent = next (fd, data, size, flags);
	}

	else if (state == SERVER_TEST_WHOLE_HELD) {
		sent = server_test_send_with (next, fd, data, size, flags, SERVER_TEST_RENEW_WHOLE_PART);
		server_test_send_whole_set (
			((sent > 0) && (sent < (ssize_t) size)) ? SERVER_TEST_WHOLE_PARTED : SERVER_TEST_WHOLE_FAILED
		);
	}

	else if (state == SERVER_TEST_WHOLE_RENEWED) {
		sent = server_test_send_with (next, fd, data, size, flags, SERVER_TEST_RENEW_WHOLE_BUFFER);

		// with nothing more to send there is no response that waits
		const u64 total = __atomic_load_n (&server_test_send_total, __ATOMIC_SEQ_CST) + size;
		const bool more = total < (SERVER_TEST_RENEW_WHOLE_STREAMS * SERVER_TEST_TAIL_SIZE);
		server_test_send_whole_set (((sent == (ssize_t) size) && more) ? SERVER_TEST_WHOLE_TAKEN : SERVER_TEST_WHOLE_FAILED);
	}

	else sent = next (fd, data, size, flags);

	if (state != SERVER_TEST_WHOLE_NONE) {
		const int error = errno;
		const double now = test_wait_now ();

		if ((state == SERVER_TEST_WHOLE_TAKEN) && !__atomic_load_n (&server_test_send_after, __ATOMIC_SEQ_CST)) {
			const u64 after = (u64) ((now - server_test_send_last) * SERVER_TEST_MILLISECONDS_PER_SECOND * SERVER_TEST_MICROSECONDS) + 1;
			__atomic_store_n (&server_test_send_after, after, __ATOMIC_SEQ_CST);
		}

		if (sent > 0) (void) __atomic_add_fetch (&server_test_send_total, (u64) sent, __ATOMIC_SEQ_CST);
		server_test_send_last = now;
		errno = error;
	}

	return sent;

}

// the loop reads all the requests together, and it only writes once their handlers ended: the socket takes a part of the
// first output, and it is full
static void server_test_renew_whole_held (ServerTest *server, Http2TestClient *client) {

	int cork = 1;
	test_check_int_eq (setsockopt (client->fd, IPPROTO_TCP, TCP_CORK, &cork, sizeof (int)), 0, NULL);
	server_test_send_port = server->port;
	__atomic_store_n (&server_test_send_total, 0, __ATOMIC_SEQ_CST);
	server_test_send_whole_set (SERVER_TEST_WHOLE_HOLD);
	__atomic_store_n (&server_test_tail_waits, 1, __ATOMIC_SEQ_CST);

	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, server_test_ping_payload, HTTP2_FRAME_PING_SIZE);
	for (unsigned int index = 0; index < SERVER_TEST_RENEW_WHOLE_STREAMS; index++) {
		http2_client_request (client, 1 + (2 * index), "GET", "/tail", NULL, 0, true);
	}

	cork = 0;
	test_check_int_eq (setsockopt (client->fd, IPPROTO_TCP, TCP_CORK, &cork, sizeof (int)), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&server_large_ended, SERVER_TEST_RENEW_WHOLE_STREAMS, TEST_WAIT_SECONDS),
		SERVER_TEST_RENEW_WHOLE_STREAMS, NULL
	);

}

// the socket of a client that does not read is full with the first response, that left whole its cerver, so it confirms
// nothing of the other ones: they wait behind a full socket
static void server_test_renew_whole_unread (ServerTest *server, Http2TestClient *client) {

	const int buffer = SERVER_TEST_RENEW_WHOLE_BUFFER;
	for (int fd = 0; fd < SERVER_TEST_MAX_FD; fd++) {
		if (server_test_is_accepted (fd, server->port)) {
			test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof (int)), 0, NULL);
		}
	}

	for (unsigned int index = 0; index < SERVER_TEST_RENEW_WHOLE_STREAMS; index++) {
		http2_client_request (client, 1 + (2 * index), "GET", "/tail", NULL, 0, true);

		if (!index) {
			test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);
			(void) usleep ((useconds_t) (SERVER_TEST_RENEW_EVERY * SERVER_TEST_MICROSECONDS * test_time_scale ()));

			server_test_renew_counted_fill (server->port);
		}
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_ended, SERVER_TEST_RENEW_WHOLE_STREAMS, TEST_WAIT_SECONDS),
		SERVER_TEST_RENEW_WHOLE_STREAMS, NULL
	);

}

// what is left of a response whose handler ended waits behind an output that the socket took in part. Its deadline
// passes and it is given more time, and in the write that follows the socket takes all that was left of that output,
// with more to send, and it is full again: the next write only comes once their client read almost all of it, later
// than another send timeout. A client that reads is given more time then too, and one that does not read ends in its
// first send timeout
// returns false when the test did not get to that state, and nothing was checked
static bool server_test_renew_whole_write (const bool reads) {

	server_test_renew_pool = SERVER_TEST_RENEW_WHOLE_POOL;
	server_test_renew_rate_scaled = true;
	ServerTest *server = server_test_renew_start (true, 0);
	server_test_renew_rate_scaled = false;
	server_test_renew_pool = 0;

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_WHOLE_RECEIVE;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_COUNTED_WINDOW };
	http2_client_start (&client, ids, values, 1);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_COUNTED_WINDOW);
	(void) usleep ((useconds_t) (SERVER_TEST_RENEW_EVERY * SERVER_TEST_MICROSECONDS * test_time_scale ()));

	if (reads) server_test_renew_whole_held (server, &client);
	else server_test_renew_whole_unread (server, &client);

	static char piece[SERVER_TEST_RENEW_WHOLE_PIECE];

	const double start = test_wait_now ();
	double passed = 0;
	double ended = 0;
	bool closed = false;
	while (!closed && (passed < 2.6) && (reads || (ended <= 0))) {
		const ServerTestWhole state = server_test_send_whole_get ();

		// the counts that start in the first write are before this moment, and the first deadline is after it
		if (reads && (state == SERVER_TEST_WHOLE_PARTED) && (passed >= 0.6)) {
			server_test_send_whole_set (SERVER_TEST_WHOLE_WAITS);
		}

		if (reads) {
			const ssize_t bytes = recv (client.fd, piece, SERVER_TEST_RENEW_WHOLE_PIECE, MSG_DONTWAIT);
			closed = !bytes || ((bytes < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK));
		}

		passed = (test_wait_now () - start) / server_test_renew_timeout ();

		// the response ends, or all its connection does
		const bool gone = !server_test_socket_written (server->port) || server_test_stats (server).n_stream_errors;
		if ((ended <= 0) && gone) ended = passed;

		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_SLOW_TURN * SERVER_TEST_MICROSECONDS * test_time_scale ()));
	}

	const ServerTestWhole state = server_test_send_whole_get ();
	server_test_send_whole_set (SERVER_TEST_WHOLE_NONE);

	const double after = (double) __atomic_exchange_n (&server_test_send_after, 0, __ATOMIC_SEQ_CST)
		/ SERVER_TEST_MICROSECONDS / SERVER_TEST_MILLISECONDS_PER_SECOND / server_test_renew_timeout ();

	(void) printf (
		"a response behind a full socket, of a client that %s: given up after %.2f send timeouts, stream errors %u, "
		"state %d, the socket took %lu bytes, the next write came %.3f after the one that was taken whole\n",
		reads ? "reads" : "does not read", ended, (unsigned int) server_test_stats (server).n_stream_errors, (int) state,
		(unsigned long) __atomic_load_n (&server_test_send_total, __ATOMIC_SEQ_CST), after
	);

	// a write that comes at once also starts the count, so nothing was tried
	const bool reached = !reads || ((state == SERVER_TEST_WHOLE_TAKEN) && ((after <= 0) || (after >= SERVER_TEST_WHOLE_SOON)));

	if (reads) test_check (!reached || (!closed && (ended <= 0)), "a client that takes its connection was given up");

	else {
		test_check ((ended >= 0.9) && (ended < 1.6), "a client that does not read was given more time");
	}

	http2_client_close (&client);

	server_test_stop (server);

	return reached;

}

// what is left of a response is counted from each time that it is given more time, also when the write that follows is
// taken whole
static void test_server_renew_whole_write (void) {

	// with a thread for each connection a handler does not end before its response left
	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) {
		(void) printf ("Skipped: only an event loop keeps what is left of a response\n");
		return;
	}

	bool reached = false;
	for (unsigned int index = 0; !reached && (index < SERVER_TEST_RENEW_WHOLE_TRIES); index++) {
		reached = server_test_renew_whole_write (true);
	}

	test_check (reached, "the test never got to its state");

	(void) server_test_renew_whole_write (false);

}

// what a client opens of its connection each time when its streams wait for it, 256 KiB per second
#define SERVER_TEST_RENEW_SHARED				65536

// a file of 24 MiB leaves the socket between two of its pieces, of 64 KiB: its send timeout, and how long another thread
// has the socket each time, less than what a response waits before it asks the kernel
#define SERVER_TEST_RENEW_SHORT_FILE			((size_t) 3 << 23)
#define SERVER_TEST_RENEW_SHORT_TIMEOUT			500
#define SERVER_TEST_RENEW_SHORT_HOLD			2000
#define SERVER_TEST_RENEW_SHORT_SECOND			1000000

// the least times that the other thread has the socket while the response is sent, and the times that all of it is tried
#define SERVER_TEST_RENEW_SHORT_LEAST			100
#define SERVER_TEST_RENEW_SHORT_TURNS			5

// the seconds that the other thread can have the socket, at the most, for a wait that is never one that asks
#define SERVER_TEST_RENEW_SHORT_LONGEST			0.003

// what its client opens of its windows: all the response fits
#define SERVER_TEST_RENEW_SHORT_WINDOW			(1 << 30)

// the send timeouts after which the socket of the response has almost no buffer: its deadline passed, and the next piece
// finds it full. A while later it has a buffer again, so that the rest does not take longer than its client waits
#define SERVER_TEST_RENEW_SHORT_FULL			1.1
#define SERVER_TEST_RENEW_SHORT_AGAIN			2.1

static pthread_mutex_t *server_test_renew_short_mutex = NULL;
static int server_test_renew_short_fd = -1;
static bool server_test_renew_short_ended = false;

// the seconds that its response took, the times that it had to wait, and when it asked the kernel
static double server_test_renew_short_took = 0;
static unsigned int server_test_renew_short_holds = 0;
static double server_test_renew_short_asked = 0;

// the longest time that the other thread had the socket before that
static double server_test_renew_short_longest = 0;

static void *server_test_renew_short_hold (void *none) {

	const double start = test_wait_now ();
	const double full = SERVER_TEST_RENEW_SHORT_FULL * SERVER_TEST_RENEW_SHORT_TIMEOUT / SERVER_TEST_MILLISECONDS_PER_SECOND;
	const unsigned int before = __atomic_load_n (&server_test_tcp_asked, __ATOMIC_SEQ_CST);

	const double again = SERVER_TEST_RENEW_SHORT_AGAIN * SERVER_TEST_RENEW_SHORT_TIMEOUT / SERVER_TEST_MILLISECONDS_PER_SECOND;

	bool filled = false;
	bool emptied = false;
	while (!__atomic_load_n (&server_test_renew_short_ended, __ATOMIC_SEQ_CST)) {
		if (__atomic_load_n (&server_given, __ATOMIC_SEQ_CST)) {
			const double took = test_wait_now ();

			(void) pthread_mutex_lock (server_test_renew_short_mutex);
			__atomic_store_n (&server_given, false, __ATOMIC_SEQ_CST);

			if (!filled && ((test_wait_now () - start) > full)) {
				const int size = SERVER_TEST_PAUSE_BUFFER;
				test_check_int_eq (
					setsockopt (server_test_renew_short_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int)), 0, NULL
				);
				filled = true;
			}

			// a sleep this short takes more than twice its time in some kernels, so the clock is read instead
			const double held = test_wait_now () + ((double) SERVER_TEST_RENEW_SHORT_HOLD / SERVER_TEST_RENEW_SHORT_SECOND);
			while (test_wait_now () < held) (void) sched_yield ();

			(void) pthread_mutex_unlock (server_test_renew_short_mutex);

			const double had = test_wait_now () - took;
			if ((server_test_renew_short_asked <= 0) && (had > server_test_renew_short_longest)) {
				server_test_renew_short_longest = had;
			}

			server_test_renew_short_holds += 1;
		}

		if (filled && !emptied && ((test_wait_now () - start) > again)) {
			const int size = SERVER_TEST_RENEW_WHOLE_BUFFER;
			test_check_int_eq (
				setsockopt (server_test_renew_short_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int)), 0, NULL
			);
			emptied = true;
		}

		if (
			(server_test_renew_short_asked <= 0)
			&& (__atomic_load_n (&server_test_tcp_asked, __ATOMIC_SEQ_CST) != before)
		) {
			server_test_renew_short_asked = test_wait_now () - start;
		}

		(void) sched_yield ();
	}

	return none;

}

// GET /short-waits: another thread takes the socket each time that the one of its file leaves it
static void server_test_renew_short_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	server_test_renew_short_mutex = http_receive->cr->socket->write_mutex;
	server_test_renew_short_fd = http_receive_get_sock_fd (http_receive);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, server_test_renew_short_hold, NULL), 0, NULL);

	server_given_mutex = server_test_renew_short_mutex;

	const double start = test_wait_now ();
	if (http_response_send_file (http_receive, HTTP_STATUS_OK, server_test_file)) {
		test_counter_add (&server_large_failed);
	}

	server_test_renew_short_took = test_wait_now () - start;

	server_given_mutex = NULL;

	__atomic_store_n (&server_test_renew_short_ended, true, __ATOMIC_SEQ_CST);
	(void) pthread_join (thread, NULL);

	test_counter_add (&server_large_ended);

}

// a client that reads takes a large file whose thread waits for the socket again and again, each time less than what it
// waits before it asks the kernel: with half of its send timeout gone it asks at once, so when that time passes and the
// socket is full, it is known that its client takes it, and it arrives whole. Returns whether it was so: in a busy
// machine one of those waits can last longer, and then it has to ask before
static bool server_test_renew_short_check (void) {

	ServerTest *server = server_test_create (NULL, NULL);
	server->http_cerver->send_timeout = SERVER_TEST_RENEW_SHORT_TIMEOUT;
	server->http_cerver->send_timeout_set = false;
	server->cerver->send_timeout_set = false;
	server_test_relieve (server);
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "short-waits", server_test_renew_short_handler)
	);

	__atomic_store_n (&server_given, false, __ATOMIC_SEQ_CST);
	server_test_renew_short_ended = false;
	server_test_renew_short_took = 0;
	server_test_renew_short_holds = 0;
	server_test_renew_short_asked = 0;
	server_test_renew_short_longest = 0;

	server_test_run (server);
	server_counters_reset ();

	// the stream never waits for a window: that wait would start the counts of its response
	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_SHORT_WINDOW };

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_SHORT_WINDOW);
	http2_client_request (&client, 1, "GET", "/short-waits", NULL, 0, true);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	const double asks = test_wait_now ();
	(void) http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT * test_time_scale ());
	const double reads = test_wait_now () - asks;

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);

	const double timeout = (double) SERVER_TEST_RENEW_SHORT_TIMEOUT / SERVER_TEST_MILLISECONDS_PER_SECOND;
	(void) printf (
		"its client read for %.2f send timeouts and took %zu bytes\n", reads / timeout, response.body_size
	);
	(void) printf (
		"a response that waited %u times for its socket took %.2f send timeouts, and asked the kernel at %.2f; the "
		"longest wait before that was of %.1f ms\n",
		server_test_renew_short_holds, server_test_renew_short_took / timeout, server_test_renew_short_asked / timeout,
		server_test_renew_short_longest * SERVER_TEST_MILLISECONDS_PER_SECOND
	);

	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, "a client that reads was given up");
	test_check (response.ended && !response.reset, "the response of a client that reads did not arrive whole");
	test_check_unsigned_eq (response.body_size, SERVER_TEST_RENEW_SHORT_FILE, NULL);
	test_check (server_test_renew_short_took > timeout, "the response did not take more than its send timeout");

	http2_client_response_end (&response);
	http2_client_close (&client);
	server_test_stop (server);

	const bool waited = (server_test_renew_short_holds > SERVER_TEST_RENEW_SHORT_LEAST)
		&& (server_test_renew_short_longest < SERVER_TEST_RENEW_SHORT_LONGEST);

	test_check (
		!waited || (server_test_renew_short_asked > (timeout / 2)),
		"a response that waited only for moments asked the kernel before half of its send timeout"
	);

	return waited;

}

static void test_server_renew_short_waits (void) {

	// a loop has its connection for itself: no response of it waits for the socket that another thread has
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) return;

	#ifndef SERVER_TEST_CLOCK_LOCK
	(void) printf ("Skipped: a response that waits for its socket asks at once here\n");
	return;
	#endif

	#ifdef SERVER_HELD_SANITIZED
	(void) printf ("Skipped: the sanitizers have the unlock of a mutex, that gives the socket to the other thread\n");
	return;
	#endif

	server_test_file_create (SERVER_TEST_RENEW_SHORT_FILE);

	bool waited = false;
	for (unsigned int turn = 0; !waited && (turn < SERVER_TEST_RENEW_SHORT_TURNS); turn++) {
		waited = server_test_renew_short_check ();
	}

	(void) unlink (server_test_file);

	// each run checked that the response of a client that reads arrives whole; when the times are scaled the machine is one
	// where the waits can be longer, and it is said
	if (!waited && (test_time_scale () > 1)) {
		(void) printf (
			"Skipped the check of when a response asks: in none of %d runs the other thread had the socket only for "
			"moments\n", SERVER_TEST_RENEW_SHORT_TURNS
		);
	}

	else test_check (waited, "in no run the other thread had the socket only for moments: when a response asks was not checked");

}

// what each one of the two files of the next test has
#define SERVER_TEST_RENEW_FILES_SIZE			((size_t) 1 << 23)

// GET /files
static void server_test_renew_files_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	if (http_response_send_file (http_receive, HTTP_STATUS_OK, server_test_file)) {
		test_counter_add (&server_large_failed);
	}

	test_counter_add (&server_large_ended);

}

// two files of one connection leave the socket to the other one between their pieces, and the two arrive whole
static void test_server_renew_files (void) {

	server_test_file_create (SERVER_TEST_RENEW_FILES_SIZE);

	ServerTest *server = server_test_create (NULL, NULL);
	server->http_cerver->send_timeout = test_milliseconds (SERVER_TEST_RENEW_TIMEOUT);
	server->http_cerver->send_timeout_set = false;
	server->cerver->send_timeout_set = false;
	server_test_relieve (server);
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "files", server_test_renew_files_handler)
	);

	server_test_run (server);
	server_counters_reset ();

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_SHORT_WINDOW };

	Http2TestClient client;
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_SHORT_WINDOW);

	Http2TestResponse responses[2];
	for (unsigned int index = 0; index < 2; index++) {
		http2_client_response_init (&responses[index], 1 + (index * 2));
		http2_client_request (&client, 1 + (index * 2), "GET", "/files", NULL, 0, true);
	}

	(void) http2_client_collect (&client, responses, 2, HTTP2_TEST_CLIENT_TIMEOUT * test_time_scale ());

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 2, TEST_WAIT_SECONDS), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	for (unsigned int index = 0; index < 2; index++) {
		test_check (responses[index].ended && !responses[index].reset, "a file of a client that reads did not arrive");
		test_check_unsigned_eq (responses[index].body_size, SERVER_TEST_RENEW_FILES_SIZE, NULL);
		http2_client_response_end (&responses[index]);
	}

	http2_client_close (&client);
	server_test_stop (server);

	(void) unlink (server_test_file);

}

// the windows of three streams are open from the start and the one of their connection is not: the client opens it
// well over the least rate and reads, and each stream waits behind the other ones for a window that is of the three.
// None of them is ended: what counts is what the client confirmed of its connection
static void test_server_renew_behind (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	const u16 ids[] = { HTTP2_SETTING_INITIAL_WINDOW_SIZE };
	const u32 values[] = { 1 << 24 };

	Http2TestClient client;
	Http2TestResponse responses[SERVER_TEST_RENEW_STREAMS];
	http2_client_open (&client, server->port);
	http2_client_start (&client, ids, values, 1);

	ServerTestRenewStreams streams = {
		SERVER_TEST_RENEW_STREAMS, { 0, 0, 0 }, SERVER_TEST_RENEW_SHARED, NULL, 0, 0, 0
	};
	server_test_renew_take_streams (&client, responses, "/whole", &streams);

	for (unsigned int index = 0; index < SERVER_TEST_RENEW_STREAMS; index++) {
		test_check (
			responses[index].ended && !responses[index].reset,
			"the response of a stream that waited behind other ones, of a client that reads, did not end"
		);
		test_check_unsigned_eq ((unsigned int) responses[index].body_size, SERVER_TEST_WHOLE_SIZE, NULL);
		http2_client_response_end (&responses[index]);
	}

	test_check (
		streams.ended > (2.0 * server_test_renew_timeout ()),
		"the responses did not take more than two send timeouts: the test did not need a deadline to be renewed"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	http2_client_close (&client);

	server_test_stop (server);

}

// two streams of one connection, whose window the client keeps open: it opens the window of one, well over the
// least rate, and never the one of the other. The one that it takes has all its response, in four send timeouts, and
// the other one ends in its second send timeout at the latest: what its connection takes does not speak for it
static void test_server_renew_two (void) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	Http2TestResponse responses[2];
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	ServerTestRenewStreams streams = { 2, { SERVER_TEST_RENEW_OPEN, 0, 0 }, SERVER_TEST_RENEW_SHARED, NULL, 0, 0, 0 };
	server_test_renew_take_streams (&client, responses, "/whole", &streams);

	test_check (
		responses[0].ended && !responses[0].reset,
		"the response of the stream that the client takes ended with the one that it does not take"
	);
	test_check_unsigned_eq ((unsigned int) responses[0].body_size, SERVER_TEST_WHOLE_SIZE, NULL);
	test_check (
		streams.ended > (2.0 * server_test_renew_timeout ()),
		"the response did not take more than two send timeouts: the test did not need its deadline to be renewed"
	);

	test_check (streams.failed > 0, "the response of the stream whose window is closed was not ended");
	test_check (
		streams.failed >= (0.9 * server_test_renew_timeout ()), "the response ended before its send timeout"
	);
	test_check (
		streams.failed < (2.8 * server_test_renew_timeout ()),
		"the response of the stream whose window is closed was renewed by what its connection takes"
	);
	test_check (
		responses[1].reset && (responses[1].body_size < SERVER_TEST_WHOLE_SIZE),
		"the response of the stream whose window is closed ended whole"
	);
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 1, NULL);

	http2_client_response_end (&responses[0]);
	http2_client_response_end (&responses[1]);
	http2_client_close (&client);

	server_test_stop (server);

}

// the send timeout of the test with the relief of the pools, and what its client that reads opens each time, 64
// KiB per second: its megabyte takes more than two of those send timeouts
#define SERVER_TEST_RENEW_RELIEF_TIMEOUT		6000
#define SERVER_TEST_RENEW_RELIEF_OPEN			16384

// the renewal with the relief of the pools at work: all the threads but one wait for clients that never open the
// windows of their streams, and the last one for a client that takes its response well over the least rate. A
// request of another client is answered before the send timeout, because the relief ends one of the streams that
// nobody takes, and that one is not given the send timeout again; the client that reads has all its response, in
// more than two send timeouts
static void test_server_renew_relief (void) {

	ServerTest *server = server_test_create (NULL, NULL);

	server->http_cerver->send_timeout = test_milliseconds (SERVER_TEST_RENEW_RELIEF_TIMEOUT);
	server->http_cerver->send_timeout_set = false;
	server->cerver->send_timeout_set = false;
	server_test_relieve (server);

	server_test_run (server);
	server_counters_reset ();

	const double timeout = (double) test_milliseconds (SERVER_TEST_RENEW_RELIEF_TIMEOUT)
		/ SERVER_TEST_MILLISECONDS_PER_SECOND;

	Http2TestClient closed[SERVER_TEST_THREADS - 1];
	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) {
		server_events_open_closed (&closed[index], server->port);
		http2_client_request (&closed[index], 1, "GET", "/counted", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_large_started, SERVER_TEST_THREADS - 1, TEST_WAIT_SECONDS),
		SERVER_TEST_THREADS - 1, NULL
	);

	Http2TestClient client;
	Http2TestClient other;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);
	http2_client_open (&other, server->port);
	http2_client_start (&other, NULL, NULL, 0);

	ServerTestRenewStreams streams = {
		1, { SERVER_TEST_RENEW_RELIEF_OPEN, 0, 0 }, SERVER_TEST_RENEW_RELIEF_OPEN, &other, 0, 0, 0
	};
	server_test_renew_take_streams (&client, &response, "/whole", &streams);

	test_check (streams.answered > 0, "a request of another client was not answered");
	test_check (
		streams.answered < (0.9 * timeout),
		"a request waited for the send timeout of a stream whose window is closed"
	);
	test_check (http_cerver_get_send_pressure_cuts (server->http_cerver) >= 1, "no response ended to free a thread");

	// the one that the relief ended failed then, and not a send timeout later
	test_check (streams.failed > 0, "the response that was ended to free a thread did not fail");
	test_check (streams.failed < (0.9 * timeout), "the response that was ended to free a thread was renewed");

	test_check (
		response.ended && !response.reset, "the response of the client that reads ended with the relief of the pools"
	);
	test_check_unsigned_eq ((unsigned int) response.body_size, SERVER_TEST_WHOLE_SIZE, NULL);
	test_check (
		streams.ended > (2.0 * timeout),
		"the response did not take more than two send timeouts: the test did not need its deadline to be renewed"
	);

	http2_client_response_end (&response);
	http2_client_close (&other);
	http2_client_close (&client);
	for (unsigned int index = 0; index < (SERVER_TEST_THREADS - 1); index++) http2_client_close (&closed[index]);

	server_test_stop (server);

}

// what a client of some downloads takes of its socket each time that it looks, each 50 milliseconds: 320 KiB per
// second; its buffer to receive; the windows that it opens once; and when it asks for the ones after the first
#define SERVER_TEST_RENEW_DOWNLOAD_PIECE		16384
#define SERVER_TEST_RENEW_DOWNLOAD_BUFFER		65536
#define SERVER_TEST_RENEW_DOWNLOAD_WINDOW		(1 << 30)
#define SERVER_TEST_RENEW_DOWNLOAD_ASKS			0.25

// the one of a client whose steps have to be shorter than a send timeout: what it reads is confirmed in steps, and with a
// larger buffer some systems take almost that time between two of them
#define SERVER_TEST_RENEW_STEPS_BUFFER			32768

#define SERVER_TEST_RENEW_DOWNLOADS_MOST		8

// what a client that takes its socket by itself knows of each of its streams: when its head arrived and the first
// byte of it, 0x88 for a status of 200 (RFC 7541 appendix A); the data that it took; when it ended; and when it was
// reset, and why
typedef struct ServerTestRenewDownload {

	double head;
	u8 status;
	u8 head_bytes[8];
	size_t data;
	double ended;
	double reset;
	u32 error;

} ServerTestRenewDownload;

typedef struct ServerTestRenewScan {

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	size_t have;
	size_t left;

	// the frame that is being skipped, and what was kept of its payload: the first four bytes
	u8 type;
	u8 flags;
	u32 stream_id;
	u8 first[8];
	size_t kept;

	// the control frames that answer the ones of the client
	unsigned int pings;
	unsigned int settings;
	unsigned int windows;

	ServerTestRenewDownload downloads[SERVER_TEST_RENEW_DOWNLOADS_MOST];

} ServerTestRenewScan;

static void server_test_renew_scan_frame (ServerTestRenewScan *scan, const double now) {

	if ((scan->type == HTTP2_FRAME_TYPE_PING) && (scan->flags & HTTP2_FRAME_FLAG_ACK)) scan->pings += 1;
	if ((scan->type == HTTP2_FRAME_TYPE_SETTINGS) && (scan->flags & HTTP2_FRAME_FLAG_ACK)) scan->settings += 1;
	if ((scan->type == HTTP2_FRAME_TYPE_WINDOW_UPDATE) && scan->stream_id) scan->windows += 1;

	const unsigned int index = scan->stream_id / 2;
	if (!(scan->stream_id & 1) || (index >= SERVER_TEST_RENEW_DOWNLOADS_MOST)) return;

	ServerTestRenewDownload *download = &scan->downloads[index];

	if (scan->type == HTTP2_FRAME_TYPE_HEADERS) {
		if (download->head <= 0) {
			download->head = now;
			download->status = scan->first[0];
			(void) memcpy (download->head_bytes, scan->first, sizeof (download->head_bytes));
		}
	}

	if (scan->type == HTTP2_FRAME_TYPE_RST_STREAM) {
		download->reset = now;
		download->error = ((u32) scan->first[0] << 24) | ((u32) scan->first[1] << 16)
			| ((u32) scan->first[2] << 8) | (u32) scan->first[3];
	}

	const bool data = (scan->type == HTTP2_FRAME_TYPE_DATA) || (scan->type == HTTP2_FRAME_TYPE_HEADERS);
	if (data && (scan->flags & HTTP2_FRAME_FLAG_END_STREAM)) download->ended = now;

}

static void server_test_renew_scan (ServerTestRenewScan *scan, const u8 *bytes, size_t length, const double now) {

	while (length) {
		if (scan->left) {
			const size_t skip = (length < scan->left) ? length : scan->left;

			for (size_t idx = 0; (idx < skip) && (scan->kept < sizeof (scan->first)); idx++) {
				scan->first[scan->kept] = bytes[idx];
				scan->kept += 1;
			}

			const unsigned int index = scan->stream_id / 2;
			if ((scan->type == HTTP2_FRAME_TYPE_DATA) && (index < SERVER_TEST_RENEW_DOWNLOADS_MOST)) {
				scan->downloads[index].data += skip;
			}

			scan->left -= skip;
			bytes += skip;
			length -= skip;

			if (!scan->left) server_test_renew_scan_frame (scan, now);
		}

		else {
			scan->header[scan->have] = *bytes;
			scan->have += 1;
			bytes += 1;
			length -= 1;

			if (scan->have == HTTP2_FRAME_HEADER_SIZE) {
				const u8 *header = scan->header;

				scan->left = ((size_t) header[0] << 16) | ((size_t) header[1] << 8) | (size_t) header[2];
				scan->type = header[3];
				scan->flags = header[4];
				scan->stream_id = (((u32) header[5] & 0x7f) << 24) | ((u32) header[6] << 16)
					| ((u32) header[7] << 8) | (u32) header[8];
				scan->kept = 0;
				scan->have = 0;

				if (!scan->left) server_test_renew_scan_frame (scan, now);
			}
		}
	}

}

// what the client of the last downloads knew of its streams
static ServerTestRenewScan server_test_renew_scanned;

// after its downloads, the client asks for a short response in the same connection: what the pool of its cerver
// said then, the jobs that wait in it and its threads that work
static bool server_test_renew_downloads_asks = false;
static unsigned int server_test_renew_downloads_queued = 0;
static unsigned int server_test_renew_downloads_working = 0;

// a client opens all its windows and asks for some downloads of 4 MiB in one connection, the ones after the first a
// moment later, and takes them of its socket slowly, many times over the least rate. With a thread for each
// connection the second one waits for the socket that the first one writes, for many send timeouts: its counts
// start before that wait, and it is measured with what its client took of the first one. A client that stops
// reading when it asks for the second one is not given more time by it. Returns the seconds until all of them
// arrived, 0 if they did not
static double server_test_renew_downloads (const unsigned int count, const bool quits) {

	ServerTest *server = server_test_renew_start (true, 0);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_DOWNLOAD_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	http2_client_start (&client, NULL, NULL, 0);

	(void) memset (&server_test_renew_scanned, 0, sizeof (ServerTestRenewScan));

	// what its start left without reading
	if (client.used) server_test_renew_scan (&server_test_renew_scanned, (const u8 *) client.buffer, client.used, 0);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);
	http2_client_request (&client, 1, "GET", "/four", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);

	static char piece[SERVER_TEST_RENEW_DOWNLOAD_PIECE];

	const double scale = (double) test_time_scale ();
	const double start = test_wait_now ();
	const double patience = SERVER_TEST_RENEW_PATIENCE * scale;

	size_t taken = 0;
	double whole = 0;
	double last = 0;
	bool asked = false;
	bool closed = false;
	bool closed_by_peer = false;
	bool stalled = false;
	while (!closed && (whole <= 0) && ((test_wait_now () - start) < patience)) {
		if (!asked && ((test_wait_now () - start) >= (SERVER_TEST_RENEW_DOWNLOAD_ASKS * scale))) {
			asked = true;

			for (unsigned int index = 1; index < count; index++) {
				const u32 stream_id = 1 + (index * 2);
				http2_client_request (&client, stream_id, "GET", "/four", NULL, 0, true);
				http2_client_send_word (
					&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, SERVER_TEST_RENEW_DOWNLOAD_WINDOW
				);
			}
		}

		// the one that quits looks until every handler ended, and takes nothing
		if (quits && asked) {
			if (__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST) >= count) closed = true;
		}

		else {
			const ssize_t bytes = recv (client.fd, piece, SERVER_TEST_RENEW_DOWNLOAD_PIECE, MSG_DONTWAIT);
			if (bytes > 0) {
				taken += (size_t) bytes;
				last = test_wait_now () - start;
				server_test_renew_scan (&server_test_renew_scanned, (const u8 *) piece, (size_t) bytes, last);

				// whole when each stream has all its data and its end: what the socket gave also has the frames
				unsigned int complete = 0;
				unsigned int finished = 0;
				for (unsigned int index = 0; index < count; index++) {
					const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];
					if ((download->data == SERVER_TEST_FOUR_SIZE) && (download->ended > 0)) complete += 1;
					if ((download->ended > 0) || (download->reset > 0)) finished += 1;
				}

				if (complete == count) whole = last;

				// every stream ended, some of them without its body: there is nothing more to take
				else if (finished == count) closed = true;
			}

			else if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) {
				closed = true;
				closed_by_peer = true;
			}

			// nothing arrived for four send timeouts: what is left was given up, and the test does not wait more
			else if ((asked) && ((test_wait_now () - start - last) > (4.0 * server_test_renew_timeout ()))) {
				stalled = true;
				closed = true;
			}
		}

		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_SLOW_TURN * SERVER_TEST_MICROSECONDS * test_time_scale ()));
	}

	(void) printf (
		"%u downloads: whole after %.2f send timeouts, %zu bytes%s; handlers ended %u, failed %u, after %.2f\n",
		count, whole / server_test_renew_timeout (), taken,
		stalled ? ", and nothing more arrived for four send timeouts" : "",
		__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST),
		__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST),
		(test_wait_now () - start) / server_test_renew_timeout ()
	);

	// the turn of a request that ended while it waited is given back: another request of the same connection is
	// answered, and nothing is left in the pool
	if (server_test_renew_downloads_asks && !closed_by_peer) {
		// as many at a time as the connection has places: each one waits for the other ones, so that a place that
		// was not given back leaves them without an answer of 200
		__atomic_store_n (&server_together_inside, 0, __ATOMIC_SEQ_CST);
		for (unsigned int index = 0; index < SERVER_TEST_TOGETHER; index++) {
			http2_client_request (&client, 1 + ((count + index) * 2), "GET", "/together", NULL, 0, true);
		}

		// they are answered in any order
		const double asked_at = test_wait_now ();
		unsigned int together = 0;
		while (
			(together < SERVER_TEST_TOGETHER)
			&& ((test_wait_now () - asked_at) < ((double) TEST_WAIT_SECONDS * scale))
		) {
			together = 0;
			for (unsigned int index = 0; index < SERVER_TEST_TOGETHER; index++) {
				if (server_test_renew_scanned.downloads[count + index].ended > 0) together += 1;
			}

			if (together >= SERVER_TEST_TOGETHER) break;

			const ssize_t bytes = recv (client.fd, piece, SERVER_TEST_RENEW_DOWNLOAD_PIECE, MSG_DONTWAIT);
			if (bytes > 0) {
				server_test_renew_scan (
					&server_test_renew_scanned, (const u8 *) piece, (size_t) bytes, test_wait_now () - start
				);
			}

			else if (!bytes || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) break;

			else (void) usleep ((useconds_t) (SERVER_TEST_RENEW_TURN * SERVER_TEST_MICROSECONDS));
		}

		// the thread that answered it can still be ending its job
		const double answered_at = test_wait_now ();
		do {
			server_test_renew_downloads_queued = thpool_get_queued (server->cerver->thpool);
			server_test_renew_downloads_working = thpool_get_num_threads_working (server->cerver->thpool);

			if (server_test_renew_downloads_queued || server_test_renew_downloads_working) {
				(void) usleep ((useconds_t) (SERVER_TEST_RENEW_TURN * SERVER_TEST_MICROSECONDS));
			}
		} while (
			(server_test_renew_downloads_queued || server_test_renew_downloads_working)
			&& ((test_wait_now () - answered_at) < ((double) TEST_WAIT_SECONDS * scale))
		);
	}

	const unsigned int more = server_test_renew_downloads_asks ? SERVER_TEST_TOGETHER : 0;
	for (unsigned int index = 0; index < (count + more); index++) {
		const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];
		(void) printf (
			"   stream %u: its head after %.2f send timeouts, first bytes 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x; %zu "
			"bytes of data; ended after %.2f; reset after %.2f, error %u\n",
			1 + (index * 2), download->head / server_test_renew_timeout (), download->status, download->head_bytes[1],
			download->head_bytes[2], download->head_bytes[3], download->head_bytes[4], download->data,
			download->ended / server_test_renew_timeout (), download->reset / server_test_renew_timeout (),
			download->error
		);
	}

	http2_client_close (&client);

	server_test_stop (server);

	return whole;

}

static void test_server_renew_downloads (void) {

	test_check (server_test_renew_downloads (2, false) > 0, "the two downloads of a connection did not arrive whole");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

}

static void test_server_renew_downloads_three (void) {

	test_check (server_test_renew_downloads (3, false) > 0, "the three downloads of a connection did not arrive whole");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

}

// six downloads in a connection of a cerver whose pool has twice their threads: with an event loop a connection
// uses half of the threads of its pool at a time
static void test_server_renew_downloads_six (void) {

	server_test_renew_pool = 12;
	const double whole = server_test_renew_downloads (6, false);
	server_test_renew_pool = 0;

	test_check (whole > 0, "the six downloads of a connection did not arrive whole");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

}

// what the requests of a connection with an event loop wait for their turn in that test: 9 send timeouts, far from
// the moments when a download ends and gives its thread
#define SERVER_TEST_RENEW_QUEUED_WAIT			18

// six downloads in a connection of a cerver with a pool of four threads. With an event loop a connection uses half
// of them at a time: its downloads run two by two, because they are taken over the least rate and keep their
// threads, and the last three wait for the turn of their connection until the time of their wait ends, 18 seconds:
// they are answered that there is no service, behind what their client did not take yet, and are not forgotten.
// With a thread for each connection they wait their turn and all of them arrive
static void test_server_renew_downloads_queued (void) {

	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) server_test_renew_wait = SERVER_TEST_RENEW_QUEUED_WAIT;
	server_test_renew_downloads_asks = true;
	const double whole = server_test_renew_downloads (6, false);
	server_test_renew_downloads_asks = false;
	server_test_renew_wait = 0;

	// the requests that were asked for after all of them, in the same connection: all its places are there
	for (unsigned int index = 6; index < (6 + SERVER_TEST_TOGETHER); index++) {
		const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];
		test_check (
			(download->head > 0) && (download->status == 0x88),
			"a connection whose requests waited for their turn until their time ended lost one of its places"
		);
	}
	test_check_unsigned_eq (server_test_renew_downloads_queued, 0, "a job was left in the pool");
	test_check_unsigned_eq (server_test_renew_downloads_working, 0, "a thread of the pool still worked");

	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		for (unsigned int index = 0; index < 3; index++) {
			const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];
			test_check (
				(download->data == SERVER_TEST_FOUR_SIZE) && (download->ended > 0),
				"one of the first three downloads did not arrive whole"
			);
		}

		for (unsigned int index = 3; index < 6; index++) {
			const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];
			test_check (
				(download->head > 0) && (download->ended > 0) && (download->status != 0x88) && !download->data,
				"a request that waited for a thread behind three downloads was not answered that there is no service"
			);

			// a :status that is written with its three digits (RFC 7541 section 6.2); the one after it can name
			// the one that the table of the connection just kept
			if ((download->status & 0xc0) == 0x40) {
				test_check (
					(download->head_bytes[1] == 3) && !memcmp (download->head_bytes + 2, "503", 3),
					"the status of a request that waited for a thread too long is not 503"
				);
			}
			test_check (download->reset <= 0, "a request that waited for a thread was reset");
		}
	}

	else test_check (whole > 0, "the six downloads of a connection did not arrive whole");

	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

}

// the client stops reading when it asks for the second download: the two end, and none of them is whole
static void test_server_renew_downloads_quit (void) {

	test_check (server_test_renew_downloads (2, true) <= 0, "the downloads of a client that stopped reading arrived");
	test_check_unsigned_eq (
		__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST), 2,
		"the downloads of a client that stopped reading did not end"
	);
	test_check (
		__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST) >= 1,
		"the downloads of a client that stopped reading did not fail"
	);

}

// the streams by pieces of the tests of their renewal: each piece takes its client longer than a send timeout
#define SERVER_TEST_PARTED_SIZE					((size_t) 1 << 20)
#define SERVER_TEST_PARTED_COUNT				3
#define SERVER_TEST_PARTED_BUFFER				(1 << 16)
#define SERVER_TEST_PARTED_MOST					3
#define SERVER_TEST_PARTED_FILL					16384
#define SERVER_TEST_PARTED_UNKNOWN				0x20
// most time of all the sends of a response: two send timeouts and a half
#define SERVER_TEST_PARTED_MAX					5000

// what the handler of a stream by pieces does
typedef struct ServerTestParted {

	size_t size;
	unsigned int count;

	// the send timeouts that its handler takes before its second piece, and before its end
	double pause;
	double pause_end;

	bool trailers;

	// a thread of the application sends them, and completes the request
	bool foreign;

	// the socket keeps the buffer to send that it had
	bool wide;

	// the bytes of its trailer, 0 for a small one
	size_t trailer;

	// after its pieces it sends small ones, until the kernel has the buffer to send of the connection full
	bool fills;

	// where its handler leaves the seconds of the piece that took the longest, NULL for nowhere: some streams at once
	// can have the same pieces
	double *slowest;

} ServerTestParted;

// GET /parted and GET /parted-few
static ServerTestParted server_test_parted_large;
static ServerTestParted server_test_parted_few;

static pthread_t server_test_parted_thread;

// the buffer to send of their connection
static int server_test_parted_buffer = SERVER_TEST_PARTED_BUFFER;

static void server_test_parted_pause (const double timeouts) {

	if (timeouts > 0) (void) usleep ((useconds_t) (timeouts * server_test_renew_timeout () * 1000000.0));

}

// the bytes of those small pieces
static size_t server_test_parted_filled = 0;

#ifdef SO_MEMINFO

// a full socket still takes a few bytes when they fit after the last ones that wait in it: this frame, of a type that
// nobody knows, is the last one that does. Returns whether what comes next does not go with it
static bool server_test_parted_seal (const HttpReceive *http_receive) {

	static const u8 frame[HTTP2_FRAME_HEADER_SIZE] = { 0, 0, 0, SERVER_TEST_PARTED_UNKNOWN, 0, 0, 0, 0, 0 };

	const int sock_fd = http_receive_get_sock_fd (http_receive);

	// the thread of the connection can write its own frames, that are not mixed with this one
	pthread_mutex_t *mutex = http_receive->cr->socket->write_mutex;
	test_check_int_eq (pthread_mutex_lock (mutex), 0, NULL);

	size_t sent = 0;
	bool full = false;
	bool failed = false;
	while (!full && !failed && (sent < sizeof (frame))) {
		const ssize_t written = send (
			sock_fd, frame + sent, sizeof (frame) - sent, MSG_DONTWAIT | MSG_NOSIGNAL | MSG_EOR
		);

		if (written > 0) sent += (size_t) written;

		else if ((errno != EAGAIN) && (errno != EWOULDBLOCK)) failed = true;

		// without a place for its first byte the socket has none for what comes next; one that started is completed
		else if (!sent) full = true;

		else (void) usleep (SERVER_TEST_MICROSECONDS);
	}

	test_check_int_eq (pthread_mutex_unlock (mutex), 0, NULL);

	return !failed;

}

// small pieces that fit, each one, in what is left of the buffer to send, down to a byte: the end that comes after
// them finds the socket full, and the kernel tells that it has a place again when a third of it is free
static u8 server_test_parted_fill (const HttpReceive *http_receive) {

	u8 result = 0;
	size_t left = 0;
	do {
		u32 info[SK_MEMINFO_VARS] = { 0 };
		socklen_t size = sizeof (info);
		test_check_int_eq (
			getsockopt (http_receive_get_sock_fd (http_receive), SOL_SOCKET, SO_MEMINFO, info, &size), 0, NULL
		);

		left = (info[SK_MEMINFO_WMEM_QUEUED] < info[SK_MEMINFO_SNDBUF])
			? info[SK_MEMINFO_SNDBUF] - info[SK_MEMINFO_WMEM_QUEUED] : 0;

		const size_t piece = (left > SERVER_TEST_PARTED_FILL) ? 1 + ((left - SERVER_TEST_PARTED_FILL) / 4) : 1;
		if (left) {
			result = http_response_stream_write (http_receive, server_test_huge, piece);
			if (!result) __atomic_add_fetch (&server_test_parted_filled, piece, __ATOMIC_SEQ_CST);
		}
	} while (left && !result);

	if (!result && !server_test_parted_seal (http_receive)) result = 1;

	return result;

}

#else

static u8 server_test_parted_fill (const HttpReceive *http_receive) {

	return http_receive ? 0 : 1;

}

#endif

static void server_test_parted_send (const HttpReceive *http_receive, const ServerTestParted *pieces) {

	// little of the stream is in the buffers of the machine: its thread waits for its client
	const int size = server_test_parted_buffer;
	if (!pieces->wide) {
		(void) setsockopt (http_receive_get_sock_fd (http_receive), SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));
	}

	test_counter_add (&server_large_started);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	u8 result = http_response_stream_begin (http_receive, response);
	http_response_return (response);

	for (unsigned int index = 0; !result && (index < pieces->count); index++) {
		if (index == 1) server_test_parted_pause (pieces->pause);

		const double start = test_wait_now ();
		result = http_response_stream_write (http_receive, server_test_huge, pieces->size);

		const double took = test_wait_now () - start;
		if (pieces->slowest && (took > *pieces->slowest)) *pieces->slowest = took;
	}

	if (!result && pieces->fills) result = server_test_parted_fill (http_receive);

	if (!result) {
		server_test_parted_pause (pieces->pause_end);

		if (pieces->trailers) {
			HttpResponse *trailers = http_response_get ();
			if (pieces->trailer) {
				char *value = (char *) malloc (pieces->trailer + 1);
				test_check_ptr (value);
				(void) memset (value, '~', pieces->trailer);
				value[pieces->trailer] = '\0';
				test_check_unsigned_eq (http_response_header_add_with_name (trailers, "x-pieces", value), 0, NULL);
				free (value);
			}

			else (void) http_response_header_add_with_name (trailers, "x-pieces", "all");

			result = http_response_stream_end_with_trailers (http_receive, trailers);
			http_response_return (trailers);
		}

		else result = http_response_stream_end (http_receive);
	}

	if (result) test_counter_add (&server_large_failed);

	test_counter_add (&server_large_ended);

}

static void *server_test_parted_foreign (void *http_receive_ptr) {

	const HttpReceive *http_receive = (const HttpReceive *) http_receive_ptr;

	server_test_parted_send (http_receive, &server_test_parted_large);
	(void) http_receive_complete (http_receive);

	return NULL;

}

static void server_test_parted_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	if (server_test_parted_large.foreign) {
		test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);
		test_check_int_eq (
			pthread_create (&server_test_parted_thread, NULL, server_test_parted_foreign, (void *) http_receive), 0, NULL
		);
	}

	else server_test_parted_send (http_receive, &server_test_parted_large);

}

static void server_test_parted_few_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	server_test_parted_send (http_receive, &server_test_parted_few);

}

// a cerver of these tests: three large pieces, and three small ones in the other path; a pool of its own has one
// thread, and the default pool then has the usual ones
static ServerTest *server_test_parted_create (const bool renewed, const unsigned int max, const unsigned int threads) {

	const ServerTestParted pieces = { SERVER_TEST_PARTED_SIZE, SERVER_TEST_PARTED_COUNT, 0, 0, false, false, false, 0, false, NULL };
	const ServerTestParted few = { (size_t) 1 << 17, SERVER_TEST_PARTED_COUNT, 0, 0, false, false, false, 0, false, NULL };
	server_test_parted_large = pieces;
	server_test_parted_few = few;
	server_test_parted_buffer = SERVER_TEST_PARTED_BUFFER;
	__atomic_store_n (&server_test_parted_filled, 0, __ATOMIC_SEQ_CST);

	ServerTest *server = server_test_create (NULL, NULL);

	server->http_cerver->send_timeout = test_milliseconds (SERVER_TEST_RENEW_TIMEOUT);
	server->http_cerver->send_timeout_set = false;
	server->cerver->send_timeout_set = false;
	server_test_renew_relieve (server);

	if (!renewed) http_cerver_set_send_progress (server->http_cerver, false);
	if (max) http_cerver_set_send_max_milliseconds (server->http_cerver, test_milliseconds (max));
	if (threads) cerver_set_thpool_n_threads (server->cerver, threads);

	// a client takes less each second when the times are scaled, so the least rate is scaled with them
	http_cerver_set_send_pressure_min_rate (
		server->http_cerver, http_cerver_get_send_pressure_min_rate (server->http_cerver) / test_time_scale ()
	);

	// the requests that wait for a thread that a stream has wait longer when the times are scaled
	if (test_time_scale () > 1) {
		cerver_set_overload_wait_timeout (server->cerver, CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT * test_time_scale ());
	}

	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "parted", server_test_parted_handler)
	);
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "parted-few", server_test_parted_few_handler)
	);

	server_counters_reset ();

	return server;

}

// what the client of a stream by pieces does, and what it saw, in send timeouts
typedef struct ServerTestPartedTake {

	// its streams, the ones after the first a moment later, and the data of each one
	unsigned int count;
	const char *paths[SERVER_TEST_PARTED_MOST];
	size_t sizes[SERVER_TEST_PARTED_MOST];

	// what it takes each 50 milliseconds, 0 for 320 KiB per second, and when it stops taking, 0 for never
	size_t piece;
	double quits;

	// its buffer to receive, 0 for the one of the downloads
	int buffer;

	// it takes the largest frames: a stream writes eight of them, of 64 KiB, before it leaves the socket
	bool frames;

	// another connection that asks for something a moment after the streams, NULL for none
	Http2TestClient *other;
	const char *other_path;

	// when all its streams arrived whole, when a handler failed first, when its last bytes arrived and when the
	// other connection was answered, 0 for never
	double whole;
	double failed;
	double last;
	double answered;

	// the handlers that have to be running before the other connection asks, 0 for none
	unsigned int running;

} ServerTestPartedTake;

// how many of the streams of the client ended, and whether all of them have all their data and their end
static bool server_test_parted_are_whole (const ServerTestPartedTake *take, unsigned int *finished) {

	unsigned int complete = 0;
	*finished = 0;

	for (unsigned int index = 0; index < take->count; index++) {
		const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];

		const size_t size = take->sizes[index] + (index ? 0 : __atomic_load_n (&server_test_parted_filled, __ATOMIC_SEQ_CST));
		if ((download->data == size) && (download->ended > 0)) complete += 1;
		if ((download->ended > 0) || (download->reset > 0)) *finished += 1;
	}

	return (complete == take->count);

}

// another connection that asks for a handler that is blocked, just before the other one, NULL for none
static Http2TestClient *server_test_parted_take_blocked = NULL;

static void server_test_parted_ask (Http2TestClient *client, const ServerTestPartedTake *take, const unsigned int index) {

	const u32 stream_id = 1 + (index * 2);
	http2_client_request (client, stream_id, "GET", take->paths[index], NULL, 0, true);
	http2_client_send_word (client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);

}

// a client opens all its windows and takes its streams at its pace, until they arrived or were given up, and the
// other connection was answered when a response was given up for it
static void server_test_parted_take (const u16 port, ServerTestPartedTake *take) {

	Http2TestClient client;
	http2_client_open (&client, port);

	const int size = take->buffer ? take->buffer : SERVER_TEST_RENEW_DOWNLOAD_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	const u16 ids[] = { HTTP2_SETTING_MAX_FRAME_SIZE };
	const u32 values[] = { SERVER_TEST_RENEW_FRAME };
	http2_client_start (&client, take->frames ? ids : NULL, take->frames ? values : NULL, take->frames ? 1 : 0);

	(void) memset (&server_test_renew_scanned, 0, sizeof (ServerTestRenewScan));
	if (client.used) server_test_renew_scan (&server_test_renew_scanned, (const u8 *) client.buffer, client.used, 0);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);
	server_test_parted_ask (&client, take, 0);

	take->whole = 0;
	take->failed = 0;
	take->last = 0;
	take->answered = 0;

	static char bytes[SERVER_TEST_RENEW_MOST_PIECE];
	const size_t piece = take->piece ? take->piece : SERVER_TEST_RENEW_DOWNLOAD_PIECE;

	Http2TestResponse answer;
	if (take->other) http2_client_response_init (&answer, 1);

	const double timeout = server_test_renew_timeout ();
	const double start = test_wait_now ();
	const double asks = SERVER_TEST_RENEW_DOWNLOAD_ASKS * test_time_scale ();
	const double patience = SERVER_TEST_RENEW_PATIENCE * test_time_scale ();

	bool asked = false;
	bool closed = false;
	bool done = false;
	while (!done && ((test_wait_now () - start) < patience)) {
		const double now = test_wait_now () - start;

		if (!asked && (now >= asks)) {
			asked = true;

			for (unsigned int index = 1; index < take->count; index++) server_test_parted_ask (&client, take, index);
			if (server_test_parted_take_blocked) {
				http2_client_request (server_test_parted_take_blocked, 1, "GET", "/block", NULL, 0, true);
			}

			// the loop of the other connection could give its request the thread that a stream still waits for
			if (take->running) {
				test_check_unsigned_eq (
					test_wait_counter (&server_large_started, take->running, TEST_WAIT_SECONDS), take->running, NULL
				);
			}

			if (take->other) http2_client_request (take->other, 1, "GET", take->other_path, NULL, 0, true);
		}

		const bool takes = !closed && ((take->quits <= 0) || ((now / timeout) < take->quits));
		if (takes) {
			const ssize_t got = recv (client.fd, bytes, piece, MSG_DONTWAIT);
			if (got > 0) {
				take->last = now / timeout;
				server_test_renew_scan (&server_test_renew_scanned, (const u8 *) bytes, (size_t) got, now);
			}

			else if (!got || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) closed = true;
		}

		if (take->other && asked && (take->answered <= 0)) {
			if (http2_client_collect_arrived (take->other, &answer, 1)) take->answered = now / timeout;
		}

		if ((take->failed <= 0) && __atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)) take->failed = now / timeout;

		unsigned int finished = 0;
		const bool whole = server_test_parted_are_whole (take, &finished);
		if (whole && (take->whole <= 0)) take->whole = now / timeout;

		const bool over = whole || closed || (finished == take->count)
			|| ((take->failed > 0) && (take->quits > 0));
		done = over && (!take->other || (take->answered > 0) || whole || server_test_parted_take_blocked);

		if (!done) (void) usleep ((useconds_t) (SERVER_TEST_RENEW_SLOW_TURN * SERVER_TEST_MICROSECONDS * test_time_scale ()));
	}

	(void) printf (
		"pieces, in send timeouts: whole %.2f, failed %.2f, last bytes %.2f, the other answered %.2f; closed %d; "
		"handlers ended %u, failed %u\n",
		take->whole, take->failed, take->last, take->answered, closed,
		__atomic_load_n (&server_large_ended, __ATOMIC_SEQ_CST), __atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST)
	);
	for (unsigned int index = 0; index < take->count; index++) {
		const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];
		(void) printf (
			"   stream %u: %zu bytes of data of %zu; ended %.2f, reset %.2f, error %u\n",
			1 + (index * 2), download->data, take->sizes[index], download->ended / timeout, download->reset / timeout,
			download->error
		);
	}

	if (take->other) {
		if (take->answered > 0) test_check_unsigned_eq (answer.status, 200, NULL);
		http2_client_response_end (&answer);
	}

	http2_client_close (&client);

}

static ServerTestPartedTake server_test_parted_take_one (const char *path) {

	ServerTestPartedTake take;
	(void) memset (&take, 0, sizeof (ServerTestPartedTake));

	take.count = 1;
	take.paths[0] = path;
	take.sizes[0] = SERVER_TEST_PARTED_COUNT * SERVER_TEST_PARTED_SIZE;

	return take;

}

// each piece takes its client more than a send timeout, well over the least rate: all of them arrive, and the end of
// their stream, also when they take more than the most time of a response, because nobody waits for their thread
static void server_test_parted_check_whole (const unsigned int max) {

	ServerTest *server = server_test_parted_create (true, max, 0);
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	server_test_parted_take (server->port, &take);

	test_check (take.whole > 0, "a stream by pieces of a client that takes them did not arrive whole");
	test_check (take.whole > 3.0, "the pieces did not take more than three send timeouts: they did not need a renewal");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

static void test_server_renew_pieces (void) {

	server_test_parted_check_whole (0);

}

// the same client, of a cerver with its defaults: a piece that takes its client more than a send timeout ends with it,
// the first one or, when the kernels kept much of it, the second one
static void test_server_renew_pieces_default (void) {

	server_test_renew_relieved = false;
	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_renew_relieved = true;
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	server_test_parted_take (server->port, &take);

	test_check (take.whole <= 0, "a stream by pieces arrived whole without the relief of the pools");
	test_check (take.failed >= 0.9, "a piece ended before its send timeout");
	test_check (take.failed < 2.8, "a piece was given the send timeout again without the relief of the pools");

	server_test_stop (server);

}

static void test_server_renew_pieces_max (void) {

	server_test_parted_check_whole (SERVER_TEST_PARTED_MAX);

}

// the only thread of a pool sends pieces to a client that takes them, and a request of another connection waits for
// it: it is not given the thread before the most time of a response, and it is soon after
static void server_test_parted_check_waiting (ServerTest *server, const char *path, const char *other_path) {

	server_test_run (server);

	Http2TestClient other;
	http2_client_open (&other, server->port);
	http2_client_start (&other, NULL, NULL, 0);

	ServerTestPartedTake take = server_test_parted_take_one (path);
	take.other = &other;
	take.other_path = other_path;
	server_test_parted_take (server->port, &take);

	const double max = (double) SERVER_TEST_PARTED_MAX / SERVER_TEST_RENEW_TIMEOUT;

	test_check (take.failed > 0, "a stream that passed its time kept the thread that another request waited for");
	test_check (take.failed >= (max - 0.1), "a stream ended before the most time of a response");
	// a piece that starts just before the deadline of the one before has a whole send timeout, and that deadline can be
	// the one that was given just before the most time: when each piece starts is of the system
	test_check (take.failed < (max + 2.1), "a stream that passed its time was given the send timeout again");
	test_check (take.answered > 0, "the request that waited for the thread was not answered");
	test_check (take.answered < (max + 2.2), "the request that waited for the thread was answered late");
	test_check (take.whole <= 0, "the stream that ended arrived whole");

	http2_client_close (&other);
	server_test_stop (server);

}

static void test_server_renew_pieces_waiting (void) {

	server_test_parted_check_waiting (server_test_parted_create (true, SERVER_TEST_PARTED_MAX, 1), "/parted", "/json");

}

// the same in a pool of its own, whose only thread is the one that the request waits for: the default pool is free
static void test_server_renew_pieces_pool (void) {

	// a pool of its own is of the event loops
	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	ServerTest *server = server_test_parted_create (true, SERVER_TEST_PARTED_MAX, 0);

	test_check_ptr (http_cerver_pool_create (server->http_cerver, server_test_pool, 1));

	HttpGroup *group = http_cerver_group_create (server->http_cerver, server_test_pool);
	test_check_ptr (group);
	http_group_set_pool (group, server_test_pool);
	test_check_ptr (http_group_get (group, "parted", server_test_parted_handler));
	test_check_ptr (http_group_get (group, "json", server_test_json_handler));

	server_test_parted_check_waiting (server, "/slow/parted", "/slow/json");

}

// a client that takes less than the least rate has one send timeout for a piece, and what the kernels keep; and one
// that stops reading, the one that runs and another one at the most
static void test_server_renew_pieces_under (void) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.piece = SERVER_TEST_RENEW_UNDER_PIECE;
	take.quits = 20.0;
	server_test_parted_take (server->port, &take);

	test_check (take.failed >= 0.9, "the pieces of a client under the least rate ended before their send timeout");
	test_check (take.failed < 2.8, "the pieces of a client under the least rate were given the send timeout again");

	server_test_stop (server);

}

static void test_server_renew_pieces_quit (void) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.quits = 1.5;
	server_test_parted_take (server->port, &take);

	test_check (take.failed > take.last, "the pieces of a client that stopped reading did not end");
	test_check ((take.failed - take.last) < 2.3, "the pieces of a client that stopped reading were given more time");

	server_test_stop (server);

}

// some small pieces behind a response of the same connection that is given its send timeout again, with the buffers
// that the machine gives to the socket: with a thread for each connection, what that response left there takes its
// client longer than the send timeout of the first piece. The two arrive whole
static void test_server_renew_pieces_behind (void) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_parted_few.wide = true;
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/four");
	take.count = 2;
	take.sizes[0] = SERVER_TEST_FOUR_SIZE;
	take.paths[1] = "/parted-few";
	take.sizes[1] = server_test_parted_few.count * server_test_parted_few.size;
	take.buffer = SERVER_TEST_RENEW_STEPS_BUFFER;
	server_test_parted_take (server->port, &take);

	test_check (take.whole > 3.0, "the pieces behind a slow response of their connection did not arrive whole");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

// a response that ends in its own send timeout and leaves the buffer to send of its connection full, with the pieces of
// the stream that comes after it, and what their client takes each time: 160 KiB per second, many times the least
#define SERVER_TEST_PARTED_SHORT				((size_t) 3 << 17)
#define SERVER_TEST_PARTED_SHORT_BUFFER			(1 << 17)
#define SERVER_TEST_PARTED_SHORT_PIECE			((size_t) 1 << 19)
#define SERVER_TEST_PARTED_SHORT_TAKES			8192

// the seconds that the handler of that response took, and the ones of the slowest of the pieces; and the bytes that
// waited in the socket, with the ones that it keeps, when the pieces began
static double server_test_parted_short_took = 0;
static double server_test_parted_short_slowest = 0;
static int server_test_parted_short_waits = 0;
static int server_test_parted_short_keeps = 0;

// GET /parted-short
static void server_test_parted_short_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	const int size = SERVER_TEST_PARTED_SHORT_BUFFER;
	(void) setsockopt (http_receive_get_sock_fd (http_receive), SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));

	const double start = test_wait_now ();

	if (http_response_render_text (
		http_receive, HTTP_STATUS_OK, (const char *) server_test_huge, SERVER_TEST_PARTED_SHORT
	)) {
		test_counter_add (&server_large_failed);
	}

	server_test_parted_short_took = test_wait_now () - start;

	test_counter_add (&server_large_ended);

}

// GET /parted-after-short: its pieces begin when the handler of the response before them ended
static void server_test_parted_after_short_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, NULL);

	const int sock_fd = http_receive_get_sock_fd (http_receive);
	socklen_t size = sizeof (int);
	test_check_int_eq (ioctl (sock_fd, TIOCOUTQ, &server_test_parted_short_waits), 0, NULL);
	test_check_int_eq (
		getsockopt (sock_fd, SOL_SOCKET, SO_SNDBUF, &server_test_parted_short_keeps, &size), 0, NULL
	);

	server_test_parted_send (http_receive, &server_test_parted_few);

}

// some pieces behind a response whose handler ended in its own send timeout: nobody gives time to what it left in the
// socket, that is still full when the first piece starts to wait for it. The two arrive whole
static void test_server_renew_pieces_behind_short (void) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_parted_few.wide = true;
	server_test_parted_few.size = SERVER_TEST_PARTED_SHORT_PIECE;
	server_test_parted_few.slowest = &server_test_parted_short_slowest;
	server_test_parted_short_slowest = 0;
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "parted-short", server_test_parted_short_handler)
	);
	http_cerver_route_register (
		server->http_cerver,
		http_route_create (REQUEST_METHOD_GET, "parted-after-short", server_test_parted_after_short_handler)
	);
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted-short");
	take.count = 2;
	take.piece = SERVER_TEST_PARTED_SHORT_TAKES;
	take.sizes[0] = SERVER_TEST_PARTED_SHORT;
	take.paths[1] = "/parted-after-short";
	take.sizes[1] = server_test_parted_few.count * server_test_parted_few.size;
	server_test_parted_take (server->port, &take);

	// what the handlers left is read when their threads ended
	server_test_stop (server);

	const double took = server_test_parted_short_took / server_test_renew_timeout ();
	const double slowest = server_test_parted_short_slowest / server_test_renew_timeout ();
	(void) printf (
		"   the response before them took %.2f send timeouts, and the slowest piece %.2f; %d bytes of %d waited in the "
		"socket when they began\n",
		took, slowest, server_test_parted_short_waits, server_test_parted_short_keeps
	);

	// with a thread for each connection the handlers write to the socket; an event loop has its own queue
	if (server_test_handler_type == CERVER_HANDLER_TYPE_THREADS) {
		test_check (took < 1.0, "the response before the pieces did not end in its own send timeout");
		test_check (
			server_test_parted_short_waits > (server_test_parted_short_keeps / 2),
			"the socket was not full when the pieces began"
		);
	}

	test_check (take.whole > 3.0, "the pieces behind a response that ended in its time did not arrive whole");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);
	test_check (slowest > 1.0, "no piece took more than a send timeout: they did not need a renewal");

}

// what the slow stream sends at once, more than what a stream writes before it leaves the socket; and what a slow client
// takes each time: 80 KiB per second
#define SERVER_TEST_PARTED_SOCKET				((size_t) 3 << 19)
#define SERVER_TEST_PARTED_SLOW					4096
#define SERVER_TEST_PARTED_TRAILER				((size_t) 3 << 17)
#define SERVER_TEST_PARTED_LITTLE				((size_t) 1 << 15)

// what the clients of a buffer that has to be full take each time, 160 KiB per second: what they read is confirmed in steps
// of its size, and at half of it some systems take almost a send timeout between two of them
#define SERVER_TEST_PARTED_PACE					8192

#define SERVER_TEST_PARTED_STOPS				3
#define SERVER_TEST_PARTED_STOP_COUNT			8
#define SERVER_TEST_PARTED_STOP_MOST			7.5
#define SERVER_TEST_PARTED_CHOSEN				4
#define SERVER_TEST_PARTED_GONE					200
#define SERVER_TEST_PARTED_ASKS					4
#define SERVER_TEST_PARTED_WIDE					(1 << 18)
#define SERVER_TEST_PARTED_SLOWER				2048
#define SERVER_TEST_PARTED_SLOWER_BUFFER		(1 << 15)

// a stream sends a piece, and while its handler works another one of its connection takes the socket, whose frames
// its client takes for more than two send timeouts. What the first stream sends then waits for the socket longer than
// its own send timeout, past the most time of a response: it is measured with what its client took meanwhile, and
// the two arrive whole
static void server_test_parted_check_socket (
	const unsigned int count, const double pause, const double pause_end, const bool trailers, const size_t trailer
) {

	// with an event loop nothing waits for the socket, but the output of a connection has the same time to leave from the
	// last data that it took: with one as short as a send timeout it would never be renewed, and trailers are not data,
	// so large ones need the one of the default
	unsigned int max = SERVER_TEST_RENEW_TIMEOUT;
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) max = trailer ? 0 : SERVER_TEST_PARTED_MAX;

	ServerTest *server = server_test_parted_create (true, max, 0);
	server_test_parted_large.size = SERVER_TEST_PARTED_SOCKET;
	server_test_parted_large.count = 1;
	server_test_parted_few.count = count;
	server_test_parted_few.pause = pause;
	server_test_parted_few.pause_end = pause_end;
	server_test_parted_few.trailers = trailers;
	server_test_parted_few.trailer = trailer;
	if (trailer) http_cerver_set_max_response_headers_size (server->http_cerver, 2 * trailer);
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted-few");
	take.count = 2;
	take.sizes[0] = count * server_test_parted_few.size;
	take.paths[1] = "/parted";
	take.sizes[1] = SERVER_TEST_PARTED_SOCKET;
	take.piece = SERVER_TEST_PARTED_PACE;
	take.frames = true;
	server_test_parted_take (server->port, &take);

	test_check (take.whole > 3.0, "what a stream sent while another one of its connection wrote was lost");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

// how long the socket is taken, in send timeouts, the most that it takes to leave it full after that, and the frames
// that fill it, of a type that nobody knows
#define SERVER_TEST_CONTROL_HOLD				1.5
#define SERVER_TEST_CONTROL_SEAL				1.0
#define SERVER_TEST_CONTROL_FRAME				1024
#define SERVER_TEST_CONTROL_THREADS				8

// the window of the streams, and the data of a request that takes more than half of it, but less than half of the one of
// its connection: the server only gives the first one again
#define SERVER_TEST_CONTROL_WINDOW				16384
#define SERVER_TEST_CONTROL_BODY				10000

// most time that a request waits to be completed, less than what the socket is taken for
#define SERVER_TEST_CONTROL_DEFERRED			100

// the stream that is asked for while the socket is taken, the one that takes it, and the one that comes after all
#define SERVER_TEST_CONTROL_STREAM				1
#define SERVER_TEST_CONTROL_HOLDER				3
#define SERVER_TEST_CONTROL_LAST				5

static const char server_test_control_text[] = { "control" };

static unsigned int server_test_control_held = 0;
static unsigned int server_test_control_full = 0;

// the request that nobody completed in time
static const HttpReceive *server_test_control_deferred = NULL;

// what is sent while another response has the socket: what its client does before that and then, and whether the
// answer arrived
typedef struct ServerTestControl {

	void (*open) (Http2TestClient *client);
	void (*ask) (Http2TestClient *client);
	bool (*answered) (const ServerTestRenewScan *scan);

	// its client does not read anything after that, and whether its cerver stops then
	bool unread;
	bool stops;

	// the seconds of the drain of its cerver, 0 for the ones of the default, with a send timeout that is longer than all
	// of its stop: they are as long as what the socket is taken for
	u32 drain;

} ServerTestControl;

// most time that the connection of a client that does not read lasts: what the socket is taken for, the send timeout of
// what waited for it, and another one of margin
#define SERVER_TEST_CONTROL_MOST				(SERVER_TEST_CONTROL_HOLD + 2)

// the send timeout of the test of the drain, in the ones of the others
#define SERVER_TEST_CONTROL_LONG				5

// GET /control-hold: has the socket of its connection, as a response that its client takes slowly has it, keeps it full
// for more than a send timeout, and leaves it full, between two frames: what comes next has to wait for its client
static void server_test_control_hold_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	static const u8 header[HTTP2_FRAME_HEADER_SIZE] = {
		0, (SERVER_TEST_CONTROL_FRAME - HTTP2_FRAME_HEADER_SIZE) >> 8,
		(SERVER_TEST_CONTROL_FRAME - HTTP2_FRAME_HEADER_SIZE) & 0xff, SERVER_TEST_PARTED_UNKNOWN, 0, 0, 0, 0, 0
	};

	u8 frame[SERVER_TEST_CONTROL_FRAME] = { 0 };
	(void) memcpy (frame, header, sizeof (header));

	const int sock_fd = http_receive_get_sock_fd (http_receive);
	const int size = SERVER_TEST_PARTED_BUFFER;
	test_check_int_eq (setsockopt (sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int)), 0, NULL);

	pthread_mutex_t *mutex = http_receive->cr->socket->write_mutex;
	test_check_int_eq (pthread_mutex_lock (mutex), 0, NULL);

	const double timeout = server_test_renew_timeout ();
	const double start = test_wait_now ();

	size_t sent = 0;
	bool full = false;
	bool done = false;
	while (!done) {
		const ssize_t written = send (sock_fd, frame + sent, sizeof (frame) - sent, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (written > 0) sent = (sent + (size_t) written) % sizeof (frame);

		else {
			test_check ((written < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)), "the socket that was taken failed");

			__atomic_store_n (&server_test_control_held, 1, __ATOMIC_SEQ_CST);

			const double elapsed = (test_wait_now () - start) / timeout;
			full = !sent && (elapsed >= SERVER_TEST_CONTROL_HOLD);
			done = full || (elapsed >= (SERVER_TEST_CONTROL_HOLD + SERVER_TEST_CONTROL_SEAL));

			if (!done) (void) usleep (SERVER_TEST_MICROSECONDS);
		}
	}

	__atomic_store_n (&server_test_control_full, full ? 1 : 0, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_mutex_unlock (mutex), 0, NULL);

	server_test_json_handler (http_receive, request);

}

static void server_test_control_defer_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);
	__atomic_store_n (&server_test_control_deferred, http_receive, __ATOMIC_SEQ_CST);

}

static void server_test_control_ask_ping (Http2TestClient *client) {

	static const u8 payload[HTTP2_FRAME_PING_SIZE] = { 0 };
	http2_client_send_frame (client, HTTP2_FRAME_TYPE_PING, 0, 0, payload, sizeof (payload));

}

static bool server_test_control_answered_ping (const ServerTestRenewScan *scan) {

	return (scan->pings == 1);

}

static void server_test_control_ask_settings (Http2TestClient *client) {

	http2_client_send_settings (client, NULL, NULL, 0);

}

static bool server_test_control_answered_settings (const ServerTestRenewScan *scan) {

	return (scan->settings == 1);

}

// a request that does not end, whose data takes more than half of its window
static void server_test_control_ask_windows (Http2TestClient *client) {

	u8 *body = server_test_body (SERVER_TEST_CONTROL_BODY);
	http2_client_request (client, SERVER_TEST_CONTROL_LAST, "POST", "/upload", NULL, 0, false);
	http2_client_send_data (client, SERVER_TEST_CONTROL_LAST, body, SERVER_TEST_CONTROL_BODY, false);
	free (body);

}

static bool server_test_control_answered_windows (const ServerTestRenewScan *scan) {

	return (scan->windows > 0);

}

// a request that the connection answers by itself, its list of fields is over the limit
static void server_test_control_ask_status (Http2TestClient *client) {

	char large[SERVER_TEST_LARGE_FIELD + 1];
	(void) memset (large, 'v', SERVER_TEST_LARGE_FIELD);
	large[SERVER_TEST_LARGE_FIELD] = '\0';

	const Http2TestField field = { "x-large", large };
	http2_client_request (client, SERVER_TEST_CONTROL_LAST, "GET", "/json", &field, 1, true);

}

static bool server_test_control_answered_last (const ServerTestRenewScan *scan) {

	return (scan->downloads[SERVER_TEST_CONTROL_LAST / 2].ended > 0);

}

static void server_test_control_ask_deferred (Http2TestClient *client) {

	http2_client_request (client, SERVER_TEST_CONTROL_LAST, "GET", "/control-defer", NULL, 0, true);

}

static void server_test_control_open_tunnel (Http2TestClient *client) {

	server_tunnel_counters_reset ();
	server_tunnel_open (client, SERVER_TEST_CONTROL_STREAM);

}

static void server_test_control_ask_tunnel (Http2TestClient *client) {

	server_tunnel_send (
		client, SERVER_TEST_CONTROL_STREAM, HTTP_WEB_SOCKET_OPCODE_TEXT,
		server_test_control_text, strlen (server_test_control_text)
	);

}

// the message comes back in a frame with the two bytes of its head
static bool server_test_control_answered_tunnel (const ServerTestRenewScan *scan) {

	return (scan->downloads[SERVER_TEST_CONTROL_STREAM / 2].data == (strlen (server_test_control_text) + 2));

}

// the client ends the stream of its WebSocket without a close: only the end of the side of the server is sent
static void server_test_control_ask_tunnel_end (Http2TestClient *client) {

	http2_client_send_data (client, SERVER_TEST_CONTROL_STREAM, server_test_control_text, 0, true);

}

static bool server_test_control_answered_tunnel_end (const ServerTestRenewScan *scan) {

	return (scan->downloads[SERVER_TEST_CONTROL_STREAM / 2].ended > 0);

}

// what a connection sends that is not a response waits for the socket that one of its responses has for more than a
// send timeout, and then for its client: its own send timeout starts when it has the socket, so it arrives, and
// the connection goes on with the response that waited behind it
static void server_test_control_check (const ServerTestControl *control) {

	// with an event loop nothing waits for the socket of a connection, only its loop writes it
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) return;

	ServerTest *server = server_test_parted_create (true, 0, SERVER_TEST_CONTROL_THREADS);

	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_header_list_size = SERVER_TEST_MAX_LIST;
	settings.initial_window_size = SERVER_TEST_CONTROL_WINDOW;
	test_check_unsigned_eq (http_cerver_set_http2_settings (server->http_cerver, &settings), 0, NULL);

	http_cerver_set_deferred_timeout (server->http_cerver, test_milliseconds (SERVER_TEST_CONTROL_DEFERRED));
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "control-hold", server_test_control_hold_handler)
	);
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "control-defer", server_test_control_defer_handler)
	);

	if (control->drain) {
		cerver_set_drain_timeout (server->cerver, control->drain * (u32) test_time_scale ());
		server->http_cerver->send_timeout = SERVER_TEST_CONTROL_LONG * test_milliseconds (SERVER_TEST_RENEW_TIMEOUT);
	}

	__atomic_store_n (&server_test_control_held, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_test_control_full, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&server_test_control_deferred, NULL, __ATOMIC_SEQ_CST);
	server_test_run (server);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_STEPS_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));
	http2_client_start (&client, NULL, NULL, 0);

	if (control->open) control->open (&client);

	(void) memset (&server_test_renew_scanned, 0, sizeof (ServerTestRenewScan));
	const ServerTestRenewScan *scan = &server_test_renew_scanned;

	http2_client_request (&client, SERVER_TEST_CONTROL_HOLDER, "GET", "/control-hold", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_test_control_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	control->ask (&client);

	const double timeout = server_test_renew_timeout ();
	const double start = test_wait_now ();
	const double patience = SERVER_TEST_RENEW_PATIENCE * test_time_scale ();

	if (control->unread) {
		if (control->stops) server_test_end (server);
		else test_wait_until_with (!server_test_wait_active (server, 0), (void) sched_yield ());

		const double took = (test_wait_now () - start) / timeout;
		const unsigned int full = __atomic_load_n (&server_test_control_full, __ATOMIC_SEQ_CST);
		(void) printf (
			"control of a client that does not read, in send timeouts: %s in %.2f, left full %u\n",
			control->stops ? "stopped" : "ended", took, full
		);

		test_check_unsigned_eq (full, 1, "the socket was not full for what waited for it");
		// the drain ends the wait before its send timeout does, and in the grace of the stop: a cerver that stops without
		// that leaves the connection open, with its thread
		const double most = control->drain ? SERVER_TEST_CONTROL_LONG : SERVER_TEST_CONTROL_MOST;
		test_check (took < most, "a client that does not read had its connection for too long");

		http2_client_close (&client);
		if (control->stops) server_test_check_fds (server);
		else server_test_stop (server);

		return;
	}

	static char bytes[SERVER_TEST_PARTED_SLOW];

	double answered = 0;
	double ended = 0;
	bool closed = false;
	while (!closed && ((answered <= 0) || (ended <= 0)) && ((test_wait_now () - start) < patience)) {
		const ssize_t got = recv (client.fd, bytes, sizeof (bytes), MSG_DONTWAIT);
		const double now = test_wait_now () - start;

		if (got > 0) server_test_renew_scan (&server_test_renew_scanned, (const u8 *) bytes, (size_t) got, now);
		else if (!got || ((errno != EAGAIN) && (errno != EWOULDBLOCK))) closed = true;

		if ((answered <= 0) && control->answered (scan)) answered = now / timeout;
		if ((ended <= 0) && (scan->downloads[SERVER_TEST_CONTROL_HOLDER / 2].ended > 0)) ended = now / timeout;

		(void) usleep ((useconds_t) (SERVER_TEST_RENEW_SLOW_TURN * SERVER_TEST_MICROSECONDS * test_time_scale ()));
	}

	const unsigned int full = __atomic_load_n (&server_test_control_full, __ATOMIC_SEQ_CST);
	(void) printf (
		"control, in send timeouts: answered %.2f, the response that had the socket ended %.2f; closed %d, "
		"left full %u\n",
		answered, ended, closed, full
	);

	// its response is late, but it is of the application until it completes it
	const HttpReceive *deferred = __atomic_load_n (&server_test_control_deferred, __ATOMIC_SEQ_CST);
	if (deferred) test_check_unsigned_eq (http_receive_complete (deferred), 1, NULL);

	// with a place in the socket nothing would wait for its client, and the test would say nothing
	test_check_unsigned_eq (full, 1, "the socket was not full for what waited for it");
	test_check (answered > SERVER_TEST_CONTROL_HOLD, "what waited for the socket of a slow response was lost");
	test_check (ended > 0, "the connection did not go on after what waited for its socket");

	http2_client_close (&client);
	server_test_stop (server);

}

static void test_server_renew_control_ping (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_ping, server_test_control_answered_ping,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_settings (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_settings, server_test_control_answered_settings,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_windows (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_windows, server_test_control_answered_windows,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_status (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_status, server_test_control_answered_last,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_deferred (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_deferred, server_test_control_answered_last,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_tunnel (void) {

	static const ServerTestControl control = {
		server_test_control_open_tunnel, server_test_control_ask_tunnel, server_test_control_answered_tunnel,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_tunnel_end (void) {

	static const ServerTestControl control = {
		server_test_control_open_tunnel, server_test_control_ask_tunnel_end, server_test_control_answered_tunnel_end,
		false, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_unread (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_ping, server_test_control_answered_ping,
		true, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_unread_tunnel (void) {

	static const ServerTestControl control = {
		server_test_control_open_tunnel, server_test_control_ask_tunnel, server_test_control_answered_tunnel,
		true, false, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_unread_stop (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_ping, server_test_control_answered_ping,
		true, true, 0
	};
	server_test_control_check (&control);

}

static void test_server_renew_control_unread_drain (void) {

	static const ServerTestControl control = {
		NULL, server_test_control_ask_ping, server_test_control_answered_ping,
		true, true, 3
	};
	server_test_control_check (&control);

}

// what a stream leaves in the queue of its connection, more than what the buffers of its socket have a place for and less
// than what its handler waits for; and the seconds of the drain of its cerver
#define SERVER_TEST_CONTROL_QUEUED				((size_t) 1 << 19)
#define SERVER_TEST_CONTROL_DRAIN				3

// the milliseconds without a new byte for its client that say that nothing else has a place
#define SERVER_TEST_CONTROL_STILL				300

// most time of that stop after its drain, in seconds: the loop ends the connection, and nothing waits for the grace
#define SERVER_TEST_CONTROL_AFTER				2

// with an event loop, a client that does not read fills its socket and a PING waits in the queue behind that. A cerver
// that stops does not wait for it for longer than its drain, whatever its send timeout is, and nothing is left open
static void test_server_renew_control_loop_stop (void) {

	if (server_test_handler_type != CERVER_HANDLER_TYPE_EVENTS) return;

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_parted_large.size = SERVER_TEST_CONTROL_QUEUED;
	server_test_parted_large.count = 1;
	server->http_cerver->send_timeout = SERVER_TEST_CONTROL_LONG * test_milliseconds (SERVER_TEST_RENEW_TIMEOUT);

	// its handler leaves all of it in the queue, and ends
	Http2Settings settings;
	server_test_settings (&settings);
	settings.max_stream_output = 2 * SERVER_TEST_CONTROL_QUEUED;
	test_check_unsigned_eq (http_cerver_set_http2_settings (server->http_cerver, &settings), 0, NULL);

	const u32 drain = SERVER_TEST_CONTROL_DRAIN * (u32) test_time_scale ();
	cerver_set_drain_timeout (server->cerver, drain);
	server_test_run (server);

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_DOWNLOAD_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));
	http2_client_start (&client, NULL, NULL, 0);

	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);
	http2_client_request (&client, 1, "GET", "/parted", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 1, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);
	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 1, TEST_WAIT_SECONDS), 1, "the handler did not end");

	// what the client has stops growing once the two buffers are full: a frame that comes before that goes first, and it
	// would still have a place
	int arrived = 0;
	int last = -1;
	while ((arrived != last) || !arrived) {
		last = arrived;
		(void) usleep (test_milliseconds (SERVER_TEST_CONTROL_STILL) * SERVER_TEST_MICROSECONDS);
		test_check_int_eq (ioctl (client.fd, FIONREAD, &arrived), 0, NULL);
	}

	// the loop has the frame in its queue before the stop
	server_test_control_ask_ping (&client);
	(void) usleep (test_milliseconds (SERVER_TEST_CONTROL_DEFERRED) * SERVER_TEST_MICROSECONDS);

	const double start = test_wait_now ();
	server_test_end (server);
	const double took = test_wait_now () - start;

	// what had a place in the socket is still there for the client
	(void) memset (&server_test_renew_scanned, 0, sizeof (ServerTestRenewScan));
	static char bytes[SERVER_TEST_PARTED_SLOW];
	size_t total = 0;
	ssize_t got = 0;
	while ((got = recv (client.fd, bytes, sizeof (bytes), 0)) > 0) {
		server_test_renew_scan (&server_test_renew_scanned, (const u8 *) bytes, (size_t) got, 0);
		total += (size_t) got;
	}

	(void) printf (
		"control of an event loop that stops: %.2f seconds with a drain of %u; %zu bytes left, %u PING\n",
		took, drain, total, server_test_renew_scanned.pings
	);

	test_check (
		took < (double) (drain + (SERVER_TEST_CONTROL_AFTER * test_time_scale ())),
		"a cerver that stops waited for a client that does not read"
	);
	// without what the socket had, the rest would say nothing of what waited behind it
	test_check (total > 0, "the client did not get what was in the socket");
	test_check (total < SERVER_TEST_CONTROL_QUEUED, "the socket was not full for what waited in the queue");
	test_check_unsigned_eq (server_test_renew_scanned.pings, 0, "the PING did not wait in the queue");

	http2_client_close (&client);
	server_test_check_fds (server);

}

static void test_server_renew_pieces_socket (void) {

	server_test_parted_check_socket (2, 0.7, 0, false, 0);

}

// the end of a stream is a part of it as its pieces are
static void test_server_renew_pieces_end (void) {

	server_test_parted_check_socket (1, 0, 0.7, true, 0);

}

// trailers do not wait for a turn as data does, only for the socket, and these ones do not fit in its buffer: when they
// have it their send timeout already passed, and they still wait for their client
static void test_server_renew_pieces_trailers (void) {

	server_test_parted_check_socket (1, 0, 0.7, true, 2 * SERVER_TEST_PARTED_TRAILER);

}

// without trailers the end is a frame of its own, that leaves when the handler returned
static void test_server_renew_pieces_end_plain (void) {

	server_test_parted_check_socket (1, 0, 0.7, false, 0);

}

// the handler of a stream takes four send timeouts after a small piece, and then sends trailers that do not fit in the
// socket: they have a send timeout of their own, not what the piece left, and they arrive whole
static void test_server_renew_pieces_trailers_late (void) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_parted_large.size = SERVER_TEST_PARTED_LITTLE;
	server_test_parted_large.count = 1;
	server_test_parted_large.pause_end = 4.0;
	server_test_parted_large.trailers = true;
	server_test_parted_large.trailer = SERVER_TEST_PARTED_TRAILER;
	http_cerver_set_max_response_headers_size (server->http_cerver, 2 * SERVER_TEST_PARTED_TRAILER);
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.sizes[0] = SERVER_TEST_PARTED_LITTLE;

	// all of the trailers in one frame: the first one of several already has the end of the stream
	take.frames = true;
	server_test_parted_take (server->port, &take);

	test_check (take.whole > 4.4, "the trailers of a handler that took more than a send timeout before them were lost");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

// the same end when the other stream leaves the socket full: with the least buffer that the system gives a write fills
// it, but not when the last segment has space, as it always has with some sizes, so it is asked with eight of them. The
// end has the socket after more than its send timeout and still waits for its client, and the two streams arrive whole
// with a send timeout that the application chose nothing is given more time: the other stream has pieces that arrive in
// less than theirs, one after the other, and the end has its own from when it has the socket
static void server_test_parted_check_end_full (const bool chosen) {

	// a full socket sometimes has a place for the few bytes of an end, that depends on the size and on the kernel: with one
	// piece it comes back each 96 KiB or so, so these ones are spread over that. About half of them find it without one in
	// Linux 5.10 of x86-64, and a sixth of them in Linux 7.2 of arm64, where this test sees four of each five times an end
	// whose deadline starts before it has the socket and is not renewed. The ones of several pieces are others
	static const size_t whole_sizes[] = { 627117, 639407, 651697, 663985, 676273, 688561, 700849, 713137 };
	static const size_t chosen_sizes[] = { 602221, 644447, 684179, 709151, 724717, 763149, 765647, 773829 };
	const size_t *sizes = chosen ? chosen_sizes : whole_sizes;

	// the frames of an event loop wait in its queue, and not for the socket: one of them is enough
	const unsigned int count = (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS)
		? 1 : (sizeof (whole_sizes) / sizeof (size_t));

	for (unsigned int index = 0; index < count; index++) {
		ServerTest *server = server_test_parted_create (true, 0, 0);
		if (chosen) {
			http_cerver_set_send_timeout_milliseconds (server->http_cerver, test_milliseconds (SERVER_TEST_RENEW_TIMEOUT));
		}

		server_test_parted_buffer = 1;
		server_test_parted_few.size = SERVER_TEST_PARTED_LITTLE / 2;
		server_test_parted_few.count = 1;
		server_test_parted_few.pause_end = 0.7;
		server_test_parted_large.count = chosen ? SERVER_TEST_PARTED_CHOSEN : 1;
		server_test_parted_large.size = sizes[index] / server_test_parted_large.count;
		server_test_run (server);

		ServerTestPartedTake take = server_test_parted_take_one ("/parted-few");
		take.count = 2;
		take.sizes[0] = server_test_parted_few.size;
		take.paths[1] = "/parted";
		take.sizes[1] = server_test_parted_large.count * server_test_parted_large.size;
		take.piece = SERVER_TEST_PARTED_PACE;
		take.frames = true;
		server_test_parted_take (server->port, &take);

		test_check (take.whole > 1.8, "the end of a stream that had the socket late and full was lost");
		test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

		server_test_stop (server);
	}

}

static void test_server_renew_pieces_end_full (void) {

	server_test_parted_check_end_full (false);

}

static void test_server_renew_pieces_end_chosen (void) {

	// with an event loop all the pieces wait in the queue: a timeout that was chosen is for all of them
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) return;

	server_test_parted_check_end_full (true);

}

// a buffer that is not small is full when the end of a stream comes, and its client, over the least rate, takes more
// than a send timeout to read the third of it that the end waits for: the end is renewed as the pieces are, and the
// stream arrives whole. What the kernel of a client confirms comes in steps, that were of 64 KiB with the buffer of the
// downloads: this client reads less than one of them in some send timeouts, and was taken for one under the least rate.
// With this buffer they are of 32 KiB; with smaller ones a client that is slower waited more than a second for data
static void test_server_renew_pieces_end_wide (void) {

	// the frames of an event loop wait in its queue, and not in the buffer to send
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) return;

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_parted_buffer = SERVER_TEST_PARTED_WIDE;
	server_test_parted_large.size = (size_t) 1 << 19;
	server_test_parted_large.count = 1;
	server_test_parted_large.fills = true;
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.sizes[0] = server_test_parted_large.size;
	take.piece = SERVER_TEST_PARTED_SLOWER;
	take.buffer = SERVER_TEST_PARTED_SLOWER_BUFFER;
	server_test_parted_take (server->port, &take);

	test_check (take.whole > 0, "the end of a stream that waited for more than a send timeout was lost");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

static unsigned int server_test_parted_after = 0;

static void server_test_parted_after_work (void *args) {

	(void) args;

	test_counter_add (&server_test_parted_after);

}

// GET /parted-after, a small stream by pieces with a work for after it
static void server_test_parted_after_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_after (http_receive, server_test_parted_after_work, NULL, NULL), 0, NULL);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		(void) http_response_stream_write (http_receive, server_test_huge, 1024);
		(void) http_response_stream_end (http_receive);
	}

	http_response_return (response);

}

// the end of a stream leaves while its thread still has its request: a client that closes its connection, that resets
// the stream or that asks again as soon as it has the end finds the server as it was, and the works for after each
// response run once
static void test_server_renew_pieces_end_gone (void) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	http_cerver_route_register (
		server->http_cerver, http_route_create (REQUEST_METHOD_GET, "parted-after", server_test_parted_after_handler)
	);
	__atomic_store_n (&server_test_parted_after, 0, __ATOMIC_SEQ_CST);
	server_test_run (server);

	unsigned int asked = 0;
	for (unsigned int index = 0; index < SERVER_TEST_PARTED_GONE; index++) {
		Http2TestClient client;
		http2_client_open (&client, server->port);
		http2_client_start (&client, NULL, NULL, 0);

		for (u32 stream_id = 1; stream_id < (2 * SERVER_TEST_PARTED_ASKS); stream_id += 2) {
			Http2TestResponse response;
			http2_client_response_init (&response, stream_id);

			http2_client_request (&client, stream_id, "GET", "/parted-after", NULL, 0, true);
			asked += 1;

			test_check_true (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT));
			test_check (response.ended && !response.reset, "a small stream did not end");
			test_check_unsigned_eq ((unsigned int) response.body_size, 1024, NULL);

			if (index % 2) http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);

			http2_client_response_end (&response);
		}

		http2_client_close (&client);
	}

	test_check_unsigned_eq (test_wait_counter (&server_test_parted_after, asked, TEST_WAIT_SECONDS), asked, NULL);
	test_check_unsigned_eq (server_test_stats (server).n_stream_errors, 0, NULL);

	server_test_stop (server);

}

// a small stream ends while another one has the socket, and its client does not take anything anymore, or it cancels
// that stream meanwhile: the errors of the streams that the server counted
static u64 server_test_parted_end_errors (const bool cancels, u64 *n_failed) {

	ServerTest *server = server_test_parted_create (true, 0, 0);
	server_test_parted_few.size = SERVER_TEST_PARTED_LITTLE / 2;
	server_test_parted_few.count = 1;
	server_test_parted_few.pause_end = 0.5;
	server_test_parted_large.count = 1;

	// with an event loop what is left of it waits for its window: without it, the end can have a place in the queue of
	// the connection, that depends on what the system took of the last write, and it counts as sent
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) server_test_parted_few.size += HTTP2_WINDOW_DEFAULT_SIZE;

	server_test_run (server);

	const unsigned int patience = TEST_WAIT_SECONDS * test_time_scale ();

	Http2TestClient client;
	http2_client_open (&client, server->port);

	const int size = SERVER_TEST_RENEW_DOWNLOAD_BUFFER;
	(void) setsockopt (client.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

	http2_client_start (&client, NULL, NULL, 0);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);

	http2_client_request (&client, 1, "GET", "/parted-few", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 1, TEST_WAIT_SECONDS), 1, NULL);
	(void) usleep ((useconds_t) (0.1 * server_test_renew_timeout () * 1000000.0));

	http2_client_request (&client, 3, "GET", "/parted", NULL, 0, true);
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 3, SERVER_TEST_RENEW_DOWNLOAD_WINDOW);
	test_check_unsigned_eq (test_wait_counter (&server_large_started, 2, TEST_WAIT_SECONDS), 2, NULL);

	if (cancels) http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	// with a thread for each connection the two sends wait for their send timeout one after the other
	test_check_unsigned_eq (test_wait_counter (&server_large_ended, 2, patience), 2, NULL);
	(void) usleep ((useconds_t) (0.5 * server_test_renew_timeout () * 1000000.0));

	// with an event loop the streams end after their handlers: the last one is counted a while later
	const unsigned int count = (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) ? 2 : 1;
	const double start = test_wait_now ();
	while (
		(CERVER_STATS_GET (server->http_cerver->n_failed_responses) < count)
		&& ((test_wait_now () - start) < patience)
	) {
		(void) usleep (10000);
	}
	(void) usleep ((useconds_t) (0.5 * server_test_renew_timeout () * 1000000.0));

	const u64 errors = server_test_stats (server).n_stream_errors;
	*n_failed = __atomic_load_n (&server->http_cerver->n_failed_responses, __ATOMIC_SEQ_CST);

	http2_client_close (&client);
	server_test_stop (server);

	return errors;

}

// the end that failed is the one of a response that failed, and it is counted as the other stream is; the one that its
// client canceled is not an error of the server
static void test_server_renew_pieces_end_failed (void) {

	u64 failed_responses = 0, canceled_responses = 0;
	const u64 failed = server_test_parted_end_errors (false, &failed_responses);
	const u64 canceled = server_test_parted_end_errors (true, &canceled_responses);

	(void) printf ("pieces, stream errors: %lu when the end failed, %lu when it was canceled; responses %lu, %lu\n",
		(unsigned long) failed, (unsigned long) canceled, (unsigned long) failed_responses, (unsigned long) canceled_responses);

	// with an event loop the time of a stream and the one of the output of its connection end it, and only the first
	// is an error of a stream: both responses failed in the two cases, with the one that was canceled before its end
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		test_check_unsigned_eq (failed_responses, 2, NULL);
		test_check_unsigned_eq (canceled_responses, 2, NULL);
	}

	else test_check_unsigned_eq (failed, canceled + 1, NULL);

}

// the time that its handler takes between two pieces, and before the end, is not the one of its client
static void test_server_renew_pieces_pause (void) {

	ServerTest *server = server_test_parted_create (true, SERVER_TEST_PARTED_MAX, 0);
	server_test_parted_large.count = 2;
	server_test_parted_large.pause = 1.3;
	server_test_parted_large.pause_end = 1.3;
	server_test_parted_large.trailers = true;
	server_test_run (server);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.sizes[0] = 2 * SERVER_TEST_PARTED_SIZE;
	server_test_parted_take (server->port, &take);

	test_check (take.whole > 0, "a stream whose handler takes more than a send timeout between its pieces was lost");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	server_test_stop (server);

}

#define SERVER_TEST_PARTED_BLOCKED				2

// a thread of the application sends the pieces, and all the ones of the pool are taken while a request waits: to end
// the stream would give no thread back, so it goes on past the most time of a response
static void test_server_renew_pieces_foreign (void) {

	ServerTest *server = server_test_parted_create (true, SERVER_TEST_PARTED_MAX, SERVER_TEST_PARTED_BLOCKED);
	server_test_parted_large.foreign = true;
	server_gate_reset ();
	server_test_run (server);

	Http2TestClient blocked[SERVER_TEST_PARTED_BLOCKED];
	for (unsigned int index = 0; index < SERVER_TEST_PARTED_BLOCKED; index++) {
		http2_client_open (&blocked[index], server->port);
		http2_client_start (&blocked[index], NULL, NULL, 0);
	}

	// the first one takes a thread before the stream; the second one, that waits or takes the last one, comes after it
	http2_client_request (&blocked[0], 1, "GET", "/block", NULL, 0, true);
	test_check_unsigned_eq (test_wait_counter (&server_blocked, 1, TEST_WAIT_SECONDS), 1, NULL);

	Http2TestClient other;
	http2_client_open (&other, server->port);
	http2_client_start (&other, NULL, NULL, 0);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.count = 1;
	take.other = &other;
	take.other_path = "/block";
	server_test_parted_take_blocked = &blocked[1];
	server_test_parted_take (server->port, &take);
	server_test_parted_take_blocked = NULL;

	test_check (take.whole > 3.0, "the stream that a thread of the application sends ended for a thread of the pool");
	test_check (take.answered <= 0, "no request waited for a thread of the pool: the test did not see its condition");
	test_check_unsigned_eq (__atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST), 0, NULL);

	test_check_int_eq (pthread_join (server_test_parted_thread, NULL), 0, NULL);

	server_gate_release ();

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TEST_PARTED_BLOCKED; index++) http2_client_close (&blocked[index]);

	server_test_stop (server);

}

// two streams of a connection, past the most time of a response, have two threads of a pool whose other ones are
// taken, and a request waits: one of the streams is ended. With a thread for each connection its frame can be cut, and
// then its connection ends too, and the other stream with it: that one fails, it does not wait forever, and its client
// does not take a part of it as all of it. When it ended between two frames, as always with an event loop, the other
// stream goes on, and arrives whole
static void test_server_renew_pieces_two (void) {

	ServerTest *server = server_test_parted_create (true, SERVER_TEST_PARTED_MAX, 2 + SERVER_TEST_PARTED_BLOCKED);
	server_gate_reset ();
	server_test_run (server);

	Http2TestClient blocked[SERVER_TEST_PARTED_BLOCKED];
	for (unsigned int index = 0; index < SERVER_TEST_PARTED_BLOCKED; index++) {
		http2_client_open (&blocked[index], server->port);
		http2_client_start (&blocked[index], NULL, NULL, 0);
		http2_client_request (&blocked[index], 1, "GET", "/block", NULL, 0, true);
	}

	test_check_unsigned_eq (
		test_wait_counter (&server_blocked, SERVER_TEST_PARTED_BLOCKED, TEST_WAIT_SECONDS), SERVER_TEST_PARTED_BLOCKED, NULL
	);

	Http2TestClient other;
	http2_client_open (&other, server->port);
	http2_client_start (&other, NULL, NULL, 0);

	ServerTestPartedTake take = server_test_parted_take_one ("/parted");
	take.count = 2;
	take.paths[1] = take.paths[0];
	take.sizes[1] = take.sizes[0];
	take.other = &other;
	take.other_path = "/json";
	take.running = 2;
	server_test_parted_take (server->port, &take);

	const double max = (double) SERVER_TEST_PARTED_MAX / SERVER_TEST_RENEW_TIMEOUT;

	test_check (take.failed >= (max - 0.1), "a stream ended before the most time of a response");
	test_check (take.answered > 0, "the request that waited for a thread was not answered");
	test_check_unsigned_eq (
		test_wait_counter (&server_large_ended, 2, TEST_WAIT_SECONDS), 2, "the handler of a stream did not end"
	);

	unsigned int whole = 0;
	for (unsigned int index = 0; index < take.count; index++) {
		const ServerTestRenewDownload *download = &server_test_renew_scanned.downloads[index];

		if (download->ended > 0) {
			test_check (download->data == take.sizes[index], "a part of a stream was ended as if it were all of it");
			whole += 1;
		}
	}

	const bool events = (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS);
	const unsigned int failed = __atomic_load_n (&server_large_failed, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (whole + failed, take.count, "a stream neither arrived whole nor failed");
	test_check (failed > 0, "none of the streams was ended for the request that waited");
	if (events) test_check_unsigned_eq (whole, 1, NULL);

	server_gate_release ();

	http2_client_close (&other);
	for (unsigned int index = 0; index < SERVER_TEST_PARTED_BLOCKED; index++) http2_client_close (&blocked[index]);

	server_test_stop (server);

}

// the cerver of a client that takes pieces stops: no piece is given more time, and the stop takes what it takes
// without the renewal. With an event loop the client takes them for longer, and there are more of them, to tell a stop
// that waits for it from the ones that do not
static double server_test_parted_stop_takes (const bool renewed) {

	const bool events = server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS;

	ServerTest *server = server_test_parted_create (renewed, 0, 0);
	if (events) server_test_parted_large.count = SERVER_TEST_PARTED_STOP_COUNT;
	server_test_run (server);

	Http2TestClient client;
	Http2TestResponse response;
	http2_client_open (&client, server->port);
	http2_client_start (&client, NULL, NULL, 0);

	server_test_renew_stops = server;
	server_test_renew_stops_at = 0.5;
	server_test_renew_stopped = 0;
	server_test_renew_stop_alive = false;

	ServerTestRenew renew = {
		0, 0, SERVER_TEST_HUGE_SIZE, true, 0, 0, 0, 0, SERVER_TEST_RENEW_SLOW_PIECE, events ? 10.0 : 4.5
	};
	server_test_renew_take (&client, &response, "/parted", &renew);

	server_test_renew_stops = NULL;

	(void) printf (
		"the stop of a cerver that sends pieces, %s, took %.2f send timeouts\n",
		renewed ? "with the renewal" : "without the renewal", server_test_renew_stopped / server_test_renew_timeout ()
	);

	test_check (
		(server_test_renew_stopped > 0) && server_test_renew_stop_alive, "the cerver did not stop during the pieces"
	);

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_check_fds (server);

	return server_test_renew_stopped;

}

static void test_server_renew_pieces_stop (void) {

	// with an event loop the same stop takes one of some times, with the renewal and without it: from 2.6 send timeouts
	// to 5.8. One that renews the pieces takes more than 10, all that its client takes
	if (server_test_handler_type == CERVER_HANDLER_TYPE_EVENTS) {
		test_check (
			server_test_parted_stop_takes (true) < (SERVER_TEST_PARTED_STOP_MOST * server_test_renew_timeout ()),
			"the stop of a cerver with event loops waited for the pieces of a client that takes them slowly"
		);
		return;
	}

	// the shortest of two without it gives the most that one with it can take, that is less than what a stop that
	// renews the pieces takes, and a long one is measured again
	const double first = server_test_parted_stop_takes (false);
	const double second = server_test_parted_stop_takes (false);
	const double most = ((first < second) ? first : second) + (1.1 * server_test_renew_timeout ());

	double with = server_test_parted_stop_takes (true);
	for (unsigned int index = 1; (with >= most) && (index < SERVER_TEST_PARTED_STOPS); index++) {
		with = server_test_parted_stop_takes (true);
	}

	test_check (
		with < most,
		"the stop of a cerver waited for the pieces of a client that takes them slowly"
	);

}

// less than a send timeout
#define SERVER_TEST_PARTED_TAIL_MAX				1000

// a response that fits in what its stream keeps, past the most time of a response, whose client opens its windows
// over the least rate, or never. With an event loop its handler already ended: no thread waits for the end of the
// pieces, that arrives whole; the one of a response that is not a stream ends with its time, as before
static void server_test_parted_check_tail (const char *path, const u32 opens, const bool whole) {

	ServerTest *server = server_test_parted_create (true, SERVER_TEST_PARTED_TAIL_MAX, 0);
	server_test_parted_large.size = SERVER_TEST_TAIL_SIZE / 2;
	server_test_parted_large.count = 2;
	server_test_run (server);

	Http2TestClient client;
	Http2TestResponse response;
	server_events_open_closed (&client, server->port);

	ServerTestRenewStreams streams = { 1, { opens, 0, 0 }, opens, NULL, 0, 0, 0 };
	server_test_renew_take_streams (&client, &response, path, &streams);

	const double ended = streams.ended / server_test_renew_timeout ();
	(void) printf (
		"tail %s, opens %u: %zu bytes, ended %d, reset %d, after %.2f send timeouts\n",
		path, opens, response.body_size, response.ended, response.reset, ended
	);

	if (whole) {
		test_check (response.ended && !response.reset, "the end of the pieces of a client that takes them was lost");
		test_check_unsigned_eq ((unsigned int) response.body_size, SERVER_TEST_TAIL_SIZE, NULL);
		test_check (ended > 1.5, "the pieces did not take more than a send timeout: they did not need a renewal");
	}

	else {
		test_check (response.reset, "what was left of a response whose time ended was not given up");
		test_check (ended >= 0.9, "what was left of a response ended before its send timeout");
		test_check (ended < 1.6, "what was left of a response was given the send timeout again");
	}

	http2_client_response_end (&response);
	http2_client_close (&client);

	server_test_stop (server);

}

static void test_server_renew_pieces_tail (void) {

	server_test_parted_check_tail ("/parted", SERVER_TEST_RENEW_TAIL_OPEN, true);
	server_test_parted_check_tail ("/parted", 0, false);
	server_test_parted_check_tail ("/tail", SERVER_TEST_RENEW_TAIL_OPEN, false);

}

// RENEW_TEST runs one of them alone, by the end of its name, to see each one in a run where another fails
#define SERVER_TEST_RENEW_PREFIX				"test_server_renew_"

// how many of them ran: with a RENEW_TEST or a RENEW_IO that name nothing there are none, and that is not a success
static unsigned int server_tests_renew_count = 0;

// each one starts the guard again: all of them, with the three models, take more than it
#define server_test_renew_run(test)																\
	do {																						\
		const char *only = getenv ("RENEW_TEST");												\
		if (!only || !strcmp (only, &(#test)[sizeof (SERVER_TEST_RENEW_PREFIX) - 1])) {			\
			server_tests_renew_count += 1;														\
			(void) alarm (SERVER_TEST_ALARM * test_time_scale ());								\
			test_run (test);																	\
		}																						\
	} while (0)

static void server_tests_renew (void) {

	server_test_renew_run (test_server_renew_whole);
	server_test_renew_run (test_server_renew_off);
	server_test_renew_run (test_server_renew_default);
	server_test_renew_run (test_server_renew_closed);
	server_test_renew_run (test_server_renew_closed_small);
	server_test_renew_run (test_server_renew_connection_closed);
	server_test_renew_run (test_server_renew_opened);
	server_test_renew_run (test_server_renew_opened_unread);
	server_test_renew_run (test_server_renew_part);
	server_test_renew_run (test_server_renew_max);
	server_test_renew_run (test_server_renew_opened_slow);
	server_test_renew_run (test_server_renew_opened_slow_chosen);
	server_test_renew_run (test_server_renew_opened_under);
	server_test_renew_run (test_server_renew_stop);
	server_test_renew_run (test_server_renew_stop_endless);
	server_test_renew_run (test_server_renew_tail);
	server_test_renew_run (test_server_renew_default_tail);
	server_test_renew_run (test_server_renew_tail_max);
	server_test_renew_run (test_server_renew_asked);
	server_test_renew_run (test_server_renew_short_waits);
	server_test_renew_run (test_server_renew_files);
	server_test_renew_run (test_server_renew_counted);
	server_test_renew_run (test_server_renew_whole_write);
	server_test_renew_run (test_server_renew_uncounted);
	server_test_renew_run (test_server_renew_part_late);
	server_test_renew_run (test_server_renew_downloads);
	server_test_renew_run (test_server_renew_downloads_three);
	server_test_renew_run (test_server_renew_downloads_six);
	server_test_renew_run (test_server_renew_downloads_queued);
	server_test_renew_run (test_server_renew_downloads_quit);
	server_test_renew_run (test_server_renew_behind);
	server_test_renew_run (test_server_renew_two);
	server_test_renew_run (test_server_renew_relief);
	server_test_renew_run (test_server_renew_pieces);
	server_test_renew_run (test_server_renew_pieces_default);
	server_test_renew_run (test_server_renew_pieces_max);
	server_test_renew_run (test_server_renew_pieces_waiting);
	server_test_renew_run (test_server_renew_pieces_pool);
	server_test_renew_run (test_server_renew_pieces_under);
	server_test_renew_run (test_server_renew_pieces_quit);
	server_test_renew_run (test_server_renew_pieces_behind);
	server_test_renew_run (test_server_renew_pieces_behind_short);
	server_test_renew_run (test_server_renew_pieces_socket);
	server_test_renew_run (test_server_renew_pieces_end);
	server_test_renew_run (test_server_renew_pieces_trailers);
	server_test_renew_run (test_server_renew_pieces_trailers_late);
	server_test_renew_run (test_server_renew_pieces_end_plain);
	server_test_renew_run (test_server_renew_pieces_end_full);
	server_test_renew_run (test_server_renew_pieces_end_chosen);
	server_test_renew_run (test_server_renew_pieces_end_wide);
	server_test_renew_run (test_server_renew_pieces_end_gone);
	server_test_renew_run (test_server_renew_pieces_end_failed);
	server_test_renew_run (test_server_renew_pieces_pause);
	server_test_renew_run (test_server_renew_pieces_foreign);
	server_test_renew_run (test_server_renew_pieces_two);
	server_test_renew_run (test_server_renew_pieces_stop);
	server_test_renew_run (test_server_renew_pieces_tail);
	server_test_renew_run (test_server_renew_control_ping);
	server_test_renew_run (test_server_renew_control_settings);
	server_test_renew_run (test_server_renew_control_windows);
	server_test_renew_run (test_server_renew_control_status);
	server_test_renew_run (test_server_renew_control_deferred);
	server_test_renew_run (test_server_renew_control_tunnel);
	server_test_renew_run (test_server_renew_control_tunnel_end);
	server_test_renew_run (test_server_renew_control_unread);
	server_test_renew_run (test_server_renew_control_unread_tunnel);
	server_test_renew_run (test_server_renew_control_unread_stop);
	server_test_renew_run (test_server_renew_control_unread_drain);
	server_test_renew_run (test_server_renew_control_loop_stop);

	// the guard of their group starts again for the tests that follow them
	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

}

static void server_tests_pressure_model (const CerverHandlerType handler_type, const unsigned int io_threads) {

	server_test_handler_type = handler_type;
	server_test_io_threads = io_threads;

	(void) printf ("%s - %u I/O threads\n", cerver_handler_type_to_string (handler_type), io_threads);

	// RENEW_ONLY runs only the tests of the renewal of the send deadline, to repeat them; RENEW_IO, only with that
	// number of I/O threads, 0 for a thread for each connection
	if (getenv ("RENEW_ONLY")) {
		const char *only = getenv ("RENEW_IO");
		if (!only || ((unsigned int) atoi (only) == io_threads)) server_tests_renew ();

		return;
	}

	test_run (test_server_pressure);
	test_run (test_server_pressure_kept);
	test_run (test_server_pressure_kept_open);
	test_run (test_server_pressure_kept_socket);
	test_run (test_server_pressure_window);
	test_run (test_server_pressure_window_late);
	test_run (test_server_pressure_window_behind);
	test_run (test_server_pressure_window_ended);
	test_run (test_server_pressure_window_closed);
	test_run (test_server_pressure_window_held);
	test_run (test_server_pressure_window_others);
	test_run (test_server_pressure_window_between);
	test_run (test_server_pressure_window_long);
	test_run (test_server_pressure_window_shares);
	test_run (test_server_pressure_window_leaves);
	test_run (test_server_pressure_window_twice);
	test_run (test_server_pressure_window_turns);
	test_run (test_server_pressure_far);
	test_run (test_server_pressure_pool);
	test_run (test_server_pressure_healthy);
	test_run (test_server_pressure_closed);
	test_run (test_server_pressure_first_wait);
	test_run (test_server_pressure_steady);
	test_run (test_server_pressure_steady_heavy);
	test_run (test_server_pressure_steady_apart);
	test_run (test_server_pressure_toggle);
	test_run (test_server_pressure_drip);
	test_run (test_server_pressure_drip_connection);
	test_run (test_server_pressure_drip_enough);
	test_run (test_server_pressure_drip_often);
	test_run (test_server_pressure_drip_often_enough);
	test_run (test_server_pressure_drip_paces);
	test_run (test_server_pressure_drip_paces_enough);
	test_run (test_server_pressure_drip_mixed);
	test_run (test_server_pressure_window_reader);
	test_run (test_server_pressure_pause);
	test_run (test_server_pressure_pause_stopped);
	test_run (test_server_pressure_pause_socket);
	test_run (test_server_pressure_shared);

	server_tests_renew ();

}

void http2_tests_pressure (void) {

	(void) printf ("Testing HTTP/2 pressure relief...\n");

	server_test_large = server_test_body (SERVER_TEST_LARGE_SIZE);

	// the handler keeps a fd for EMFILE from its first cerver until the process ends
	ServerTest *warm = server_test_start (NULL);
	server_test_end (warm);
	free (warm);

	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

	server_tests_pressure_model (CERVER_HANDLER_TYPE_THREADS, 0);
	server_tests_pressure_model (CERVER_HANDLER_TYPE_EVENTS, 1);
	server_tests_pressure_model (CERVER_HANDLER_TYPE_EVENTS, SERVER_TEST_IO_THREADS);

	(void) alarm (0);

	test_check (server_tests_renew_count > 0, "RENEW_TEST or RENEW_IO name no test of the renewal");

	free (server_test_large);
	server_test_large = NULL;

	(void) printf ("Done!\n");

}

#pragma endregion

#pragma region run

static void server_tests_events (void) {

	(void) printf ("Events only\n");

	server_test_handler_type = CERVER_HANDLER_TYPE_EVENTS;

	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

	test_run (test_server_events_preface);
	test_run (test_server_events_output);
	test_run (test_server_events_output_full);
	test_run (test_server_events_output_timeout);
	test_run (test_server_events_output_quiet);
	test_run (test_server_events_output_urgent);
	test_run (test_server_events_tunnel_timeout);
	test_run (test_server_drain_tunnel_closed);
	test_run (test_server_events_output_stuck);
	test_run (test_server_events_window_exact);
	test_run (test_server_events_window_writing);
	test_run (test_server_events_output_reset);
	test_run (test_server_events_busy_timeout);
	test_run (test_server_events_held_clients);
	test_run (test_server_events_queue_wait);
	test_run (test_server_events_queue_head);
	test_run (test_server_events_drain_output);
	test_run (test_server_events_drain_grace);
	test_run (test_server_events_queue_turn);
	test_run (test_server_events_shutdown_output);
	test_run (test_server_events_shutdown_seen);
	test_run (test_server_events_late_idle);
	test_run (test_server_events_late_body);
	test_run (test_server_events_late_pong);
	test_run (test_server_events_idle);
	test_run (test_server_events_evict);
	test_run (test_server_tail_evict);
	test_run (test_server_tail_evict_full);
	test_run (test_server_tail_evict_busy);
	test_run (test_server_events_pools);
	test_run (test_server_events_listeners);

	(void) alarm (0);

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

}

#pragma endregion

// the tests of a cerver that handles its connections with a model: a thread for each one, or event loops
static void server_tests_model (const CerverHandlerType handler_type, const unsigned int io_threads) {

	server_test_handler_type = handler_type;
	server_test_io_threads = io_threads;

	(void) printf ("%s - %u I/O threads\n", cerver_handler_type_to_string (handler_type), io_threads);

	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

	test_run (test_server_start);
	test_run (test_server_no_delay);
	test_run (test_server_requests);
	test_run (test_server_bodies);
	test_run (test_server_interleaved);
	test_run (test_server_response_flow);
	test_run (test_server_window_negative);
	test_run (test_server_pressure);
	test_run (test_server_pressure_kept);
	test_run (test_server_pressure_kept_open);
	test_run (test_server_pressure_kept_socket);
	test_run (test_server_pressure_window);
	test_run (test_server_pressure_window_late);
	test_run (test_server_pressure_window_behind);
	test_run (test_server_pressure_window_ended);
	test_run (test_server_pressure_window_closed);
	test_run (test_server_pressure_window_held);
	test_run (test_server_pressure_window_others);
	test_run (test_server_pressure_window_between);
	test_run (test_server_pressure_window_long);
	test_run (test_server_pressure_window_shares);
	test_run (test_server_pressure_window_leaves);
	test_run (test_server_pressure_window_twice);
	test_run (test_server_pressure_window_turns);
	test_run (test_server_pressure_far);
	test_run (test_server_pressure_pool);
	test_run (test_server_pressure_healthy);
	test_run (test_server_pressure_closed);
	test_run (test_server_pressure_first_wait);
	test_run (test_server_pressure_steady);
	test_run (test_server_pressure_steady_heavy);
	test_run (test_server_pressure_steady_apart);
	test_run (test_server_pressure_toggle);
	test_run (test_server_pressure_drip);
	test_run (test_server_pressure_drip_connection);
	test_run (test_server_pressure_drip_enough);
	test_run (test_server_pressure_drip_often);
	test_run (test_server_pressure_drip_often_enough);
	test_run (test_server_pressure_drip_paces);
	test_run (test_server_pressure_drip_paces_enough);
	test_run (test_server_pressure_drip_mixed);
	test_run (test_server_pressure_window_reader);
	test_run (test_server_pressure_pause);
	test_run (test_server_pressure_pause_stopped);
	test_run (test_server_pressure_pause_socket);
	test_run (test_server_pressure_shared);

	server_tests_renew ();
	test_run (test_server_request_flow);
	test_run (test_server_continuation);
	test_run (test_server_buffered);
	test_run (test_server_buffered_reset);
	test_run (test_server_buffered_complete);
	test_run (test_server_buffered_pieces);
	test_run (test_server_buffered_timeout);
	test_run (test_server_buffered_limit);
	test_run (test_server_block_timeout);
	test_run (test_server_block_no_timeout);
	test_run (test_server_block_times);
	test_run (test_server_reset_running);
	test_run (test_server_max_streams);
	test_run (test_server_limits);
	test_run (test_server_early_response);
	test_run (test_server_file_reset);
	test_run (test_server_file_sizes);
	test_run (test_server_file_changed);
	test_run (test_server_file_requests);
	test_run (test_server_malformed);
	test_run (test_server_connection_errors);
	test_run (test_server_control);
	test_run (test_server_defenses);
	test_run (test_server_shutdown);
	test_run (test_server_start_guards);
	test_run (test_server_queue);
	test_run (test_server_queue_reset);
	test_run (test_server_queue_limit);
	test_run (test_server_table_size);
	test_run (test_server_request_trailers);
	test_run (test_server_body_pieces);
	test_run (test_server_body_backpressure);
	test_run (test_server_body_interrupted);
	test_run (test_server_body_memory);
	test_run (test_server_body_padded);
	test_run (test_server_trailers_held);
	test_run (test_server_body_drain);
	test_run (test_server_queue_stop);
	test_run (test_server_body_pieces_http1);
	test_run (test_server_trailers);
	test_run (test_server_wide_headers);
	test_run (test_server_stream_aborted);
	test_run (test_server_limiter);
	test_run (test_server_limiter_streams);
	test_run (test_server_client_gone);
	test_run (test_server_tunnel_settings);
	test_run (test_server_tunnel_echo);
	test_run (test_server_tunnel_flow);
	test_run (test_server_tunnel_pings);
	test_run (test_server_tunnel_large_frames);
	test_run (test_server_tunnel_padded);
	test_run (test_server_tunnel_quiet);
	test_run (test_server_tunnel_output);
	test_run (test_server_tunnel_negative_window);
	test_run (test_server_tunnel_close);
	test_run (test_server_tunnel_reset);
	test_run (test_server_tunnel_late_reset);
	test_run (test_server_tunnel_one_write);
	test_run (test_server_tunnel_closed_connection);
	test_run (test_server_tunnel_sender);
	test_run (test_server_tunnel_fields);
	test_run (test_server_tunnel_last_messages);
	test_run (test_server_tunnel_bye);
	test_run (test_server_tunnel_last_answers);
	test_run (test_server_tunnel_last_reset);
	test_run (test_server_tunnel_refused);
	test_run (test_server_tunnel_peer_end);
	test_run (test_server_tunnel_early_end);
	test_run (test_server_tunnel_connection_end);
	test_run (test_server_order);
	test_run (test_server_order_closed_stream);
	test_run (test_server_order_small_serial);
	test_run (test_server_order_queue);
	test_run (test_server_order_tunnel);
	test_run (test_server_order_tunnel_rest);
	test_run (test_server_order_updates);

	test_run (test_server_drain_streams);
	test_run (test_server_drain_other_ping);
	test_run (test_server_drain_timeout);
	test_run (test_server_drain_single);
	test_run (test_server_drain_error);
	test_run (test_server_drain_reject_gone);
	test_run (test_server_drain_idle);
	test_run (test_server_drain_idle_slow);
	test_run (test_server_drain_idle_receives);
	test_run (test_server_drain_idle_unread);
	test_run (test_server_tail_stop);
	test_run (test_server_tail_goaway);
	test_run (test_server_tail_slow);
	test_run (test_server_tail_read);
	test_run (test_server_tail_unread);
	test_run (test_server_tail_error);
	test_run (test_server_tail_unread_stop);
	test_run (test_server_tail_limit);
	test_run (test_server_drain_tunnel);
	test_run (test_server_drain_tunnel_handler);
	test_run (test_server_drain_queue);
	test_run (test_server_drain_upload);
	test_run (test_server_drain_busy);
	test_run (test_server_drain_unread);
	test_run (test_server_drain_endless);
	test_run (test_server_response_interrupted);
	test_run (test_server_empty);
	test_run (test_server_encoded);
	test_run (test_server_heads);
	test_run (test_server_response_guards);
	test_run (test_server_response_cut);

	(void) alarm (0);

	server_test_handler_type = CERVER_HANDLER_TYPE_THREADS;
	server_test_io_threads = 0;

}

// what only the thread of a connection does: it refuses the requests that waited too long for their turn
static void server_tests_threads (void) {

	(void) printf ("Threads only\n");

	(void) alarm (SERVER_TEST_ALARM * test_time_scale ());

	test_run (test_server_place_before_socket);
	test_run (test_server_file_small);
	test_run (test_server_order_wakes);
	test_run (test_server_queue_timeout);
	test_run (test_server_queue_timeouts);
	test_run (test_server_tunnel_early_limit);
	test_run (test_server_tail_threads);

	(void) alarm (0);

}

void http2_tests_server (const char *part) {

	(void) printf ("Testing HTTP/2 server...\n");

	server_test_large = server_test_body (SERVER_TEST_LARGE_SIZE);

	// the handler keeps a fd for EMFILE from its first cerver until the process ends
	ServerTest *warm = server_test_start (NULL);
	server_test_end (warm);
	free (warm);

	test_run (test_server_uninitialized);

	if (!part) {
		server_tests_model (CERVER_HANDLER_TYPE_THREADS, 0);
		server_tests_threads ();

		server_tests_model (CERVER_HANDLER_TYPE_EVENTS, 1);
		server_tests_model (CERVER_HANDLER_TYPE_EVENTS, SERVER_TEST_IO_THREADS);
	}

	server_tests_events ();

	free (server_test_large);
	server_test_large = NULL;

	(void) printf ("Done!\n");

}

bool http2_tests_server_part (const char *part) {

	const ServerTestPart *found = NULL;
	for (size_t index = 0; index < (sizeof (server_test_parts) / sizeof (server_test_parts[0])); index++) {
		if (!strcmp (part, server_test_parts[index].name)) found = &server_test_parts[index];
	}

	if (!found) return false;

	(void) printf ("Testing HTTP/2 server, only %s...\n", found->name);

	server_test_port = found->port;
	server_test_large = server_test_body (SERVER_TEST_LARGE_SIZE);

	ServerTest *warm = server_test_start (NULL);
	server_test_end (warm);
	free (warm);

	server_tests_model (found->handler_type, found->io_threads);
	if (found->handler_type == CERVER_HANDLER_TYPE_THREADS) server_tests_threads ();

	free (server_test_large);
	server_test_large = NULL;

	const unsigned int ports = (unsigned int) (server_test_port - found->port);
	(void) printf ("Done, with %u ports!\n", ports);

	test_check (ports <= SERVER_TEST_PARTS_PORTS, "a part of the tests of the server used the ports of the next one");

	return true;

}
