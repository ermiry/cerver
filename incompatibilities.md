# Incompatibilities

The changes of each version that can break code, binaries or peers built with the version before it, the newest first.
Unlike `CHANGELOG.md`, which only has the current version, every entry stays here.

## 2.0.16 (from 2.0.15)

An application does not need to be built again: nothing of the API changes, and `Balancer` and `BalancerRoute` keep
their size.

- **A slot of the routes of a load balancer rests for one hour after its last generation,** so the route id of a
  connection that ended is not used again before. A response that a service sends more than one hour after its
  connection ended is the only one that is not known to be late.
- **A connection is not routed while every slot is taken or rests,** like before when every slot was taken: the
  balancer says it in its log, and the slots that rest come back when their hour ends.

## 2.0.15 (from 2.0.14)

An application does not need to be built again: nothing of the API changes.

- **The uploaded files of a request that a before middleware stops are removed when it ends, also in a cerver that keeps
  the uploads.** A middleware that answers the request and wants its files, to read them after the response or to leave
  them for something else, calls `http_request_multi_part_keep_files ()` before it returns
  `HTTP_MIDDLEWARE_RESULT_STOP`, or moves each one with `http_multi_part_move_file ()`: a file that was moved is never
  removed. The files that one middleware asked for stay when a later one stops the request. The files of a request that
  reaches its handler are kept or deleted like before.
- **A before middleware must not write `HttpRequest::keep_files`:** while the middlewares run it is false, and the value
  that the request had comes back when they let it continue. `http_request_multi_part_keep_files ()` is what keeps them.
- **A broadcast to the admins does not hold the connections that authenticate,** the ones of the other clients too, while
  it waits for an admin that does not read. An admin that connects during a broadcast gets the next one.
- **`cerver_teardown ()` waits for the broadcasts to the admins that already started,** also when their admins left and
  when they wait for their turn. An application stops the threads that send them before it calls it: while they start
  new ones, it does not end.

## 2.0.14 (from 2.0.13)

An application does not need to be built again: nothing of the API changes.

- **The header of a part of a `multipart/form-data` request can have up to 16 params** (the `name`, the `filename` and
  the others of its `Content-Disposition`), and so can the `Content-Type` of the request. A request that goes over it
  in any of them is answered with 400 and its handler does not run; its connection is closed.
- **`cerver_teardown ()` waits for the calls to `cerver_shutdown ()` that already started in other threads.** It can
  take up to 4 more seconds when one of them does not return.

## 2.0.13 (from 2.0.12)

An application does not need to be built again: no function of the API changes, and the new field of `HttpCerver` is the
last one.

- **The rest of a rejected request is read for up to 30 seconds, or 5 without data, and without a limit of bytes,** instead
  of 1 second and 64 KB, so a client that sends its body slowly keeps its connection for that time.
- **A thread, `cerver-rejected`, waits for those clients.** It starts with the first rejected request, with two fds of its
  own, and ends with the cerver.
- **Up to 288 connections of rejected requests can wait at once.** They are not counted in the limits of the cerver, so leave
  room for them in the limit of open files (`RLIMIT_NOFILE`). When 256 wait, the oldest one is closed for a new one, and its
  client can lose its response.
- **`cerver_teardown ()` can take one second more than the drain timeout,** that it gives to the clients that still wait.

## 2.0.12 (from 2.0.11)

An application does not need to be built again: the API only has two new functions.

- **A request with more than 4096 pairs in its query, or in its form (a body with the type
  `application/x-www-form-urlencoded`), is answered with 400 and its handler does not run.** `http_pairs_set_max ()`
  sets another number for the whole process, and with 0 there is no limit, like before.
- **`http_parse_query_into_pairs ()` returns NULL for a query with more pairs than that limit.** A query without pairs
  still gets an empty list.

## 2.0.11 (from 2.0.10)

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

## 2.0.10 (from 2.0.9)

An application does not need to be built again: no function of the API changes, and the new fields of a `Handler`,
`ending` and `thread_releases`, are in places that were empty. Only cerver sets them.

- **The handlers of a client keep their thread until its teardown,** also while the client has no connections. A
  client that connects again uses the same threads and the same data of its handlers. Before, each one of its handlers
  got another thread, and the teardown did not wait for the one of before, that could use the memory of the client
  after it was released. The packets that were in the queue of a handler when the last connection ended are handled
  then, not when the client connects again.
- **`client_delete ()` waits for the threads of the handlers of the client,** and `client_set_app_handlers ()` and
  `client_set_custom_handler ()` for the one of the handler that they replace. A handler can delete its own client: its
  thread releases it when its method returns.
- **`client_teardown_async ()` cancels the connect backoff of the connections,** like `client_teardown ()`.
- **A request that is rejected in the last second of the drain of a web cerver does not wait 1 second for its client to
  close.** It waits up to 256 milliseconds from the start of that second, also when the wait started before it. Before,
  the memory of the cerver could not be released. A client that is still sending its body can lose the response.

## 2.0.9 (from 2.0.8)

An application does not need to be built again: no function of the API changes.

- **`http_response_stream_write ()` returns 1 in the last second of the drain of a web cerver, also with a client that
  reads.** It happens 3 seconds after the drain timeout, in the last second of its grace (`CERVER_DRAIN_GRACE_TIMEOUT`):
  the stream fails and its connection ends without the end of the body, also one that would have ended in that second.
  Before, a stream without an end never let the cerver end, and the memory of the cerver was not released. Return from
  the handler when a piece fails. One that waits more than half a second between its pieces can see it too late. With a
  drain timeout of 0 no stream fails.
- **A request that is not complete in that second is answered with a 408 and its connection ends.** The 408 can be lost
  when the client is still sending. Before, a client that sent its body slowly kept the cerver until its request timeout
  (`http_cerver_set_request_timeout ()`), and the memory of the cerver was not released. With a drain timeout of 0 it
  still has all of its request timeout.
- **`send_queue` of a `Connection` is set with `__atomic`.** Read it with an atomic load in a thread that is not the one
  that calls `connection_set_send_queue ()`. Two handlers can call it at once for the same connection: both get the
  queue of the first one, with its flags.

## 2.0.8 (from 2.0.7)

An application does not need to be built again: no function of the API changes, and the new fields, `drain_expired` of
`Cerver` and `without_body` of `HttpStream`, are in places that were empty.

- **A web cerver cancels the responses that its clients are not reading when its drain times out.** It happens 3 seconds
  after the drain timeout, in the last second of its grace (`CERVER_DRAIN_GRACE_TIMEOUT`): a send to a socket that is full
  fails like when its send timeout ends, and the connection ends. Before, that thread waited for the send timeout, and the
  memory of the cerver was not released. A client that is slow to read can also get a response that is not complete. A
  handler that does not send is not interrupted. With a drain timeout of 0, that waits for all the connections, nothing is
  cancelled.
- **A response with a status 1xx, 204 or 304 is sent without its body,** also when the handler sends a text, a json, a file
  or a stream with it. The function returns 0, like for a response that was sent, and it logs a warning. A 1xx and a 204
  are also sent without `Content-Length` and without `Transfer-Encoding`; a 304 can have the `Content-Length` of the
  response that it replaces. The status is the one of the compiled header. Use another status to send a body.

## 2.0.7 (from 2.0.6)

An application does not need to be built again: no function of the API changes, and a `Client` has new fields in the places
that were empty, so its size and the positions of the other fields do not change.

- **`client_teardown ()` returns 1 in the `CLIENT_EVENT_CONNECTION_CLOSE` of a connection that the same thread ends,** in
  the handler of a packet that the application reads, like with `client_connect_to_cerver ()`, and in the events of an async
  connect or request. It waited forever, or it released a client that the thread still used. The client does not change:
  use `client_teardown_async ()` there. It also returns 1 when another thread already tears the client down.
- **`client_teardown_async ()` returns 0 and does nothing when the client is already being torn down.** The connections that
  end trigger their event again, and its action can call it more than once.
- **`client_delete ()` can be called in `CLIENT_EVENT_CONNECTION_CLOSE`,** when the action does not have its own thread. The
  memory of the client and its data are released when the last of its update threads ends, so the `delete_data` of a client
  can run after `client_delete ()` returns, and in one of those threads.
- **`cerver_teardown ()` waits for the handlers of the admins before it releases the clients, the lobbies and the data of
  the cerver.** All of them share a wait of 4 seconds (`CERVER_DRAIN_GRACE_TIMEOUT`) after the timeout of the poll of the
  admins. When one does not end, the memory of the cerver is not released, like the one of a cerver that was not drained,
  and it logs a warning. A handler of the admins that waits for the end of a client does not get it.
- **The player of an admin leaves its lobby when the admin ends,** like the one of any other client.
- **`balancer_teardown ()` shuts down the connections with the services when its clients do not end in the drain timeout,**
  so a client that waits for a service that does not read ends. It also does it when a handler of the admins does not end.
  When a client or a handler still does not end, the memory of the balancer, its services and its client is not released,
  and it logs a warning.

## 2.0.6 (from 2.0.5)

An application does not need to be built again: no structure and no function of the API changes.

- **A files cerver ends the connection of a client that asks to send a file with a header that is missing or not valid.**
  The client gets the same error as before, `CERVER_ERROR_SEND_FILE`, and then the end of its connection: the bytes of the
  file come after its packet, and they were read as packets. A client that keeps using that connection after the error
  needs to connect again. A request that comes from a load balancer does not end it, because all the clients of the
  balancer share it. A cerver without files does not change: it answers with the error, and the connection goes on.
- **An HTTP/1.0 client gets a reset when a stream could not be sent completely,** also when the handler does not call
  `http_response_stream_abort ()`. It was a normal close, that is the end of a complete response. What the client did not
  receive yet is lost. A chunked stream still ends without its last chunk.
- **The packets that `connection_send_packet ()` has of a peer of an UDP cerver are deleted when the peer is removed.** No
  thread sends them.

## 2.0.5 (from 2.0.4)

An application does not need to be built again, unless it uses the `sizeof` of a `Connection`, or has one or a `Client` by
value: both have new fields at their end, and the other fields keep their positions. In a 64-bit Linux a `Connection` has
1152 bytes instead of 1136, and a `Client` still has 1632. A `Packet` does not change.

- **The client and the connection of a packet can be used until the packet is deleted,** also in a handler that has its own
  thread and when they ended before the packet was handled. The socket of that connection is closed: nothing is sent to it,
  and the functions that end the client or the connection, or that add connections to the client, do nothing with them.
- **The `delete_data` of a client can run in the thread of a handler,** when the last packet of a client that ended is
  deleted, so after `CERVER_EVENT_CLIENT_DROPPED` or `CERVER_EVENT_CLIENT_DISCONNECTED`. There, it runs without any lock of
  the cerver. The memory of a client that left is released when the handler of its last packet ends, or when the handler that
  keeps its packets deletes them.
- **A packet that goes through the queue of a handler takes a little longer:** about 16 ns (4 %), and about 65 ns (13 %)
  when its connection is in a lobby. It is the time of an empty packet, without the one of the network. The packets of an
  UDP cerver and the ones of a direct handler do not change.
- **The packets that are in the queue of a handler when it stops are deleted,** without being handled.
- **In an UDP cerver, a datagram from the address of an authenticated peer without its token does not count as one of the bad
  packets of the peer.** It is dropped, and it still counts in the stats of the cerver.
- **In an UDP cerver, `cerver_set_check_packets ()` and `cerver_set_on_hold_check_packets ()` check the version of each
  datagram,** like in TCP. Both are off by default.
- **The library exports a new function that is only for cerver:** `http_limiter_place_take ()`.

## 2.0.4 (from 2.0.3)

- **The entity tag of every file changes once, and it is a strong one.** It was `W/"<size>-<mtime>"` and it is
  `"<size>-<hash>"`, with its two times in nanoseconds and its inode. A client asks for each file again one time. A
  change of its permissions or its links also changes it. A file that was modified in the last two seconds has a weak one.
  Do not compare its text.
- **The same file has another entity tag in each replica of a service,** because it has another inode there. A client that
  goes to another replica gets a 200 instead of a 304, and a download starts again instead of being resumed.
- **A file answers a `Range` with a 206,** or with a 416 when it does not have those bytes. It was a 200 with the whole file.
  It is so for a `GET` of a static path and for `http_response_send_file ()` with a 200, that also have `Accept-Ranges: bytes`.
  More than one range, or an `If-Match` or an `If-Unmodified-Since` that cerver does not check, get the whole file. The
  videos do not change.
- **`HttpCerver`, `HttpRequest` and `HttpStaticPath` have new fields at their end.** The other fields keep their positions,
  so an application built with the 2.0.2 or the 2.0.3 that reads them from a pointer of cerver does not need to be built
  again. One that declares one of them by value, copies it whole or uses its `sizeof` does. One built with the 2.0.1 also
  needs what the 2.0.2 says of its structures.
- **A HTTP cerver that was created without memory for its routes does not start:** `cerver_start ()` returns an error, also
  `http_cerver_routes_compile ()`. `http_cerver_create ()` still returns it. It is the same for a group, or a route of a
  group, that could not be added.
- **`libcerver.so` has a `SONAME`,** `libcerver.so`, without a version. An application that was linked with a path needs the
  library in the paths of the loader when it is built again.
- **The library exports new functions:** `cerver_log_set_format ()`, `http_cerver_set_trace_context ()`,
  `http_request_get_trace_id ()`, `http_cerver_metric_*`, `http_metric_*`, `http_static_path_set_cache_control ()` and
  `http_static_path_set_precompressed ()`. Also some that are only for cerver: `http_cerver_metrics_append ()`,
  `http_conditional_range_applies ()`, `http_range_parse ()`, `http_request_resolve_trace_id ()` and
  `http_request_trace_id_parse ()`.

## 2.0.3 (from 2.0.2)

An application builds without changes, and no structure changes.

- **`client_disconnect ()` can be used with a client that a cerver accepted.** It does not wait: the thread that receives
  from each connection ends it, and the client is deleted with the last one. Do not use the client from another thread after
  the call.
- **`client_connection_stop ()` does not close the socket of a connection that another thread of a cerver receives from:** it
  shuts it down, and that thread closes it and removes the connection. A client that connects to a cerver has no change.
- **`client_broadcast_to_all_avl ()` only sends to a node that is in the tree of the clients of the cerver.** With any other
  node nothing is sent, and an error is logged. Use `cerver_broadcast_to_all_clients ()` to send to every client: it does
  not hold a lock of the cerver while it waits for a client that does not read.
- **In an UDP cerver, the thread that receives the datagrams removes the peer of a connection that is ended.**
  `client_connection_drop ()` returns before the connection is deleted, and `client_connection_remove ()` and
  `client_connection_unregister ()` return 1. `connection_end ()` removes the peer, with its
  `CERVER_EVENT_CLIENT_CLOSE_CONNECTION`: when its direct handler returns or, from any other thread, with the next packet
  of the peer or the next check of the peers. The check runs each second, but it waits for the poll of the cerver, 2 seconds
  by default. It did nothing.
- **The player of an UDP client leaves its lobby when the last peer of the client is removed,** also after its timeout.
  The client has no connections in its `CERVER_EVENT_LOBBY_LEAVE` and in the `on_lobby_leave` of its game type.
- **The library exports a new function:** `cerver_broadcast_to_all_clients ()`.

## 2.0.2 (from 2.0.1)

- **The static paths do not serve hidden files.** A file whose path inside the static path has a segment that starts with a
  dot, like `/.env` or `/.git/config`, is answered as one that does not exist. `/.well-known` is served as the first segment,
  but not the hidden files inside it. The real path is also checked, so a link to a hidden file is hidden too.
- **The volumes of a ConfigMap or a Secret of Kubernetes keep their files in directories that start with `..`,** so
  their files are hidden. To serve them, or any other hidden file, use `http_static_path_set_hidden_files (path, true)`. The
  files that a handler sends, like with `http_response_send_file ()`, do not change.
- **`HttpCerver`, `HttpReceive`, `HttpRoute`, `HttpRouteSettings` and `HttpStaticPath` have new fields at their end.**
  `HttpRouteSettings` is inside `HttpEndpoint` and `HttpGroup`, so the fields after it move. Build again the applications
  that read them; the ones that only use the functions of cerver do not need it.
- **A request without memory for its route is answered with a 500.** It was a 200 of the default handler, or the answer of
  the handler for the paths without a route.
- **A request whose authentication handler sends its own rejection is a rejected one.** It was logged and counted as an
  incomplete request, or as a completed one with `http_endpoint_set_authentication_with_body ()`. Its files are removed.
- **The library exports new functions:** `http_limiter_*`, `http_cerver_limiter_create ()`, `http_*_set_limiter ()`,
  `http_cerver_set_health_listener ()`, `http_cerver_get_health_port ()`, `http_cerver_is_ready ()`,
  `http_static_path_set_hidden_files ()`, `http_response_stream_abort ()` and `http_response_header_add_with_name ()`.

## 2.0.1 (from 2.0)

An application builds without changes. `FileCerver`, `MultiPart` and `CerverUdp` have a new field at their end,
`min_receive_rate`, `saved_size` and `drops`, and `Cerver` has `start_failed`.

- **An upload to a files cerver has a minimum rate,** of 1024 bytes per second by default. The waits for the client can
  take 4 receive timeouts of its connection, 20 seconds by default, and one second more for each 1024 bytes that came;
  then the connection ends. The time of the disk does not count. Use `file_cerver_set_min_receive_rate ()` to change it,
  and 0 for no minimum. A custom upload handler and the files that a client receives have no minimum.
- **A multi-part body with only its last boundary is an empty form:** its handler runs, without parts. It was a 400.
  Check in the handler the parts that it needs.
- **A saved file of a form can only be moved once.** The next `http_multi_part_move_file ()` and
  `http_multi_part_move_file_generate_destination ()` of the same part return 1.
- **`cerver_start ()` returns 1 after a start that failed.** It returned 0 without starting. Create another cerver to try
  again. After a `cerver_shutdown ()` it returns 0, as before.
- **`client_drop ()` in an UDP cerver does not wait:** the thread that receives the datagrams removes the peers of the
  client after the one that it handles, or when its poll ends. The `delete_data` of the client runs in that thread, or in
  the one of the last handler that still has a packet of the client.
- **`client_drop ()` takes the player of a client without connections out of its lobby,** with a
  `CERVER_EVENT_LOBBY_LEAVE`.
- **`player_broadcast_to_all ()` sends without the lock of the game cerver.** A player that leaves while a packet is sent
  can still get it. Its connection can be taken out of its client meanwhile: it can still get that packet, and it ends
  if that send times out. A thread that calls it with `game_cerver_lock ()` keeps the lock, as before.
- **The data of a game is released after the packet handlers of its lobby return,** when one of them is running at the
  end of the lobby: `lobby_teardown ()` can return before its delete method runs.
- **A lobby whose poll fails ends,** with its `CERVER_EVENT_LOBBY_DESTROY`, and its players go back to the cerver. They
  also go back when the poll of the cerver has the max of `cerver_set_poll_fds ()`, that is only for new connections.
- The size of a saved file of more than 4 GB is in `http_multi_part_get_saved_size ()`; `total_wrote` stays in
  `UINT32_MAX`.
- A file that grows while it is sent is sent up to the size of its `Content-Length`.

## 2.0 (from 1.9.10)

Every function, macro and structure of the core of the 1.9 is still there. `Connection` has three new fields,
`received`, `delete_deferred` and `leaving`, that do not change its size nor where its other fields are.

- **OpenSSL is required** to build cerver and to run a program that uses it. zlib is optional, with `ZLIB=1`.
- **A cerver of type `CERVER_TYPE_WEB` is an HTTP server,** and does not handle the packets of cerver. Use
  `CERVER_TYPE_CUSTOM` for an application with its own packets.
- **The library exports the functions of its HTTP server,** like `http_*`, `json_*`, `jwt_*` and `key_value_*`, that can have the
  names of the ones of an application or of Jansson. Build the applications again with the headers of the 2.0 to check it.
- **In a cerver, the thread that receives from a connection is the one that closes it.** Out of the handler of its
  packet or request, `connection_end ()` asks for its end and does not wait. One that was taken out of its client is
  closed at once.
- **`client_drop ()` and `client_connection_drop ()` can return before the client or the connection is deleted.** The
  `delete_data` of its data can run later and in another thread, so do not release what it uses after the call.
- **A client that asks to disconnect triggers `CERVER_EVENT_CLIENT_DISCONNECTED` once,** and it is deleted with its
  last connection.
- **The actions of `CERVER_EVENT_CLIENT_SUCCESS_AUTH`, `CERVER_EVENT_CLIENT_CONNECTED` and
  `CERVER_EVENT_CLIENT_NEW_CONNECTION` can end their connection, or take it out of its client.** A client without more
  connections is deleted when they return, so do not use it after them.
- **A connection that you take out of its client is yours,** with `client_connection_unregister ()` or
  `client_connection_remove ()`: delete it with `connection_delete ()`. They return 1 for one that a thread of the
  cerver already receives from, like in the handler of its packet, and it stays in its client: end that one with
  `client_connection_drop ()`.
- **`lobby_teardown ()` waits for the threads of the lobby, but not when it is called with the lock of the game
  cerver,** like in the actions of a game type. Then it can return 0 before the lobby ended: do not release what the
  end of the game type and `CERVER_EVENT_LOBBY_DESTROY` use when it returns.
- **`cerver_teardown ()` returns 1 without a teardown in a thread of the lobbies of a game cerver, or with its lock.**
  The cerver is still valid: another thread has to tear it down. It waits for the lobbies without a timeout.
- **Only `lobby_new ()` and `lobby_create ()` create a `Lobby`:** the library keeps data next to it, so do not
  allocate nor embed one.
- **The packets sent right after an authentication are handled in order.** A connection that has not authenticated
  does not resync.

The entries of the betas, from the 2.0b-88 to the 2.0b-90, have the details of these changes.

## 2.0b-91 (from 2.0b-90)

The functions, their signatures and the ABI are the same.

- **`client_connection_remove ()` and `client_connection_unregister ()` return 1 for a connection that a thread of the
  cerver already receives from,** like in the handler of its packet, and it stays in its client. End it with
  `client_connection_drop ()`. The actions of `CERVER_EVENT_CLIENT_SUCCESS_AUTH`, `CERVER_EVENT_CLIENT_CONNECTED` and
  `CERVER_EVENT_CLIENT_NEW_CONNECTION` take connections out as before, and so does a client that connects to a cerver.

## 2.0b-90 (from 2.0b-89)

The functions, their signatures and the ABI are the same.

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
  wait: the `sock_fd` of its socket is valid until that thread closes it. A connection that the application took out of
  its client is closed at once.
- The events of the admins and `CERVER_EVENT_ON_HOLD_CONNECTED` can end their connection too.
- `client_connection_drop ()` asks for the end of a connection that the cerver receives from, and returns 0: its thread
  triggers `CERVER_EVENT_CLIENT_CLOSE_CONNECTION`, and `CERVER_EVENT_CLIENT_DROPPED` with the last one of the client.
- **A connection that has not authenticated does not resync,** with `cerver_set_receive_resync ()`: it is closed.
- **`client_drop ()` asks the connections of a client to end** while the cerver receives from them, and the last of their
  threads deletes the client. It can return before that: the `delete_data` of its data runs later and in another thread,
  so what it uses must not be released after the call.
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
- **A response is not compiled without its header:** `http_response_compile ()` returns 1 when it could not be allocated,
  and a request whose response has no header is answered with a 500.

## 2.0b-89 (from 2.0b-88)

`struct _HttpRequest` changes: build the applications again.

- **The files and the values of a request are counted with an `unsigned int`:** `n_files` and `n_values` of `HttpRequest`,
  and what `http_request_get_n_files ()` and `http_request_get_n_values ()` return. A binding of another language has to
  declare the new type of both functions, and of both fields if it reads the struct.
- **New:** `cerver_version_get ()` returns the id of the version of the library that is loaded. `CERVER_VERSION` is the one
  of the headers of the program.
- **The type of a request is compared without case and without its parameters:** `http_request_get_content_type ()`,
  `http_request_content_type_is_json ()`, `http_content_type_with_mime ()` and `http_content_type_is_json ()` find
  `application/json; charset=utf-8`, `Application/JSON` and `text/html`. An app that handles the values with parameters
  by itself receives them as their type.
- **The body of a form and a multi-part body are also parsed when their type is in uppercase,** and a type that only
  starts with `application/x-www-form-urlencoded` is not the one of a form.
- **A multi-part request to a route without `HTTP_ROUTE_MODIFIER_MULTI_PART` is answered with 415,** after its
  authentication and before its body, so its files are not saved. It is also so for a form that only has values, like the
  one of `curl -F`. Set the modifier in every route that receives them, with
  `http_route_set_modifier ()`, `http_endpoint_set_modifier ()` or `http_group_set_modifier ()`. The children of a route do
  not take its modifier, and the endpoints of a group do. In a route that authenticates with the body, the 415 goes first.
  The connection is closed after the 415. A client that is still sending a big body can see the connection closed before it
  reads the response.
- **The preflight of an admin route has the headers that it asks for** in `Access-Control-Allow-Headers`, when CORS is
  enabled in the admin routes and the origin is allowed. One that asks for more headers than the ones that fit in a
  response is answered with 431. With authentication in the admin routes, that preflight is answered without it, only with
  the headers of CORS; every other request still needs it.
- **A multi-part body has to end with its last boundary** (`--boundary--`): one that ends before it is answered with
  400, its handler is not called and its files are not kept. The line break after the last boundary is optional, and
  what follows it is ignored. A request with a boundary and an empty body is still handled without parts, and a body
  that only has the last boundary, without any part, is answered with 400.
- **`multipart/form-data` without parameters, or with spaces before them, is also the type of a multi-part request:** it
  is answered with 415 in a route without the modifier, and with 400 when it has no boundary.
- **`http_response_send_file ()` and `http_response_handle_video ()` return 1 before they send anything when the path is
  not a regular file or it can not be opened,** so the handler can send its own response; one that does not check the
  value is answered with 500. They also return 1 when the header was sent and the rest failed: `http_receive->responded`
  tells both cases apart.
- **A file of a static path that can not be opened is answered with 500.**
- **A `HEAD` of a video only receives the header of the whole video,** with 200 and without its `Range`.
- **The chunk size of the videos can be any size, up to `SIZE_MAX`** (`http_cerver_set_video_chunk_size ()`): one that
  is bigger than the video sends the rest of it.
- **An uploaded file that was moved is not removed from its first path:** when a handler moves it and writes another
  file there, that file stays, also with `http_cerver_set_uploads_delete_when_done ()`. A file that is moved to its own
  directory counts as moved, so it also stays.
- **The copy of a JWT that was decoded with a `JwtKey` keeps its algorithm:** without its key, `jwt_encode_str ()` and
  `jwt_encode_fp ()` fail with `EINVAL` for that copy, like they do for the token. Use `jwt_encode_with_key ()`.

## 2.0b-88 (from 2.0b-87)

The functions, their signatures and the ABI are the same.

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
- **A connection that is taken out of its client belongs to who took it out** (`client_connection_unregister ()`,
  `client_connection_remove ()`), or to who started it without a client that has it. The end of its thread only closes
  it, and it is deleted with `connection_delete ()`, that waits for that thread. Both methods find it by its address,
  and return 1 for one that is already ending: the client deletes it.

## 2.0b-87 (from 2.0b-86)

The functions, their signatures and the ABI are the same.

- **A `CERVER_TYPE_CUSTOM` handles the requests for files only with a `FileCerver`:** its data is a `FileCerver` that was
  set with `cerver_set_cerver_data ()` and `file_cerver_delete ()`. With any other data, or without it, the request is
  answered with `CERVER_ERROR_GET_FILE`, as in the types of cerver that do not have files.
- **An event with `drop_after_trigger` is unregistered before its action runs,** also the error events: the action runs
  once with any number of threads, and it can register another one for the same type, that is kept.
- An action can unregister or replace its own event, and other threads can do it while it runs: its arguments are
  deleted when the last trigger that uses them ends.
- **A multipart request with an attribute that could not be allocated is answered with a 500,** and its handler does not
  run. An attribute without a value, or with an empty one, is not an error.

## 2.0b-86 (from 2.0b-85)

The functions, their signatures and the ABI are the same.

- **The failed auth events have no connection when it was dropped:** `CERVER_EVENT_CLIENT_FAILED_AUTH` and
  `CERVER_EVENT_ADMIN_FAILED_AUTH` have a NULL `connection` after the last try of `max_auth_tries`, with credentials and
  with session tokens, so an action has to check it before it uses it.

## 2.0b-85 (from 2.0b-84)

The functions, their signatures and the ABI are the same.

- **The routes decide before the files of the static paths:** a file is not served when its path inside its static path,
  the one of the url or the real one of a symbolic link, is the one of any route that the listener serves with an endpoint
  for the method of the request; a HEAD also takes the GET. It is also so for a param or a wildcard when a more specific
  route has the path with other methods. In a disk that does not distinguish the case of the letters (ASCII), the path is
  compared without it. When the request was not for that route, it is answered as one without a file.
- **A url with an empty segment, "." or ".." is never the one of a file** (`//app.js`, `/./app.js`), also without a route
  for it.
- **The file of a path without params that has an endpoint for the method of the request in another listener is not
  served.** A param or a wildcard that only another listener serves does not hide the files.
- A file can have more names than the ones that are compared, like a hard link: to protect it with all of them, set the
  authentication in every static path that has it (`http_static_path_set_auth ()`).
- **The next bytes of a file that is received have a deadline,** in a cerver and in a client: four timeouts of the socket
  (its `SO_RCVTIMEO`), or 20 seconds when it has none. It starts again with every byte, so it is not a limit of the whole
  file.
- **A file that fails ends its connection when it was not whole in the buffer of its packet,** because the rest of its
  bytes would be read as packets, and it is removed. A path that could not be opened by `file_receive_actual ()` leaves the
  connection as it was, and so does a file upload handler of the app that returns an error without these functions.
- **A file whose last bytes could not be written is an error,** and it is removed.

## 2.0b-84 (from 2.0b-83)

The headers of a response without a fixed size. **The ABI changes:** `HttpResponse` and `HttpCerver` have another
layout and another size, so every app and every binding is built again. The functions keep their signatures.

- **A value with a CR, a LF or a NUL is not a header of a response:** `http_response_add_header ()`,
  `http_response_add_custom_header ()`, `http_cerver_add_responses_header ()` and the functions of CORS return 1, log the
  name of the header (never its value) and keep the one that was there. Before, what followed the line break was sent
  as another header, so an app that copied data of a client to a header let it add its own ones. A NUL is only seen in
  a value with a format; in the others it ends the string. `http_response_set_header ()` still sends the bytes that it
  gets as they are.
- **A header has the size that it needs.** The limit is the one of all the headers of a response together, with their
  names and the end of each line: 16 KB by default (`HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE`). Before, a line had
  up to 255 bytes, and a value with a format up to 127; a longer one was not added. One that does not fit is still not
  added, it returns 1 and it is logged with its length.
- **New:** `http_cerver_set_max_response_headers_size ()`, before the cerver starts; 0 sets the default, and the
  least is 1 KB (`HTTP_CERVER_MIN_MAX_RESPONSE_HEADERS_SIZE`). A response is created without its cerver, so in a process
  with more than one HTTP cerver the responses have the limit of the first one that started, and when it ends, the one
  of another that is alive. The headers that every response has are limited apart from the ones of the response, and
  the Content-Type and the Content-Length that cerver writes are never rejected by the limit; a response without memory
  for them is not sent, and its request is answered with 500.
- **New:** `http_response_header_add ()`, adds a header and keeps the ones with the same type, for more than one
  `Set-Cookie`. `http_response_add_header ()` still replaces them.
- **The headers are sent in the order they were added,** and the ones of the cerver after them; before, in the order of
  their types. A header that is replaced goes to the end.
- **The 308 of `HTTP_TRAILING_SLASH_REDIRECT` always has its `Location`:** it was sent without it from 128 bytes on. One that
  does not fit in the headers of a response is answered with 500.
- **A preflight that asks for headers that do not fit in the response is answered with 431,** instead of a 204 without
  `Access-Control-Allow-Headers`.
- **A request is answered with 500 when there is no memory to keep one of its known headers.**
- **What a client sends after its request was rejected is read for `HTTP_RECEIVE_DRAIN_TIMEOUT` (1 second) in total.** A
  client that goes on sending for longer can lose its response.
- **`http_cerver_add_responses_header ()` returns 1 when the cerver already started:** its threads read the headers without
  a lock.
- **`HTTP_HEADER_UNDEFINED` is not a header of a response:** the functions return 1; before, they sent a line `Undefined`.
- `http_response_compile_header ()` releases the header that the response had, so it is not called for a response that
  another thread sends.
- **`HttpResponse.headers` and `HttpCerver.response_headers` are an `HttpHeaders`** (`cerver/http/headers/fields.h`) instead of an
  `HttpHeader []` by type. **Removed:** `HttpResponse.n_headers`, `HttpCerver.n_response_headers`, `HTTP_HEADER_ACTUAL_SIZE`,
  `http_response_header_set_with_type ()` and `http_response_header_set_with_type_and_args ()`. `HttpHeader` is only used by
  the multipart. **New fields:** `HttpCerver.max_response_headers_size` and
  `HttpResponse.incomplete`.
- Not a change, it was missing in the 2.0b-83: the static files and the routes of the first routes API are served in
  every listener of a cerver; only the routes of a group can be limited to one.

## 2.0b-83 (from 2.0b-82)

The core of the 1.9.6 of `core` (see its entry «1.9.6 (from 1.9.5)» in `incompatibilities.md` of `core`), a limit for the
headers of the parts of a multipart and the routes that are only served in one listener. **The ABI changes:** the structs
below have more fields, so an app or a binding that reads them is built again.

- **The headers of each part of a multipart are limited by `http_cerver_set_max_header_size ()`**
  (`HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE`, 64 KB by default), like the ones of the request: the names and the values of all of
  them, its filename included. A part above it is answered with 431; before, they were only limited by the max body size.
  The count starts again in each part, and 0 disables the limit. The value of a part does not change.
- **New:** `http_group_set_listener ()`, the routes of a group and of its subgroups are only served in one listener of the
  cerver. In the others they do not exist: when no method of the path is served there, a param or a wildcard that also
  matches it is used, and without one the request is answered with 404, never with the catch all route (it does not count
  in `n_catch_all_requests`). A hidden method of a path that has others is a 405 with
  `http_cerver_set_method_not_allowed ()`. A listener that does not exist stops the start of the cerver. Without it
  nothing changes: the routes are served in every listener.
- **A GET or HEAD with a file extension that no static path has is answered like any other request to its path:** with
  `http_cerver_set_method_not_allowed ()`, a path that only has other methods is a 405, and with
  `HTTP_TRAILING_SLASH_REDIRECT` one that only matches without its trailing slash is a 308. Both were answered by the
  catch all route, only in a cerver with static paths.
  Known problem: a 308 whose `Location` (the path without its trailing slash, and the query) has 128 bytes or more is
  sent without it, like every 308 of `HTTP_TRAILING_SLASH_REDIRECT` since the 2.0b-71 (before, it was cut).
- **New:** `HTTP_ROUTE_SETTING_LISTENER`, the struct `HttpRouteListener` and `http_tree_match_listener ()`;
  `http_tree_match ()` does not change, it matches the routes of every listener.
- **New value:** `HTTP_RECEIVE_DISPATCH_NOT_FOUND`; `HTTP_RECEIVE_DISPATCH_MAX` moves to 7.
- **New fields (ABI):** `HttpReceive.part_header_size`, `HttpRouteSettings.listener` (`HttpEndpoint` and `HttpGroup` grow
  with it) and `HttpRouteNode.limited`, `n_listeners` and `listeners`,
  and the ones of `Cerver` and `Connection` of the core.
- The json of the routes has the `listener` of the endpoints that are only served in one, and only of them.

## 2.0b-82 (from 2.0b-81)

The core of the 1.9.5 of `core` (see its entry «1.9.5 (from 1.9.4)» in `incompatibilities.md` of `core`), the parts of
a multipart without fixed sizes, two content types, the video chunk of each cerver, the whitelist of a cerver for the
CORS of a response and the errors of OpenSSL of the keys. **The ABI changes:** `MultiPart` has another layout, so an
app or a binding that reads its fields is built again; the wire does not change.

- **The headers of a part, its filename and the value of a part that is not a file grow in the arena of the request**
  (`MultiPartText`: `value`, `len` and `size`), without a fixed size: they were cut at 255 bytes in silence (a long
  `name` or `filename` arrived cut). `MultiPart.headers` is `MultiPartText [MULTI_PART_HEADERS_SIZE]` instead of
  `HttpHeader`, `filename` and `value` are `MultiPartText` instead of their `char []` and their `filename_len` and
  `value_len` (the getters return the same: the text, empty if there is none, and its length). `HttpHeader` of the
  responses does not change.
- **Each one can take in memory up to the max body size of the request,** `HTTP_CERVER_DEFAULT_MAX_BODY_SIZE` (512 MB)
  by default; a server that does not need it lowers it with `http_cerver_set_max_body_size ()`. A file part without
  an uploads path does not keep its data as a value anymore (it kept its first 255 bytes).
- **The name of a saved file is shortened** to `HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE` (`NAME_MAX` without the room of the
  number of a name that exists), with its extension when it has up to `HTTP_MULTI_PART_SAVED_EXTENSION_MAX_SIZE` (16)
  bytes; the sanitized filename and the original one stay whole.
- **New:** `http_multi_part_get_original_filename ()` and `_len ()`, the filename as the client sent it, without its
  quotes and not sanitized (`MultiPart.original_filename`).
- **The params of the `Content-Disposition` of a part follow the `quoted-string` of RFC 7578 and RFC 2183:** a `;` or a
  `=` inside the quotes does not split them, `\"` is a quote, and only the quotes that delimit a value are removed. A
  value between apostrophes keeps them (they were removed), and the spaces inside the quotes are kept.
- **`HTTP_MULTI_PART_FILENAME_SIZE` and `HTTP_MULTI_PART_VALUE_SIZE` are deprecated:** nothing uses them.
- **New content types:** `HTTP_CONTENT_TYPE_MOV` (`video/quicktime`) and `HTTP_CONTENT_TYPE_MKV` (`video/x-matroska`),
  at the end of `HTTP_CONTENT_TYPE_MAP` (#374).
- **New:** `http_cerver_set_video_chunk_size ()` and `HttpCerver.video_chunk_size`, what a range of a video without an
  end sends, `HTTP_RESPONSE_VIDEO_CHUNK_SIZE` by default (#376). `HttpCerver` grows.
- **New:** `http_response_add_whitelist_cors_header_from_cerver ()`, with the whitelist of the cerver that is given;
  `http_response_add_whitelist_cors_header ()` and `http_response_add_whitelist_cors_header_from_origin ()` are
  deprecated (`DEPRECATED ()`, so their callers get a warning): they take the whitelist of the first HTTP cerver that
  is alive.
- **`jwt_key_create ()` releases the errors that OpenSSL leaves in the queue of the thread** when it reads a key, so an
  invalid key does not leave them in the thread that starts the cerver.

## 2.0b-81 (from 2.0b-80)

The core of the 1.9.4 of `core`, nothing of HTTP: see the entry «1.9.4 (from 1.9.3)» of `incompatibilities.md` of
`core`. The ABI and the wire do not change; the core of the two branches is the same again, except the web parts.

- **The setters of the data release the data that they replace** (`cerver_set_cerver_data ()`, `player_set_data ()`,
  `lobby_set_game_settings ()`, `lobby_set_game_data ()`), with its delete or with `free ()`; the same value again is
  kept.
- **`xtoi ()` takes the value without sign**, `c_string_trim ()` takes NULL, and the splits of
  `c_string_remove_sub_after_token*` return NULL with a NULL sub when a copy can not be allocated.
- **New:** `client_request_cerver_stats_with_fields ()`, `CerverStatsField` (`CERVER_STATS_FIELD_MAP`) and the
  `CerverStatsRequest` with `cerver_stats_request_schema`, for the TCP packets of cerver, not for HTTP.
- **The stats of the files, the packets and the admin cerver are updated with atomics**, `job_queue_start ()` creates
  its thread once when many threads start it, `htab_print ()` takes the mutex, `cerver_shutdown ()` does not log and
  a start that fails logs the errno of its step. The parameters of `game/score.h` are `const char *`.
- **pycerver 1.1.7** binds the new function and its constants, so the pair of this beta is pycerver 1.1.7 with
  libauth 0.5.1.

## 2.0b-80 (from 2.0b-79)

The core of the 1.9.3 of `core`, nothing of HTTP. Only additions, off by default, so a web cerver behaves like in
the 2.0b-79: see the entry «1.9.3 (from 1.9.2)» of `incompatibilities.md` of `core`.

- **New:** `cerver_set_stats_requests ()`, `client_request_cerver_stats ()`, the row `STATS` of
  `CERVER_PACKET_TYPE_MAP` and the `CerverStatsSummary` with `cerver_stats_summary_schema`; `cerver_set_receive_resync ()`
  and `client_set_receive_resync ()`. They are for the TCP packets of cerver, not for HTTP.
- **`Cerver` and `Client` grow** with their new fields at their end (`stats_requests`, `receive_resync`): no field
  moves, and cerver allocates both, so an app is only built again if it allocates them itself.
- **SHA-256 uses the SHA-2 instructions of ARMv8** when the processor has them, with the same hashes.
- **pycerver 1.1.6** binds the new functions (its `test_bindings.py` requires every public function of the headers
  that it covers), so the pair of this beta is pycerver 1.1.6 with libauth 0.5.1.

## 2.0b-79 (from 2.0b-78)

The core of the 1.9.2 of `core` and the failure paths of HTTP that its sweeps found. The ABI, the exported symbols
and the wire do not change: no function is added or removed and no struct changes. What changes is what some
functions return when an allocation fails, and the default headers of a response that was compiled before it was
sent.

- **The core of the 1.9.2,** see its entry in `incompatibilities.md` of `core`: the functions that create
  (`cerver_create ()`, `client_create ()`, `connection_create_empty ()`, `client_connection_create ()`,
  `str_new ()`, `str_allocate ()`, `str_create_from_bytes ()`) return NULL when a part of theirs can not be
  allocated; the drain waits its timeout once; `cerver_update_uptime ()` is deprecated. A web cerver without its
  `HttpCerver` is not returned either.
- **A response compiled without a request has no default headers:** `http_response_compile ()`,
  `http_response_compile_header ()` and the responses that they compile (`oki_doki` and the other globals, the
  `http_response_json_*` that do not send) get the default headers (`http_cerver_add_responses_header ()`) of the
  cerver that sends them, added when they are sent, and only the ones that the response does not have. They had the
  ones of the first HTTP cerver that was alive when they were compiled (none if it was compiled before it). With one
  HTTP cerver in the process, the response has the same headers, but the defaults come after the ones of the
  response; a 304 keeps only the defaults that a 304 keeps (`Cache-Control`, `Content-Location`, `ETag`,
  `Expires`).
- **The failure paths of a request,** when an allocation fails: a receive without its parser or its request is not
  created and its connection is dropped (`http_receive_create ()` returns NULL); a request whose url or query could
  not be allocated is answered with 500; a multipart part that could not be added is answered with 500 (they read
  a NULL or lost the part). OpenSSL's errors of a signature or a verification are released (they stayed in the
  queue of the thread).
- **The return values without a qualifier:** 20 functions returned a `const` scalar (`http_request_get_method ()`,
  `http_receive_get_sock_fd ()`, the getters of `multipart.h`…), which an app built with `-Wextra -Werror`
  rejected. The binary interface is the same.

## 2.0b-78 (from 2.0b-77)

The core of the 1.9.1 of `core` and the fixes of HTTP that the 3.0 found. The ABI, the exported symbols and the wire
do not change, but some functions return another value or send other headers.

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
- **The file stats of a route only count the files** of a multipart request: a value, or a file input without a file,
  was counted in `min_file_size`, `max_file_size` and `sum_file_size` (the smallest file of every form with a value)
- **The uptime of `/cerver/info` and of `cerver_uptime_seconds` is computed for each response**: they do not write the
  `uptime` of the `CerverInfo` anymore, which the threads wrote at the same time without a lock
- `n_limited_requests` and `n_timeout_requests` of `HttpCerver` are counted with atomics like every other counter
  (they were counted under the mutex of the cerver and read without it)

## 2.0b-77 (from 2.0b-76)

The port of the Release 1.9 of `core` and the backlog of HTTP: the wire does not change, but some structs grow (a
binary that allocates them itself is built again) and some functions change what they do.

- **A send that times out ends its connection:** a send to a peer that does not read in all its send timeout (or the
  deadline of an HTTP response) leaves it with a part of what was sent, so its socket is shut down: the thread that
  receives the connection ends it, and the next sends fail at once (EPIPE) instead of waiting each one for its own
  timeout. **New:** `socket_end_on_send_timeout ()` (`CERVER_PRIVATE`)
- **`Thpool` grows** at its end with `waiter`, `num_threads_waiting` and `waiter_wakes`, the waiter of the 2.1b-19:
  without one, the thpool works as before. **New:** `ThpoolWaiter`, `ThpoolWaited`, `thpool_set_waiter ()` and
  `thpool_get_num_threads_waiting ()` (`CERVER_PRIVATE`)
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

## 2.0b-76 (from 2.0b-75)

The ports of the 2.1b-17 (`nightly`) and of the 3.0b-4 (`labs`) and the names of `json.c`: `Thpool` has a new field
at its end (a binary that allocates a `Thpool` itself is built again), the rest keeps its ABI.

- **`Thpool` has `queue_awaited`** at its end, the count of the jobs in its queue that `thpool_has_queued ()` reads
  without the mutex of the queue. **New:** `thpool_has_queued ()`
- `http_response_compile ()` of a response whose header could not be allocated compiles only its data (it copied
  from the NULL header)
- The parameters of `json.h` and of `json/private.h` have full words (`format`, `arguments`, `message`,
  `buffer_length`, `string`, `length`, `pointer`, `precision`), like the names inside `json.c`; the functions, the
  types and what they do are the same
- The docs of `cerver_stop_request ()` and `cerver_shutdown ()` say what they do since the 2.0b-75 (its stop pipe):
  the request is async-signal-safe, and the shutdown too without `CERVER_DEBUG`
- `test/http/disconnect.c` drains the half-closed clients of a batch while the rest of it starts (one that was
  already cut kept its response unread under a loaded machine)

## 2.0b-75 (from 2.0b-74)

The fixes of the audit of the code, the ones of the core of the 1.9b-2 (`core`) and the ones of HTTP: the wire of
HTTP changes for the videos (RFC 9110), some structs change their fields (a binary built with the 2.0b-74 is built
again) and some functions change what they do.

**HTTP**

- **The videos follow RFC 9110:** `http_response_handle_video ()` answers a request without a Range (or with an
  invalid one, like `bytes=9-1`) with 200 and the whole video (it answered 206 with an end of -1), the last byte of
  `bytes=N-M` is included (it sent one byte less) and a range never goes after the end of the video, and a range that
  starts after its end gets 416 with a Content-Range of the size of the video (it got a 206)
- `http_endpoint_set_custom_data ()` and `http_group_set_custom_data ()` delete the custom data that they replace,
  when it is another pointer
- `http_response_get ()` is NULL without an HTTP cerver (it crashed), and `http_response_return ()` and
  `http_cerver_auth_jwt_delete ()` release what the pool does not take (they lost it)
- `http_request_set_dirname ()` keeps a directory of `REQUEST_DIRNAME_SIZE - 1` characters whole (it cut its last
  one)
- The timeouts of the HTTP cerver do not warn when they are not a power of 2 (a request timeout of 300 s warned)
- A pair of a query or an attribute of a multipart header without memory is not added (they wrote in NULL)
- `thirdparty.md` has multipart-parser-c (MIT), the base of the parser of `http/requests/multipart.c`

**The core (the 1.9b-2 of `core`)**

- **The structs change:** `Cerver` has `stop_pipe[2]` instead of `stop_mutex` / `stop_cond` (the stop wakes the
  sleeps with a pipe, so `cerver_shutdown ()` can be called from a signal handler) and no `auth_packet` (it was not
  used); `CerverStats` has `threshold_start`; `JobQueue` has `requests` instead of `waiting`, `requested_id` and
  `requested_job` (each thread in `job_queue_request ()` has its own request); `CerverEvent`, `CerverEventData`,
  `CerverErrorEvent` and `CerverErrorEventData` have `shared_args` at their end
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
  `-D _GNU_SOURCE` stops with an `#error` that says so, even when it includes cerver first (48 of the 85 headers
  of the core include their system headers before `config.h`); g++ defines it, gcc and clang do not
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

## 2.0b-74 (from 2.0b-73)

The structure, the documentation and the license of the other lines (`core` 1.9b-1, `labs` 3.0b-3): every header
changes its path and the functions with `_by_` are named with `_with_`; the wire does not change.

- **The license is Apache-2.0** (`LICENSE.md`, `NOTICE`, `thirdparty.md`)
- **Every include changes:** the core in `core/`, `admin/`, `auth/`, `client/`, `connection/`, `files/`, `handler/`,
  `load/`, `network/`, `packets/`, `system/`, the files that the 1.9b-1 of `core` lists; HTTP in `http/core/` (the
  `HttpCerver`, split in `http`, `pairs`, `public`, `routes`, `uploads`, `limits`, `settings`, `stats`, `admin`,
  `handler`, with `custom`, `metrics` and `utils`), `http/headers/` (`types`, `header`, `buffer`),
  `http/requests/` (`request`, `method`, `url`, `multipart`, `content`), `http/responses/` (`response`, `status`,
  `stream`, `compression`, `conditional`, `date`), `http/routes/` (`tree`, `route`, `middleware`, `validator`),
  `http/security/` (`auth`, `origin`, `proxy`) and `http/parser/http_parser.h`; `json/` and `jwt/` do not change.
  There are no headers with the old paths
- **`<cerver/cerver.h>` is the umbrella of the core and `<cerver/http/http.h>` the one of HTTP**; the `HttpCerver`
  is declared in `cerver/http/core/http.h`
- **Headers that are not installed anymore:** `cerver/http/admin.h`, `cerver/http/compatibility.h` and
  `cerver/http/recycle.h` (their functions are `CERVER_PRIVATE`, still exported) are in `src/`
- **The functions with `_by_` are named with `_with_`:** the ones of the core of the 1.9b-1 and
  `http_content_type_with_extension ()`, `http_content_type_with_mime ()`,
  `http_content_type_mime_with_extension ()` and `http_header_type_with_string ()`
- **New:** `cerver/crypto/random.h` with `cerver_crypto_random_bytes ()`, the random bytes of the session ids
- The headers are documented with Doxygen (`make docs`, `Doxyfile`, `Dockerfile.docs`, the `docs` job of
  `build.yml`), and every clang build adds `-Wdocumentation`
- The tests binaries follow the folders (`test/bin/connection`, `files`, `handler`, `load`, `network`, `packets`,
  `system`, `crypto`); `test/http/` has the subfolders of `src/cerver/http/` in the same `test/bin/http`; the
  handler pair is `cerver/handler`

## 2.0b-73 (from 2.0b-72)

The fixes that the documentation of the headers found in the other lines (`labs` 3.0b-3, `core` 1.9b-1), each one with
its test. The API, the structures and the wire are the ones of 2.0b-72; what changes is what some calls return.

- `cerver_start (NULL)` returns 1, it dereferenced the NULL cerver; `cerver_set_admin_enable ()` called again keeps the
  admin cerver that the cerver already has (and returns 0), it created another one and lost the first
- Two threads that end the same connection (a client teardown and its reconnection thread) never both end it: the
  active flag of a connection is read and written with `__atomic` (a data race with TSan)
- With a NULL argument they fail or keep the current value instead of crashing: `connection_set_name ()`,
  `connection_set_values ()`, `client_set_name ()`, `client_get_by_session_id ()`, `packet_send ()`,
  `packet_send_unsafe ()`, `packet_send_split ()`, `packet_send_pieces ()`, `str_contains ()` (-1),
  `c_string_concat ()`, `bool_value_from_string ()`, `xtoi ()`, `cerver_log_with_date ()`, `job_reset ()`,
  `lobby_summary_packet_create ()`, `admin_get_by_session_id ()`, `admin_cerver_get_n_handlers_alive ()` (before the
  admin cerver starts), `balancer_get_type ()` (`BALANCER_TYPE_NONE`), `balancer_service_get_status ()`
  (`SERVICE_STATUS_NONE`), `avl_is_not_empty ()` (false), the HTTP custom data and receive getters,
  `http_content_type_by_*` and the CORS, Content-Range and send methods of the responses (1);
  `packet_send_to_socket ()`, `packet_generate ()` and `game_type_add_lobby_config ()` return 1 with a NULL argument
  (they returned 0)
- `sock_set_timeout ()` returns 1 on error (it returned -1); `random_int_in_range ()` includes both limits (also when
  they are equal or reversed); `c_string_remove_sub_after_token_with_idx ()` returns NULL without the token
- `str_set ()` and `str_set_with_args ()` do not change a String without `max_len` (they overflowed it);
  `str_n_copy ()` and `str_n_replace_with ()` keep the real length of a shorter source; `str_split ()` counts its
  tokens and returns NULL for a String of only delimiters
- `arena_alloc ()` fails with the sizes that wrap around; `packet_append_data ()` fails when the size wraps;
  `packet_set_packet ()` releases the copy of a packet that was a reference; `c_string_create_with_ptrs ()` and
  `c_string_n_copy ()` (with 0) do not write out of their buffers; `receive_handle_new ()` starts without received
  bytes
- The lengths of `http_cerver_generate_uploads_path ()` and `http_multi_part_set_generated_filename ()` are the ones of
  the truncated value; `http_origin_init ()` ends a truncated origin; `http_response_set_data ()` does not free the data
  of a reference; `http_cerver_register_admin_file_system ()` fails without a path; the pairs without a key or a value
  are skipped
- `test/performance.sh` measures the allocations of the requests inside the same server, between two snapshots of
  valgrind (`vgdb`), with a slack of the connections that the free lists can still create

## 2.0b-72 (from 2.0b-71)

The rest of the review of the requests: limits, defaults and the targets of a request.

- The default request timeout is `HTTP_CERVER_DEFAULT_REQUEST_TIMEOUT` = 300 secs, it was 0 (no timeout): a request
  whose body takes longer is answered with 408. `http_cerver_set_request_timeout (http_cerver, 0)` keeps the
  behavior of before. The setter warns about a value that is not a power of 2, the default included
- A header that is not one of the HTTP headers map (a custom header) fits up to the limit of
  `http_cerver_set_max_custom_header_size ()` (new), by default `HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE`
  (8192 bytes): the limit was 512 bytes without a setting, so a request with a longer one that got a 431 is
  handled now. `HTTP_CUSTOM_HEADER_VALUE_SIZE` was removed
- The trailers of a chunked body count for `max_header_size` and for `max_headers`: a request whose headers and
  trailers exceed them is answered with 431 (the trailers had no limit). They are still not kept
- The spaces and tabs after the value of a header are not part of the value (`Accept: text/plain  ` is
  `text/plain`), they were kept
- A target in absolute form (`GET http://host/path?query HTTP/1.1`) is routed by its path, and the fragment of a
  target (`/path#fragment`) is not part of its path nor of its query: both went to the catch all handler
- `Range: bytes=-N` is the range of the last N bytes of the file: `http_request_get_bytes_range ()` returns
  `true` with the new `HTTP_RANGE_TYPE_SUFFIX` (4), `start` 0 and the number of bytes in `end`, and
  `http_response_handle_video ()` sends them (the 2.0b-71 ignored the header). `bytes=-0` is ignored
- `HttpCerver` (ABI): new `max_custom_header_size` after `max_file_size`
- The joined value of a repeated header in a request with an arena has its capacity in `String.max_len` (it was 0)
- `test/performance.sh` counts the allocations of 1024 requests without rounding them, and fails when its server
  or its load fail; the long fuzzing of `scheduled.yml` is a job for each target

## 2.0b-71 (from 2.0b-70)

Fixes of the HTTP responses and requests. No public signature changes.

- A header of a response that does not fit in its `HTTP_HEADER_VALUE_SIZE` (256) bytes, with its name and its line
  end, is rejected: `http_response_add_header ()`, `http_response_add_custom_header ()` and
  `http_cerver_add_responses_header ()` return 1, the response keeps the header that it had and a warning is logged.
  They returned 0 and the header was sent cut, with the bytes that followed it in memory
- A formatted value of `http_response_add_custom_header ()` that does not fit in `HTTP_HEADER_ACTUAL_SIZE` (128) is
  rejected too, it was cut: the `Location` of a redirect to a path longer than that is not sent
- A preflight whose `Access-Control-Request-Headers` do not fit in a header is answered without
  `Access-Control-Allow-Headers`
- The query and the values of a `application/x-www-form-urlencoded` body are split by `&` and `=` before each key and
  each value is decoded: `?key=a%26other%3D1` is one value, `a&other=1`, it was `key=a` and `other=1`; an escaped NUL
  ends its own value and not the rest of the query. A client that escapes the whole body of a form, with its `=` and
  its `&` (`name%3Dvalue%26other%3D1`), is not understood anymore: only the keys and the values are escaped, as
  `test/client/web/api.c` does now
- `http_request_get_bytes_range ()` returns `false` and does not change the bytes range for a `Range` that does not
  start at a position (`bytes=-500`, `bytes=-`, another unit, a value without numbers): they crashed or were read as a
  range. A range needs its `-`: `bytes=5` is ignored, it was read as `bytes=5-`
- The fuzzers stop at the first undefined behavior that UBSan finds (`-fno-sanitize-recover=undefined`), they kept
  running and passed
- `http_response_header_set_with_type ()` and `http_response_header_set_with_type_and_args ()` (private) return `u8`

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

## 1.9.10 (from 1.9.9)

The players of the clients that end. The ABI and the wire do not change, a 1.9.10 talks with a 1.9.9, and
`libcerver.so` exports the same symbols.

- **A client that is ending does not get a player:** `lobby_join ()` returns 1 and `lobby_create ()` returns NULL. The
  action of `CERVER_EVENT_LOBBY_LEAVE` can still join a client that is not ending to another lobby, or create one for it.
- **A client with a connection in a lobby does not create another one:** `lobby_create ()` returns NULL.
- When the cerver rejects a connection and its client has no other one, its player leaves the lobby, with
  `CERVER_EVENT_LOBBY_LEAVE`.
- `drop_client` of a `Client` is only set by the cerver, when the client is ending.

## 1.9.9 (from 1.9.8)

The requests for files of a custom cerver, the events that run once and the players of the lobbies. The ABI and the wire
do not change, a 1.9.9 talks with a 1.9.8, and `libcerver.so` exports the same symbols.

- **A `CERVER_TYPE_CUSTOM` handles the requests for files only with a `FileCerver`:** its data is a `FileCerver` that was
  set with `cerver_set_cerver_data ()` and `file_cerver_delete ()`. With any other data, or without it, the request is
  answered with `CERVER_ERROR_GET_FILE`, as in the types of cerver that do not have files.
- **An event with `drop_after_trigger` is unregistered before its action runs,** also the error events: the action runs
  once with any number of threads, and it can register another one for the same type, that is kept.
- An action can unregister or replace its own event, and other threads can do it while it runs: its arguments are
  deleted when the last trigger that uses them ends.
- **All the connections of a player are of its lobby,** also the ones that its client adds after it joined: with
  `CERVER_HANDLER_TYPE_POLL` the thread of the lobby receives from them, and with both handler types the player leaves
  the lobby when any of them ends.
- **The players of a lobby are released when `lobby_teardown ()` ends,** a reference to the lobby does not keep them.
  The end of the game type and `CERVER_EVENT_LOBBY_DESTROY` read them with `game_cerver_lock ()`.

## 1.9.8 (from 1.9.7)

The connection of the failed authentication events. The ABI and the wire do not change, a 1.9.8 talks with a 1.9.7, and
`libcerver.so` exports the same symbols.

- **The failed auth events have no connection when it was dropped:** `CERVER_EVENT_CLIENT_FAILED_AUTH` and
  `CERVER_EVENT_ADMIN_FAILED_AUTH` have a NULL `connection` after the last try of `max_auth_tries`, with credentials and
  with session tokens, so an action has to check it before it uses it.

## 1.9.7 (from 1.9.6)

The files that are received: a deadline for their next bytes, and what happens to the ones that fail. The ABI and the
wire do not change, a 1.9.7 talks with a 1.9.6, and `libcerver.so` exports the same symbols.

- **The next bytes of a received file have a deadline:** 4 times the receive timeout of its socket (`SO_RCVTIMEO`), or
  20 seconds when the socket has none, as with `CERVER_HANDLER_TYPE_POLL` or in a client with an update timeout of 0. It
  starts again with every byte that is received.
- **A received file that fails with bytes still to come ends its connection,** in a cerver and in a client, and what the
  connection already received is discarded, because what follows can not be told apart from the packets. A path that
  `file_receive_actual ()` can not open leaves the connection as it was, so its caller can try another one.
- **A received file whose last bytes can not be written is an error,** and the file is removed.

## 1.9.6 (from 1.9.5)

More than one address where a cerver listens, the drain of a thpool with a deadline and a linear sanitize. The wire does
not change, a 1.9.6 talks with a 1.9.5, and `libcerver.so` only adds symbols, but two structs are bigger.

- **`Cerver` and `Connection` have new fields at their end** (`listeners`, `n_listeners`, `listening_port` and
  `accepted_connections`; `listener`): the offsets of the others do not change, their sizes do, so a binary that
  allocates or embeds them, and a binding with their layouts, has to be built again.
- **A cerver can listen in more than one address (#39):** `cerver_listener_add ()`, before `cerver_start ()` and only
  with TCP; `cerver_get_n_listeners ()`, `cerver_listener_get_port ()`, `cerver_listener_get_accepted ()` and
  `connection_get_listener ()`. A cerver without them works as before. With them the start is all or nothing, and with
  `CERVER_HANDLER_TYPE_THREADS` the main socket is also non blocking, and any signal with a handler that arrives to the
  thread of `cerver_start ()` stops the cerver, also with `SA_RESTART`, as with `CERVER_HANDLER_TYPE_POLL`.
- **The report that a client gets has the port of the main listener,** also when it connected to another one.
- **A cerver with the port 0 logs the port that the kernel gave it,** and `Cerver::address` has it; `Cerver::port` keeps
  the 0. They had the 0, so nobody could read the port.
- **`thpool_drain_until ()`** drains with a deadline of `CLOCK_MONOTONIC`: one that already passed does not wait and
  rejects the queued jobs. `thpool_drain ()` does not change, its 0 is still without a limit.
- **`files_sanitize_filename ()` and `files_sanitize_complete_filename ()` take a linear time,** with the same results: a
  name of 1 MB of bytes to remove took minutes.

## 1.9.5 (from 1.9.4)

The names of the received files and the documentation. The ABI and the wire do not change, a 1.9.5 talks with a
1.9.4, and `libcerver.so` exports the same symbols, but a received file never overwrites another one.

- **A received file is opened with `O_EXCL`:** `file_receive_actual ()` does not open a path that already exists, it
  leaves it as it was and returns 1; it opened it with `O_TRUNC` and overwrote it.
- **The default upload handler of a files cerver tries another name while the one before exists:**
  `<time>-<random>-<filename>`, with another random number from 0 to `FILE_RECEIVE_NAME_RANDOM_MAX` (1000), up to
  `FILE_RECEIVE_NAME_ATTEMPTS` (8) names, both in `files/receive.h`. Two uploads of the same name in the same second
  that got the same number overwrote each other (1 of each 1001 times); now the second one takes another number, and
  when every name exists the upload fails like one that could not be saved.
- **The files that a client receives are saved as `<time>-<random>-<filename>`,** like the uploads of a files cerver,
  with the same retry; they were `<time>-<filename>`, so two files of the same name in the same second overwrote each
  other, always. An app that built the path of a received file from its name has to take it from `saved_filename`
  (the argument of the `file_upload_cb`).
- **`files_sanitize_filename ()` and `files_sanitize_complete_filename ()` do not change,** they are documented: they
  remove (not replace) the spaces, every byte that is not ASCII and the punctuation other than `-`, `_` and `.` (and
  `/`), so different names can end up the same, or empty.

## 1.9.4 (from 1.9.3)

The pending fixes of the core before the 2.0. The ABI and the wire do not change, a 1.9.4 talks with a 1.9.3, but
some setters release what they replace, and some functions return another value.

- **The setters of the data release the data that they replace:** `cerver_set_cerver_data ()`, `player_set_data ()`,
  `lobby_set_game_settings ()` and `lobby_set_game_data ()` release the value that was set before with its delete, or
  with `free ()` without one, like the teardown does; the same value again is kept. They replaced it without
  releasing it, so an app that kept using the old value, or released it after setting a new one, releases it once now
  (it leaked before). `cerver_set_cerver_data ()` on a game or a files cerver releases its game or its files cerver.
- **`xtoi ()` takes the value without sign:** 8 hex digits fill the int (`FFFFFFFF` is -1) and more keep the last 8;
  they overflowed the signed int, which is undefined.
- **`c_string_trim ()` takes a NULL string** (it returns NULL), and `c_string_remove_sub_after_token ()` and
  `c_string_remove_sub_after_token_with_idx ()` return NULL with a NULL sub when one of their copies can not be
  allocated (they returned the sub with a NULL result).
- **`job_queue_start ()` creates the thread once also when many threads start the queue at the same time** (each one
  could see it stopped), and it returns 1 for a NULL queue, as its code always did (its documentation said 0).
- **The stats are updated with atomics in every thread:** the ones of a files cerver, of the files of a client, of the
  packets of a client and a connection (with `CLIENT_STATS` and `CONNECTION_STATS`) and of the admin cerver. The
  structs do not change.
- **The stats requests can ask for some fields (§49 #12):** `client_request_cerver_stats_with_fields ()` sends a
  `CerverStatsRequest` (`cerver_stats_request_schema`, in `core/serialization.h`) with the `CerverStatsField` bits
  of the fields; the `CerverStatsSummary` of the answer has the others in 0. A request without data asks for every
  field, so a 1.9.3 client gets the same answer; a 1.9.3 cerver does not read the request and answers every field;
  a request that is not a `CerverStatsRequest` is answered with an error packet (`CERVER_ERROR_PACKET_ERROR`).
- **`cerver_shutdown ()` does not log**, so a signal handler can call it with `CERVER_DEBUG`; `cerver_start ()` logs
  the stop in its thread, and a start that fails logs it with the errno of the step that failed.
- **The scoreboard checks the copies of its names:** `game_score_add_player ()` returns 1 and adds nothing when the
  name can not be copied (it registered the player with a NULL name, that the next remove read),
  `game_score_add_scoreType ()` adds nothing, and `game_score_create ()` returns NULL when the copy of a type fails.
- **A fd of a poll without its client or its connection is not read:** when another thread removed them while the
  poll was waiting, the receive had no socket and the poll read from it, which crashed the cerver; now it is closed
  like a rogue fd.
- **`htab_print ()` takes the mutex of the table.** The parameters of the scores of `game/score.h` are `const char *`.
- **The analyzers:** ten of their sixteen suppressions are gone, the code that they warned about was rewritten (two
  were the bugs above); `test/suppressions.txt` keeps six false positives.

## 1.9.3 (from 1.9.2)

Three additions that are off by default, so a 1.9.3 behaves like a 1.9.2 until an app enables them. Nothing is removed
and no field moves: the new fields go at the end of `Cerver` and `Client`, which grow (a binary that allocates them
itself is built again, cerver allocates both).

- **The stats of a cerver for its clients (#54):** `CERVER_PACKET_TYPE_STATS` (a new row of
  `CERVER_PACKET_TYPE_MAP`), `cerver_set_stats_requests ()` and `client_request_cerver_stats ()`; the answer is a
  `CerverStatsSummary` (`cerver_stats_summary_schema`, in `core/serialization.h`) that `CLIENT_EVENT_CERVER_STATS`
  gets as its response data. A cerver without the option ignores the request like any cerver packet from a client,
  so a 1.9.3 client talks with a 1.9.2 cerver (it gets no answer), and a connection on hold never gets them.
- **The resync of a corrupted stream (#211):** `cerver_set_receive_resync ()` and `client_set_receive_resync ()`.
  With it, a header that does not decode or an invalid size continues at the next valid header of the received
  buffer instead of closing the connection; the bad bytes are one bad packet. Without it (the default), the
  connection is closed as before.
- **SHA-256 with the SHA-2 instructions of ARMv8 (#238):** `sha256_calc ()` uses them when the processor has them
  (`getauxval ()`), the same hashes, about 6.8 times faster on the machine of the tests; the other processors keep
  the scalar code (the SHA-NI of x86 is not there yet).

## 1.9.2 (from 1.9.1)

The ports between the lines and the backlog of the 1.9.1. The ABI and the wire do not change, a 1.9.2 talks with a
1.9.1, but some functions return NULL where they returned an object that was missing a part, and the drain waits
less.

- **The functions that create return NULL when an allocation of theirs fails:** `cerver_create ()` without the info,
  the stats or the data of a game or a files cerver; `client_create ()` without the list of its connections;
  `connection_create_empty ()` (and `connection_create ()`, `connection_create_complete ()`) without its socket;
  `client_connection_create ()` when the connection can not be registered to its client. They returned the object
  without that part, and the next use read a NULL (the connection whose register failed was lost, with its socket).
  `str_new ()`, `str_allocate ()` and `str_create_from_bytes ()` return NULL when the characters can not be
  allocated: they returned a String with a NULL `str` (and its `len`), that no method checks.
- **The drain of a cerver waits its timeout once:** the connections in the thpool and the ones in their own threads
  share the deadline of `cerver_teardown ()`, so a drain and its grace take their timeouts, not twice them. The
  waits of a `ThreadGroup` use the monotonic clock: a jump of the clock of the system does not move them.
- **`cerver_update_uptime ()` is deprecated** (`CERVER_PRIVATE`, nothing calls it): `CerverInfo::uptime` is not
  updated, the uptime of a running cerver is `time (NULL) - time_started`.
- **The build:** `RECYCLE=0` builds without the recycled objects, like a sanitizer, so `test/faults` sees every
  allocation. `test/headers.sh` compiles each installed header on its own with `-Wall -Wextra -Werror`.

## 1.9.1 (from 1.9)

A fix of the reads that a client makes in its own thread, without the update thread of the connection. The ABI and
the wire do not change, but these functions return another value, and keep their connection, when the cerver closes it.

- **`client_connect_to_cerver ()` returns 1 when the info of the cerver can not be read** (the cerver closes the
  connection or sends CLOSE_CONNECTION first). It returned 0 after the read had ended the connection and freed it.
  Now the connection is only closed and stays registered to the client, like one whose connect failed, and
  CLIENT_EVENT_CONNECTION_FAILED is triggered. The caller connects it again or ends it with
  `client_connection_end ()`. The balancer resets the connection of a service for its next attempt, which used to
  be a use after free.
- **`client_request_to_cerver ()` and `client_request_to_cerver_async ()` keep the connection** when its response
  can not be read: it is only closed, and the app ends it (it was ended and freed by the read). The sync request
  returns 1 when the connection is closed, also when the response was a CLOSE_CONNECTION. The async one triggers
  CLIENT_EVENT_CONNECTION_DATA with the connection closed.

## 1.9 (from 1.9b-3)

The release of the 1.9: the backlog of the core and the ports of the other lines to the files of the core, so they
are the same in the four lines. The wire does not change, a 1.9 talks with a 1.9b-3, but some structs grow (a binary
that allocates them itself is built again) and some functions change what they do.

- **A send that times out ends its connection:** a send to a peer that does not read in all its send timeout leaves
  it with a part of the packet, so its socket is shut down: the thread that receives the connection ends it, and the
  next sends fail at once (EPIPE) instead of waiting each one for its own timeout (a peer that never reads held a
  thread N × the timeout). It applies to the packets, the files and the balancer. **New:**
  `socket_end_on_send_timeout ()` (`CERVER_PRIVATE`)
- **`Thpool` grows** at its end with `waiter`, `num_threads_waiting` and `waiter_wakes`, the waiter of the 2.1b-19:
  without one, the thpool works as before. **New:** `ThpoolWaiter`, `ThpoolWaited`, `thpool_set_waiter ()` and
  `thpool_get_num_threads_waiting ()` (`CERVER_PRIVATE`)
- **The events and errors of a client share their arguments** like the ones of the cerver since the 1.9b-2:
  `ClientEvent` and `ClientEventData` have `shared_args` and `shared_response` at their end, `ClientError` and
  `ClientErrorData` have `shared_args`. An event or an error that is replaced or unregistered while the thread of a
  trigger still runs keeps its arguments (and its response) until that trigger releases its data (they were
  released at once); a thread that can not be created releases its data
- **`files_create_dir ()` of a directory that exists returns 0** (it returned 1 with a warning); a path that exists
  and is not a directory returns 1
- **`file_n_read ()` sets `n_read`** to the bytes that were read (it added them to its value), and it can be NULL
- **`file_receive_actual ()` removes a file that fails** after it was opened (it was left partially written)
- `files_image_get_type ()` and `files_image_get_type_from_file ()` find a BMP by its bytes (it was never found)

## 1.9b-3 (from 1.9b-2)

The port of `thpool_has_queued ()` of the 2.1b-17 (`nightly`), so `threads/thpool.c` is the same in the four lines:
`Thpool` has a new field at its end (a binary that allocates a `Thpool` itself is built again), the rest keeps its
ABI and the wire does not change.

- **`Thpool` has `queue_awaited`** at its end, the count of the jobs in its queue that `thpool_has_queued ()` reads
  without the mutex of the queue. **New:** `thpool_has_queued ()`
- The docs of `cerver_stop_request ()` and `cerver_shutdown ()` say what they do since the 1.9b-2 (its stop pipe):
  the request is async-signal-safe, and the shutdown too without `CERVER_DEBUG`

## 1.9b-2 (from 1.9b-1)

The fixes of the audit of the code: the wire does not change, a 1.9b-2 talks with a 1.9b-1, but some structs change
their fields (a binary built with the 1.9b-1 is built again) and some functions change what they do.

- **The structs change:** `Cerver` has `stop_pipe[2]` instead of `stop_mutex` / `stop_cond` (the stop wakes the
  sleeps with a pipe, so `cerver_shutdown ()` can be called from a signal handler) and no `auth_packet` (it was not
  used); `CerverStats` has `threshold_start`; `JobQueue` has `requests` instead of `waiting`, `requested_id` and
  `requested_job` (each thread in `job_queue_request ()` has its own request); `CerverEvent`, `CerverEventData`,
  `CerverErrorEvent` and `CerverErrorEventData` have `shared_args` at their end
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
  `-D _GNU_SOURCE` stops with an `#error` that says so, even when it includes cerver first (48 of the 85 headers
  include their system headers before `config.h`); g++ defines it, gcc and clang do not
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

## 1.9b-1 (from 1.8.2)

The structure of the tree of the 3.0 (`labs` 3.0b-2), its documentation and its license: every header changes its
path and the functions with `_by_` are named with `_with_`; the wire does not change, a 1.9b-1 talks with a 1.8.2.

- **The license is Apache-2.0** (`LICENSE.md`, `NOTICE`); `thirdparty.md` lists the code of other projects that cerver
  includes (sha-2 and fastbase64), with their licenses
- **Every include changes:** the headers are in folders by domain (`core/`, `admin/`, `auth/`, `client/`,
  `connection/`, `files/`, `handler/`, `load/`, `network/`, `packets/`, `system/`), e.g. `cerver/client.h` is
  `cerver/client/client.h`, `cerver/auth.h` is `cerver/auth/auth.h`, `cerver/sessions.h` is `cerver/auth/sessions.h`,
  `cerver/balancer.h` is `cerver/load/balancer.h`, `cerver/receive.h` is `cerver/handler/receive.h`,
  `cerver/socket.h` is `cerver/network/socket.h`, `cerver/serializer.h` is `cerver/packets/serializer.h`,
  `cerver/timer.h` is `cerver/system/timer.h` and `cerver/game/gametype.h` is `cerver/game/types.h`;
  `cerver/config.h` and `cerver/version.h` stay on top. There are no headers with the old paths
- **The big headers are split in parts,** and the main header of a module does not include its parts: a program
  that used `cerver_start ()` with `cerver/cerver.h` now includes `cerver/core/start.h` (or the umbrella). The parts
  are `cerver/core/{types,info,data,handler,start,update,end,report,serialization}.h`,
  `cerver/admin/{cerver,stats,lifecycle,handler,poll}.h`, `cerver/auth/hold.h`,
  `cerver/client/{events,connect,requests,handler}.h`,
  `cerver/connection/{stats,data,lifecycle,end,registry,update,send}.h`,
  `cerver/files/{cerver,images,send,receive}.h`, `cerver/load/{stats,service,start,route,end}.h` and
  `cerver/packets/header.h`
- **`<cerver/cerver.h>` is now the umbrella of the core:** it includes every public header. The `Cerver` is declared
  in `cerver/core/cerver.h`; a program that included `cerver/cerver.h` still compiles, with more headers
- **The functions with `_by_` are named with `_with_`:** `admin_comparator_with_id ()`,
  `admin_get_with_session_id ()`, `admin_get_with_sock_fd ()`, `admin_remove_connection_with_sock_fd ()`,
  `cerver_poll_get_idx_with_sock_fd ()`, `client_get_with_session_id ()`, `client_get_with_sock_fd ()`,
  `client_remove_connection_with_sock_fd ()`, `connection_get_with_sock_fd_from_admin ()`,
  `connection_get_with_sock_fd_from_client ()`, `connection_get_with_sock_fd_from_on_hold ()`,
  `dlist_merge_two_with_condition ()`, `dlist_remove_with_condition ()`, `dlist_split_with_condition ()`,
  `file_send_with_fd ()`, `files_image_get_type_with_extension ()`, `game_type_get_with_name ()`,
  `lobby_search_with_id ()`, `player_comparator_with_id ()` and `player_get_with_sock_fd_list ()`
- **New:** `cerver/crypto/random.h` with `cerver_crypto_random_bytes ()`, the random bytes of the kernel that the
  default session ids use (it was a static function of `sessions.c`)
- The header guards follow the paths (`_CERVER_CORE_CERVER_H_`, `_CERVER_CLIENT_CLIENT_H_`, …); `_CERVER_H_` is the
  umbrella. The internal declarations of the parts are in `src/cerver/<module>/internal.h`, never installed, and the
  build adds `-I src`
- `cerver_start (NULL)` returns 1, it dereferenced the NULL cerver; `cerver_set_admin_enable ()` called again keeps
  the admin cerver that the cerver already has (and returns 0), it created another one and lost the first
- **The fixes that the documentation found** (each one with its test), that change what a call returns:
  - with a NULL argument they fail or keep the current value instead of crashing: `connection_set_name ()`,
    `connection_set_values ()`, `client_set_name ()`, `client_get_with_session_id ()`, `packet_send ()`,
    `packet_send_unsafe ()`, `packet_send_split ()`, `packet_send_pieces ()`, `str_contains ()` (-1),
    `c_string_concat ()`, `bool_value_from_string ()`, `xtoi ()`, `cerver_log_with_date ()`, `job_reset ()`,
    `lobby_summary_packet_create ()`, `admin_get_with_session_id ()`, `admin_cerver_get_n_handlers_alive ()` (before
    the admin cerver starts), `balancer_get_type ()` (`BALANCER_TYPE_NONE`), `balancer_service_get_status ()`
    (`SERVICE_STATUS_NONE`) and `avl_is_not_empty ()` (false); `packet_send_to_socket ()`, `packet_generate ()` and
    `game_type_add_lobby_config ()` return 1 with a NULL argument (they returned 0)
  - `sock_set_timeout ()` returns 1 on error (it returned -1); `random_int_in_range ()` includes both limits (also
    when they are equal or reversed); `c_string_remove_sub_after_token_with_idx ()` returns NULL without the token
  - `str_set ()` and `str_set_with_args ()` do not change a String without `max_len` (they overflowed it);
    `str_n_copy ()` and `str_n_replace_with ()` keep the real length of a shorter source; `str_split ()` counts its
    tokens and returns NULL for a String of only delimiters
  - `arena_alloc ()` fails with the sizes that wrap around; `packet_append_data ()` fails when the size wraps;
    `packet_set_packet ()` releases the copy of a packet that was a reference; `c_string_create_with_ptrs ()` and
    `c_string_n_copy ()` (with 0) do not write out of their buffers; `receive_handle_new ()` starts without received
    bytes
- The headers are documented with Doxygen: `make docs` writes the reference in `reference/` (HTML and XML), with
  `Doxyfile`, `Dockerfile.docs` (Doxygen 1.9.8) and the `docs` job of `build.yml`, that fails with any warning; every
  clang build adds `-Wdocumentation -Wdocumentation-unknown-command -fcomment-block-commands=threadsafety`
- The tests binaries follow the folders: `test/bin/connection`, `files`, `handler`, `load` (balancer and routing),
  `network` (network, socket and udp), `packets`, `system` and `crypto` replace
  `test/bin/{connection,files,receive,balancer,routing,network,socket,udp,packets,system}`; the handler pair is
  `cerver/handler`; `test/test.h` scales the short timeouts with `TEST_TIME_SCALE` (valgrind and the sanitizers)

## 1.8.2 (from 1.8.1)

The wire and the ABI do not change: a 1.8.2 talks with a 1.8.1, and an application built with the 1.8.1 runs with it.

- `config.h` includes `<stdarg.h>`, `va_copy` is always the one of the compiler: without it, the fallback copied a `va_list` with `memcpy ()`, that in x86-64 copies the pointer of a `va_list` parameter and not the list
- `base64_encode_len ()`, `base64_decode_len ()` and `base64_encode_strlen ()` take their argument in parentheses: `base64_decode_len (size + 1)` divided the 1 before it added it to `size`
- A removed UDP peer is out of the stats of the cerver before `cerver_udp_peers_count ()` stops counting it (the count is released and acquired): the count dropped first, and a thread that waited for it could read the old stats
- New: `base64url_encode ()`, `base64url_decode ()`, `base64url_encode_length ()` and `base64url_decode_length ()`, the canonical base64url of RFC 4648 §5, and `CERVER_HIDDEN` in `config.h`; the beta and production workflows only clean the tests between gcc and g++ (`make clean-tests`)

## 1.8.1 (from 1.8)

The wire does not change: a 1.8.1 talks with a 1.8.

- The default session ids of `cerver_set_sessions ()` are `SESSION_ID_LENGTH` (64) hex characters of `SESSION_ID_RANDOM_BYTES` random bytes of the kernel (`getrandom ()`); they were the SHA-256 of the time and a random number, that could be guessed
- `cerver_set_sessions (cerver, NULL)` uses the default session id generator, it returned an error
- The data that an authenticate method sets in `AuthData.data` becomes the data of the new client (`client_set_data ()`), and without a new client it is released with its `delete_data`: it was never released, a method that released it by itself must stop doing it
- The data of a handler is released with its `data_delete` also when the handler never had a thread, like a direct handler or a handler of a cerver that never started; the handler releases it once
- With `cerver_set_multiple_handlers ()`, a direct handler (`handler_set_direct_handle ()`) runs in the thread that received the packet, its packets went to a queue that no thread took; the packets follow `cerver_set_app_handler_delete ()`
- `cerver_set_multiple_handlers ()` with 0 handlers or a second time is an error; `cerver_handlers_add ()` with an id that is not below the number of handlers or that already has a handler is an error, and the handler still belongs to the caller
- `cerver_get_n_handlers ()` can be called before the cerver starts (it crashed)
- `cerver_set_welcome_msg ()` with a `NULL` message is an error (it crashed); `cerver_set_receive_buffer_size ()`, `cerver_set_on_hold_receive_buffer_size ()`, `cerver_set_max_received_packet_size ()`, `connection_set_receive_buffer_size ()` and `admin_cerver_set_max_fds ()` ignore 0, and `admin_cerver_set_max_fds ()` ignores a call after the cerver started
- The registers, unregisters and triggers of the events and errors of a cerver and of a client fail with a type that is not below `CERVER_MAX_EVENTS`, `CERVER_MAX_ERRORS`, `CLIENT_MAX_EVENTS` or `CLIENT_MAX_ERRORS`: they wrote and read outside of their arrays
- An event or an error with `drop_after_trigger` gives its arguments to the data of its only trigger, that releases them with its `*_data_delete ()`; they were released when the event was dropped, while an action in its own thread still used them
- Changed fields (ABI): `CerverEventData` and `ClientEventData` (new `owns_action_args`), `CerverErrorEventData` and `ClientErrorData` (new `delete_action_args` and `owns_action_args`)
- A cerver that tears down sends `CERVER_PACKET_TYPE_TEARDOWN` to its clients before it shuts their connections down (it was sent after, so it never arrived), and a client that gets it triggers `CLIENT_EVENT_CERVER_TEARDOWN` and closes or reconnects only that connection, it used to stop the whole client
- A client triggers `CLIENT_EVENT_CERVER_INFO` when it gets the info of its cerver; an on hold connection that its client closes triggers `CERVER_EVENT_ON_HOLD_DISCONNECTED`, it triggered `CERVER_EVENT_ON_HOLD_DROPPED`
- A cerver that fails to bind, to listen or to set its socket options closes its socket once: the teardown closed the same fd number again, that could belong to another connection by then
- `connection_send_packet ()` deletes a packet that it can not queue, like with a connection without a send queue
- `file_read ()` sets the size to the bytes that it read, it set the size of the file, and it takes a `NULL` size
- `c_string_concat_safe ()` takes a `char *` destination, it was `const char *`
- A cerver that failed to start is released with `cerver_teardown ()`, the examples called the private `cerver_delete ()`
- New: `examples/start.c`, the echo cerver and client of the README, and `CLIENT_ARGUMENTS` in `test/pair.sh`; `.github/workflows/docs.yml` was removed, the wiki is published from the documentation repository

## 1.8 (from 1.8b-9)

The wire does not change: a 1.8 talks with a 1.8b-9.

- `files_create_recursive_dir ()` returns 0 for a path that already is a directory (it returned 1), also when another thread or process creates it at the same time; an empty path, `NULL` or a path that does not fit in `DIRNAME_DEFAULT_SIZE` returns 1 without creating anything (it was truncated)
- The sends of `socket_send_vector ()`, `socket_send_buffer ()` and `socket_send_file ()` end with their deadline also in a blocking socket: a send used to wait the `SO_SNDTIMEO` of the socket in each system call, now `sendmsg ()` uses `MSG_DONTWAIT` and waits for space in `poll ()`, and `sendfile ()` also waits for space in `poll ()` and sends only what fits in the send buffer of the socket (the kernel applies `SO_SNDTIMEO` to each piece of a `sendfile ()`, so one call could block longer than it), with the `SO_SNDTIMEO` limited to what is left of the deadline and restored after the file
- New: `socket_deadline_create_milliseconds ()`, and `socket_send_vector_until ()`, `socket_send_buffer_until ()` and `socket_send_file_until ()` (from an offset of the file, or its current one), that take a deadline that several sends can share

## 1.8b-9 (from 1.8b-8)

The wire of the game packets changes: their requests and answers are serializer objects, a 1.8b-9 game cerver does not talk with 1.8b-8 game clients. The other packets do not change.

- The game requests are the objects `LobbyCreate`, `LobbyJoin` (without a lobby id it searches a lobby of the game type with a place, and creates one when none has it) and `LobbyRequest` (init, start, leave, update and destroy), and every answer is a `LobbySummary` with the players (`LobbyPlayerSummary`) and the settings (`LobbySettingsSummary`) of the lobby; `game_request_send ()` sends a request
- Removed: `SLobby`, `SGameSettings`, `lobby_serialize ()`, the raw `LobbyJoin` with `SStringS`, `SStringSize`, `SStringS`, `SStringM`, `SStringL`, `SStringXL` and `str_selialize ()`, `checkPlayerTimeouts ()` and `lobby_init ()` (it is static); `Lobby` lost `sock_fd_player_map`
- Changed fields (ABI): `Lobby` (new `references`, `poll_connections`, `wake_fds`, `initialized`, `ended`, `handler_started`, `update_started`, `stop_mutex` and `stop_cond`; `max_players_fds` and `current_players_fds` are `u32`), `GameCerver` (new `lock`, `lobby_threads`, `lobby_threads_mutex` and `lobby_threads_cond`), `GameType` (new `init`, `player_timeout` and `fps`), `Player` (new `last_activity`), `Connection` (new `lobby`), `CerverEventData` (new `lobby`), `ClientEventData` (new `owns_response_data`)
- A lobby is released by its references: the game cerver, its threads and each packet and event of the lobby keep one, so `lobby_teardown ()` releases the one of its creator and the lobby is deleted when the last one is released (`lobby_reference ()`, `lobby_release ()`); `lobby_delete ()` releases it at once
- The lobbies, their players, their owner and the lobby of each connection are read and written with the recursive lock of the game cerver (`game_cerver_lock ()`), and the callbacks of the game types run with it
- `lobby_join ()` fails for a full lobby, a lobby in game, a lobby that ended, and a client that is already a player of a lobby; `lobby_create ()` takes `LOBBY_DEFAULT_MAX_PLAYERS` with 0 max players
- `lobby_leave ()` gives the owner to the next player in every case (also when a connection ends), releases the player and tears down the empty lobby; `player_unregister_from_lobby ()` no longer tears down an empty lobby
- The packets of a player carry its lobby (`packet->lobby`, it was always `NULL`), and its app packets go to the packet handler of the lobby (`lobby_set_packet_handler ()`) while the lobby runs
- The lobby poll receives the players with the receive of the cerver, only with `CERVER_HANDLER_TYPE_POLL`; with `CERVER_HANDLER_TYPE_THREADS` the lobby does not take the connections
- The update of a lobby (`lobby_set_update ()`) is called every frame (`game_type_set_fps ()`, `GAME_TYPE_DEFAULT_FPS`) while the lobby runs, it used to be called once; a player that does not send in `game_type_set_player_timeout ()` seconds leaves the lobby
- Only the owner inits (`GameType.init`), starts and destroys a game, a game is not started twice, and `start` and `end` can be `NULL`; `start` runs before the lobby threads start, and `end` only for a game that started
- A game cerver tears down its lobbies when it stops, before it ends its connections, and waits for their threads
- A cerver that is not a game cerver answers the game packets with a `CERVER_ERROR_PACKET_ERROR` (it crashed)
- The lobby ids of `lobby_default_id_generator ()` have a counter, the lobbies of the same second have different ids
- New map values: `CERVER_EVENT_LOBBY_DESTROY` (24, `UNKNOWN` is 25), `CERVER_ERROR_DESTROY_LOBBY` and `CLIENT_ERROR_DESTROY_LOBBY` (13, `UNKNOWN` is 14), `CLIENT_EVENT_LOBBY_UPDATE`, `CLIENT_EVENT_LOBBY_DESTROY` and `CLIENT_EVENT_GAME_INIT` (17 to 19, `UNKNOWN` is 20); the lobby events of the cerver and of the client are triggered now, the client ones with the `LobbySummary` as their response data
- The `action_args` of the `ClientErrorData` are the arguments of `client_error_register ()`, they were the `ClientError`
- `game_score_create ()` takes `unsigned int` counts (a `u8` before the variable arguments is undefined behaviour), and `game_score_add_lobby_players ()` takes the lobby and adds its players with an id
- The headers of game declare their functions with `CERVER_EXPORT`, `CERVER_PUBLIC` or `CERVER_PRIVATE`; the guard of `gametype.h` is `_CERVER_GAME_GAMETYPE_H_`
- Only a cerver with `CERVER_HANDLER_TYPE_THREADS` creates its thpool; with the other types, a cerver configured with threads still shuts its clients down when it drains
- A signal that interrupts the receive of a connection (`EINTR`) does not end it, with the threads and the poll handler types
- `thread_set_name ()`, `cerver_log* ()`, `str_create ()`, `str_set* ()`, `str_replace ()` and `c_string_create ()` are checked by the compiler as `printf` formats (`CERVER_PRINTF_FORMAT`), a call with arguments that do not match its format is a warning
- `CERVER_ZERO_INITIALIZER` (`config.h`) initializes a struct to zero both in C and in C++
- The makefile builds with g++ without `-fpermissive`, and with `WERROR=1` every warning is an error (the CI uses it); the tests, the examples, the fuzzers and the benchmarks build with the warnings of the library
- New: `include/cerver/game` lobby objects, `lobby_is_running ()`, `lobby_player_of_client ()`, `lobby_summary_set ()`, `lobby_send_to_players ()`, `game_type_set_init ()`, `game_type_set_player_timeout ()`, `game_type_set_fps ()`, `player_activity_now ()`, the `examples/client/game` example, the `cerver/game` and `examples/game` pairs and the `game` fuzzer

## 1.8b-8 (from 1.8b-7)

The wire does not change: a 1.8b-8 talks with a 1.8b-7.

- Changed fields (ABI): `Cerver` (`current_n_fds` is `u32`, it was `u16`; new `poll_max_connections`, `request_stats`, `request_handlers` and `request_handlers_size`); `Handler` (new `stats`); `Packet` (new `data_class` and `recycle_next`); `Balancer` (new `select_service` and `select_service_args`)
- `BALANCER_TYPE_MAP` has `XX(3, CUSTOM, Custom)`: a `BALANCER_TYPE_CUSTOM` balancer selects the service of each packet with the method of `balancer_set_select_service ()`, that gets the header and the body; without a method, or with an index that has no working service, the packet goes to the unavailable services
- The packets and their buffers of data up to 4096 bytes are recycled (a cache in each thread and shared lists): a `Packet` and its `data` must be released with `packet_delete ()`, and the data of a packet must not be replaced or released by hand; the builds with sanitizers do not recycle them
- `packet_set_data ()` makes the packet the owner of its new data, also when it had a reference before (`data_ref` is `false` after it)
- `file_move_to ()` does not run `mv` with `system ()`: it uses `rename ()` and, between file systems, copies and removes; it returns 0 on success and 1 on error (it returned the result of `system ()`), and it moves inside `saved_path` only when that directory exists
- A client that the main poll can not take (its max of `cerver_set_poll_fds ()`, or a failed realloc) is not dropped by `client_register_to_cerver ()` anymore: the caller releases it with its connections (`client_register_connections_to_cerver ()` and `client_register_connections_to_cerver_poll ()` do not drop it either)
- `cerver_set_poll_fds ()` and `cerver_set_on_hold_poll_fds ()` take the sizes before the cerver starts; the on hold poll uses `max_on_hold_connections` (`CERVER_DEFAULT_ON_HOLD_POLL_FDS`), it was replaced by `CERVER_DEFAULT_POLL_FDS / 2` when the auth started
- The handlers of the request types (`cerver_set_request_handler ()`) take the packets of their request type of `PACKET_TYPE_APP`, `PACKET_TYPE_APP_ERROR` and `PACKET_TYPE_CUSTOM` before the handler of the packet type and the multiple handlers by id
- A `WorkerManager` does not remove an idle worker while jobs wait in its queue
- Renamed defaults: `CERVER_DEFAULT_SOCKET_RECV_TIMEOUT` is `CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT` and moved from `handler.h` to `cerver.h`; `CERVER_DEFAULT_UPDATE_INTERVAL_SECS` and `ADMIN_CERVER_DEFAULT_UPDATE_INTERVAL_SECS` end in `_SECONDS`; `DEFAULT_PLAYER_TIMEOUT`, `DEFAULT_FPS`, `DEFAULT_MIN_PLAYERS` and `DEFAULT_MAX_PLAYERS` start with `GAME_`; `DEFAULT_SCORE_SIZE` is `SCORE_DEFAULT_SIZE`
- New: `include/cerver/utils/histogram.h`, `HandlerStats` (`handler_get_stats ()`, `handler_stats_print ()`), `RequestStats` (`cerver_get_request_stats ()`, `cerver_request_stats_print ()`, also in `cerver_stats_print ()`), the memory, load, cpu, host name and process values of `system.h`, `files_copy ()`, `files_copy_recursive ()` and `files_remove_recursive ()`
- The client prints the type of a cerver with its name from `CERVER_TYPE_MAP` (`Cerver type: Balancer`); the names were in upper case
- `test/allocations.sh` expects at most 4 allocations per connection in poll, 5 in threads and 0 per packet in handlers; `test/stress.sh` is new, and `load.sh` was removed
- Every example uses the app library of the examples (`examples/app/events.{h,c}` registers the events that the example did not register)

## 1.8b-7 (from 1.8b-6)

The wire changes: a 1.8b-7 does not talk with a 1.8b-6, clients, services and balancers are updated together.

- The `PacketHeader` travels in `PACKET_HEADER_SIZE` (32) bytes in network byte order, written field by field with `packet_header_encode ()` and read with `packet_header_decode ()`, it used to be sent as it is in memory (40 bytes in LP64, in the order of the host); a header with another `PACKET_HEADER_FORMAT`, unknown flags or reserved bytes that are not zero is a bad packet that closes the connection (a datagram is dropped), and the cerver answers it with an error that says the format it expects
- Changed fields (ABI): `PacketHeader` (`packet_size` is `u64`, `sock_fd` is now the `u32` `route_id`, new `flags`); `Packet` (new `encoded_header`, that a request packet sends: it is encoded again from `header` when it is sent); `ReceiveHandle` (`header` is the bytes of a split header)
- `sizeof (PacketHeader)` is not the size of the header in the wire anymore, `PACKET_HEADER_SIZE` is
- A service answers a request of a load balancer with its `route_id` (`packet_set_route_id ()` sets it in a generated packet); the balancer gives each client connection a route id with a slot of its own, that does not depend on its sock fd, and a generation that changes when the connection ends, so the response for a connection that ended is discarded even when its slot or its sock fd were given to another connection; up to `BALANCER_ROUTES_MAX` (2^20) connections are routed at the same time, `balancer_connection_start ()` returns the route id and `balancer_connection_end ()` takes it
- `packet_set_header_values ()` takes a `u32 route_id` (it was `u16 sock_fd`)
- `serializer.h` is new: the schemas, `SERIALIZER_DECLARE ()` / `SERIALIZER_DEFINE ()`, `serializer_encode ()` / `serializer_decode ()`, `packet_create_serialized ()` and `packet_get_object ()`; the old `SRelativePtr`, `SArray` and `s_*` functions were removed
- The info of a cerver is a `CerverSummary` object (`SCerver`, `S_CERVER_NAME_LENGTH` and `S_CERVER_WELCOME_LENGTH` were removed), `cerver_deserialize ()` takes it
- The session token is a `SessionToken` object (`SToken` was removed), sent with its own auth request types, `AUTH_PACKET_TYPE_CLIENT_TOKEN` and `AUTH_PACKET_TYPE_ADMIN_TOKEN`; a client sets it with `connection_set_auth_token ()` (the size of the auth data no longer tells a token from credentials)
- The error packets have an `ErrorMessage` object (`SError` was removed), its `timestamp` is an `i64` of seconds
- `FileHeader` is an object of its schema: `len` is `u64`, `file_header_get ()` takes the packet, a filename that does not fit in the header is not sent (it was cut), and the callbacks of the file uploads take a `struct FileHeader *` (it was `struct _FileHeader *`)
- New: `cerver_set_auth_schema ()`, the credentials are decoded and validated with it and the authenticate method gets the object; `connection_set_auth_object ()` sends them; the credentials as bytes still work without a schema
- New fields (ABI): `Cerver` (`auth_schema`), `Connection` (`auth_serialized`, `auth_token`, `route_id`), `BalancerRoute` (`generation`, `next_free`), `Balancer` (`routes_used`, `free_route`; `routes_size` is `u32`)
- An auth packet in an authenticated connection is answered with an error
- A connection that no handler could take is dropped and its client is removed from the cerver; the failed auth events of a connection that reached its max auth tries do not have the connection (it was deleted)
- Renamed field: `Cerver` (`isRunning` is now `running`); it is still read with `cerver_is_running ()`

## 1.8b-6 (from 1.8b-5)

The changes were made first in `http` (2.0b-64) and were brought back here.

- New field (ABI): `Socket` (`close_mutex`); the fd of a connection is closed with `socket_close ()`, replaced with `socket_replace ()` and shut down from other threads with `socket_shutdown ()`, all with that mutex, so a shutdown never reaches an fd that was closed and given to another connection; `socket_close ()` shuts the fd down and waits for a send of another thread (the write mutex) before it closes it, so it must not be called with the write mutex
- The check of the inactive clients shuts their sockets down after it releases the clients lock, with a reference to each socket
- `connection_connect ()` gives a connection without its mutex or its condition the ones that it has embedded, so its backoff can always be interrupted: the `sleep ()` of a connection without synchronization was removed
- A client connection whose connect failed, or that never connected, closes its socket: the failed connect closes it and `client_connection_end ()` closes it too (before, the fd stayed open after the teardown of the client)
- `worker_delete ()` is public
- `test/performance.sh` is now `test/allocations.sh`, that also counts the allocations per packet of a handler with its own queue
- The examples stop their cerver in the signal handler and release it after `cerver_start ()` returns, their event actions release their data, and the target of the balancer and service examples is `services` (it was `load`)

## 1.8b-5 (from 1.8b-4)

- New fields (ABI): `Connection` (`connect_timeout`), `Cerver` (`handlers_alive_cond`), `Worker` (`joinable`, `idle_since`, `owns_queue`, `state_changed`); `Pool` and `JobQueue` changed completely
- `Pool` is a stack on an array with its own mutex, without the `dlist`: the last element that was pushed is the first one that `pool_pop ()` takes (it was the first one pushed), and `pool_set_max_elements ()` limits it (an element pushed to a full pool is destroyed)
- `JobQueue` keeps its jobs in a ring per priority (`JOB_QUEUE_DEFAULT_PRIORITIES`, the default one in the middle), with one mutex and conditions: `queue`, `rwmutex` and the `bsem` `has_jobs` were removed; a thread waits with `job_queue_pull_timeout ()`, `job_queue_pull_interruptible ()` or `job_queue_wait ()`, and is woken with `job_queue_signal ()`
- A lower priority job is taken after `JOB_QUEUE_DEFAULT_STARVATION_LIMIT` jobs were taken ahead of it (`job_queue_set_starvation_limit ()`)
- The handlers take their jobs from the pool of their queue (`job_get ()` / `job_return ()`), a job of a handler queue must not be released with `job_delete ()`
- `cerver_get_n_handlers_working ()` and `admin_cerver_get_n_handlers_working ()` read an atomic counter, the handlers count themselves without the handlers lock
- `thpool.h` no longer includes `jobs.h`
- Workers have joinable threads: `worker_end ()` waits for the job that is running and joins the thread, `worker_delete ()` ends a running worker, `WORKER_SLEEP_TIME` was removed and `worker_stop ()` / `worker_end ()` wait in a condition instead of polling every 100 ms; `worker_get_state ()` is public
- A client connection tries every address that its host resolves to, alternating the families and starting with the preferred one (`use_ipv6`), each with a non blocking connect of up to `CONNECTION_DEFAULT_CONNECT_TIMEOUT` ms (`connection_set_connect_timeout ()`); `use_ipv6` stays as the preference, it is no longer replaced by the family of the resolved address
- The reconnection resolves the host again and tries each address, it used to connect again to the first address resolved when the connection was created
- `network_parse_address ()` takes a zone in a link local IPv6 address (`fe80::1%eth0` or `%2`), and a zone in any other address is not valid
- `sock_ip_to_string_actual ()` writes the zone of an address with a scope id, its buffer must be of `NETWORK_ADDRESS_STRING_SIZE` bytes (it was `INET6_ADDRSTRLEN`); `CERVER_BIND_ADDRESS_SIZE` and `CERVER_UDP_PEER_KEY_SIZE` grew with it
- `sock_ip_equal ()` takes an IPv4 mapped address (`::ffff:a.b.c.d`) as equal to the IPv4 and does not compare the flow info
- The bind address decides the family of the cerver's socket, even if `cerver_set_network_values ()` was called after `cerver_set_bind_address ()`
- The ready log of a cerver has its address: "Cerver <name> is ready in <address> port <port>!"
- `cerver_log_end ()` joins the thread that syncs the log file before it closes the file

## 1.8b-4 (from 1.8b-3)

- New fields (ABI): `Packet` (`release`, `release_args`), `Connection` (`shut_down`, `datagram_token`, `datagram_token_set`) and `Cerver` (`udp`, `udp_peer_timeout`, `udp_max_peers`, `udp_peers_count`)
- `packet_delete ()` calls the `release` of the packet before it releases it, a packet that is filled by hand must have it as NULL
- `MAX_UDP_PACKET_SIZE` is 65507 (the payload of an IPv4 UDP datagram), it was 65515: it is the default max received packet size of a cerver and of a client, so a TCP packet of 65508 to 65515 bytes is now too big by default
- `PROTOCOL_UDP` works: a cerver receives datagrams of a single packet each, one with another size is a bad packet, and `packet_send ()` sends a packet in a single datagram and fails when it does not fit
- An UDP cerver with authentication: a client sends its auth packet when it connects (the cerver does not ask for it), its success has the datagram token (after the session token with sessions), and every datagram after it carries the token after its packet, in both ways; the token stops a forged address but not someone who sees the traffic
- An UDP cerver does not take admins: `cerver_start ()` fails when it has one, and an admin auth packet is a bad packet
- An UDP cerver only sends its info to a peer that asks for it, and only answers a peer that did not authenticate up to `CERVER_UDP_AMPLIFICATION_FACTOR` times the bytes that it sent
- The request (files) and game packets are bad packets in UDP: they need the socket of a connection, a peer does not have one
- The auth packet of a cerver is sent by a TCP client when it gets the cerver info, an UDP client already sent it when it connected
- The on hold poll thread only runs in a TCP cerver
- An auth packet with a token of `sizeof (SToken)` bytes without its NUL is taken as credentials, it was read past the packet

## 1.8b-3 (from 1.8b-2)

- New fields (ABI): `Handler` (`joinable`), `Client` (`session_lock`, `teardown_requested`, `event_threads`, the storages of its stats, file stats and lock, `recycle_next`), `ClientStats` (the storages of its packets per type) and `Cerver` (`connection_threads`, `event_threads`)
- The stats, the file stats and the lock of a client live inside it: they must not be freed nor replaced
- Clients are recycled like connections: a pointer to a client is never valid after it was deleted
- `client->session_id` is set and read with the client's session lock: read it with `client_get_session_id ()`, not directly from another thread
- The handlers threads are joinable and the teardowns join them: a handler that never returns from its method blocks the teardown, it used to be polled every second forever
- The cerver and client teardowns wait for the event and error actions that run in their own threads (`create_thread`), and the cerver drain also waits for its detachable connection threads
- A drain that times out waits `CERVER_DRAIN_GRACE_TIMEOUT` more seconds before giving up
- The connect backoff of a connection stops when its client is torn down or the connection is ended, `connection_connect ()` returns 1 instead of waiting it
- A `FileHeader` of a packet is used only if its filename is a single NUL terminated name (no `/`, `.` or `..`): any other gets the "Missing or invalid file header" error
- The packets that are not taken by a handler are released: APP, APP_ERROR and CUSTOM without a handler or with a full queue, NONE and CERVER in a cerver, NONE in a client, and GAME after its handler
- `client_connection_get_next_packet ()` accepts packets up to the client's max received packet size, not `MAX_UDP_PACKET_SIZE`, and a packet with an invalid size closes the connection
- A cerver info packet smaller than `SCerver` is ignored, and `cerver_deserialize ()` takes a `const SCerver *`

## 1.8b-2 (from 1.8b-1)

- New fields (ABI): `Cerver` (`bind_address`, `ipv6_only`), `Connection` (`send_timeout`, the storages of its stats and synchronization values, `recycle_next`), `ConnectionStats` (the storages of its packets per type), `Socket` (`recycle_next`), `CerverReceive` (`recycle_next`), `Thpool` (`stats`) and `ThpoolJob` (`queued`)
- The stats, the state mutex, the cond and the mutex of a connection live inside it: they must not be freed nor replaced
- Connections, sockets and receives are recycled: a pointer to one of them is never valid after it was deleted, even if it still points to readable memory
- Every send uses `MSG_NOSIGNAL`: a closed peer returns `EPIPE` instead of raising `SIGPIPE`
- A send to a full non blocking socket waits up to the connection's send timeout (`CERVER_DEFAULT_SEND_TIMEOUT`) instead of failing with `EAGAIN`
- `packet_send_split_tcp` fails when the data was not sent completely, it used to succeed after sending the header
- `packet_send_to_socket` sets `total_sent` to every byte that was sent, it used to set only the bytes of the last `send ()`
- `file_send` and `file_send_by_fd` return -1 when the file was not sent completely
- `sock_ip_to_string_actual` and `sock_ip_to_string` write an IPv4 mapped address (`::ffff:a.b.c.d`) as `a.b.c.d`, so a connection's `ip` is the IPv4 of an IPv4 client of a dual stack cerver
- A client connection resolves its ip or host with `getaddrinfo ()` and the family of the socket is the one of the resolved address; an ip that does not resolve fails instead of connecting to `in6addr_any`
- An IPv6 cerver always sets `IPV6_V6ONLY`, by default to `false` (dual stack), instead of depending on the `net.ipv6.bindv6only` sysctl

## 1.8b-1 (from 1.7)

- `PacketHeader` has a `version` (40 bytes in LP64), the version is no longer sent in the data: a 1.8 cerver does not talk with a 1.7 client, service or balancer
- `cerver_sockets_pool_push` / `_pop` were removed, `cerver_set_sockets_pool_init` does nothing
- `ELEM_AT` is now `ARRAY_ELEM_AT`
- `thread_create_detachable` returns `unsigned int`
- `thpool_add_work` fails with a full queue, `thpool_is_full` means a full queue, the `Thpool` structure changed
- `sock_set_reusable` no longer sets `SO_REUSEPORT` (`sock_set_reusable_port`)
- `receive_handle_reset` was removed
- New fields (ABI): `Cerver`, `Client`, `Connection`, `Socket` and `ScoreBoard`
