# Incompatibilities

The changes of each version that can break code, binaries or peers built with the version before it, the newest first.
Unlike `CHANGELOG.md`, which only has the current version, every entry stays here.

## 3.0b-52 (from 3.0b-51)

HTTP/3 over QUIC and the relief of the pools, both off by default, and the end of a cerver that more than one thread
tears down. Without turning them on, the requests and the responses of HTTP/1.1 and HTTP/2 are handled as before, with
the two exceptions that are below. `struct _Cerver` changes its size.

- **The size of `struct _Cerver` changed:** what was compiled with an older version has to be compiled again.
- **HTTP/3 is served only after `cerver_http_set_http3 (http_cerver, true)`,** with TLS, the event loops and OpenSSL 3.5
  or later. Each listener with TLS also takes the UDP port with the number of its TCP one: a firewall has to let it in.
  Without TLS, with an older OpenSSL or with its UDP port taken, the cerver says it in its log and goes on with its
  other protocols.
- **The responses of HTTP/1.1 and HTTP/2 of a listener that serves HTTP/3 have the `Alt-Svc` header,** unless they have
  their own. The clients remember it for a day: `Http3Settings` has its time, and whether it is sent.
- **At the end of a drain, a client that still reads is cut when it took nothing for about half a second,** or when the
  drain ends, and not the first time that its socket or its window is full.
- **A 304 keeps the `Alt-Svc` header that the application set.**
- **The tests ask for an OpenSSL with QUIC:** with an older one, `CERVER_TEST_QUIC=0` runs them without the ones that
  need it.
- **When two threads call `cerver_teardown ()`, only one tears the cerver down** and the other one waits for it. A
  thread that the cerver waits for, like the one of a handler, gets 0 at once, and the cerver is still being torn
  down. Only one thread can call `balancer_teardown ()` at a time.
- **`balancer_teardown ()` can be called again when it kept the balancer:** one of its handlers or the thread of
  `balancer_start ()` called it, or something did not end in its wait.
- **The port of a cerver with event loops is not closed by a `cerver_teardown ()` whose loops did not end:** the call
  that releases the cerver closes it.
- **A handler that called `cerver_teardown ()` no longer keeps the memory of the cerver for good:** the next call,
  from another thread, waits for that handler and releases it.
- **`cerver_teardown ()` waits for `cerver_start ()` to return in its thread,** up to the drain timeout and 4 seconds
  more, or without a limit when that timeout is 0. When it does not return, the cerver is not released, like one that
  was not drained, and its port stays open. The drain starts after that wait, with its own time, so the call can take
  up to twice the drain timeout and 8 seconds more, and what the admins take: who ends the process after a fixed time
  has to count both.
- **The thread of `cerver_start ()` can call `cerver_teardown ()`,** from the handler of a signal or an event, and the
  cerver stops, but its memory and its port are released by another call, once `cerver_start ()` returned.
- **A thread that the drain waits for, like the handler of an event loop or of a connection, can call
  `cerver_teardown ()` also with a drain timeout of 0:** it waits 4 seconds and the grace instead of waiting for
  itself without a limit. The next call closes the port and releases the cerver.

## 3.0b-51 (from 3.0b-50)

The memory of the queue of a WebSocket with small messages. The API does not change, and neither does any public
struct. What a peer gets does not change either: the same frames, in the same order.

- **The small messages that wait one after the other share a buffer,** and they are sent together. A queue takes up to
  about two and a half times its size in memory, where one of very small messages could take many times that.
- **When a queue that is full closes its connection, more messages can leave before the close frame:** the ones that
  share the buffer of the one that was being sent go with it. Before, only that one did.
- **A message is counted as sent when all of its buffer was sent:** the sent messages and bytes of the stats grow by
  some at once, and a little later than before for the first ones of a buffer. The totals are the same, except
  when a connection ends while a buffer is being sent: the messages of that buffer that already left whole are not
  counted.

## 3.0b-50 (from 3.0b-49)

The time of a frame of a WebSocket. The API does not change, and neither does any public struct.

- **The send timeout of a WebSocket does not count what its event loop works:** a handler that takes long in the loop
  of the connection, or the turns of its other connections, do not end the frame of a peer that reads. Before, the
  time ran while the loop could not write.
- **With a loop that is on time, a frame can end up to 256 milliseconds later than its send timeout,** one tick of its
  loop more than before, also for a peer that reads slowly or that does not read.
- **With a loop that is late, a frame can last longer.** When the loop is always busy, a peer that takes nothing ends in
  a little more than two send timeouts, and one that takes some bytes from time to time has no limit of time until its
  frame ends: the queue of its connection is the limit of what it keeps. After a handler that held the loop, a peer
  that takes nothing has one more send timeout.
- **It is for the WebSockets over HTTP/1.1.** Over HTTP/2 the time that a handler holds its loop is counted, as before,
  so a frame can still end before its client had all that time.

## 3.0b-49 (from 3.0b-48)

The route ids of a load balancer. `Balancer` and `BalancerRoute` change their size.

- **`Balancer` and `BalancerRoute` have new fields:** everything that reads them has to be built again.
- **A slot of the routes of a load balancer rests for one hour after its last generation,** so the route id of a
  connection that ended is not used again before. A response that a service sends more than one hour after its
  connection ended is the only one that is not known to be late.
- **A connection is not routed while every slot is taken or rests,** like before when every slot was taken: the
  balancer says it in its log, and the slots that rest come back when their hour ends.

## 3.0b-48 (from 3.0b-47)

When the event loops close the connections of HTTP whose time ended. The API does not change, and neither does any
public struct.

- **An event loop that is late does not close a connection whose first bytes it has not read yet:** it reads them when
  the turn of the connection comes, and its timeouts start then. It is the same with the first bytes of the next request
  of a connection that was kept, and with the next part of a handshake of TLS. Before, their time ended and they were
  closed.
- **A handshake of TLS can last more than its timeout in that case:** each part of the client that waited for its loop
  gives it the whole time again.
- **A connection that sends nothing is closed in time, as before.** The requests that had already started, and the
  streams of a connection of HTTP/2, keep their timeouts as they were.
- **A loop that never catches up keeps those connections** up to the limit of connections of the cerver: a handler that
  takes long belongs in a pool.

## 3.0b-47 (from 3.0b-46)

A client that does not read its response no longer keeps a thread of the pools. The API only has one new function, and
no public structure changes.

- **A thread of a pool that sends a whole response does not wait for its client:** the event loop of its connection ends
  it, also when the response has more than 1 MB, and the thread takes the next request. What the client did not read
  stays in memory until it does, or until the send timeout. Once the responses of a cerver keep 64 MB, or the ones of a
  connection of HTTP/2 1 MB, the thread of one of more than 1 MB waits for its client, like before. The thread of a
  stream (`cerver_http_response_stream_write ()`) always does.
- **A send that returns 0 can fail later,** also with a large response: its handler ended before its client read it. That
  a client left, or that it did not read in time, is known by its loop.
- **A file that is sent stays open until its client has it, within some limits:** 64 files in a connection of HTTP/2,
  and 1024 in all the cervers of the process, or a quarter of the descriptors that it can have when it is less. Over
  them a file is opened again each time that some of it is sent, and one that was replaced, removed or changed since
  its response started ends it, also when only its permissions, its name or its hard links changed: the connection in
  HTTP/1.1, only its stream in HTTP/2. Before, every file was kept open and sent whole.
- **It is the same for `cerver_http_response_send_video ()`:** over those limits, a video that is replaced while it is
  sent ends its response. Before, it was sent whole, and its handler kept its thread while its client did not read it.
- **New: `cerver_http_set_max_output_memory ()`** sets those 64 MB, and with 0 there is no limit.

## 3.0b-46 (from 3.0b-45)

The memory of the connections without activity, and which one gives its place at the limit of connections. The API does
not change, and neither does any public struct.

- **At the limit of connections, an idle connection of HTTP/2 gives its place to a new one,** as the ones of HTTP/1.1
  already did: the one that has been idle the longest is closed. Before, the idle connections of HTTP/2 kept the new
  clients out until their idle timeout ended.
- **An idle connection of HTTP/2 whose client still reads its last response is passed over,** and the next one gives its
  place. Only the sixteen that have been idle the longest are looked at: when all of them are in that case, a connection
  that ends and waits for its client gives its place, and without one, the first of them.
- **A client of HTTP/2 that sends a `GOAWAY` has its connection ended with its last stream.** Before, it could stay
  open until its idle timeout.
- **A connection without activity has less memory:** in x86-64, from 55 to 33 KiB with TLS and from 10 to 4 KiB without
  it in HTTP/1.1, from 80 to 39 KiB and from 34 to 10 KiB in HTTP/2, and from 42 to 32 KiB and from 7 to 3 KiB in a
  WebSocket. What a connection does not need while it waits goes back to its event loop, that wipes the data of requests
  and messages before the next one uses it.
- **Each request has a small cost for it:** up to 2 % more instructions of cerver in HTTP/1.1 and HTTP/2 without TLS,
  and up to 1 % with it. A new connection without TLS takes 7 % less.

## 3.0b-45 (from 3.0b-44)

How the connections of HTTP/2 end when their clients are slow, and what an HTTP gateway refuses. The API does not
change.

- **A connection of HTTP/2 that ends waits for a client that still has 16 KB or more of its responses to read,** when
  its idle timeout ends or the cerver stops, instead of 1 second: up to 262 seconds, while the client takes at least
  16 KB in each 4 seconds. It does not wait for a client that has not sent anything for 4 seconds and whose system
  already received almost everything. Before, a slow client lost the end of its last response.
- **A cerver that stops with a short drain can take up to about 4 seconds more than it,** when a client of HTTP/2 does
  not read the end of its response. Without a limit for the drain, it waits up to the send timeout.
- **At the limit of connections, a connection that only waits for such a client gives its place to a new one,** when no
  connection is idle.
- **A request to a gateway that keeps the Host of its requests is answered with 400 when its Host has more than 271
  bytes,** and it is not sent to any server. Before, the answer was 500.
- **`cerver_http_gateway_set_max_connections ()` with 0 changes nothing:** a gateway always has a limit. Before, each
  loop had only 1 connection to each server.
- **A request to a gateway that can use HTTP/2 with its servers is answered with 503 when its time ends while it only
  waits for a place in the connections,** and it is not a failure of its server. Before, the answer was 504 and it was
  one. While a connection is being opened, it still is.

## 3.0b-44 (from 3.0b-43)

How cerver ends what a client or a handler holds, and what the responses say about their body and their connection. The
API only has three new functions.

`Connection` has a new field, `welcoming`, after `received`: `receive_flags` and `receive_packet_buffer_size` are in
another place, and its size does not change. `Socket` has new fields at its end, so it changes its size; the new one of
`Cerver` does not change its size. Build again an application that uses those two fields of `Connection`, or
`sizeof (Socket)`, or that has a `Socket` inside a struct of its own.

- **A request with more than 4096 pairs in its query, or in its form (a body with the type
  `application/x-www-form-urlencoded`), is answered with 400 and its handler does not run.** Its connection is closed
  after the response; in HTTP/2 only its stream ends. `cerver_http_pairs_set_max ()` sets another number for the whole
  process, and with 0 there is no limit, like before.
- **A send of the main poll waits at most one second for a client:** with `CERVER_HANDLER_TYPE_POLL`, and while a
  connection waits to authenticate with any handler type, a client that asks and does not read loses its connection
  after that time, and not after the send timeout (32 seconds by default). Meanwhile no other client was answered. A
  file only needs that the client takes some of it in each second. A slow client can be cut by a big packet: change
  the limit with `cerver_set_poll_send_timeout_milliseconds ()`, 0 is the behavior of before.
- **When another thread is sending to that client,** the send of the poll fails after the same time, and the client
  stays connected.
- **The stop of a cerver ends the sends of its main poll,** and the ones of the poll of the connections that wait to
  authenticate, after the drain timeout, when they had more time left. Before, `cerver_start ()` did not return until
  their send timeout.
- **`arena_reset ()` keeps up to a mebibyte of the chunks of an arena, and always the first one,** and releases the
  rest; it kept all of them.
- **`cerver_teardown ()` in a handler of the admins, or of the packets (an app, app error, custom, multiple or request
  one), does not release the memory of the cerver,** that the handler still uses when its method returns. Use
  `cerver_shutdown ()` there, and tear it down in another thread. Before, the memory was used after it was released.
- **`cerver_teardown ()` gives its clients one second, for all of them, to take the packet that tells them about it,**
  and its admins another one, for all of them, after the drain. One that does not read can end without it, and one that
  took only a part of it is shut down. Before, each one could hold the teardown for the send timeout of the cerver.
- **A client that connects does not get a broadcast until it has the information of the cerver,** and one that
  authenticates, until it has the answer. `cerver_broadcast_to_all_clients ()` does not count it in `sent`.
- **A response that an authentication handler sends ends its connection of HTTP/1.1,** with `Connection: close`, also
  when the handler returns 0. In HTTP/2 it only ends its request.
- **A handler can not set `Transfer-Encoding` by its type:** `cerver_http_response_set_header ()`,
  `cerver_http_response_add_header ()` and `cerver_http_prepared_set_header ()` return 1.
  `cerver_http_add_responses_header ()` returns 1 for it and for `Content-Length`.
- **A `Content-Length` that a handler sets in its answer to a HEAD, without a body, is sent** when there is only one
  and it is a number. Before, it was 0.
- **The 503 and the 504 that cerver gives to a HEAD that nobody completed have no body.**
- **A strong `ETag` that the application sets is sent as a weak one, `W/"abc"`, when cerver compresses the body.**
  `If-None-Match` still matches with any of the two. `If-Match` and `If-Range` do not match with a weak one. A 304 for a
  client that accepts gzip has the weak one too, also when the compressed body would not be smaller and the 200 is sent
  without compression.
- **A response with its own `Vary` gets another `Vary` line with what it does not say:** `Accept-Encoding` in an endpoint
  with compression, and `Origin` in one with CORS. Nothing is added when one of its lines already has the name, or `*`.
- **The header of a part of a `multipart/form-data` request can have up to 16 params** (the `name`, the `filename` and
  the others of its `Content-Disposition`), and so can the `Content-Type` of the request. A request that goes over it in
  any of them is answered with 400 and its handler does not run; its connection is closed, and in HTTP/2 only its stream
  ends.
- **A client of HTTP/2 that takes a long response slowly gets it whole when an event loop writes it:** a deferred one, as
  the ones of a gateway and of `cerver_http_response_stream_on_drained ()`, or one that was already complete. It gets
  its send timeout again when at least 16 KB of its body left in it, also when the window of its client is closed at its
  end. Before, it was reset with `CANCEL`. A client that takes less, or a thread that waits for its client, keep the
  limit of before, and so does a WebSocket.

## 3.0b-43 (from 3.0b-42)

A gateway that sends the requests of a prefix to one of several servers, by HTTP/1.1 or HTTP/2, without a thread for
each one and with the bodies by parts in both directions. Without a gateway nothing changes. No public structure
changes.

- **New: `cerver_http_gateway_create ()`** and the other functions of `cerver/http/gateway/gateway.h`.
- **The path goes complete, with its prefix.** A gateway answers 400 to a path that its server could read as another
  one: `.` and `..`, `;`, a backslash, a fragment, one that is not valid UTF-8, raw or escaped, a destination that is a
  whole url, and the escapes of `/`, `\`, `.` and of the letters, the digits, `-`, `_` and `~`. The routes that are not
  of a gateway do not change.
- **It never repeats a `POST` or a `PATCH`** that could have been sent, nor any request with a part of its body sent.
- **It answers** 502 when the server fails, 503 without a server or a place, 504 when it takes too long, 501 to an
  `Upgrade` and 508 to a request that already went through it.
- **After three failures in a row a server is out for 10 seconds,** and then one request tries it.
- **With the servers of `https://`, a request whose time ends while it waits for a free connection** is answered with
  504, and counts as a failure of its server. `cerver_http_gateway_set_max_connections ()` has to be enough for the
  responses that take long.
- **New: `cerver_http_context_on_client_gone ()`** calls a method when nothing else can be sent to the client of a
  deferred request that its event loop completes. `cerver_http_response_stream_on_drained ()` does not change: it is
  only called after bytes were sent.

## 3.0b-42 (from 3.0b-41)

The HTTP client follows redirections and decompresses gzip. Both are off by default, and a client that does not turn
them on works as before.

- **`CerverHttpClientError` has `REDIRECTS` (15) and `ENCODING` (16)** at the end of its table:
  `CERVER_HTTP_CLIENT_ERROR_MAX` is 17.
- **New:** `cerver_http_client_set_max_redirects ()` and `cerver_http_client_set_gzip ()`.

## 3.0b-41 (from 3.0b-40)

The HTTP client speaks TLS, and its bodies go in pieces in both ways. A request to `http://` that uses none of it works
as before. No public structure changes.

- **The urls of `https://` are taken.** Before, `cerver_http_client_request_create ()` returned NULL for them. The
  certificate of the server is always verified, and nothing turns that off.
- **The default of `cerver_http_client_set_http2 ()` is `CERVER_HTTP_CLIENT_HTTP2_NEGOTIATE`,** a new value: the server
  chooses in `https://`, and `http://` still goes with HTTP/1.1.
- **`CerverHttpClientError` has `TLS` (12), `CERTIFICATE` (13) and `CANCELLED` (14)** at the end of its table:
  `CERVER_HTTP_CLIENT_ERROR_MAX` is 15.
- **The timeout of a request with a body in pieces is a time without activity:** it starts again with each piece, and
  stops while the request is paused. The one of any other request still counts until its response is complete.
- **The maximum size of a response does not apply to one that is given in pieces,** that is never kept in memory.
- **The address of a host is looked for once in each event loop:** the requests that ask for it in the meantime wait,
  each one within its own time. When it is not found, all the ones that waited fail with
  `CERVER_HTTP_CLIENT_ERROR_RESOLVE`.
- **A url whose host in brackets has a `/`, or whose host is followed by a `#`, is refused.**
- **New:** `cerver_http_client_set_tls ()`, `cerver_http_client_set_unclean_close ()`,
  `cerver_http_client_request_set_head_handler ()`, `cerver_http_client_request_set_body_handler ()`,
  `cerver_http_client_request_set_body_stream ()`, `cerver_http_client_request_write ()`,
  `cerver_http_client_request_write_end ()`, `cerver_http_client_request_pause ()`,
  `cerver_http_client_request_resume ()`, `cerver_http_client_request_cancel ()`,
  `cerver_http_client_request_reference ()`, `cerver_http_client_request_release ()`, `CerverHttpClientWrite` and
  `cerver_http_client_write_to_string ()`.

## 3.0b-40 (from 3.0b-39)

What a files cerver does behind a load balancer. No function of the API changes.

- **A files cerver behind a load balancer answers the requests of files with an error,** `CERVER_ERROR_GET_FILE` or
  `CERVER_ERROR_SEND_FILE`, that reaches the client that made them, and the methods of the application for the uploads
  do not run. The balancer ends the connection of a client that sends the bytes of a file.

## 3.0b-39 (from 3.0b-38)

How a response writes its head, how a file is sent and how an HMAC with SHA-256 is computed. No function of the API
changes, and the bytes of the responses and of the signatures are the same.

- **`cerver_http_response_send_file ()` opens the file without asking first whether it exists.** What it returns and
  what the client gets do not change, but the error that it logs can: a path that can not be reached because of the
  permissions of one of its directories logs `Failed to open ... to send it - errno 13`, where it logged
  `File ... not found!`. A path that names no file keeps its message.
- **The file of a response of HTTP/1.1 of a connection of an event loop is sent from the descriptor that was opened
  for it,** without a copy of it, and the connection closes it. That descriptor keeps `O_CLOEXEC`, that its copy did
  not have: a process that an application starts while that file is sent no longer inherits it. In HTTP/2 nothing
  changes: each frame of a file still has a copy of its descriptor, without `O_CLOEXEC`, and so does a video.
- **A path that names no file logs `Failed to open ... - errno 24` when the process has no descriptors left,** where
  it logged `File ... not found!`: the file is opened before anything else is known about it.
- **A key of a secret keeps the two hashes of its HMAC with SHA-256,** a little more than 200 bytes in each key, and
  that HMAC is computed with the SHA-256 of cerver and not with the one of OpenSSL. The ones with SHA-384 and SHA-512
  do not change.

## 3.0b-38 (from 3.0b-37)

The threads of the handlers of a client that connects again. No function of the API changes. A `Handler` has two new
fields, that only cerver sets: its size and the place of the other ones do not change.

- **The handlers of a client keep their thread until its teardown,** also while the client has no connections. The
  packets that were in the queue of a handler when the cerver closed the last connection are handled then, not when the
  client connects again. A client that connects again uses the same threads and the same data of its handlers.
- **`client_delete ()` waits for the threads of the handlers of the client,** and `client_set_app_handlers ()` and
  `client_set_custom_handler ()` for the one of the handler that they replace. A handler can delete its own client: its
  thread releases it when its method returns.
- **`client_teardown_async ()` cancels the connect backoff of the connections,** like `client_teardown ()`.
- **The `send_queue` of a `Connection` is set with `__atomic`,** so an application that reads the field reads it with
  `__atomic` too. Two handlers that call `connection_set_send_queue ()` for the same connection at once get the same
  queue, with the flags of the first one. Before, one of the queues could be lost with its packets.
- **A stream fails its next piece in the last second of the grace of a drain,** also an empty one, one of a response to
  a HEAD request and one whose client reads it. Its response is cut, and a handler that sends a stream without an end
  returns then. Before, one that sent its pieces with more than a quarter of a second between them could keep the memory
  of its cerver.

## 3.0b-37 (from 3.0b-36)

The zstd format, and the responses that are compressed with it. `libcerver.so` only adds symbols, and no public struct
changes.

- **New: `cerver/compression/zstd.h`,** that `cerver/compression/compression.h` includes: `cerver_zstd_compress ()`,
  `cerver_zstd_decompress ()` and a decompressor that takes a frame in pieces. The frames that need a dictionary or a
  window over 8 MB (RFC 9659) are rejected.
- **New: `cerver_http_set_compression_zstd ()`, `cerver_http_group_set_compression_zstd ()` and
  `cerver_http_endpoint_set_compression_zstd ()`.** They are off, and they only work in the endpoints that already
  compress their responses (`cerver_http_endpoint_set_compression ()`). With them, the entity tag that cerver writes
  for a response compressed with zstd ends in `-zstd`; the one that a handler sets does not change.

## 3.0b-36 (from 3.0b-35)

The body of a request can be taken while it arrives, instead of whole. `libcerver.so` only adds symbols, no public
struct changes, and nothing changes for the endpoints that do not ask for it.

- **New: `cerver_http_endpoint_set_body_streaming ()` and `cerver_http_group_set_body_streaming ()`.** The handler
  runs with the headers, and takes the body with a method (`cerver_http_request_body_receive ()`), that can be paused
  and resumed, or with a read that waits in a thread (`cerver_http_request_body_read ()`), also in the ones of an
  external pool.
- **In those endpoints,** with `CERVER_HANDLER_TYPE_EVENTS`, `cerver_http_request_body ()` has no value and a
  multipart body is not parsed; in any other cerver the body is still whole. The authentication runs before the body,
  also with `cerver_http_endpoint_set_authentication_with_body ()`, and it cannot read it. The request timeout is the
  time without anything that moves, and the after middlewares of a deferred request run in its event loop.
- **With `cerver_set_drain_timeout (cerver, 0)`** a client that sends slowly one of those bodies holds the stop of its
  cerver. Set a limit in production.

## 3.0b-35 (from 3.0b-34)

What a cerver, a balancer and a client do when they stop. No function of the API changes, but a `Connection` has four
new fields between the other ones: an application that uses its fields needs to be built again.

- **`client_connection_stop ()` and `client_connection_close ()` never delete the connection.** It is still the one of
  its client, that keeps running, and it can connect again. Before, a connection whose update thread waited for data
  was deleted by that thread. Use `client_connection_end ()` to delete it.
- **The socket of a client connection is closed by its update thread.** Both functions shut it down at once and return
  without a wait, so its peer sees the end as before, but its fd can stay open until that thread leaves its handler. A
  custom receive that ignores the shutdown keeps it open.
- **`client_connect ()` waits up to 5 seconds for the update thread of a connection that was stopped,** and it returns
  1 when that one is still in a handler. In a handler of that same thread it does not wait: the thread goes on with the
  new socket, and `client_connection_start ()` does not create another one.
- **`cerver_teardown ()` waits for the handlers of the admins before it releases the clients, the lobbies and the data
  of the cerver.** All of them share a wait of 4 seconds (`CERVER_DRAIN_GRACE_TIMEOUT`) after the timeout of the poll
  of the admins. When one does not end, the memory of the cerver is not released, like the one of a cerver that was not
  drained, and it logs a warning. A handler of the admins that waits for the end of a client does not get it.
- **The player of an admin leaves its lobby when the admin ends,** like the one of any other client.
- **`balancer_teardown ()` shuts down the connections with the services when its clients do not end in the drain
  timeout,** so a client that waits for a service that does not read ends. It also does it when a handler of the admins
  does not end. When a client or a handler still does not end, the memory of the balancer, its services and its client
  is not released, and it logs a warning.
- **An HTTP response that is still being sent when the time of the drain and three seconds of its grace passed is cut
  when its client does not read it, or reads it slower than it is sent,** also with a longer send timeout. In HTTP/2 a
  stream that waits for a window is enough, and its connection ends with all of its streams. In the last quarter of a
  second of the grace every response with something to send is cut, also one that starts then and whose client reads it.
  Before, the cerver was not drained with them: its memory was not released. A request whose handler still works and that
  has nothing to send is not cut, unless it is a stream of a connection that is. A drain timeout of 0 cuts nothing.
- **A request of a pipeline that comes after a response with a file is handled when the file left,** when the handlers
  run in the event loop. The process has one open file for each connection, not one for each request that waits. A file
  that ends before its length ends the connection, and the requests after it are not handled.
- **A response with a 1xx, a 204 or a 304 is sent without its body,** also when its handler gives it one (a text, a
  JSON, a file, a prepared response or a stream), and it logs a warning. Before, the client read it as the next response
  of the connection. A 1xx or a 204 has no `Content-Length` nor `Transfer-Encoding`; a 304 keeps the `Content-Length` of
  its handler.
- **A files cerver ends the connection of a client that asks to send a file with a header that is missing or not
  valid.** The client gets the same error as before, `CERVER_ERROR_SEND_FILE`, and then the end of its connection. A
  request that comes from a load balancer does not end it, because all the clients of the balancer share it. A cerver
  without files answers with the error, and the connection goes on.
- **The packets that `connection_send_packet ()` has of a peer of an UDP cerver are deleted when the peer is removed.**
  No thread sends them.
- **A cerver or a client with TLS does not start with a cipher that does not authenticate the peer or that does not
  encrypt,** when the application asks for it by its name in `tls_settings_set_ciphers ()`.

## 3.0b-34 (from 3.0b-33)

A pool whose requests are taken by the threads of the application, and the headers that only the cerver sets.
`libcerver.so` only adds symbols, and no public struct changes.

- **`cerver_http_response_set_header_with_name ()` returns 1 with `Connection`, `Content-Length` and
  `Transfer-Encoding`,** in any case, and the response does not change. It replaced the value of the cerver before. It
  is the last of the functions that take the name of a header: the other ones do it since the 3.0b-31 and the 3.0b-32.
  Do not set them: the cerver writes the ones that each response needs. `cerver_http_response_set_header ()`, that takes
  a `CerverHttpHeader`, does not change.
- **New: `cerver_http_pool_create_external ()`** creates a pool without threads, for a runtime that has its own ones.
  They take its requests with `cerver_http_pool_take ()`, and its endpoints have `cerver_http_pool_take_handler ()` as
  their handler. The pool is of the application: `cerver_http_pool_delete_external ()` releases it, after the teardown
  of its cerver.
- **New: `cerver_http_pool_set_queue_timeout ()`** sets how long a request waits for one of those threads until it is
  answered with 503, 32 seconds without it. The timeout of the request also ends that wait.

## 3.0b-33 (from 3.0b-32)

A log in JSON, the trace of each request, metrics of the application, and the ranges, the cache and the compressed files
of the static paths. An application that has an `HttpStaticPath` by value or that uses its `sizeof` needs to be built
again: it has new fields at its end.

- **The entity tag of every file changes once, and it is a strong one.** It was `W/"<size>-<mtime>"` and it is
  `"<size>-<hash>"`, with its two times in nanoseconds and its inode. A client asks for each file again one time. A
  change of its permissions or its links also changes it. A file that was modified in the last two seconds has a weak
  one. Do not compare its text.
- **The same file has another entity tag in each replica of a service,** because it has another inode there. A client
  that goes to another replica gets a 200 instead of a 304, and a download starts again instead of being resumed.
- **A file answers a `Range` with a 206,** or with a 416 when it does not have those bytes. It was a 200 with the whole
  file. It is so for a `GET` of a static path and for `cerver_http_response_send_file ()` with a 200, that also have
  `Accept-Ranges: bytes`. A 416 does not have the headers that the handler wrote. More than one range, or an `If-Match`
  or an `If-Unmodified-Since` that cerver does not check, get the whole file. The ranges of the videos do not change; a
  416 of them does not close the connection anymore.
- **`client_teardown ()` returns 1 in the `CLIENT_EVENT_CONNECTION_CLOSE` of a connection that the same thread ends,**
  in the handler of a packet that the application reads, like with `client_connect_to_cerver ()`, and in the events of
  an async connect or request. The client does not change. Use `client_teardown_async ()` there.
- **New: `cerver_log_set_format ()`** writes each line of the log as a JSON object, with the ids of its request. The
  text does not change.
- **New: `cerver_http_set_trace_context ()`** reads the trace id of the `traceparent` of each request, that is returned
  by `cerver_http_request_trace_id ()`. It is off by default.
- **New: `cerver_http_metric_counter ()`, `cerver_http_metric_gauge ()` and `cerver_http_metric_histogram ()`** add
  series of the application to the metrics of the cerver.
- **New: `cerver_http_static_path_set_cache_control ()`** sets the `Cache-Control` of the files of a static path.
- **New: `cerver_http_static_path_set_precompressed ()`** sends the files that the application already compressed with
  gzip, Brotli or Zstandard, the ones of the formats that it chooses. `cerver` does not compress them.

## 3.0b-32 (from 3.0b-31)

Memory and races of the clients and the connections that end while a packet of them waits for a handler. An application
needs to be built again when it uses the `sizeof` of a `Client` or of a `Connection`, or has one of them by value: both
have new fields. `libcerver.so` does not add functions.

- **The client and the connection of a packet can be used until the packet is deleted,** also in a handler that has its
  own thread and when they ended before the packet was handled. The socket of a TCP connection is closed: nothing is
  sent to it. `client_drop ()`, `client_connection_drop ()` and the functions that add connections to the client do
  nothing with them; `client_delete ()`, `connection_drop ()` and `connection_delete ()` are only for who owns them,
  never for the ones of a packet of a cerver.
- **The `delete_data` of a client can run in the thread of a handler,** when the last packet of a client that ended is
  deleted, so after `CERVER_EVENT_CLIENT_DROPPED` or `CERVER_EVENT_CLIENT_DISCONNECTED`. There, it runs without any lock
  of the cerver. The same for the data of a connection: its received data, its custom receive args and its auth data.
- **`client_delete ()` ends the connections of the client that are active,** and waits for their threads. In the thread
  of one of them, also in its `CLIENT_EVENT_CONNECTION_CLOSE`, it does not wait for that one: the client, its data and
  its packet handlers are released when that thread ends.
- **`CLIENT_EVENT_CONNECTION_CLOSE` can call `client_delete ()` or `client_teardown_async ()`,** also when it is of a
  `client_connection_close ()` or of a `client_connection_stop ()`. The event can be triggered again while the client
  ends, and only the first call does something: a second `client_teardown_async ()` returns 0 and does not create a
  thread, and a `client_teardown ()` returns 1 while another thread destroys the client.
- **A `client_teardown ()` that is refused does not change the client:** in the thread of one of its connections, it
  returns 1 before it ends the other ones, that were ended before, and the client keeps running.
- **The packets that are in the queue of a handler when it stops are deleted,** without being handled.
- **In an UDP cerver, a datagram from the address of an authenticated peer without its token does not count as one of
  the bad packets of the peer.** It is dropped, and it still counts in the stats of the cerver.
- **In an UDP cerver, `cerver_set_check_packets ()` and `cerver_set_on_hold_check_packets ()` check the version of each
  datagram,** like in TCP, and `client_set_check_packets ()` in an UDP client. All are off by default.
- **A HTTP cerver that was created without memory for its routes does not start:** `cerver_start ()` returns an error,
  also `cerver_http_routes_compile ()`.
- **`cerver_http_add_responses_header_with_name ()` and `cerver_http_prepared_set_header_with_name ()` return 1 with
  `Connection`, `Content-Length` and `Transfer-Encoding`,** in any case, like
  `cerver_http_response_add_header_with_name ()` since the 3.0b-31.
- **`libcerver.so` has a `SONAME`,** `libcerver.so`, without a version. An application that was linked with a path needs
  the library in the paths of the loader when it is built again.

## 3.0b-31 (from 3.0b-30)

Limits for each client, a health listener in its own port, hidden static files and downloads that can fail.
`libcerver.so` only adds symbols, and nothing of the new costs a request until it is used.

- **The hidden files of a static path are not served:** a path with a part that starts with a dot, like `/.env` or
  `/.git/config`, is answered as one that does not exist, also when it is a link to one. `/.well-known` is still
  served. `cerver_http_static_path_set_hidden_files ()` serves them again; a volume of a ConfigMap or of a Secret of
  Kubernetes needs it, because its files are links to a hidden directory.
- **`cerver_http_response_add_header_with_name ()` returns 1 with `Connection`, `Content-Length` and
  `Transfer-Encoding`,** in any case: only the cerver says where a response ends.
- **A multi-part request to a route that does not take them is answered with 415,** before its body. A route takes them
  with `HTTP_ROUTE_MODIFIER_MULTI_PART`, of its own or of its group, or with its own handlers for the parts. A route
  that authenticates with a value of the body needs it too.
- **The type of a content has no case and can have parameters:** `cerver_http_content_type_with_mime ()` and
  `cerver_http_content_type_is_json ()` find `Application/JSON; charset=utf-8`, and a form with parameters is read.
- **The params of a part can be quoted strings:** a `;`, a `=` or an escaped quote inside the name of a part or of a
  file is part of it. Any other backslash is kept.
- **The name of a saved file has up to 251 bytes:** a longer one is cut, with its extension when it has up to 16.
- **A file of a request without an uploads path is dropped,** it is no longer the value of its part.
- **The preflight of an admin route from an allowed origin is answered without its authentication.** The other requests
  need it, like before.
- **The headers of each part of a multipart body have the limit of `cerver_http_set_max_header_size ()`,** its filename
  included: a part over it is answered with 431.
- **`cerver_http_request_files_count ()` and `cerver_http_request_values_count ()` count past 255.**
- **`client_broadcast_to_all_avl ()` only sends to a node that is in the tree of the clients of the cerver.** With any
  other node nothing is sent, and an error is logged.
- **New: `CerverHttpLimiter`.** A client over its rate gets a 429, and a request without a place a 503, both with
  `Retry-After`. The health and the admin endpoints, and OPTIONS, do not count.
- **New: `cerver_http_set_health_listener ()`** answers `GET /health` and `GET /ready` in its own port and thread. The
  cerver does not start when that port is not available.
- **New: `cerver_http_response_stream_abort ()`** cuts a stream whose handler could not produce the rest.
- **New: `cerver_http_set_max_response_headers_size ()`,** the most bytes of the headers of a response, 16 KiB by
  default.
- **New: `cerver_http_set_video_chunk_size ()`,** what a range without an end of a video sends, 2 MiB by default.
- **A deferred request that asked for a `100 Continue` and that nobody completes in time is answered with 503,** or with
  504 when its verdict is missing, like the other ones. Its connection only ended.
- **A deferred request that nobody completes while the response before it still waits for its client is not answered:**
  its connection ends, and the 503 is never in the middle of that response.
- A stream to an HTTP/1.0 client that fails ends with a reset.
- **New: `cerver_http_part_original_filename ()`** returns the filename as the client sent it. It is not safe as a
  path: `cerver_http_part_filename ()` still returns the sanitized one.
- **New: `cerver_version_get ()`** returns the version of the library that is loaded.
- **New: `cerver_broadcast_to_all_clients ()`** sends a packet to every client. It does not hold a lock of the cerver
  while it waits for a client that does not read.

## 3.0b-30 (from 3.0b-29)

Fixes of the cervers and of the HTTP clients, also the ones of the 2.0.1. The functions and their signatures are the
same. `FileCerver` and `CerverUdp` have a new field at their end, `min_receive_rate` and `drops`, and `Cerver` has
`start_failed`: build the applications again.

- **The HTTP client only sends a request again when its method is idempotent:** GET, HEAD, OPTIONS, TRACE, PUT and DELETE.
  Any other one, like a POST, is sent once more only when none of its bytes left; if some did, it fails with
  `CERVER_HTTP_CLIENT_ERROR_RECEIVE` or `CERVER_HTTP_CLIENT_ERROR_SEND`, and the application decides.
- **The default headers of a cerver are set before it starts.** The functions that set them return 1 after that.
- **A preflight whose headers do not fit in its response is answered with 431,** not with a response without them.
- **A header with a long value is sent whole.** The functions that format one no longer have a limit of their own.
- **A response that could not get all of its headers is answered with 500,** and a request that the cerver has no memory
  for is too: before, one of its own headers was answered with 431, and its route with the catch all handler.
- **An upload to a files cerver has a minimum rate,** of 1024 bytes per second by default, also with TLS. The waits for
  the client can take 4 receive timeouts of its connection, 20 seconds by default, and one second more for each 1024
  bytes that came; then the connection ends. The time of the disk does not count. Use
  `file_cerver_set_min_receive_rate ()` to change it, and 0 for no minimum. A custom upload handler and the files that a
  client receives have no minimum.
- **A multi-part body with only its last boundary is an empty form:** its handler runs, without parts. It was a 400.
- **A saved file of a form can only be moved once.** The next move of the same part returns 1.
- **`cerver_start ()` returns 1 after a start that failed.** It returned 0 without starting. Create another cerver to try
  again. After a `cerver_shutdown ()` it returns 0, as before.
- **`client_drop ()` in an UDP cerver does not wait:** the thread that receives the datagrams removes the peers of the
  client after the one that it handles, or when its poll ends. The `delete_data` of the client runs in that thread, or in
  the one of the last handler that still has a packet of the client.
- **`client_connection_remove ()` returns 1 for the peer of an UDP cerver,** and `client_disconnect ()` on a client that a
  cerver accepted asks for its end: the cerver removes it.
- **`client_drop ()` takes the player of a client without connections out of its lobby,** with a
  `CERVER_EVENT_LOBBY_LEAVE`.
- **`player_broadcast_to_all ()` sends without the lock of the game cerver.** A player that leaves while a packet is sent
  can still get it. A thread that calls it with `game_cerver_lock ()` keeps the lock, as before.
- **The data of a game is released after the packet handlers of its lobby return,** when one of them is running at the
  end of the lobby: `lobby_teardown ()` can return before its delete method runs.
- A file that grows while it is sent is sent up to the size of its `Content-Length`.

## 3.0b-29 (from 3.0b-28)

A connection that a cerver receives from is closed and removed by the thread that receives from it. What changes for
code of the 3.0b-28:

- **`client_drop ()` and `client_connection_drop ()` can return before the end:** while a thread of the cerver
  receives from the connections they are asked to end, and the last of those threads deletes the client. The
  `delete_data` of the data of the client then runs after the call and in another thread: what it uses can not be
  released right after it.
- **`client_connection_remove ()` and `client_connection_unregister ()` return 1 for a connection that a thread of the
  cerver already receives from**, or that is ending: the caller does not own it, and `client_connection_drop ()` ends
  it. The actions of `CERVER_EVENT_CLIENT_SUCCESS_AUTH`, `CERVER_EVENT_CLIENT_CONNECTED` and
  `CERVER_EVENT_CLIENT_NEW_CONNECTION` that run without their own thread can still take the connection of their event.
- **`connection_end ()` out of the handler of a packet or request of that same connection asks for its end** and does
  not wait: its sock fd is valid until the thread that receives from it closes it. `client_connection_stop ()` and
  `client_connection_close ()` do the same with a connection that a cerver receives from. The other end sees the
  close at once, and the client leaves the cerver when the handler that the thread of its poll runs returns.
- **A client that is ending does not get more connections or a player**, and `CERVER_EVENT_CLIENT_DISCONNECTED` is
  triggered once for it.
- **`CERVER_EVENT_CLIENT_DROPPED` is also triggered for a client whose last connection ends in another thread while the
  action of one of its events runs**, once the action returns. It is not when the action took that connection out. The
  2.0 does not trigger it in any of the two cases.
- **With TLS, a connection that authenticates with the token of a client when the main poll is full stays on hold:** it
  gets the error of a failed authentication (`CERVER_EVENT_CLIENT_FAILED_AUTH`) and it can authenticate again, as in the
  clear. In the 3.0b-28 it was closed.
- **A connection that has not authenticated yet does not resync its stream:** it is read one packet at a time.
- **`Connection` has `received`, and it is smaller:** `ReceiveHandle` loses `receive`, `carried` and `carried_size`.
  `Cerver` loses `poll_reserved_connections` and `CerverReceive` loses `handoff`. Code that reads the fields of any of
  them has to be compiled again.
- **Private functions that are gone:** `client_register_to_cerver_unpolled ()`, `cerver_poll_reserve ()`,
  `cerver_poll_release ()`, `cerver_poll_register_connection_reserved ()` and `receive_handle_carry ()`.

## 3.0b-28 (from 3.0b-27)

TLS in the TCP cervers that are not web ones (L8b of the roadmap): `cerver_set_tls ()` and `cerver_listener_set_tls ()`
work with the types CUSTOM and FILES, with the handlers POLL and THREADS, and with the connections on hold. A cerver
without TLS does what it did. What changes for code of the 3.0b-27:

- **What still does not serve TLS fails its start:** `cerver_start ()` returns 1, without listening, for a game cerver, a
  load balancer, a cerver with admins, a web one without `CERVER_HANDLER_TYPE_EVENTS` and any other one with it.
- **`packet_route_between_connections ()` returns 1 for a connection with TLS:** it moves the bytes of the fds with
  `splice ()`, and the ones of a socket with TLS are records. Nothing is sent and nothing is read.
- **With TLS, the first event of a connection runs in a thread of the thpool `tls`:** `CERVER_EVENT_CLIENT_CONNECTED`
  without auth and `CERVER_EVENT_ON_HOLD_CONNECTED` with it, unless the event has its own thread. Two or more can run
  at the same time, and one that is dropped after its trigger still runs once.
- **With TLS, a custom receive reads with `socket_receive ()`** (new, public) and asks `socket_pending ()` (new,
  public) before it waits for the fd: a `recv ()` on the fd gives records.
- **`Cerver`, `CerverReceive`, `Connection`, `ReceiveHandle` and `Socket` grow:** cerver allocates them, but
  code that reads their fields has to be compiled again. `Socket.tls` is NULL in the clear.
- **`Client` grows** with `tls` at its end, and `client_set_tls ()` is new: every TCP connection of the client runs a
  handshake after its `connect ()`, and nothing of it goes in the clear. It returns 1 for a client that already has
  TLS and connections: in 2.x (`nightly`) it replaces the TLS of the next ones.
- **`client_connection_register ()` and `client_connection_add ()` set the client of the connection**, as
  `client_connection_create ()` does, and `client_connection_unregister ()` and `client_connection_remove ()` take it
  out. `client_connect ()` refuses a TCP connection that is not of the client when the client or its owner has TLS, and
  one that connected for a client with TLS never connects without it (`Connection.tls_required`).
- **A connection that is taken out of its client belongs to who took it out** (`client_connection_unregister ()`,
  `client_connection_remove ()`), or to who started it without a client that has it. The end of its thread only closes
  it, and it is deleted with `connection_delete ()`, that waits for that thread. Both methods find it by its address,
  and return 1 for one that is already ending: the client deletes it.
- **The end of a connection does not wait for the events and the errors of the client that have their own thread**
  (`create_thread`), as before: their action must not use the connection after it. `client_teardown ()` waits for them.
- **`cerver_receive_internal ()`**, `CERVER_PRIVATE`, takes the `SocketReader` of the poll thread that calls it.

## 3.0b-27 (from 3.0b-26)

The game cervers and the polls of their connections. The functions and their signatures are the same.

- **A client that is ending does not get a player:** `lobby_join ()` returns 1 and `lobby_create ()` returns NULL. A client
  that is in a lobby does not get another one either: `lobby_create ()` returns NULL.
- **The max of `cerver_set_poll_fds ()` is for the new connections.** The ones that come back from the poll of a lobby
  always have a place, so the main poll can have more connections than its max until some of them end.
- **A lobby whose poll fails ends,** with `CERVER_EVENT_LOBBY_DESTROY`, and the cerver receives again from its players.
  An application that uses a lobby after it was started takes its own reference before, with `lobby_reference ()`.
- `Connection` has a new field, `leaving`, that only the cerver sets. The other fields stay where they were.

## 3.0b-26 (from 3.0b-25)

HTTP/2 in the HTTP client (L7c of the roadmap), in clear text with prior knowledge: many requests at once in each
connection. A client only speaks it when it is asked to, so one that does not call `cerver_http_client_set_http2 ()`
keeps HTTP/1.1. `libcerver.so` only adds symbols. What changes for code of the 3.0b-25:

- **New, off by default: HTTP/2 in a client.** `cerver_http_client_set_http2 ()` with
  `CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE`, before the first request of the client, and
  `cerver_http_client_response_protocol ()` tells what a request was sent with. A server that does not speak HTTP/2
  fails every request: the client does not go back to HTTP/1.1. There is no HTTP/2 over TLS in the client.
- **`CERVER_HTTP_CLIENT_ERROR_REFUSED` (11) is a new value of `CerverHttpClientError`,** only for HTTP/2: the server
  said that it did not process the request, so it is safe to send it again. A `switch` over every error needs its case.
- **A request that its server did not process is sent again by the client,** in the time that it has: up to 3 times
  when it was refused or when its connection processed nothing, and up to 128 in total. One whose connection ended
  without a GOAWAY frame, after it was sent, fails with `CERVER_HTTP_CLIENT_ERROR_RECEIVE` and is never sent again,
  whatever its method; HTTP/1.1 still sends once more a request that found closed a connection that was kept.
- **The limit of `cerver_http_client_set_max_connections ()` counts connections, not requests:** with HTTP/2 each one
  carries up to what its server takes, 128 at most, and the requests wait only when all of them are full. After a
  server ends a connection with requests that it did not process, the next ones start with fewer requests.
- **`cerver_http_client_get_reused ()` also counts, in HTTP/2,** the requests of a connection that already served others.

## 3.0b-25 (from 3.0b-24)

- **New: the priorities of HTTP/2** (RFC 9218). The responses of a connection are sent by their urgency, with the
  `priority` header of their requests and the PRIORITY_UPDATE frames of their client; the ones of a client that sends
  neither take turns, as before. `cerver_http_endpoint_set_priority ()`, `cerver_http_group_set_priority ()` and
  `cerver_http_response_set_priority ()` are used instead of what the client asked for, and so is a `priority` header
  that a response already had. The SETTINGS frame of the cerver has `SETTINGS_NO_RFC7540_PRIORITIES`.
- **New: WebSocket over HTTP/2** (RFC 8441). A cerver that serves HTTP/2 takes the connections of its WebSocket
  endpoints also in a stream, without a change in the application: its SETTINGS frame has
  `SETTINGS_ENABLE_CONNECT_PROTOCOL`, and a CONNECT with the protocol `websocket` is answered with 200. It was
  answered with 501 before, as any other CONNECT still is. A tunnel is one of the streams of `max_concurrent_streams`,
  and a connection has up to 32 of them at once: the next one gets a 503. The new `Http2Settings::max_web_sockets`
  changes it, and 0 leaves only the limit of the streams. Its `on_upgrade ()` sees a GET without `Sec-WebSocket-Key`;
  an answer with 2xx that the application sends there by itself is sent as 403, because it would open the tunnel.
- **The connections of HTTP/2 share the pools:** when the requests of many connections wait for a place in a pool, the
  connections take turns, and one that already has its part of the threads, half of them by default, goes after the
  others. Before, a place was of the request that arrived first. A connection that is alone still uses the whole pool.
  The new `Http2Settings::pool_share` is the part, in percentage: 100 is the order of before, and 0 is not valid, so
  the settings are filled with `cerver_http_http2_settings_init ()` first.
- **A response of HTTP/2 that is not sent in its send timeout is reset with `CANCEL`** (it was `INTERNAL_ERROR`). It
  counts in the new `Http2Stats::n_timeout_streams`; it counted in `n_stream_errors` before. `Http2Stats` is larger: what uses it
  is compiled again.
- **A response of HTTP/2 that waits for its turn gets its send timeout again** when the other responses of its
  connection were sent meanwhile: up to four times in a row, and once in the whole response while its handler runs. A
  thread waits for its client up to two send timeouts there.
- **`cerver_http_context_complete ()` returns 1 for every request of HTTP/2 whose client left**, also when its handler has
  not returned: it could return 0 before.
- **All the connections of a player are of its lobby,** also the ones that its client adds after it joined: with
  `CERVER_HANDLER_TYPE_POLL` the thread of the lobby receives from them, and with both handler types the player leaves
  the lobby when any of them ends.
- **The players of a lobby are released when the lobby ends,** a reference to the lobby does not keep them.
  The end of the game type and `CERVER_EVENT_LOBBY_DESTROY` read them with `game_cerver_lock ()`.
- **A lobby can be torn down with the lock of the game cerver,** as in the actions of its game type. When a thread of
  the lobby still runs, `lobby_teardown ()` returns 0 before the lobby ended: that thread runs the end of the game type
  and `CERVER_EVENT_LOBBY_DESTROY`, and releases the game data, so what they use must not be released when it returns.
- **The action of a player that joins, or the init of the game type, can end the lobby:** the request is answered with
  an error, and `CERVER_EVENT_LOBBY_CREATE` or `CERVER_EVENT_LOBBY_JOIN` is not triggered, only
  `CERVER_EVENT_LOBBY_DESTROY`.
- **`cerver_teardown ()` waits for the lobbies that are ending in any thread,** without a timeout. It returns 1, without
  a teardown, in a thread that has the lock of the game cerver, or that runs one of its lobbies or the end of one.
- Only `lobby_new ()` and `lobby_create ()` create a `Lobby`: the library keeps data next to it.

## 3.0b-24 (from 3.0b-23)

TLS in the server (L8a of the roadmap): a web cerver with `CERVER_HANDLER_TYPE_EVENTS` serves TLS in its event
loops, with HTTP/1.1, HTTP/2 and WebSockets over it. The names of `cerver/tls/` are new; a cerver without
`cerver_set_tls ()` nor `cerver_listener_set_tls ()` works as before. What to know to use it:

- **Only a web cerver with event loops serves TLS.** `cerver_set_tls ()` succeeds in any TCP cerver, but
  `cerver_start ()` returns 1 without listening when the cerver is not a web one with `CERVER_HANDLER_TYPE_EVENTS`,
  or when it has admins: their connections would not use it. A custom, game, files or balancer cerver and the clients
  get TLS in a later version.
- **The protocol of a connection with TLS is the one of its handshake (ALPN), never guessed.** A port with TLS
  does not speak HTTP/2 in clear text nor takes the preface of HTTP/2 from a client that did not choose `h2`: that
  client gets the response of HTTP/1.1 for a request that is not valid. A cerver that serves HTTP/2
  (`cerver_http_set_http2 ()`) offers `h2` before `http/1.1` when its settings have no protocols; a cerver that does
  not serve it and whose settings offer `h2` starts without it, with a warning, and does not start when `h2` was its
  only protocol. `cerver_http_set_http2 ()` is read when the cerver starts: turning HTTP/2 off afterwards fails the
  session of each client that chooses `h2`.
- **A cerver whose settings only offer `h2` rejects a client that does not use ALPN** (`TlsStats.alpn_missing`).
- **HTTP/2 over TLS follows RFC 9113 section 9.2:** TLS 1.2 is the oldest version that a cerver takes, without
  compression nor renegotiation, and `h2` is not chosen over a cipher of TLS 1.2 without forward secrecy or without
  AEAD, also when the settings of the cerver take that cipher; the connection is then one of `http/1.1`, or its
  handshake fails when `h2` was the only protocol of its client.
- **WebSockets over TLS (`wss`) are only in the server:** the client of WebSocket still takes only `ws://`. Each turn
  of a connection gives its handlers one record of TLS, 16 384 bytes at most, where a connection without TLS gives one
  read of its socket, 65 536. The counters of a connection (`total_bytes_received`, `_sent`) and the ones of its
  messages count plaintext, as the ones of HTTP over TLS.
- **Each listener can have its own TLS or none:** `cerver_listener_set_tls ()`, `cerver_listener_disable_tls ()`,
  `cerver_listener_has_tls ()`, `cerver_listener_tls_get_stats ()`, `cerver_listener_tls_set_reload_signal ()` and
  `cerver_listener_tls_set_reload_watch ()`. The signal and the watch of the cerver do not reload the TLS of a
  listener; `cerver_tls_reload ()` reloads all of them, and returns 1 when one kept its previous certificates.
- **`cerver_set_tls ()` returns 1 for a cerver whose TLS started and has not ended** (after `cerver_shutdown ()`
  without `cerver_teardown ()`). **`cerver_tls_reload ()` returns 1 once the TLS of the cerver ended,** and the end of
  a cerver waits for the reloads that the application asked for from other threads and that still run.
- **A key with a password does not start a cerver,** and nobody is asked for it in the terminal.
- **The sessions of TLS are of a name (SNI) and of a listener with its own TLS:** a client that offers a session with
  another name has a whole handshake. Replicas that share the keys of their tickets resume the sessions of each other
  when they add their listeners in the same order; their ports do not matter. With early data
  (`tls_settings_set_early_data ()`) the sessions of TLS 1.3 are kept in the memory of the cerver, each one for one use:
  they are not resumed by another replica nor after a reload.
- **`tls_settings_set_early_data ()` returns if it kept its value:** 1 with more than `TLS_EARLY_DATA_MAX_SIZE` bytes
  (65536), and nothing changes.
- **A request with bytes in the early data (0-RTT) of its connection is marked,** each one and not only the first, and
  the ones that are not safe to repeat get a 425.
- **A request of HTTP/2 for a host that its connection does not have gets a 421:** when its client sent SNI, and the
  host is not the name of the SNI nor one of the certificate of the connection. HTTP/1.1, a client without SNI and a
  host that is an IP are not judged.
- **The certificate of a client is checked in each request where a route requires it:** once it expires it counts as
  absent, the request gets a 403 and its connection ends. A reload that changes the authorities does not end the
  connections that are open.
- **`cerver_http_set_https_redirect ()` and `cerver_http_set_hsts ()`** are off unless they are called.
- **`cerver_http_context_client_state ()` looks at the socket of the client, also with TLS:** a client that ended
  its session (its close_notify) and did not close its socket yet is still `HTTP_CLIENT_STATE_CONNECTED`.
- **The end of a cerver waits for the connections that did not end their handshake,** as it waits in clear text for the
  ones that sent nothing yet: until the timeout of the handshake
  (`tls_settings_set_handshake_timeout_milliseconds ()`), or the drain timeout when it is shorter. The default is about
  8 seconds, and `docker stop` gives 10 by default: with a longer timeout, give the container more time.
- **A connection that takes TLS records of 256 bytes costs about 3 % more** than with a turn without a limit of reads:
  the limit leaves time for the other connections of its loop.

What changes for the code of the 3.0b-23:

- **`HTTP_ROUTE_AUTH_TYPE_CERTIFICATE` and `HTTP_STATUS_TOO_EARLY` are new values** of their types: a `switch` that
  handles all of them without a `default` warns.
- **New fields (ABI), so build again what uses the headers:** `Cerver.tls`, `Cerver.listener_tls`,
  `CerverListener.tls`, `HttpRequest.tls`, and the ones of `HttpConnection`, `EventLoop` and `CerverHttpWebSocket`.
- Tests: `test/autobahn/run.sh` has the mode `secure` (`MODES=secure`: the fuzzingclient over `wss://`), that the CI
  runs in its own job of `scheduled.yml`; the three tests of `test/http/secure.c` that measure a busy loop do not
  run when `TEST_TIME_SCALE` is set (under valgrind).

## 3.0b-23 (from 3.0b-22)

Only behavior changes, no name does:

- **`cerver_http_set_http2_settings ()` does not take an `initial_window_size` of 0**: it returns 1 and keeps the
  settings that the cerver had. A stream needs a window to receive the body of its request.
- **The headers timeout of HTTP/2 also covers a frame that did not arrive whole**: its time counts from its first bytes,
  and it ends the connection with a GOAWAY frame with `CANCEL`, as a header block without its last frame. The DATA frames
  of a body that is being received have the times of its request.
- **The streams of an HTTP/2 connection that fails end at that moment**: their requests do not wait for its GOAWAY frame.
- **A file that is cut while it is sent over HTTP/2 only resets its stream** with `INTERNAL_ERROR`, when what is left of
  its response is more than the frame that found it short. The other streams of the connection go on.
- **The Close of a WebSocket is answered after its handlers took the messages that came before it**, up to its close
  timeout: `cerver_http_web_socket_send ()` still works in those handlers.
- **A multi-part body without its last boundary is answered with 400** and its handler does not run; the files that it had
  saved are removed. A multi-part `Content-Type` without a boundary is also answered with 400, whatever its case and
  its spaces.
- **`cerver_http_response_send_file ()` and `cerver_http_response_send_video ()` open their file before they write the
  head**: one that is not a regular file, or that can not be opened, returns 1 and the request is not answered. A static
  file that can not be opened is answered with 500. `cerver_http_response_send_video ()` answers a HEAD request with
  the head of the whole file.
- **A request without memory for the values of its query or of its body is answered with 500** and its handler does not run.
- **An event or an error of a cerver with `drop_after_trigger` is unregistered before its action runs**: the action can
  register another one of the same type, that stays.
- **A `CERVER_TYPE_CUSTOM` cerver only answers the requests for files when its data is a files cerver**, the one whose
  delete method is `file_cerver_delete ()`: the others answer them with an error.
- **A file that `cerver_http_part_move_file ()` moved is not removed with its request**, and neither is what took its
  first path.

## 3.0b-22 (from 3.0b-21)

HTTP/2 in the event loops (L7a of the roadmap, RFC 9113 with HPACK, RFC 7541), written by cerver: the requests of its
streams go to the same handlers as the ones of HTTP/1.1. A cerver only serves it when it is asked to, so one that does
not call `cerver_http_set_http2 ()` keeps its protocol. `libcerver.so` only adds symbols. What changes for code of the
3.0b-21:

- **New, off by default: HTTP/2.** `cerver_http_set_http2 (http, true)` before the cerver starts takes as HTTP/2 the
  connections that begin with its preface (prior knowledge, in clear text); the other ones of the same port are of
  HTTP/1.1. `cerver_http_set_http2_settings ()` with `Http2Settings` sets what the clients are told and the limits, and
  `cerver_http_get_http2_stats ()` copies the `Http2Stats`. There is no upgrade from HTTP/1.1 (`Upgrade: h2c`, that
  RFC 9113 deprecates), no HTTP/2 over TLS, no push and no WebSocket over a stream.
- **A connection whose first bytes are not the preface of HTTP/2 is one of HTTP/1.1:** an invalid preface is answered
  as a request of HTTP/1.1 (400, 501 or 505) and not with a GOAWAY frame. It is the one case of h2spec that does not
  pass (3.5, case 2, in clear text: h2c), and it is on purpose: the port serves both protocols.
- **The limits of a request are the ones of HTTP/1.1, and `Http2Settings::max_buffered_size` too** (2^25 bytes by
  default): the bodies of a connection that are kept in memory have it as their limit, and a larger one is answered with
  413 also when its endpoint takes it with HTTP/1.1. The files of a multipart that are saved to the disk do not count.
- **The headers timeout also limits a header block of HTTP/2,** counted from its first frame: the frames that continue
  it do not renew it, and a connection whose block does not end in time ends with a GOAWAY frame with CANCEL. When it
  is disabled, the timeout of the request is used.
- **The send timeout limits a response of HTTP/2 as one of HTTP/1.1:** it is the time of all of its sends together, so
  a long download needs a longer one (`cerver_http_set_send_timeout_milliseconds ()`). A stream gets it again when its
  windows are open and at least 16 KB of its body left meanwhile, because it shares its connection with others.
- **The DATA frames that a cerver sends have at most 16 KiB,** also for a client with a larger SETTINGS_MAX_FRAME_SIZE:
  the streams of a connection take turns, one frame each.
- **The routes decide before the files of the static paths:** a file is not served when its path inside its static
  path, the one of the url or the real one of a symbolic link, is the one of any route that the listener serves with an
  endpoint for the method of the request, also a param or a wildcard when a more specific route has the path with other
  methods, whatever the case of its letters (ASCII) in a disk that does not distinguish it; a HEAD also takes the GET.
  The path of an endpoint without params is not the one of a file in any listener, also when only another one serves it. A
  url that only the disk takes as the one of the endpoint is answered as one without a file.
- **A url with an empty segment, "." or ".." is never the one of a file** (`//app.js`, `/./app.js`), also without a
  route for it.
- **A connection ends when the file of its response is shorter than the length that its head said:** the bytes that the
  file has are sent, and no other response goes after them.
- **The failed auth events have no connection when it was dropped:** `CERVER_EVENT_CLIENT_FAILED_AUTH` and
  `CERVER_EVENT_ADMIN_FAILED_AUTH` have a NULL `connection` after the last try of `max_auth_tries`, with credentials and
  with session tokens, so an action has to check it before it uses it.
- **The next bytes of a received file have a deadline,** as in the 1.9.7: 4 times the receive timeout of its socket, or
  20 seconds when the socket has none. It starts again with every byte that is received.
- **A received file that fails with bytes still to come ends its connection,** in a cerver and in a client, and what the
  connection already received is discarded, because what follows can not be told apart from the packets. A path that
  `file_receive_actual ()` can not open leaves the connection as it was. A file whose last bytes can not be written is
  an error, and it is removed.

## 3.0b-21 (from 3.0b-20)

The WebSockets over the event loops (L9 of the roadmap): a connection of the server and a client have no thread of
their own, a send never waits for its peer, and every name of WebSocket starts with `cerver_http_`. There is no
compatibility layer. What changes for code of the 3.0b-20:

- **The names.** `http_web_socket_*` is `cerver_http_web_socket_*`, `HttpWebSocket*` is `CerverHttpWebSocket*` and
  `HTTP_WEB_SOCKET_*` is `CERVER_HTTP_WEB_SOCKET_*`, in every type, method, enumerator and macro. The ones that
  also changed their shape:

  | Before | Now |
  |---|---|
  | `http_cerver_set_web_socket_max_connections ()` | `cerver_http_set_web_socket_max_connections ()` |
  | `http_cerver_web_socket_get_stats ()` | `cerver_http_web_sockets_get_stats ()` |
  | `http_cerver_web_socket_count (http, room)` | `cerver_http_web_socket_count (http, target)` |
  | `http_cerver_web_socket_broadcast (http, room, except, …)`, `http_endpoint_web_socket_broadcast ()` | `cerver_http_web_socket_broadcast (http, target, …)` |
  | `http_cerver_web_socket_for_each (http, room, …)` | `cerver_http_web_socket_for_each (http, target, …)` |
  | `http_cerver_set_web_socket_broadcast_timeout_milliseconds ()` | gone: a broadcast waits for no one |
  | `http_web_socket_get_http_cerver ()` | `cerver_http_web_socket_get_http ()` |
  | `cerver_http_{endpoint,group}_set_web_socket_{max_message,protocols,compression,compression_options,origin_check,ping_milliseconds,close_timeout_milliseconds,send_timeout_milliseconds} ()` | `cerver_http_{endpoint,group}_get_web_socket_settings ()` and `cerver_http_web_socket_settings_set_* ()` |
  | `http_web_socket_client_set_{handlers,protocols,compression,compression_options,max_message,ping_milliseconds,close_timeout_milliseconds,send_timeout_milliseconds} ()` | `cerver_http_web_socket_client_get_settings ()` and `cerver_http_web_socket_settings_set_* ()` |
  | `http_web_socket_client_create ()` | `cerver_http_web_socket_client_create (cerver)`, NULL for a client without a cerver |
  | `http_web_socket_client_connect ()` (it waited for the handshake), `http_web_socket_client_connect_async ()` | `cerver_http_web_socket_client_connect ()`, that never waits |
  | `http_web_socket_client_set_data (client, data)` | `cerver_http_web_socket_client_set_data (client, data, delete_data)` |

  `cerver_http_endpoint_set_web_socket ()`, `cerver_http_group_set_web_socket ()` and
  `cerver_http_group_web_socket_add ()` only change the type of their handlers.

  The compression of the connections (`cerver/http/websockets/deflate.h`) only takes the prefix:
  `http_web_socket_deflate_*` is `cerver_http_web_socket_deflate_*` (the budget, `_cost ()` and `_bound ()` of the
  3.0b-18 included), `HttpWebSocketDeflate*` is `CerverHttpWebSocketDeflate*`, and `HTTP_WEB_SOCKET_DEFLATE_*` and
  `HTTP_WEB_SOCKET_INFLATE_*` are `CERVER_HTTP_WEB_SOCKET_DEFLATE_*` and `CERVER_HTTP_WEB_SOCKET_INFLATE_*`. The
  header includes `cerver/http/websockets/codes.h` for the role, not `frame.h`.

- **A send never waits for its peer.** `cerver_http_web_socket_send ()`, `_send_text ()`, `_send_binary ()`,
  `_send_begin ()`, `_send_write ()` and `_send_end ()` (and the three of a client) put their message in the queue of
  its connection, that its event loop sends, and return a `CerverHttpWebSocketSendResult` instead of a `u8`:
  `QUEUED` (0, the old success), `BACKPRESSURE` (taken, with the queue over half of its size), `REJECTED` (the
  queue had no place: not taken), `CLOSED`, `FAILED` and `BUSY`. Code that tested `!send ()` still works for a
  message that was taken without pressure; `cerver_http_web_socket_send_result_taken ()` is the test of both.
  A send of a connection that ended returns `CLOSED` (it was 1).
- **The queue.** Each connection has `CERVER_HTTP_WEB_SOCKET_DEFAULT_QUEUE_SIZE` bytes (2^20) of data that waits
  (`cerver_http_web_socket_settings_set_queue_size ()`), and `cerver_http_web_socket_settings_set_overflow ()` says
  what a message that does not fit does: `CERVER_HTTP_WEB_SOCKET_OVERFLOW_REJECT` (the default) or
  `CERVER_HTTP_WEB_SOCKET_OVERFLOW_CLOSE` (the connection is closed with 1008 and the data that waits is dropped).
  `cerver_http_web_socket_get_buffered_size ()` returns what waits, and the new handler `on_drain ()`, **the last
  field of `CerverHttpWebSocketHandlers`**, tells once that the queue has no data again after a send that met its
  pressure. A table of handlers that is initialized by position needs one more value.
- **`send_timeout` is the time of a frame at the front of the queue**, not the one of each send: the connection of
  a peer that does not take a frame in that time fails with `CERVER_HTTP_WEB_SOCKET_ERROR_SEND` and 1006, also when
  the peer reads slowly without stopping.
- **A message is counted as sent when its last frame left the queue**, not when its send returned
  (`n_messages_sent`, `n_bytes_sent`); `CerverHttpWebSocketStats` has `n_overflows`, the messages that a queue did not
  take, and the metrics have `cerver_websocket_overflows_total`.
- **A cerver that drains with `CERVER_DRAIN_POLICY_REJECT` closes its pools before it waits for its WebSockets**
  (the requests that wait are answered with 503 right away, as before): the handlers of the connections of an
  endpoint with a pool run in the event loop of their connection from then on. A client of a cerver does not
  connect while its cerver drains (`cerver_http_web_socket_client_connect ()` returns 1).
- **The jobs of the WebSockets of a pool let the requests that wait for it go first**, for at most 16 retries
  (about four seconds of a pool that stays full): nothing of the connection is read meanwhile, and the times of its
  pong and of its close do not run.
- **New, off by default: the memory of the compressions of a cerver.**
  `cerver_http_set_web_socket_compression_memory (http, limit)` limits the memory that the compressions of the
  WebSocket connections of an HTTP cerver take, with a `CerverHttpWebSocketDeflateBudget` of the cerver that the
  connections of every endpoint share (`cerver_http_get_web_socket_compression_memory ()` tells what they took); an
  endpoint whose options have a budget of their own keeps it. A client takes only the budget of its own options,
  also when it is the client of a cerver.
- **`on_close ()` always gets a reason that is not NULL:** an empty string, with a length of 0, for a close
  without one (it was NULL).
- **The handlers of an endpoint with a pool and the close of the peer:** its close is answered by the event loop
  when it arrives, before the handlers of the messages that came before it ran, so a send of one of those handlers
  returns `CLOSED` (it was sent before the answer of the close).
- **`CerverHttpWebSocketStats` grows** with `n_overflows` at its end: the fields before it are where they were.
- **The time of a closing handshake and of a pong start when their frame was sent**, not when it was asked: the
  messages that a connection took leave before its close, each frame with the time of a send.
- **The end of a connection is in the stats before its `on_close ()`:** `n_connections`, `n_closed`, `n_closes`,
  `n_errors` and their metrics. Its place of `max_connections` is free some steps later, when its socket was closed.
- **A client takes the frames that came with the response of its server whatever their size** (before, the ones
  that fit with the response in `CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE`), and a server that resets its socket
  after the closing handshake is not an error of the connection.
- **A handler that waits holds the other connections of its event loop.** Until the 3.0b-20 every connection had
  a thread, so a handler could wait (a query, a sleep, a send to a slow peer) and only its connection waited. Now
  the handlers of the connections of an endpoint run where its requests do: **in the event loop of the connection
  by default**, and while one of them waits no other connection, request or timer of that loop moves. An
  application whose handlers wait must ask for a pool: `cerver_http_endpoint_set_pool ()` (or the one of its group
  or of its cerver) runs them in the threads of that pool, one job at a time for each connection and in order;
  `on_close ()` can run in the event loop when that pool takes no more jobs. The ones of a client always run in its
  event loop. Code that kept something of a connection in the variables of a thread breaks: no connection has one.
  - What each one costs, measured with `benchmarks/messages` (a message and its echo; a container with 4 CPUs,
    epoll, `TYPE=test`, 2 event loops) against the thread for each connection of the 3.0b-16: in the event loop,
    40 to 50 % more messages per second with 64 connections (266 075 against 176 098 of 64 bytes, 149 004 against
    103 963 of 16 KB) and no loss with one; **in a pool, 9 to 11 % fewer with 64 connections and 36 to 42 % fewer
    with one** (27 322 against 46 822 of 64 bytes, 22 567 against 35 088 of 16 KB), the price of going from the
    loop to a thread and back for each message.
  - **The handlers of the event loop get 32 events of a read in a turn** (messages, fragments, pings and pongs);
    the rest of what was read waits for the next turn of the connection, after the other ones of the loop had
    theirs, and nothing more is read meanwhile. A job of a pool takes the events of a read up to 1 MB, and the rest
    waits for it to end. A turn and a job end where a frame does, never in the middle of one, so they can have the
    events of one frame more. Every message arrives, in its order. The times of the pong and of the close of the
    peer do not run while what was read waits for its turn or for its job, but what is read after the close of
    this side left does not hold the time of the closing handshake.
  - **A close that a handler asks for leaves before the messages that were read and still wait for their turn**,
    which are told all the same, as the ones that arrive until the peer answers; nothing is sent after it.
- **A stream has no thread of its own.** The pieces and the end of a message that `cerver_http_web_socket_send_begin ()`
  started can come from any thread; while it is open the other messages of its connection are not held, their sends
  return `CERVER_HTTP_WEB_SOCKET_SEND_BUSY`. A piece that was rejected changed nothing and is written again after
  `on_drain ()`.
- **`on_open ()` runs before the others see the connection.** The counts, the broadcasts, the searches and
  `cerver_http_web_socket_for_each ()` see a connection after its `on_open ()` returned; it can already send and join
  rooms from it.
- **The close.** `cerver_http_web_socket_close ()` takes a code of 0 for a close frame without a payload, returns 1
  for a connection that is already closing (it returned 0), and its frame leaves after the messages that the
  connection took. `on_close ()` reports the code of the answer of the peer, and 1006 when the peer never answers.
- **The rooms** have no limit by connection (they were 16): `CERVER_HTTP_WEB_SOCKET_MAX_ROOMS` is gone,
  `cerver_http_web_socket_leave_all ()` and `cerver_http_web_socket_get_rooms_count ()` are new, and a connection
  leaves its rooms after its `on_close ()`. `CerverHttpWebSocketTarget { room, endpoint, except }` chooses the
  connections of a count, a broadcast or a `for_each`; NULL is every one.
- **The ids are of the process**, the ones of the server and of the clients from the same count;
  `cerver_http_web_socket_get_with_id ()` returns a connection by its id, with a reference.
- **The clients.** A client lives in an event loop of its cerver, or in the one that the clients without a cerver
  share (`cerver_http_web_socket_clients_set_backend ()` chooses its backend before the first one). Its connect
  only starts: `on_open ()`, or `on_error ()` and `on_close ()`, tell the result.
  `cerver_http_web_socket_client_wait ()` returns a `u8`, and it and `cerver_http_web_socket_client_delete ()` do
  not wait from a method of a WebSocket nor from a thread of an event loop. The clients of a cerver are closed with
  1001 when it ends.
- **The settings are opaque.** `CerverHttpWebSocketSettings` has no public fields, and its setters return a `u8`.
- **Four headers are not installed anymore:** `cerver/http/websockets/frame.h`, `handshake.h`, `message.h` and
  `text.h` only had what the library uses; the opcodes, the close codes and the role are in the new
  `cerver/http/websockets/codes.h`, and the umbrella `cerver/http/http.h` includes it. Their methods are
  `CERVER_PRIVATE` (they are still exported, with their new names).
- **The drain of a web cerver** asks its WebSockets and its clients for their close with 1001 before it waits, and
  waits for them as one more of its steps, while the event loops and the pools still work; the ones that are left
  are cut in its second pass.
- **`libcerver.so`** exports the names of this list instead of the old ones.

## 3.0b-20 (from 3.0b-19)

The rest of the 1.9.6 of the core, the listeners of a cerver in its event loops and the routes that are served in only
one of them. A cerver without listeners and without routes of a listener works as before. What changes for code of
the 3.0b-19:

- **`Cerver` and `Connection` have new fields at their end** (`listeners`, `n_listeners`, `listening_port` and
  `accepted_connections`; `listener`), as in the 1.9.6: the offsets of the others do not change, their sizes do, so a
  binary that allocates or embeds them, and a binding with their layouts, has to be built again.
- **A cerver can listen in more than one address:** `cerver_listener_add ()`, before `cerver_start ()` and only with
  TCP; `cerver_get_n_listeners ()`, `cerver_listener_get_port ()`, `cerver_listener_get_accepted ()` and
  `connection_get_listener ()`, the ones of the 1.9.6, and `cerver_http_context_listener ()` for the listener of a
  request. With them the start is all or nothing: a listener that can not be opened keeps the cerver from starting.
- **In a cerver with more than one event loop, or with one for each processor (the default of a web cerver, also in a
  machine with only one), each loop opens its own socket in the address of every listener,** and the kernel shares the
  connections of a port among them: the sockets of the listeners that were added have `SO_REUSEPORT` then, like the
  main one, also when the cerver did not ask for it with `cerver_set_reusable_port ()`; in the 1.9.6 they only have it
  with that setter. With it two listeners can bind addresses that overlap in the same port. The cerver logs that it is
  ready once for each listener, with its port.
- **At the limit of connections of the cerver the listeners take turns in each event loop:** when places are
  freed, the socket that a loop asks first is another one each time that the limit stopped its sockets.
- **The report that a client gets has the port of the cerver** (`Cerver::port`, the one of its main listener), also
  when it connected to another listener; it is 0 for a cerver that asked for any port.
- **A cerver with the port 0 logs the port that the kernel gave it,** and `Cerver::address` has it; `Cerver::port`
  keeps the 0.
- **`files_sanitize_filename ()` and `files_sanitize_complete_filename ()` take a linear time,** with the same
  results.
- **The routes of a listener:** `cerver_http_group_set_listener ()` and `cerver_http_endpoint_set_listener ()` serve
  the endpoints of a group, or one endpoint, only in one listener of the cerver; by default they are served in all,
  as before. An id that no listener of the cerver has when the routes are compiled is an error of the routes: the
  cerver does not start. The error is kept, like every error of the routes: the listeners are added before a call of
  `cerver_http_routes_compile ()`.
- **In any other listener those routes do not exist,** and they are not answered with the catch all handler (only a
  request without memory for its params is, because its path is not matched with the routes): a
  param or a wildcard behind them that the listener serves answers; if not, an OPTIONS is answered with 204 and any
  other method with 405 (with cerver_http_set_method_not_allowed ()) when the listener serves another method of the
  path; and anything else with the 404 of the not found handler (cerver_http_set_not_found_route ()), before the
  authentication of the endpoint and counted with the unhandled requests.
- **The Allow header, the CORS preflights and `cerver_http_context_allow ()` are of the listener of the request:**
  they only have the methods of the endpoints that it serves, and a preflight for a method of another listener is
  answered like the one of a method that nobody registered, with the origins of the cerver and never with the ones
  of that endpoint. In a cerver without routes of a listener they do not change.
- **With static paths, the file of a path is not served in a listener that does not serve the endpoint without
  params of that path and of the method of the request** (a GET of "/report.json" of another listener is answered as
  above, also when the file exists; its HEAD too, without an endpoint of its own). An endpoint of another method
  does not hide the file, and neither does a param or a wildcard of another listener, nor a literal after a param.
- **The access log of a request that was looked for as a file and answered without one has its url:** it had the
  served file, that was NULL.
- **The Location of the redirect of a trailing slash is allocated with the size of its url and its query.** When it can
  not be allocated, or it does not fit in the 16 KiB of the headers of a response (only with a larger
  cerver_http_set_max_url_size ()), the request is answered with 500.
- **The json of the routes has `"listener"`** in the endpoints that are served in only one, and the print of the
  routes a `Listener:` line in the paths that have one.
- **New symbols:** the ones of the 1.9.6 (`cerver_listener_add ()`, `cerver_get_n_listeners ()`,
  `cerver_listener_get_port ()`, `cerver_listener_get_accepted ()`, `connection_get_listener ()`),
  `cerver_http_group_set_listener ()`, `cerver_http_endpoint_set_listener ()`, `cerver_http_context_listener ()`
  and the private `cerver_http_endpoint_is_served ()`, `http_tree_match_listener ()` and
  `http_receive_get_listener ()`, that the tests call. None was removed. The private `event_loop_listen ()` and
  `event_loop_adopt ()` take the listener of their socket as a new last argument.
  `HTTP_ROUTE_SETTING_LISTENER` is the bit 22 of the settings of a route, and `HTTP_RECEIVE_DISPATCH_NOT_FOUND` the
  value 8 of the dispatches (`HTTP_RECEIVE_DISPATCH_MAX` is 9).

For code that moves between this line and the one of HTTP (2.0b-83), that has the same routes of a listener:

| 2.0b-83 | 3.0b-20 |
|---|---|
| `http_group_set_listener ()` | `cerver_http_group_set_listener ()` |
| no setter for one route | `cerver_http_endpoint_set_listener ()` |
| `http_tree_match_listener ()` with `hidden` | the same with `hidden` and `literal`, the skipped node of a path without params |
| `HTTP_ROUTE_SETTING_LISTENER` is `1 << 10` | it is `1 << 22` (the bit 10 is the one of the pool) |
| `HTTP_RECEIVE_DISPATCH_NOT_FOUND` is 6 | it is 8 (6 and 7 are the health and the ready routes) |
| a file that exists is served in every listener | the file of a GET without params of another listener is not served |

## 3.0b-19 (from 3.0b-18)

The drain of a cerver has one deadline, a loop that comes back late looks at its backend before its timers, and the
HTTP client has a limit of connections by destination. What changes for code of the 3.0b-18:

- **The drain of a cerver (`cerver_set_drain_timeout ()`) shares one deadline between all its steps** (the event
  loops, the thpool, the named pools, the deferred responses and the threads of the connections). Each step took the
  whole timeout before, and a busy cerver took several times its timeout. The second pass shares its
  `CERVER_DRAIN_GRACE_TIMEOUT` between its steps in the same way.
- **The drain rejects with 503 what its loops are reading before the end of its time:** the last 2 s of the
  deadline are kept for the rejection, or the half of what is left when that is less than about 4 s (a
  `drain_timeout` of 2 s rejects after 1 s). The rejection began when the timeout ended, with 2 s more; with the
  default of 32 s it begins now near the second 30.
- **A pool whose turn comes after the deadline** stops accepting, rejects what it had in its queue and is counted if
  it was not idle (`thpool_drain_until ()`); the second of excess of the rounding is gone.
- **A deferred verdict of an authentication that comes when the drain already closed the pools is answered with
  503 when its loop finishes, at the latest:** its request does not keep its loop from ending anymore.
- **A loop that comes back late serves what its backend already has** (up to 64 looks without sleeping) before its
  timers expire: a request whose bytes had arrived, or that waited for a pool that has a place now, is not answered
  with 408 nor with 503 anymore, even when its absolute deadline (`headers_timeout`, `request_timeout`) passed while
  the loop was behind. A request that is still incomplete after the looks expires as before, and a deferred
  response or verdict still expires with the `request_timeout` of its request.
- **`CerverHttpClientError` has `CERVER_HTTP_CLIENT_ERROR_LIMIT` (10),** and `CERVER_HTTP_CLIENT_ERROR_MAX` goes
  from 10 to 11.
- **With a limit of connections (`cerver_http_client_set_max_connections ()`, none by default),** a request can end
  with `CERVER_HTTP_CLIENT_ERROR_TIMEOUT` without having been sent (its time counts while it waits for a place), or
  with `CERVER_HTTP_CLIENT_ERROR_LIMIT` at once when the queue of its destination is full
  (`cerver_http_client_set_max_waiting ()`).
- **The new connection of a request that was sent again** (the kept one was closed) is kept as any other, with a
  limit or without it; it was closed when the end of the kept one had been read.
- **New symbols:** `thpool_drain_until ()` (the one of the 1.9.6), `cerver_http_client_set_max_connections ()`,
  `cerver_http_client_set_max_waiting ()`, `cerver_http_client_get_waited ()`, and two private
  ones that are exported: `event_wheel_is_due ()` and, only for the tests, `event_backend_uring_complete ()`.

## 3.0b-18 (from 3.0b-17)

L6b of `roadmap.md`: cerver has its own inflate, deflate and gzip (`cerver/compression/compression.h`), and the
gzip of the responses and permessage-deflate use them. What changes for code of the 3.0b-17:

- **Every build compresses:** `cerver_http_compression_available ()` and `http_web_socket_deflate_available ()`
  always return true. A build without `ZLIB=1` did not compress anything; now it compresses the responses of the
  endpoints that have the compression enabled, and it offers and accepts permessage-deflate when its options are
  enabled. `ZLIB=1` only chooses zlib instead of the code of cerver for those two uses; the module is always built.
- **The bytes of a compressed response or message are not the ones of zlib** in a build without `ZLIB=1`: they
  decompress to the same content, but a test that compares the compressed bytes can fail.
- **permessage-deflate with a window of 2^8:** the compressor of cerver takes it, so an offer with
  `server_max_window_bits=8` is accepted and a response with `client_max_window_bits=8` is valid; with zlib both
  are still declined. `HTTP_WEB_SOCKET_DEFLATE_MIN_COMPRESSION_BITS` (9) is the smallest window only with zlib.
- **The decompressor of a connection takes the window that was agreed:** when the response has the window of the
  compressor of the peer (`server_max_window_bits` for a client, `client_max_window_bits` for a server), a message
  with a distance that is bigger than it is not valid (1007); it was read with 2^15 always. Without it in the
  response the window is 2^15, as RFC 7692 section 7.2.2 says. With zlib nothing changes.
- **A compressor and a decompressor that do not keep their context are released after each message,** and created
  again with the next one: `HttpWebSocketDeflate::compressor` and `::decompressor` can be NULL between two
  messages. With zlib they are reset as before.
- **`HttpWebSocketDeflateOptions` grows** with `budget` at its end, that `http_web_socket_deflate_options_init ()`
  sets to NULL: code that fills the options without it must set the field. `HttpWebSocketSettings` has the options
  by value, so it grows too and the fields after them move. `HttpWebSocketDeflate` keeps its layout.
- **`http_web_socket_deflate_delete ()` only takes a compression of `http_web_socket_deflate_create ()`:** the
  budget that it took its memory from is kept after the public struct, so one that was filled by hand is not valid.
- **A message that ends with an empty last block is valid:** the payload `01` (BFINAL in the empty block that the
  tail completes) was closed with 1007, with zlib too.
- **`http_web_socket_deflate_compress ()` and `http_web_socket_deflate_decompress ()` take any size** without zlib
  (they were limited to `HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX`), and a level of -1 is the default one. A memory level
  out of 1 to 9 is an error: it is not cut to a byte.
- **The memory of `cerver_http_compression_gzip ()`** is not all from the arena without zlib: the compressor is
  allocated with `calloc ()` for the call.
- **New symbols:** `cerver_inflate_*`, `cerver_deflate_*`, `cerver_gzip_*`, `cerver_crc32 ()`,
  `http_web_socket_deflate_budget_*`, `http_web_socket_deflate_cost ()`, `http_web_socket_deflate_bound ()` and
  the private `cerver_deflate_huffman_lengths ()`, that the tests call. None was removed.
- **The tests can link zlib without the library:** `make ORACLE=zlib` compares the compression of cerver with
  zlib in `test/bin/compression` and in the differential fuzzer.

## 3.0b-17 (from 3.0b-16)

The SHA-1, the SHA-256 and the base64 of cerver replace the code of sha-2 and of fastbase64, and the SHA-1 of the
provider of the cryptography. What changes for code of the 3.0b-16:

- **`cerver/utils/sha256.h` is gone**, with `sha256_calc ()`, `sha256_hash_to_string ()`, `sha256_generate ()`,
  `sha256_generate_output ()` and `SHA256_STRING_LEN`. The SHA-256 is in `cerver/crypto/hash.h`:
  `cerver_crypto_sha256 (data, size, digest)` returns a `bool` and takes the bytes before the digest, and
  `cerver_crypto_hex (hex, bytes, size)` writes any bytes as lowercase hex characters with their null byte
  (`cerver_crypto_hex_size ()`). What `sha256_generate ()` did is a `cerver_crypto_sha256 ()` and a
  `cerver_crypto_hex ()`; nothing allocates a string like `sha256_generate_output ()` did.
- **`cerver_crypto_sha1 ()` is the code of cerver**, not the one of the provider: its signature and its digests are
  the same. The hashes also take their input in parts: `CerverCryptoSha1` and `CerverCryptoSha256` with their
  `_init ()`, `_update ()` and `_final ()`.
- **The base64 has the names of cerver:** `cerver_base64_encode ()`, `cerver_base64_decode ()`,
  `cerver_base64url_encode ()` and `cerver_base64url_decode ()` replace `base64_encode ()`, `base64_decode ()`,
  `base64url_encode ()` and `base64url_decode ()`; an encode takes its input as `const void *`. The sizes are
  `cerver_base64_encode_length ()` (it was `base64_encode_strlen ()`), `cerver_base64_encode_size ()`
  (`base64_encode_len ()`), `cerver_base64_decode_length ()` (`base64_decode_len ()`),
  `cerver_base64url_encode_length ()` (`base64url_encode_length ()`), `cerver_base64url_encode_size ()` and
  `cerver_base64url_decode_length ()` (`base64url_decode_length ()`): the old macros are gone.
- **`cerver_base64_decode ()` has the signature of the base64url one:** it returns 0 or 1 and gives the number of
  bytes through `output_length`, 0 on error; `base64_decode ()` returned the bytes, or `(size_t) -1`. Its output is
  `unsigned char *`.
- **A base64 string has a single valid form:** `cerver_base64_decode ()` rejects the unused bits of the last
  character that are not zero (`QR==`, that `base64_decode ()` decoded like `QQ==`), like the base64url did since the
  2.0b-67. The rest was already rejected: a length that is not a multiple of 4, a character out of the alphabet (a
  white space or a line break too) and a padding that is not at the end.
- **`cerver_base64_decode_length ()` is exact:** `(length / 4) * 3`, the most bytes that a decode writes;
  `base64_decode_len ()` asked for 2 more bytes, that the vectors of fastbase64 could overwrite.
- **`chromium_base64_encode ()`, `chromium_base64_decode ()`, `fast_avx2_base64_encode ()` and
  `fast_avx2_base64_decode ()` are gone**, they were the code of fastbase64. The vectors are chosen when the process
  runs, not when cerver is compiled: a build without `-mavx2` uses AVX2 in a processor that has it.
- **The speed was only measured as a reference** (`benchmarks/competitors/results/`, arm64, a shared machine): this
  version was closed by its correctness. With the vectors, the base64 of cerver is faster than the one that it
  replaces from 64 bytes, and slower for 16 bytes; a SHA-256 of 64 bytes is slower than the one of sha-2, one of 1 KiB is
  within the noise of it, and from 16 KiB it was faster in the published run; `cerver_crypto_sha1 ()` is about a fifth slower than the
  SHA-1 of OpenSSL, that it used before, from 1 KiB; and the scalar base64, the one of a processor without vectors
  or of a build with `CERVER_BASE64_SCALAR`, is slower than the one of fastbase64 in every size. Nothing was measured
  against other implementations in x86_64. The small inputs are the ones of the parts of a JWT and of the handshake
  of a WebSocket; the optimization beta measures them in a machine of its own.
- **`libcerver.so`** does not export the symbols above anymore, and exports the new ones, with the private
  `cerver_crypto_sha1_kernel_set ()`, `cerver_crypto_sha256_kernel_set ()` and `cerver_base64_kernel_set ()` of the
  tests, and their `_kernel_get ()`. `CERVER_CRYPTO_SCALAR` and `CERVER_BASE64_SCALAR` build cerver with only the scalar code.

## 3.0b-16 (from 3.0b-15)

The fixes before the optimization beta and the core of the Release 1.9.5 (its entry is in the
`incompatibilities.md` of `core`). What changes for code of the 3.0b-15:

- **The received files of the core are opened with `O_EXCL`:** `file_receive_actual ()` does not overwrite a path
  that exists, the default upload handler of a files cerver tries another random number while the name exists
  (`FILE_RECEIVE_NAME_RANDOM_MAX`, `FILE_RECEIVE_NAME_ATTEMPTS`), and the files that a client receives are saved as
  `<time>-<random>-<filename>`.
- **The parts of a multipart body are not truncated:** the values of the headers of a part, its filename and its
  value grow in the arena of the request, only limited by the max request size; they were cut at 255 bytes, and a
  part whose `name` was longer was not found by it. `cerver_http_part_value ()`, `cerver_http_part_filename ()` and
  `cerver_http_request_part ()` give the whole bytes. The internal `HTTP_MULTI_PART_FILENAME_SIZE` and
  `HTTP_MULTI_PART_VALUE_SIZE` are gone, and `libcerver.so` exports one more symbol, the private
  `http_multi_part_text_append ()`.
- **Two headers are not installed anymore:** `cerver/http/core/custom.h` and `cerver/http/headers/header.h` only had
  what the library uses, and the umbrella `cerver/http/http.h` does not include them; `cerver_http_header_print ()`
  is `CERVER_PRIVATE` (it is still exported).

## 3.0b-15 (from 3.0b-14)

The sync with the core of `core` that the 2.0 takes: the Release 1.9.2, the 1.9.3 and the 1.9.4 (their entries are
in the `incompatibilities.md` of `core`). Nothing of the API of HTTP changes. What changes for code of the 3.0b-14:

- **`Cerver` and `Client` grow** with `stats_requests` and `receive_resync` at their end (cerver allocates both).
- **New, off by default:** the stats requests of the clients (`cerver_set_stats_requests ()`,
  `client_request_cerver_stats ()`, `client_request_cerver_stats_with_fields ()`, `CerverStatsSummary`,
  `CerverStatsRequest`) and the resync of a corrupted stream (`cerver_set_receive_resync ()`,
  `client_set_receive_resync ()`), for the TCP packets of cerver.
- **The functions that create return NULL when a part of theirs can not be allocated** (`cerver_create ()`,
  `client_create ()`, `connection_create_empty ()`, `client_connection_create ()`, `str_new ()`, `str_allocate ()`,
  `str_create_from_bytes ()`), and the scoreboard does not add a player or a type whose name can not be copied.
- **The setters of the data release the data that they replace** (`cerver_set_cerver_data ()`, `player_set_data ()`,
  `lobby_set_game_settings ()`, `lobby_set_game_data ()`); `xtoi ()` takes the value without sign; `c_string_trim ()`
  takes NULL; `job_queue_start ()` creates its thread once when many threads start the queue.
- **The drain:** the connection threads take what is left of the timeout of `cerver_teardown ()`, and the waits of a
  `ThreadGroup` use the monotonic clock. `cerver_shutdown ()` does not log, so a signal handler can call it.
- **SHA-256 uses the SHA-2 instructions of ARMv8** when the processor has them, with the same hashes.
- **The HTTP client** tries first the address of a host that connected the last time.
- **The build:** `RECYCLE=0` builds without the recycled objects, `test/headers.sh` compiles each installed header on
  its own, and `test/suppressions.txt` keeps six false positives of the analyzers.

## 3.0b-14 (from 3.0b-13)

The core of the Release 1.9.1, the settings of a group and of an endpoint that were missing, and what the review
of the 3.0b-13 left (the deferred requests that nobody completes, a cerver that stops while requests arrive, the
installed headers). What changes for code of the 3.0b-13:

- **Eight public functions have the `cerver_http_` prefix:** `http_tree_print ()`, `http_tree_get_n_endpoints ()`,
  `http_tree_path_validate ()`, `http_route_methods_string ()`, `http_header_print ()`,
  `http_headers_buffer_find ()`, `http_parser_lenient_string ()` and `http_parser_lenient_description ()` are now
  `cerver_http_tree_print ()`, `cerver_http_tree_get_n_endpoints ()`, `cerver_http_tree_path_validate ()`,
  `cerver_http_route_methods_string ()`, `cerver_http_header_print ()`, `cerver_http_headers_buffer_find ()`,
  `cerver_http_parser_lenient_string ()` and `cerver_http_parser_lenient_description ()`; the old names are gone
  from `libcerver.so`
- **No function returns a `const` value:** `cerver_http_origin_get_len ()`, `cerver_http_jwt_get_bearer_len ()`,
  `cerver_http_jwt_get_json_len ()` and `cerver_http_header_with_string ()` return `int`, `size_t` and
  `CerverHttpHeader` (a code built with `-Wextra -Werror` had a warning for each one). The ABI does not change
- **The functions of the internal headers of `src/` that `libcerver.so` exports are `CERVER_PRIVATE`** (they were
  `CERVER_EXPORT` or `CERVER_PUBLIC`): they are for the internal methods of cerver and the tests that read the
  internal headers, not an API
- **A deferred request that is not completed before its request timeout is answered:**
  - its client gets a 503, or a 504 when it waited for the verdict of its authentication, when nobody started to
    write its response;
  - its socket is shut down, as before;
  - `cerver_http_context_complete ()` and `cerver_http_context_authentication_complete ()` return 1 for it (before:
    0) and still end it;
  - the same happens to the deferred requests that are not completed when the drain of a cerver that stops ends;
  - a thread that writes the response after its loop answered it fails (`ETIMEDOUT`)
- **A cerver with `CERVER_HANDLER_TYPE_EVENTS` that stops stops listening in all its sockets at once:**
  `cerver_stop_request ()` shuts down, with the socket of the cerver, the `SO_REUSEPORT` sockets of its event loops
  (before, only the first one). A client that connects while the cerver drains is refused and tries another server,
  instead of waiting in the queue of a loop that resets it when it ends
- **The directory of the uploads of a request of an event loop is named and created by the thread of the pool that
  parses its body**, with its first bytes (before: by the loop, while it parsed the headers). The method of
  `cerver_http_set_uploads_dirname_generator ()` runs in that thread
- **`cerver_update_uptime ()` is deprecated:** nothing in cerver calls it, and the metrics compute the uptime for
  each response too (`cerver_uptime_seconds`)
- **`HttpConnection`, `HttpReceive`, `HttpRouteSettings` and `HttpClientPool` (internal) have new fields:** the code
  that reads the internal headers of `src/` is built again

**New** (nothing to migrate):

- **The settings of a group and of an endpoint** (`cerver/http/routes/tree.h`), each one inherited on its own from
  the nearest group that set it, the one of the cerver when nobody did:
  - the request and the send timeouts: `cerver_http_group_set_request_timeout_milliseconds ()`,
    `cerver_http_group_set_send_timeout_milliseconds ()`;
  - the origins of the CORS and of the Origin check of WebSocket: `cerver_http_group_add_origin ()`;
  - the verification of the JWT of a bearer authentication: `cerver_http_group_set_jwt_key ()`, `_jwt_max_size ()`,
    `_jwt_require_expiration ()`, `_jwt_leeway_seconds ()`, `_jwt_issuer ()`, `_jwt_subject ()` and
    `_jwt_audience ()`;
  - the uploads: `cerver_http_group_set_uploads_path ()`, `_uploads_dirname_generator ()` and
    `_uploads_filename_generator ()`;
  - and the `cerver_http_endpoint_*` of each one.
- **The HTTP client remembers the addresses of a name** for 2^16 ms in each event loop, and
  `cerver_http_client_delete ()` waits for the longest request timeout of the requests that were sent
- **A start that fails logs its errno:** `cerver_start ()` logs `cerver_start () of cerver <name> failed - errno N`
  for every step that fails, also the ones that did not log anything
- **The core of the Release 1.9.1:** `client_connect_to_cerver ()` and the direct requests of a client keep their
  connection when the read of their response fails (`include/cerver/client/connect.h`, `requests.h`)

## 3.0b-13 (from 3.0b-12)

The second part of L5 of `roadmap.md`, the asynchronous half: deferred responses, an authentication that asks
someone else without a thread, the HTTP client of cerver over the event loops, and the bodies that are saved to
the disk out of the loops. Almost everything is new API; what changes for code of the 3.0b-12:

- **The body of a multipart request is parsed by a thread of a pool**, one job for each read of its event loop
  (before: by the loop, that wrote its files): an event loop does not write the disk. The method of
  `cerver_http_set_uploads_filename_generator ()` runs in that thread (before: in an I/O thread), and the request
  is handled where its endpoint runs, like before. A multipart request needs a place in the pool of its endpoint
  for each read of its body (the thpool of the cerver for the endpoints of the event loops): one that finds none
  waits or is answered with 503, like any other job (`cerver_http_pool_set_overload_policy ()`)
- **`cerver_http_context_client_is_gone ()` is true once the response of a request can not be written anymore** (a
  send failed, its client did not read in time, or a deferred response was not completed before its request
  timeout), also in a cerver with `cerver_http_set_half_close_is_gone (http, false)`. Before only what the socket
  said counted
- **The sizes of the uploaded files in the stats count only files:** `min_file_size`, `max_file_size` and
  `mean_file_size` of an endpoint (the admin stats and `cerver_http_route_file_stats_snapshot ()`) took every part of
  a multipart body, so the smallest file of a form with a value was 0. Now a value and a file input without a file
  are not counted
- **The admin info does not update `CerverInfo::uptime`:** `/cerver/info` computes the uptime of each response
  (`cerver_http_admin_generate_info_json ()` too). The event loops answered at the same time and wrote it without a
  lock. `cerver_update_uptime ()` still does
- **`struct _CerverHttp` (internal) has `clients_open` and `clients_sending`; `HttpReceive` (internal) has
  `handling`, `handler_thread`, `authenticating`, `authentication_deferred`, `authentication_verdict`,
  `authentication_response` and `body_off_loop`:** the code that reads the internal headers of `src/` is built
  again

**New** (nothing to migrate):

- **Deferred responses:** `cerver_http_context_defer ()` and `cerver_http_context_complete ()`
  (`cerver/http/core/context.h`). Only the handler of a request, in the thread that runs it, defers its response.
  `cerver_http_response_stream_on_drained ()` tells a handler of an event loop when what it wrote of a stream was
  sent, so it writes the next piece
- **Deferred authentication:** `cerver_http_context_authentication_defer ()`,
  `cerver_http_context_authentication_complete ()` and `cerver_http_context_authentication_request ()`. A custom
  authentication handler (`CerverHttpAuthenticationHandler`) that calls none of them works like before
- **The HTTP client:** `cerver/http/clients/client.h` (`CerverHttpClient`, `CerverHttpClientRequest`,
  `CerverHttpClientResponse`, `cerver_http_client_*`), in the umbrella `cerver/http/http.h`
- **Settings of a group and of an endpoint:** `cerver_http_{group,endpoint}_set_max_file_size ()`,
  `_set_max_multipart_parts ()`, `_set_compression_min_size ()` and `_set_compression_level ()`
- **Multipart in streaming:** `cerver_http_{group,endpoint}_set_part_handlers ()` with a `CerverHttpPartHandlers`
  (`on_part`, `on_data`, `on_end`): the application takes the parts of a multipart body while it arrives, and
  cerver saves no file and keeps no value of those requests

## 3.0b-12 (from 3.0b-11)

The first part of L5 of `roadmap.md`: **the application API of HTTP is new, and every application is migrated.** A
handler takes one context; it reads its request with `cerver_http_request_* (context, …)`, whose values are views,
and it writes its response with `cerver_http_response_* (context, …)`. The HTTP data of a cerver, its groups and
its endpoints are handles (`CerverHttp`, `CerverHttpGroup`, `CerverHttpEndpoint`): their structs are not installed.
Every name of HTTP starts with `cerver_http_` (types with `CerverHttp`), except the ones of WebSocket, that change
in L9. The routes are only groups and endpoints, and a web cerver always runs on event loops. There is no
compatibility layer: the tables below are how code of the 3.0b-11 is written now.

**A web cerver**

- **A web cerver always uses the event loops:** `cerver_create ()` of a `CERVER_TYPE_WEB` (and
  `cerver_create_web ()`) leaves `CERVER_HANDLER_TYPE_EVENTS`, and `cerver_start ()` fails with its message when the
  cerver was given another handler type (`THREADS`, `POLL`). The cervers of the other types keep theirs.
  **Removed:** the thread of each connection of HTTP, `HandlerThreadContext` and `handler_context_get ()`,
  `CerverReceive::n_requests` and `idle_deadline`
- **One event loop for each processor by default** (before: one): a new web cerver has
  `CERVER_IO_THREADS_PER_CORE`; `cerver_set_io_threads (cerver, 1)` asks for one. Each loop keeps its own
  descriptors (its socket, its backend, its wake up), so a process with a small `RLIMIT_NOFILE` and many processors
  needs more of them to start
- **The handlers run in the event loop that read their request by default** (before: in a thread of the thpool of
  the cerver): the pool of the requests that chose none is `HTTP_POOL_LOOP_NAME`. **A handler that waits** (a
  database, another service, a file, a lock, a sleep) **must choose a pool of threads:**
  `cerver_http_set_handlers_pool (http, HTTP_POOL_DEFAULT_NAME)` for every handler of the cerver, or
  `cerver_http_group_set_pool ()` / `cerver_http_endpoint_set_pool ()` for some. `cerver_http_set_handlers_pool ()`
  with a NULL name goes back to the event loops (before: to the thpool). The files of the static paths are always
  served by the thpool of the cerver
- **Keep-alive is on by default** in every web cerver (it was the default only with event loops)
- **The admin routes have a top level group of their own:** they are `/cerver/info`, `/cerver/stats`… by default
  (`CERVER_HTTP_DEFAULT_ADMIN_PATH`), and `cerver_http_admin_set_path (http, "/api")` (new) keeps them in
  `/api/cerver/…`. Before they were endpoints of the first group of the application, with its path and its
  settings (its middlewares, its pool, its CORS). The admin stats have `groups` and `total_handlers` (before
  `main_routes`, `children_routes` and `total_handlers`), and their `routes` array is gone: every route is in
  `endpoints`
- **The default headers of the responses are of each cerver** (`cerver_http_add_responses_header ()`): a response
  takes the ones of the cerver of its request when it is sent. Before every cerver of a process sent the ones of
  the first HTTP cerver that started, and a response compiled before they were set did not have them

**The names**

| Before | Now |
|---|---|
| `http_cerver_*`, `HTTP_CERVER_*` | `cerver_http_*`, `CERVER_HTTP_*` |
| `HttpCerver *`, `(HttpCerver *) cerver->cerver_data` | `CerverHttp *`, `cerver_http_get (cerver)` |
| `http_group_*`, `HttpGroup *`; `http_group_create (group, path)` (a subgroup) | `cerver_http_group_*`, `CerverHttpGroup *`; `cerver_http_group_subgroup_add (group, path)` |
| `http_endpoint_*`, `HttpEndpoint *` | `cerver_http_endpoint_*`, `CerverHttpEndpoint *` |
| `RequestMethod`, `http_status`, `ContentType`, `http_header` | `CerverHttpMethod`, `CerverHttpStatus`, `CerverHttpContentType`, `CerverHttpHeader` |
| `HttpRouteModifier`, `HttpRouteAuthType`, `HttpStage`, `HttpAbortReason`, `HttpClientState`, `HttpTrustedProxies`, `HttpTrailingSlash`, `HttpMiddlewareResult`, `RangeType`, `BytesRange` | the same with `CerverHttp` (`CerverHttpRouteModifier`, `CerverHttpRangeType`, `CerverHttpBytesRange`…) |
| `http_request_method_str ()`, `http_status_string ()`, `http_header_string ()`, `http_header_type_with_string ()` | `cerver_http_method_to_string ()`, `cerver_http_status_to_string ()`, `cerver_http_header_to_string ()`, `cerver_http_header_with_string ()` |
| `HttpDecodeData` | `CerverHttpDecodeData` |
| `http_receive_public_path_remove ()` | `cerver_http_static_path_remove ()` |
| every other function of HTTP: `http_url_*`, `http_content_type_*`, `http_static_path_*`, `http_pool_*`, `http_origin_*`, `http_proxy_*`, `http_jwt_*`, `http_etag_*`, `http_date_*`, `http_compression_*`, `http_conditional_*`, `http_param_validat*`, `http_middleware_result_*`, `http_bytes_range_*`, `http_stage_*`, `http_abort_reason_*`, `http_client_state_string ()`, `http_range_type_string ()`, `http_trusted_proxies_*`, `http_trailing_slash_*`, `http_query_pairs_*`, `http_request_method_is_valid ()` | the same name behind `cerver_http_` (`cerver_http_url_decode ()`, `cerver_http_content_type_mime ()`, `cerver_http_pool_get_name ()`…; `cerver_http_method_is_valid ()`) |

The constants of the enums (`HTTP_STATUS_OK`, `REQUEST_METHOD_GET`, `HTTP_HEADER_CONTENT_TYPE`,
`HTTP_ROUTE_AUTH_TYPE_BEARER`, `HTTP_POOL_DEFAULT_NAME`…) and their X-macro tables did not change. Everything named
`http_web_socket_*`, `HttpWebSocket*` and `http_cerver_*web_socket*` keeps its name; the WebSocket methods of a
group and of an endpoint are `cerver_http_group_web_socket_add ()`, `cerver_http_group_set_web_socket_*` and
`cerver_http_endpoint_set_web_socket_*`.

**The headers:** `<cerver/http/core/handler.h>` (the `HttpReceive`), `<cerver/http/core/pairs.h>`,
`<cerver/http/requests/multipart.h>` (`MultiPart` and `http_multi_part_*`) and `<cerver/http/responses/stream.h>`
are not installed anymore, and `routes/compatibility.h` was removed; a handler includes
`<cerver/http/core/context.h>`, `<cerver/http/requests/request.h>` and `<cerver/http/responses/response.h>`.
`struct _HttpRequest`, `HttpResponse`, `HttpReceive`, `KeyValuePair`, `MultiPart` and the structs of the HTTP cerver,
the groups, the endpoints, their settings and the routes tree are internal: their headers are in `src/`, and every
installed header compiles alone with only the installed include path.

- **`libcerver.so` still exports the functions of those internal headers** (`http_request_get_*`,
  `http_response_*`, `http_receive_get_*`, `http_multi_part_*`…, the application API of the 3.0b-11): the tests of
  cerver call them through the headers of `src/`. They have no installed declaration and they are not API: they
  change or leave without an entry here. Eight functions of the installed headers keep an old name until the next
  pass over them (`http_tree_print ()`, `http_tree_get_n_endpoints ()`, `http_tree_path_validate ()`,
  `http_route_methods_string ()`, `http_header_print ()`, `http_headers_buffer_find ()`,
  `http_parser_lenient_string ()` and `http_parser_lenient_description ()`)

**Handlers: one context**

| Before | Now |
|---|---|
| `void handler (const HttpReceive *http_receive, const HttpRequest *request)` | `void handler (CerverHttpContext *context)` (`CerverHttpHandler`) |
| `unsigned int authentication_handler (const HttpReceive *, const HttpRequest *)` | `unsigned int authentication_handler (CerverHttpContext *context)` (`CerverHttpAuthenticationHandler`) |
| the before and after middlewares, the catch all, not found and method not allowed handlers, the uploads filename and dirname generators | they take `(CerverHttpContext *context)` |
| WebSocket `on_upgrade (const HttpReceive *, const HttpRequest *, HttpWebSocketUpgrade *)` | `on_upgrade (CerverHttpContext *context, HttpWebSocketUpgrade *upgrade)` |
| `http_receive_get_cerver ()`, `http_receive->http_cerver` | `cerver_http_context_http (context)` |
| `http_receive->cr->cerver` | `cerver_http_context_cerver (context)` |
| `http_receive_get_endpoint ()`, `_get_route_custom_data ()`, `_get_cerver_custom_data ()`, `_get_allow ()` | `cerver_http_context_endpoint ()`, `_endpoint_custom_data ()`, `_http_custom_data ()`, `_allow ()` |
| `http_receive_is_client_gone ()`, `http_receive_get_client_state ()` | `cerver_http_context_client_is_gone ()`, `cerver_http_context_client_state ()` |
| `http_receive_get_sock_fd ()`, `http_receive->cr->connection->socket->sock_fd` | `cerver_http_context_socket (context)`: only to tell the connection apart, the loop owns the socket |
| `http_receive->cr->connection->ip` | `cerver_http_request_peer_ip (context)` |
| `http_receive->parser.head` | `cerver_http_request_head (context)` |

**The request: its values are views**

`CerverHttpView { const char *data; size_t length; }`: `data` ends with `'\0'`, it is NULL when the request does not
have the value (`cerver_http_view_is_missing ()`), and it is valid until the request ends; `cerver_http_view_equals
(view, "text")` compares it. Before they were `const String *`, `const char *` or a `DoubleList`.

| Before | Now |
|---|---|
| `http_request_get_method ()`, `_get_url ()`, `_get_query ()` | `cerver_http_request_method (context)`, `_path ()`, `_query ()` |
| `http_receive_is_head ()` | `cerver_http_request_is_head (context)` |
| `http_request_query_params_get_value (request, key)`, `http_query_pairs_get_value (http_request_get_query_params (request), key)` | `cerver_http_request_query_value (context, key)`; `_query_values_count ()` and `_query_value_at ()` visit them |
| `http_request_get_n_params ()`, `_get_param ()`, `_get_param_at_idx ()`, `_get_param_name_at_idx ()` | `cerver_http_request_params_count ()`, `_param ()`, `_param_at ()`, `_param_name_at ()` |
| `http_request_get_header (request, type)`, `_get_custom_header (request, name)` | `cerver_http_request_header (context, type)`, `_header_with_name (context, name)` |
| `http_request_get_content_type ()`, `_content_type_is_json ()`, `_get_bytes_range ()` | `cerver_http_request_content_type ()`, `_is_json ()`, `_bytes_range ()` |
| `http_request_get_id ()`, `_get_client_ip ()` | `cerver_http_request_id ()`, `_client_ip ()` |
| `http_request_get_body ()`, `http_request_json (request, &error)` | `cerver_http_request_body ()`, `cerver_http_request_json (context, &error)` |
| `http_request_body_get_value (request, key)`, `key_value_pairs_get_value (http_request_get_body_values (request), key)` | `cerver_http_request_form_value (context, key)`; `_form_values_count ()` and `_form_value_at ()` visit them |
| `http_request_claims ()`, `_get_decoded_data ()` | `cerver_http_request_claims ()`, `_decoded_data ()` |
| `http_request_set_decoded_data ()` + `_set_delete_decoded_data ()`; `_set_custom_data ()` + `_set_delete_custom_data ()` | `cerver_http_request_set_decoded_data (context, data, delete)`; `cerver_http_request_set_custom_data (context, data, delete)` |
| `http_request_get_n_files ()`, `_get_n_values ()` | `cerver_http_request_files_count ()`, `_values_count ()` |
| `http_request_multi_parts_get (request, name)`, `_get_value ()` | `cerver_http_request_part (context, name)` (a `const CerverHttpPart *`), `cerver_http_request_part_value ()` |
| `http_request_multi_parts_iter_start ()` + `_iter_get_next ()`, `_get_all_filenames ()`, `_get_all_saved_filenames ()` | `cerver_http_request_part_next (context, part)`, from a NULL part until it returns NULL |
| `http_multi_part_is_file ()`, `_get_name ()`, `_get_value ()`, `_get_filename ()`, `_get_saved_filename ()`, `_get_total_wrote ()`, `_move_file ()` | `cerver_http_part_is_file ()`, `_name ()`, `_value ()`, `_filename ()`, `_saved_filename ()`, `_size ()`, `_move_file ()` |
| `http_request_get_dirname ()`, `http_request_multi_part_keep_files ()`, `_discard_files ()` | `cerver_http_request_uploads_directory ()`, `_keep_files ()`, `_discard_files ()` |
| in a generator: `http_request_get_current_mpart ()`, `http_multi_part_set_generated_filename ()`, `http_request_set_dirname ()` | `cerver_http_request_current_part ()`, `cerver_http_part_set_generated_filename ()`, `cerver_http_request_set_uploads_directory ()` |

**Removed:** the getters that returned a `String *`, a `KeyValuePair` or a `DoubleList`, `http_request_new ()`
without an arena for an application, and the print helpers of a request and of a response.

**The response: written to the context**

A handler sets the status and the headers of its response in its context and sends it: there is no response to
create, compile and delete. Every send adds `Content-Length` (and `Content-Type` where it knows it); a body whose
length is not known is a stream. A handler that returns without a response is answered with 500.

| Before | Now |
|---|---|
| `http_response_create (status, data, len)` + `_compile ()` + `http_response_send (res, http_receive)` + `_delete ()`, `http_response_create_and_send ()`, `http_response_send_split ()` | `cerver_http_response_set_status (context, status)` (when it is not 200) and `cerver_http_response_send (context, data, len)`, or `cerver_http_response_send_content (context, type, data, len)` |
| `http_response_add_header ()`, `http_response_header_set ()`, `_header_add ()`, `_header_set_with_name ()`, `_header_add_with_name ()` | `cerver_http_response_set_header (context, type, value)`, `_add_header ()`, `_set_header_with_name ()`, `_add_header_with_name ()`, before the send |
| `http_response_add_content_type_header ()`, `_add_content_length_header ()`, `_add_json_headers ()` | not needed |
| `http_response_render_json ()`, `http_response_json_custom_send ()`, `_json_custom_reference_send ()`, `http_response_create_json ()` | `cerver_http_response_send_json (context, json, len)` |
| `http_response_render_text ()` (it sent `text/html`) | `cerver_http_response_send_content (context, HTTP_CONTENT_TYPE_HTML, text, len)`; `cerver_http_response_send_text ()` is `text/plain` |
| `http_response_json_msg ()`, `_json_error ()`, `_json_key_value ()`, `_json_int_value ()`, `_json_real_value ()`, `_json_bool_value ()` and their `_send ()` | `cerver_http_response_send_json_message (context, status, message)`, `_send_json_error ()`, `_send_json_key_value ()`, `_send_json_integer ()`, `_send_json_real ()`, `_send_json_boolean ()` |
| `http_response_send (oki_doki, http_receive)`, `bad_request_error`, `bad_user_error`, `bad_auth_error`, `not_found_error`, `server_error` | `cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK)`, `_BAD_REQUEST`, `_BAD_USER`, `_BAD_AUTH`, `_NOT_FOUND`, `_SERVER_ERROR`; the global responses are not declared in the installed headers |
| `http_response_send_file (http_receive, status, filename)`, `http_response_handle_video ()`, and their `_generate ()` | `cerver_http_response_send_file (context, filename)`, `cerver_http_response_send_video (context, filename)`, with the path already written |
| `http_response_stream_begin (http_receive, res)`, `_stream_write ()`, `_stream_end ()`, `_stream_is_active ()` | `cerver_http_response_stream_begin (context)` with the status and the headers of the context, `_stream_write (context, data, len)`, `_stream_end (context)`, `_stream_is_active (context)` |
| a response created once and sent many times (`HttpResponse *`) | `CerverHttpPrepared *`: `cerver_http_prepared_create (status, type, data, len)`, `_create_json_message ()`, `_create_json_error ()`, `_create_json_key_value ()`, `_set_header ()`, `_set_header_with_name ()`, `_delete ()`, and `cerver_http_response_send_prepared (context, prepared)` |

- **A response without its length and a header given as bytes can not be written by an application anymore**
  (`http_response_create_and_send ()` without `Content-Length`, `http_response_set_header ()` with the bytes of a
  header): the methods that sent them are internal

**The routes: only groups and endpoints**

**Removed:** `HttpRoute` and the first routes API (`http_route_create ()`, `http_route_child_add ()`,
`http_route_set_*`, `http_route_get_custom_data ()`, `http_route_print ()`), `http_cerver_route_register ()`,
`http_cerver_set_main_route ()`,
`http_cerver_route_stats_print ()` (now `cerver_http_endpoint_stats_print ()`),
`http_cerver_stats_get_children_routes ()`, and the `compatibility` member of the JSON of the routes.

| Before | Now |
|---|---|
| a top level route `http_route_create (METHOD, "api/users", handler)` + `http_cerver_route_register ()` | `cerver_http_group_create (http, "/api/users")` + `cerver_http_group_root_add (group, METHOD, handler)` |
| a child `http_route_create (METHOD, "login", handler)` + `http_route_child_add (parent, child)` | `cerver_http_group_route_add (group, METHOD, "login", handler)`, or `cerver_http_group_get ()`, `_post ()`, `_put ()`, `_patch ()`, `_delete_route ()` |
| `http_route_set_handler (route, OTHER_METHOD, handler)` | another endpoint of the same path |
| `http_route_set_modifier ()`, `_set_auth ()`, `_set_decode_data ()`, `_set_authentication_handler ()`, `_set_pool ()` | `cerver_http_endpoint_set_*` on each endpoint, or `cerver_http_group_set_*` for the group |
| `http_route_set_custom_data ()` + `_set_delete_custom_data ()` | `cerver_http_endpoint_set_custom_data (endpoint, data, delete)` |
| a child of a child | a path with more segments, or `cerver_http_group_subgroup_add (group, "prefix")` |

- A route with children answered the paths below it with its own handler; a group has no handler: every path that
  answers is an endpoint
- **An endpoint with `HTTP_ROUTE_MODIFIER_WEB_SOCKET` and without the handlers of a WebSocket is a registration
  error** (the cerver does not start); a route of the first API like that was answered with 501

## 3.0b-11 (from 3.0b-10)

The first part of L4 of `roadmap.md`: the I/O of the event loops (`CERVER_HANDLER_TYPE_EVENTS`) is new. A loop asks
for operations that complete, over io_uring (with the system calls of cerver, without liburing) or over epoll where
io_uring is not available, and **only the loop uses the socket of a connection**: it reads, it sends and it closes.
The handlers can run in the loop itself. The other handler types (`THREADS`, `POLL`) did not change.

**The event loops**

- **io_uring by default:** the loops of a cerver use io_uring when the kernel has what they need (Linux 6.1) and the
  process is allowed to use it, and epoll otherwise, with a warning that tells why (the default seccomp profile of a
  container blocks io_uring: `EPERM`). **New:** `<cerver/events/events.h>` with `CerverEventsBackend`
  (`CERVER_EVENTS_BACKEND_MAP`: `AUTO`, `URING`, `EPOLL`), `cerver_set_events_backend ()`,
  `cerver_get_events_backend ()`, `cerver_events_backend_to_string ()` and `_description ()`. A cerver that asks for
  `CERVER_EVENTS_BACKEND_URING` does not start where io_uring is not available
- **cerver builds with the header of io_uring of Linux 6.1 or newer** (`<linux/io_uring.h>`): an older one stops
  the build
- **The response of a handler that runs in a pool of threads is sent by its event loop:** `http_response_send ()` and
  the other sends copy what they are given into the output of the connection and return; the loop sends it while the
  handler goes on. They return an error only when a send of the connection already failed (or without memory): a
  send that fails later ends the connection and is counted in its request (`n_failed_responses`), but the handler
  that wrote it already got a success. A handler that writes more than 2^20 bytes that its client has not read waits
  there until the loop sent some, at most the send timeout, and its send fails when the loop gave up meanwhile
- **A response is counted when its event loop sent it whole:** its status (`n_responses_by_status`, the metrics by
  status) and its bytes (`total_bytes_sent`) are counted then, not when its handler wrote it. A response that failed
  is never counted with its status (a thread of a connection counts the status of a response of many pieces when it
  sent its header), and its client left in the response stage only when some of its bytes were sent
  (`n_aborted_requests[HTTP_STAGE_RESPONSE]`), in the one of its handler when none was. `HttpReceive` has
  `response_written` and `response_written_bytes` at its end
- **All the sends of a response of an event loop share its send timeout** (`http_cerver_set_send_timeout_milliseconds ()`):
  the time that its output waits for its client is counted once, whatever the parts that its handler writes
- **`HttpCerver::n_timeout_requests` and `n_limited_requests` are atomic like the other counters:** they were added
  with the mutex of the HTTP cerver and read without it by the stats and the metrics (a data race); code that locked
  `HttpCerver::mutex` to read them reads them with `CERVER_STATS_GET`
- **A request ends in its event loop, when its response was sent:** the request is logged and counted and its data
  is released (the methods that delete the data of a request, the files of its uploads) by the thread of the loop,
  not by the thread of the pool that handled it
- **The files are sent by the loop** with `sendfile ()` without waiting: a file that is not in the memory of the
  system keeps its I/O thread while it is read
- **The connections of an event loop have `TCP_NODELAY`** (from the socket that accepts them): a loop sends each
  response whole
- **The threads of the pools do not read the idle connections anymore** (the F4b of `nightly`, in the 3.0b-10), and
  no thread follows its connection. **Removed:** `http_cerver_set_keep_alive_pool_read ()`,
  `http_cerver_set_keep_alive_follow ()`, `HttpCerver::keep_alive_pool_read`, `keep_alive_follow`,
  `n_pool_read_requests` and `n_followed_requests`, `HTTP_CERVER_DEFAULT_KEEP_ALIVE_POOL_READ`,
  `HTTP_CERVER_DEFAULT_KEEP_ALIVE_FOLLOW`, `HTTP_CERVER_KEEP_ALIVE_FOLLOW_SHORT`, `n_followed` and `n_pool_read` in
  the `connections` of the admin stats, and the metrics `cerver_http_followed_requests_total` and
  `cerver_http_pool_read_requests_total`. `Thpool` keeps its waiter (it is a file of the core), without a use here
- **An idle connection has its own timer:** one whose time ended is closed at most a tick of the timers (2^8 ms)
  after it, the loop does not check its idle connections every 2^8 ms anymore

**The handlers in the event loop**

- **New:** the pool `HTTP_POOL_LOOP_NAME` (`"loop"`), that every HTTP cerver has and that has no threads: the event
  loop that read a request of that pool handles it and sends its response in the same thread. A group, an endpoint or
  a route chooses it like any pool (`http_group_set_pool ()`, `http_endpoint_set_pool ()`, `http_route_set_pool ()`),
  and `http_cerver_set_handlers_pool ()` sets the pool of every request that did not choose one. **A handler of that
  pool must never wait:** while it runs, its I/O thread handles no other connection. `"loop"` can not be the name of a
  pool that is created anymore
- **The requests of a pipeline that the loop handles leave in one send:** each one ends when its response is
  written, up to 2^5 in a row, and a send that fails then is counted once

**The I/O threads**

- **New:** `CERVER_IO_THREADS_PER_CORE` for `cerver_set_io_threads ()` (a loop for each processor that the process
  can use) and `cerver_set_io_threads_affinity ()` (each loop in its processor)
- `Cerver` has `events_backend` and `io_threads_affinity` at its end, and `HttpCerver` has `loop_pool` and
  `handlers_pool` after `pools_started`: a binary that allocates them itself is built again

## 3.0b-10 (from 3.0b-9)

The sync of `labs` before L4 (L0.5 of `roadmap.md`): the whole form of keep-alive of `nightly` (its 2.1b-19, F4b, over
the parser of the 3.0b-9), its 2.1b-20 and with it the Release 1.9 of `core` and the 2.0b-77 of `http`, and the policy
of the versions and the methods that HTTP Garden showed. Some structs grow or change their fields (a binary that
allocates them itself is built again), and some functions change what they do.

**HTTP**

- **Every HTTP/1.x is served:** a minor above 1 is read as 1 (RFC 9112 section 2.3), so `HTTP/1.2` gets the response
  of an `HTTP/1.1` request (it was 400); `HTTP/0.9` and `HTTP/2.0` are still 505, another major still 400
- **A method that cerver does not implement is 501** (RFC 9110 section 9.1): a token that is not one of
  `REQUEST_METHOD_MAP` (the methods of RTSP, a method in lower case) is the new error
  `CERVER_HTTP_PARSER_ERROR_METHOD_UNKNOWN` (19) of the parser, that was `CERVER_HTTP_PARSER_ERROR_METHOD` and 400; what
  is not a token or is longer than the longest method is still `METHOD` and 400
- **A response without its length says `Connection: close`:** its body ends with the close of the connection, that
  was already closed after it; now the response announces it
- **`http_cerver_static_path_add ()` returns NULL** when its path, its characters or its place in the list can not
  be allocated (it returned a static path with a NULL path, or one that was not in the list)
- **The query params and the values of a form live in the arena of the request:** `HttpRequest::query_params` and
  `body_values` are NULL until `http_request_get_query_params ()` and `http_request_get_body_values ()` create them (a
  copy of each pair), so code that read the fields reads the getters; `http_request_query_params_get_value ()` and
  `http_request_body_get_value ()` read the pairs of the arena without allocating (`HttpRequest::query_pairs`,
  `n_query_pairs`, `body_pairs` and `n_body_pairs` at its end)
- `HttpCerver` has `keep_alive_pool_read` and `n_pool_read_requests` at its end; `n_pool_read` in the `connections`
  and `parked_microseconds` in the pools of the admin stats, the metrics `cerver_http_pool_read_requests_total` and
  `cerver_http_pool_parked_seconds{pool}`

**Keep-alive and the event loops**

- **The threads of the pools read the next request of an idle connection:** with `CERVER_HANDLER_TYPE_EVENTS` and
  connections that are kept (the default), the threads of each pool wait for the sockets of the idle connections whose
  last request was of the pool when the queue of the pool is empty, and the one that gets a socket reads, parses and
  handles its request without the event loop. The loop reads it when no thread of its pool waits, when requests of
  that pool wait in the loop or when the loop rejects them. `http_cerver_set_keep_alive_pool_read (false)` gives back
  the reads of the 3.0b-9
- **The authentication before the body of the next request of a kept connection runs in the thread that reads it**
  (or that follows its connection), when the request is of the pool of that thread
- **A thpool can wait on something else than its queue:** `Thpool` has `waiter`, `num_threads_waiting` and
  `waiter_wakes` at its end (`ThpoolWaiter`, `ThpoolWaited`, `thpool_set_waiter ()`,
  `thpool_get_num_threads_waiting ()`, `CERVER_PRIVATE`)
- **The memory of a connection of an event loop is released with its loop:** one that its recycled connections do not
  keep loses its arena and its head buffer but keeps its struct
- **The pause of the accept is 2^4 ms** (`EVENT_LOOP_ACCEPT_BACKOFF`); `EventLoop` has `accept_resume` instead of
  `accept_timer`, and `EventSource` has `poller`

**The core (the Release 1.9)**

- **A send that times out ends its connection:** a send to a peer that does not read in all its send timeout (or the
  deadline of an HTTP response) shuts down its socket, so the next sends fail at once (EPIPE) instead of waiting each
  one for its own timeout. **New:** `socket_end_on_send_timeout ()` (`CERVER_PRIVATE`)
- **The events and errors of a client share their arguments** like the ones of the cerver: `ClientEvent` and
  `ClientEventData` have `shared_args` and `shared_response` at their end, `ClientError` and `ClientErrorData` have
  `shared_args`; an event or an error that is replaced or unregistered while a trigger still runs keeps its arguments
  (and its response) until that trigger releases its data
- **`files_create_dir ()` of a directory that exists returns 0** (it returned 1); `file_n_read ()` sets `n_read` (it
  added to it) and takes a NULL one; `file_receive_actual ()` removes a file that fails after it was opened; a BMP is
  found by its bytes

**The tests**

- The macros `test_check_ptr_eq`, `_ptr_ne`, `_unsigned_ne`, `_unsigned_gt`, `_int_ne` and `_int_gt` of `test/test.h`
  put their arguments in parentheses
- The send timeout of `test/http/disconnect.c` scales with `test_time_scale ()`, and the routing test of the balancer
  waits for the counter of the packets that it sent
- The oracle of the comparisons with llhttp (`test/conformance/outcome.h`) gives llhttp any version and applies the
  policy of cerver in its callbacks

## 3.0b-9 (from 3.0b-8)

The parsers of cerver (L3 of `roadmap.md`): `cerver/http/parser/` reads HTTP/1.1 and the multipart bodies with code
of its own, in place of llhttp 9.4.3 and of the copy of multipart-parser-c, that leave the library. A request gets the
same response as before, except the two cases below; the structs of the receive and the API of the parser change.

**The structs and the API**

- **New:** `cerver/http/parser/{parser,head,body,multipart}.h`, in the umbrella `cerver/http/http.h`: the types
  `CerverHttpParser`, `CerverHttpParserLimits`, `CerverHttpHead`, `CerverHttpField`, `CerverHttpSpan`,
  `CerverHttpMultipart` and `CerverHttpMultipartCallbacks`, the errors of `CERVER_HTTP_PARSER_ERROR_MAP`, the results
  `CERVER_HTTP_PARSER_RESULT_*` and the methods `cerver_http_parser_*`, `cerver_http_head_*` and
  `cerver_http_multipart_*`
- **Removed:** `cerver/http/parser/{api,helpers,llhttp}.h` with every `llhttp_*` and the types of llhttp, and the
  group `http_multipart_parser` of `cerver/http/requests/multipart.h` (`multipart_parser`,
  `multipart_parser_settings`, `multipart_parser_init ()`, `multipart_parser_execute ()`, `multipart_parser_free ()`)
- **`HttpReceive`:** `parser` is a `CerverHttpParser` (it was an `llhttp_t`), without `settings`, `protocol_length`,
  `protocol_other`, `url_buffer`, `field_buffer`, `value_buffer`, `header_size` and `n_headers`; new `fields`,
  `fields_capacity` and `fields_inline` (the array of the fields of its requests: 32 of its own, one that doubles for
  a request with more), `head_buffer` (the head that does not arrive whole) and `body_handler`; `mpart_parser` is a
  `CerverHttpMultipart *` that points to the new `multipart` (it was allocated for each request), without
  `mpart_settings`
- **`HttpReceiveResources`** has `arena` and `head_buffer` (it had `url_buffer`, `field_buffer` and `value_buffer`),
  and the context of a handler thread lends one `head_buffer` instead of those three
- **`HttpRequest::strings_in_arena`:** the url, the query and the headers of a request that the receive read are views
  of the copy of its head in the arena of the request (one copy instead of one `String` for each piece that llhttp
  gave)
- **`HttpParserLenient`** and `HTTP_PARSER_LENIENT_*` keep their names and their values, on a table of their own
  (`HTTP_PARSER_LENIENT_MAP` in `cerver/http/parser/parser.h`, not on the one of llhttp);
  `http_parser_lenient_string ()` and `http_parser_lenient_description ()` live there too.
  `HTTP_RECEIVE_PARSER_STOP` is not public any more (it was the `HPE_USER` of llhttp)

**What the parser does that llhttp did not** (the only responses that change)

- **A request line without a version** (the form of HTTP/0.9) is answered with 505: llhttp took it without calling
  the callback where cerver checked the version, so it reached the handlers
- **The name of a field never has the spaces** that `HTTP_PARSER_LENIENT_HEADERS` takes before its colon, so
  `Content-Type :` is the known header Content-Type

**Tests and scripts:** `make REFERENCES=<folder>` builds the conformance of HTTP (`make conformance`,
`test/bin/conformance/http`) and the differential fuzzers `llhttp` and `parts` with the upstream llhttp 9.4.3 and
multipart-parser-c `772639cf`, that `Dockerfile.conformance` and `Dockerfile.fuzz` download; without it they are not
built (the `differential` of the 3.0b-8, against the libjwt of the system, is another target). `bash
test/conformance/http.sh` runs the corpus of llhttp (`test/conformance/http.txt` has the verdicts).
`CERVER_HTTP_PARSER_SCALAR` builds the parser without its kernels of NEON, SSE2 and SSSE3. `benchmarks/http-parser.c`
is gone: `benchmarks/competitors/` measures the parser against llhttp, picohttpparser and http_parser 2.9.4 (the new
cases `cookies`, `chunked` and `pipeline`), and the new module `multipart` against multipart-parser-c.
`bash test/conformance/garden.sh` runs the HTTP Garden with cerver as one of its origins (`Dockerfile.garden`,
`test/web/garden.c`).

## 3.0b-8 (from 3.0b-7)

The JWT of cerver (L2 of `roadmap.md`): `cerver/jwt/` signs and verifies the tokens (RFC 7515, 7518 and 7519) over
the JSON of cerver, with the keys and the signatures of `cerver/crypto/`, that only the provider of OpenSSL
computes. The JWT that came from libjwt and the copy of Jansson are gone, with their headers, their 56 `jwt_*`
methods and their rows of `thirdparty.md`. A program that used the `jwt_*` of cerver moves to the `cerver_jwt_*`
(the table below); there is no layer of compatibility. **The tokens are the same bytes:** a token that the 3.0b-7
or the 2.x signed is verified, and the same values with the same key give the same token (HS256, HS384, HS512,
RS256, RS384 and RS512; an ES token has a random part).

**The JWT of libjwt left the API**

- **`cerver/http/jwt/{jwt,alg,key}.h` do not exist**, and `libcerver.so` does not export the 56 `jwt_*` methods
  (`jwt_new ()`, `jwt_decode ()`, `jwt_encode_str ()`, `jwt_add_grant ()`, `jwt_get_grant ()`, `jwt_validate ()`,
  `jwt_key_create ()`, …): a binary that calls one does not link. The names are free again for the libjwt of the
  system. `cerver/jwt/{jwt,key,sign,verify,claims}.h` are in `cerver/cerver.h`
- **`jwt_alg_t` is `CerverJwtAlgorithm`** (`cerver/jwt/jwt.h`): `JWT_ALG_HS256` … `JWT_ALG_ES512` are
  `CERVER_JWT_ALGORITHM_HS256` … `CERVER_JWT_ALGORITHM_ES512` with the same numbers (1 to 9), and
  `CERVER_JWT_ALGORITHM_NONE` is 0. **10 was `JWT_ALG_TERM` (`JWT_ALG_INVAL`) and is `CERVER_JWT_ALGORITHM_PS256`**:
  11 and 12 are PS384 and PS512, 13 is `CERVER_JWT_ALGORITHM_EDDSA`, and what is not an algorithm is
  `CERVER_JWT_ALGORITHM_NONE`. `JWT_DEFAULT_ALG` is `HTTP_CERVER_DEFAULT_JWT_ALGORITHM`
- **`http_cerver_auth_set_jwt_algorithm ()`** takes a `CerverJwtAlgorithm`; `HttpCerver::jwt_alg` has that type,
  `HttpCerver::jwt_private_key` and `jwt_public_key` are `CerverJwtKey *`, and the struct has
  `HttpCerver::jwt_subject`. **`HttpJwt` lost its `jwt` field** (the `struct jwt *` of libjwt) and **`HttpRequest`
  has `claims`**: the three structs changed their layout, so what uses them is built again
- **The token of `http_cerver_auth_generate_jwt ()` is released with `free ()`**, it was released with
  `jwt_free_str ()`. `http_cerver_auth_generate_jwt_actual ()` and `http_cerver_auth_generate_bearer_jwt_actual ()`
  (`CERVER_PRIVATE`) take a `const CerverJwtKey *`

| The JWT of libjwt | The JWT of cerver |
|---|---|
| `jwt_t`, `jwt_new ()`, `jwt_free ()`, `jwt_dup ()` | None: a token is a text; its claims are a `const CerverJsonValue *` that `cerver_jwt_verify ()` reads in the arena of the caller |
| `jwt_alg_t`, `jwt_alg_str ()`, `jwt_str_alg ()`, `jwt_get_alg ()`, `jwt_set_alg ()` | `CerverJwtAlgorithm`, `cerver_jwt_algorithm_to_string ()`, `cerver_jwt_algorithm_from_string ()`, `cerver_jwt_key_algorithm ()`: the algorithm is the one of the key, a token never sets it |
| `JwtKey`, `jwt_key_create ()`, `jwt_key_check_strength ()`, `jwt_key_delete ()` | `CerverJwtKey`: `cerver_jwt_key_create_secret ()`, `cerver_jwt_key_create_pem ()`, `cerver_jwt_key_create_jwk ()` or `cerver_jwt_key_create ()` with a `CerverCryptoKey`; they check the strength; `cerver_jwt_key_delete ()` |
| `JwtKeyError`, `jwt_key_error_to_string ()`, `jwt_key_type_to_string ()` | `CerverJwtError` and `cerver_jwt_error_to_string ()`; `cerver_jwt_key_is_private ()`, and `cerver_crypto_key_type ()` of `cerver_jwt_key_crypto ()` |
| `jwt_key_sign ()`, `jwt_key_verify ()` | `cerver_crypto_sign ()`, `cerver_crypto_verify ()` (`cerver/crypto/signature.h`) with a `CerverCryptoKey` |
| `jwt_add_grant ()`, `jwt_add_grant_int ()`, `jwt_add_grant_bool ()`, `jwt_add_grants_json ()`, `jwt_del_grants ()` | The claims are the text of a JSON object, written with a `CerverJsonWriter` |
| `jwt_encode_str ()`, `jwt_encode_with_key ()`, `jwt_encode_fp ()`, `jwt_free_str ()` | `cerver_jwt_sign ()` into a buffer of the caller of `cerver_jwt_sign_size ()` bytes; nothing to release |
| `jwt_decode ()`, `jwt_decode_with_key ()` | `cerver_jwt_verify ()`: the size, the three parts, the header, the signature and then the claims with their validation, in one call |
| `jwt_get_grant ()`, `jwt_get_grant_int ()`, `jwt_get_grant_bool ()`, `jwt_get_grants_json ()` | `cerver_json_object_get ()` and the getters of `cerver/json/value.h` on the claims; `cerver_json_write ()` for their text; `http_request_claims ()` for the ones of the bearer of a request |
| `jwt_add_header ()`, `jwt_add_header_int ()`, `jwt_add_header_bool ()`, `jwt_add_headers_json ()`, `jwt_del_headers ()`, `jwt_get_header ()`, `jwt_get_header_int ()`, `jwt_get_header_bool ()`, `jwt_get_headers_json ()` | None: the header that cerver writes is `{"alg":"<algorithm>","typ":"JWT"}`, and the header of a token that it verifies is not given |
| `jwt_valid_t`, `jwt_valid_new ()`, `jwt_valid_free ()`, `jwt_valid_set_now ()`, `jwt_valid_set_headers ()`, `jwt_validate ()`, `jwt_valid_get_status ()` | A `CerverJwtValidation` for each call (`now`, `leeway`, `require_expiration`, `issuer`, `subject`, `audience`, `max_size`), for `cerver_jwt_verify ()` or `cerver_jwt_claims_validate ()`; the claims that a header repeats are always checked |
| `jwt_valid_add_grant ()`, `jwt_valid_add_grant_int ()`, `jwt_valid_add_grant_bool ()`, `jwt_valid_add_grants_json ()`, `jwt_valid_del_grants ()`, `jwt_valid_get_grant ()`, `jwt_valid_get_grant_int ()`, `jwt_valid_get_grant_bool ()`, `jwt_valid_get_grants_json ()` | `CerverJwtValidation::issuer`, `subject` and `audience`; any other claim is compared by the program with its getter |
| `jwt_error_t` (`JWT_VALIDATION_*`), `jwt_error_str ()` | `CerverJwtError` (`CERVER_JWT_ERROR_*`: one value, not a mask), `cerver_jwt_error_to_string ()` |
| `jwt_dump_fp ()`, `jwt_dump_str ()` | None |

**The tokens that a cerver takes**

- **`iat` is checked:** a token that was issued in the future (after the clock plus the leeway of
  `http_cerver_auth_set_jwt_leeway_seconds ()`) is not valid; `iat` was never read. Like `exp` and `nbf`, an `iat`
  that is not an integer is not valid. **The leeway is 0 by default:** a cerver that verifies the tokens that
  another host just signed refuses them while the clock of that host is ahead of its own, so the cervers that
  share tokens set a leeway of the seconds that their clocks can differ
- **`http_cerver_auth_set_jwt_subject ()` is new:** with it, the `sub` of a token must be that string. Without it
  nothing changes
- **A size of 0 in `http_cerver_auth_set_jwt_max_size ()` is `CERVER_JWT_SIZE_MAX` (2^20)**, the limit of every
  token; it was no limit. The default is still 2^13
- **The header of a token that cerver did not write is read with limits:** at most `CERVER_JWT_HEADER_SIZE_MAX`
  (2^10) characters and `CERVER_JWT_HEADER_DEPTH` (2^2) levels, without a key more than once and without a null
  character; with a `crit` member it is refused (no extension is understood); and an `iss`, a `sub` or an `aud`
  that it repeats must be equal to the one of the claims, whatever their type is (an `iss` or a `sub` that was
  not a string was not compared)
- **An integer between 2^63 and 2^64 - 1 in the claims or in the header is read** (the JSON of cerver has it as an
  unsigned): the copy of Jansson refused the whole token. As `exp`, `nbf` or `iat` it is not a time, and the token
  is not valid
- **The algorithms PS256, PS384, PS512 (RSA of at least 2048 bits) and EdDSA (Ed25519 or Ed448) are new.** The rules
  of the keys are the ones of before: a secret with at least the bytes of its digest that is not the text of a PEM,
  RSA of at least 2048 bits, the curve of its ES algorithm, a PEM with a passphrase is never read. A key of RSA of
  more than `CERVER_CRYPTO_RSA_BITS_MAX` (2^14) bits is refused
- **The file of a key that starts with `{` is a JWK** (RFC 7517; the spaces before it do not count), also for an
  HS algorithm: **a secret whose first character is `{` was the secret of its bytes and is now read as a JWK**, and
  the cerver does not start if it is not one. A JWK is an `oct`, an `RSA`, an `EC` (P-256, P-384, P-521) or an
  `OKP` (Ed25519, Ed448) key; one with a `use` that is not `sig`, or with `key_ops` without `sign` and without
  `verify`, is refused
- With `HTTP_AUTH_DEBUG`, a token that is not valid logs its `cerver_jwt_error_to_string ()`

**`cerver/crypto` has keys and signatures** (`cerver/crypto/key.h`, `cerver/crypto/signature.h`, both in
`cerver/cerver.h`): `CerverCryptoKey` (a secret, a PEM or a JWK), `cerver_crypto_sign ()` and
`cerver_crypto_verify ()` with the 14 algorithms of `CERVER_CRYPTO_SIGNATURE_MAP`, and `cerver_crypto_equal ()` in
`cerver/crypto/memory.h`. `src/cerver/crypto/openssl.c` is the only file of cerver that includes OpenSSL.
`libcerver.so` exports 1815 symbols, it exported 1837: the 56 `jwt_*` are gone and 34 are new (17
`cerver_crypto_*`, 15 `cerver_jwt_*`, `http_cerver_auth_set_jwt_subject ()` and `http_request_claims ()`).

**Tests and scripts:** `test/bin/jansson`, `test/jansson/`, the keys of `test/jwt/keys/` (the ones of the tests are
in `test/crypto/keys/`) and the fuzz targets `jansson` and `compare` are gone. `test/bin/crypto` and `test/bin/jwt`
have the examples of RFC 4231, 7515, 7517, 7520, 8032 and 8037; the fuzz targets `jwk` and `differential` are new,
and `differential` (`make TYPE=test CC=clang differential`, `test/fuzz/differential/jwt.c`) needs the libjwt of the
system, that `Dockerfile.fuzz` installs. `make conformance` also builds `test/bin/conformance/jwt`, that
`test/conformance/jwt.sh` runs with the vectors of Wycheproof of `Dockerfile.conformance`.
`benchmarks/competitors/` measures the JWT against libjwt, l8w8jwt and jwt-cpp, that `Dockerfile.competitors`
builds from their sources, and its backend `legacy` of the JSON is gone.

## 3.0b-7 (from 3.0b-6)

HTTP over the JSON of cerver (the second beta of L1 of `roadmap.md`): the stats of the admin routes, the routes
json, the json bodies of the responses and the claims of a token are written and read with `cerver/json`, and the
copy of Jansson is not part of the API anymore. A program that used the `json_*` of cerver moves to the
`cerver_json_*` (the table below); there is no layer of compatibility. The copy of Jansson stays inside the library,
without its headers and without its symbols, only for the JWT, until the JWT of cerver (L2) removes both.

**The JSON of Jansson left the API**

- **`cerver/http/json/*.h` are not installed** (`json.h`, `value.h`, `config.h`, `types.h`, `internal.h`,
  `private.h`, `hashtable.h`, `utf.h`: they are in `src/cerver/http/json/`), and the umbrella `cerver/http/http.h`
  does not include `cerver/http/json/json.h`. `cerver/json/json.h` and its parts are in `cerver/cerver.h`
- **`libcerver.so` does not export the 87 `json_*` methods** (`json_loads ()`, `json_dumps ()`, `json_object_get ()`,
  `json_pack ()`, `json_unpack ()`, `json_decref ()`, …): a binary that calls one does not link. The names are free
  again for the Jansson of the system
- **The grants and the headers of a `jwt_t`** (`jwt_t::grants`, `jwt_t::headers`, `jwt_valid_t::required_grants`)
  are still a `struct json_t *` of the copy, that a program can not read anymore: `jwt_get_grant ()`,
  `jwt_get_grant_int ()`, `jwt_get_grant_bool ()` and `jwt_get_grants_json ()` give them

| Jansson | The JSON of cerver |
|---|---|
| `json_t *` | `const CerverJsonValue *`, a value of a `CerverJsonDocument` |
| `json_error_t` | `CerverJsonError` (its code and the byte of the error), `cerver_json_error_to_string ()`, `cerver_json_error_position ()` |
| `json_loads ()`, `json_loadb ()` | `cerver_json_parse ()` and `cerver_json_document_root ()`; `http_request_json ()` for the body of a request |
| `json_loadf ()`, `json_loadfd ()`, `json_load_file ()`, `json_load_callback ()` | None: the text is read first; `cerver_json_read ()` gives a text as events |
| `json_decref ()`, `json_incref ()` | None: a value lives as long as its document, `cerver_json_document_delete ()` or the arena of the document |
| `json_typeof ()`, `json_is_object ()`, `json_is_array ()`, `json_is_string ()`, `json_is_boolean ()`, `json_is_null ()`, `json_is_number ()` | `cerver_json_type ()`, `cerver_json_is_object ()`, `cerver_json_is_array ()`, `cerver_json_is_string ()`, `cerver_json_is_boolean ()`, `cerver_json_is_null ()`, `cerver_json_is_number ()` |
| `json_is_integer ()`, `json_is_real ()` | `cerver_json_type ()` is `CERVER_JSON_TYPE_INTEGER` (or `CERVER_JSON_TYPE_UNSIGNED`, over 2^63 - 1), `CERVER_JSON_TYPE_REAL` |
| `json_is_true ()`, `json_is_false ()` | `cerver_json_is_boolean ()` with `cerver_json_boolean_value ()` |
| `json_object_get ()` | `cerver_json_object_get ()`, `cerver_json_object_find ()` with the length of the key, `cerver_json_pointer_get ()` |
| `json_object_size ()` | `cerver_json_object_size ()` |
| `json_object_foreach ()`, `json_object_iter ()` and the rest of the iterators | `cerver_json_object_iterator ()` and `cerver_json_object_iterator_next ()` |
| `json_array_size ()`, `json_array_get ()`, `json_array_foreach ()` | `cerver_json_array_size ()`, `cerver_json_array_get ()`, `cerver_json_array_iterator ()` and `cerver_json_array_iterator_next ()` |
| `json_string_value ()`, `json_string_length ()` | `cerver_json_string_value ()`, `cerver_json_string_length ()` |
| `json_integer_value ()` | `cerver_json_integer_value ()`, `cerver_json_unsigned_value ()` |
| `json_real_value ()`, `json_number_value ()` | `cerver_json_real_value ()`, `cerver_json_number_value ()` |
| `json_boolean_value ()` | `cerver_json_boolean_value ()` |
| `json_equal ()` | `cerver_json_equal ()` |
| `json_unpack ()`, `json_unpack_ex ()`, `json_vunpack_ex ()` | None: each value with its getter, that takes a NULL value and one of another type |
| `json_object ()`, `json_array ()`, `json_string ()`, `json_integer ()`, `json_real ()`, `json_true ()`, `json_false ()`, `json_boolean ()`, `json_null ()`, `json_pack ()`, `json_object_set_new ()`, `json_array_append_new ()` | A `CerverJsonWriter`: `cerver_json_writer_object_begin ()`, `_key ()`, `_string ()`, `_integer ()`, `_unsigned ()`, `_real ()`, `_boolean ()`, `_null ()`, `_array_begin ()`, `_array_end ()`, `_object_end ()` and `cerver_json_writer_end ()` |
| `json_dumps ()`, `json_dumpb ()`, `json_dumpf ()`, `json_dump_callback ()` | `cerver_json_writer_init ()` or `cerver_json_writer_init_arena ()`, `cerver_json_writer_text ()` and `cerver_json_writer_length ()`; `cerver_json_write ()` and `cerver_json_writer_value ()` for a value of a document |
| `JSON_COMPACT`, `JSON_INDENT ()`, `JSON_ESCAPE_SLASH`, `JSON_ENSURE_ASCII` | `CERVER_JSON_WRITE_COMPACT`, `cerver_json_writer_set_indent ()`, `CERVER_JSON_WRITE_ESCAPE_SLASH`, `CERVER_JSON_WRITE_ENSURE_ASCII` |
| `JSON_SORT_KEYS`, `JSON_PRESERVE_ORDER`, `JSON_REAL_PRECISION ()` | None: the members are written in the order of the calls, and a real with the least digits that read it back |
| `JSON_REJECT_DUPLICATES`, `JSON_ALLOW_NUL`, `JSON_DECODE_ANY` | `CERVER_JSON_PARSE_REJECT_DUPLICATES`; the default (`CERVER_JSON_PARSE_REJECT_NUL` rejects it); the default |
| `JSON_DISABLE_EOF_CHECK`, `JSON_DECODE_INT_AS_REAL` | None (`CERVER_JSON_PARSE_BIG_AS_REAL` only for an integer that does not fit in 64 bits) |
| `json_object_seed ()`, `json_set_parser_memory_factor ()` | None: nothing is a state of the process; the `CerverJsonLimits` and the arena of each call |
| `json_object_set ()`, `json_object_del ()`, `json_object_update ()`, `json_object_clear ()`, `json_array_append ()`, `json_array_insert ()`, `json_array_remove ()`, `json_copy ()`, `json_deep_copy ()`, `json_string_set ()`, `json_integer_set ()`, … | None: a document is not changed; another text is written with a writer |

**`decode_data` takes the claims of a token as a value of the JSON of cerver**

- **`HttpDecodeData`** (`cerver/http/requests/request.h`) is `void *(*) (const CerverJsonValue *claims)`: the method
  that a bearer authentication calls with the claims of its token got them as a `json_t *` behind a `void *`. It is
  the type of `HttpRoute::decode_data`, `HttpRouteSettings::decode_data`, `HttpStaticPath::decode_data` and
  `HttpCerver::admin_decode_data` (the structs keep their size), and of the argument of `http_route_set_decode_data ()`,
  `http_endpoint_set_decode_data ()`, `http_group_set_decode_data ()`, `http_static_path_set_decode_data ()`,
  `http_cerver_admin_routes_auth_set_decode_data ()` and `http_cerver_auth_validate_jwt ()`. A method with the old
  type is an incompatible pointer for them (an error since gcc 14 and in C++), and one that is forced with a cast
  reads a value of cerver as a `json_t`
- **The claims are valid only during the call** (they are read in the arena of the request, or in one of the call
  of `http_cerver_auth_validate_jwt ()`): a `decode_data` copies what it keeps, as before. A method that used
  `json_unpack (claims, "{s:i, s:s}", "iat", &iat, "id", &id)` reads each claim with `cerver_json_object_get ()`
  and its getter
- **`http_route_set_decode_data_into_json ()`, `http_endpoint_set_decode_data_into_json ()`,
  `http_group_set_decode_data_into_json ()` and `http_cerver_admin_routes_auth_decode_to_json ()`** keep their names
  and what they give: the claims as a json string, released with `free ()`, with the same bytes (the members in the
  order of the token, `", "` and `": "`) but for a claim that is a real (below)
- **The claims of a bearer have at most `HTTP_JWT_CLAIMS_DEPTH` (2^5) levels** of nested arrays and objects: a token
  with more is not valid (the limit was the 2^11 of the parser of Jansson)
- **`http_cerver_auth_jwt_verify ()`** (`CERVER_PRIVATE`) takes the arena where the claims are read and returns
  them, it returned the `jwt_t`; **`http_decode_data_into_json ()`** (`CERVER_PRIVATE`) takes a
  `const CerverJsonValue *`

**What is written with other bytes**

- **A real has the least digits that read it back:** `{"value": 18.123}` where `http_response_json_real_value ()`
  wrote `{"value": 18.123000000000001}`; the same in the reals of the stats of the admin routes
  (`min_process_time`, `max_process_time`, `mean_process_time`, `mean_n_files`, `mean_file_size`, and the `total`,
  `available`, `used` and `used_percentage` of a file system) and in a real claim of
  `http_decode_data_into_json ()`. A real that has few digits (`1.5`, `0.25`, `1e100`) is written as it was
- **Everything else has the same bytes:** the stats, the info, the file systems and the workers of the admin routes,
  the routes json of `http_cerver_routes_generate_json ()`, the bodies of `http_response_json_*` and the json of
  `http_cerver_auth_generate_bearer_jwt_json ()`. A member whose string is not UTF-8 or whose real is not a number
  is still left out of the stats, and a body or a token json with a value that is not UTF-8 is still an error

**Tests and scripts:** `make install` and the `Dockerfile` do not install `cerver/http/json/`. `test/bin/jansson`,
`test/bin/json` (the bytes of the writer against the ones of Jansson), the fuzzers `jansson`, `compare` and `jwt`,
and the backend `legacy` of `benchmarks/competitors/` use the copy of Jansson from its objects and its headers in
`src/`. `benchmarks/server` has `GET /bench/auth`, a route with a bearer, when `BENCH_AUTH` names the file of its
HS256 secret, and `benchmarks/load` sends the value of `LOAD_AUTHORIZATION` in its `Authorization` header;
`test/performance.sh` counts the allocations of a request with a bearer (`AUTH_MAX_ALLOCATIONS`, 39 with the JWT of
this beta).

## 3.0b-6 (from 3.0b-5)

The JSON of cerver (the first beta of L1 of `roadmap.md`): `cerver/json`, a new module written from scratch, next to
the copy of Jansson of `cerver/http/json`, that nothing loses yet. The beta adds and breaks little: one struct is
bigger and some files of the tests have other names. The JSON of Jansson leaves the API in the 3.0b-7.

**The structs and the API**

- **`HttpRequest` is bigger:** it has `json`, `json_error` and `json_read` before `keep_files`, so `keep_files`,
  `id`, `client_ip`, `arena` and `own_arena` moved; a binary built with the 3.0b-5 that reads them is built again.
  `cerver/http/requests/request.h` includes `cerver/json/json.h`
- **New:** `cerver/json/{json,document,value,pointer,events,writer}.h`, in the umbrella `cerver/cerver.h`: the types
  `CerverJsonDocument`, `CerverJsonValue`, `CerverJsonError`, `CerverJsonLimits`, `CerverJsonEvents` and
  `CerverJsonWriter`, and the methods `cerver_json_*`; `http_request_json ()`. The names do not collide with the
  ones of Jansson (`json_*`, `JSON_*`), so a file can include both
- **`libcerver.so` exports three methods for the tests of the JSON,** `cerver_json_scan_string_stop ()`,
  `cerver_json_number_power ()` and `cerver_json_object_table_probes_set ()` (`CERVER_PRIVATE`, declared in
  `src/cerver/json/internal.h`): they are not part of the API

**What the JSON of cerver does that the one of Jansson does not** (for the code that moves to it, the 3.0b-7 moves
the one of cerver)

- **A text is any value,** not only an array or an object (`JSON_DECODE_ANY` is the default)
- **An object keeps every member,** also the ones with a key that is more than once: a search answers the last one,
  as Jansson does, and `cerver_json_object_size ()` and the iterators count all of them.
  `CERVER_JSON_PARSE_REJECT_DUPLICATES` is the `JSON_REJECT_DUPLICATES` of Jansson
- **A string and a key can have an escaped NUL** (the `JSON_ALLOW_NUL` of Jansson is the default, and it also takes
  it in a key): a string has its length. `CERVER_JSON_PARSE_REJECT_NUL` rejects it
- **An integer from 2^63 to 2^64 - 1 is a value,** `CERVER_JSON_TYPE_UNSIGNED`; one that does not fit in 64 bits is
  an error, or a real with `CERVER_JSON_PARSE_BIG_AS_REAL` (the `JSON_DECODE_INT_AS_REAL` of Jansson makes every
  integer a real: it has no equivalent)
- **A NUL byte outside a string is always an error:** `json_loadb ()` skips the one that follows a number or a
  literal (`[1\0, 2]` is `[1, 2]` for it)
- **A real is written with the least digits that read it back:** `0.1` and `1.5e-7`, where Jansson writes
  `0.10000000000000001` and `1.4999999999999999e-7`; everything else is written with the same bytes, with the same
  flags (`CERVER_JSON_WRITE_COMPACT`, `_ESCAPE_SLASH`, `_ENSURE_ASCII`, and `cerver_json_writer_set_indent ()` for
  `JSON_INDENT ()`). The keys are written in the order of their text; there is no `JSON_SORT_KEYS`
- **A document is not changed and has no references:** it lives in its arena, and there is no `json_pack ()`,
  `json_unpack ()`, `json_object_set ()` nor `json_decref ()`; a text is written value by value with a
  `CerverJsonWriter`
- **The limits are arguments of each call** (`CerverJsonLimits`: levels, bytes and values), not a state of the
  process like `json_set_parser_memory_factor ()`. No limit takes a text over `CERVER_JSON_SIZE_MAX` (`1 << 30`
  bytes): the values of a document know each other by distances of 32 bits
- **The hash of the keys is only of the objects with more than 32 members,** with a seed that the process takes by
  itself the first time (the random bytes of the kernel), not in `http_cerver_global_init ()`; a table that chosen
  keys fill is not used, and its object is searched member by member

**Tests and scripts:** the tests of the copy of Jansson are `test/jansson/` (`test/bin/jansson`) and its fuzzer is
the target `jansson`; `test/json/`, `test/bin/json` and the target `json` are the ones of `cerver/json`, with the new
targets `compare`, `number`, `writer` and `scan`. `make conformance` builds `test/bin/conformance/json`, that
`bash test/conformance/json.sh` runs over JSONTestSuite in the image of `Dockerfile.conformance`.
`test/performance.sh` expects 0 allocations for a POST JSON (they were 14). `benchmarks/competitors/` measures
`cerver` (the new JSON) and `legacy` (the copy of Jansson), with the slowest and the fastest run of each measure, a
`search` operation and the case `texts` (long strings without escapes).

## 3.0b-5 (from 3.0b-4)

The event loop, keep-alive and the named pools of `nightly` (its F3, F4 and F5, the 2.1b-15 to the 2.1b-17), ported
by hand with the stop of the 3.0b-4: `CERVER_HANDLER_TYPE_EVENTS`, a new handler type that is opt-in and only for a
web cerver. Some structs are bigger (a binary built with the 3.0b-4 is built again); the entries «2.1b-15», «2.1b-16»
and «2.1b-17» of the `incompatibilities.md` of `nightly` have every detail.

**The structs and the API**

- **The structs are bigger, and some fields moved:** `Cerver` ends with `n_io_threads`, `max_connections`,
  `overload_wait_timeout` and `event_loops`; `HttpReceive` with `connection`, `pause` (the new enum
  `HttpReceivePause`), `authorize_pending` and `n_requests`; `HttpCerver` with the keep-alive settings, the pools,
  the health and ready routes and their counters; `Thpool` with `queue_awaited`; `CerverReceive` has `n_requests`
  and `idle_deadline` before `recycle_next`. `HttpRouteSettings` has `pool_name` and `pool` before its middlewares,
  so `middlewares` and `web_socket` moved in it, and with them the fields of `HttpEndpoint` and `HttpGroup` after
  their settings; `HttpRoute` has `pool_name`
- **`CERVER_HANDLER_TYPE_MAP` has a fourth row,** `CERVER_HANDLER_TYPE_EVENTS` = 3, with `cerver_set_io_threads ()`
  (`CERVER_DEFAULT_IO_THREADS`, 1), `cerver_set_max_connections ()` (`CERVER_DEFAULT_MAX_CONNECTIONS`, 2^14) and
  `cerver_set_overload_wait_timeout ()` (`CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT`, 2^5 secs); the other handler types
  ignore the three. `cerver_start ()` fails with EVENTS in a cerver that is not `CERVER_TYPE_WEB` or that has no
  thpool threads
- **`HttpReceiveDispatch` has two more values,** `HTTP_RECEIVE_DISPATCH_HEALTH` (6) and `HTTP_RECEIVE_DISPATCH_READY`
  (7), and `HTTP_RECEIVE_DISPATCH_MAX` is 8
- **New:** `http_cerver_set_keep_alive ()`, `http_cerver_set_keep_alive_timeout ()` and its `_milliseconds`,
  `http_cerver_set_keep_alive_requests ()`, `http_cerver_set_keep_alive_follow ()`,
  `HTTP_RESPONSE_CONNECTION_KEEP_ALIVE`; `cerver/http/core/pool.h` (in the umbrella `cerver/http/http.h`) with
  `HttpPool`, `http_cerver_pool_create ()` and its setters, `http_group_set_pool ()`, `http_endpoint_set_pool ()`
  and `http_route_set_pool ()`; `http_cerver_set_health_route ()`, `http_cerver_set_ready_route ()` and
  `http_cerver_is_ready ()`; `thpool_has_queued ()`
- **The metrics and the stats of the admin routes have new series and keys,** none changed: the pools, the
  connections, the health and ready requests, the reused and the followed requests and the time of the writes of
  the uploads. A client that rejects a key that it does not know has to accept them

**With `CERVER_HANDLER_TYPE_EVENTS`** (what is different from THREADS in the same cerver)

- `decode_data` of a route with a Bearer token and the uploads generators run in an I/O thread, so they must not
  wait; the custom authentication, the handlers, the middlewares and the static files run in the thpool or in the
  pool of their route
- `CERVER_OVERLOAD_POLICY_WAIT` parks a request in its loop up to `cerver_set_overload_wait_timeout ()` and then
  answers 503 with `Retry-After`, the accept is not stopped; the requests go to the thpool in the order that they
  are complete; `SO_REUSEPORT` is set with more than one I/O thread
- **The stop wakes up the loops with the stop pipe of the 3.0b-4:** the thread in `cerver_start ()` waits on its
  read end too, so `cerver_stop_request ()` from a signal handler stops a cerver with event loops; a cerver whose
  pipe could not be created does not start its event loops
- **Keep-alive is on:** a response has `Connection: close` only when its connection is closed after it (an HTTP/1.1
  client that is kept gets no header, an HTTP/1.0 one `Connection: keep-alive`), pipelined requests are answered
  in their order, an idle connection is closed after `keep_alive_timeout` without a response, and at
  `cerver_set_max_connections ()` a new connection takes the place of the one that has been idle the longest. A
  client that reads a response until the end of its connection has to use its `Content-Length` or send
  `Connection: close`; a cerver that wants the close of before calls `http_cerver_set_keep_alive (http_cerver, false)`
- **The named pools only start with EVENTS;** with `THREADS` or `POLL` a cerver logs a warning and every request
  runs in the thread of its connection. A route with a pool that the cerver does not have stops the cerver when it
  starts. A path set as the health or the ready route is answered by cerver for GET and HEAD before the routes tree
  (the ready route answers 503 without closing its connection)

**With `THREADS` or `POLL`,** only after `http_cerver_set_keep_alive (http_cerver, true)`: the thread that handled a
request stays with its connection until its next request while no other connection waits for a thread.

**Tests and scripts:** the web servers of the tests take their handler type from `CERVER_TEST_HANDLER` (`threads`
by default, `events`) and their I/O threads from `CERVER_TEST_IO_THREADS`; `test/integration.sh` and
`test/nginx/run.sh` run the web pairs once per handler (`HANDLERS`); `test/performance.sh` also fails when EVENTS is
below 90 % of the req/s of THREADS, and below 150 % with a connection that is kept; `benchmarks/load` takes
`LOAD_KEEP_ALIVE` and `benchmarks/server` the handler type, its I/O threads and `BENCH_KEEP_ALIVE`. `make
DEFINES="…"` keeps the `-D CERVER_CRYPTO_OPENSSL` of the provider (`override`).

## 3.0b-4 (from 3.0b-3)

The backlog of the review of the code: the fixes of the 1.9b-2 (`core`) and of the 2.0b-75 (`http`), what had no
use is removed, and the owner of a stream of WebSocket. The wire of HTTP changes for the videos (RFC 9110), some
structs change their fields (a binary built with the 3.0b-3 is built again) and some functions go away.

- **Removed** (they had no use; `core` and `http` deprecated them): `cerver_set_sockets_pool_init ()` and
  `CERVER_DEFAULT_SOCKETS_INIT`; `lobby_stats_set_threshold_time ()`; `lobby_get ()` and `lobby_search_with_id ()`
  (`lobby_get_reference ()` and `lobby_search_with_id_reference ()` take the reference with the lock);
  `timer_get_gmt_time ()` and `timer_get_local_time ()` (`timer_get_gmt_time_r ()` and `timer_get_local_time_r ()`);
  `game_set_player_comparator ()` and `GameCerver::player_comparator`; the field `threshold_time` of
  `ConnectionStats`, `ClientStats`, `AdminCerverStats` and `LobbyStats` (only `CerverStats` has it, and it works);
  `CONNECTION_DEFAULT_BAD_PACKETS`, `SERVICE_CONNECTION_NAME_SIZE`, `SERVICE_DEFAULT_MAX_SLEEP`, the
  `GAME_DEFAULT_*` macros and `ClientEvent::request_type`
- **The videos follow RFC 9110:** `http_response_handle_video ()` answers a request without a Range (or with an
  invalid one) with 200 and the whole video, the last byte of `bytes=N-M` is included and a range never goes after
  the end of the video, and a range that starts after its end gets 416 with the size of the video
- **A stream of WebSocket belongs to the thread that began it:** `http_web_socket_send_write ()` and
  `http_web_socket_send_end ()` from another thread return 1 and the stream goes on (the end unlocked the mutex of
  the owner)
- **The core of the 1.9b-2:** `Cerver` has `stop_pipe[2]` instead of `stop_mutex` / `stop_cond` and no `auth_packet`;
  `CerverStats` has `threshold_start`; `JobQueue` has `requests`; the events and the errors have `shared_args`;
  **the admin limits are enforced and `ADMIN_CERVER_DEFAULT_MAX_ADMINS` is 1**; replacing a handler, a received data
  or a custom data of an endpoint or a group deletes the old one when it is another pointer; a files cerver without
  an uploads path rejects an upload and ends its connection; `str_set ()` grows, `str_split ()` without the delimiter
  gives 1 token; `config.h` needs `-D _GNU_SOURCE` (an `#error` without it); `"Timeout"` in `RECEIVE_ERROR_MAP`;
  what fails without memory returns NULL or keeps what it had (the list is in the `incompatibilities.md` of `core`,
  «1.9b-2»)
- **The HTTP of the 2.0b-75:** `http_response_get ()` is NULL without an HTTP cerver, `http_response_return ()` and
  `http_cerver_auth_jwt_delete ()` release what the pool does not take, `http_request_set_dirname ()` keeps its last
  character, the timeouts do not warn when they are not a power of 2, and `thirdparty.md` has multipart-parser-c
- **New:** `c_string_copy_bounded ()`, `dlist_get_apply ()`, `htab_get_apply ()`, `avl_get_node_data_apply ()`,
  `lobby_get_reference ()`, `lobby_search_with_id_reference ()`, `timer_get_gmt_time_r ()` and
  `timer_get_local_time_r ()`; the static analyzers (`test/analyze.sh`)

## 3.0b-3 (from 3.0b-2)

The documentation of the headers: the symbols of `libcerver.so` and the wire are the ones of the 3.0b-2, only the
comments of the headers change, with the fixes below.

- `cerver_start (NULL)` returns 1, it dereferenced the NULL cerver; `cerver_set_admin_enable ()` called again keeps
  the admin cerver that the cerver already has (and returns 0), it created another one and lost the first
- **The fixes that the documentation found** (each one with its test), that change what a call returns:
  - with a NULL argument they fail or keep the current value instead of crashing: `connection_set_name ()`,
    `connection_set_values ()`, `client_set_name ()`, `client_get_with_session_id ()`, `packet_send ()`,
    `packet_send_unsafe ()`, `packet_send_split ()`, `packet_send_pieces ()`, `str_contains ()` (-1),
    `c_string_concat ()`, `bool_value_from_string ()`, `xtoi ()`, `cerver_log_with_date ()`, `job_reset ()`,
    `lobby_summary_packet_create ()`, `admin_get_with_session_id ()`, `admin_cerver_get_n_handlers_alive ()` (before
    the admin cerver starts), `balancer_get_type ()` (`BALANCER_TYPE_NONE`), `balancer_service_get_status ()`
    (`SERVICE_STATUS_NONE`), `avl_is_not_empty ()` (false), the HTTP custom data and receive getters,
    `http_content_type_*` and the CORS, Content-Range and send methods of the responses (1);
    `packet_send_to_socket ()`, `packet_generate ()` and `game_type_add_lobby_config ()` return 1 with a NULL argument
    (they returned 0)
  - `sock_set_timeout ()` returns 1 on error (it returned -1); `random_int_in_range ()` includes both limits (also
    when they are equal or reversed); `c_string_remove_sub_after_token_with_idx ()` returns NULL without the token
  - `str_set ()` and `str_set_with_args ()` do not change a String without `max_len` (they overflowed it);
    `str_n_copy ()` and `str_n_replace_with ()` keep the real length of a shorter source; `str_split ()` counts its
    tokens and returns NULL for a String of only delimiters
  - `arena_alloc ()` fails with the sizes that wrap around; `packet_append_data ()` fails when the size wraps;
    `packet_set_packet ()` releases the copy of a packet that was a reference; `c_string_create_with_ptrs ()` and
    `c_string_n_copy ()` (with 0) do not write out of their buffers; `receive_handle_new ()` starts without received
    bytes
  - the lengths of `http_cerver_generate_uploads_path ()`, `http_header_set ()` and
    `http_multi_part_set_generated_filename ()` are the ones of the truncated value (they were the ones that the format
    needed); `http_origin_init ()` ends a truncated origin; `http_response_set_data ()` does not free the data of a
    reference; `http_cerver_register_admin_file_system ()` fails without a path; the pairs without a key or a value
    are skipped
- The headers are documented with Doxygen: `make docs` writes the reference in `reference/` (HTML and XML), with
  `Doxyfile`, `Dockerfile.docs` (Doxygen 1.9.8) and the `docs` job of `build.yml`, that fails with any warning
- Every clang build adds `-Wdocumentation -Wdocumentation-unknown-command -fcomment-block-commands=threadsafety`
  (`-Wno-documentation-deprecated-sync`): with `WERROR=1`, a comment of a header that does not match its declaration
  fails the build; `cerver/http/json/hashtable.h` and `cerver/http/jwt/jwt.h` turn them off for their upstream
  comments with `#pragma clang diagnostic`
- The parts of `src/cerver/core/` that did not use HTTP do not include its headers

## 3.0b-2 (from 3.0b-1)

The structure of the tree: every header changes its path and the functions with `_by_` are named with `_with_`;
the rest of the symbols of `libcerver.so` are the same. The table with every old and new path is in `roadmap.md`
§11.

- **Every include changes:** the headers are in folders by domain (`core/`, `admin/`, `auth/`, `client/`,
  `connection/`, `files/`, `handler/`, `load/`, `network/`, `packets/`, `system/`; `http/core/`, `http/headers/`,
  `http/requests/`, `http/responses/`, `http/routes/`, `http/security/`), e.g. `cerver/client.h` is
  `cerver/client/client.h`, `cerver/auth.h` is `cerver/auth/auth.h`, `cerver/http/request.h` is
  `cerver/http/requests/request.h`, `cerver/http/headers.h` is `cerver/http/headers/fields.h` and
  `cerver/game/gametype.h` is `cerver/game/types.h`; `cerver/config.h` and `cerver/version.h` stay on top. There are
  no headers with the old paths
- **The big headers are split in parts,** and the main header of a module does not include its parts: a program
  that used `cerver_start ()` with `cerver/cerver.h` now includes `cerver/core/start.h` (or the umbrella). The parts
  are `cerver/core/{types,info,data,handler,start,update,end,report,serialization}.h`,
  `cerver/admin/{cerver,stats,lifecycle,handler,poll}.h`, `cerver/auth/hold.h`,
  `cerver/client/{events,connect,requests,handler}.h`,
  `cerver/connection/{stats,data,lifecycle,end,registry,update,send}.h`,
  `cerver/files/{cerver,images,send,receive}.h`, `cerver/load/{stats,service,start,route,end}.h`,
  `cerver/packets/header.h`, `cerver/http/core/{pairs,public,routes,uploads,limits,settings,stats,admin,handler}.h`
  and `cerver/http/headers/{types,header,buffer}.h`
- **`<cerver/cerver.h>` is now the umbrella of the core** and **`<cerver/http/http.h>` the one of HTTP**: each one
  includes every public header of its part. The `Cerver` is declared in `cerver/core/cerver.h` and the
  `HttpCerver` in `cerver/http/core/http.h`; a program that included `cerver/cerver.h` or `cerver/http/http.h`
  still compiles, with more headers
- **The functions with `_by_` are named with `_with_`:** `admin_comparator_with_id ()`,
  `admin_get_with_session_id ()`, `admin_get_with_sock_fd ()`, `admin_remove_connection_with_sock_fd ()`,
  `cerver_poll_get_idx_with_sock_fd ()`, `client_get_with_session_id ()`, `client_get_with_sock_fd ()`,
  `client_remove_connection_with_sock_fd ()`, `connection_get_with_sock_fd_from_admin ()`,
  `connection_get_with_sock_fd_from_client ()`, `connection_get_with_sock_fd_from_on_hold ()`,
  `dlist_merge_two_with_condition ()`, `dlist_remove_with_condition ()`, `dlist_split_with_condition ()`,
  `file_send_with_fd ()`, `files_image_get_type_with_extension ()`, `game_type_get_with_name ()`,
  `http_cerver_add_responses_header_with_name ()`, `http_content_type_with_extension ()`,
  `http_content_type_with_mime ()`, `http_content_type_mime_with_extension ()`, `http_header_type_with_string ()`,
  `http_headers_{add,count,find,remove,set}_with_name ()`, `http_response_header_{add,count,get,remove,set}_with_name ()`,
  `lobby_search_with_id ()`, `player_comparator_with_id ()` and `player_get_with_sock_fd_list ()`
- **Headers that are not installed anymore:** `cerver/http/access.h`, `cerver/http/admin.h`,
  `cerver/http/compatibility.h` and `cerver/http/recycle.h` (their functions are `CERVER_PRIVATE`, still exported);
  the `CERVER_PRIVATE` declarations of `cerver/http/custom.h` (`http_custom_header_create ()`,
  `http_custom_header_set_value ()`), the `CERVER_HIDDEN` ones of `cerver/http/websockets/settings.h` and
  `http_response_send_pieces_status ()` of `cerver/http/response.h` moved to the internal headers of `src/`
- `HttpAdminFileSystemStats` and the admin methods of the old `cerver/http/admin.h` are internal
  (`src/cerver/http/core/internal.h`); the public `cerver/http/core/admin.h` has the admin settings of the
  `HttpCerver`
- The header guards follow the paths (`_CERVER_CORE_CERVER_H_`, `_CERVER_CLIENT_CLIENT_H_`,
  `_CERVER_HTTP_HEADERS_FIELDS_H_`, …); `_CERVER_H_` and `_CERVER_HTTP_H_` are the umbrellas
- The tests binaries follow the folders: `test/bin/connection`, `handler`, `load` (balancer and routing) and
  `network` (network, socket and udp) replace `test/bin/{receive,balancer,routing,socket,udp}`; the handler pair is
  `cerver/handler`

## 3.0b-1 (from 2.1b-13)

The first beta of the 3.0 line (`labs`), born from the 2.1b-13 of `nightly`: the line, its license and the base
of the modules of its own.

- **The license is Apache-2.0** (`LICENSE.md`, `NOTICE`): it was a copyright without a license. The code of other
  projects keeps its own license (`thirdparty.md`), that now also lists sha-2 (`utils/sha256.c`) and fastbase64
  (`utils/base64.c`)
- **`cerver/crypto`** is new: `cerver_crypto_random_bytes ()`, `cerver_crypto_sha1 ()` with
  `CERVER_CRYPTO_SHA1_SIZE` and `cerver_crypto_cleanse ()`, in `include/cerver/crypto/{random,hash,memory}.h`
- The request ids, the keys of the handshake of a WebSocket client and the masks of its frames are random bytes
  of `getrandom ()`, like the session ids: they came from `RAND_bytes ()` of OpenSSL. A process whose seccomp
  forbids `getrandom ()` gets no request id (it is empty, as when `RAND_bytes ()` failed) and its WebSocket client
  can not connect
- The accept of the handshake is computed by the provider through `cerver_crypto_sha1 ()`, and the material of a
  JWT key is cleared with `explicit_bzero ()` instead of `OPENSSL_cleanse ()`: the same results
- `CRYPTO=openssl` in the `makefile` defines `CERVER_CRYPTO_OPENSSL`: it is the default and the only provider, a
  build with another value stops. `libcerver.so` still links OpenSSL (`-lssl -lcrypto`), the JWT calls it
  directly until L2
- `.gitattributes` has no `merge=ours`: `labs` receives no merges

## 2.1b-13 (from 2.1b-12)

The rest of the fixes of the review of the 2.1b-10, with the ones of the 2.0b-72 applied by hand, and the changes
of the WebSocket API that the review asked for before the event loop.

**The requests (the 2.0b-72 and the parser):**

- The default request timeout is `HTTP_CERVER_DEFAULT_REQUEST_TIMEOUT` = 300 secs, it was 0 (no timeout): a request
  whose body takes longer is answered with 408. `http_cerver_set_request_timeout (http_cerver, 0)` keeps the
  behavior of before
- A header that is not one of the HTTP headers map (a custom header) fits up to the limit of
  `http_cerver_set_max_custom_header_size ()` (new), by default `HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE`
  (8192 bytes): the limit was 512 bytes without a setting. `HTTP_CUSTOM_HEADER_VALUE_SIZE` was removed
- The trailers of a chunked body and the extensions of its chunks count for `max_header_size`, and each trailer
  for `max_headers`: a request that exceeds them is answered with 431 (they had no limit)
- The spaces and tabs after the value of a header are not part of the value, they were kept
- A target in absolute form (`GET http://host/path?query HTTP/1.1`) is routed by its path, and the fragment of a
  target is not part of its path nor of its query: both went to the catch all handler
- `Range: bytes=-N` is the range of the last N bytes of the file: `http_request_get_bytes_range ()` returns `true`
  with the new `HTTP_RANGE_TYPE_SUFFIX` (4), `start` 0 and the number of bytes in `end`, and
  `http_response_handle_video ()` sends them (the 2.1b-12 ignored the header)
- Only `HTTP/1.0` and `HTTP/1.1` are served. A request line of another protocol that the parser takes (`RTSP/1.0`,
  `ICE/1.0`) is answered with 400, and another version of HTTP (`HTTP/0.9`, `HTTP/2.0`, the preface of HTTP/2
  included, that was a 400) with the new 505: they reached the handlers as if they were HTTP/1.1.
  `HTTP_PARSER_LENIENT_VERSION` still serves any version of HTTP
- A request whose `Transfer-Encoding` does not end with `chunked` is always a 400, also with
  `HTTP_PARSER_LENIENT_TRANSFER_ENCODING` and `HTTP_PARSER_LENIENT_CHUNKED_LENGTH`: with them it was read until its
  client closed and never answered
- A NUL in the value of a header is a 400 also with `HTTP_PARSER_LENIENT_HEADERS`: it was kept, and the value ended
  in it for whoever compared it (the origins whitelist)
- `HttpCerver` (ABI): new `max_custom_header_size` after `max_file_size`. `HttpReceive` (ABI): new
  `protocol_length` and `protocol_other` after `unparsed`

**The WebSocket protocol:**

- A frame whose length is not the shortest encoding of its value (5 bytes in the 16 bits form) fails its connection
  with 1002 (RFC 6455 section 5.2), it was accepted
- A `Sec-WebSocket-Key` that is not the only base64 form of its 16 bytes is a 400
- A compressed message that ends inside a deflate block fails with 1007: it was delivered as it was and the next
  message failed. A block with BFINAL does not end a message, other blocks can follow it and the context goes on
  after it (the example of RFC 7692 section 7.2.3.4 was a 1007)
- An empty compressed message after another message is the `0x00` of RFC 7692 section 7.2.3.6, it was a frame
  without payload that the peer could not inflate. A message of more than `HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX` bytes
  is sent without compression (it was cut to its 32 bits)
- `http_web_socket_deflate_decompress ()` returns `HTTP_WEB_SOCKET_INFLATE_INVALID` (1), `_STOPPED` (2) and the
  new `_FAILED` (3) when the decompressor failed: its connection ends with 1011, it ended with 1007
- `http_web_socket_parser_execute ()` ends a frame whose last bytes stopped the parser in its next call, also
  without bytes: the end waited for the bytes of the next frame
- An upgrade whose accept can not be computed is a 500, it was a 101 with an empty accept

**The WebSocket connections and the client:**

- A message that the connection does not take because it already sent its close returns 1 without `on_error` and
  without aborting the connection (the 2.1b-12 did it for the pieces of a stream)
- A send of a connection that was kept after its cerver ended returns 1 (it read the timeout of the cerver)
- After its close frame, a connection that did not get the close of its peer ends its writes and reads what the peer
  still sends for up to 256 ms and 64 KiB before it closes its socket, so the peer gets the close frame and not a reset
- The bytes that a connection counts are the ones of its messages, without compression and without the headers of
  their frames, like the ones of its cerver (they were the bytes of its socket)
- `http_web_socket_client_delete ()` called by a method of its client only closes it, and
  `http_web_socket_client_wait ()` returns at once there: they joined their own thread and released the client
  that it was using. A client is deleted from another thread
- A client that is deleted or closed while it connects or waits for its handshake ends at once, it waited for their
  timeouts. A `connect ()` or a `recv ()` that a signal interrupts goes on
- The wait before a reconnection never passes its maximum (its jitter was added above it) nor wraps after many
  failures, and a connection that ends before it lasted `reconnect_max` milliseconds counts as a failure: a server
  that accepts and closes was reconnected without a wait
- `http_web_socket_client_set_url ()` that returns 1 leaves the url that the client had (it kept a part of the new
  one). `http_web_socket_client_close ()` with a code or a reason that can not be sent returns 1 and does not stop
  the reconnections. `http_web_socket_client_add_header ()` rejects a name that is not a token, a value with a line
  end and the headers of the handshake
- `http_web_socket_client_connect ()` whose connection opened and could not get its thread reports it with
  `on_error` (`HTTP_WEB_SOCKET_ERROR_MEMORY`) and `on_close`, and it is not one of the connections of the client.
  The first frames of the server that do not fit in memory fail the attempt, they were lost

**The WebSocket API:**

- The timeouts in milliseconds say it in their names:
  `http_endpoint_set_web_socket_ping_milliseconds ()`, `_close_timeout_milliseconds ()` and
  `_send_timeout_milliseconds ()`, the same three of `http_group_set_web_socket_*`,
  `http_cerver_set_web_socket_broadcast_timeout_milliseconds ()`,
  `http_web_socket_client_set_ping_milliseconds ()`, `_close_timeout_milliseconds ()`,
  `_send_timeout_milliseconds ()`, `_timeouts_milliseconds ()` and `_reconnect_milliseconds ()`. The names without
  the suffix were removed
- `HttpWebSocket`, `HttpWebSocketClient`, the registry of an HTTP cerver (`struct _HttpWebSocketRegistry`), the
  handshake of an upgrade (`struct HttpWebSocketHandshake`) and `HttpWebSocketClientResponse` are opaque: their
  definitions and the methods that only cerver calls (also `http_web_socket_client_response_parse ()`, `_check ()`
  and `_backoff_delay ()`) are in `src/cerver/http/websockets/internal.h`, that is not installed. Code that read
  their fields uses the getters; the counters of the registry are read with the new
  `http_cerver_web_socket_get_stats ()` and `http_web_socket_get_stats ()` (`HttpWebSocketStats`)
- `HttpWebSocketUpgrade` (ABI): new `headers` at its end, for the new `http_web_socket_upgrade_add_header ()`, that
  adds a header to the 101 (a name can be repeated; the headers of the handshake are of cerver). An upgrade that is
  initialized by position needs its new field
- New `http_web_socket_get_query ()`: the query of the request of the upgrade
- The methods of a connection are serialized by connection, the thread that runs them is not part of the API
  (`websockets/settings.h`): code that keeps something of a connection in the variables of a thread breaks with the
  event loop

**Building and testing:**

- The library and its tests are compiled with `-I src` for the internal header
- `NATIVE=1` builds the benchmarks with `-march=native` only (`-mavx2` did not compile in aarch64);
  `benchmarks/bin/http-parser` and `benchmarks/bin/frames` exit with 1 when what they measure failed
- `build.yml` builds g++, clang, valgrind and the sanitizers with `ZLIB=1` (gcc without it), and the benchmarks
  with the three compilers. The tests multiply their short timeouts by `TEST_TIME_SCALE` (4 with a sanitizer and
  under the `RUNNER` of `test/run.sh`)
- The input of the `frame` fuzzer has a second byte (the compression that was negotiated), a corpus of the versions
  before is read with other settings. `test/autobahn/check.py` fails a report that does not have its 517 cases
- `test/performance.sh` counts the allocations of 1024 requests and of the WebSocket messages without rounding them,
  and fails when its server or its load fail; the long fuzzing of `scheduled.yml` is a job for each target

## 2.1b-12 (from 2.1b-11)

The first fixes of the review of the 2.1b-10, with the ones of the 2.0b-71 applied by hand.

- The query and the values of a `application/x-www-form-urlencoded` body are split by `&` and `=` before each key and
  each value is decoded: `?key=a%26other%3D1` is one value, `a&other=1`, it was `key=a` and `other=1`; an escaped NUL
  ends its own value and not the rest of the query. A client that escapes the whole body of a form, with its `=` and
  its `&` (`name%3Dvalue%26other%3D1`), is not understood anymore: only the keys and the values are escaped
- `http_request_get_bytes_range ()` returns `false` and does not change the bytes range for a `Range` that does not
  start at a position (`bytes=-500`, `bytes=-`, another unit, a value without numbers): they crashed or were read as a
  range. A range needs its `-`: `bytes=5` is ignored, it was read as `bytes=5-`
- `http_web_socket_send_begin ()` that returns 1 holds nothing: the stream must not be ended, and its
  `http_web_socket_send_write ()` and `http_web_socket_send_end ()` return 1 without a change. It returned 1 with the
  messages of the connection locked until `http_web_socket_send_end ()`, that aborted the connection
- A piece or the end of a stream that the connection does not take because it already sent its close returns 1
  without `on_error` and without aborting the connection, that ends with its closing handshake (it ended with
  `HTTP_WEB_SOCKET_ERROR_SEND` and the code 1006)
- The send timeout of a message starts when the message can be written, it started before the wait for the other
  messages of the connection
- `cerver_websocket_sent_bytes_total` counts the bytes of the messages that are sent in pieces, and
  `cerver_websocket_received_bytes_total` the bytes of every fragment of a message that is handled with
  `on_fragment` (only the bytes of its last fragment were counted)
- `http_web_socket_client_set_url ()` rejects a url with a space, a control character or a delete (0x7F)
- The subprotocols of `http_web_socket_client_set_protocols ()`, `http_endpoint_set_web_socket_protocols ()` and
  `http_group_set_web_socket_protocols ()` must be tokens (RFC 9110): a list with a `NULL`, an empty name, a
  separator or a line end is rejected, and a rejected list does not change the settings (it removed the list that
  was set and left a part of the new one)
- Not exported anymore (`CERVER_HIDDEN`, they were `CERVER_PUBLIC` or `CERVER_PRIVATE`): the API of the parser in
  `http/parser/api.h` (`llhttp_init ()`, `llhttp_execute ()`, the getters, `llhttp_set_lenient_*` …) with every
  symbol of `http/parser/`, the methods of `websockets/websocket.h` and `websockets/registry.h` that only cerver
  calls (`http_web_socket_create ()`, `_start ()`, `_run ()`, `_abort ()`, `_send_timeout ()`,
  `http_web_socket_registry_*` …), `http_web_socket_settings_*` and `http_response_send_pieces_status ()`. The fields
  of the parser are read from `HttpReceive.parser` (`parser.type`, `parser.error`)
- `HttpWebSocket` (ABI): new `stream_size`
- `benchmarks/bin/messages` measures from the first message to the last echo, its messages per second are not the
  ones of the versions before; `test/performance.sh` sends 1048576 messages in each WebSocket load

## 2.1b-11 (from 2.1b-10)

A response is its status and a list of headers that is written for its protocol when it is sent, and what belongs
to a request is separated from what belongs to its connection. A cerver still handles one request in each
connection and closes it after its response.

- The headers of a response arrive in the order they were added to it (they arrived in the order of `http_header`),
  after `Server`, and the headers that cerver adds for the request go after them: `Connection: close` first (it was
  the third line of every response), then `Date`, `X-Request-Id`, the CORS ones, `Vary` and `ETag`. The responses
  of `http_response_json_*` and `http_response_render_*` keep `Content-Type` before `Content-Length`
- `Connection: close` is not part of a compiled header (`HttpResponse.header`, `HttpResponse.res`), it is added when
  the response is sent, and a response with its own `Connection` header is not given another (it was sent twice).
  The response of `HTTP_RESPONSE_SERVICE_UNAVAILABLE` keeps it
- The headers of the cerver (`http_cerver_add_responses_header ()`) are also added to the responses of
  `http_response_json_*` and `http_response_render_*`, they only reached the responses with their own headers
- A header whose value has a CR, a LF or a NUL is rejected (`http_response_add_header ()` and the other methods
  return 1, they wrote it as it was), so a value of a request can not add headers to a response; the header
  `HTTP_HEADER_UNDEFINED` is rejected too (it was sent as `Undefined: value`)
- The value of a header is not cut: it was cut at 256 bytes with its name (127 bytes in
  `http_response_add_custom_header ()`), and a longer one sent the bytes after it to the client. A value written
  with a format can have up to `HTTP_RESPONSE_HEADER_FORMAT_SIZE` (1024) bytes, a longer one is not added
- A header or the status that changes after the response was compiled discards its `header` and its `res`, they
  are compiled again when it is sent (the compiled ones were sent without the change)
- `HttpResponse` (ABI): `HttpHeaders headers` and `header_is_raw` replace `n_headers` and
  `HttpHeader headers[HTTP_HEADERS_SIZE]` (a response is 16 KiB smaller); `HttpCerver.response_headers` is a
  `HttpHeaders` and `n_response_headers` is removed. `HttpHeader` is only used by the parts of a multi-part body
- New in `headers.h`: `HttpHeaderField`, `HttpHeaders` and `http_headers_*`. New in `response.h`:
  `http_response_header_set ()`, `_add ()`, `_remove ()`, `_count ()`, `_get ()` and the same with `_by_name`
  (any name that is a token, a header can be repeated), `HTTP_RESPONSE_CONNECTION_CLOSE` and
  `HTTP_RESPONSE_HEADER_FORMAT_SIZE`. New in `http.h`: `http_cerver_add_responses_header_by_name ()`
- Removed: `http_response_header_set_with_type ()` and `http_response_header_set_with_type_and_args ()`
  (`headers.h`), `HTTP_RESPONSE_SEND_FILE_HEADER_SIZE`, `HTTP_RESPONSE_RENDER_TEXT_HEADER_SIZE`,
  `HTTP_RESPONSE_RENDER_JSON_HEADER_SIZE` and `HTTP_RESPONSE_EXTRA_HEADERS_SIZE`;
  `HTTP_RESPONSE_CONTENT_LENGTH_SIZE` is 32 (it was 16)
- `http_response_send_message ()` takes the headers of the response before its compiled header (private)
- `HttpReceive` (ABI): new fields `framed`, `sock_fd`, `start_time`, `received`, `diagnostics`, `headers_deadline`
  and `request_deadline`; `HandlerThreadContext.http_receive`. `http_receive_prepare ()` replaces
  `http_receive_create_arena ()`: the receive lives in the memory of its owner, not in the arena of its request.
  New: `HttpReceiveResources`, `HttpReceiveDiagnostics`, `http_receive_reset ()` and `http_access_request ()`
  (`http/access.h`)
- The fuzz target `pipeline` and its corpus

## 2.1b-10 (from 2.1b-9)

The merge of the 2.0b-66 to the 2.0b-70 of `http`: their entries below apply to code built with a 2.1b-9, except
the sends with a deadline of the 2.0b-66, that the 2.1b-9 already had. HTTP and WebSocket do not change in the wire.

- The wire of the protocol of cerver changes with the portable header of the 2.0b-66: a 2.1b-10 does not talk with a
  2.1b-9 through TCP or UDP packets, its clients, services and balancers are updated together
- The internal methods of the JSON (`utf8_*`, `hashtable_*`, `jsonp_*`) are not exported since the 2.0b-67: a text
  of a WebSocket message is validated with `http_web_socket_text_check ()`, not with `utf8_check_string ()`
- The JWT keys are loaded when the cerver starts (2.0b-67): a WebSocket endpoint with bearer authentication stops the
  cerver when its key does not match the algorithm, like any other endpoint

## 2.1b-9 (from 2.1b-8)

WebSocket (RFC 6455 and permessage-deflate, RFC 7692) on the threads model: each connection runs in its own thread
after its upgrade, and a client connects to a server. The send deadlines of the 2.0b-66 arrived before its merge.

- An endpoint with `HTTP_ROUTE_MODIFIER_WEB_SOCKET` needs its handlers (`http_endpoint_set_web_socket ()`, in it or in
  one of its groups) and the GET method, without them the routes tree does not compile (it answered 501); a request
  to it with an upgrade is answered with 101, one without an upgrade goes to its `HttpHandler` or it is answered with
  426 (it was 501). A route of the first API (`HttpRoute`) with the modifier is still answered with 501, with a
  warning when the tree compiles
- An upgrade that is not valid is answered before its body: 400 (a key that is not 16 bytes, HTTP/1.0, a body),
  426 with `Sec-WebSocket-Version: 13` (another version), 403 (an Origin out of the whitelist with
  `http_endpoint_set_web_socket_origin_check ()`), 503 (the most connections of the cerver)
- `Sec-WebSocket-Key` and `Sec-WebSocket-Version` must appear once in every request, a repeated one is answered with 400
- New fields (ABI): `HttpRouteSettings.web_socket` (`HttpWebSocketSettings`), `HttpCerver.send_timeout` and
  `HttpCerver.web_sockets`, `HttpReceive.send_deadline`, `send_deadline_set`, `web_socket` and `upgraded`
- New headers in `include/cerver/http/websockets/`: `websocket.h` (`HttpWebSocket`), `client.h`
  (`HttpWebSocketClient`), `settings.h`, `registry.h`, `frame.h`, `message.h`, `deflate.h`, `handshake.h`, `text.h`
- New in `socket.h` (from the 2.0b-66): `socket_deadline_create_milliseconds ()`, `socket_send_vector_until ()`,
  `socket_send_buffer_until ()`, `socket_send_file_until ()` (with the offset of the file); every send of a socket uses
  `MSG_DONTWAIT` and polls until its deadline, also in a blocking socket. New in `http.h`:
  `http_cerver_set_send_timeout_milliseconds ()`, all the sends of a response share one deadline. New in `config.h`:
  `CERVER_ZERO_INITIALIZER` and `CERVER_PRINTF_FORMAT`
- The drain of a web cerver closes its WebSocket connections with 1001, and cuts the ones that did not answer before
  its grace; a WebSocket connection is a thread of `connection_threads` until it ends
- `/cerver/metrics` has the `cerver_websocket_*` metrics, and the admin stats have a `websockets` section; the routes
  json has a `websocket` object in the WebSocket endpoints

## 2.1b-8 (from 2.1b-7)

The parser is llhttp 9.4.3 instead of http_parser 2.x, in strict mode. The entries of the 2.0b-62 to 2.0b-65 below
arrived with the merges of `http`.

- Without `include/cerver/http/http_parser.h` and its symbols (`http_parser_*`, `http_errno_name ()`,
  `http_errno_description ()`, `http_should_keep_alive ()`, `enum http_errno`, `HTTP_PARSER_ERRNO`): the parser is in
  `include/cerver/http/parser/` (`api.h`, `helpers.h`, `llhttp.h`) and its symbols are `llhttp_*`
- `HttpReceive.parser` is an embedded `llhttp_t` (it was an `http_parser *`) and `HttpReceive.settings` an
  `llhttp_settings_t`; without `HttpReceiveToken` and `HttpReceive.token`; new fields `keep_alive_requested` and
  `unparsed` (ABI)
- One table of methods, `REQUEST_METHOD_MAP` in `cerver/http/method.h` (included by `request.h`), with the values of
  llhttp: the 34 HTTP methods (0 to 33) and `QUERY` (46), all of them can be registered. `REQUEST_METHOD_SIZE` is 47
  (it was 29), so `HttpRouteNode.endpoints` and `HTTP_HANDLERS_COUNT` (`HttpRoute.handlers`) have 47 entries;
  `REQUEST_METHOD_UNDEFINED` is 255 (it was 34, the value of `PRI` in llhttp) and it is a value of `RequestMethod`.
  Without `enum http_method`, `http_method`, `HTTP_METHOD_*`, `HTTP_METHOD_NONE`, `method_strings` and
  `http_method_str ()`: `http_request_method_str ()` names every method
- `HTTP_ROUTE_METHODS_STRING_SIZE` (and `HTTP_TREE_ALLOW_SIZE`) is 512 (it was 128), so `HttpRouteNode.allow` too
- Strict mode: a request line or a header that ends with LF without CR, an obsolete line folding, a version that is
  not 0.9, 1.0, 1.1 or 2.0, spaces after a chunk size and an invalid quoted chunk extension are answered with 400; a
  `QUERY` request is accepted (it was 400); headers of more than 80 KiB are not rejected by the parser (the limit of
  the cerver answers 431). The cases are in `roadmap.md` §4.2
- `http_cerver_set_max_url_size ()` and `http_cerver_set_max_header_size ()` with 0 set the default value, the url and
  the headers limits are always active (0 disabled them)
- New: `HttpParserLenient`, `HTTP_PARSER_LENIENT_ALL`, `http_parser_lenient_string ()`,
  `http_parser_lenient_description ()`, `HttpCerver.parser_lenient` (ABI) and `http_cerver_set_parser_lenient ()`;
  the header value relaxed flag of llhttp (0x400) is not available, it loops forever with a NUL in a header value
- A method that the parser accepts and cerver does not know is answered with 501
- `cerver_http_requests_incompleted_total` counts the requests that llhttp could not parse

## 2.0b-70 (from 2.0b-69)

The port of the core of the 1.8.1. The wire does not change: a 2.0b-70 talks with a 2.0b-69.

- The default session ids of `cerver_set_sessions ()` are `SESSION_ID_LENGTH` (64) hex characters of
  `SESSION_ID_RANDOM_BYTES` random bytes of the kernel (`getrandom ()`); they were the SHA-256 of the time and a
  random number, that could be guessed
- `cerver_set_sessions (cerver, NULL)` uses the default session id generator, it returned an error
- The data that an authenticate method sets in `AuthData.data` becomes the data of the new client
  (`client_set_data ()`), and without a new client it is released with its `delete_data`: it was never released, a
  method that released it by itself must stop doing it
- The data of a handler is released with its `data_delete` also when the handler never had a thread, like a direct
  handler or a handler of a cerver that never started; the handler releases it once
- With `cerver_set_multiple_handlers ()`, a direct handler (`handler_set_direct_handle ()`) runs in the thread that
  received the packet, its packets went to a queue that no thread took; the packets follow
  `cerver_set_app_handler_delete ()`
- `cerver_set_multiple_handlers ()` with 0 handlers or a second time is an error; `cerver_handlers_add ()` with an id
  that is not below the number of handlers or that already has a handler is an error, and the handler still belongs
  to the caller
- `cerver_get_n_handlers ()` can be called before the cerver starts (it crashed)
- `cerver_set_welcome_msg ()` with a `NULL` message is an error (it crashed); `cerver_set_receive_buffer_size ()`,
  `cerver_set_on_hold_receive_buffer_size ()`, `cerver_set_max_received_packet_size ()`,
  `connection_set_receive_buffer_size ()` and `admin_cerver_set_max_fds ()` ignore 0, and
  `admin_cerver_set_max_fds ()` ignores a call after the cerver started
- The registers, unregisters and triggers of the events and errors of a cerver and of a client fail with a type that
  is not below `CERVER_MAX_EVENTS`, `CERVER_MAX_ERRORS`, `CLIENT_MAX_EVENTS` or `CLIENT_MAX_ERRORS`: they wrote and
  read outside of their arrays
- An event or an error with `drop_after_trigger` gives its arguments to the data of its only trigger, that releases
  them with its `*_data_delete ()`; they were released when the event was dropped, while an action in its own thread
  still used them
- Changed fields (ABI): `CerverEventData` and `ClientEventData` (new `owns_action_args`), `CerverErrorEventData` and
  `ClientErrorData` (new `delete_action_args` and `owns_action_args`)
- A cerver that tears down sends `CERVER_PACKET_TYPE_TEARDOWN` to its clients before it shuts their connections down
  (it was sent after, so it never arrived), and a client that gets it triggers `CLIENT_EVENT_CERVER_TEARDOWN` and
  closes or reconnects only that connection, it used to stop the whole client; a web cerver never sends it into its
  HTTP connections
- A client triggers `CLIENT_EVENT_CERVER_INFO` when it gets the info of its cerver; an on hold connection that its
  client closes triggers `CERVER_EVENT_ON_HOLD_DISCONNECTED`, it triggered `CERVER_EVENT_ON_HOLD_DROPPED`
- A cerver that fails to bind, to listen or to set its socket options closes its socket once: the teardown closed the
  same fd number again, that could belong to another connection by then
- `connection_send_packet ()` deletes a packet that it can not queue, like with a connection without a send queue
- `file_read ()` sets the size to the bytes that it read, it set the size of the file, and it takes a `NULL` size
- `c_string_concat_safe ()` takes a `char *` destination, it was `const char *`
- A cerver that failed to start is released with `cerver_teardown ()`: the examples, the web examples and the web
  integration servers called the private `cerver_delete ()`
- A removed UDP peer is out of the stats of the cerver before `cerver_udp_peers_count ()` stops counting it (the count
  is released and acquired): the count dropped first, and a thread that waited for it could read the old stats
- New: `examples/start.c`, the echo cerver and client of the README, `CLIENT_ARGUMENTS` in `test/pair.sh` and
  `uninstall.sh`; removed `.github/workflows/docs.yml`, `start.md` and `build.md`, the documentation is the wiki

## 2.0b-69 (from 2.0b-68)

The style of cerver in the vendored JWT and JSON. The exported symbols of `libcerver.so` do not change.

- Renamed fields (API and ABI): `jwt_t.key_len` is `key_length`; `jwt_valid_t.hdr` is `headers` and
  `jwt_valid_t.req_grants` is `required_grants`
- Removed: the `jwt_malloc_t`, `jwt_realloc_t` and `jwt_free_t` types (nothing could set them, there was no
  `jwt_set_alloc ()`), `jwt/config.h`, and the configuration macros of Jansson `JSON_HAVE_LOCALECONV`,
  `JSON_HAVE_ATOMIC_BUILTINS`, `JSON_HAVE_SYNC_BUILTINS` and `JANSSON_THREAD_SAFE_REFCOUNT` (the reference counts are
  always atomic); `LOOP_KEY_LEN` is `JSON_LOOP_KEY_LENGTH` (private)
- The strings of `jwt_dump_str ()`, `jwt_encode_str ()` and the other ones of the JWT are allocated with `malloc ()`:
  `free ()` or `jwt_free_str ()` releases them

## 2.0b-68 (from 2.0b-67)

The hot objects of HTTP are reused between requests. The API and the wire do not change.

- Changed fields (ABI): `HttpResponse` has `header_buffer` (2^8 bytes, where its header is written when it fits) and
  `recycle_next`; `response->header` can point to `header_buffer`, so it is never released with `free ()` by the
  caller: `http_response_set_header ()` and `http_response_delete ()` do it
- `http_response_delete ()` keeps the response in a cache of its thread (and a shared list) to be reused,
  `http_response_new ()` takes it from there: a response is never used after it was deleted
- The body of a request (`http_request_get_body ()`) is reserved in a buffer of a power of 2 of at least 2^8 bytes
  (`max_len` is that size), and its `String` lives in the arena of the request: it is never released by the handler
- The stats of the uploads of a request live in the arena of its thread
- A request without uploads or a body does not allocate (GET 1 → 0); a POST with a JSON body only allocates what its
  handler parses (19 → 14 in `benchmarks/server.c`)
- New: `http/recycle.h` (private)

## 2.0b-67 (from 2.0b-66)

The security of JWT and JSON. The wire of HTTP does not change, but tokens that a 2.0b-66 accepted can be rejected.

**JWT:**

- The keys are loaded when the cerver starts as a `JwtKey` (`jwt/key.h`, new): a key that does not match the
  algorithm stops the cerver: an HS secret shorter than its hash or that is a PEM, an RSA key of less than 2048 bits,
  an ES key of another curve (ES256 is P-256, ES384 P-384, ES512 P-521), an empty key or an encrypted PEM
- `http_cerver_auth_set_jwt_algorithm ()` returns `u8` and does not accept `JWT_ALG_NONE`
- Changed fields (ABI): `HttpCerver` (`jwt_private_key` and `jwt_public_key` are `JwtKey *`; new `jwt_max_size`,
  `jwt_require_expiration`, `jwt_leeway_seconds`, `jwt_issuer`, `jwt_audience`), `HttpJwtValue` (`value_int` is
  `int64_t`, its type `CERVER_TYPE_INT64`), `HttpJwt` (`HTTP_JWT_BEARER_SIZE` is 2^13 and `HTTP_JWT_TOKEN_SIZE` 2^14),
  `jwt_t` (`key_len` is `size_t`); `http_cerver_auth_jwt_add_value_int ()` takes an `int64_t`; `jwt_decode ()` and
  `jwt_set_alg ()` take a `size_t` length; `http_cerver_auth_generate_jwt_actual ()` and
  `http_cerver_auth_generate_bearer_jwt_actual ()` take a `JwtKey`
- A bearer token is verified with the algorithm of the cerver (`jwt_decode_with_key ()`, new): the header must name
  it exactly, as RFC 7518 writes it; tokens longer than `jwt_max_size` (2^13 by default) are rejected; an `exp` or a
  `nbf` that is not an integer is rejected
- Every token is parsed strictly: its three parts in canonical base64url (without `=`, `+` or `/`), the header and
  the payload json objects without repeated keys; `jwt_str_alg ()` compares as it is (`"hs256"` and `"None"` are
  invalid) and an unsigned token is written with `"alg":"none"`; a raw HMAC key that is a PEM is not used to verify
- An HMAC signature is compared in constant time; an ES signature is created with a low S
- `jwt_add_grant* ()` and `jwt_add_header* ()` never replace a key of any type; `jwt_del_grant ()` (declared but never
  defined) was removed; `jwt/openssl.h` was removed (replaced by `jwt/key.h`)
- A bearer or a json of `http_cerver_auth_generate_bearer_jwt* ()` that does not fit is an error, it was truncated
- A key or a text value of `http_cerver_auth_jwt_add_value* ()` longer than 127 bytes is cut at a complete UTF-8
  character (with a warning in the log): cut in the middle of one, the token was generated without that value (a long
  username with accents had no `username` claim)
- New: `http_cerver_auth_set_jwt_max_size ()`, `_require_expiration ()`, `_leeway_seconds ()`, `_issuer ()`,
  `_audience ()`; `base64url_encode ()` and `base64url_decode ()` in `utils/base64.h`

**JSON:**

- The seed of the hash of the objects is random (`getentropy ()`), it was the second the first object was created
- `http_response_json_*` escape their keys and values (a message with quotes was able to add keys), write the reals
  with their shortest exact form (`1.5`, before `1.500000`), and a `NaN` or a message that is not UTF-8 gives no
  response; the responses own their body
- A parse can allocate `JSON_PARSER_DEFAULT_MEMORY_FACTOR` (64) bytes of values for each byte it reads, plus
  `JSON_PARSER_MEMORY_MINIMUM`: a document that needs more (`[{}, {}, ...]` takes about 67) fails with
  `json_error_out_of_memory`; `json_set_parser_memory_factor ()` (new) changes it, 0 has no limit
- The numbers are read and written without the locale of the process; an underflow is accepted (`1e-400` is 0); an
  `i` of `json_unpack ()` that does not fit in an `int` is an error; a tree deeper than `JSON_DUMP_MAX_DEPTH` is not
  dumped; `json_dumpfd ()` works (it always failed); an invalid UTF-8 byte is `json_error_invalid_utf8`
- `hashtable_*`, `utf8_*`, `jsonp_*` and the other internal methods of the json are not exported by `libcerver.so`
  (`CERVER_HIDDEN`); the `json_*` methods keep the names of Jansson, so a process can not load cerver and the
  libjansson of the system at the same time

**General:**

- `cerver/config.h` includes `<stdarg.h>` and no longer defines a `va_copy` with `memcpy ()`, which broke every
  `json_pack ()` and `json_unpack ()` of a clang build in x86-64

## 2.0b-66 (from 2.0b-65)

The port of the core of the 1.8 (the 1.8b-7, 1.8b-8 and 1.8b-9 betas and the fixes of the release): the core of
`http` is the one of `core`. The wire of the protocol of cerver changes: a 2.0b-66 does not talk with a 2.0b-65
through TCP or UDP packets, its clients, services and balancers are updated together. HTTP does not change in the
wire.

**The protocol (1.8b-7):**

- The `PacketHeader` travels in `PACKET_HEADER_SIZE` (32) bytes in network byte order (`packet_header_encode ()`,
  `packet_header_decode ()`), it was sent as it is in memory (40 bytes in LP64); a header with another
  `PACKET_HEADER_FORMAT`, unknown flags or reserved bytes that are not zero closes the connection (a datagram is
  dropped)
- Changed fields (ABI): `PacketHeader` (`packet_size` is `u64`, `sock_fd` is the `u32` `route_id`, new `flags`),
  `Packet` (new `encoded_header`, `data_class` and `recycle_next`), `ReceiveHandle` (`header` is the bytes of a split
  header); `sizeof (PacketHeader)` is not the size of the header in the wire
- The balancer routes with a `route_id` of a slot and a generation (`packet_set_route_id ()`,
  `balancer_connection_start ()` returns it, `balancer_connection_end ()` takes it), the response for a connection
  that ended is discarded; `packet_set_header_values ()` takes a `u32 route_id`
- `serializer.h` replaces `SRelativePtr`, `SArray` and the `s_*` functions: `CerverSummary` replaces `SCerver`,
  `SessionToken` replaces `SToken` (sent with `AUTH_PACKET_TYPE_CLIENT_TOKEN` and `AUTH_PACKET_TYPE_ADMIN_TOKEN`),
  `ErrorMessage` replaces `SError`, `FileHeader` is an object (`len` is `u64`), `SStringSize`, `SStringS/M/L/XL` and
  `str_selialize ()` were removed; new `cerver_set_auth_schema ()`, `connection_set_auth_object ()`,
  `connection_set_auth_token ()`
- `Cerver.isRunning` is `running`; an auth packet in an authenticated connection is answered with an error; a
  connection that no handler could take is dropped with its client

**The issues of the 1.x (1.8b-8):**

- Changed fields (ABI): `Cerver` (`current_n_fds` is `u32`; new `poll_max_connections`, `request_stats`,
  `request_handlers`, `request_handlers_size`), `Handler` (new `stats`), `Balancer` (new `select_service`,
  `select_service_args`)
- The packets and their buffers of up to 4096 bytes are recycled: a `Packet` and its `data` are released only with
  `packet_delete ()`; `packet_set_data ()` makes the packet the owner of its new data
- `file_move_to ()` uses `rename ()` (or copies and removes between file systems) and returns 0 or 1; a client that
  the main poll can not take is released by the caller; `cerver_set_poll_fds ()`, `cerver_set_on_hold_poll_fds ()`
  and `cerver_set_request_handler ()` are new; a `WorkerManager` keeps its idle workers while jobs wait
- `BALANCER_TYPE_MAP` has `CUSTOM` (`balancer_set_select_service ()`)
- Renamed defaults: `CERVER_DEFAULT_SOCKET_RECV_TIMEOUT` is `CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT` (in `cerver.h`),
  `*_UPDATE_INTERVAL_SECS` end in `_SECONDS`, the defaults of game start with `GAME_`, `DEFAULT_SCORE_SIZE` is
  `SCORE_DEFAULT_SIZE`
- New: `utils/histogram.h`, `HandlerStats`, `RequestStats`, the values of `system.h`, `files_copy ()`,
  `files_copy_recursive ()`, `files_remove_recursive ()`

**Game, zero warnings and the handler types (1.8b-9):**

- The game requests and answers are serializer objects (`LobbyCreate`, `LobbyJoin`, `LobbyRequest`, `LobbySummary`);
  `SLobby`, `SGameSettings` and `lobby_serialize ()` were removed; a lobby is released by its references and its data
  is read with the recursive lock of the game cerver
- Changed fields (ABI): `Lobby`, `GameCerver`, `GameType`, `Player`, `Connection` (new `lobby`), `CerverEventData`
  (new `lobby`), `ClientEventData` (new `owns_response_data`); new map values in the events and errors of the cerver
  and of the client (`*_DESTROY_LOBBY`, `*_LOBBY_UPDATE`, `*_LOBBY_DESTROY`, `*_GAME_INIT`), so their `UNKNOWN` values
  moved
- The `action_args` of a `ClientErrorData` are the arguments of `client_error_register ()`
- A signal that interrupts the receive of a connection (`EINTR`) does not end it
- A cerver of the protocol of cerver creates its thpool only with `CERVER_HANDLER_TYPE_THREADS`; a web cerver creates
  it with any handler type, because it handles each request in it
- `cerver_log* ()`, `str_create ()`, `str_set* ()`, `str_replace ()`, `c_string_create ()`, `thread_set_name ()` and
  the HTTP functions with a format (`http_cerver_generate_uploads_path ()`, `http_multi_part_set_generated_filename ()`,
  `http_multi_part_move_file_generate_destination ()`, `http_request_set_dirname ()`,
  `http_response_send_file_generate ()`, `http_response_handle_video_generate ()`,
  `http_response_add_custom_header ()`, `jsonp_error_set ()` and `jsonp_error_vset ()`) are checked by the compiler as
  `printf` formats (`CERVER_PRINTF_FORMAT`)
- `CERVER_ZERO_INITIALIZER` initializes a struct to zero both in C and in C++; the makefile builds with g++ without
  `-fpermissive`, `WERROR=1` makes every warning an error (the CI uses it), and the tests, the examples, the fuzzers and
  the benchmarks build with the warnings of the library
- `jwt/openssl.c` reads the degree of an EC key with `EVP_PKEY_bits ()`, without the `EC_KEY` API that OpenSSL 3
  deprecated

**The sends (release 1.8 and this beta):**

- The sends of the core end with their deadline also in a blocking socket (`MSG_DONTWAIT` and `poll ()`, and
  `sendfile ()` waits in `poll ()` and sends only what fits in the send buffer, with its `SO_SNDTIMEO` limited to
  the deadline); new `socket_deadline_create_milliseconds ()`,
  `socket_send_vector_until ()`, `socket_send_buffer_until ()` and `socket_send_file_until ()`
- All the sends of an HTTP response share one deadline (`HttpReceive.send_deadline`, set by its first send): a client
  that stops reading costs the send timeout in total, it used to cost it in each `sendmsg ()` and `sendfile ()`; each
  piece of a stream has its own deadline. `http_cerver_set_send_timeout_milliseconds ()` sets it in milliseconds
  (new `HttpCerver.send_timeout`), 0 uses the send timeout of the cerver in secs
- `files_create_recursive_dir ()` returns 0 for a path that already is a directory (also when another thread creates
  it at the same time), and 1 for an empty path, `NULL` or one that does not fit in `DIRNAME_DEFAULT_SIZE`

**HTTP:**

- The files of a static path with authentication (`http_static_path_set_auth ()`) are authenticated before they are
  looked for, with the static path that has the file or the first protected one when none has it, so a missing file
  is answered with 401 like a protected one; the authentication of a static path was never applied, its files were
  served to anyone. New fields (ABI): `HttpStaticPath` (`decode_data`, `delete_decoded_data`,
  `authentication_handler`), set with `http_static_path_set_decode_data ()` and
  `http_static_path_set_authentication_handler ()`
- New fields (ABI): `HttpReceive` (`send_deadline`, `send_deadline_set`)
- The logs of the requests write the status with `%u` and the sizes with `%zu`

## 2.0b-65 (from 2.0b-64)

The clients that leave in every part of the HTTP process. The port of the 1.8b-7 waits for a later beta.

- New fields (ABI): `HttpCerver` (`idle_timeout`, `half_close_is_gone`, `n_aborted_requests`, `n_vanished_requests`,
  `n_failed_responses`), `HttpReceive` (`upload_directory_created`, `stage`, `abort_reason`, `response_failed`,
  `response_error`, `client_state`)
- `HttpCerver.headers_timeout` and `HttpCerver.request_timeout` are in milliseconds (they were secs);
  `http_cerver_set_headers_timeout ()` and `http_cerver_set_request_timeout ()` still take secs, the new
  `*_milliseconds ()` setters take milliseconds, and `http_cerver_set_idle_timeout_milliseconds ()` replaces the fixed
  `CERVER_DEFAULT_SOCKET_RECV_TIMEOUT` (5 secs, still the default) of the HTTP receive
- `n_incompleted_requests` (`cerver_http_requests_incompleted_total`) only counts the requests that http_parser could
  not parse: a client that left is counted in `n_aborted_requests` (`cerver_http_aborted_requests_total{stage,reason}`),
  one that stopped sending until a timeout ended it in `n_vanished_requests`
  (`cerver_http_vanished_requests_total{stage}`), and a 408 is no longer counted as incompleted
- A response that could not be sent is `HTTP_RECEIVE_STATUS_RESPONSE_FAILED` (it was `COMPLETED` with status 0), is
  counted in `n_failed_responses` (`cerver_http_failed_responses_total`) and where its client left, it is not counted
  in `n_responses_by_status`, and its route counts it with the status that it tried to send
- `HttpStreamState` has `HTTP_STREAM_STATE_FAILED`: a piece that fails ends the stream, the next ones fail without
  being sent and cerver does not send the last chunk; a stream whose header failed is `FAILED` (it was `ENDED`)
- The files and the generated directory of a request that was not completed are always removed, even if
  `uploads_delete_when_done` is false (it only applies to the completed requests); a generated directory that ends
  empty is removed
- A filename generator that does not set a name saves the file with its sanitized filename, a path that does not fit
  in `HTTP_MULTI_PART_SAVED_FILENAME_SIZE` and a directory that can not be created are answered with 500
  (`UPLOAD_ERROR`); a part that could not open its file never removes a file with its name
- A `100 Continue` that can not be sent ends the request as a client that left, without a response
- New: `http_receive_get_stage ()`, `http_receive_get_client_state ()`, `http_receive_is_client_gone ()`,
  `http_cerver_set_half_close_is_gone ()`, `HttpStage`, `HttpAbortReason`, `HttpClientState` and their strings
- The admin stats JSON and `http_cerver_all_stats_print ()` have every counter of the requests and the responses

## 2.0b-64 (from 2.0b-63)

The port of the core of the 1.8b-4 and the 1.8b-5, so the entries of `incompatibilities.md` in `core` for those betas
also apply here, and the changes of the core that `core` gets after it as the 1.8b-6. The ones that change the most:

- UDP cervers and clients (`udp.h`), with an auth token in every datagram, sessions and peers with references
- New fields (ABI): `Packet` (`release`, `release_args`), `Connection` (`shut_down`, `datagram_token`,
  `datagram_token_set`, `connect_timeout`), `Cerver` (`udp`, `udp_peer_timeout`, `udp_max_peers`, `udp_peers_count`,
  `handlers_alive_cond`), `Worker`; `Pool` and `JobQueue` changed completely
- `packet_delete ()` calls the `release` of the packet, a packet that is filled by hand must have it as NULL
- `MAX_UDP_PACKET_SIZE` is 65507, the default max received packet size of a cerver and of a client
- `Pool` is a stack on an array without a `dlist`, the last element pushed is the first one popped, and it can be
  limited with `pool_set_max_elements ()`; the pools of responses, multiparts and JWTs no longer allocate a node in
  each push
- `JobQueue` has priorities, timeouts and stats, without `queue`, `rwmutex` nor the `bsem` `has_jobs`; workers are
  joinable and wait for their states in a condition (`WORKER_SLEEP_TIME` was removed); `WorkerManager` is new
- A client tries each address that its host resolves to, with `connection_set_connect_timeout ()`, and resolves it
  again when it reconnects
- `network_parse_address ()` takes a zone in a link local address, and `sock_ip_to_string_actual ()` writes it, with a
  buffer of `NETWORK_ADDRESS_STRING_SIZE` bytes (it was `INET6_ADDRSTRLEN`)
- `HTTP_CLIENT_IP_SIZE` and `HTTP_REQUEST_CLIENT_IP_SIZE` are `NETWORK_ADDRESS_STRING_SIZE`, so the client ip of a
  request keeps the zone of a link local address, and a trusted proxy with a zone (`fe80::1%eth0`) is matched without
  its zone
- `sock_ip_equal ()` takes an IPv4 mapped address as equal to the IPv4
- The ready log of a cerver has its address, and `cerver_log_end ()` joins the thread that syncs the log file
- New field (ABI): `Socket` (`close_mutex`); the fd of a connection is closed with `socket_close ()`, replaced with
  `socket_replace ()` and shut down from other threads with `socket_shutdown ()`, all with that mutex, so a shutdown
  never reaches an fd that was closed and given to another connection; `socket_close ()` shuts the fd down and waits
  for a send of another thread (the write mutex) before it closes it, so it must not be called with the write mutex
- The check of the inactive clients shuts their sockets down after it releases the clients lock, with a reference to
  each socket
- `connection_connect ()` gives a connection without its mutex or its condition the ones that it has embedded, so its
  backoff can always be interrupted: the `sleep ()` of a connection without synchronization was removed
- A client connection whose connect failed, or that never connected, closes its socket: the failed connect closes it
  and `client_connection_end ()` closes it too (before, the fd stayed open after the teardown of the client)

## 2.0b-63 (from 2.0b-62)

The port of the core of the 1.8 (from 1.8b-1 to 1.8b-3), so the entries of `incompatibilities.md` in `core` for those
betas also apply here. The ones that change the most:

- `CERVER_TYPE_BALANCER` and the balancer (`balancer.h`) are part of the library, with the 1.x client features: async
  connect, connection states, send queue and reconnection
- New fields (ABI): `Cerver` (`bind_address`, `ipv6_only`, `balancer`, `connection_threads`, `event_threads`),
  `Client`, `Connection`, `Socket`, `CerverReceive`, `Handler` (`joinable`), `Thpool` (`stats`), `ThpoolJob`
  (`queued`), `ClientStats` and `ConnectionStats` (the storages of their packets per type)
- Connections, sockets, receives and clients are recycled: a pointer to one of them is never valid after it was
  deleted; their stats, mutexes and conds live inside them and must not be freed nor replaced
- Every send of the core uses `MSG_NOSIGNAL` and waits on a full non blocking socket up to the send timeout;
  `packet_send_split_tcp`, `packet_send_to_socket`, `file_send` and `file_send_by_fd` report the bytes that were really
  sent and fail when the data was not sent completely
- The HTTP responses are sent with `socket_send_vector ()`: `HTTP_RESPONSE_MILLISECONDS_PER_SECOND` and
  `HTTP_RESPONSE_NANOSECONDS_PER_MILLISECOND` were removed from `response.h`
- An IPv4 mapped address (`::ffff:a.b.c.d`) is written as `a.b.c.d`, and an IPv6 cerver always sets `IPV6_V6ONLY`
  (by default `false`); a client resolves its host with `getaddrinfo ()` and fails instead of connecting to
  `in6addr_any`
- The handlers threads are joinable and the teardowns join them, and they wait for the event and error actions that
  run in their own threads and for the detachable connection threads; a drain that times out waits
  `CERVER_DRAIN_GRACE_TIMEOUT` more seconds
- `client->session_id` is read with `client_get_session_id ()` from other threads
- A `FileHeader` whose filename is not a single NUL terminated name gets the "Missing or invalid file header" error
- The packets that no handler takes are released, and `client_connection_get_next_packet ()` accepts packets up to
  the client's max received packet size
- `cerver_deserialize ()` takes a `const SCerver *`
- `/cerver/metrics` has the thpool counters (`cerver_thpool_jobs_total`, `_jobs_completed_total`, `_rejected_total`,
  `_dropped_total`, `_waited_total`, `_queued_max`) and histograms (`cerver_thpool_wait_seconds`, `_run_seconds`)
- The workflows run in `container: gcc:16.2`, and `nightly.yml` is now `scheduled.yml`
