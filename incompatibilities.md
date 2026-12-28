# Incompatibilities

The changes of each version that can break code, binaries or peers built with the version before it, the newest first.
Unlike `CHANGELOG.md`, which only has the current version, every entry stays here.

## 2.1 (from 2.1b-43)

An application does not need to be built again: no function of the API changes, and the new fields of `Connection` are in
places that were empty.

- **`client_connection_stop ()` and `client_connection_close ()` do not close the socket of a connection that has its update
  thread.** They shut it down, and that thread closes it when it leaves its receive or its handler, so `sock_fd` can still
  have a number for a moment after the call. The other end sees the end of the connection at once, like before.
- **`client_connect ()` waits up to 5 seconds for the update thread of a connection that was stopped,** and returns 1 when a
  handler still runs in it. In a handler of that same thread it does not wait: the thread goes on with the new socket when
  the handler returns.
- **A connection that is stopped is never deleted by its update thread:** it is still the one of its client, that ends it
  with `client_connection_end ()` or with its teardown.
- **A files cerver behind a load balancer answers the requests of files with an error,** `CERVER_ERROR_GET_FILE` or
  `CERVER_ERROR_SEND_FILE`, that reaches the client that made them, and the methods of the application for the uploads do not
  run.
- **`cerver_teardown ()` in a handler of the admins does not release the memory of the cerver,** that the handler still uses
  when its method returns. It waits for the limit of the handlers of the admins, and returns 0 with a warning in the log.
  Before, the memory was used after it was released. Use `cerver_shutdown ()` there, and tear it down in another thread.
- **`cerver_teardown ()` gives its clients one second, for all of them, to take the packet that tells them about it.** One that
  does not read can end without it, and one that took only a part of it is shut down. Before, each one could hold the teardown
  for the send timeout of the cerver. The admins have another second, for all of them, after the drain.
- **A handler of the packets of a cerver that calls `cerver_teardown ()` leaves its memory without a release,** like one of its
  admins: the cerver is used when that handler returns. It calls `cerver_shutdown ()`, and another thread tears it down.
- **A strong `ETag` that the application sets is sent as a weak one, `W/"abc"`, when cerver compresses the body.**
  `If-None-Match` still matches with any of the two. `If-Match` and `If-Range` do not match with a weak one. A 304 for a
  client that accepts gzip has the weak one too, also when the compressed body would not be smaller and the 200 is sent
  without compression.
- **A response with its own `Vary` gets another `Vary` line with what it does not say:** `Accept-Encoding` in an endpoint with
  compression, and `Origin` in one with CORS. Nothing is added when one of its lines already has the name, or `*`.
- **The thread of `cerver_start ()` blocks the reload signal** of `cerver_tls_set_reload_signal ()` and
  `cerver_listener_tls_set_reload_signal ()` until it returns, when it takes it again: send the signal to the process,
  with `kill ()`. One that is sent to that thread with `pthread_kill ()` waits until `cerver_start ()` returns.

## 2.1b-43 (from 2.1b-42)

An application does not need to be built again: no function of the API changes, and the new fields of `Handler` are in places
that were empty.

- **The compiler warns when the fields `query_params` and `body_values` of an `HttpRequest` are used.** They are NULL until
  `http_request_get_query_params ()` and `http_request_get_body_values ()` create the lists. Read a value with
  `http_request_query_params_get_value ()` and `http_request_body_get_value ()`. With `-Werror` the build of an application
  that uses the fields stops: change it, or add `-Wno-error=deprecated-declarations`.
- **The handlers of a client keep their thread until its teardown,** also while the client has no connections. The packets
  that were in the queue of a handler when the last connection ended are handled then, not when the client connects again.
  A client that connects again uses the same threads and the same data of its handlers.
- **`client_delete ()` waits for the threads of the handlers of the client,** and `client_set_app_handlers ()` and
  `client_set_custom_handler ()` for the one of the handler that they replace: call them while the client has no
  connections, and never from an update thread of it. A handler can delete its own client: its thread releases it when its
  method returns.
- **`client_teardown_async ()` cancels the connect backoff of the connections,** like `client_teardown ()`.
- **A web cerver in the last second of the grace of its drain waits a quarter of a second, not one second, for a client that
  does not close its connection.** A client that still sends then can get a reset.

## 2.1b-42 (from 2.1b-41)

An application does not need to be built again: no function of the API changes, and the new fields of `Client`, `Cerver` and
`HttpStream` are in places that were empty, so their sizes and the positions of the other fields do not change.

- **`client_teardown ()` returns 1 in the `CLIENT_EVENT_CONNECTION_CLOSE` of a connection that the same thread ends,** in
  the handler of a packet that the application reads, like with `client_connect_to_cerver ()`, and in the events of an async
  connect or request. The client does not change: use `client_teardown_async ()` there. It also returns 1 when another
  thread already tears the client down.
- **`client_teardown_async ()` returns 0 and does nothing when the client is already being torn down.** The connections that
  end trigger their event again, and its action can call it more than once.
- **`client_delete ()` can be called in `CLIENT_EVENT_CONNECTION_CLOSE`,** when the action does not have its own thread. The
  memory of the client and its data are released when the last of its threads ends, so the `delete_data` of a client can run
  after `client_delete ()` returns, and in one of those threads.
- **`cerver_teardown ()` waits for the handlers of the admins before it releases the clients, the lobbies and the data of
  the cerver.** All of them share a wait of 4 seconds (`CERVER_DRAIN_GRACE_TIMEOUT`) after the timeout of the poll of the
  admins. When one does not end, the memory of the cerver is not released, like the one of a cerver that was not drained,
  and it logs a warning. A handler of the admins that waits for the end of a client does not get it.
- **The player of an admin leaves its lobby when the admin ends,** like the one of any other client.
- **`balancer_teardown ()` shuts down the connections with the services when its clients do not end in the drain timeout,**
  so a client that waits for a service that does not read ends. It also does it when a handler of the admins does not end.
  When a client or a handler still does not end, the memory of the balancer, its services and its client is not released,
  and it logs a warning.
- **A web cerver cancels the responses that its clients are not reading when its drain times out,** with HTTP/1.1 and HTTP/2,
  with and without TLS, and also in the event loops. It happens 3 seconds after the drain timeout, in the last second of its
  grace (`CERVER_DRAIN_GRACE_TIMEOUT`): a send to a socket that is full fails like when its send timeout ends, and the
  connection ends. A client that is slow to read can also get a response that is not complete. A handler that does not send is
  not interrupted. With a drain timeout of 0, that waits for all the connections, nothing is cancelled. In HTTP/2, a response
  that waits for the window of its client, or for its turn, is still cancelled when the drain times out.
- **`http_response_stream_write ()` returns 1 in the last second of that grace, also with a client that reads.** The stream
  fails and ends without the end of its body, also one that would have ended in that second; in HTTP/2 only that stream is
  reset. Return from the handler when a piece fails, and send one at least every half a second. With a drain timeout of 0 no
  stream fails.
- **A request that is not complete in that second is answered with a 408 and its connection ends,** when a thread handles
  the connection. A client that is still sending can get a reset instead of the 408. With a drain timeout of 0 the request
  still has all of its request timeout.
- **A response with a status 1xx, 204 or 304 is sent without its body,** also when the handler sends a text, a json, a file
  or a stream with it. The function returns 0, like for a response that was sent, and it logs a warning. A 1xx and a 204 are
  also sent without `Content-Length` and without `Transfer-Encoding`; a 304 can have the `Content-Length` of the response that
  it replaces. In HTTP/1.1 the status is the one of the header that is sent, also when it was set with
  `http_response_set_header ()`. Use another status to send a body.
- **A cerver whose ciphers do not authenticate or do not encrypt does not start.** `tls_settings_set_ciphers ()` keeps them, and
  `cerver_start ()` returns an error with the name of the cipher in the log. A cipher that only lowers the security, without
  forward secrecy or without AEAD, still leaves a warning.
- **`send_queue` of a `Connection` is set with `__atomic`.** Read it with an atomic load in a thread that is not the one that
  calls `connection_set_send_queue ()`. Two handlers can call it at once for the same connection: both get the queue of the
  first one, with its flags.

## 2.1b-41 (from 2.1b-40)

**The ABI changes:** `Client`, `Connection`, `HttpCerver`, `HttpRequest` and `HttpStaticPath` have new fields at their end.
The other fields keep their positions. Code that declares one of them by value, copies it whole or uses its `sizeof` has to
be compiled again.

- **The entity tag of every file changes once, and it is a strong one.** It was `W/"<size>-<mtime>"` and it is
  `"<size>-<hash>"`, with its two times in nanoseconds and its inode. A client asks for each file again one time. A
  change of its permissions or its links also changes it. A file that was modified in the last two seconds has a weak one.
  Do not compare its text.
- **The same file has another entity tag in each replica of a service,** because it has another inode there. A client that
  goes to another replica gets a 200 instead of a 304, and a download starts again instead of being resumed.
- **A file answers a `Range` with a 206,** or with a 416 when it does not have those bytes. It was a 200 with the whole file.
  It is so for a `GET` of a static path and for `http_response_send_file ()` with a 200, that also have `Accept-Ranges: bytes`,
  in HTTP/1.1 and in HTTP/2. More than one range, or an `If-Match` or an `If-Unmodified-Since` that cerver does not check,
  get the whole file. The videos do not change.
- **A HTTP cerver that was created without memory for its routes does not start:** `cerver_start ()` returns an error, also
  `http_cerver_routes_compile ()`. `http_cerver_create ()` still returns it. It is the same for a group, or a route of a
  group, that could not be added.
- **`libcerver.so` has a `SONAME`,** `libcerver.so`, without a version. An application that was linked with a path needs the
  library in the paths of the loader when it is built again.
- **The client and the connection of a packet can be used until the packet is deleted,** also in a handler that has its own
  thread and when they ended before the packet was handled. The socket of that connection is closed: nothing is sent to it,
  and the functions that end the client or the connection, or that add connections to the client, do nothing with them.
- **The `delete_data` of a client can run in the thread of a handler,** when the last packet of a client that ended is
  deleted, so after `CERVER_EVENT_CLIENT_DROPPED` or `CERVER_EVENT_CLIENT_DISCONNECTED`. There, it runs without any lock of
  the cerver. The memory of a client that left is released when the handler of its last packet ends, or when the handler that
  keeps its packets deletes them.
- **A packet that goes through the queue of a handler takes a little longer,** because it keeps its client and its
  connection. The packets of an UDP cerver and the ones of a direct handler do not change.
- **The packets that are in the queue of a handler when it stops are deleted,** without being handled.
- **In an UDP cerver, a datagram from the address of an authenticated peer without its token does not count as one of the bad
  packets of the peer.** It is dropped, and it still counts in the stats of the cerver.
- **In an UDP cerver, `cerver_set_check_packets ()` and `cerver_set_on_hold_check_packets ()` check the version of each
  datagram,** like in TCP. Both are off by default.
- **The library exports new functions:** `cerver_log_set_format ()`, `http_cerver_set_trace_context ()`,
  `http_request_get_trace_id ()`, `http_cerver_metric_*`, `http_metric_*`, `http_static_path_set_cache_control ()` and
  `http_static_path_set_precompressed ()`. Also some that are only for cerver: `http_cerver_metrics_append ()`,
  `http_conditional_range_applies ()`, `http_range_parse ()`, `http_request_resolve_trace_id ()` and
  `http_request_trace_id_parse ()`.
- **A files cerver ends the connection of a client that asks to send a file with a header that is missing or not valid.**
  The client gets the same error as before, `CERVER_ERROR_SEND_FILE`, and then the end of its connection, because the bytes
  of the file come after its packet. A client that keeps using that connection after the error needs to connect again. A
  request that comes from a load balancer does not end it, because all the clients of the balancer share it. A cerver
  without files does not change: it answers with the error, and the connection goes on.
- **The packets that `connection_send_packet ()` has of a peer of an UDP cerver are deleted when the peer is removed.** No
  thread sends them.
- **A request of HTTP/2 is authenticated with its headers, before its body is received,** like in HTTP/1.1. A client that is
  not authorized gets its answer without sending the body. An authentication handler that reads the body needs
  `authentication_with_body`. With a limit of concurrent requests, a request takes its place when it is authenticated,
  so before its body arrives. The time of the authentication is part of the time that the request has to arrive.
- **A stream that an authentication handler starts and aborts resets the connection of a client of HTTP/1.0,** like the one
  of any other handler. With TLS, a connection that can not be reset ends without its `close_notify`.
- **The 503 of a pool that is full only has headers when it answers a `HEAD`.**
- **The threads of the connections of a client keep it until they end,** also after `client_delete ()`. The `delete_data` of
  the client can run in the last one of them. `client_teardown ()` does not change: it waits for all of them. A handler
  that deletes the connection of its packet does not get the packets that arrived with it.
- **`http_cerver_is_ready ()` returns false for a cerver that has not started.** It returned true.
- **The thread of a lobby does not receive from a connection until the action of its join returned.** An action that waits
  for a packet of that connection does not get it.
- **The DATA frames of a WebSocket over HTTP/2 have at most 64 KB,** like the ones of a response, also for a client that
  takes larger ones.

## 2.1b-40 (from 2.1b-39)

The signatures of the functions are the same. **The ABI changes:** `HttpCerver`, `HttpReceive`, `HttpRoute`,
`HttpRouteSettings` and `HttpStaticPath` have new fields. `HttpRouteSettings` is inside `HttpEndpoint` and `HttpGroup`, so
the fields after it move. Code that reads their fields has to be compiled again.

- **The static paths do not serve hidden files.** A file whose path inside the static path has a segment that starts with a
  dot, like `/.env` or `/.git/config`, is answered as one that does not exist, also in HTTP/2. `/.well-known` is served as
  the first segment, but not the hidden files inside it. The real path is also checked, so a link to a hidden file is
  hidden too.
- **The volumes of a ConfigMap or a Secret of Kubernetes keep their files in directories that start with `..`,** so
  their files are hidden. To serve them, or any other hidden file, use `http_static_path_set_hidden_files (path, true)`. The
  files that a handler sends, like with `http_response_send_file ()`, do not change.
- **A request whose authentication handler sends its own rejection is a rejected one.** It was logged and counted as an
  incomplete request, or as a completed one with `http_endpoint_set_authentication_with_body ()`. Its files are removed.
- **`client_disconnect ()` can be used with a client that a cerver accepted.** It does not wait: the thread that receives
  from each connection ends it, and the client is deleted with the last one. Do not use the client from another thread
  after the call.
- **In an UDP cerver, the thread that receives the datagrams removes the peer of a connection that is ended.**
  `client_connection_drop ()` returns before the connection is deleted, and `client_connection_remove ()` and
  `client_connection_unregister ()` return 1. `connection_end ()` removes the peer, with its
  `CERVER_EVENT_CLIENT_CLOSE_CONNECTION`: when its direct handler returns or, from any other thread, with the next packet
  of the peer or the next check of the peers. The check runs each second, but it waits for the poll of the cerver, 2
  seconds by default. It did nothing.
- **The player of an UDP client leaves its lobby when the last peer of the client is removed,** also after its timeout.
  The client has no connections in its `CERVER_EVENT_LOBBY_LEAVE` and in the `on_lobby_leave` of its game type.
- **`client_connection_stop ()` does not close the socket of a connection that another thread of a cerver receives
  from:** it shuts it down, and that thread closes it and removes the connection. A client that connects to a cerver has
  no change.
- **`client_broadcast_to_all_avl ()` only sends to a node that is in the tree of the clients of the cerver.** With any
  other node nothing is sent, and an error is logged. The new `cerver_broadcast_to_all_clients ()` sends to every client,
  and it does not hold a lock of the cerver while it waits for a client that does not read.
- **`http_response_header_add_with_name ()` and `http_response_header_set_with_name ()` return 1 for `Connection`,
  `Content-Length` and `Transfer-Encoding`,** that only cerver sets, and nothing changes. They were added to the response.
- **New:** `http_cerver_limiter_create ()`, `http_limiter_*`, `http_cerver_set_limiter ()`, `http_group_set_limiter ()`,
  `http_endpoint_set_limiter ()` and `http_route_set_limiter ()`: a rate for each client, answered with a 429, and a max
  number of requests at the same time, answered with a 503. Nothing is limited until a limiter is set. Each stream of
  HTTP/2 is a request, and a rejected one does not end its connection. The health and the ready routes, the admin routes
  and the OPTIONS requests have no limits.
- **New:** `http_cerver_set_health_listener ()` and `http_cerver_get_health_port ()`: `GET /health` and `GET /ready` in
  their own port and thread, with any handler type. `/ready` answers with `http_cerver_is_ready ()`, that checks all the
  pools of the cerver, also for requests that wait.
- **New:** `http_response_stream_abort ()` ends a stream that can not be completed, so its client knows it: the connection
  ends without the last chunk, or with a reset for a client of HTTP/1.0. In HTTP/2 only the stream ends, with a
  `RST_STREAM` of `INTERNAL_ERROR`.
- **The connection of a stream for a client of HTTP/1.0 is reset when one of its sends fails,** also without
  `http_response_stream_abort ()`.

## 2.1b-39 (from 2.1b-38)

The signatures of the functions are the same. **The ABI changes:** `HttpHeaders` has a new `max_length`, so
`HttpResponse`, `HttpReceive` and `HttpCerver` grow; `HttpResponse` also has `incomplete` and `header_has_defaults`,
and `HttpCerver` has `max_response_headers_size`. `Cerver`, `CerverUdp`, `FileCerver` and `MultiPart` have new fields
too. Code that reads their fields has to be compiled again.

- **New:** `http_cerver_set_max_response_headers_size ()`, the most bytes of all the headers of a response,
  `HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE` (16384) by default and at least
  `HTTP_CERVER_MIN_MAX_RESPONSE_HEADERS_SIZE` (1024). It is the only limit: a response can have more than 256 headers.
  With more than one HTTP cerver in a process, the limit is the one of the first that is alive.
- `HTTP_HEADERS_FIELDS_MAX` does not exist anymore, and `HTTP_HEADERS_BUFFER_MAX` is `HTTP_HEADERS_LENGTH_DEFAULT`.
- **The limit never rejects the Content-Type and the Content-Length that cerver writes.** Without memory for them the
  response is not sent, and the request is answered with a 500.
- **A header that does not fit keeps the one that it was going to replace.** The function still returns 1, and it is
  logged, without its value.
- `http_response_add_custom_header ()` takes values of any length that fits in the response, not only the ones under
  `HTTP_RESPONSE_HEADER_FORMAT_SIZE`.
- **`http_cerver_add_responses_header ()` and `http_cerver_add_responses_header_with_name ()` return 1 when the cerver
  already started,** and nothing changes.
- **A response that the application compiles before it is sent has the default headers of the cerver that sends it.**
  `http_response_compile ()`, `http_response_compile_header ()` and the `http_response_json_*` responses do not write
  them in the header of the response: they are added when it is sent.
- **A preflight that asks for more headers than the ones that fit in its response is answered with a 431.** It was a 204
  without its `Access-Control-Allow-Headers`, and a 500 in the admin routes.
- **`client_connection_remove ()` and `client_connection_unregister ()` return 1 for a connection that a thread of the
  cerver already receives from,** like in the handler of its packet, and it stays in its client. End it with
  `client_connection_drop ()`. The actions of `CERVER_EVENT_CLIENT_SUCCESS_AUTH`, `CERVER_EVENT_CLIENT_CONNECTED` and
  `CERVER_EVENT_CLIENT_NEW_CONNECTION` take connections out as before, and so does a client that connects to a cerver.
- `http_request_client_set_tls ()` and `http_web_socket_client_set_tls ()` can be called while another thread connects:
  a connection that is starting keeps the settings that it had.
- **The connections of the web cervers have `TCP_NODELAY`:** a streamed or a pipelined response does not wait for the ACK of the
  one before it. The other cervers do not change.
- `cerver_create_web ()` returns NULL without memory for its `HttpCerver`.
- `jwt_key_sign ()` and `jwt_key_verify ()` leave no errors of OpenSSL in the queue of the thread.
- **The DATA frames of a response have at most 65536 bytes with `CERVER_HANDLER_TYPE_THREADS`,** as with
  `CERVER_HANDLER_TYPE_EVENTS`, also for a client that takes larger ones.
- **A client that sends a file slower than 1024 bytes per second has its connection ended,** with TLS too:
  `file_cerver_set_min_receive_rate ()` changes the rate, and 0 turns it off.
- **A form with only its last boundary gets to its handler, without parts.** It was answered with a 400.
- A file that grows while it is sent is sent up to the size of its `Content-Length`.
- A saved file of a form is moved only once: another `http_multi_part_move_file ()` returns 1.
- **New:** `http_multi_part_get_saved_size ()`, the bytes of a saved file of any size.
  `http_multi_part_get_total_wrote ()` stops at `UINT32_MAX`, and the max file size counts all the bytes.
- `cerver_start ()` returns 1 for a cerver whose last start failed.
- **`client_drop ()` in an UDP cerver does not wait for the end of the client:** the thread that receives the datagrams
  removes its peers.
- A client without connections that is dropped leaves its lobby.
- **A lobby whose poll fails ends, and its players go back to the cerver,** also when its main poll has the max of
  `cerver_set_poll_fds ()`: it is only for the new connections.
- **The data of a game is released when the last packet handler of its lobby returns,** that can be after
  `CERVER_EVENT_LOBBY_DESTROY` and in another thread.
- **A broadcast to a lobby sends without the lock of the game cerver:** a player that does not read only makes wait the
  ones that send to its lobby. A connection can be taken out of its client while a broadcast is sent to it.

## 2.1b-38 (from 2.1b-37)

- `tls_settings_set_early_data ()` returns an `u8`: 1, and nothing changes, with more than `TLS_EARLY_DATA_MAX_SIZE`
  (65536) bytes. The other functions, their signatures and the ABI are the same.
- **The packets that follow an authentication are handled,** in order, by the one that receives from the connection
  next: they stay in its socket. A connection on hold is read up to the end of its packet, so
  `on_hold_receives_done` counts more receives. A `handle_received_buffer` of the application still gets whole buffers.
- **A connection has its place in the poll before its client knows that it was accepted.** Without one, the token is
  answered with an error, `CERVER_EVENT_CLIENT_FAILED_AUTH` or `CERVER_EVENT_ADMIN_FAILED_AUTH` is triggered, and it
  counts as a try.
- **In a TCP cerver, the actions of `CERVER_EVENT_CLIENT_SUCCESS_AUTH`, `CERVER_EVENT_CLIENT_CONNECTED` and
  `CERVER_EVENT_CLIENT_NEW_CONNECTION` that run without their own thread can end their connection or drop their
  client:** nothing else is done with it, and the events that follow are not triggered. They can also take it out of its
  client, unless they created a lobby with the client or joined it to one: the connection is then of the application,
  and the cerver releases its place. A client without more connections is deleted when the actions return, without
  `CERVER_EVENT_CLIENT_CLOSE_CONNECTION` or `CERVER_EVENT_CLIENT_DROPPED`, so it must not be used after them.
- **A disconnect removes each connection in the thread that receives from it.** The client does not get more
  connections, `CERVER_EVENT_CLIENT_DISCONNECTED` is triggered once, and the client is deleted with its last connection:
  the `delete_data` of its data can run after the event, and in another thread. It is the same for the admins.
- **A client leaves the cerver when a packet handler ends its connection with `connection_end ()`,** with
  `CERVER_EVENT_CLIENT_CLOSE_CONNECTION` and `CERVER_EVENT_CLIENT_DROPPED`.
- **The thread that receives from a connection is the only one that closes it.** Out of the handler of its packet or
  request, as in any other thread, event or authentication method, `connection_end ()` asks for its end and does not
  wait: the `sock_fd` of its socket is valid until that thread closes it. With TLS its `close_notify` only leaves when
  the socket takes it at once and no other thread sends or receives at that moment. With `CERVER_HANDLER_TYPE_EVENTS`
  and in HTTP/2 the handler of a request asks for the end too. The requests of HTTP/1.1 that wait behind the one that
  ended the connection are not handled.
  A connection that the application took out of its client is closed at once.
- The events of the admins and `CERVER_EVENT_ON_HOLD_CONNECTED` can end their connection too, but not take it out of its
  admin or its client.
- `client_connection_drop ()` asks for the end of a connection that the cerver receives from, and returns 0: its thread
  triggers `CERVER_EVENT_CLIENT_CLOSE_CONNECTION`, and `CERVER_EVENT_CLIENT_DROPPED` with the last one of the client.
- **A connection that has not authenticated does not resync,** with `cerver_set_receive_resync ()`: it is closed.
- **`client_drop ()` asks the connections of a client to end** while the cerver receives from them, and the last of
  their threads deletes the client. It can return before that: the `delete_data` of its data runs later and in another
  thread, so what it uses must not be released after the call.
- A poll stops watching a fd that has no connection in the cerver, and does not close it.
- A connection whose handler does not start after its authentication triggers `CERVER_EVENT_CLIENT_CLOSE_CONNECTION`,
  and `CERVER_EVENT_CLIENT_DROPPED` when its client has no more connections. While it has another one, its player stays
  in the lobby.
- `client_remove_connection_with_sock_fd ()` returns `CLIENT_CONNECTIONS_STATUS_ERROR` for a sock fd that the client
  does not have.
- `CERVER_EVENT_ADMIN_NEW_CONNECTION` has the client of the admin.
- `drop_client` of a `Client` is only set by the cerver.
- **A client that is ending does not get a player:** `lobby_join ()` returns 1 and `lobby_create ()` returns NULL. A
  client that is in a lobby does not create another one either: `lobby_create ()` returns NULL.
- **A response is not compiled without its header:** `http_response_compile ()` returns 1 when it could not be
  allocated, and a request whose response has no header is answered with a 500.
- **A session of TLS is only resumed by a client that asks for the same server name,** or for none again. The sessions
  that the versions of before gave are not resumed: their clients have one whole handshake.
- **`cerver_tls_set_reload_watch ()` watches the authorities too,** `ca_file`, and the files of `ca_path` also when one
  is removed.
- **An OCSP answer is taken when the issuer of the certificate signed it, or a certificate that this issuer signed for
  it** (RFC 6960 section 4.2.2.2), also when the issuer is not a root.
- **Each certificate has its own time for its OCSP answer,** and one without a responder is not asked for nor counted in
  `ocsp_failures`. A reload sets the times of its certificates.
- A private key with a password is an error in the start and in a reload: the password is not asked for in the terminal.
- A file with more than `TLS_TICKET_KEYS_MAX` (8) keys of tickets logs a warning.

## 2.1b-37 (from 2.1b-36)

`struct _HttpRequest` changes: build the applications again.

- **The files and the values of a request are counted with an `unsigned int`:** `n_files` and `n_values` of
  `HttpRequest`, and what `http_request_get_n_files ()` and `http_request_get_n_values ()` return. A binding of
  another language has to declare the new type of both functions, and of both fields if it reads the struct.
- **New:** `cerver_version_get ()` returns the id of the version of the library that is loaded. `CERVER_VERSION` is
  the one of the headers of the program.
- **The type of a request is compared without case and without its parameters:** `http_request_get_content_type ()`,
  `http_request_content_type_is_json ()`, `http_content_type_with_mime ()` and `http_content_type_is_json ()` find
  `application/json; charset=utf-8`, `Application/JSON` and `text/html`. An app that handles the values with
  parameters by itself receives them as their type.
- **The body of a form and a multi-part body are also parsed when their type is in uppercase,** and a type that only
  starts with `application/x-www-form-urlencoded` is not the one of a form.
- **A multi-part request to a route without `HTTP_ROUTE_MODIFIER_MULTI_PART` is answered with 415,** after its
  authentication and before its body, so its files are not saved. It is also so for a form that only has values, like
  the one of `curl -F`. Set the modifier in every route that receives them, with `http_route_set_modifier ()`,
  `http_endpoint_set_modifier ()` or `http_group_set_modifier ()`. The children of a route do not take its modifier,
  and the endpoints of a group do. In a route that authenticates with the body, the 415 goes first. With HTTP/1.1 the
  connection is closed after the 415: a client that is still sending a big body can see it closed before it reads the
  response. With HTTP/2 only its stream ends, and the 415 can come after its body.
- **The preflight of an admin route has the headers that it asks for** in `Access-Control-Allow-Headers`, when CORS is
  enabled in the admin routes and the origin is allowed. With authentication in the admin routes, that preflight is
  answered without it, only with the headers of CORS; every other request still needs it.
- **A multi-part body has to end with its last boundary** (`--boundary--`): one that ends before it is answered with
  400, its handler is not called and its files are not kept. The line break after the last boundary is optional, and
  what follows it is ignored. A request with a boundary and an empty body is still handled without parts, and a body
  that only has the last boundary, without any part, is answered with 400.
- **`multipart/form-data` without parameters, or with spaces before them, is also the type of a multi-part request:**
  it is answered with 415 in a route without the modifier, and with 400 when it has no boundary.
- **`http_response_send_file ()` and `http_response_handle_video ()` return 1 before they send anything when the path
  is not a regular file or it can not be opened,** so the handler can send its own response; one that does not check
  the value is answered with 500. They also return 1 when the header was sent and the rest failed:
  `http_receive->responded` tells both cases apart.
- **A file of a static path that can not be opened is answered with 500.**
- **A `HEAD` of a video only receives the header of the whole video,** with 200 and without its `Range`.
- **The chunk size of the videos can be any size, up to `SIZE_MAX`** (`http_cerver_set_video_chunk_size ()`): one that
  is bigger than the video sends the rest of it.
- **An uploaded file that was moved is not removed from its first path:** when a handler moves it and writes another
  file there, that file stays, also with `http_cerver_set_uploads_delete_when_done ()`. A file that is moved to its
  own directory counts as moved, so it also stays.
- **The copy of a JWT that was decoded with a `JwtKey` keeps its algorithm:** without its key, `jwt_encode_str ()` and
  `jwt_encode_fp ()` fail with `EINVAL` for that copy, like they do for the token. Use `jwt_encode_with_key ()`.
- **The answer to the close of a client, or to a frame that is not valid, goes after the methods of the messages that
  arrived before it, also in an event loop:** what they send reaches the client before the close, as with
  `CERVER_HANDLER_TYPE_THREADS`. In an event loop it waits for them up to the close timeout
  (`http_web_socket_settings_set_close_timeout_milliseconds ()`); after it the close leaves, and what a method still
  sends returns `HTTP_WEB_SOCKET_SEND_CLOSED`.
- **In an event loop, `on_error ()` can be called with `HTTP_WEB_SOCKET_ERROR_SEND` for a client that sent its close
  with its last messages and left without reading the answers,** as with `CERVER_HANDLER_TYPE_THREADS`. It also counts
  in the errors and the slow connections of the metrics. `on_close ()` still has the code of the client.
- **`http_url_parse ()` rejects a URL without a path whose query does not fit in `HTTP_URL_TARGET_SIZE`** with the `/`
  that goes before it, so the longest one has 2046 bytes with its `?`.
- **A cerver with TLS takes 32 messages of the handshake in a row from a client that is already connected** (the
  KeyUpdate of TLS 1.3), without data between them: one more ends its connection. The clients of cerver have no limit.
- **All the connections of a player are of its lobby,** also the ones that its client adds after it joined: with
  `CERVER_HANDLER_TYPE_POLL` the thread of the lobby receives from them, and with both handler types the player leaves
  the lobby when any of them ends.
- **The players of a lobby are released when the lobby ends,** a reference to the lobby does not keep them. The end of
  the game type and `CERVER_EVENT_LOBBY_DESTROY` read them with `game_cerver_lock ()`.
- **A lobby can be torn down with the lock of the game cerver,** as in the actions of its game type. When a thread of
  the lobby still runs, `lobby_teardown ()` returns 0 before the lobby ended: that thread runs the end of the game
  type and `CERVER_EVENT_LOBBY_DESTROY`, and releases the game data, so what they use must not be released when it
  returns.
- **The action of a player that joins, or the init of the game type, can end the lobby:** the request is answered with
  an error, and `CERVER_EVENT_LOBBY_CREATE` or `CERVER_EVENT_LOBBY_JOIN` is not triggered, only
  `CERVER_EVENT_LOBBY_DESTROY`.
- **`cerver_teardown ()` waits for the lobbies that are ending in any thread,** without a timeout. It returns 1,
  without a teardown, in a thread that has the lock of the game cerver, or that runs one of its lobbies or the end of
  one.
- Only `lobby_new ()` and `lobby_create ()` create a `Lobby`: the library keeps data next to it.
- **A connection that is taken out of its client belongs to who took it out** (`client_connection_unregister ()`,
  `client_connection_remove ()`), or to who started it without a client that has it. The end of its thread only closes
  it, and it is deleted with `connection_delete ()`, that waits for that thread. Both methods find it by its address,
  and return 1 for one that is already ending: the client deletes it.

## 2.1b-36 (from 2.1b-35)

The functions, their signatures and the ABI are the same.

- **A `CERVER_TYPE_CUSTOM` handles the requests for files only with a `FileCerver`:** its data is a `FileCerver` that was
  set with `cerver_set_cerver_data ()` and `file_cerver_delete ()`. With any other data, or without it, the request is
  answered with `CERVER_ERROR_GET_FILE`, as in the types of cerver that do not have files.
- **An event with `drop_after_trigger` is unregistered before its action runs,** also the error events: the action runs
  once with any number of threads, and it can register another one for the same type, that is kept.
- An action can unregister or replace its own event, and other threads can do it while it runs: its arguments are
  deleted when the last trigger that uses them ends.
- **`client_connect ()` returns 1 with a TCP connection that is not of the client, when one of them has TLS.** A
  connection that connected with TLS always connects with it: `connection_connect ()` returns 1 without a client that
  has it.
- **A request without memory for its params, its query or a part of its body is answered with a 500,** and its handler
  does not run. An attribute without a value, or with an empty one, is not an error.

## 2.1b-35 (from 2.1b-34)

The files of the static paths, the files that a cerver or a client receives, the HTTP client and the remote
authentication. What changes for code of the 2.1b-34:

- **The routes decide before the files of the static paths:** a file is not served when its path inside its static
  path, the one of the url or the real one of a symbolic link, is the one of any route that the listener serves with an
  endpoint for the method of the request, also a param or a wildcard when a more specific route has the path with
  other methods, whatever the case of its letters (ASCII) in a disk that does not distinguish it; a HEAD also takes the
  GET. A url that only the disk takes as the one of the endpoint is answered as one without a file. To protect a file
  with all of its names, the authentication goes in every static path that has it (`http_static_path_set_auth ()`).
- **A url with an empty segment, "." or ".." is never the one of a file** ("//app.js", "/./app.js"), also without a
  route for it.
- **The file of a path without params that has an endpoint for the method of the request in another listener is not
  served.**
- **Each wait for the next bytes of a file that is received uses `poll ()`** and lasts 4 timeouts of its socket (its
  `SO_RCVTIMEO`), or 4 times `CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT` in a socket without one, like the one of a cerver
  with `CERVER_HANDLER_TYPE_POLL`. The wait starts again with every byte, so it is not a limit of the time of the
  whole file. `file_receive_actual ()`, the uploads of a file cerver and the files that a client gets.
- **A file that fails with bytes still to come ends its connection** (`connection_drop_request ()`), in a cerver and in
  a client, and what the connection already received is discarded: a file whose sender stopped, one that could not be
  written, or an upload without a free name. A path that `file_receive_actual ()` could not open leaves the connection
  as it was, so a handler can try another name; one that does not must end the connection.
- **A file whose bytes could not be written is an error, also in its last bytes:** the call returns 1 and nothing is
  left in its path.
- **The HTTP client fails a response whose body ends with a connection of TLS that its server closed without a
  close_notify** (`HTTP_REQUEST_CLIENT_ERROR_RECEIVE`): only the body of a response without Content-Length nor chunks
  ends with its connection, and without the close_notify nothing tells that it is whole.
  `http_request_client_set_unclean_close (client, true)` takes it as complete, for the servers that never send one. A
  connection that failed (a reset, a record that is not valid) never completes a response, with or without TLS.
- **An authentication handler that leaves a request of `http_auth_request ()` waiting in an event loop returns
  `HTTP_AUTHENTICATION_PENDING`:** with any other value its request is rejected with 401, the remote request is never
  sent, and the cerver logs an error.
- **A request of HTTP/1.1 without memory for its url, its query or the first value of a header that cerver knows is
  answered with 500.**
- **The redirect of a trailing slash has the whole url in its Location;** one that does not fit in the headers of a
  response is answered with 500.
- **`CERVER_EVENT_CLIENT_FAILED_AUTH` and `CERVER_EVENT_ADMIN_FAILED_AUTH` do not have a connection when it used the
  last of its tries (`max_auth_tries`):** it was dropped before the event, also with a session id that is not valid.
  An action that uses `event_data->connection` checks it first; the ones of the examples only use the cerver.

## 2.1b-34 (from 2.1b-33)

The bodies of the requests of HTTP/1.1 that are read by pieces, in the event loops (`roadmap.md` §4.9.11). What
changes for code of the 2.1b-33:

- **The setting of `http_endpoint_set_body_streaming ()` is not ignored in an event loop anymore** for the requests of
  HTTP/1.1: the handler of such an endpoint runs when the headers of its request are complete,
  `http_request_body_is_streaming ()` is true and `http_request_body_read ()` receives the body from its client. A
  handler that used the whole body of the request (`HttpRequest::body`) when it was not streamed has none in it, like
  the authentication of an endpoint that also has `http_endpoint_set_authentication_with_body ()`.
- **Such a handler keeps its thread of the pool while its client sends**, up to the request timeout in each read, as in
  HTTP/2 and in a cerver whose connections have a thread. The endpoints with slow uploads go in a pool of their own.
- **A connection whose handler did not read the body to its end is closed after the response**, that says it
  (`Connection: close`).

## 2.1b-33 (from 2.1b-32)

The last part of F9b (`roadmap.md` §4.9.3): the priorities of the responses (RFC 9218), a shutdown of HTTP/2 that does
not lose streams, and the WebSockets over HTTP/2 in the event loops. What changes for code of the 2.1b-32:

- **The event loops open WebSockets over a stream** (RFC 8441): their SETTINGS have SETTINGS_ENABLE_CONNECT_PROTOCOL,
  like the ones of the threads, and an extended CONNECT is no longer answered with 501. The callbacks of the WebSocket
  run in its pool, like the ones of HTTP/1.1: they only run in the loop with `loop_callbacks`, or once the loop stops,
  where a slow one delays the other connections of its loop.
- **With the threads, a WebSocket over a stream shares the window of its connection with the responses that wait for
  it**: it leaves them the last frame of the window, and they take turns when there is no more.
- **A connection of HTTP/2 that ends without an error sends two GOAWAY frames** in both models: the first one with the
  stream 2^31 - 1 and a PING after it, and the last one, with the last stream that was taken, when its client answers
  the PING or after `goaway_timeout`. The streams that arrive between them are served; the ones after the last one are
  refused. An error of the connection still sends only one, and so does a cerver that drains with
  `CERVER_DRAIN_POLICY_REJECT`. A cerver whose clients do not answer the PING can take up to `goaway_timeout` longer to
  stop.
- **`Http2Settings` has a new field at its end (ABI), `goaway_timeout`** (2^10 milliseconds), so code that has one is
  built again, and one that is not filled with `http2_settings_init ()` has to set it. 0 sends only the last GOAWAY.
- **A drain that ends its time cuts what is still open in HTTP/2**: a WebSocket that did not answer its close, and a
  request whose body did not arrive complete. With the threads their streams are reset, and an event loop ends the
  connection.
- **With the threads, a cerver with HTTP/2 that stops while requests still wait for their turn ends on time**: they run
  before the pool is drained, and the ones that do not get a turn before the drain ends,
  or any of them with `CERVER_DRAIN_POLICY_REJECT`, are refused.
- **With the threads, a connection of HTTP/2 is idle since its last request ended**, like in the event loops, and not
  since the last frame of its client: a request that takes longer than the idle timeout, 5 seconds by default, leaves
  its connection open for the next one.
- **A web cerver with HTTP/2 and `CERVER_HANDLER_TYPE_THREADS` logs the warning of the threads when it starts**, like
  one without HTTP/2: the event loops now serve all that it uses. Nothing else changes.
- **The DATA of the responses of a connection leaves in the order of their priorities**, and so do its requests that
  wait for a pool: the `priority` header and the PRIORITY_UPDATE frames of the client are used, and until the client
  sends one of them the streams take turns. Code that depended on the order of the responses of a connection has to
  set their priorities. A response that waits behind more urgent ones still has the time of its send (`send_timeout`):
  one that does not get the window before it ends is reset.
- **With the threads, a small response without a priority waits for its turn behind the large ones of its connection**:
  most of them take a bit longer (0.3 ms and not 0.1 with eight files at once in the loopback), and the slowest ones
  take less than a millisecond, and not some tens. A response with a more urgent priority does not wait.
- **A connection with many small responses of HTTP/2 at once serves from 2 to 5 % fewer of them per second**, with the
  threads and with the event loops: it is what their order costs. HTTP/1.1 does not change.
- **With the threads, a file of HTTP/2 of up to 32 KiB leaves with its head**, in one write when the window of its
  client has a place for it, and a larger one by pieces of up to 64 KiB, and not of 16: a response that sends a file
  uses up to 48 KiB more. The ranges of a file do not change.
- **More frames of a client count for `max_control_frames`** (2^11 in 32 seconds by default), and one more ends its
  connection with ENHANCE_YOUR_CALM: the PRIORITY_UPDATE, the unknown frames, the acknowledgements of SETTINGS or PING
  that the cerver did not wait for, and the WINDOW_UPDATE that no DATA of the cerver explains.
- **A client that breaks the rules of the priorities ends its connection** with PROTOCOL_ERROR: a
  SETTINGS_NO_RFC7540_PRIORITIES greater than 1, or a PRIORITY_UPDATE of the stream 0 or of one that a client can not
  open.
- **What a client sends after its request was rejected is read for `HTTP_RECEIVE_DRAIN_TIMEOUT` (1 second) in total**
  with `CERVER_HANDLER_TYPE_THREADS` and `CERVER_HANDLER_TYPE_POLL`, like in the event loops, and so is the rest of a
  body that its handler reads by pieces and did not read to its end. A client that goes on sending for longer can lose
  its response.
- **With `CERVER_HANDLER_TYPE_EVENTS`, the listeners of a cerver take turns when it is at its limit of connections**: a
  place that is freed goes to the next listener of its event loop with clients that wait.
- **New:** `http_response_set_priority ()`, `http_endpoint_set_priority ()` and `http_group_set_priority ()`. The
  priority of the response is used before the one of its route, and that one before the one of the client. A
  `priority` header that a handler already added to its response is now used too.
- **New headers:** `cerver/http/http2/priority.h`, with `Http2Priority` and the functions that read and write one, and
  `cerver/http/http2/scheduler.h`, with the order in which the streams of a connection send.
- **New field (ABI):** `priority`, in the settings of the endpoints and the groups, with
  `HTTP_ROUTE_SETTING_PRIORITY`. The JSON of the routes has it too, in the endpoints that have
  one, also from their group.
- **A connection of an event loop can keep more bytes of its responses**: when they have different urgencies, up to
  twice `max_output`, so an urgent one does not wait for the place of the others. With the default settings the most
  goes from 3 to 4 MiB.

## 2.1b-32 (from 2.1b-31)

The second part of F9b (`roadmap.md` §4.9.3): HTTP/2 in the event loops. What changes for code of the 2.1b-31:

- **A cerver with `CERVER_HANDLER_TYPE_EVENTS` serves HTTP/2**: until now it did not start with
  `http_cerver_set_http2 ()`. A connection does not have a thread: its loop reads its frames and writes its responses,
  and its requests run in the pool that their endpoint or its groups chose, up to half of the threads of each pool at
  once for each connection. With `CERVER_HANDLER_TYPE_POLL` the cerver still does not start.
- **The event loops do not open WebSockets over a stream yet**: their SETTINGS do not have
  SETTINGS_ENABLE_CONNECT_PROTOCOL (six settings), and an extended CONNECT is answered with 501. The ones of
  `CERVER_HANDLER_TYPE_THREADS` do not change.
- **`Http2Settings` has three more fields, at its end**, so code that has one is built again, and one that is not
  filled with `http2_settings_init ()` has to set them:
  - `max_buffered_size` (2^25), in both models: the bytes of the requests that a connection keeps in memory. Over
    them only the oldest request that is not complete gets more window, so a client that uploads several bodies at
    once can see the other ones wait; none of them is refused because of it, but their request timeout goes on: one
    that waits longer than it, while a handler keeps a larger body, is reset with CANCEL. It takes the place of the
    2^24 bytes of the 2.1b-31 for one body: a larger one is a 413, with its head when it has a `content-length`. 0 is
    without a limit.
  - `max_stream_output` (2^18) and `max_output` (2^20), only of the event loops: the bytes of the responses that wait
    for their client in a stream and in a connection. A handler that sends more than them waits until its client takes
    a part, and its send fails when its time ends, like in a socket that is full.
- **In the event loops a send that returned does not mean that its client has the bytes**: they wait in the queue of
  the connection, and they leave after the handler ended. A client that does not take them in the send timeout gets a
  RST_STREAM, or its connection ends, and it counts in the failed responses of the cerver. One whose last frame was
  already in the output of the connection does not count, like the bytes that wait in the buffer of a socket.
  When the time of the drain is over (`cerver_set_drain_timeout ()`) the ones that still wait for their client end, with
  their connection and without a GOAWAY; a handler that still works has the grace of the cerver to answer,
  and what the socket does not take when it ends is cut.
- **An event loop reads what is ready before it ends a connection for its time**, also in HTTP/1.1 and in a WebSocket:
  a client whose bytes had arrived when the loop was late does not lose its request.
- **A connection of HTTP/2 of an event loop that waits for its next request ends with a GOAWAY** after the keep alive
  timeout, and also before it when the cerver is at its limit of connections and another client arrives.
- **A request that waits too long for a place in its pool is a 503 in the event loops**, like one of HTTP/1.1, and
  with a policy that does not wait its head gets the 503, before its body;
  REFUSED_STREAM is only for the streams over the limit and the ones of a cerver that ends.
  A connection uses at most a half of the threads of a pool, and its other requests wait for their turn that same time;
  with a wait of 0 they still have the default one, #CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT, because the pool can be free.
- **A header block in pieces has the headers timeout in both models**: a client that does not send the rest of it gets
  a GOAWAY with CANCEL.
- **With the threads, a connection of HTTP/2 that ends also releases its requests that the thpool rejected**, and its
  thread with them.
- **With the event loops, the sockets of the requests to another service for the authentications
  (`http_auth_request ()`) are released when the loop ends its step.**
- **The library exports 19 more symbols only for its own tests,** without a public header, that an application must not
  use and that can change in any version: `event_wheel_is_due ()`, `event_loop_task_push ()`,
  `event_loop_is_current ()`, `event_loop_waiter_add ()`, `event_loop_waiter_remove ()`,
  `event_loop_group_quiesce ()`, `http_cerver_drain_is_expired ()`, the 4 `http2_bytes_* ()` and the 8
  `http2_queue_* ()`.
- **h2spec has one known failure, the same one in both models: the case 3.5/2 of http2** (an invalid connection preface),
  only without TLS. That port also has HTTP/1.1, so bytes that are not the preface are a bad request of HTTP/1.1, and
  they get a 400 instead of a GOAWAY; the connection ends in both cases. `test/http2/run.sh` expects it.

## 2.1b-31 (from 2.1b-30)

HTTP/2 without its bridge (`roadmap.md` §4.9.3, the first of the three betas of F9b): the request of a stream is not
written as one of HTTP/1.1 anymore, nor its response read back from the bytes of one. Its fields go from HPACK to
the request that a handler reads, and its response leaves from its status and its headers. A handler sees the same
request in both protocols. What changes for code of the 2.1b-30:

- **`cerver/http/http2/bridge.h` is gone,** with everything that it declared: `Http2RequestWriter` and the
  `http2_request_writer_* ()` functions, `Http2ResponseReader`, `Http2ResponseSink` and the
  `http2_response_reader_* ()` functions, `Http2BridgeError`, `HTTP2_BRIDGE_ERROR_MAP`,
  `http2_bridge_error_to_string ()` and `http2_bridge_error_description ()`. `cerver/http/http.h` does not include
  it. The 19 functions that leave the library were all public: the 10 of the writer, the 7 of the reader and the 2
  of its errors. Nothing replaces them in the API: the reader of the responses of HTTP/1.1 is a part of the client
  of requests.
- **The library exports 15 symbols only for its own tests,** without a public header, that an application must not
  use and that can change in any version: the 6 `http_request_client_reader_* ()`; `http2_request_init ()`,
  `_release ()`, `_field ()`, `_head_end ()`, `_data ()`, `_end ()`, `http2_request_buffer_append ()` and
  `http2_request_error_to_string ()` (not the `http2_request_fields_* ()` of `http2/headers.h`, that are public);
  and `http_access_rejected_method ()`.
- **`Http2Settings::max_request_size` and `HTTP2_DEFAULT_MAX_REQUEST_SIZE` are gone;** `Http2Settings` is smaller.
  The limit of the body of a request of HTTP/2 is the one of its endpoint, like in HTTP/1.1
  (`http_endpoint_set_max_body_size ()`, or the one of the cerver), and it is known with the head of the request:
  a request whose `content-length` is over it is answered with 413 before any of its data is kept. A body that is
  kept in memory for its handler takes 2^24 bytes at most whatever that limit says, the value that
  `max_request_size` had by default; a larger one is answered with a 413 without a body, and it is for a handler
  that reads it by pieces.
- **A response that is complete before its request resets its stream with `NO_ERROR`** (RFC 9113 section 8.1) once
  it was sent, and the stream gives its place back: a client that was still sending the body of a request that was
  answered (a 413, a 401, a 404, a handler that did not read all of it) gets its response and then that
  `RST_STREAM`. Before, the stream kept its place until its client ended it.
- **The table of HPACK of a client takes the size of `Http2Settings::header_table_size`** once the client
  acknowledged the settings of the cerver. Before, the decoder of a connection kept the 4096 bytes of the protocol
  whatever that setting said: a client that used a larger table that the cerver had announced got a
  `COMPRESSION_ERROR`. With a smaller one, a client has to start its next block with the table size update
  (RFC 7541 section 4.2), and one that does not gets that error. Nothing changes with the default value.
- **The extended CONNECT of a WebSocket has no `Sec-WebSocket-Key` in its request** (RFC 8441 section 5: a stream
  has none). The request that `on_upgrade ()` gets still has the method GET and the `Upgrade` and `Connection`
  headers of an upgrade. The data that a client sends before the WebSocket of its stream started (while its
  `on_open ()` runs) waits up to the window of a stream, and that window goes back when the WebSocket takes the data:
  before, up to `Http2Settings::max_request_size` waited.
- **The time of a request of HTTP/2 starts with its stream,** in its line of the log and in the stats of its route:
  it has the time that its body took to arrive and the one that the request waited for a thread. Before, it started
  when its thread took the request, already whole.
- **A request of HTTP/2 whose method is not one that cerver knows is answered with 400,** like before, and the
  version that its handler can ask for is 2: nothing in a request of a stream says HTTP/1.1 anymore.
- **New: the body of a request read by pieces.** `http_endpoint_set_body_streaming ()` and
  `http_group_set_body_streaming ()` (`HTTP_ROUTE_SETTING_BODY_STREAMING`, `body_streaming` in the settings of a
  route, that grow), `http_request_body_read ()` and `http_request_body_is_streaming ()`. The handler of such an
  endpoint runs when the headers of the request are complete and reads the body while it arrives; in HTTP/2 the
  window of its stream goes back to its client with what the handler reads. The max body size of the endpoint is
  the limit of what it reads (`EFBIG`), and a handler that returns without an answer after an error of the body is
  answered by cerver (413, 400 or 408). In HTTP/1.1 it needs a cerver whose connections have a thread
  (`CERVER_HANDLER_TYPE_THREADS`): in an event loop the setting is ignored and the request keeps its body, and
  `http_request_body_is_streaming ()` says which one it is. A handler of HTTP/1.1 that answers before it read the
  body to its end closes its connection after the response, that says it (`Connection: close`), whatever the
  response is (a 304, a 204, one that the handler compiled): the bytes of a body that was not read are never the
  next request of the connection. The time of a request is the one of each read: a body has no total time, and a
  slow client keeps its handler for as long as it sends (see the warning of `http_endpoint_set_body_streaming ()`).
  A cerver that stops gives such a handler the time of its drain (`cerver_set_drain_timeout ()`) to get its body:
  once it is over, the read fails with `ECANCELED` in a quarter of a second, and the cerver does not wait for the
  time of a request. Over HTTP/2, a request with `Expect: 100-continue` to such an endpoint gets its interim `100`
  response.
- **New: the trailers of a request reach its handler,** `http_request_get_trailer ()` and
  `http_request_get_trailers_count ()`, in both protocols (the fields after the last chunk of a chunked body, and
  the header block that ends a stream). Before they were checked and dropped. Trailers that do not fit in a list
  of headers (2^14 bytes, 256 fields) are dropped whole.
- **New:** `http_request_get_protocol_version ()` with `HttpProtocolVersion`, and `http_request_get_scheme ()`.
- **`HttpReceive` and `HttpRequest` grow:** `HttpReceive::message` (`HttpReceiveMessage`), `detached_next`,
  `trailers`, `trailers_dropped`, `body_streaming`, `body_error` and `source` (`HttpReceiveSource`);
  `HttpRequest::version`, `scheme`, `trailers` and `receive`; and `HttpCerver::drain_expired`, that only cerver
  writes. `HttpRouteSettings` has `body_streaming`, so `HttpEndpoint` and `HttpGroup`, that have one, grow too, and
  the fields after it move. Code that is built with the headers of the 2.1b-30 and reads their fields has to be built
  again.

## 2.1b-30 (from 2.1b-29)

The listeners of the Release 1.9.6 with their own TLS, and what a web cerver needs to only serve https. Nothing
changes for a cerver with one port: a listener uses the TLS of its cerver by default. What changes for code of the
2.1b-29:

- **New, from the Release 1.9.6:** a cerver listens in more than one address and port with `cerver_listener_add ()`,
  `cerver_get_n_listeners ()`, `cerver_listener_get_port ()`, `cerver_listener_get_accepted ()` and
  `connection_get_listener ()`; the port of the cerver is `CERVER_LISTENER_MAIN`. `thpool_drain_until ()` drains a
  thpool until a deadline.
- **New:** `cerver_listener_set_tls ()` (the listener has its own certificates, mTLS, reload and stats),
  `cerver_listener_disable_tls ()`, `cerver_listener_has_tls ()`, `cerver_listener_tls_get_stats ()`,
  `cerver_listener_tls_set_reload_signal ()` and `cerver_listener_tls_set_reload_watch ()`, for a TCP cerver of any
  type. A session of a listener with its own TLS is never resumed in another one, also with the same ticket keys.
- **`cerver_tls_reload ()` also reloads the TLS of the listeners** and returns 1 when one of them failed: the ones
  that were right use their new certificates. `cerver_set_tls ()`, `cerver_has_tls ()` and `cerver_tls_get_stats ()`
  are still only about the TLS of the cerver.
- `TlsStats.reloads` counts a reload when it ends, not when it starts: once it changed, the files can be replaced.
- **A client with TLS only looks for the name of its cerver in the alternative names of the certificate**
  (`subjectAltName`), never in the common name of its subject (RFC 9525). A certificate without alternative names,
  like an old one of an internal authority, does not verify anymore: make it again with its names.
- **A cerver that verifies its clients only resumes the sessions of one that asks the same of them**: the same mode
  and the same authorities, also when they share the keys of their tickets, and after a reload that changes the
  authorities. The first connection of each client after the update makes its complete handshake.
- **The files of the folder of authorities of `tls_settings_set_ca ()` are read when a cerver that verifies its clients
  starts and in each reload:** an authority that is added, changed or removed ends the sessions of before in the reload
  that follows. **A cerver that can not read the folder does not start anymore** (it started, and rejected the
  clients of those authorities): it logs `TLS - the authorities could not be read: <folder>`. A reload without it fails
  and keeps what the cerver had. A file of the folder that can not be read does not stop the start, and a cerver that
  does not ask for certificates does not read the folder. It is read twice in each start and in each reload, to see
  if it changed while the certificates loaded: each time 300 files take around 3 ms, and 10000 around 0.2 s.
- **A cerver without early data skips the one that a client sends** with a ticket that let it, and its handshake goes on.
  From the 2.1b-22 to the 2.1b-29 that handshake failed: the ticket could be of the same cerver before a restart or a
  reload, or of another one. With those versions do not turn early data off while there are live tickets that let it.
- An OCSP answer that passed its next update is not stapled anymore, the client asks the responder by itself.
- `cerver_tls_reload ()` from many threads at once is safe, the reloads run one after the other: before, one could use
  the certificates that another one had released.
- The errors of a key in a store write its URI without its query, that can have the PIN.
- **A cerver with its keys in a PKCS#11 token does not crash anymore when its process ends:** with SoftHSM it could end
  with a SIGSEGV after `main ()`, from the 2.1b-22 to the 2.1b-29, because OpenSSL closed the sessions of the token
  after its module had ended. The provider of a key store is now loaded in a library context of cerver, that reads the
  configuration file of OpenSSL (`openssl.cnf`) and stays until the process ends. One that can not be loaded there is
  still taken from the global one with a warning in the log, like the ones of `OSSL_PROVIDER_add_builtin ()`. Only
  `providers` (the path of the module and its PIN), `alg_section` and `random` of that file are used there: a token that
  needs another module of it, like `engines` or `oid_section`, does not have it in that context, and the names are
  exact (not `providers.1`). An application that loads a token by itself in the global one has to end it on its own.
- The keys of a token also work with OpenSSL 3.0 and an old `pkcs11-provider` (0.3, the one of Ubuntu 24.04): there no
  handshake ended.
- **The keys of the stores of a process are loaded and released one at a time:** many cervers that loaded theirs at once
  could be left without them, and with some versions of `pkcs11-provider` around one of each 100 reloads with traffic
  did not find its key and kept the previous certificates. A token that is slow to load a key makes the other loads wait,
  and also the connection that ends the last use of the previous certificates: with event loops, its loop waits.
- **The connections of HTTP/2 with threads have `TCP_NODELAY`:** a small response leaves right away. From the 2.1b-26 to
  the 2.1b-29 many of them at once in one connection waited for the acknowledgement of the client, around 40
  ms: 8 at once were 200 responses per second in the 2.1b-28, and they are 34100.
- **New:** `http_cerver_set_https_redirect ()`, a listener without TLS that answers 308 to https to every request but
  the health and the ready routes, and `http_cerver_set_hsts ()`, the `Strict-Transport-Security` of the responses
  that are sent over TLS. Both are off by default.
- **An event loop listens in every listener of its cerver**, with its own socket in each one when the cerver has more
  than one loop. The listeners share the backoff of a cerver without fds or at its limit of connections.
- **New:** `http_group_set_listener ()`, the routes of a group and of its subgroups are only served in one listener of
  the cerver, also over TLS and HTTP/2. In the others they do not exist: when no method of the path is served there, a
  param or a wildcard that also matches it is used, and without one the request is answered with 404, never with the
  catch all route (it does not count in `n_catch_all_requests`). A hidden method of a path that has others is a 405 with
  `http_cerver_set_method_not_allowed ()`. A listener that does not exist stops the start of the cerver.
  `http_tree_match_listener ()` matches the routes of one listener.
- **A GET or HEAD with a file extension that no static path has is answered like any other request to its path:** with
  `http_cerver_set_method_not_allowed ()`, a path that only has other methods is a 405, and with
  `HTTP_TRAILING_SLASH_REDIRECT` one that only matches without its trailing slash is a 308. Both were answered by the
  catch all route, only in a cerver with static paths.
- **The headers of each part of a multipart are limited by `http_cerver_set_max_header_size ()`**, like the ones of the
  request (64 KB by default): the names and the values of all of them, its filename included. A part above it is
  answered with 431, the count starts again in each part. The limit is always active, 0 sets the default.
- **New value:** `HTTP_RECEIVE_DISPATCH_NOT_FOUND` is 8 and `HTTP_RECEIVE_DISPATCH_MAX` moves to 9 (they are 6 and 7 in
  the 2.0b-83), and `HTTP_ROUTE_SETTING_LISTENER` is `1 << 12` (`1 << 10` there): a binding takes them from its headers.
- `Cerver`, `CerverListener`, `Connection`, `HttpCerver`, `HttpReceive`, `HttpRouteSettings`, `HttpEndpoint`, `HttpGroup`
  and `HttpRouteNode` grow: the code that uses them has to be compiled again.
- Up to 64 TLS of a process, of its cervers and of its listeners, can be reloaded with a signal; it was 16.
- **A connection with TLS that sends many records without data does not hold its event loop anymore**, also with some
  data between them: each read takes from its socket once, and the other connections and the deadlines of the loop have
  their turn before the next one. It affects the event loops from the 2.1b-23 to the 2.1b-29, and in a cerver that is
  not web, from the 2.1b-22 to the 2.1b-29, the threads that poll its clients with `CERVER_HANDLER_TYPE_POLL`, its
  connections on hold and its admins.
- **The deadlines of a request apply with TLS as they do without it** with `CERVER_HANDLER_TYPE_THREADS` and
  `CERVER_HANDLER_TYPE_POLL`, and the ones of a connection of HTTP/2 too: the bytes that bring no data to the request do
  not make its thread wait past `http_cerver_set_headers_timeout ()` or `http_cerver_set_request_timeout ()` anymore.
  The idle timeout of a request still starts again with any byte.
- **A connection with TLS whose peer does not read what TLS answers by itself (key updates, alerts) is closed** once more
  than 64 KB of those answers wait. The responses of the application do not count.
- **The drain has one deadline:** the event loops, the thpool, the named pools and the connection threads share the
  time of `cerver_set_drain_timeout ()`, and later the one of the grace (`CERVER_DRAIN_GRACE_TIMEOUT`). Each one of
  them had it complete, so `cerver_teardown ()` could take several times that time. A cerver whose stop needed more
  than its timeout has to set a longer one. The last 2 seconds of the timeout, or its half when that is shorter, are
  for the 503 of the requests that have not arrived complete.
- A request whose remote authentication is answered after the pool of its route was closed gets a 503 at once: with
  `CERVER_OVERLOAD_POLICY_WAIT` it waited for a place that never came, and it held the stop.

## 2.1b-29 (from 2.1b-28)

The warnings of what the 2.1 deprecates (`roadmap.md` §4.10) and what the 2.0b-82 changed outside of the multipart:
the content types, the video chunk of each cerver, the whitelist of a cerver for the CORS of a response and the
errors of OpenSSL of the keys. What changes for code of the 2.1b-28:

- **A web cerver logs a warning each time that it starts** (once, not once for each route) when it has routes of the
  first routes API (`http_route_create ()` registered with `http_cerver_route_register ()`), with their number, and
  when it handles its clients with `CERVER_HANDLER_TYPE_THREADS` without HTTP/2: the first routes API and the threads
  of a web cerver are deprecated in the 2.1, the routes go in groups and the clients in the event loops. Nothing else
  changes: both still work, and their removal is for a later 2.x. `http_route_create ()` and
  `http_cerver_route_register ()` are documented as deprecated, without the attribute.
- **New content types:** `HTTP_CONTENT_TYPE_MOV` (`video/quicktime`) and `HTTP_CONTENT_TYPE_MKV` (`video/x-matroska`),
  at the end of `HTTP_CONTENT_TYPE_MAP` (#374).
- **New:** `http_cerver_set_video_chunk_size ()` and `HttpCerver.video_chunk_size`, what a range of a video without an
  end sends, `HTTP_RESPONSE_VIDEO_CHUNK_SIZE` by default (#376). `HttpCerver` grows.
- **New:** `http_response_add_whitelist_cors_header_from_cerver ()`, with the whitelist of the cerver that is given;
  `http_response_add_whitelist_cors_header ()` and `http_response_add_whitelist_cors_header_from_origin ()` are
  deprecated (`DEPRECATED ()`, so their callers get a warning, an error with `-Werror`): they take the whitelist of
  the first HTTP cerver that is alive.
- **The producer of the responses is read with a lock** (`producer_lock`, like the 2.0b-79 of `http`): the two
  deprecated functions while they read its whitelist, and `http_response_compile ()`, `http_response_compile_header ()`
  and `http_response_create_and_send ()` without a request while they read its default headers. The first HTTP
  cerver that ends is not released while another thread reads it.
- **`jwt_key_create ()` releases the errors that OpenSSL leaves in the queue of the thread** when it reads a key, so an
  invalid key does not leave them in the thread that starts the cerver.
- **A cerver with TLS and `CERVER_HANDLER_TYPE_POLL`, or with TLS and authentication in any handler type, did not handle
  the first packet of a client** when it arrived together with the end of the handshake: the handshake took it from the
  socket, the `poll ()` never reported it, and the client waited until it sent something else. It was there since the
  2.1b-22. Now the packet stays in the socket.
- **pycerver nightly** keeps the 1.2b-15: the bindings of the new functions are for a later beta.

## 2.1b-28 (from 2.1b-27)

The second part of F9a: the WebSockets over the streams of HTTP/2 (RFC 8441) and the public client of HTTP requests,
with the core of the Release 1.9.5 and the parts of the multipart of the 2.0b-82. What changes for code of the
2.1b-27:

- **The SETTINGS of a cerver of HTTP/2 have SETTINGS_ENABLE_CONNECT_PROTOCOL = 1** (seven settings), and the extended
  CONNECT of a WebSocket (`:protocol websocket`) opens the WebSocket of its endpoint over its stream: its 101 is a
  200 without the end of the stream, its data are the frames of the WebSocket, and its end (or a reset) ends only its
  stream. Another CONNECT is still a 501; a CONNECT with pseudo-headers that are missing or forbidden resets its
  stream with PROTOCOL_ERROR instead of the 501.
- **The WebSockets of the streams run in the thread of their connection of HTTP/2**: their methods (on_open aside,
  that runs in the thread of the request) block the other streams of the connection while they run, and their timers
  have the tick of the connection (256 ms) as their resolution. A stream of a WebSocket counts against
  SETTINGS_MAX_CONCURRENT_STREAMS while it lives.
- **A header block larger than the list of the cerver is a 431 and the connection goes on**; only a block four times
  larger than the list and a frame ends the connection with ENHANCE_YOUR_CALM.
- **A request that waits for its turn in the queue of its connection longer than the request timeout is refused**
  with REFUSED_STREAM, so its client can send it again.
- **The bridge of HTTP/2 takes only what a request of HTTP/1.1 can carry** (found by its new fuzzer): a `:path` with
  a byte that is not visible ASCII, like the raw UTF-8 of `/caf\xC3\xA9`, is `HTTP2_BRIDGE_ERROR_TARGET` and resets
  its stream, its client sends it percent-encoded (`/caf%C3%A9`); a value of a header with a control byte other than
  the tab is `HTTP2_FIELDS_ERROR_VALUE`. The 2.1b-26 and the 2.1b-27 passed both to the request of HTTP/1.1.
- **The reader of the responses ends an interim response at its head**, also when it says a length or chunks, and
  rejects a status below 100: before, their bytes could go to the body of the final response. A header larger than
  `HTTP_HEADERS_BUFFER_MAX` is refused while it arrives, not at its end.
- **New:** the client of requests (`include/cerver/http/clients/client.h`: `HttpRequestClient`,
  `HttpRequestClientRequest`, `HttpRequestClientResponse`) with HTTP/1.1, HTTP/2 by ALPN or by prior knowledge, a pool
  of connections for each destination, timeouts and redirects; the parser of absolute urls (`http_url_parse ()`,
  `http_url_authority ()`, `HttpUrl`, `HTTP_URL_SCHEME_MAP`); the WebSocket of a client over HTTP/2
  (`http_web_socket_client_set_http2 ()`); `http2_request_writer_is_tunnel ()` and
  `http2_response_reader_set_tunnel ()` of the bridge.
- **The WebSocket client takes its url with `http_url_parse ()`**: a url with user information (`ws://user@host/`) is
  rejected.
- **The internal transport of a WebSocket has a ninth method** (`can_write`), and `http_web_socket_stream_set ()` takes
  its transport: code that used the internal headers is built again.
- **The core of the Release 1.9.5:** the files that a cerver or a client receives are opened only with names that do not
  exist (`O_EXCL`, another random number while the name exists), and the bytes that the sanitize of a filename
  removes are documented (its entry is in the `incompatibilities.md` of `core`).
- **The multipart of the 2.0b-82:** the headers, the values and the filenames of the parts grow in the arena of the
  request instead of their fixed buffers, the original filename is kept before its sanitize, the parameters of a part
  are split with their quoted strings, and the old sizes of the filenames and the values are deprecated.
- **The tests:** the protocol failure of a TLS 1.1 client is waited for in the stats instead of read once.
- **pycerver nightly 1.2b-15** takes the 2.1b-28.

## 2.1b-27 (from 2.1b-26)

The sync with the core of `core` that the 2.0b-81 takes: the Release 1.9.2, the 1.9.3 and the 1.9.4 (their entries
are in the `incompatibilities.md` of `core`), with the logs of the start of the 3.0b-14 of `labs`. Nothing of HTTP
changes. What changes for code of the 2.1b-26:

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
  `ThreadGroup` use the monotonic clock. `cerver_shutdown ()` does not log, so a signal handler can call it, and a
  start that fails logs the errno of its step.
- **A fd of a poll without its client or its connection is not read** (it crashed the cerver).
- **SHA-256 uses the SHA-2 instructions of ARMv8** when the processor has them, with the same hashes.
- **The build:** `RECYCLE=0` builds without the recycled objects, `test/headers.sh` compiles each installed header on
  its own, and `test/suppressions.txt` keeps six false positives of the analyzers.
- **pycerver nightly 1.2b-14** binds the new functions.

## 2.1b-26 (from 2.1b-25)

HTTP/2 in the threads of a cerver (RFC 9113 with HPACK, RFC 7541), written by cerver. A cerver only serves it when
`http_cerver_set_http2 ()` asks for it, so a cerver that does not call it answers the same bytes as before; what
changes for every application is the size of two public structures.

- **`HttpCerver` and `HttpReceive` are larger**: `HttpCerver::http2` (the settings and the stats of HTTP/2 of the
  cerver) and `HttpReceive::http2` (the stream that carries the request) are new fields at their end. Code that
  allocates them by itself or that was built against the headers of the 2.1b-25 must be built again
- **`Http2ResponseSink` and the other types of `cerver/http/http2/` are new**: the packages `http2`, `frame`,
  `stream`, `hpack`, `huffman`, `headers` and `bridge` export their methods (`http2_*`)
- **A cerver with CERVER_HANDLER_TYPE_EVENTS that was asked for HTTP/2 does not start**, and neither does a web cerver
  with TLS whose own ALPN (`tls_settings_set_alpn ()`) offers `h2` without `http_cerver_set_http2 ()`: before, that
  cerver chose `h2` in its handshake and then spoke HTTP/1.1 in the connection
- **A web cerver with TLS that serves HTTP/2 and has no ALPN of its own offers `h2,http/1.1`**, it offered
  `http/1.1`. One with an ALPN of its own keeps it as it is
- **A cerver without TLS that serves HTTP/2 looks at the first bytes of each new connection** before its first
  request (`MSG_PEEK`): one that starts with `PRI * HTTP/2.0` is a connection of HTTP/2, it was answered with 505.
  The connections of a cerver that does not serve HTTP/2 are read as before, and their preface is still a 505
- **The handler of a request of HTTP/2 sees a request of HTTP/1.1**: its stream is written as one (the `:authority`
  is its `Host`, its `cookie` fields are one header, a body without `content-length` is chunked), so the request
  is whole in memory before its handler runs, up to `Http2Settings::max_request_size` (a larger one is answered
  with 413), and its trailers are checked and not given to the handler. `http_receive_is_client_gone ()` and
  `http_receive_get_client_state ()` answer for the stream: its client is gone when it reset the stream or its
  connection ended
- **`http_response_stream_end_with_trailers ()` is new** (`cerver/http/responses/stream.h`): the trailers of a
  streamed response, after the last chunk in HTTP/1.1 and as the header block that ends the stream in HTTP/2

## 2.1b-25 (from 2.1b-24)

The core of the 1.9.1 of `core`, the fixes of HTTP of the 2.0b-78 and the backlog of the 2.1b-22 to the 2.1b-24. The
ABI, the exported symbols and the wire do not change, but a type has another name, some functions return another
value, some requests are answered in another way and some responses send other headers.

- **`RequestMethod` is now `HttpRequestMethod`** (`cerver/http/requests/method.h`): the type of the method of a
  request, of a route and of a remote authentication. Its values (`REQUEST_METHOD_GET`, ...), its table
  `REQUEST_METHOD_MAP` and its functions keep their names, so only the code that names the type changes

- **`client_connect_to_cerver ()` returns 1 when the info of the cerver can not be read** (the cerver closes the
  connection or sends CLOSE_CONNECTION first). It returned 0 after the read had ended the connection and freed it.
  Now the connection is only closed, stays registered to the client and CLIENT_EVENT_CONNECTION_FAILED is triggered.
  `client_request_to_cerver ()` and `client_request_to_cerver_async ()` keep the connection in the same way when its
  response can not be read (the 1.9.1)
- **Each HTTP cerver of a process sends its own default headers** (`http_cerver_add_responses_header ()`) in the
  responses that are compiled when they are sent: `http_response_send ()` of a response that was not compiled,
  `http_response_create_and_send ()`, the streams, the files, the videos and the admin routes. Every cerver sent the
  ones of the first HTTP cerver that started. `http_response_add_whitelist_cors_header_from_request ()` takes the
  whitelist of the cerver of the request. A response that the application compiles before it is sent
  (`http_response_compile ()`, the `http_response_json_*` responses) still takes the ones of the first HTTP cerver
  that is alive (a `@warning` in `response.h`)
- **Every HTTP/1.x is served**: a request with a minor version above 1 (`HTTP/1.2`) is handled as HTTP/1.1
  (RFC 9112 section 2.3), it was answered with 400. `HTTP/0.9` and `HTTP/2.0` are still a 505 and any other version a
  400, and `HTTP_PARSER_LENIENT_VERSION` still serves any of them. The parser of a receive always has its lenient
  flag of the version: the receive decides
- **The file stats of a route only count the files** of a multipart request: a value, or a file input without a file,
  was counted in `min_file_size`, `max_file_size` and `sum_file_size` (the smallest file of every form with a value)
- **The uptime of `/cerver/info` and of `cerver_uptime_seconds` is computed for each response**: they do not write the
  `uptime` of the `CerverInfo` anymore, which the threads wrote at the same time without a lock
- `n_limited_requests` and `n_timeout_requests` of `HttpCerver` are counted with atomics like every other counter
  (they were counted under the mutex of the cerver and read without it)
- **A thread keeps its connection to the service of a remote authentication** (`http_auth_request ()` that is
  answered inside the call, with `CURL=1`): its requests reuse it, each one opened a connection of its own. The
  handle of a thread is released when the thread ends
- **With kTLS and an event loop, the loop never waits for the socket to give the key to the kernel**: when the
  records of the handshake are not sent at once, that connection goes on without kTLS. The loop waited up to 256 ms

## 2.1b-24 (from 2.1b-23)

The remote authentication (F7 of `roadmap.md` §4.7): a custom authentication can ask another service by HTTP with
`http_auth_request ()` (`cerver/http/security/remote.h`). A cerver whose authentications do not call it behaves as
before; no public struct changes its size.

**The build**

- `CURL` of the `makefile` is now the switch of libcurl (`CURL=1`, 0 by default) and its flags are `CURLLIB`: a build
  that passed its own `CURL=-l curl` passes `CURLLIB` instead.
- With `CURL=1`, `libcerver.so` links libcurl: the images of cerver (every `Dockerfile`) and the CI build with it, so
  an image that runs them needs the runtime of libcurl (`libcurl4-openssl-dev` in the images of cerver).
- Without `CURL=1`, `http_auth_request ()` exists and returns 1: an authentication that calls it rejects its
  requests.

**The authentication handler**

- A handler of `HTTP_ROUTE_AUTH_TYPE_CUSTOM` can return `HTTP_AUTHENTICATION_PENDING` (2), what
  `http_auth_request ()` returns with an event loop; any other value that is not 0 is still a failure (401). A
  handler that returned 2 before this version without calling `http_auth_request ()` is still a failure.
- With an event loop, the request of an authentication before the body or of a request without one waits in the loop
  without a thread, and its `on_response ()` runs in a thread of the pool of the endpoint, maybe another one than the
  thread of the authentication.

## 2.1b-23 (from 2.1b-22)

TLS in the event loop (F8b of `roadmap.md` §4.8.9): a web cerver with `CERVER_HANDLER_TYPE_EVENTS` can use TLS. A
cerver without TLS, and one with TLS and threads, behave as before; no public struct changes its size.

**A cerver with an event loop and TLS**

- `cerver_set_tls ()` takes its settings and returns 0 (it returned 1 and the cerver had no TLS), and
  `cerver_start ()` starts it.
- The loop runs each handshake without a thread: a client that is slow or silent in its handshake only holds its
  place in the poller until the deadline of the handshake (`tls_settings_set_handshake_timeout_milliseconds ()`,
  2^13 ms), counted as `TLS_FAILURE_TIMEOUT`. The clock of the first request (its headers and request timeouts)
  starts when the handshake ends.
- At its limit of connections the cerver stops accepting, as without TLS: `TLS_FAILURE_REJECTED` only counts the
  connections that a full cerver with threads closes.
- The loop sends the `close_notify` of a connection that it closes without waiting for its socket: a socket that
  does not take it now (or, with kTLS, one with records that still wait) is closed without it. A handler in the pool
  and a cerver with threads still wait for it up to 2^8 ms.

**HTTP**

- `HttpRouteSettings.client_certificate` starts as `HTTP_CLIENT_CERTIFICATE_NONE` in every group and endpoint: in the
  2.1b-22 it was not initialized, and an endpoint could answer 403 at random to a request without a certificate
  (most often the upgrade of a WebSocket).

## 2.1b-22 (from 2.1b-21)

TLS over threads and in the clients (F8a of `roadmap.md` §4.8): every TCP cerver (`CUSTOM`, `GAME`, `WEB`, `FILES`,
`BALANCER`) and every client (TCP, `wss://`, the balancer towards its services) can use TLS 1.2 and 1.3 through the
provider of the cryptography (OpenSSL 3). A cerver or a client without TLS behaves as before; the structs below change
their size, so a binary built with the 2.1b-21 is built again.

**The structs**

- `Socket` has `tls`, `Cerver` has `tls`, `Client` has `tls` and `HttpRequest` has `tls` (an `HttpRequestTls` after
  its `method`); `HttpRouteSettings` has `client_certificate` and `HttpWebSocketSettings` has `loop_callbacks`.
- The tables of the X-macros have new rows: `HTTP_STATUS_TOO_EARLY` (425), `HTTP_ROUTE_AUTH_TYPE_CERTIFICATE` (3) and
  `HTTP_WEB_SOCKET_ERROR_TLS` (9), and a code that switches over them without a `default` gets a warning.

**A cerver with TLS**

- `cerver_set_tls ()` takes its `TlsSettings` (also when it fails, a cerver with `CERVER_HANDLER_TYPE_EVENTS` can not
  have TLS until F8b). `cerver_start ()` reads and validates the certificates and the keys, and it fails with a
  certificate that expired or is not valid yet, a key that does not match, a chain out of order, a name in two
  certificates, a cipher or a group that is not known.
- It only listens TLS on its port: a plain client is closed when the deadline of its handshake ends (2^13 ms).
- **A cerver that is not a web one runs each handshake in the pool of its TLS** (`tls_settings_set_handshake_threads ()`,
  2^2 threads), and its info packet, `CERVER_EVENT_CLIENT_CONNECTED` and the registration of the connection come after
  it, in that thread instead of the one that accepts.
- **A web cerver runs the handshake in the thread of its thpool that receives**, and when it is full a connection is
  closed without its handshake (instead of its 503) and counted as `TLS_FAILURE_REJECTED`.
- The close of a socket with TLS sends its `close_notify` first and waits for it up to 2^8 ms; a cerver that closes a
  connection after its response sends it before its `shutdown (SHUT_WR)`.
- With a reload signal (`cerver_tls_set_reload_signal ()`) the threads that cerver creates block that signal too, and
  cerver sets its handler with `sigaction ()`.

**HTTP**

- An endpoint or a group with `HTTP_CLIENT_CERTIFICATE_REQUIRED` answers 403 to a request without a certificate that
  verified; `HTTP_ROUTE_AUTH_TYPE_CERTIFICATE` answers 401 without one.
- With early data (`tls_settings_set_early_data ()`, off by default) a request of the early data that is not a GET, a
  HEAD or an OPTIONS without a body is answered with 425.
- The `100 Continue` of a request that a thread reads goes through `socket_send_buffer ()` (a send that waits with
  `poll ()` until the send timeout) instead of a blocking `send ()`.

**WebSocket**

- `http_web_socket_client_set_url ()` takes `wss://` (it returned 1), on 443 without a port, and the client connects
  with TLS: with the settings of `http_web_socket_client_set_tls ()` or the default ones (the store of the system). A
  handshake that fails is `HTTP_WEB_SOCKET_ERROR_TLS`.
- With TLS the queue of a connection counts the encrypted bytes that the socket did not take: its limit, its
  backpressure and `http_web_socket_get_buffered_size ()` see them.

**The clients**

- `client_set_tls ()`: every TCP connection of the client runs its handshake in `connection_connect ()`, and a
  handshake that fails fails the connect. The certificate of the cerver is always verified (the store of the system or
  `tls_settings_set_ca ()`), with the host of the connection (or `tls_settings_set_server_name ()`) in its SAN.

## 2.1b-21 (from 2.1b-20)

The WebSocket connections over the event loop (F6b of `roadmap.md` §4.6), their bounded queue and the API of the
backlog §31.2. The renames are direct, without aliases: code that uses the old names does not compile, and every
struct of the WebSocket connections and of the parser changes its size (a binary built with the 2.1b-20 is built
again).

**The connections and their queue (F6b, A5)**

- **With `CERVER_HANDLER_TYPE_EVENTS` a connection has no thread of its own:** its loop reads and parses its frames,
  answers its pongs and its closing handshake, and writes its queue; its methods run in a job of the pool of its
  endpoint, one job at a time for each connection and in order (the loop does not read it while one runs). A method
  that blocks holds a thread of the pool, not of the connection. With `CERVER_HANDLER_TYPE_THREADS` each connection
  keeps its thread
- **A send never waits:** it takes the frame in the queue of its connection (or writes it at once when nothing waits
  before it) and the owner of the connection writes the rest. The sends return `HttpWebSocketSendResult` (they
  returned `u8`, 0 when it was sent): `HTTP_WEB_SOCKET_SEND_QUEUED` and `BACKPRESSURE` are taken, `DROPPED`,
  `CLOSED` and `FAILED` are not; `http_web_socket_send_result_is_taken ()` says which. This is the result of
  `http_web_socket_send ()`, `_send_text ()`, `_send_binary ()`, `_send_begin ()`, `_send_write ()`, `_send_end ()`
  and `http_web_socket_client_send ()`, `_send_text ()`, `_send_binary ()`; a code that checks `!send (...)` sees
  `BACKPRESSURE` (1) as a failure
- **The queue is bounded:** 2^20 bytes by default (`HTTP_WEB_SOCKET_DEFAULT_MAX_QUEUE`), with
  `http_web_socket_settings_set_queue ()` (inherited from the groups) or `http_cerver_set_web_socket_queue ()`. A
  message that does not fit is dropped (`HTTP_WEB_SOCKET_OVERFLOW_DROP`, the default) or closes the connection with
  1008 (`HTTP_WEB_SOCKET_OVERFLOW_CLOSE`); a message larger than the queue fits only when the queue is empty; the
  control frames and the pieces of a stream are always taken. Over half of the queue a send returns
  `BACKPRESSURE`, and `on_drain ()` runs once the queue is empty again
- **`HttpWebSocketHandlers` has `on_drain` at its end:** a positional initializer of the 2.1b-20 still compiles (the
  field is NULL), but `-Wmissing-field-initializers` warns about it
- **The send timeout is the time that a queue can wait without writing a byte:** then the connection fails with 1006
  and `HTTP_WEB_SOCKET_ERROR_SEND` (a send waited up to it); it is the same in both models
- **The broadcast timeout is removed:** `http_cerver_set_web_socket_broadcast_timeout_milliseconds ()` and
  `HTTP_WEB_SOCKET_DEFAULT_BROADCAST_TIMEOUT`; a broadcast takes the message in the queue of each connection, with its
  policy and its compression, and returns the connections that took it
- **A connection is registered after its `on_open ()`** (S7): a broadcast, a count or a for each does not reach it
  while it runs (a broadcast of its own `on_open ()` reaches the others, not it); its own sends and its joins work,
  and its rooms reach it once it is registered
- **The ids are unique in the process** (A9), for the servers and the clients: a connection of a second cerver does
  not start again from 1
- **`HttpWebSocketStats` has `n_dropped`, `n_drains` and `n_queued_bytes`** after `n_slow`; the metrics
  `cerver_websocket_dropped_messages_total`, `cerver_websocket_drains_total` and `cerver_websocket_queued_bytes`, and
  `n_dropped`, `n_drains` and `queued_bytes` in the `websockets` of the admin stats
- **A connection that ended releases zlib, the buffer of its messages and its empty queue** after its `on_close ()`
  (W7 / S10), not with its last reference; `http_web_socket_is_compressed ()` still says what was negotiated

**The rooms and the broadcasts (A14)**

- **`HttpWebSocketTarget {room, endpoint, except}`** selects the connections of `http_cerver_web_socket_count ()`,
  `http_cerver_web_socket_broadcast ()` and `http_cerver_web_socket_for_each ()` (they took a room, and the broadcast
  the connection that does not receive it); NULL is every connection. **Removed:**
  `http_endpoint_web_socket_broadcast ()`, the target with its endpoint
- **The rooms are an index of the registry** without the limit of 16 rooms of 63 bytes: **removed**
  `HTTP_WEB_SOCKET_MAX_ROOMS` and `HTTP_WEB_SOCKET_ROOM_NAME_SIZE`; a broadcast to a room only goes through its
  members
- **`http_web_socket_join ()` returns `HttpWebSocketJoin`** (`HTTP_WEB_SOCKET_JOIN_MAP`: JOINED, ALREADY, INVALID,
  UNREGISTERED, FAILED; it returned 0 for both of the first ones); an empty name is INVALID
- **The rooms of a connection are kept while its `on_close ()` runs** and removed after it (they were removed before
  it); **new:** `http_web_socket_leave_all ()`, `http_web_socket_get_rooms ()`; `http_web_socket_in_room ()` takes a
  `const` connection
- **New:** `http_cerver_web_socket_get_with_id ()`, with a reference

**The settings as an object (A7, A13, A17)**

- **The settings of a WebSocket endpoint, group or client are set with `http_web_socket_settings_set_* ()`** on
  `http_endpoint_get_web_socket_settings ()`, `http_group_get_web_socket_settings ()` and
  `http_web_socket_client_get_settings ()`. **Removed:** `http_endpoint_set_web_socket_max_message ()`,
  `_protocols ()`, `_compression ()`, `_compression_options ()`, `_origin_check ()`, `_ping_milliseconds ()`,
  `_close_timeout_milliseconds ()`, `_send_timeout_milliseconds ()`, the same eight of `http_group_set_web_socket_*`,
  and `http_web_socket_client_set_protocols ()`, `_set_compression ()`, `_set_compression_options ()`,
  `_set_max_message ()`, `_set_ping_milliseconds ()`, `_set_close_timeout_milliseconds ()`,
  `_set_send_timeout_milliseconds ()`, `_set_timeouts_milliseconds ()`; **new:** the shortcut
  `http_web_socket_settings_enable_compression ()`
- **Renamed:** `http_endpoint_set_web_socket ()` → `http_endpoint_set_web_socket_handlers ()`,
  `http_group_set_web_socket ()` → `http_group_set_web_socket_handlers ()`
- **`origin_check` is `HttpWebSocketOriginCheck`** (`NONE`, `REQUIRED`, `IF_PRESENT`; it was a `bool`, true is
  `REQUIRED`): `IF_PRESENT` lets a request without an Origin through
- **The client:** `http_web_socket_client_set_data ()` takes the method that releases its data (it is released with
  the client or with the next data); the timeouts of the connect and of the handshake are set apart
  (`_set_connect_timeout_milliseconds ()`, `_set_handshake_timeout_milliseconds ()`);
  `http_web_socket_client_get_connections ()` → `http_web_socket_client_get_connections_count ()`; **new:**
  `http_web_socket_client_ping ()`, `http_web_socket_client_get_state ()`
- `HttpWebSocketSettings` has `max_queue` and `overflow`, and `HTTP_WEB_SOCKET_SETTING_QUEUE` marks them

**The names (A8, A18, A19, A21, A23)**

- **The strings of the enums are `*_to_string ()`:** `http_status_string ()`, `http_stage_string ()`,
  `http_abort_reason_string ()`, `http_client_state_string ()`, `http_header_string ()`,
  `http_range_type_string ()`, `http_trusted_proxies_string ()`, `http_parser_lenient_string ()`,
  `http_request_method_str ()` and `http_receive_status_str ()` are `*_to_string ()`; a value out of a table is
  "Undefined" in every one of them
- **The close codes are `HTTP_WEB_SOCKET_CLOSE_CODE_<name>`** of `HTTP_WEB_SOCKET_CLOSE_CODE_MAP` (they were
  `HTTP_WEB_SOCKET_CLOSE_<name>` of `HTTP_WEB_SOCKET_CLOSE_MAP`), and the size of the code of a close frame is
  `HTTP_WEB_SOCKET_CLOSE_FRAME_CODE_SIZE` (`HTTP_WEB_SOCKET_CLOSE_CODE_SIZE`)
- **The results of the receiver are `HTTP_WEB_SOCKET_RECEIVE_RESULT_<name>`** of
  `HTTP_WEB_SOCKET_RECEIVE_RESULT_MAP` (`HTTP_WEB_SOCKET_RECEIVE_<name>` of `HTTP_WEB_SOCKET_RECEIVE_MAP`)
- `http_web_socket_get_endpoint_data ()` → `http_web_socket_get_endpoint_custom_data ()`, that returns `const void *`
- **New:** `http_request_method_from_string ()`, `http_web_socket_role_to_string ()`,
  `http_web_socket_parser_state_to_string ()`, `http_web_socket_get_error ()`, `http_web_socket_get_buffered_size ()`,
  and the `_to_string ()` of each new map (`HttpWebSocketSendResult`, `HttpWebSocketOverflow`,
  `HttpWebSocketOriginCheck`, `HttpWebSocketJoin`, `HttpWebSocketInflateResult` and the result of the response of the
  client), with the `_description ()` of the overflow, the origin check and the join;
  `HTTP_WEB_SOCKET_REJECTIONS` is counted from its table

**The protocol (A20, W4, W11)**

- **A close without a payload:** `http_web_socket_close ()` takes `HTTP_WEB_SOCKET_CLOSE_WITHOUT_CODE` (0) without a
  reason, and returns the result of its send (1 when a close was already sent)
- **A peer that asks for a window of 2^8 is accepted** (W11): the server answers `server_max_window_bits=8` and the
  client takes `client_max_window_bits=8` (they were declined), and cerver compresses for it with 2^9, whose
  distances fit in 2^8
- **`http_web_socket_deflate_decompress ()` returns `HttpWebSocketInflateResult`** (`HTTP_WEB_SOCKET_INFLATE_MAP`:
  DONE, INVALID, STOPPED, FAILED; they were three defines with the same values and 0): after a stop it keeps what is
  left and gives it in the next call (W4), so a receiver that is stopped inside a compressed message loses nothing
  and gets the last piece of it; `HttpWebSocketDeflate` and `HttpWebSocketReceiver` have new fields

**The parser (A22 / V6)**

- **llhttp is not installed anymore:** `include/cerver/http/parser/api.h`, `helpers.h` and `llhttp.h` are in `src/`;
  `HttpReceive` keeps the parser and its settings in `HttpParserState` and `HttpParserSettings`, opaque bytes of a
  fixed size. `include/cerver/http/parser/parser.h` has `HTTP_PARSER_LENIENT_MAP` with the values of llhttp,
  `HttpParserLenient`, `HTTP_PARSER_LENIENT_ALL` and their strings; `HTTP_RECEIVE_PARSER_STOP` is internal; **new:**
  `http_cerver_get_parser_lenient ()`

## 2.1b-20 (from 2.1b-19)

The sync with the Release 1.9 of `core` and the 2.0b-77 of `http`: the wire only adds a header, but some structs grow
(a binary that allocates them itself is built again) and some functions change what they do.

- **A send that times out ends its connection:** a send to a peer that does not read in all its send timeout (or the
  deadline of an HTTP response) leaves it with a part of what was sent, so its socket is shut down: the thread that
  receives the connection ends it, and the next sends fail at once (EPIPE) instead of waiting each one for its own
  timeout. **New:** `socket_end_on_send_timeout ()` (`CERVER_PRIVATE`)
- **A response without its length says `Connection: close`:** its body ends with the close of the connection, that
  was already closed after it; now the response announces it (`keep_alive` of its `HttpReceive` is false)
- **The events and errors of a client share their arguments** like the ones of the cerver: `ClientEvent` and
  `ClientEventData` have `shared_args` and `shared_response` at their end, `ClientError` and `ClientErrorData` have
  `shared_args`; an event or an error that is replaced or unregistered while a trigger still runs keeps its arguments
  (and its response) until that trigger releases its data
- **`files_create_dir ()` of a directory that exists returns 0** (it returned 1); `file_n_read ()` sets `n_read` (it
  added to it) and takes a NULL one; `file_receive_actual ()` removes a file that fails after it was opened; a BMP is
  found by its bytes
- **The JSON rejects a NUL byte after a number or a literal:** `[1\0, 2]` and `{"a": 1\0}` were read as `[1, 2]` and
  `{"a": 1}`
- **`http_cerver_static_path_add ()` returns NULL** when its path, its characters or its place in the list can not
  be allocated (it returned a static path with a NULL path, that was dereferenced when it was resolved, or one that
  was not in the list)

## 2.1b-19 (from 2.1b-18)

The whole form of keep-alive (F4b of `roadmap.md` §4.4b) and the backlog of performance and of tests. Some structs
change their fields (a binary built with the 2.1b-18 is built again), and two fields of a request are not set when
it is parsed anymore.

**Keep-alive**

- **The threads of the pools read the next request of an idle connection:** with `CERVER_HANDLER_TYPE_EVENTS` and
  connections that are kept (the default), the threads of each pool wait for the sockets of the idle connections
  whose last request was of the pool when the queue of the pool is empty, and the one that gets a socket reads,
  parses and handles its request without the event loop. The loop reads it when no thread of its pool waits (in its
  idle check, every 2^8 ms at most), when requests of that pool wait in the loop or when the loop rejects them, so a
  request still waits for a place and is refused like any other. `http_cerver_set_keep_alive_pool_read (false)`
  gives back the reads of the 2.1b-18 (every request is read by its loop)
- **The authentication before the body of the next request of a kept connection runs in the thread that reads it**
  (or that follows its connection), when the request is of the pool of that thread: it went back to its loop, that
  gave it to the pool as another job
- **A thpool can wait on something else than its queue:** `Thpool` has `waiter`, `num_threads_waiting` and
  `waiter_wakes` at its end (`ThpoolWaiter`, `ThpoolWaited`, `thpool_set_waiter ()`,
  `thpool_get_num_threads_waiting ()`, `CERVER_PRIVATE`); a work of the waiter is counted in `total_jobs` and
  `completed_jobs` and in the run histogram, not in the wait one
- **The memory of a connection of an event loop is released with its loop:** one that its recycled connections do not
  keep (beyond 2^10) loses its arena and its buffers but keeps its struct, so a thread that still has its pointer
  reads that it is not idle
- `HttpCerver` has `keep_alive_pool_read` and `n_pool_read_requests` at its end; the metric
  `cerver_http_pool_read_requests_total` and `n_pool_read` in the `connections` of the admin stats count those
  requests

**HTTP**

- **The query params and the values of a form live in the arena of the request:** `HttpRequest::query_params` and
  `body_values` are NULL until `http_request_get_query_params ()` and `http_request_get_body_values ()` create them (a
  copy of each pair), so code that read the fields reads the getters; `http_request_query_params_get_value ()` and
  `http_request_body_get_value ()` read the pairs of the arena without allocating (`HttpRequest::query_pairs`,
  `n_query_pairs`, `body_pairs` and `n_body_pairs` at its end). A value of a form is parsed with the length of the
  body (it stopped at its first `'\0'`)
- `cerver_http_pool_parked_seconds{pool}`: the time that the requests of each pool waited in the event loops for a
  place (the struct of a pool has its histogram); `parked_microseconds` in the pools of the admin stats

**The event loops**

- **The pause of the accept is 2^4 ms** (`EVENT_LOOP_ACCEPT_BACKOFF`): without fds or at the limit of connections a
  loop waits that time in its poller, not a tick of its timers (2^8 ms); `EventLoop` has `accept_resume` instead of
  `accept_timer`
- `EventSource` has `poller`: modify and remove act where the source is registered, whatever poller is named

**The tests**

- The macros `test_check_ptr_eq`, `_ptr_ne`, `_unsigned_ne`, `_unsigned_gt`, `_int_ne` and `_int_gt` of `test/test.h`
  put their arguments in parentheses
- The send timeout of `test/http/disconnect.c` scales with `test_time_scale ()`
- The routing test of the balancer (`test/load/routing.c`) waits for the counter of the packets that it sent, that the
  balancer adds after its send returns (under valgrind the client had the last echo first)

## 2.1b-18 (from 2.1b-17)

The fixes of the audit of the code that the other lines made: the core of the 1.9b-2 (`core`), the HTTP of the
2.0b-75 (`http`) and the owner of a stream of WebSocket of the 3.0b-4 (`labs`). The wire of HTTP changes for the
videos (RFC 9110), some structs change their fields (a binary built with the 2.1b-17 is built again) and some
functions change what they do.

**The event loops**

- **The stop has one pipe:** `Cerver` has `stop_pipe[2]` instead of `stop_mutex`, `stop_cond` and the eventfd
  `stop_fd`; the stop writes a byte in it (async-signal-safe, it never takes a lock), the sleeps of the cerver poll
  it, and with `CERVER_HANDLER_TYPE_EVENTS` the thread in `cerver_start ()` waits on it too. A cerver whose pipe could
  not be created does not start its event loops
- **`make DEFINES="…"` keeps the provider of the cryptography:** the `-D CERVER_CRYPTO_OPENSSL` of `CRYPTO=openssl` is
  added with `override`, so a `DEFINES` from the command line (like the one of `Dockerfile.nightly`) does not lose it
  (it stopped with the `#error` of the provider)

**HTTP and WebSocket**

- **The videos follow RFC 9110:** `http_response_handle_video ()` answers a request without a Range (or with an
  invalid one, like `bytes=9-1`) with 200 and the whole video (it answered 206 with an end of -1), the last byte of
  `bytes=N-M` is included (it sent one byte less) and a range never goes after the end of the video, and a range that
  starts after its end gets 416 with a Content-Range of the size of the video (it got a 206)
- **A stream of WebSocket belongs to the thread that began it:** `http_web_socket_send_write ()` and
  `http_web_socket_send_end ()` from another thread return 1 and the stream goes on (the end unlocked the mutex of
  the owner)
- `http_endpoint_set_custom_data ()` and `http_group_set_custom_data ()` delete the custom data that they replace,
  when it is another pointer
- `http_response_get ()` is NULL without an HTTP cerver (it crashed), and `http_response_return ()` and
  `http_cerver_auth_jwt_delete ()` release what the pool does not take (they lost it); `http_response_compile ()`
  of a response without its header copies only its data
- `http_request_set_dirname ()` keeps a directory of `REQUEST_DIRNAME_SIZE - 1` characters whole (it cut its last
  one)
- The timeouts of the HTTP cerver do not warn when they are not a power of 2 (a request timeout of 300 s warned)
- A pair of a query or an attribute of a multipart header without memory is not added (they wrote in NULL)
- `thirdparty.md` has multipart-parser-c (MIT), the base of the parser of `http/requests/multipart.c`

**The core (the 1.9b-2 of `core`)**

- **The structs change:** `Cerver` has no `auth_packet` (it was not used); `CerverStats` has `threshold_start`;
  `JobQueue` has `requests` instead of `waiting`, `requested_id` and `requested_job` (each thread in
  `job_queue_request ()` has its own request); `CerverEvent`, `CerverEventData`, `CerverErrorEvent` and
  `CerverErrorEventData` have `shared_args` at their end
- **The admins have their limits:** `admin_cerver_register_admin ()` rejects an admin beyond `max_admins` or a client
  with more than `max_admin_connections`, and **the default `ADMIN_CERVER_DEFAULT_MAX_ADMINS` is 1**: a second admin
  is rejected unless `admin_cerver_set_max_admins ()` raises the limit (0 is no limit). The admin cerver checks the
  packets of its admins with its own `admin_cerver_set_check_packets ()`, not with the one of the cerver
- **Replacing frees:** `cerver_set_app_handlers ()`, `cerver_set_custom_handler ()`, the ones of the admin and of the
  client and `connection_set_received_data ()` delete the handler (or the data) that they replace, when it is another
  pointer; a program that kept the old one to delete it later deletes it twice
- **The upload without an uploads path is rejected:** a files cerver without `file_cerver_set_uploads_path ()` sends
  `CERVER_ERROR_SEND_FILE` and ends the connection (it read the bytes of the file as packets)
- `client_unregister_connections_from_cerver_poll ()` does not drop the client, the caller does; `client_request_to_cerver ()`
  returns the result of the response (it always returned 0 after the send); `file_send ()` and `client_file_send ()`
  take a name without a `/` (they rejected it)
- **`str_set ()` grows** a string of `str_new ()` / `str_create ()` (it did nothing without a max len); `str_split ()`
  of a string without the delimiter gives 1 token, the whole string (it gave none)
- **`config.h` needs `_GNU_SOURCE`:** it does not define the `__USE_*` of glibc; a program built without
  `-D _GNU_SOURCE` stops with an `#error` that says so, even when it includes cerver first; g++ defines it, gcc and
  clang do not
- The text of `RECEIVE_ERROR_TIMEOUT` is `"Timeout"` (it was `"Timeoout"`)
- **What fails without memory returns NULL:** `handler_create ()` without its job queue, `game_score_create ()` without
  its table or its types, `dlist_init ()` and `avl_init ()` without their mutex, `packet_create ()` without the copy
  of its data (it returned the packet empty); `bsem_init ()` leaves the semaphore without its mutex and its
  condition, and its post and its wait do nothing; a cerver, an admin cerver or a client without the lock of its
  handlers does not start them
- **What fails without memory keeps what it had:** `str_copy ()`, `str_n_copy ()`, `str_replace_with ()` (it left
  the String empty) and `str_n_replace_with ()` keep their characters, `packet_append_data ()` keeps the data of the
  packet (it lost it)
- `str_compare ()`, `str_comparator ()`, `str_copy ()` and `str_remove_char ()` take a String with NULL characters;
  `worker_get_state ()`, the setters of a worker and `worker_push_job*` () take a NULL worker
- `abs_int (INT_MIN)` is `INT_MAX`, `itoa ()` writes the digits of `INT_MIN`, `random_int_in_range ()` takes any two
  limits; `c_string_split ()` of a string of only delimiters returns NULL with 0 tokens (it returned an array with a
  NULL token)
- `admin_remove_connection_with_sock_fd ()` only removes the only connection of an admin when it has the socket (it
  removed it with any socket)
- `CerverStats::threshold_time` and `unique_clients` work: every `threshold_time` seconds the counters that grow are
  reset; `GameCerverStats::lobbys_created` and the stats of the admin cerver are written with `__atomic`
- **New:** `c_string_copy_bounded ()`, `dlist_get_apply ()`, `htab_get_apply ()`, `avl_get_node_data_apply ()`,
  `lobby_get_reference ()`, `lobby_search_with_id_reference ()`, `timer_get_gmt_time_r ()` and
  `timer_get_local_time_r ()`
- **Deprecated** (with `DEPRECATED ()`, they go away in the 3.0): `cerver_set_sockets_pool_init ()`,
  `game_set_player_comparator ()`, `lobby_stats_set_threshold_time ()`, `lobby_get ()` and `lobby_search_with_id ()`
  (they return a lobby without a reference), `timer_get_gmt_time ()` and `timer_get_local_time ()` (not reentrant);
  the docs mark the `threshold_time` of the connections, the admins and the lobbies, `CONNECTION_DEFAULT_BAD_PACKETS`,
  the `SERVICE_*` and `GAME_DEFAULT_*` macros and `ClientEvent::request_type`

## 2.1b-17 (from 2.1b-16)

Named pools, and the health and ready routes (F5 of `roadmap.md` §4.5). Nothing changes for a cerver that does not
create a pool nor sets one of the routes: every request runs in its thpool like before.

- **The structs are bigger, and some fields moved:** `HttpRouteSettings` has `pool_name` and `pool` before its
  middlewares, so `middlewares` and `web_socket` moved in it, and with them the fields of `HttpEndpoint` after its
  `settings` and the ones of `HttpGroup` after its own. `HttpCerver` ends with `pools`, `n_pools`, `pools_started`,
  `health_route`, `ready_route`, `n_health_requests`, `n_ready_requests`, `n_not_ready_requests`,
  `connection_requests`, `n_connection_requests`, `uploads_write_microseconds`, `uploads_write_bytes`,
  `keep_alive_follow` and `n_followed_requests`, `Thpool` with `queue_awaited`, and
  `HttpRoute` with `pool_name`. Everything that includes these headers has to be built again
- **`HttpReceiveDispatch` has two more values,** `HTTP_RECEIVE_DISPATCH_HEALTH` (6) and
  `HTTP_RECEIVE_DISPATCH_READY` (7), and `HTTP_RECEIVE_DISPATCH_MAX` is 8: a `switch` over it has two more cases,
  both without an endpoint (`HttpReceive::endpoint` is NULL)
- **The API:** `cerver/http/core/pool.h` (in the umbrella `cerver/http/http.h`) with `HttpPool`,
  `HTTP_POOL_DEFAULT_NAME`, `http_cerver_pool_create ()`, `http_cerver_pool_get_with_name ()`,
  `http_pool_get_name ()`, `http_pool_set_queue_size ()`, `http_pool_set_overload_policy ()`,
  `http_pool_set_wait_timeout ()`, `http_cerver_set_health_route ()`, `http_cerver_set_ready_route ()` and
  `http_cerver_is_ready ()`; `HTTP_ROUTE_SETTING_POOL`, `HTTP_POOL_NAME_SIZE`, `HTTP_CERVER_POOLS_SIZE`,
  `http_group_set_pool ()`, `http_endpoint_set_pool ()` and `http_route_set_pool ()`;
  `http_cerver_set_keep_alive_follow ()` with `HTTP_CERVER_DEFAULT_KEEP_ALIVE_FOLLOW` (0) and
  `HTTP_CERVER_KEEP_ALIVE_FOLLOW_SHORT`, `HTTP_CERVER_CONNECTION_REQUESTS_BUCKETS`, and `thpool_has_queued ()`
- **A thread that follows its connection is off by default,** nothing changes without
  `http_cerver_set_keep_alive_follow ()`. With it, a thread of a pool reads and parses the next request of the
  connection whose request it just answered: a handler can run for several requests of a connection in a row in
  the same thread, without its event loop between them; and that thread uses its processor while it looks for
  the request (at most the time that was set, and never while another request waits for a thread of its pool)
- **A route with a pool that the cerver does not have stops the cerver when it starts,** like any other error of
  its routes: the pools are created before the routes are compiled, and before `cerver_start ()`
- **The pools only start with `CERVER_HANDLER_TYPE_EVENTS`.** With `THREADS` or `POLL` a cerver logs a warning,
  starts no named pool and handles every request with the thread of its connection, like before: a route keeps the
  name of its pool, and it only isolates its handlers when the cerver has event loops
- **A path that is set as the health or the ready route is answered by cerver** for GET and HEAD, before the routes
  tree: an endpoint with the same path and method is not reached, its middlewares and its authentication do not
  run, and the request is not counted in the stats of any route. The other methods of that path are requests like
  any other
- **The ready route answers 503 without closing the connection:** its response has `Retry-After` and no
  `Connection: close` (unlike the 503 of a request that was rejected), so a client can ask again in the same
  connection
- **The metrics have new series,** none changed: `cerver_http_pool_threads`, `cerver_http_pool_threads_working`,
  `cerver_http_pool_queued`, `cerver_http_pool_parked`, `cerver_http_pool_jobs_total`,
  `cerver_http_pool_parked_total` and `cerver_http_pool_unavailable_total` with the label `pool` (the default pool
  is `pool="default"`, also reported without a label by the `cerver_thpool_*` series of before);
  `cerver_http_connections`, `cerver_http_connections_idle` and `cerver_http_connections_accepted_total` with event
  loops; `cerver_http_health_requests_total`, `cerver_http_ready_requests_total` and
  `cerver_http_not_ready_requests_total`; the histograms `cerver_http_pool_wait_seconds` and
  `cerver_http_pool_run_seconds` with the label `pool`, and `cerver_http_connection_requests`;
  `cerver_http_uploads_write_seconds_total` and `cerver_http_uploads_write_bytes_total`;
  `cerver_http_followed_requests_total`
- **The stats of the admin routes have new keys,** none changed: `pools`, `connections`, `n_health_requests`,
  `n_ready_requests`, `n_not_ready_requests`, `uploads_write_microseconds` and `uploads_write_bytes`. A client that
  rejects a key that it does not know has to accept them
- **A write of a file of an upload reads the monotonic clock twice,** to count its time: nothing else changes in
  the uploads
- **Inside cerver** (`src/cerver/events/internal.h`, for the tests that include it): a loop has lanes instead of
  one dispatcher (`EventLoop::lanes`, `event_loop_lane_set ()`; `EventLoop::dispatcher`, `parked_head` and
  `parked_tail` are in its first lane), `event_loop_space ()` takes the lane of the job, and `EventLoopGroup` has
  a dispatcher for each pool. `EventDispatcher` has `is_awaited` (NULL when its jobs never wait): a dispatcher
  that is filled by hand sets it or leaves it NULL, and its struct has to be zeroed. `HttpConnectionOutcome` has
  `READING` (5), `PAUSED` (6) and `FAILED` (7), and `HttpConnection` ends with `follow_misses` and `follow_skip`

## 2.1b-16 (from 2.1b-15)

Keep-alive (F4 of `roadmap.md` §4.4): a connection handles more than one request. A cerver with
`CERVER_HANDLER_TYPE_EVENTS` keeps its connections **by default**; one with `THREADS` or `POLL` closes each one
after its response like before, unless it is asked to keep them.

- **`HttpCerver` and `HttpReceive` are bigger:** `HttpCerver` ends with `keep_alive`, `keep_alive_configured`,
  `keep_alive_timeout`, `keep_alive_requests` and `n_reused_connections`, and `HttpReceive` with `n_requests`. The
  fields of before keep their offsets; a binary of the 2.1b-15 that allocates one of them by itself has to be
  built again
- **`HttpReceive::keep_alive` is a value of each request,** false until the request is complete: the cerver decides
  it before the request is handled (so its response says it) and `http_receive_reset ()` clears it. Code that set
  it by hand to keep a connection open sets it again after each reset, and it only holds for a request that the
  cerver rejects (whose response says `Connection: close` anyway): a complete request follows the decision of the
  cerver
- **The API:** `http_cerver_set_keep_alive ()`, `http_cerver_set_keep_alive_timeout ()` and its `_milliseconds`
  (`HTTP_CERVER_DEFAULT_KEEP_ALIVE_TIMEOUT`, 2^7 secs), `http_cerver_set_keep_alive_requests ()`
  (`HTTP_CERVER_DEFAULT_KEEP_ALIVE_REQUESTS`, 2^10, 0 disables the limit), `HTTP_RESPONSE_CONNECTION_KEEP_ALIVE`
  and the metric `cerver_http_reused_connections_total`

**With `CERVER_HANDLER_TYPE_EVENTS`** (a cerver that wants the behavior of the 2.1b-15 calls
`http_cerver_set_keep_alive (http_cerver, false)`):

- **A response does not always have `Connection: close`:** it has it when the connection is closed after it (the
  client asked for it or is HTTP/1.0 without `keep-alive`, the cerver rejected the request, the connection reached
  its requests, the cerver stops, or keep-alive is disabled); a connection that is kept says nothing to an HTTP/1.1
  client and `Connection: keep-alive` to an HTTP/1.0 one. A response with its own `Connection: close` closes its
  connection
- **A client that reads a response until the end of the connection waits** for the time that the connection is
  kept: it has to use the `Content-Length` of the response, or to send `Connection: close`
- **Pipelined requests are answered,** one at a time and in their order; before, everything after the first
  request of a connection was dropped
- **A connection is closed anyway** after a response whose end the client can not find (without `Content-Length`
  and not a complete chunked stream), after one that could not be sent, and after an upgrade
- **An idle connection** that does not send its next request in `keep_alive_timeout` is closed without a response,
  like one whose cerver stops: its writes are shut down and it ends when its client closes it too. A connection
  that ends between two requests is not logged nor counted as a request
- **At `cerver_set_max_connections ()`** a new connection takes the place of the connection that has been idle the
  longest; the accept only stops when no connection is idle
- **The methods of the application that release the data of a request** (the deleters of `custom_data` and of
  `decoded_data`) still run in the thread of the thpool that handled it, also when its connection is kept
- **Behind a proxy that keeps its connections,** `keep_alive_timeout` has to be more than the time that the proxy
  keeps an idle one, and `keep_alive_requests` more than the requests that the proxy sends through one: the proxy
  is the one that closes them, a proxy that uses a connection that the cerver is closing answers 502

**With `THREADS` or `POLL`,** only after `http_cerver_set_keep_alive (http_cerver, true)` (a warning is logged when
the cerver starts): the thread that handled a request stays with its connection until its next request, so
a connection is only kept while no other one waits for a thread (its response says `Connection: close` otherwise).
An idle connection is never closed for one that waits: its thread gives it back to the queue of the thpool and
takes the one that waits, so a cerver with threads keeps one idle connection for each thread. `CerverReceive` has
two more fields for that, `n_requests` and `idle_deadline`, before `recycle_next`.

**The tools:** `benchmarks/load` sends `Connection: close` with each request, and keeps a connection for each of
its threads with `LOAD_KEEP_ALIVE` in its environment (it prints the connections that it opened);
`benchmarks/server` takes `BENCH_KEEP_ALIVE`.

## 2.1b-15 (from 2.1b-14)

The event loop (F3 of `roadmap.md` §4.3): `CERVER_HANDLER_TYPE_EVENTS`, a new handler type that is opt-in and only
for a web cerver. A cerver that keeps `CERVER_HANDLER_TYPE_THREADS` or `POLL` behaves like in the 2.1b-14; what can
break is the size of two structs and, for a cerver that chooses EVENTS, where some methods of the application run.

- **`Cerver` and `HttpReceive` are bigger:** `Cerver` ends with `n_io_threads`, `max_connections`,
  `overload_wait_timeout`, `stop_fd` and `event_loops`, and `HttpReceive` with `connection`, `pause` (the new enum
  `HttpReceivePause`) and `authorize_pending`. The fields of before keep their offsets; a binary of the 2.1b-14 that
  allocates one of them by itself has to be built again
- **`CERVER_HANDLER_TYPE_MAP` has a fourth row,** `CERVER_HANDLER_TYPE_EVENTS` = 3, with
  `cerver_set_io_threads ()` (`CERVER_DEFAULT_IO_THREADS`, 1), `cerver_set_max_connections ()`
  (`CERVER_DEFAULT_MAX_CONNECTIONS`, 2^14) and `cerver_set_overload_wait_timeout ()`
  (`CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT`, 2^5 secs); the other handler types ignore the three. `cerver_start ()`
  fails with EVENTS in a cerver that is not `CERVER_TYPE_WEB` or that has no thpool threads

**Only with `CERVER_HANDLER_TYPE_EVENTS`** (what is different from THREADS in the same cerver):

- **The methods of the application that run in an I/O thread:** `decode_data` of a route with a Bearer token, and
  the uploads filename and dirname generators. While one runs its loop reads no other connection, so they must not
  wait. The custom authentication, the handlers, the middlewares and the static files run in the thpool, like before
- **`CERVER_OVERLOAD_POLICY_WAIT` does not stop the accept:** a request without a place in the thpool waits in its
  loop, in the order that it arrived, up to `cerver_set_overload_wait_timeout ()`; then it is answered with 503 and
  `Retry-After` (with THREADS it waits in the listen backlog without a limit). With 0 seconds it is answered at once
- **`CERVER_OVERLOAD_POLICY_REJECT`** answers 503 when the request is complete and the thpool has no place; a request
  with a body is answered when its headers are complete, and its body is not received
- **The limit of connections:** at `cerver_set_max_connections ()` the cerver stops accepting until one ends, the new
  ones wait in the listen backlog
- **The requests go to the thpool in the order that they are complete,** not in the order that their connections
  were accepted: a connection that was accepted first and sends its request later is handled later (with THREADS
  each connection takes its place in the queue of the thpool when it is accepted)
- **A custom authentication of a request without a body** runs in the same job as its handler; with a body it runs
  before the body is received, like with THREADS, and the body is read by the loop while no thread waits for it
- **A request whose job the thpool dropped** (a drain that rejects) is answered with 503 by its loop, and the files
  that it uploaded are removed: no handler saw them
- **`SO_REUSEPORT`** is set in the listening sockets when the cerver has more than one I/O thread, also when the
  application did not ask for it with `cerver_set_reusable_port ()`
- **A WebSocket** leaves its loop after the 101 and gets its own thread, like with THREADS
- The connection still closes after its response (`Connection: close`); keep-alive is the next phase

**Tests and scripts:**

- The web servers of the tests take their handler type from `CERVER_TEST_HANDLER` (`threads` by default, `events`)
  and their I/O threads from `CERVER_TEST_IO_THREADS`; `test/integration.sh` and `test/nginx/run.sh` run the web
  pairs once per handler (`HANDLERS`), so they take twice as long
- `benchmarks/bin/server` takes the handler type and the I/O threads after the threads of its pool
- `test/performance.sh` also fails when EVENTS is below 90 % of the req/s of THREADS
- `nightly` does not merge `http` anymore: its fixes are applied by hand (`roadmap.md` §4)

## 2.1b-14 (from 2.1b-13)

The structure, the documentation and the license of the 3.0b-3 of `labs`, seeded here: the code of `nightly` and of
`labs` is the same until `labs` replaces a module. The entries «3.0b-1 (from 2.1b-13)», «3.0b-2 (from 3.0b-1)» and
«3.0b-3 (from 3.0b-2)» of the `incompatibilities.md` of `labs` have the details.

- **The license is Apache-2.0** (`LICENSE.md`, `NOTICE`, `thirdparty.md`)
- **Every include changes:** the headers are in folders by domain (`core/`, `admin/`, `auth/`, `client/`,
  `connection/`, `files/`, `handler/`, `load/`, `network/`, `packets/`, `system/`; `http/core/`, `http/headers/`,
  `http/requests/`, `http/responses/`, `http/routes/`, `http/security/`), the big headers are split in parts that the
  main header does not include, `<cerver/cerver.h>` is the umbrella of the core and `<cerver/http/http.h>` the one of
  HTTP; there are no headers with the old paths (the table in the `roadmap.md` of `labs` §11)
- **The functions with `_by_` are named with `_with_`** (43, 35 of them exported)
- **`cerver/crypto`:** the random bytes, SHA-1 and the cleanse go through the OpenSSL provider (`CRYPTO=openssl`, the
  only one); the session ids and the WebSocket handshake use it
- **The fixes of the documentation** (the NULL arguments, the lengths of the truncated values, `str_set ()`,
  `str_split ()`, `arena_alloc ()`, `packet_append_data ()`, `http_response_set_data ()`, …): the list in the entry of
  the 3.0b-3 of `labs`
- The headers are documented with Doxygen (`make docs`, `Doxyfile`, `Dockerfile.docs`, the `docs` job of
  `build.yml`), and every clang build adds `-Wdocumentation`
- The tests binaries follow the folders (`test/bin/connection`, `handler`, `load`, `network`, …, `test/bin/crypto` and
  `test/bin/faults`)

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
