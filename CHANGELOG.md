Cerver 2.2 lets a handler answer later, send live events, and leave works for after its response. An application of the 2.1 has to be built again with the new headers when it reads `HttpReceive`, `HttpCerver` or `sizeof (Socket)`: no function changed its signature.

The event loop is still optional and off by default. The live events need it, and only with it a deferred request leaves its thread free. It passed its tests, but it has not run for days with real applications yet.

## HTTP
- Deferred responses: `http_receive_defer ()` lets a handler return without an answer, and any thread completes the request later with `http_receive_complete ()`. It has 60 seconds by default, and then its client gets a 503
- Live events (Server-Sent Events): `http_event_stream_open ()` keeps a response open, and `http_cerver_events_publish ()` sends an event to every client of a channel. Only with `CERVER_HANDLER_TYPE_EVENTS`
- Works after the response: `http_receive_after ()` runs a function when the response was already sent, in threads of its own. It is not a durable queue: what is waiting is lost when the process ends without a teardown
- The three work in HTTP/1.1, in HTTP/2 and with TLS, have their series in the metrics, and an example in `examples/web`: `deferred.c`, `events.c` and `after.c`

## Changed
- In HTTP/1.1, a response that cerver compresses keeps its connection
- A body with the `Transfer-Encoding` of its handler is not compressed anymore
- When a handler sets a `Transfer-Encoding` and a `Content-Length` in the same response, cerver sends only one of them
- In HTTP/1.1, a response that an authentication handler sends ends its connection, and says it with `Connection: close`
- A connection of HTTP/2 that ends waits for a slow client that is still reading its responses
- With `CERVER_HANDLER_TYPE_POLL`, and while a connection waits to authenticate, a client that asks and does not read loses its connection after one second, so the others do not wait for it. `cerver_set_poll_send_timeout_milliseconds ()` changes it
- A cerver that stops waits for its deferred requests, closes its live events and ends the sends of its main poll

## Known limits
- A client of HTTP/2 that reads nothing for longer than the idle timeout (5 seconds by default) can still lose the end of its last response
- In HTTP/2 a long burst of live events closes the clients whose queue gets full, also when they read: a larger `max_queue`, or pauses between the events, avoid it

## To update from the 2.1.5
- Build again the applications, the libraries and the bindings that read `HttpReceive` or `HttpCerver`, that use `sizeof (Socket)`, or that have a `Socket` inside a struct of their own
- Every change is in `incompatibilities.md`

## The 2.1
- The 2.1.5 is its last release: its next fixes are releases of the 2.2
