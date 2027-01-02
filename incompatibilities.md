# Incompatibilities

The changes of each version that can break code, binaries or peers built with the version before it, the newest first.
Unlike `CHANGELOG.md`, which only has the current version, every entry stays here.

## 2.5 (from 2.4.1)

- **By default the send timeout of a response is the one of the 2.4:** the relief of the pools is still off, and what
  the next entries call "with the relief on" is only for a cerver that turns it on, with
  `http_cerver_set_send_pressure_relief (http_cerver, true)`. One that already did in the 2.4 has all of it.
- **`Cerver`, `HttpReceive`, `HttpCerver` and `Thpool` have new fields:** everything that reads them has to be built
  again.
- **With the relief on, the send deadline of a response is renewed while its client takes it,** when nobody chose a send
  timeout, with `http_cerver_set_send_timeout_milliseconds ()` or `cerver_set_send_timeout ()`. Before, the send timeout
  (32 seconds by default) was all the time that the sends of a response had together, and a healthy client that needed
  longer for a large one got a part of it. Now a client whose kernel confirmed 8 KiB per second or more since the
  deadline started has it again, until `http_cerver_set_send_max_milliseconds ()` (10 minutes by default), in HTTP/1.x
  and in HTTP/2. `http_cerver_set_send_progress (http_cerver, false)`, or a send timeout that somebody chose, is the
  behaviour of before. See `http_cerver_set_send_progress ()` for what is measured in each case.
- **With the relief on, a response can keep its thread of the pool for up to those 10 minutes,** and not for 32 seconds.
  A cerver with large responses and slow clients has less threads free, and more of its requests can wait more than
  `cerver_set_overload_wait_timeout ()` (32 seconds by default) and be answered with a 503. With event loops, the
  streams of one connection of HTTP/2 use half of the threads of the pool at the most: more downloads than that in one
  connection wait for their turn, and the ones that wait more than that time have a 503, that is sent after what the
  connection already had to send. Several connections can have all the threads.
- **With the relief on, a client that keeps taking a deferred response (`http_receive_defer ()`) can also keep the
  thread of the application that sends it for longer than 32 seconds,** and the relief of the pools does not end that
  response, because that thread is not of a pool. It lasts until `http_cerver_set_send_max_milliseconds ()`, or until
  `http_cerver_set_deferred_timeout ()` passed since it was deferred, what comes first: 60 seconds with the defaults,
  and 10 minutes in a cerver without a deferred timeout. A stream by pieces is only bounded by the deferred timeout. To
  bound that thread, choose a send timeout, that is not renewed, or a shorter deferred timeout; a shorter
  `http_cerver_set_send_max_milliseconds ()` also does it for the responses that are not streams by pieces.
- **With the relief on, a client that does not read can take two send timeouts to be ended,** 64 seconds by default, and
  not one: what is measured is what the kernel of the peer confirmed, and a system with room for 256 KiB or more of the
  response confirms them in the first one. In HTTP/2, what fits in the window that a client starts with counts the same
  way.
- **With the relief on, a slow client can still be ended by its send timeout,** also one that is well above the 8 KiB
  per second: its kernel confirms in steps, and one that receives a lot at once, and then confirms nothing, or too
  little, for longer than a send timeout, looks like one that does not read. It is not rare for a client with a large
  buffer or window, mostly for one that limits its own speed by receiving a lot and then waiting. Before, those clients
  were ended after their first send timeout. A cerver with large responses for them can choose a longer send timeout,
  that has to be enough for the whole response: it is not given again.
- **With the relief on, what a client took of its response pays for the time that it is silent after it,** so the relief
  ends less of the clients that read than in the 2.4: one that takes a large part at once and then reads it slowly, or
  that only tells what it read every few megabytes in HTTP/2, keeps its thread for that time, two minutes at most. A
  client that takes a large part and never reads again can keep its thread for that time too, or until its send timeout.
- **The relief can still end a client that reads,** while requests wait for a thread and its threads wait for their
  clients: one that stops for around three seconds or more when it took nothing of its response yet, or for some
  seconds more when it took little, is ended as one that does not read, however fast it reads the rest. It is why it is
  off by default. See `http_cerver_set_send_pressure_relief ()` for the speeds and the times.
- **With the relief on and event loops, what a response of HTTP/2 left in the queue of its stream can end up to one send
  timeout after `http_cerver_set_send_max_milliseconds ()`,** because it is looked at each time that its send timeout
  passes. With the defaults it is 32 seconds after the 10 minutes; a cerver with a short most time notices it more. It
  is not ended then if it only waits for its turn behind the other responses of its connection, as before.
- **With the relief on and a thread for each connection, a response of HTTP/2 asks its kernel more often what its client
  took in a system without `pthread_mutex_clocklock ()`,** like the ones with musl, or with a glibc before the 2.30:
  there a send that finds the socket of its connection in use does not wait a moment for it before it asks.
- **With threads, a send timeout of HTTP/2 that ends in the middle of a frame closes the connection, with its other
  streams,** as before: now it can happen later, after the deadline was renewed, to a client that stopped taking a
  response at that moment.
- **No send deadline is renewed while its cerver stops:** the stop waits for the send timeout that was running, as
  before.
- **A cerver that stops answers the next request of an idle connection of HTTP/1.x when it is already complete in its
  socket,** and its response says `Connection: close`. Before, its connection was closed without an answer. One that is
  not complete is closed as before, and it is not waited for, unless the cerver was already reading it when it stopped:
  that one is in progress, and it has its usual timeouts, as before. With event loops, one that started to arrive when
  its cerver was already stopping has no 503 either.
- **Some of them are still closed without an answer:** the ones of a connection with TLS, the ones that do not fit in
  one read of the cerver, the ones that ask for an upgrade, and the ones that arrived before the handler of the last
  request of their connection ended. With event loops, also the ones that have no place in their pool: they do not get
  a 503. With `CERVER_DRAIN_POLICY_REJECT`, also all the ones of the event loops, and with threads the ones whose
  connection waits in the queue of the pool; one that a loop was reading when it stopped can still have a 503.
- **With the relief on, each piece of a stream is given its send timeout again while its client takes it,** as the
  responses that are not streams: a piece that a client takes over the least rate, 8 KiB per second, is not cut when its
  send timeout passes. Before, a piece that took longer than its send timeout ended its stream, however fast its client
  was for its size. It also needs a send timeout that nobody chose, and `http_cerver_set_send_progress ()` turns it off.
- **With the relief on, in HTTP/2, what was already on its way to the client may not count when a stream waits with its
  window closed:** only what leaves the stream after that wait started does. So a client that fills its window at once,
  and opens it again after more than a send timeout, can lose its response although it was receiving what had left
  before. By pieces it is what usually happens to that client with a thread for each connection, and it also happens
  with event loops, because each piece starts its own count. Before, those clients were ended too. A longer send
  timeout, enough for the whole response, or for each piece when it is sent by pieces, avoids it.
- **With the relief on, a stream by pieces can last longer than `http_cerver_set_send_max_milliseconds ()`:** once that
  time passed, a piece is not given its send timeout again only when another request waits for a thread of the pool
  whose thread sends it. The time that a handler takes between two pieces is not counted as time of its client. In
  HTTP/2, with a thread for each connection, a piece that ends in the middle of a frame ends its connection too, with
  its other streams, as a send timeout that passed there already did: the ones that did not arrive whole fail. With
  event loops, the trailers that a connection sends are in the same `http_cerver_set_send_max_milliseconds ()` as the
  last data that it sent, they do not start another one.
- **With threads, the end of a stream of HTTP/2 has its send timeout from when it has the socket of its connection:**
  before, the time that another response of the connection wrote was part of it, and a stream that had left whole
  could close its connection at its end.

## 2.4.1 (from 2.4)

- **Nothing:** no type, function nor default value changed, and an application of the 2.4 does not have to be built
  again.

## 2.4 (from 2.3)

- **`Balancer` and `BalancerRoute` have new fields:** everything that reads them has to be built again.
- **A slot of the routes of a load balancer rests for one hour after its last generation,** so the route id of a
  connection that ended is not used again before. A response that a service sends more than one hour after its
  connection ended is the only one that is not known to be late.
- **`HttpReceive`, `HttpCerver`, `HttpRouteSettings` and `HttpRouteStats` have new fields:** everything that reads
  them has to be built again.
- **A cerver can end the response of a client that does not read before its send timeout, and it is off by default.**
  Without it nothing changes from the 2.3: with as many clients that do not read their responses as a pool has
  threads, its other requests wait until a send timeout ends. Three things help, with the relief or without it: a pool
  of its own for the large responses (`http_cerver_pool_create ()` and `http_group_set_pool ()`), more threads
  (`cerver_set_thpool_n_threads ()`), and fewer of those responses at a time (`http_limiter_set_max_concurrent ()`).
  `http_cerver_set_send_pressure_relief ()` turns the relief on, `http_cerver_set_send_pressure_min_rate ()` changes
  its minimum, and `http_cerver_get_send_pressure_cuts ()` has the responses that ended by it. The next six entries
  are only for a cerver that turns it on.
- **With the relief, a response whose client takes less than 8 KiB per second can end.** It only happens while
  all the threads of a pool but one wait for their clients and a request waits for a thread: then the response whose
  client takes the least ends, one at a time and never more of them than requests wait. Before, each of those clients
  kept its thread until the send timeout.
- **That client sees its connection reset in HTTP/1.x,** so the system keeps nothing of what it did not read, the
  responses before it included; in HTTP/2 only its stream ends, except without event loops when its thread was writing
  in the socket that the streams share: then the connection ends, as with a send timeout.
- **A client that reads, but slowly or in bursts, can be that one.** What it takes is measured over the last two to
  four seconds, and since its response first waited for it, so one that stopped for a while stays slow for some time
  after it reads again, and one that takes its response in bursts needs around twice the minimum, and one that reads
  less than around 50 KiB per second from a buffer of its own can be taken for one that does not read, while the pool
  is under pressure.
- **A client that reads faster than that can lose its response too.** In HTTP/2, one that only tells what it read
  every few megabytes looks like one that does not read until it tells it, also at some hundreds of KiB per second.
  One that started fast and then slowed down can be cut in both versions of HTTP, and one that stopped for some
  seconds in HTTP/1.x. And in a machine without CPU left, one that reads near the minimum.
- **The relief bounds what those clients cost, it does not remove it:** each one still keeps a thread for around two
  seconds and a half, and one that is far away for around four and a half, or longer when it takes some of its
  response before it stops, so a request that arrives behind many of them still waits.
- **A client that reads and is far away is judged only after two round trips to it**, two seconds and a half at most:
  with a round trip of more than around 1.1 seconds it can still be taken for one that does not read.
- **An endpoint can keep its answers** with `http_cerver_create_cache ()` and `http_endpoint_set_cache ()`. Without
  them nothing changes: no answer is kept by default.
- **A kept answer skips the handler of its endpoint,** so a permission that the handler checks is not checked for the
  requests that get it. What separates the answer of a request from the one of another is the scope of the endpoint
  (`HttpCacheScope`), that is mandatory: it has to add to the key everything that the handler reads to answer or to
  allow the answer (the organization, the user, the role). The authentication and the before and after middlewares
  of the endpoint do run for every request.
- **`http_cache_scope_public ()` only sees the credentials that cerver knows** (an `Authorization`, a `Cookie`, a
  certificate). An endpoint that tells its clients apart by anything else, like a key in a header of its own that a
  middleware checks, needs a scope of its own: with the public one every client that the middleware lets through
  gets the same answer.
- **A cerver does not start** when an endpoint with a cache reads its body by pieces, is a WebSocket or has the cache
  of another cerver; when its scope is `http_cache_scope_public ()` and it has an authentication or requires the
  certificate of its clients; or when its scope is `http_cache_scope_credentials ()` and its authentication is a
  custom one (`HTTP_ROUTE_AUTH_TYPE_CUSTOM`) or the certificate of its clients. `http_cerver_routes_compile ()` says
  which route it is.
- **Only a `GET` with a 200 is kept,** and only a whole response: never a file, a stream, live events, a response
  that was deferred and abandoned, the second response of a handler, or one with a `Set-Cookie`, a `Vary`, a
  `Cache-Control` with `no-store`, `private` or `no-cache`, a `Pragma` with `no-cache`, or a header that belongs to
  one request. An answer is never kept longer than what its own response says: its `max-age`, its `s-maxage` and its
  `Expires` shorten the seconds of the endpoint, and a response that is already stale is not kept.
- **The requests that ask for the same answer at the same time do not wait for the first one:** with nothing kept,
  each one runs its handler.
- **`Age` and `X-Cache` are only sent with `http_cache_set_header ()`,** off by default.
- **Only the endpoints of the routes tree (`HttpEndpoint`) can keep their answers,** not the routes of the first API
  (`HttpRoute`), and only with event loops (`CERVER_HANDLER_TYPE_EVENTS`): with another handler type the cerver
  starts, says it in its log, and every request runs its handler.
- **Each process has its own cache:** with two copies of a service, what one invalidates is still served by the
  other until its seconds end.
- **The metrics have new series,** one of each for every cache: `cerver_http_cache_hits_total`,
  `cerver_http_cache_misses_total`, `cerver_http_cache_stored_total`, `cerver_http_cache_evictions_total`,
  `cerver_http_cache_bytes` and `cerver_http_cache_entries`.
- **The client of a handler that takes too long can get a 503** with `http_endpoint_set_timeout_answer ()` and
  `http_group_set_timeout_answer ()`, off by default. Without them nothing changes. With them, when the time of the
  endpoint ends (`http_endpoint_set_timeout ()`) and nobody started the response, cerver answers. The handler is not
  interrupted and keeps its thread: what it sends later is discarded, and its sends return an error.
- **It only works with event loops,** and not for WebSockets nor for the bodies that are read by pieces. The cerver
  warns when it starts of the routes that ignore it.
- **A connection of HTTP/1.1 is closed after that 503;** one of HTTP/2 goes on, and only its stream ends.
- **A handler that defers its response in its time leaves that time:** the one of the deferred requests starts then.
  It can not open live events in an endpoint with the option.
- **The metrics have new series** for each endpoint: `cerver_http_requests_timed_out_total`, and
  `cerver_http_requests_timed_out_running` with the ones whose handler has not returned.

## 2.3 (from 2.2.3)

- **`Cerver` has new fields:** everything that reads it has to be built again.
- **A cerver can wait between the request to stop and its stop** with `cerver_set_stop_delay ()`, 0 by default. Without
  it nothing changes.
- **With a stop delay, the first `cerver_shutdown ()` does not stop the cerver:** `cerver_start ()` returns when the
  delay ends, and `cerver_is_running ()` is true until then. In that time the cerver takes connections and requests,
  its ready route answers 503, each connection of HTTP/1.1 is closed after its next response and each one of HTTP/2
  gets its GOAWAY. An application that did something right after `cerver_shutdown ()` and expected the port to be
  closed has to wait for `cerver_start ()` to return.
- **With a stop delay, a second `cerver_shutdown ()` ends the wait** and the cerver stops at once: a signal handler
  that is called twice (two `SIGTERM`) cuts the delay. Before, the second call did nothing.
- **A signal that interrupts `cerver_start ()` also waits the stop delay,** when its handler does not call
  `cerver_shutdown ()`: it is the first request to stop. A second signal that interrupts it ends the wait, whatever
  its handler does.
- **The number of the signal does not matter:** as before, any signal with a handler that interrupts
  `cerver_start ()`, like a `SIGUSR1` or a `SIGCHLD` of the application, stops the cerver, and with a stop delay it
  starts the wait. An ignored signal, a `SIGCHLD` without a handler and a handler that runs in another thread do not.
- **A stop requested before `cerver_start ()` does not wait the delay,** and neither does a cerver that stops by
  itself after an error.
- **`HttpReceive`, `HttpCerver` and `HttpRouteSettings` have new fields:** everything that reads them has to be built
  again.
- **An endpoint or a group can have a time for its requests** with `http_endpoint_set_timeout ()` and
  `http_group_set_timeout ()`, and a handler asks how much it has left with `http_receive_get_time_left ()`. A handler
  that runs is never interrupted: the time only stops, with 503, the requests that did not get a thread in it.
- **A request can have a time in the queue of its pool** with `http_pool_set_queue_timeout ()` and
  `http_cerver_set_queue_timeout ()`, and a pool can limit the requests that wait in the event loops for a place in it
  with `http_pool_set_max_parked ()`. Over them a request is answered with 503 and its handler does not run. All of
  them are off by default, and they only work with event loops (`CERVER_HANDLER_TYPE_EVENTS`).
- **With event loops, a cerver with admin routes has one thread more:** the pool `admin`
  (`HTTP_POOL_ADMIN_NAME`), that handles the admin routes and the metrics, so they are answered when the other threads
  are busy. They are not handled by the threads of the cerver anymore, and the metrics of the pools have that pool. An
  application that already has a pool named `admin` gives it to them.
- **The metrics have new series:** `cerver_http_pool_expired_total`, `cerver_http_pool_expired_gone_total` and, for
  each endpoint, `cerver_http_requests_unavailable_total`. `HttpRouteStats` has a new field for it.
- **The 503 of a request that the cerver can not run asks its client to come back in 1, 2 or 3 seconds,** in turns,
  with event loops. Before, its `Retry-After` was always 1 in HTTP/1.1, and the 503 of HTTP/2 did not have one.
- **The 503 of HTTP/2 that the event loops write have a `retry-after`,** also the one of a deferred request whose time
  ended.
- **A client that sends a file to a cerver without files loses its connection:** it gets a `CERVER_ERROR_SEND_FILE`
  (before, a `CERVER_ERROR_GET_FILE`) and the cerver ends the connection, because the bytes of the file follow its
  packet and they were read as packets. The admins too. A client that is still sending the file can see only the end of
  the connection, without the error. A request to get a file is answered like before, and its connection goes on.
- **Behind a load balancer that error reaches the client that made the request,** also the one of a request to get a
  file: before, the balancer discarded it. The connection of the balancer with its service goes on, because it is of
  all its clients.
- **A web cerver that stops accepts the connections that already wait in its listeners,** with threads and with event
  loops, for up to 250 milliseconds (`cerver_set_stop_accept_timeout ()`). Before, the stop reset them, also the ones
  that had sent their request. Its port closes when none of them waits, so it can stay open that time after the request
  to stop, and `cerver_start ()` of a cerver with threads returns after it. With 0 the port closes at once, like
  before. A connection that sends nothing holds the drain like any other one that is in progress.
  When the connections do not stop coming in all that time, a cerver with threads makes the kernel ignore the new ones,
  that try again a second later, and it has the same time again to accept the ones that wait: they get a 503 when the
  thpool has no place for them. So its port can be open for up to twice that time, 500 milliseconds by default.
  Before the port closes the kernel ignores the new connections, for about a millisecond: a client that connects then
  tries again a second later, instead of a reset, and finds the port closed or the next process that already opened it.
  Where the system does not allow the filter that does it, a client of the same network whose packets start with 255
  hops is not ignored, and it can still be reset.
  With event loops, the connections that still wait when that time ends are reset.
  It helps clients that are close: with the delay of a network, a connection that did not end its handshake when the
  port closes can still be reset. A stop delay behind a balancer (`cerver_set_stop_delay ()`) avoids it.
- **Another `cerver_shutdown ()` ends that time,** and `cerver_teardown ()` waits for it when `cerver_start ()` runs in
  another thread. If that thread does not end in the time of the grace of the drain, the cerver is not released, like one
  that was not drained.
- **When two threads call `cerver_teardown ()`, only one tears the cerver down** and the other one waits for it. A thread
  that the cerver waits for, like the one of a handler, gets 0 at once, and the cerver is still being torn down. Only one
  thread can call `balancer_teardown ()` at a time.

## 2.2.3 (from 2.2.2)

- **With event loops, the messages of a WebSocket with compression that are already decompressed and wait for its
  methods have a limit for each connection,** so a cerver uses less memory. The methods get every message, in the same
  order as before, but fewer of them can wait at the same time. Without event loops, or without compression, nothing
  changes. It is recommended to update a cerver that uses both.

## 2.2.2 (from 2.2.1)

- **An event loop that is very late does not close a new connection whose first data it has not read yet,** in its
  request or in its handshake of TLS: it is read when its turn comes, and its timeouts start then. Before, it was closed
  when they ended. A connection that sends nothing is closed in time, as before.
- **A handshake of TLS can last longer than its timeout in that case:** each part of it that waited for its loop has the
  whole time again.
- **A loop that never catches up keeps those connections,** up to the maximum of connections of the cerver, or until it
  reads them: a handler that takes long belongs in a pool.
- **The other waits have the same timeouts as before,** also when their loop is late: a request that had already
  started, a kept connection that waits for its next request, and the streams of a connection of HTTP/2.

## 2.2.1 (from 2.2)

- **A stream for an HTTP/1.0 client says `Connection: close`,** also when the client asked for `keep-alive`: HTTP/1.0 has
  no chunks, so the end of the connection is the end of the body. Before, the header said `keep-alive` and the
  connection was closed anyway. A stream without a body (a HEAD, a 204, a 304) keeps its connection as before.
- **When a cerver is asked to stop while a handler works, the response of that request says `Connection: close`.** Its
  connection was already closed after it, but without saying it, and a proxy could send another request in it. A stop
  that is asked after the header was sent can not be told: that connection is closed without a notice.

## 2.2 (from 2.1.5)

- **Everything that reads `HttpReceive` or `HttpCerver` has to be built again.** `HttpReceive` has `deferred`,
  `after` and `after_allowed`; `HttpCerver` has `deferred_timeout`, `n_deferred`, `n_deferred_requests`,
  `n_deferred_abandoned`, `events` and `after`. No function changed its signature.
- **A handler can defer its response** with `http_receive_defer ()` or `http_receive_defer_with ()`, and any thread
  completes it with `http_receive_complete ()`. A handler that does not call them works as before.
- **A deferred request has `HTTP_CERVER_DEFAULT_DEFERRED_TIMEOUT` (60 seconds) to be completed,** changed with
  `http_cerver_set_deferred_timeout ()`. Then its client gets a 503, or its response is cut when it already started,
  and `http_receive_is_client_gone ()` returns true. The memory of the request still waits for
  `http_receive_complete ()`. The 503 has the time of any other response to leave
  (`http_cerver_set_send_timeout_milliseconds ()`), or 1 second when the cerver stops, so without event loops the
  thread of a client that does not read waits that long. A 503 whose request was completed before the stop keeps the
  time of any other response.
- **A cerver that stops waits for its deferred requests** with the time of the drain. With a timeout of 0
  (`cerver_set_drain_timeout ()`), one that is never completed is waited for forever: its deadline answers
  its client, and its memory is still of the application.
- **Only event loops leave the thread free** (`CERVER_HANDLER_TYPE_EVENTS`): with the other types the thread of the
  handler waits until the request is completed.
- **The metrics have new series:** `cerver_http_deferred`, `cerver_http_deferred_total` and
  `cerver_http_deferred_abandoned_total`.
- **A handler can answer with live events** (`cerver/http/events.h`), only with `CERVER_HANDLER_TYPE_EVENTS`. The
  request ends when its stream closes, and `http_receive_complete ()` returns 1 for it.
- **A stream counts as a connection of the cerver** (`cerver_set_max_connections ()`) and has a file descriptor. There
  are at most `HTTP_EVENTS_DEFAULT_MAX_STREAMS` (1024), changed with `http_cerver_set_events_limits ()`.
- **A stream is not in the statistics of its route,** neither its request, its time nor its bytes, and the size in its
  access log is the one of its headers. The metrics have new series: `cerver_events_streams`,
  `cerver_events_streams_total`, `cerver_events_rejected_total`, `cerver_events_published_total`,
  `cerver_events_sent_total` and `cerver_events_closed_total`.
- **A stream starts with the time to connect again,** a `retry:` of 1 to 5 seconds that is different for each one, so
  the clients that are closed together do not come back together. An application can not send its own.
- **In HTTP/2 a long burst closes the clients that read, too:** who publishes never waits, and only the loop writes. A
  stream takes two times `max_queue` (2^16 bytes by default): about 700 events of 200 bytes without a pause, measured
  with 500 clients and not guaranteed. They are the `cerver_events_closed_total{reason="slow"}` of the metrics, with the
  clients that take nothing in the send timeout. A larger `max_queue` or pauses avoid it. Behind a proxy that uses
  HTTP/1.1 with the cerver it does not apply. The burst takes up to 113 KB more for each client (1.4 GB with 10,000), so
  with thousands of them pause between the events, or set a lower `max_queue`.
- **In HTTP/1.1 who publishes also writes when a queue is full:** the slowest event of a burst to 10,000 clients took
  between 290 and 360 ms. Do not publish bursts from the thread of a loop.
- **A cerver that stops closes its streams first,** and tells their clients again when to connect.
- **A request can leave works for after its response** with `http_receive_after ()`. They run in threads of their own,
  that start with the first work, or with the cerver when `http_cerver_set_after_pool ()` configures them. It is not a
  durable queue: what is waiting is lost when the process ends without a teardown.
- **A request that opens a stream of live events starts its works then,** not when the stream closes, and it can not ask
  for more. A stream also counts in `cerver_http_deferred` until it closes, and in `cerver_http_deferred_total`.
- **A cerver that stops waits for those works last,** with what is left of the time of its drain and with any
  `CerverDrainPolicy`. The ones that did not start by the last seconds of its grace are discarded and only release their
  data, and the ones that run have up to 2 seconds more. With a timeout of 0 it waits for all of them.
- **The metrics have the series of those works:** `cerver_http_after`, its totals (`cerver_http_after_total` and the
  ones of the completed, discarded and rejected) and `cerver_http_after_wait_seconds`.
- **`Socket` has new fields at its end, so it changes its size:** build again what uses `sizeof (Socket)`, or has a
  `Socket` inside a struct of its own.
- **In HTTP/1.1, a response that cerver compresses keeps its connection.** Before, every body that cerver compressed
  was sent with `Connection: close`, also in a connection that was kept. A client that opened a connection for each
  compressed response now reuses it: one that reads until the connection ends has to use the `Content-Length`.
- **A body with the `Transfer-Encoding` of its handler is not compressed anymore:** it is sent as its handler wrote it,
  and in HTTP/1.1 its connection is closed after it, as before.
- **In HTTP/1.1, a response that an authentication handler sends ends its connection, also when the handler accepts the
  request,** and it says it with `Connection: close`; a request with a body ends it after that body. Before, the
  connection of a rejection was closed without saying it, and the one of a handler that answered and accepted was kept.
  The response that the `on_response ()` of `http_auth_request ()` sends does the same. In HTTP/2 the connection goes
  on.
- **A connection of HTTP/2 that ends waits for a client that still has 16 KB or more of its responses to read,**
  instead of 128 milliseconds: up to the send timeout with threads, and up to 256 seconds with
  `CERVER_HANDLER_TYPE_EVENTS`. It does not wait for a client that has not sent anything for 4 seconds and whose
  system already received almost everything, or when the connection ends with an error: a slow client can lose the end
  of its responses then. The 2.2b-2 and the 2.2b-3 waited for it, 4 seconds or more, and so did their stop.
- **At the limit of connections, with `CERVER_HANDLER_TYPE_EVENTS`, an idle connection of HTTP/2 whose client received
  everything gives its place first.**
- **An idle connection of HTTP/2 is kept for another idle timeout while its client still receives its last
  responses.**
- **A send of the main poll waits at most one second for a client:** with `CERVER_HANDLER_TYPE_POLL`, and while a
  connection waits to authenticate with any handler type, a client that asks and does not read loses its connection
  after that time, and not after the send timeout (32 seconds by default). Meanwhile no other client was answered. A
  file only needs that the client takes some of it in each second. A slow client can be cut by a big packet: change
  the limit with `cerver_set_poll_send_timeout_milliseconds ()`, 0 is the behavior of before.
- **When another thread is sending to that client,** the send of the poll fails after the same time, and the client
  stays connected.
- **The stop of a cerver ends the sends of its main poll** after the drain timeout, when they had more time left.
  Before, `cerver_start ()` did not return until their send timeout.
- **A response with a `Transfer-Encoding` and a `Content-Length` is sent with only one of them,** when a handler or the
  default headers of the cerver set both. A response whose header is not complete is still sent as it is.
- **For an HTTP/1.1 client, a body with that `Transfer-Encoding` is sent without its `Content-Length`,** as it was
  written, and its connection is closed after it: the body has to be in chunks already.
- **For an HTTP/1.0 client, and for the files and the streams of any version, the `Transfer-Encoding` is the one that is
  not sent.** The body stays as it is, so an HTTP/1.0 client still gets the marks of the chunks that a handler wrote. As
  it has no encoding anymore, cerver can compress it for a client that accepts it.
- **A HEAD of a file, or of a video, gets the same choice as its GET.**

## 2.2b-3 (from 2.2b-2)

`Socket` has new fields at its end, so it changes its size; the new one of `Cerver` does not change its size. The offsets
of the other fields are the same and the library allocates both: an application only needs to be built again when it uses
`sizeof (Socket)`, or has a `Socket` inside a struct of its own.

- **A send of the main poll waits at most one second for a client:** with `CERVER_HANDLER_TYPE_POLL`, and while a
  connection waits to authenticate with any handler type, a client that asks and does not read loses its connection
  after that time, and not after the send timeout (32 seconds by default). Meanwhile no other client was answered. A
  file only needs that the client takes some of it in each second. A slow client can be cut by a big packet: change
  the limit with `cerver_set_poll_send_timeout_milliseconds ()`, 0 is the behavior of before.
- **When another thread is sending to that client,** the send of the poll fails after the same time, and the client
  stays connected.
- **The stop of a cerver ends the sends of its main poll** after the drain timeout, when they had more time left.
  Before, `cerver_start ()` did not return until their send timeout.
- **The header of a part of a `multipart/form-data` request can have up to 16 params** (the `name`, the `filename` and
  the others of its `Content-Disposition`), and so can the `Content-Type` of the request. A request that goes over it in
  any of them is answered with 400 and its handler does not run; its connection is closed, and in HTTP/2 only its stream
  ends.

## 2.2b-2 (from 2.2b-1)

An application does not need to be built again: the API only has two new functions.

- **A request with more than 4096 pairs in its query, or in its form (a body with the type
  `application/x-www-form-urlencoded`), is answered with 400 and its handler does not run.** Its connection is closed
  after the response; in HTTP/2 only its stream ends. `http_pairs_set_max ()` sets another number for the whole
  process, and with 0 there is no limit, like before.
- **`http_parse_query_into_pairs ()` returns NULL for a query with more pairs than that limit.** A query without pairs
  still gets an empty list.
- **`arena_reset ()` keeps up to a mebibyte of the chunks of an arena,** and releases the rest; it kept all of them.
- **The response that the `on_response ()` of `http_auth_request ()` sends also ends its connection of HTTP/1.1,**
  like the one of an authentication handler, and it says it with `Connection: close`. With event loops it was closed
  without saying it.
- **A connection whose authentication answered and accepted a request with a body is closed after that body.** The
  response already said `Connection: close`, but the connection was kept and the request behind it was handled.
- **A connection of HTTP/2 that ends waits for a client that still has 16 KB or more of its responses to read,**
  instead of 128 milliseconds: up to the send timeout with threads, and up to 256 seconds with
  `CERVER_HANDLER_TYPE_EVENTS`. It does not wait for a client that has not sent anything for 4 seconds and whose
  system already received almost everything.
- **At the limit of connections, with `CERVER_HANDLER_TYPE_EVENTS`, an idle connection of HTTP/2 whose client received
  everything gives its place first.**
- **An idle connection of HTTP/2 is kept for another idle timeout while its client still receives its last
  responses.**

## 2.2b-1 (from 2.1)

An application does not need to be built again: no function of the API changes, and no struct changes its size.

- **In HTTP/1.1, a response that cerver compresses keeps its connection.** Before, every body that cerver compressed
  was sent with `Connection: close`, also in a connection that was kept. A client that opened a connection for each
  compressed response now reuses it: one that reads until the connection ends has to use the `Content-Length`.
- **A body with the `Transfer-Encoding` of its handler is not compressed anymore:** it is sent as its handler wrote it,
  and in HTTP/1.1 its connection is closed after it, as before.
- **In HTTP/1.1, a response that an authentication handler sends ends its connection, also when the handler accepts the
  request,** and it says it with `Connection: close`. Before, the connection of a rejection was closed without saying
  it, and the one of a handler that answered and accepted was kept. In HTTP/2 the connection goes on, as before. A
  request with a body that the handler accepts is the exception, until the 2.2b-2: its response says it, and the
  connection can stay open.

## 2.1.5 (from 2.1.4)

An application does not need to be built again: nothing of the API changes.

- **The uploaded files of a request that a before middleware stops are removed when it ends, also in a cerver that keeps
  the uploads.** A middleware that answers the request and wants its files, to read them after the response or to leave
  them for something else, calls `http_request_multi_part_keep_files ()` before it returns
  `HTTP_MIDDLEWARE_RESULT_STOP`, or moves each one with `http_multi_part_move_file ()`: a file that was moved is never
  removed. The files that one middleware asked for stay when a later one stops the request. The files of a request that
  reaches its handler are kept or deleted like before.
- **A before middleware must not write `HttpRequest::keep_files`:** while the middlewares run it is false, and the value
  that the request had comes back when they let it continue. `http_request_multi_part_keep_files ()` is what keeps them.
- **With `loop_callbacks`, the methods of the messages that arrived together run in turns of about a millisecond** for
  each connection, instead of all of them at once. The loop goes on with its other connections and its timers between
  two turns. The order of the messages of a connection is the same, and its next ones are read after its last method.
- **With `loop_callbacks`, a close that arrives with other messages waits for their methods up to the close timeout,**
  as it does when they run in the pool. When it ends before the last method, the close is answered, and what the methods
  that are left send is not accepted. Before, all of them ran before the answer. A longer
  `http_web_socket_settings_set_close_timeout_milliseconds ()` gives them more time.
- **With `loop_callbacks`, a cerver that stops can send its 1001 between two turns,** before the methods that are left,
  instead of after all of them. What they send after it is not accepted, and the ones that did not run when the stop
  ends the connection do not run.
- **A broadcast to the admins does not hold the connections that authenticate,** the ones of the other clients too, while
  it waits for an admin that does not read. An admin that connects during a broadcast gets the next one.
- **`cerver_teardown ()` waits for the broadcasts to the admins that already started,** also when their admins left and
  when they wait for their turn. An application stops the threads that send them before it calls it: while they start
  new ones, it does not end.

## 2.1.4 (from 2.1.3)

**Build again an application that has a `ThpoolJob` or a `Thpool` of its own, or that walks `Thpool::jobs`.** The others
do not need it: no function of the API changes its parameters, and what only has the pointer of `thpool_create ()` works
as it is.

- **`ThpoolJob` and `Thpool` have new fields at their end, so they change their size:** `returned`, and `jobs_size` and
  `queue_returned`. Build again what uses their `sizeof`, has one inside a struct of its own, or walks `Thpool::jobs`,
  whose ring now has `jobs_size` places and not `queue_size`.
- **With threads and a full queue, an idle connection that is kept goes back to the queue when others wait,** instead of
  staying with its thread: its thread answers the ones that wait. It does not take a place of the queue, and it is taken
  again in its turn. It only happens with `http_cerver_set_keep_alive ()`. Before, when every thread had an idle
  connection and the queue was full, nobody else was answered until one of them sent a request or ended.
- **`thpool_get_queued ()` counts those connections too, so it can be more than `thpool_get_queue_size ()`,** and so can
  the queued jobs in the metrics. To know if a new job has a place use `thpool_is_full ()`, that does not count them.
- **`thpool_set_queue_size ()` returns 1 with more than `THPOOL_MAX_QUEUE_SIZE` (2^30),** and a cerver with such a queue
  (`cerver_set_thpool_queue_size ()`) does not start.
- **With threads, a client of a rejected request that still waits is not closed to make a place for an idle connection
  that the cerver closes.** When 256 wait, the idle ones are the first that are closed.
- **A response with its own `Connection` header, without `close` in it, gets another one with `Connection: close` when its
  connection is closed after it.** Before, nothing in the response said it, and a proxy could send its next request
  through a connection that was about to end. The responses with a 1xx status do not change.

## 2.1.3 (from 2.1.2)

An application does not need to be built again: nothing of the API changes.

- **The header of a part of a `multipart/form-data` request can have up to 16 params** (the `name`, the `filename` and
  the others of its `Content-Disposition`), and so can the `Content-Type` of the request. A request that goes over it
  in any of them is answered with 400 and its handler does not run; its connection is closed, and in HTTP/2 only its
  stream ends.
- **`cerver_teardown ()` waits for the calls to `cerver_shutdown ()` that already started in other threads.** It can
  take up to 4 more seconds when one of them does not return.

## 2.1.2 (from 2.1.1)

An application does not need to be built again: no function of the API changes, and the new field of `HttpCerver` is the
last one.

- **The rest of a rejected request is read for up to 30 seconds, or 5 without data, and without a limit of bytes,** instead
  of 1 second and 64 KB, so a client that sends its body slowly keeps its connection for that time.
- **With event loops those connections are still counted in `cerver_set_max_connections ()`,** now for up to that time.
- **With threads, one named `cerver-rejected` waits for those clients,** and for the ones of the idle connections that the
  cerver closes. It starts with the first of them, with two fds of its own, and ends with the cerver.
- **With threads, up to 288 of those connections can wait at once.** They are not counted in the limits of the cerver, so
  leave room for them in the limit of open files (`RLIMIT_NOFILE`). When 256 wait, the oldest one is closed for a new one,
  also for an idle one, and the client of a rejected request can lose its response.
- **`cerver_teardown ()` can take one second more than the drain timeout,** that it gives to the clients that still wait.
- **The pongs take a place in the queue of a WebSocket,** like the messages: when the queue has no place for one, only the
  pong of the last ping is sent, once there is a place.
- **Every request that has a byte of the early data of its connection (TLS 1.3, 0-RTT) is one of it.** Each one that is
  not an idempotent request without a body is answered with 425.
- **A request that asks for another protocol in the early data is answered with 425:** an Upgrade in HTTP/1.1, the
  extended CONNECT in HTTP/2. After the handshake it is handled like before.
- **In HTTP/2 only the streams of the early data are of it.** A stream that its client opens after the handshake is
  handled like in a connection without early data; all the streams of such a connection were taken as early data. One
  that arrives together with the end of a frame that started in the early data can still be answered with 425, and its
  client can send it again.
- **`TlsStats::early_data_accepted` counts every request that was answered from the early data,** as its text says: more
  than one for a connection whose client sent several.

## 2.1.1 (from 2.1)

An application does not need to be built again: the API only has two new functions.

- **A request with more than 4096 pairs in its query, or in its form (a body with the type
  `application/x-www-form-urlencoded`), is answered with 400 and its handler does not run.** Its connection is closed
  after the response; in HTTP/2 only its stream ends. `http_pairs_set_max ()` sets another number for the whole
  process, and with 0 there is no limit, like before.
- **`http_parse_query_into_pairs ()` returns NULL for a query with more pairs than that limit.** A query without pairs
  still gets an empty list.
- **`arena_reset ()` keeps up to a mebibyte of the chunks of an arena,** and releases the rest; it kept all of them.

## 2.1 (from 2.0.11)

The 2.1 is the 2.0 with an event loop, real keep alive, named pools, WebSocket, TLS, HTTP/2, a client of HTTP requests
and a remote authentication. This entry is what an application of the 2.0 has to check. The entries of its betas, from the
2.1b-43 to the 2.1b-8, are below with every detail; each one is about the beta before it, so a part of what they say was
never in a release of the 2.0, and another part is already in the 2.0.N releases.

**The 2.1 has every fix of the 2.0.11.** They came after the 2.1b-43, so they are in the next entry, with the other changes since
that beta.

**Update from any beta since the 2.1b-22.** In the betas from the 2.1b-22 to the 2.1b-43, a route that requires the
certificate of the client could run its handler without one.

**Build everything again.** The structs of the library changed their size, and `libcerver.so` keeps its name and its
SONAME: a program that was built with the headers of the 2.0 starts with the library of the 2.1 without an error, and
then reads the wrong fields. Build the application, its shared libraries and its bindings with the headers of the 2.1.
pycerver 1.1 looks for functions that have another name here, so it is only for the 2.0: use pycerver 1.2b-37 or a newer one.

**The library of the images needs libcurl.** They build it with `CURL=1`, so an image that copies `libcerver.so` from one of
them has to install it (`libcurl4` in Debian), or the program does not start. A build without `CURL=1` does not need it.
`CURL` in the makefile was the flags of the linker, and now it is 0 or 1.

**What compiles and works in another way**

- **`HttpRequest::query_params` and `HttpRequest::body_values` are NULL until their getters are called.** Code that
  reads the fields, like the examples of the 2.0 did (`http_query_pairs_get_value (request->body_values, "name")`),
  compiles with a warning (`-Wdeprecated-declarations`) and finds no value; with `-Werror` its build stops. Use
  `http_request_query_params_get_value (request, "name")` and `http_request_body_get_value (request, "name")`, or
  `http_request_get_query_params ()` and `http_request_get_body_values ()` for the lists. **A list is NULL when there are
  no pairs,** it was an empty one: check it before `dlist_start ()`.
- **A status or a header that changes after a response was compiled is sent.** It was ignored, also in the responses of
  `http_response_json_* ()`. The compiled `header` and `res` are released by that change, so do not keep them. A header that
  was set with `http_response_set_header ()` is kept.
- **The parser is llhttp in its strict mode.** A line of the request or a header that ends without its CR, a header that
  continues in another line, spaces after the size of a chunk or a quoted extension of a chunk that is not valid are
  answered with 400. `http_cerver_set_parser_lenient ()` accepts them again, except the extension, but each of its flags can
  open the cerver to request smuggling. The one for the headers in more than one line also stops checking their values.
- **A request with a version that is not HTTP/1.x is answered with a 505,** or with a 400 when that version does not exist.
  The version was not checked.
- **`http_cerver_set_max_url_size (http_cerver, 0)` and `http_cerver_set_max_header_size (http_cerver, 0)` set the default
  limit.** In the 2.0 they removed it, and only the 80 KB of the parser were left. Set a large value for a large limit.
- **The header of a compiled response does not have `Connection: close`** (`HttpResponse::header`, `HttpResponse::res`):
  it is added when the response is sent, after the other headers. A response with its own `Connection` header only has that
  one, it had both.
- **An endpoint with `HTTP_ROUTE_MODIFIER_WEB_SOCKET` of the routes tree needs its handlers and the GET method:** without
  them the cerver does not start. It started, and answered 501. A route of `http_route_create ()` still does.
- **More methods are known:** the 34 of HTTP and `QUERY`. `REQUEST_METHOD_UNDEFINED` is 255, `REQUEST_METHOD_SIZE` is 47,
  and a value like 8 is now `COPY`. Compare with the names, not with the numbers.
- **In a game cerver with `CERVER_HANDLER_TYPE_POLL`, the thread of a lobby gets the packets of a connection that joined it
  in one of its own events when the actions of that event return.** An action that waits there for one of those packets does
  not get it.
- **`http_cerver_is_ready ()` checks the pools of the cerver,** also the requests that wait for a place. It is still
  false before the cerver starts.

**What has another name**

There are no aliases, so the compiler finds all of them:

| 2.0 | 2.1 |
|---|---|
| `RequestMethod` | `HttpRequestMethod` |
| `http_method_str ()`, `http_request_method_str ()` | `http_request_method_to_string ()` |
| `HTTP_METHOD_GET` and the others of `enum http_method` | `REQUEST_METHOD_GET` and the others of `HttpRequestMethod` |
| `http_status_string ()` | `http_status_to_string ()` |
| `http_header_string ()` | `http_header_to_string ()` |
| `http_stage_string ()` | `http_stage_to_string ()` |
| `http_abort_reason_string ()` | `http_abort_reason_to_string ()` |
| `http_client_state_string ()` | `http_client_state_to_string ()` |
| `http_range_type_string ()` | `http_range_type_to_string ()` |
| `http_receive_status_str ()` | `http_receive_status_to_string ()` |
| `http_trusted_proxies_string ()` | `http_trusted_proxies_to_string ()` |

A value that is not in its table is `"Undefined"` in all of them; some returned `"NONE"`, `"None"` or their first value.
`http_cerver_is_ready ()` is in `cerver/http/core/pool.h`, and `http_request_method_is_valid ()` in
`cerver/http/requests/method.h`; `cerver/http/http.h` includes both.

**What is not there anymore**

- `cerver/http/parser/http_parser.h` with everything in it: `http_parser_* ()`, `http_errno_name ()`,
  `http_errno_description ()`, `http_should_keep_alive ()`, `http_body_is_final ()` and their types. An absolute url is
  read with `http_url_parse ()`.
- `HttpReceive::parser`, `settings` and `token` as they were: the parser is private.
- `http_receive_create_arena ()`, `HTTP_METHOD_MAP`, `HTTP_METHOD_NONE`, `HTTP_RESPONSE_EXTRA_HEADERS_SIZE`,
  `HTTP_RESPONSE_SEND_FILE_HEADER_SIZE`, `HTTP_RESPONSE_RENDER_TEXT_HEADER_SIZE` and
  `HTTP_RESPONSE_RENDER_JSON_HEADER_SIZE`.
- The values of `HTTP_ROUTE_SETTING_LIMITER`, `HTTP_ROUTE_SETTING_LISTENER` and `HttpReceiveDispatch` moved: a binding
  of another language takes them from the headers of the 2.1.

**What is deprecated**

- A web cerver logs one warning when it starts with routes of the first API (`http_route_create ()` with
  `http_cerver_route_register ()`), and another one with `CERVER_HANDLER_TYPE_THREADS`. Both work as in the
  2.0, and they go away in a later 2.x.

**What only changes when it is asked for**

- **The event loop is optional and it is off by default:** a cerver only uses it after
  `cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS)`, and only a web cerver can. It passed every test of the
  project, but it has not run for days with real applications yet. With it:
  - the connections are kept after a response, unless `http_cerver_set_keep_alive (http_cerver, false)`: a client that
    reads until the connection ends has to use the `Content-Length`, or to send `Connection: close`;
  - the `decode_data` of a route with a Bearer token and the generators of the names of the uploads run in the thread of
    the loop, so they must not wait;
  - a request that does not get a thread in `cerver_set_overload_wait_timeout ()` (32 seconds by default) is answered with
    a 503, and a cerver with `cerver_set_max_connections ()` connections (16384 by default) closes the one that has been idle
    for longer to accept another, and stops accepting when none is idle;
  - behind a proxy that keeps its connections, `http_cerver_set_keep_alive_timeout ()` has to be longer than the time that
    the proxy keeps an idle one.
- With `CERVER_HANDLER_TYPE_THREADS` and `CERVER_HANDLER_TYPE_POLL` each connection is still closed after its response,
  unless `http_cerver_set_keep_alive (http_cerver, true)`.
- TLS (`cerver_set_tls ()`), HTTP/2 (`http_cerver_set_http2 ()`), the named pools, the WebSockets and the remote
  authentication (that needs a build with `CURL=1`) do nothing until they are set.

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

The bodies of the requests of HTTP/1.1 that are read by pieces, in the event loops (`roadmap.md` §8.4.9.11). What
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

The last part of F9b (`roadmap.md` §8.4.9.3): the priorities of the responses (RFC 9218), a shutdown of HTTP/2 that does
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

The second part of F9b (`roadmap.md` §8.4.9.3): HTTP/2 in the event loops. What changes for code of the 2.1b-31:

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

HTTP/2 without its bridge (`roadmap.md` §8.4.9.3, the first of the three betas of F9b): the request of a stream is not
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

The warnings of what the 2.1 deprecates (`roadmap.md` §8.4.10) and what the 2.0b-82 changed outside of the multipart:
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

The remote authentication (F7 of `roadmap.md` §8.4.7): a custom authentication can ask another service by HTTP with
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

TLS in the event loop (F8b of `roadmap.md` §8.4.8.9): a web cerver with `CERVER_HANDLER_TYPE_EVENTS` can use TLS. A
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

TLS over threads and in the clients (F8a of `roadmap.md` §8.4.8): every TCP cerver (`CUSTOM`, `GAME`, `WEB`, `FILES`,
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

The WebSocket connections over the event loop (F6b of `roadmap.md` §8.4.6), their bounded queue and the API of the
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

The whole form of keep-alive (F4b of `roadmap.md` §8.4.4b) and the backlog of performance and of tests. Some structs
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

Named pools, and the health and ready routes (F5 of `roadmap.md` §8.4.5). Nothing changes for a cerver that does not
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

Keep-alive (F4 of `roadmap.md` §8.4.4): a connection handles more than one request. A cerver with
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

The event loop (F3 of `roadmap.md` §8.4.3): `CERVER_HANDLER_TYPE_EVENTS`, a new handler type that is opt-in and only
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
- `nightly` does not merge `http` anymore: its fixes are applied by hand (`roadmap.md` §8.4)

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
  the cerver answers 431). The cases are in `roadmap.md` §8.4.2
- `http_cerver_set_max_url_size ()` and `http_cerver_set_max_header_size ()` with 0 set the default value, the url and
  the headers limits are always active (0 disabled them)
- New: `HttpParserLenient`, `HTTP_PARSER_LENIENT_ALL`, `http_parser_lenient_string ()`,
  `http_parser_lenient_description ()`, `HttpCerver.parser_lenient` (ABI) and `http_cerver_set_parser_lenient ()`;
  the header value relaxed flag of llhttp (0x400) is not available, it loops forever with a NUL in a header value
- A method that the parser accepts and cerver does not know is answered with 501
- `cerver_http_requests_incompleted_total` counts the requests that llhttp could not parse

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
