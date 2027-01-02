/**
 * @file http/core/connection.h
 * @internal
 * @brief The HTTP connection of an event loop: its state machine, what it lends to its receive, the output that
 * its loop sends and the job that a thread of the pool runs for it. Never installed.
 */

#ifndef _CERVER_HTTP_CORE_CONNECTION_H_
#define _CERVER_HTTP_CORE_CONNECTION_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"
#include "cerver/events/internal.h"
#include "cerver/handler/handler.h"

#include "cerver/http/core/files.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/requests/body.h"

#ifdef __cplusplus
extern "C" {
#endif

struct Arena;
struct EventLoop;
struct HttpBodyReader;
struct _CerverTls;
struct _TlsConnection;

/** @internal @brief The bytes that the buffer of the pending bytes of a connection starts with. */
#define HTTP_CONNECTION_BUFFER_SIZE					(1 << 10)

/** @internal @brief The most bytes that a connection keeps of what follows a paused request. */
#define HTTP_CONNECTION_PENDING_MAX_SIZE			(1 << 16)

/** @internal @brief The largest buffer that a connection keeps while it waits idle, or a tunnel for its client. */
#define HTTP_CONNECTION_REST_SIZE					(1 << 12)

/**
 * @internal
 * @brief The bytes of its responses that a connection keeps to be sent before the thread of a pool that writes
 * them has to wait for its client: a handler that writes faster than its client reads does not fill the memory.
 */
#define HTTP_CONNECTION_OUTPUT_LIMIT				(1 << 20)

/**
 * @internal
 * @brief The smallest part of the output that is counted in the memory of the responses of its cerver: the smaller ones
 * are most of them, and they do not change it.
 */
#define HTTP_CONNECTION_OUTPUT_COUNTED				(1 << 14)

/** @internal @brief The files that the responses of a process keep open, of all its cervers: the next ones are opened each time that some of them is sent. */
#define HTTP_CONNECTION_OUTPUT_FILES				(1 << 10)

/** @internal @brief The part of the descriptors of the process that those files are at most: one of each of these. */
#define HTTP_CONNECTION_OUTPUT_FILES_PART			(1 << 2)

/** @internal @brief The same for the ones of the streams of one connection, so one client does not use the ones of all. */
#define HTTP_CONNECTION_OUTPUT_CARRIER_FILES		(1 << 6)

/** @internal @brief The bytes to be sent that a thread that waited for the client of its connection goes on with. */
#define HTTP_CONNECTION_OUTPUT_RESUME				(1 << 19)

/**
 * @internal
 * @brief The send timeouts that a thread waits for the client of a stream: the two that its loop gives it at most, and
 * one more, so its loop is always the one that decides.
 */
#define HTTP_CONNECTION_STREAM_WAIT_TIMEOUTS		3

/** @internal @brief The milliseconds between the two looks at who waits for the thread of a response that had its most time. */
#define HTTP_CONNECTION_RENEW_LOOK					1000

/**
 * @internal
 * @brief The requests of a pipeline that a loop handles in a row, with their responses sent together, before it
 * handles its other connections.
 */
#define HTTP_CONNECTION_PIPELINE_BATCH				(1 << 5)

/**
 * @internal
 * @brief The bytes of the part of the output that a loop starts for the responses of a pipeline: the ones that
 * follow are written in the same part while they fit, and leave in one send.
 */
#define HTTP_CONNECTION_OUTPUT_BATCH_SIZE			(1 << 14)

/** @internal @brief The first millisecond of a loop that can be a deadline: 0 is the one of no deadline. */
#define HTTP_CONNECTION_DEADLINE_FIRST				1

/** @internal @brief The milliseconds until a deferred response that expired before its handler left it is looked at again. */
#define HTTP_CONNECTION_DEFERRED_RETRY				1

/** @internal @brief The most bytes of a file that the loop gives to the socket of a connection each time. */
#define HTTP_CONNECTION_FILE_CHUNK					(1 << 20)

/** @internal @brief The error of an output whose file ended before the length that its head said. */
#define HTTP_CONNECTION_FILE_SHORT_ERROR			EIO

/** @internal @brief The milliseconds in a second, the timeouts of a connection are deadlines in milliseconds. */
#define HTTP_CONNECTION_MILLISECONDS_PER_SECOND		1000

/** @internal @brief The timeout of a poll () that only asks the state of a socket, without waiting. */
#define HTTP_CONNECTION_POLL_NOW					0

/**
 * @internal
 * @brief Where a connection of an event loop is. Only the thread of its loop changes it.
 */
typedef enum HttpConnectionState {

	/** @internal @brief Not in use. */
	HTTP_CONNECTION_STATE_NONE				= 0,
	/** @internal @brief The loop reads its request: its headers or its body, its receive tells which. */
	HTTP_CONNECTION_STATE_READ				= 1,
	/** @internal @brief A thread of the pool authorizes it before its body is read; the pool owns its request. */
	HTTP_CONNECTION_STATE_AUTH				= 2,
	/** @internal @brief Its job waits in the loop for a place in the pool. */
	HTTP_CONNECTION_STATE_PARKED			= 3,
	/** @internal @brief A thread of the pool handles its request; the pool owns its request, the loop sends what the thread writes. */
	HTTP_CONNECTION_STATE_DISPATCHED		= 4,
	/** @internal @brief The loop sends what is left of a response, and then does what follows it. */
	HTTP_CONNECTION_STATE_WRITE				= 5,
	/** @internal @brief Its writes were shut down, the loop reads what the client still sends before closing it. */
	HTTP_CONNECTION_STATE_CLOSING			= 6,
	/** @internal @brief It was kept after a request and its client has not sent the next one. */
	HTTP_CONNECTION_STATE_IDLE				= 7,
	/** @internal @brief It ended, and the backend of its loop still ends its operations: its socket is closed after them. */
	HTTP_CONNECTION_STATE_ENDING			= 8,
	/**
	 * @internal
	 * @brief It carries the streams of a connection of HTTP/2 and has no request of its own: it always reads, and
	 * each of its streams is a connection without a socket with its own state.
	 *
	 * @since 3.0b-22
	 */
	HTTP_CONNECTION_STATE_MULTIPLEXED		= 9,
	/**
	 * @internal
	 * @brief Its handshake of TLS is running: it has no request yet, and it only reads and sends the records of
	 * its handshake until it ends or its deadline passes.
	 *
	 * @since 3.0b-24
	 */
	HTTP_CONNECTION_STATE_HANDSHAKE			= 10,

	/**
	 * @internal
	 * @brief A stream of HTTP/2 whose handshake of WebSocket ended: its request was answered, and the stream is of its
	 * WebSocket, a source of the same loop, until it ends.
	 *
	 * @since 3.0b-25
	 */
	HTTP_CONNECTION_STATE_TUNNEL			= 11

} HttpConnectionState;

/**
 * @internal
 * @brief The protocol of the bytes of a connection, decided with its first ones.
 *
 * @since 3.0b-22
 */
typedef enum HttpConnectionProtocol {

	/** @internal @brief Nothing arrived yet, or only bytes that can be the start of the preface of HTTP/2. */
	HTTP_CONNECTION_PROTOCOL_UNDECIDED		= 0,
	/** @internal @brief HTTP/1.1: its bytes are the text of its requests. */
	HTTP_CONNECTION_PROTOCOL_HTTP1			= 1,
	/** @internal @brief HTTP/2: its bytes are frames. */
	HTTP_CONNECTION_PROTOCOL_HTTP2			= 2,

	/** @internal @brief A request of HTTP/3, that has no socket. */
	HTTP_CONNECTION_PROTOCOL_HTTP3			= 3

} HttpConnectionProtocol;

/** @internal @brief What a thread of the pool does for a connection. */
typedef enum HttpConnectionJob {

	/** @internal @brief Nothing. */
	HTTP_CONNECTION_JOB_NONE				= 0,
	/** @internal @brief The second part of its headers, before its body is read. */
	HTTP_CONNECTION_JOB_AUTHORIZE			= 1,
	/** @internal @brief Its complete request. */
	HTTP_CONNECTION_JOB_DISPATCH			= 2,
	/**
	 * @internal
	 * @brief The bytes of the body of a request that is saved to the disk (a multipart one), that its loop read:
	 * the thread parses them and writes its files, one job for each read.
	 */
	HTTP_CONNECTION_JOB_BODY				= 3

} HttpConnectionJob;

/** @internal @brief How the job of a connection ended, written by the thread that ran it before it gives it back. */
typedef enum HttpConnectionOutcome {

	/** @internal @brief The job has not ended. */
	HTTP_CONNECTION_OUTCOME_NONE			= 0,
	/** @internal @brief It was authorized: the loop reads its body. */
	HTTP_CONNECTION_OUTCOME_RESUME			= 1,
	/** @internal @brief It was not authorized and it was answered, or its client is gone: the loop closes it. */
	HTTP_CONNECTION_OUTCOME_REJECTED		= 2,
	/** @internal @brief The pool dropped the job without running it: the loop answers 503. */
	HTTP_CONNECTION_OUTCOME_DROPPED			= 3,
	/**
	 * @internal
	 * @brief Its request was handled: the loop sends what is left of its response, ends the request, and keeps or
	 * closes the connection.
	 */
	HTTP_CONNECTION_OUTCOME_ANSWERED		= 4,
	/**
	 * @internal
	 * @brief The loop ended its request and gave the connection to itself: its next request is the bytes that
	 * followed, in the next step of the loop.
	 */
	HTTP_CONNECTION_OUTCOME_KEPT			= 5,
	/**
	 * @internal
	 * @brief The verdict of its authentication, that its handler had deferred, was given: the loop runs again the
	 * step that waited for it (its authorization before its body, or its dispatch), where it ran.
	 */
	HTTP_CONNECTION_OUTCOME_AUTHENTICATED	= 6,
	/**
	 * @internal
	 * @brief A thread of a pool parsed the bytes of the body that the loop gave it: the loop goes on with what
	 * the parser said (HttpConnection::parse_result), like after it parses by itself.
	 */
	HTTP_CONNECTION_OUTCOME_PARSED			= 7,

	/**
	 * @internal
	 * @brief The response of the handshake of a tunnel was sent, and the loop gave the stream to itself: its WebSocket
	 * starts in the next step of the loop, never while the connection of the stream handles its frames.
	 */
	HTTP_CONNECTION_OUTCOME_TUNNEL			= 8

} HttpConnectionOutcome;

/** @internal @brief What the loop does with a connection once its output was sent. */
typedef enum HttpConnectionNext {

	/** @internal @brief Nothing. */
	HTTP_CONNECTION_NEXT_NONE				= 0,
	/** @internal @brief Close it: its request was complete. */
	HTTP_CONNECTION_NEXT_CLOSE				= 1,
	/** @internal @brief Close it after reading what the client still sends: its request was rejected. */
	HTTP_CONNECTION_NEXT_LINGER				= 2,
	/** @internal @brief Keep reading its request (a "100 Continue" was written). */
	HTTP_CONNECTION_NEXT_READ				= 3,
	/** @internal @brief Keep it for its next request: its complete request was answered. */
	HTTP_CONNECTION_NEXT_KEEP				= 4,
	/**
	 * @internal
	 * @brief Give the job of its request (HttpConnection::job) to its pool: the responses of the requests of
	 * its pipeline that the loop handled before it were written, and they leave first.
	 */
	HTTP_CONNECTION_NEXT_JOB				= 5

} HttpConnectionNext;

/**
 * @internal
 * @brief Where the deferred response of a request is. The handler defers it in the thread that runs it, and any
 * thread completes it, before or after the handler returned: each change is one atomic exchange.
 */
typedef enum HttpConnectionDeferred {

	/** @internal @brief The response is not deferred: its request ends when its handler returns. */
	HTTP_CONNECTION_DEFERRED_NONE			= 0,
	/** @internal @brief The handler deferred its response and it has not returned. */
	HTTP_CONNECTION_DEFERRED_ASKED			= 1,
	/** @internal @brief The handler returned: the request waits, without a thread, for who completes it. */
	HTTP_CONNECTION_DEFERRED_WAITING		= 2,
	/** @internal @brief The request was completed before its handler returned: it ends when it returns. */
	HTTP_CONNECTION_DEFERRED_COMPLETED		= 3,
	/**
	 * @internal
	 * @brief Nobody completed the request before its request timeout or the end of the drain: its loop answered its
	 * client and shut its socket down. The request and its memory are still of who completes it, who is told that
	 * it was late, and its connection ends then.
	 *
	 * @since 3.0b-14
	 */
	HTTP_CONNECTION_DEFERRED_ABANDONED		= 4

} HttpConnectionDeferred;

/**
 * @internal
 * @brief A buffer of bytes of a connection that grows up to a limit and keeps its memory between requests.
 */
typedef struct HttpConnectionBuffer {

	/** @internal @brief The bytes. */
	char *data;
	/** @internal @brief The bytes in use. */
	size_t length;
	/** @internal @brief The bytes that were already consumed from the start. */
	size_t offset;
	/** @internal @brief The bytes allocated. */
	size_t size;

} HttpConnectionBuffer;

struct HttpConnection;

/**
 * @internal
 * @brief What the bytes of a part of the output of a connection are.
 *
 * @since 3.0b-22
 */
typedef enum HttpConnectionOutputKind {

	/** @internal @brief Bytes that are sent as they are, followed by the ones of a file when the part has one. */
	HTTP_CONNECTION_OUTPUT_KIND_BYTES		= 0,
	/**
	 * @internal
	 * @brief The head of a response of a stream of HTTP/2 that is not encoded yet (http_connection_send_head ()):
	 * its loop encodes it when it leaves, in the order of the blocks of its connection.
	 */
	HTTP_CONNECTION_OUTPUT_KIND_HEAD		= 1

} HttpConnectionOutputKind;

/** @internal @brief The bytes before the fields of the head of a response of a stream: its status and its flags. */
#define HTTP_CONNECTION_HEAD_SIZE				(sizeof (u32) + sizeof (u8))

/** @internal @brief The bytes before the name and the value of each field of that head: their lengths. */
#define HTTP_CONNECTION_HEAD_FIELD_SIZE			(sizeof (u16) + sizeof (u32))

/** @internal @brief The flag of that head that ends its stream: no body follows it. */
#define HTTP_CONNECTION_HEAD_FLAG_END			0x01

/** @internal @brief The flag of that head that opens a tunnel: the one of a handshake of WebSocket. */
#define HTTP_CONNECTION_HEAD_FLAG_TUNNEL		0x02

/**
 * @internal
 * @brief A part of the output of a connection: bytes of a response, followed by the bytes of a file when it has
 * one. Its bytes are in the same memory, after it.
 *
 * The thread that writes a response creates it and gives it to the loop of its connection, that sends it and
 * releases it: only one thread uses it at a time.
 */
typedef struct HttpConnectionOutput {

	/** @internal @brief Its node in the queue of its loop, when a thread of a pool gives it. */
	EventNode node;

	/** @internal @brief The part that is sent after it. */
	struct HttpConnectionOutput *next;
	/** @internal @brief Its connection. */
	struct HttpConnection *connection;

	/** @internal @brief What its bytes are. */
	HttpConnectionOutputKind kind;

	/** @internal @brief The capacity of the memory that holds it, to give it back. */
	size_t capacity;
	/** @internal @brief Its bytes. */
	size_t length;
	/** @internal @brief The bytes that were sent. */
	size_t offset;

	/** @internal @brief The file whose bytes are sent after its own, that it owns; -1 without one. */
	int file;
	/** @internal @brief The same file when it is opened each time that some of it is sent, instead of #file; NULL when it is not. */
	HttpFile *closed_file;
	/** @internal @brief The position of the next byte of the file. */
	off_t file_offset;
	/** @internal @brief The bytes of the file that are left to send. */
	size_t file_length;

	/** @internal @brief Where its memory and its file are counted, NULL when they are not. */
	struct HttpOutputHeld *held;
	/** @internal @brief The bytes that it counted there, 0 for a small part. */
	size_t held_memory;
	/** @internal @brief It counted a file there, also when it closed it since then. */
	bool held_file;
	/** @internal @brief The connection that carries its stream, that counts the same bytes and files; NULL without one. */
	struct HttpConnection *held_carrier;

	/** @internal @brief Its file is the payload of a frame of a carrier, that counts the ones that it holds. */
	bool framed;

	/** @internal @brief The part that owns the file of the frame, NULL when the file is its own. */
	struct HttpConnectionOutput *source;
	/** @internal @brief The frames that send a range of its file, only used by its loop: it stays until they end. */
	size_t frames;

} HttpConnectionOutput;

/**
 * @internal
 * @brief What a connection does with what carries its bytes: the one of HTTP/1.1 reads, sends and closes its
 * socket. Every use of the socket of a connection goes through its transport, so a connection that has none (a
 * stream of HTTP/2, whose bytes are frames of the connection that has the socket) handles its request with the
 * same states. Its methods are called by the loop of the connection, except HttpConnectionTransport::execute,
 * called by who owns the request, and HttpConnectionTransport::client_state, called by its handler.
 *
 * @since 3.0b-22
 */
typedef struct HttpConnectionTransport {

	/** @internal @brief Asks for more bytes of the request, until a deadline; returns 0 on success, 1 when the connection ended. */
	unsigned int (*read_ask) (struct HttpConnection *connection, const u64 deadline);

	/** @internal @brief Gives bytes of the request to its receive, as http_receive_execute () does; returns a value of HttpReceiveParse. */
	unsigned int (*execute) (
		struct HttpConnection *connection, const char *bytes, const size_t length, size_t *parsed
	);

	/** @internal @brief Sends what the output of the connection has; returns false when the send failed and the connection can have ended. */
	bool (*output_send) (struct HttpConnection *connection);

	/** @internal @brief The response of the request was sent whole: the connection is kept for another request, lingers or closes. */
	void (*proceed) (struct HttpConnection *connection, const HttpConnectionNext next);

	/**
	 * @internal
	 * @brief A deferred request that nobody completed in time: its client is answered with a status when the loop
	 * holds its output (nothing was written of its response), and is cut either way. The request is still of
	 * who completes it.
	 */
	void (*abandon) (struct HttpConnection *connection, const CerverHttpStatus status, const bool claimed);

	/** @internal @brief Leaves its loop: its place is free and its bytes are not handled anymore. */
	void (*leave) (struct HttpConnection *connection);

	/** @internal @brief Whether its client is still there, for the handler that asks. */
	CerverHttpClientState (*client_state) (struct HttpConnection *connection);

	/**
	 * @internal
	 * @brief A read of its socket completed: its bytes, 0 when its client ended, or its negative errno. NULL in a
	 * transport without a socket.
	 *
	 * @since 3.0b-24
	 */
	void (*received) (struct HttpConnection *connection, const char *bytes, const int received);

	/**
	 * @internal
	 * @brief A send of its socket completed: the bytes that it took, or its negative errno. NULL in a transport
	 * without a socket.
	 *
	 * @since 3.0b-24
	 */
	void (*output_sent) (struct HttpConnection *connection, const int result);

	/**
	 * @internal
	 * @brief Its socket can be written again, or the negative errno of the wait. NULL in a transport without a
	 * socket.
	 *
	 * @since 3.0b-24
	 */
	void (*output_writable) (struct HttpConnection *connection, const int result);

	/**
	 * @internal
	 * @brief Before the writes of its socket are shut down: what the transport says last, without waiting.
	 *
	 * @since 3.0b-24
	 */
	void (*shutdown) (struct HttpConnection *connection);

} HttpConnectionTransport;

/**
 * @internal
 * @brief What the node of a connection with TLS finishes when the connection ended while the node was in the
 * queue of its loop, where a node can not be taken out.
 *
 * @since 3.0b-24
 */
typedef enum HttpConnectionSecureEnd {

	/** @internal @brief Nothing waits for the node. */
	HTTP_CONNECTION_SECURE_END_NONE			= 0,
	/** @internal @brief http_connection_finalize () waits: the connection is dropped and recycled. */
	HTTP_CONNECTION_SECURE_END_FINALIZE		= 1,
	/** @internal @brief An upgrade waits: its socket is of its WebSocket now, the connection is only recycled. */
	HTTP_CONNECTION_SECURE_END_RECYCLE		= 2

} HttpConnectionSecureEnd;

/**
 * @internal
 * @brief What the transport of TLS keeps of a connection, see http_connection_secure_start ().
 *
 * Only the loop of the connection uses its TLS: a thread of a pool writes its response to the output of the
 * connection, as without TLS, and the loop encrypts it. What was encrypted is always the start of what the output
 * has left, so the place of the next byte to encrypt is found from the head of the output.
 *
 * @since 3.0b-24
 */
typedef struct HttpConnectionSecure {

	/** @internal @brief The node of the loop that gives the plaintext that its TLS held (#EVENT_NODE_TYPE_SECURE). */
	EventNode node;
	/** @internal @brief The node is in the queue of the loop: the connection is not recycled before it runs. */
	bool queued;
	/** @internal @brief What the node finishes when the connection ended while it was queued. */
	HttpConnectionSecureEnd ending;

	/** @internal @brief A read was asked for while its plaintext was given to it: its socket is asked at the end. */
	bool read_wanted;
	/** @internal @brief The last read of its socket gave bytes: a request that is being read has more time. */
	bool fed;

	/** @internal @brief The plaintext bytes of its output that were encrypted and not counted as sent yet. */
	size_t cipher_unsent;
	/** @internal @brief Parts of its output are being sent: the output is flushed when the last one left. */
	bool flushing;
	/** @internal @brief The sends that completed in a row since its loop went on with its other connections. */
	unsigned int sends;

	/** @internal @brief The bytes of the close_notify that follows its last response: when no more than them wait in its TLS, the response left whole. */
	size_t close_size;

	/** @internal @brief No response is half sent: a close_notify would not hide a truncation. */
	bool whole;
	/** @internal @brief Its session failed: only its alert is left to send, nothing is answered. */
	bool failed;
	/** @internal @brief Its handshake chose HTTP/2 and the preface of its client did not arrive whole yet. */
	bool preface;
	/** @internal @brief Its client ended its session while a send was in the backend: it is answered after it. */
	bool peer_closed;

	/**
	 * @internal
	 * @brief The errno of a send that failed with nothing but what its session wrote by itself (the tickets after its
	 * handshake, the answer to a key update) and without a response: its client can have left after it sent a
	 * request, that the connection still reads. Nothing more is sent, and its first response fails with it.
	 */
	int write_error;

	/** @internal @brief When its handshake ends, in the milliseconds of the loop, from its accept. */
	u64 handshake_deadline;

	/**
	 * @internal
	 * @brief The name that its client asked for (SNI), NULL without one: a copy, that the threads that handle its
	 * requests read without its session.
	 */
	char *server_name;

	/** @internal @brief How many of the first plaintext bytes of its client were early data (0-RTT), 0 without it. */
	size_t early_size;
	/** @internal @brief The plaintext bytes that were parsed as HTTP/1.1, and how many of them were before its request. */
	u64 parsed;
	u64 request_start;

} HttpConnectionSecure;

/**
 * @internal
 * @brief What the threads and the loop say to each other about a body that is taken by pieces.
 *
 * @since 3.0b-36
 */
typedef enum HttpConnectionBodyFlag {

	/** @internal @brief No piece is given until it is resumed. */
	HTTP_CONNECTION_BODY_PAUSED			= 1 << 0,
	/**
	 * @internal
	 * @brief Its node is in the queue of the loop, or about to be: nothing is given, and its request does not end, until
	 * the loop takes it.
	 */
	HTTP_CONNECTION_BODY_GIVEN			= 1 << 1,
	/** @internal @brief It was started: only from then a thread that resumes it gives its node. */
	HTTP_CONNECTION_BODY_STARTED		= 1 << 2,
	/**
	 * @internal
	 * @brief A method or a thread takes it, and what the loop needs for that is already written: its handler, its data
	 * and its reader are not read before.
	 */
	HTTP_CONNECTION_BODY_TAKEN			= 1 << 3,
	/** @internal @brief Its handler runs or ran, and it did not end: it is not paused, resumed nor read out of that. */
	HTTP_CONNECTION_BODY_PREPARED		= 1 << 4

} HttpConnectionBodyFlag;

/**
 * @internal
 * @brief The body of a request whose handler takes it by pieces (HttpReceive::body_streaming).
 *
 * The loop goes on reading while the request is of its handler, or of who completes it: it is the only one that uses
 * the parser and the bytes of the connection until the request ends, and the other threads only pause and resume it.
 * What follows the handler of a deferred request runs in the loop too, once its node arrives: the thread that
 * completes it never touches the receive while the loop can be giving a piece.
 *
 * @since 3.0b-36
 */
typedef struct HttpConnectionBody {

	/** @internal @brief Its node in the queue of the loop, when another thread starts it or resumes it. */
	EventNode node;
	/**
	 * @internal
	 * @brief A combination of HttpConnectionBodyFlag. Atomic, and one word: a thread that resumes the body gives its node
	 * in the same exchange, so the loop never goes on, nor ends the request, while that thread still uses the connection.
	 */
	unsigned int flags;

	/** @internal @brief It arrived whole and valid: its connection can be kept. Atomic: the thread that writes the response reads it. */
	bool whole;

	/** @internal @brief The loop gives it: its handler returned, or a thread reads it. Of the loop. */
	bool started;
	/** @internal @brief Its last event was given, nothing else is. Of the loop. */
	bool finished;
	/** @internal @brief Its parser took everything that arrived and the body goes on: its client is read. Of the loop. */
	bool starved;
	/** @internal @brief The request ends when the loop takes its node. Of the loop. */
	bool ending;

	/**
	 * @internal
	 * @brief The request was completed without what follows its handler, that the loop runs when it takes the node of
	 * the connection. Of who completes it, then of the loop.
	 */
	bool ends;

	/** @internal @brief Who takes it, set in the thread of the handler before the loop starts it. */
	CerverHttpBodyHandler handler;
	void *data;
	/** @internal @brief What a thread that waits for its bytes reads from (http/core/body.h), NULL without one. */
	struct HttpBodyReader *reader;

	/** @internal @brief The bytes of the body that arrived. */
	size_t received;
	/** @internal @brief The milliseconds that it can go without moving, 0 for no limit. */
	u64 timeout;
	/** @internal @brief When something of the request moved for the last time. Of the loop. */
	u64 moved;

} HttpConnectionBody;

/**
 * @internal
 * @brief Called once by the loop of a deferred request with what who completes it asked to be told.
 *
 * It runs at the end of a step of the loop, never inside the send or the failure that it is about: it can write,
 * abort and complete the request.
 *
 * @param[in,out] http_receive the receive of the request
 * @param[in] data what was passed with the method
 * @since 3.0b-43
 */
typedef void (*HttpConnectionTold) (HttpReceive *http_receive, void *data);

/**
 * @internal
 * @brief What who completes a deferred request asked to be told, only of the loop.
 *
 * @since 3.0b-43
 */
typedef struct HttpConnectionWatch {

	/** @internal @brief Called when the output has #low bytes or less, NULL without one. */
	HttpConnectionTold on_low;
	void *low_data;
	size_t low;

	/** @internal @brief Called when nothing else can be sent to the client, NULL without one. */
	CerverHttpClientGone on_gone;
	void *gone_data;

} HttpConnectionWatch;

/**
 * @internal
 * @brief What a client took of a response since its send timeout started, to give it again, see
 * cerver_http_set_send_progress ().
 * Of the loop of its connection, but for #applies, that its thread reads too.
 */
typedef struct HttpConnectionRenew {

	/** @internal @brief Nobody chose the send timeout of the response, and the cerver gives it again. */
	bool applies;
	/** @internal @brief The count started: #taken, #left and #given are known. */
	bool counts;

	/** @internal @brief The milliseconds of the loop of its first wait, 0 before it. */
	u64 started;
	/** @internal @brief What the client had confirmed of its whole connection when the count started, and what had left the stream. */
	u64 taken;
	u64 left;
	/** @internal @brief The milliseconds of waiting that the count is for. */
	u64 given;
	/** @internal @brief Its most time passed and a request waited for its thread: it is looked at again before it ends. */
	bool waited;

	/** @internal @brief Of a connection: what its client confirmed, when its loop asked, so each step asks once. */
	u64 asked;
	u64 confirmed;
	bool known;

} HttpConnectionRenew;

/**
 * @internal
 * @brief A connection of an event loop with the request that it is receiving.
 *
 * Its loop owns the connection and its socket: only the loop reads, sends and closes. The thread of a pool that
 * runs its job (the states #HTTP_CONNECTION_STATE_AUTH and #HTTP_CONNECTION_STATE_DISPATCHED) owns its request
 * (HttpConnection::receive, its arena, its pending bytes): the loop does not use them until the thread gives the
 * connection back through the queue of the loop. What the thread writes of a response goes to the loop through
 * the same queue, as parts of its output, and the loop sends them while the handler runs.
 *
 * A connection handles one request at a time, and a request ends when its response was sent: then the loop logs
 * it, releases its data and, when the cerver keeps the connection (HttpReceive::keep_alive), starts the next one
 * with the bytes that followed it (a pipelined request) or waits for it in #HTTP_CONNECTION_STATE_IDLE.
 *
 * The requests of a pipeline that the loop handles by itself (the ones of the pool of the event loops) are the
 * exception: each one ends when its response is written, the loop goes on with the next one, and their responses
 * leave in one send. A send that fails then is counted once, in the request that the connection has at that time.
 */
struct HttpConnection {

	/** @internal @brief The loop of the connection. */
	struct EventLoop *loop;

	/** @internal @brief Where the connection is. */
	HttpConnectionState state;

	/** @internal @brief Its socket in the backend of its loop. */
	EventHandle handle;

	/** @internal @brief Its timer in the wheel of the loop. */
	EventTimer timer;
	/** @internal @brief The deadline that applies now, in the milliseconds of the loop; its timer can be armed earlier. */
	u64 deadline;
	/**
	 * @internal
	 * @brief Its loop read bytes of its client since it waits for its first request, or for its next one: without
	 * them, a wait that ended with bytes in the socket is late because of the loop, not of the client.
	 *
	 * @since 3.0b-48
	 */
	bool heard;
	/**
	 * @internal
	 * @brief Its time ended while its first bytes waited for its loop: with them, its deadlines start again, once.
	 *
	 * @since 3.0b-48
	 */
	bool late;
	/** @internal @brief The deadline of its request and of its headers, from the start of the request. */
	u64 request_deadline;
	/** @internal @brief The deadline of its headers. */
	u64 headers_deadline;
	/**
	 * @internal
	 * @brief The milliseconds of the loop when its request started: the request timeout of its endpoint counts from
	 * there.
	 *
	 * @since 3.0b-14
	 */
	u64 request_started;

	/** @internal @brief The connection of the cerver: its socket, its address and its stats. */
	Connection *peer;

	/**
	 * @internal
	 * @brief What it does with what carries its bytes, never NULL: the transport of a socket, until it is another.
	 *
	 * @since 3.0b-22
	 */
	const HttpConnectionTransport *transport;

	/**
	 * @internal
	 * @brief Its TLS, NULL for a connection in the clear; released with the memory of the connection, after the
	 * backend ended its operations: a send can have a block of its output until then.
	 *
	 * @since 3.0b-24
	 */
	struct _TlsConnection *tls;
	/**
	 * @internal
	 * @brief What the transport of TLS keeps, used only with #tls.
	 *
	 * @since 3.0b-24
	 */
	HttpConnectionSecure secure;

	/**
	 * @internal
	 * @brief The protocol of its bytes, and what it received of the preface of HTTP/2 while it is not decided.
	 *
	 * @since 3.0b-22
	 */
	HttpConnectionProtocol protocol;
	Http2Preface preface;

	/**
	 * @internal
	 * @brief Of a connection that carries streams (#HTTP_CONNECTION_STATE_MULTIPLEXED): its connection of HTTP/2,
	 * that only its loop uses. NULL in any other.
	 *
	 * @since 3.0b-22
	 */
	struct Http2Connection *http2;

	/**
	 * @internal
	 * @brief Of a stream: the connection that has its socket, and what it is in it. NULL in a connection with a
	 * socket.
	 *
	 * @since 3.0b-22
	 */
	struct HttpConnection *carrier;
	struct Http2Stream *stream;

	/**
	 * @internal
	 * @brief Of a connection that carries the requests of HTTP/3, without a socket: its session. Of one of its
	 * requests: what it is in it, with #carrier and without #stream. NULL in any other.
	 */
	struct Http3Session *http3;
	struct Http3Request *http3_request;

	/**
	 * @internal
	 * @brief Of a stream: its client reset it. Atomic: its loop sets it, the handler that asks for its client
	 * reads it.
	 *
	 * @since 3.0b-22
	 */
	bool client_left;

	/**
	 * @internal
	 * @brief Of a connection that carries streams and ended: the backend of its loop still ends its operations.
	 * It is released once it did and none of its streams is left.
	 *
	 * @since 3.0b-22
	 */
	bool stop_waits;

	/**
	 * @internal
	 * @brief It is in the ones of its loop that have something to settle, and the one after it: a connection that
	 * carries streams (that can send, that sent everything or that ended), or one with something to tell
	 * (HttpConnection::watch).
	 *
	 * @since 3.0b-22
	 */
	bool settling;
	struct HttpConnection *settling_next;

	/** @internal @brief The cerver receive that its receive and the WebSocket use, never deleted by itself. */
	CerverReceive cerver_receive;

	/** @internal @brief Its receive, used by all its requests. */
	HttpReceive receive;

	/** @internal @brief The arena of the data of its request. */
	struct Arena *arena;
	/** @internal @brief The buffer of the head of a request that does not arrive in one piece. */
	String *head_buffer;

	/** @internal @brief The bytes that followed a paused request in the buffer of the backend. */
	HttpConnectionBuffer pending;

	/**
	 * @internal
	 * @brief Of a stream: its client ended it after the bytes that #pending has, or that were given to its
	 * receive. Of who owns its request, like #pending.
	 *
	 * @since 3.0b-22
	 */
	bool pending_ended;

	/**
	 * @internal
	 * @brief Of a stream: the bytes of the body of its request that arrived while its loop could not give them
	 * to its receive (a thread authorizes it or parses its body, or it waits for a place), and whether its client
	 * ended the stream after them. Only of its loop, that exchanges them with #pending when the request is its
	 * own again.
	 *
	 * @since 3.0b-22
	 */
	HttpConnectionBuffer incoming;
	bool incoming_ended;

	/**
	 * @internal
	 * @brief The body of its request, when its handler takes it by pieces.
	 *
	 * @since 3.0b-36
	 */
	HttpConnectionBody body;

	/**
	 * @internal
	 * @brief What who completes its deferred request asked to be told.
	 *
	 * @since 3.0b-43
	 */
	HttpConnectionWatch watch;
	/**
	 * @internal
	 * @brief The time of its deferred request is the one that it can go without sending anything, as the one of a
	 * request whose body is taken by pieces (http_connection_defer_progress ()). Of the loop.
	 *
	 * @since 3.0b-43
	 */
	bool progress;

	/** @internal @brief The first part of its output that has bytes to send; of its loop. */
	HttpConnectionOutput *output_head;
	/** @internal @brief The last part of its output. */
	HttpConnectionOutput *output_tail;
	/** @internal @brief The bytes of its responses that were written and not sent; atomic: the thread that writes adds, its loop takes. */
	size_t output_queued;
	/** @internal @brief The bytes of the large parts of the output of its streams, when it carries them; atomic, like #output_queued. */
	size_t output_held;
	/** @internal @brief The files that the output of its streams keeps open; atomic, like #output_held. */
	size_t output_held_files;
	/** @internal @brief The frames of its output whose payload is a file, each one with a descriptor of its own; atomic. */
	size_t output_files;
	/** @internal @brief A send failed, nothing more is sent and the connection ends; atomic: its loop sets it, the thread that writes reads it. */
	bool output_failed;
	/**
	 * @internal
	 * @brief The relief of its pool ended its response, that its client does not read: its socket is reset, so the kernel
	 * keeps nothing of it. Atomic: the thread that waited sets it before #output_failed. Never of a stream.
	 */
	bool output_relieved;
	/**
	 * @internal
	 * @brief Who writes the response of its request: nobody yet, its handler or who completes it, or its loop, that
	 * answers a deferred request that nobody completed. Atomic: the first one that writes takes it.
	 *
	 * @since 3.0b-14
	 */
	unsigned int output_owner;
	/** @internal @brief The errno of the send that failed; atomic, like #output_failed. */
	int output_error;
	/**
	 * @internal
	 * @brief The milliseconds that the sends of the response of its request still have: the send timeout when the
	 * request starts, less the time that its output has waited for its client since then.
	 */
	u64 output_budget;
	/** @internal @brief The whole send timeout of the response of its request, the one of its endpoint when it has one: a stream whose response moves gets it again. */
	u64 send_timeout;
	/** @internal @brief The milliseconds of the loop when its output started to wait for its client, while #output_waits. */
	u64 output_since;
	/** @internal @brief Its output waits for its client: that time is taken from #output_budget when it is sent. */
	bool output_waits;
	/** @internal @brief What gives the response its send timeout again. */
	HttpConnectionRenew output_renew;
	/** @internal @brief Its response is sent by pieces, and the thread that waits is one of its pool. Atomic, its thread writes them. */
	bool output_pieces;
	bool output_pooled;
	/** @internal @brief The times that its loop gave its response more time: the thread that waits counts its own again. Atomic. */
	u32 output_renewed;
	/** @internal @brief A thread waits for its client to take what it wrote (http_connection_output_wait ()). Atomic. */
	bool output_thread;
	/**
	 * @internal
	 * @brief The bytes of its output that its client took since its request started: a response that fails
	 * after some of them failed in the response stage, one that fails without any, in the stage of its handler.
	 * Atomic: its loop adds, the thread that owns its request reads.
	 */
	size_t output_sent;
	/**
	 * @internal
	 * @brief When its thread wrote the first part of its response that could wait for its client, see http_pressure_now (),
	 * 0 before it. Atomic, as a response that is given to another thread is written by it.
	 */
	u64 output_began;
	/** @internal @brief Of a connection of HTTP/3: the round trip to its client in microseconds, 0 until it is measured. Atomic: its loop writes it. */
	u64 output_round_trip;
	/** @internal @brief What was left of the responses before when its request started, that #output_sent counts as it leaves. */
	size_t output_before;
	/** @internal @brief Of a connection that carries streams: what its client took of all of them. */
	HttpPressureCarrier output_pressure;
	/** @internal @brief Of a stream: the bytes of its body that left it, of its loop, and where they are between the ones of the others, in HTTP/2: atomic, NULL until the first ones. */
	u64 output_body;
	HttpPressurePlaces *output_places;
	/** @internal @brief Of a stream of HTTP/3: the ones that its client confirmed. Atomic: its loop writes it. */
	u64 output_arrived;
	/**
	 * @internal
	 * @brief Of a stream: the window that its output waits for, a value of HttpPressureWindow. Atomic: its loop writes it,
	 * the thread that waits for its client reads it.
	 */
	unsigned int output_window;
	/**
	 * @internal
	 * @brief What its client had taken, or let its cerver send, when it was seen to move last, and the milliseconds of
	 * the loop of that look: 0 while nothing waits for it. Only for a loop that cuts its connections.
	 */
	u64 cut_taken;
	u64 cut_since;
	/** @internal @brief What follows when the output was sent, in #HTTP_CONNECTION_STATE_WRITE. */
	HttpConnectionNext next;
	/**
	 * @internal
	 * @brief The requests of a pipeline that its loop handled in a row in this step, up to
	 * #HTTP_CONNECTION_PIPELINE_BATCH: their responses wait in its output and leave together.
	 */
	unsigned int batch;

	/** @internal @brief The bytes that were read from a connection that is closing. */
	size_t drained;

	/** @internal @brief The job that the pool runs, or that waits for a place while it is parked. */
	HttpConnectionJob job;
	/** @internal @brief How the job ended. */
	HttpConnectionOutcome outcome;
	/**
	 * @internal
	 * @brief What the parser said of the bytes that a thread of a pool parsed (#HTTP_CONNECTION_JOB_BODY), a value
	 * of HttpReceiveParse.
	 */
	unsigned int parse_result;
	/** @internal @brief The bytes that the parser read in that job. */
	size_t parsed;

	/**
	 * @internal
	 * @brief The pool that runs its job, the one of the endpoint of its request (http/core/pool.h); NULL for a
	 * cerver without pools. It is chosen each time that a job is submitted.
	 */
	struct HttpPool *pool;
	/** @internal @brief The lane of its loop for that pool, the position of the pool in its cerver. */
	unsigned int lane;

	/** @internal @brief The connection is in the parked ones of its lane. */
	bool parked;
	/** @internal @brief When its job started to wait for a place in its pool, in the milliseconds of its loop. */
	u64 parked_since;

	/** @internal @brief Its node in the queue of its loop, when the thread that ran its job gives it back. */
	EventNode node;

	/**
	 * @internal
	 * @brief Whether the handler of its request deferred its response, a HttpConnectionDeferred. Atomic: the
	 * thread that runs the handler and the one that completes the request change it.
	 */
	unsigned int deferred;
	/**
	 * @internal
	 * @brief Its node in the queue of its loop when a thread of a pool tells that its handler deferred its
	 * response: #node gives the connection back when it is completed.
	 */
	EventNode deferred_node;
	/**
	 * @internal
	 * @brief The deadline of a request whose response is deferred, the one of its request, in the milliseconds of
	 * the loop; 0 without one. Of its loop.
	 */
	u64 deferred_deadline;
	/**
	 * @internal
	 * @brief The deadline of a request that waits in the queue of an external pool for a thread that takes it, in
	 * the milliseconds of the loop; 0 without one. Of its loop.
	 */
	u64 external_deadline;
	/** @internal @brief The request waits in the queue of an external pool. With the mutex of the queue, like its links. */
	bool external_queued;
	/** @internal @brief The request before it in that queue. */
	struct HttpConnection *external_prev;
	/** @internal @brief The request after it in that queue. */
	struct HttpConnection *external_next;

	/** @internal @brief Its loop counted it as a connection with a deferred response. Atomic, like #deferred. */
	bool deferred_counted;

	/** @internal @brief The next connection of the list where it is: the parked ones or the recycled ones. */
	struct HttpConnection *list_next;
	/** @internal @brief Its turn for a place in a pool, when it does not share the one of its connection of HTTP/2. */
	EventTurn turn;
	/** @internal @brief The turn where its job is counted while a pool has it, NULL without one. */
	EventTurn *job_turn;

	/** @internal @brief The connection is one of the ones that its loop owns. */
	bool attached;
	/** @internal @brief The next connection that its loop owns. */
	struct HttpConnection *active_next;
	/** @internal @brief The previous connection that its loop owns. */
	struct HttpConnection *active_previous;

	/** @internal @brief The connection is in the idle ones of its loop. */
	bool idle;
	/** @internal @brief The connection that became idle after it. */
	struct HttpConnection *idle_next;
	/** @internal @brief The connection that became idle before it. */
	struct HttpConnection *idle_previous;
	/** @internal @brief It ends and waits for its client to read: it is in that list of its loop, with the links of the idle ones. */
	bool tail;

};

/** @internal @brief A connection of an event loop, see struct HttpConnection. */
typedef struct HttpConnection HttpConnection;

/**
 * @internal
 * @brief The connection of a node of the queue of a loop.
 *
 * @param[in] node a node of type #EVENT_NODE_TYPE_CONNECTION
 * @return its connection
 */
static inline HttpConnection *http_connection_of_node (EventNode *node) {

	return (HttpConnection *) (void *) ((char *) node - offsetof (HttpConnection, node));

}

/**
 * @internal
 * @brief The connection of the node that tells that its handler deferred its response.
 *
 * @param[in] node a node of type #EVENT_NODE_TYPE_DEFERRED
 * @return its connection
 */
static inline HttpConnection *http_connection_of_deferred_node (EventNode *node) {

	return (HttpConnection *) (void *) ((char *) node - offsetof (HttpConnection, deferred_node));

}

/**
 * @internal
 * @brief The connection of the node of its TLS, that a turn of its loop left for the next one.
 *
 * @param[in] node the node of the TLS of a connection
 * @return its connection
 */
static inline HttpConnection *http_connection_of_secure_node (EventNode *node) {

	return (HttpConnection *) (void *) ((char *) node - offsetof (HttpConnection, secure.node));

}

/**
 * @internal
 * @brief The connection of the node of the body of its request.
 *
 * @param[in] node a node of type #EVENT_NODE_TYPE_BODY
 * @return its connection
 * @since 3.0b-36
 */
static inline HttpConnection *http_connection_of_body_node (EventNode *node) {

	return (HttpConnection *) (void *) ((char *) node - offsetof (HttpConnection, body.node));

}

/**
 * @internal
 * @brief Allocates a connection with its arena and its buffers.
 *
 * @return the connection, NULL on error
 */
CERVER_HIDDEN HttpConnection *http_connection_new (void);

/**
 * @internal
 * @brief Releases a connection that is not in use with its arena and its buffers.
 *
 * @param[in] connection the connection, it can be NULL
 */
CERVER_HIDDEN void http_connection_delete (HttpConnection *connection);

/**
 * @internal
 * @brief Starts the connection of a socket that a loop accepted: it prepares its receive and asks for what the
 * client sent.
 *
 * @param[in,out] loop the loop, the caller is its thread
 * @param[in] peer the connection of the cerver, with a non blocking socket; the connection owns it from now on
 * @return 0 on success, 1 on error (the peer was dropped)
 */
CERVER_HIDDEN unsigned int http_connection_accepted (struct EventLoop *loop, Connection *peer);

/**
 * @internal
 * @brief Handles an operation of the socket of a connection that completed in the backend of its loop.
 *
 * @param[in,out] connection the connection
 * @param[in] completion the completion
 */
CERVER_HIDDEN void http_connection_completion (HttpConnection *connection, const EventCompletion *completion);

/**
 * @internal
 * @brief Handles the timer of a connection that expired: its deadline is checked, a later one arms it again.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http_connection_timeout (HttpConnection *connection);

/**
 * @internal
 * @brief The request of a connection was matched with an endpoint: its request timeout counts from the start of the
 * request with the one of the endpoint, and its response has the send timeout of the endpoint; the ones that the
 * endpoint and its groups did not set stay the ones of the cerver. The one of a stream also has the priority of the
 * endpoint.
 *
 * @param[in,out] connection the connection, in its loop, before any byte of the response was sent
 * @param[in] endpoint the endpoint, with its resolved settings
 * @since 3.0b-14
 */
CERVER_HIDDEN void http_connection_endpoint_settings (
	HttpConnection *connection, const struct _HttpEndpoint *endpoint
);

/**
 * @internal
 * @brief Takes the bytes that arrived for the WebSocket of a stream, whose client gets their window back.
 *
 * @param[in,out] stream the stream, in #HTTP_CONNECTION_STATE_TUNNEL
 * @param[out] bytes the bytes, valid until the next call
 * @return how many
 */
CERVER_HIDDEN size_t http_connection_tunnel_take (HttpConnection *stream, const char **bytes);

/**
 * @internal
 * @brief The WebSocket of a stream read everything that arrived: the large buffers of what it read are released.
 *
 * @param[in,out] stream the stream, in #HTTP_CONNECTION_STATE_TUNNEL, without bytes that wait
 */
CERVER_HIDDEN void http_connection_tunnel_rest (HttpConnection *stream);

/**
 * @internal
 * @brief The WebSocket of a stream left it: the stream ends, with a reset when it did not end its writes.
 *
 * @param[in,out] stream the stream, in #HTTP_CONNECTION_STATE_TUNNEL
 */
CERVER_HIDDEN void http_connection_tunnel_end (HttpConnection *stream);

/**
 * @internal
 * @brief The turn of a request for a place in the pool of its lane: the streams of a connection of HTTP/2 share one in
 * each lane, unless the settings of the cerver give each one of them the whole pool.
 *
 * @param[in,out] connection the connection, or the stream, with its lane
 * @return the turn
 */
CERVER_HIDDEN EventTurn *http_connection_turn (HttpConnection *connection);

/**
 * @internal
 * @brief The urgency of a request, that orders the ones of the same connection that wait for a place in a pool.
 *
 * @param[in] connection the connection, or the stream
 * @return the urgency, lower goes first
 */
CERVER_HIDDEN u8 http_connection_urgency (const HttpConnection *connection);

/**
 * @internal
 * @brief The thread that ran the job of a request left it: the job is not counted anymore. Nothing is done for one that
 * is not counted.
 *
 * @param[in,out] connection the connection, in its loop
 */
CERVER_HIDDEN void http_connection_job_returned (HttpConnection *connection);

/**
 * @internal
 * @brief Handles a connection that the thread that ran its job gave back to its loop.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http_connection_completed (HttpConnection *connection);

/**
 * @internal
 * @brief Defers the response of the request of a connection: its handler returns and the request waits, without
 * a thread, until it is completed (http_connection_complete ()).
 *
 * @param[in,out] connection the connection, in the thread that runs the handler of its request
 * @retval 0 the response is deferred
 * @retval 1 it was already deferred
 */
CERVER_HIDDEN u8 http_connection_defer (HttpConnection *connection);

/**
 * @internal
 * @brief Returns whether the handler of the request of a connection deferred its response and nobody completed it.
 *
 * @param[in] connection the connection
 * @return true while the request waits for who completes it
 */
CERVER_HIDDEN bool http_connection_is_deferred (const HttpConnection *connection);

/**
 * @internal
 * @brief The loop of a connection gives up on the request that waits for who completes it: when nobody started to
 * write its response, its client is answered with 503, or with 504 when it waited for the verdict of its
 * authentication; what is written of its response from then on fails, and its socket is shut down. The request
 * ends when it is completed.
 *
 * @param[in,out] connection the connection, in its loop
 * @return true when the request waited and its client was answered, false when it did not wait or a part of its
 * response was already written (its client is only cut)
 * @since 3.0b-14
 */
CERVER_HIDDEN bool http_connection_abandon (HttpConnection *connection);

/**
 * @internal
 * @brief The handler of a request gives its body to a method and defers its response.
 *
 * @param[in,out] connection the connection of a request whose body is taken by pieces, in the thread of its handler
 * @param[in] handler the method
 * @param[in] data what the method gets
 * @return 0 on success, 1 when the body is already taken or the response was already deferred
 * @since 3.0b-36
 */
CERVER_HIDDEN u8 http_connection_body_receive (HttpConnection *connection, CerverHttpBodyHandler handler, void *data);

/**
 * @internal
 * @brief Stops the pieces of the body of a request, and goes on with them.
 *
 * @param[in,out] connection the connection of a request whose body is taken by pieces and that was not completed
 * @threadsafety Any thread.
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_connection_body_pause (HttpConnection *connection);
CERVER_HIDDEN void http_connection_body_resume (HttpConnection *connection);

/**
 * @internal
 * @brief The body of a request can be read, paused and resumed: its authentication ended, and the request did not.
 *
 * @param[in] connection the connection of a request whose body is taken by pieces
 * @return true from its handler to its end
 * @threadsafety Any thread that has the request.
 * @since 3.0b-36
 */
CERVER_HIDDEN bool http_connection_body_is_ready (const HttpConnection *connection);

/**
 * @internal
 * @brief Asks the loop of a request to give its body, or to go on with it.
 *
 * @param[in,out] connection the connection of a request whose body is taken by pieces and that was not completed
 * @threadsafety Any thread.
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_connection_body_ask (HttpConnection *connection);

/**
 * @internal
 * @brief The body of a request arrived whole and valid.
 *
 * @param[in] connection the connection of a request whose body is taken by pieces
 * @return true once its end arrived
 * @threadsafety Any thread that has the request.
 * @since 3.0b-36
 */
CERVER_HIDDEN bool http_connection_body_is_whole (const HttpConnection *connection);

/**
 * @internal
 * @brief The loop takes the node of the body of a request.
 *
 * @param[in] node a node of type #EVENT_NODE_TYPE_BODY
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_connection_body_node (EventNode *node);

/**
 * @internal
 * @brief The loop of a connection finishes: a body that did not end is canceled.
 *
 * @param[in,out] connection the connection, in its loop
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_connection_body_cancel (HttpConnection *connection);

/**
 * @internal
 * @brief http_connection_body_cancel () with each stream of a connection that carries them.
 *
 * @param[in,out] carrier the connection, in its loop
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_connection_carrier_body_cancel (HttpConnection *carrier);

/**
 * @internal
 * @brief The body of the request of a stream does not match the length that its head said: its handler is told before
 * its stream is reset.
 *
 * @param[in,out] stream the connection of the stream, in its loop
 * @since 3.0b-36
 */
CERVER_HIDDEN void http_connection_stream_body_invalid (HttpConnection *stream);

/**
 * @internal
 * @brief The body of the request of a stream is taken by pieces: it keeps nothing of it but its window, so it is never
 * held back by what the other streams of its connection keep.
 *
 * @param[in] stream the connection of the stream, in its loop
 * @return true when the body is taken by pieces
 * @since 3.0b-36
 */
CERVER_HIDDEN bool http_connection_stream_is_taken (const HttpConnection *stream);

/**
 * @internal
 * @brief Defers the verdict of the authentication of the request of a connection: its authentication handler
 * returns, and the request waits without a thread until http_connection_authenticate ().
 *
 * @param[in,out] connection the connection, in its authentication handler
 * @retval 0 the verdict is deferred
 * @retval 1 it was already deferred
 * @threadsafety The thread that runs the authentication handler of the request.
 */
CERVER_HIDDEN u8 http_connection_defer_authentication (HttpConnection *connection);

/**
 * @internal
 * @brief Asks to be told, once, when nothing else can be sent to the client of a deferred request, see
 * cerver_http_context_on_client_gone ().
 *
 * @param[in,out] connection the connection, in its loop, with its response deferred
 * @param[in] on_gone the method, NULL to not be told
 * @param[in] data passed to the method
 * @since 3.0b-43
 */
CERVER_PRIVATE void http_connection_on_gone (HttpConnection *connection, CerverHttpClientGone on_gone, void *data);

/**
 * @internal
 * @brief Whether the application can ask to be told of the client of the request of a connection: from its loop, with
 * its response deferred.
 *
 * @param[in] connection the connection
 * @since 3.0b-43
 */
CERVER_HIDDEN bool http_connection_takes_gone (const HttpConnection *connection);

/**
 * @internal
 * @brief Gives the verdict of the authentication of the request of a connection: its loop runs again the step that
 * waited for it, where it ran.
 *
 * @param[in,out] connection the connection, with the verdict of its request deferred
 * @param[in] authenticated the verdict
 * @retval 0 the verdict was given
 * @retval 1 the verdict of the request was not deferred, or it was already given
 * @threadsafety Any thread, once for each request.
 */
CERVER_HIDDEN u8 http_connection_authenticate (HttpConnection *connection, const bool authenticated);

/**
 * @internal
 * @brief The request timeout of a deferred request counts from the last time that its client took something of its
 * response, and not from its start: a long response is only cut when it stops.
 *
 * @param[in,out] connection the connection, in its loop, with its response deferred
 * @since 3.0b-43
 */
CERVER_PRIVATE void http_connection_defer_progress (HttpConnection *connection);

/**
 * @internal
 * @brief Asks to be told, once, when the output of a deferred request has some bytes or less: who writes a long
 * response goes on before its client has nothing left to take.
 *
 * It is told even if the output is already below, and it is not when the output fails.
 *
 * @param[in,out] connection the connection, in its loop, with its response deferred
 * @param[in] low the bytes
 * @param[in] on_low the method, NULL to not be told
 * @param[in] data passed to the method
 * @since 3.0b-43
 */
CERVER_PRIVATE void http_connection_on_low (
	HttpConnection *connection, const size_t low, HttpConnectionTold on_low, void *data
);

/**
 * @internal
 * @brief The bytes of the responses of a connection that were written and not sent.
 *
 * @param[in] connection the connection
 * @return the bytes
 * @threadsafety Any thread.
 * @since 3.0b-43
 */
CERVER_PRIVATE size_t http_connection_output_waiting (const HttpConnection *connection);

/**
 * @internal
 * @brief Returns whether the output of a connection failed: a send failed, its client did not read in time, or
 * its deferred response was not completed in time. What is written of its response from then on fails.
 *
 * @param[in] connection the connection
 * @return true once its output failed, until its next request
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool http_connection_output_is_failed (const HttpConnection *connection);

/**
 * @internal
 * @brief Asks what carries the bytes of a connection whether its client is still there, without waiting.
 *
 * @param[in,out] connection the connection
 * @return the state of its client
 * @since 3.0b-22
 */
CERVER_HIDDEN CerverHttpClientState http_connection_client_state (HttpConnection *connection);

/**
 * @internal
 * @brief Returns whether the calling thread is the one of the event loop of a connection.
 *
 * @param[in] connection the connection
 * @return true in the thread that runs its loop
 */
CERVER_HIDDEN bool http_connection_is_in_loop (const HttpConnection *connection);

/**
 * @internal
 * @brief Completes a request whose response was deferred: what follows its handler runs in the calling thread
 * (http_receive_dispatch_end ()) and the connection goes back to its loop, that sends what is left of its
 * response and ends the request.
 *
 * @param[in,out] connection the connection
 * @retval 0 the request was completed, or it will be when its handler returns
 * @retval 1 its response was not deferred or it was already completed; also a request that its loop gave up on
 * (http_connection_abandon ()), that ends now
 * @threadsafety Any thread, once for each deferred response.
 */
CERVER_HIDDEN u8 http_connection_complete (HttpConnection *connection);

/**
 * @internal
 * @brief Handles the node that tells the loop that a thread of a pool left a request with its response deferred:
 * the wait of the request gets its deadline.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http_connection_deferred (HttpConnection *connection);

/**
 * @internal
 * @brief Returns whether the bytes of a connection of an event loop go through TLS.
 *
 * @param[in] connection the connection
 * @return true when its socket carries the records of TLS
 * @since 3.0b-24
 */
CERVER_HIDDEN bool http_connection_is_secure (const HttpConnection *connection);

/**
 * @internal
 * @brief The node of a connection with TLS ran: its loop gives the connection the plaintext that its TLS held, or
 * finishes what was left when the connection ended with its node in the queue.
 *
 * @param[in,out] node the node, of type #EVENT_NODE_TYPE_SECURE
 * @since 3.0b-24
 */
CERVER_HIDDEN void http_connection_secure_node (EventNode *node);

/**
 * @internal
 * @brief Takes a part of the output of a connection that a thread of a pool gave to its loop, and sends it after
 * the ones before it; when the next node of the queue is a part of the same connection, that one sends both.
 *
 * @param[in,out] node the node of the part, of type #EVENT_NODE_TYPE_OUTPUT
 * @param[in] next the node that its loop handles after it, NULL without one
 */
CERVER_HIDDEN void http_connection_output_given (EventNode *node, const EventNode *next);

/**
 * @internal
 * @brief Gives the job of a parked connection to the pool.
 *
 * @param[in,out] connection the first parked connection of its loop, already out of that list
 * @return 0 when the pool took it, 1 when there is still no place (the caller keeps it parked)
 */
CERVER_HIDDEN unsigned int http_connection_unpark (HttpConnection *connection);

/**
 * @internal
 * @brief Ends a connection that the loop owns because its cerver stops: one that has not been answered gets a 503
 * when it already sent bytes of a request, and one that waits idle for its next request is closed once its
 * client closes it too.
 *
 * @param[in,out] connection the connection
 */
CERVER_HIDDEN void http_connection_abort (HttpConnection *connection);

/**
 * @internal
 * @brief Ends a connection of the loop that has something to send and whose client took nothing more of it in
 * #EVENT_LOOP_CUT_STILL_TIME, before its send timeout: the time of its cerver to stop is ending. One that waits for
 * something else, like the handler of its request, is not changed.
 *
 * @param[in,out] connection the connection
 * @param[in] all whether it ends too with a socket that takes more, or when it only waits for its client to close
 */
CERVER_HIDDEN void http_connection_output_cut (HttpConnection *connection, const bool all);

/**
 * @internal
 * @brief Whether the cerver of the connection can not wait more for its responses: the time of its drain is ending.
 *
 * @param[in] connection the connection, or the one of a stream; NULL for false
 * @threadsafety Any thread that has the request of the connection.
 */
CERVER_HIDDEN bool http_connection_drain_expired (const HttpConnection *connection);

/**
 * @internal
 * @brief Closes at once an idle connection of a loop, or one that ends and waits for a slow client, to give its place
 * to a new connection when the cerver is at its limit of connections; nothing is done with any other one.
 *
 * @param[in,out] connection the connection, owned by its loop
 */
CERVER_HIDDEN void http_connection_evict (HttpConnection *connection);

/**
 * @internal
 * @brief Whether an idle connection can be closed now without losing the end of a response that its client still reads.
 *
 * @param[in] connection the connection, owned by its loop
 * @return true when it can give its place
 */
CERVER_HIDDEN bool http_connection_gives_place (const HttpConnection *connection);

/**
 * @internal
 * @brief Returns whether the caller is in the loop of the connection and it owns its request.
 *
 * @param[in] connection the connection
 * @return false while a thread of the pool runs its job
 */
CERVER_HIDDEN bool http_connection_is_loop_owned (const HttpConnection *connection);

/**
 * @internal
 * @brief Counts the response of the request of a connection as one that failed, once: the bytes of it that its
 * client took, without its status, and where its client left (the response stage when some of its bytes left,
 * the one of its handler when none did).
 *
 * @param[in,out] connection the connection, whose output failed
 * @threadsafety Called by the thread that owns its request: the one of a pool whose write was refused, or its
 * loop.
 */
CERVER_HIDDEN void http_connection_response_failed (HttpConnection *connection);

/**
 * @internal
 * @brief Answers 503 to a request whose headers are complete when the cerver would reject it once its body
 * arrives: the pool has no place and its policy does not wait for one, or the cerver is draining and rejects its
 * requests. The body of a request that will not be handled is not received.
 *
 * @param[in,out] connection the connection, owned by its loop
 * @return true when the request was refused and answered, the parser must stop
 */
CERVER_HIDDEN bool http_connection_refuse (HttpConnection *connection);

/**
 * @internal
 * @brief Where the output of a connection is: the bytes that were written to it since its request started,
 * the ones that its client took and the ones that still wait.
 *
 * @param[in] connection the connection
 * @param[out] sent the bytes that its client took
 * @return the bytes that were written: where the last one of them ends
 * @threadsafety The loop of the connection.
 */
CERVER_HIDDEN u64 http_connection_output_position (const HttpConnection *connection, u64 *sent);

/**
 * @internal
 * @brief Asks the socket of a connection, without waiting, if it takes no more bytes: what waits in its output
 * waits for its client then, and not for a send of its loop that is on its way.
 *
 * @param[in] connection the connection
 * @return true when its socket can not be written now
 * @threadsafety The loop of the connection.
 */
CERVER_HIDDEN bool http_connection_output_is_stalled (const HttpConnection *connection);

/**
 * @internal
 * @brief An interim response was written: it is not the one of the request, that nobody started to write yet.
 *
 * @param[in,out] connection the connection
 * @since 3.0b-31
 * @threadsafety The thread that parses the request, before its handler runs.
 */
CERVER_HIDDEN void http_connection_interim_sent (HttpConnection *connection);

/**
 * @internal
 * @brief Takes the parts of a response to be sent by the loop of the connection, without waiting for its socket:
 * their bytes are copied, so they only have to be valid during the call.
 *
 * The thread of a pool that writes a stream and has more than #HTTP_CONNECTION_OUTPUT_LIMIT bytes that its client has
 * not read waits here until the loop sent some, at most the send timeout of the cerver. The one of a response that is
 * whole does not: its loop ends it, and the thread is free for other requests. Only when the responses of its connection
 * or of its cerver already kept as much as they can does it wait as the one of a stream.
 *
 * @param[in,out] connection the connection
 * @param[in] parts the parts
 * @param[in] n_parts the number of parts
 * @param[out] sent the bytes that were taken
 * @param[out] error the errno when they were not: the one of the send that failed before, or ENOMEM
 * @return 0 on success, 1 on error
 * @threadsafety The thread that owns the request of the connection: its loop, or the thread of a pool that runs
 * its job.
 */
CERVER_PRIVATE u8 http_connection_send (
	HttpConnection *connection, const struct iovec *parts, const int n_parts,
	size_t *sent, int *error
);

/**
 * @internal
 * @brief Takes a part of a file to be sent by the loop of the connection after what was written before.
 *
 * @param[in,out] connection the connection
 * @param[in] file the fd of the file; the caller keeps it, the connection uses its own
 * @param[in] offset the position of its first byte
 * @param[in] length the bytes to send
 * @param[out] error the errno when it was not taken
 * @return 0 on success, 1 on error
 * @threadsafety The thread that owns the request of the connection.
 * @warning The loop reads the file as it sends it: a file that is not in the memory of the system keeps the
 * loop until it is read.
 * @note Its path is not known, so it can not be opened again: over the limit of open files it is still kept open, and
 * a thread of a pool waits for its client.
 */
CERVER_PRIVATE u8 http_connection_send_file (
	HttpConnection *connection, const int file, const off_t offset, const size_t length, int *error
);

/**
 * @internal
 * @brief Takes a part of a file as http_connection_send_file () does, and the file with it: the connection
 * sends it from the fd that it is given, without a copy of it, and closes it.
 *
 * @param[in,out] connection the connection
 * @param[in] file the fd of the file, that is of the connection from the call: it is closed after its part
 * was sent, and here when it was not taken
 * @param[in] path the path that opened it
 * @param[in] status its status, taken from the fd
 * @param[in] offset the position of its first byte
 * @param[in] length the bytes to send
 * @param[out] error the errno when it was not taken
 * @return 0 on success, 1 on error
 * @threadsafety The thread that owns the request of the connection.
 * @warning The caller never uses the fd again, whatever is returned.
 * @warning Over the limits of the files that the responses of its cerver, or of its carrier, keep open, it is closed and
 * opened again each time that some of it is sent: from there on, a file that was replaced or that changed ends its
 * response as one that is shorter than its length.
 */
CERVER_PRIVATE u8 http_connection_send_file_given (
	HttpConnection *connection, const int file, const char *path, const struct stat *status,
	const off_t offset, const size_t length, int *error
);

/**
 * @internal
 * @brief Gives the descriptor of the file of a part of the output, to read some of it now.
 *
 * @param[in] output the part
 * @param[in,out] taken the last file that was opened again: the caller ends it with http_file_leave ()
 * @return the descriptor, that the caller does not close; #HTTP_FILE_CLOSED when the file is not the one that its response
 * started with
 */
CERVER_HIDDEN int http_connection_output_file_take (const HttpConnectionOutput *output, HttpFileTaken *taken);

/**
 * @internal
 * @brief Queues the head of the response of a stream of HTTP/2 in its output, without encoding it: the loop of
 * its connection encodes it when it leaves. Any thread that writes the response of its request can call it.
 *
 * @param[in,out] connection the stream
 * @param[in] head the head: its status (4 bytes) and its flags (1 byte), then each field as the length of its
 * name (2 bytes), the one of its value (4 bytes), its name and its value, all in the order of the machine
 * @param[in] length its size
 * @param[out] error the errno of a head that was not taken, 0 on success
 * @retval 0 the head waits in the output of the stream
 * @retval 1 it was not taken: the response of the request is of its loop, its output failed, or without memory
 * @since 3.0b-22
 */
CERVER_PRIVATE u8 http_connection_send_head (
	HttpConnection *connection, const char *head, const size_t length, int *error
);

/**
 * @internal
 * @brief Starts a stream of a connection of HTTP/2 with the memory of a connection, taken with
 * event_loop_stream_take (): it has no socket, the peer of its carrier, and its own request.
 *
 * @param[in,out] stream the connection of the stream
 * @param[in,out] carrier the connection that has the socket
 * @param[in] http2 what the stream is in the connection of HTTP/2
 * @retval 0 on success, the stream reads its request
 * @retval 1 on error, its memory was given back to its loop
 * @since 3.0b-22
 */
CERVER_HIDDEN unsigned int http_connection_stream_start (
	HttpConnection *stream, HttpConnection *carrier, struct Http2Stream *http2
);

/**
 * @internal
 * @brief The head of the request of a stream is in the head of its parser: its request goes on as one whose
 * head was read, in its loop.
 *
 * @param[in,out] stream the connection of the stream
 * @param[in] ended its client ended the stream with its headers: the request is complete
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_head (HttpConnection *stream, const bool ended);

/**
 * @internal
 * @brief The head of the request of a stream can not be one of a request: it is answered as the request of
 * HTTP/1.1 that its parser rejects for the same reason.
 *
 * @param[in,out] stream the connection of the stream
 * @param[in] error why a parser would reject it
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_reject (HttpConnection *stream, const CerverHttpParserError error);

/**
 * @internal
 * @brief Bytes of the body of the request of a stream arrived, or its end: its loop gives them to its receive
 * when the request is its own, keeps them when a thread has it, and drops them when the request was answered.
 *
 * @param[in,out] stream the connection of the stream
 * @param[in] bytes the bytes
 * @param[in] length their size
 * @param[in] ended its client ended the stream after them
 * @return the bytes that the stream consumed now: the window of the stream gets them back. The ones that it
 * keeps are consumed later (http2_stream_consumed ())
 * @since 3.0b-22
 */
CERVER_HIDDEN size_t http_connection_stream_data (
	HttpConnection *stream, const char *bytes, const size_t length, const bool ended
);

/**
 * @internal
 * @brief The client of a stream reset it, or its carrier ended: a request that its loop has ends, and the
 * output of one that a thread handles fails, so it ends when the thread gives it back.
 *
 * @param[in,out] stream the connection of the stream
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_reset (HttpConnection *stream);

/**
 * @internal
 * @brief Whether the loop of a stream reads the body of its request: it does, or it will once what it sends
 * (a "100 Continue") left.
 *
 * @param[in] stream the connection of the stream
 * @return false for a request that waits for a thread or for its authentication, that a thread handles, or that ended
 */
CERVER_HIDDEN bool http_connection_stream_reads (const HttpConnection *stream);

/**
 * @internal
 * @brief The window of a stream was held back, or given back: the deadline of the read of its request is the
 * one of a client that can not send, or the one of a client that can.
 *
 * @param[in,out] stream the connection of the stream; nothing changes when its loop does not read its request
 */
CERVER_HIDDEN void http_connection_stream_read_again (HttpConnection *stream);

/**
 * @internal
 * @brief The memory that the body of the request of a stream keeps: the capacity of its buffer, that grows by
 * more than the bytes that it has.
 *
 * @param[in] stream the connection of the stream
 * @param[in] counted what was counted last
 * @return the bytes; the ones that were counted last while its loop does not read the request
 */
CERVER_HIDDEN size_t http_connection_stream_buffered (const HttpConnection *stream, const size_t counted);

/**
 * @internal
 * @brief The output of a stream has nothing left: what waited for it goes on (the end of its response, or the
 * next piece of the one of a deferred request).
 *
 * @param[in,out] stream the connection of the stream
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_flushed (HttpConnection *stream);

/**
 * @internal
 * @brief The first part of the output of a stream, for the loop that moves it to its carrier as frames.
 *
 * @param[in] stream the connection of the stream
 * @return the part, NULL when the output is empty
 * @since 3.0b-22
 */
CERVER_HIDDEN HttpConnectionOutput *http_connection_stream_output (const HttpConnection *stream);

/**
 * @internal
 * @brief The bytes of a part of the output of a stream (http_connection_stream_output ()).
 *
 * @param[in] output the part
 * @return its bytes
 * @since 3.0b-22
 */
CERVER_HIDDEN const char *http_connection_stream_output_bytes (HttpConnectionOutput *output);

/**
 * @internal
 * @brief Bytes of the first part of the output of a stream were moved to its carrier, or dropped: they are not
 * of its output anymore, and a part without bytes left is released.
 *
 * @param[in,out] stream the connection of the stream
 * @param[in] bytes the bytes of the part, or of its file
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_output_taken (HttpConnection *stream, const size_t bytes);

/** @internal @brief Some bytes of the body of the response of a stream left it, for the relief of its pool. */
CERVER_HIDDEN void http_connection_stream_body_left (HttpConnection *stream, const size_t bytes);

/** @internal @brief The bytes of a stream of HTTP/3 that its client did not confirm yet, with its frames, for the relief of its pool. */
CERVER_HIDDEN void http_connection_stream_body_waits (HttpConnection *stream, const u64 waits);

/**
 * @internal
 * @brief Tells the thread of a stream which window its output waits for, if it waits for one.
 *
 * @param[in,out] stream the stream
 * @param[in] own the window of the stream is closed
 * @param[in] shared the window of its connection is closed
 */
CERVER_HIDDEN void http_connection_stream_output_window (HttpConnection *stream, const bool own, const bool shared);

/**
 * @internal
 * @brief Counts bytes that the client of a carrier without a socket took, of any of its streams.
 *
 * The one of a carrier with a socket is counted when its bytes leave. It is what tells a client that reads from one that
 * does not, whatever the stream that it reads.
 *
 * @param[in,out] carrier the connection that carries the streams
 * @param[in] bytes the bytes that it took
 * @since 3.0b-52
 */
CERVER_HIDDEN void http_connection_carrier_output_taken (HttpConnection *carrier, const size_t bytes);

/**
 * @internal
 * @brief The output of a stream can not go on (its response broke the rules of its stream): what it has is
 * dropped and what its handler writes from now on fails.
 *
 * @param[in,out] stream the connection of the stream
 * @param[in] error the errno of the writes that fail
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_output_fail (HttpConnection *stream, const int error);

/**
 * @internal
 * @brief A stream that ended gives its memory back to its loop.
 *
 * @param[in,out] stream the connection of the stream, in #HTTP_CONNECTION_STATE_ENDING
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_stream_recycle (HttpConnection *stream);

/**
 * @internal
 * @brief The frames whose payload is a file that wait in the output of a carrier.
 *
 * @param[in] carrier the connection that has the socket
 * @return the frames that were queued with http_connection_send_frame_file () and did not leave yet
 * @since 3.0b-22
 */
CERVER_HIDDEN size_t http_connection_output_files (const HttpConnection *carrier);

/**
 * @internal
 * @brief Queues a frame whose payload is a range of a file (a DATA frame) in the output of a carrier: its header
 * and the range leave together.
 *
 * @param[in,out] carrier the connection that has the socket
 * @param[in] header the header of the frame
 * @param[in] header_length its size
 * @param[in,out] source the part of the stream with the file, that stays open until the frame leaves or is
 * dropped, also when its stream ends before; the range starts at its next byte
 * @param[in] length the size of the range
 * @retval 0 on success
 * @retval 1 the output of the carrier failed, or without memory
 * @since 3.0b-22
 */
CERVER_HIDDEN u8 http_connection_send_frame_file (
	HttpConnection *carrier, const u8 *header, const size_t header_length,
	HttpConnectionOutput *source, const size_t length
);

/**
 * @internal
 * @brief The pools of the cerver of a loop that finishes are closed: the streams of a connection that wait for
 * a place in one of them are answered with 503, they would never get it.
 *
 * @param[in,out] carrier the connection that has the socket, in #HTTP_CONNECTION_STATE_MULTIPLEXED
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_carrier_unpark_closed (HttpConnection *carrier);

/**
 * @internal
 * @brief A loop that finishes takes back the deferred requests of the streams of a connection that nobody
 * completed: their clients are answered, as http_connection_abandon () does with each one.
 *
 * @param[in,out] carrier the connection that has the socket, in #HTTP_CONNECTION_STATE_MULTIPLEXED
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_carrier_abandon (HttpConnection *carrier);

/**
 * @internal
 * @brief Settles a connection that carries streams at the end of an entry of its loop: its streams send what
 * they can, the ones that sent everything go on, the ones that ended give their memory back, and the carrier
 * sends its frames and reads again.
 *
 * @param[in,out] carrier the connection that has the socket
 * @since 3.0b-22
 */
CERVER_HIDDEN void http_connection_carrier_settle (HttpConnection *carrier);

/**
 * @internal
 * @brief The job of a connection, run by a thread of the pool (or by the dispatcher of a test): it authorizes or
 * handles its request and gives the connection back to its loop.
 *
 * @param[in] connection_ptr the connection
 */
CERVER_PRIVATE void http_connection_work (void *connection_ptr);

/**
 * @internal
 * @brief The job of a connection that the pool drops without running it: the connection goes back to its loop to
 * be answered with 503.
 *
 * @param[in] connection_ptr the connection
 */
CERVER_PRIVATE void http_connection_work_dropped (void *connection_ptr);

/**
 * @internal
 * @brief Returns the dispatcher of the pool that runs the requests of an endpoint in a loop: the handlers of
 * its WebSockets run there too.
 *
 * @param[in] http_cerver the HTTP cerver
 * @param[in] endpoint the endpoint
 * @param[in] loop the loop
 * @param[out] lane the lane of that pool in the loop, set only with a dispatcher
 * @return the dispatcher, NULL when the requests of the endpoint run in the loop itself
 */
CERVER_HIDDEN EventDispatcher *http_connection_pool_dispatcher (
	const struct _HttpCerver *http_cerver, const struct _HttpEndpoint *endpoint,
	EventLoop *loop, unsigned int *lane
);

/**
 * @internal
 * @brief The name of a state, for the logs and the tests.
 *
 * @param[in] state the state
 * @return its name
 */
CERVER_PRIVATE const char *http_connection_state_string (const HttpConnectionState state);

#pragma region http3

/**
 * @internal
 * @brief Prepares a connection without a socket for a request of a carrier, as http_connection_stream_start () does.
 *
 * @return 0 on success, 1 on error: the connection went back to its loop
 */
CERVER_HIDDEN unsigned int http_connection_stream_begin (
	HttpConnection *stream, HttpConnection *carrier, const HttpConnectionTransport *transport,
	const HttpConnectionProtocol protocol
);

/** @internal @brief Gives bytes of the body to a request that its loop reads. @param[in] ended nothing follows them */
CERVER_HIDDEN void http_connection_stream_body (
	HttpConnection *stream, const char *bytes, const size_t length, const bool ended
);

/** @internal @brief Its handler takes its body by pieces: they are of http_connection_stream_piece (), also after the last one. */
CERVER_HIDDEN bool http_connection_stream_has_pieces (const HttpConnection *stream);

/** @internal @brief Gives a piece of its body. @return the bytes that were taken: none while it is paused, or after its end */
CERVER_HIDDEN size_t http_connection_stream_piece (HttpConnection *stream, const char *bytes, const size_t length);

/** @internal @brief Its body ended after its last piece. @return false while it is paused: it has to be told again */
CERVER_HIDDEN bool http_connection_stream_pieces_end (HttpConnection *stream);

/** @internal @brief Its client can not send its body because of its cerver: only the time of its whole request runs. */
CERVER_HIDDEN void http_connection_stream_held (HttpConnection *stream);

/** @internal @brief Keeps bytes of its client for its WebSocket. @return 0 on success, 1 without memory */
CERVER_HIDDEN u8 http_connection_stream_incoming_add (HttpConnection *stream, const char *bytes, const size_t length);

/** @internal @brief The response of its handshake was sent: its WebSocket starts from the queue of the loop. */
CERVER_HIDDEN void http_connection_stream_tunnel (HttpConnection *stream);

/** @internal @brief Whether the bytes of its body that still arrive are of nobody. */
CERVER_HIDDEN bool http_connection_stream_drops (const HttpConnection *stream);

/** @internal @brief What HttpConnectionTransport execute does for a request without a socket. */
CERVER_HIDDEN unsigned int http_connection_stream_execute (
	HttpConnection *connection, const char *bytes, const size_t length, size_t *parsed
);

/** @internal @brief What HttpConnectionTransport client_state does for a request without a socket. */
CERVER_HIDDEN CerverHttpClientState http_connection_stream_client_state (HttpConnection *connection);

/** @internal @brief A transport with nothing to do. */
CERVER_HIDDEN void http_connection_transport_nothing (HttpConnection *connection);

/** @internal @brief Sets the deadline of a request. */
CERVER_HIDDEN void http_connection_stream_deadline (HttpConnection *stream, const u64 deadline);

/** @internal @brief The milliseconds that the client of a carrier has to take what it is sent. */
CERVER_HIDDEN u64 http_connection_carrier_send_timeout (const HttpConnection *carrier);

/** @internal @brief The milliseconds of the loop when a response waited for its client for the first time, 0 when it did not. */
CERVER_HIDDEN u64 http_connection_renew_started (const HttpConnection *connection);

/** @internal @brief Whether the responses of a connection get their send timeout again while its client takes them. */
CERVER_HIDDEN bool http_connection_carrier_renews (const HttpConnection *carrier);

/** @internal @brief Sets the deadline of its output, when it has none. */
CERVER_HIDDEN void http_connection_stream_output_deadline (HttpConnection *stream);

/** @internal @brief Its request ends: it is logged, and its transport leaves its loop. */
CERVER_HIDDEN void http_connection_stream_end (HttpConnection *stream);

/** @internal @brief It left its loop, and waits for its memory to go back. */
CERVER_HIDDEN void http_connection_stream_ending (HttpConnection *stream);

/**
 * @internal
 * @brief Creates the connection without a socket that carries the requests of a session; it is one of its loop.
 *
 * @return the carrier, that releases the session with it; NULL on error, and the session is not released
 */
CERVER_HIDDEN HttpConnection *http_connection_carrier_create (
	struct EventLoop *loop, const struct sockaddr_storage *address, const HttpConnectionTransport *transport,
	struct Http3Session *session
);

/** @internal @brief A carrier without a socket leaves its loop; it is released with the last of its requests. */
CERVER_HIDDEN void http_connection_carrier_leave (HttpConnection *carrier);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif
