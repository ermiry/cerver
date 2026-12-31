Cerver 2.3 helps a service to restart without failed requests, and to answer in time when it gets more requests than it can handle. An application of the 2.2 has to be built again with the new headers when it reads `Cerver`, `HttpCerver`, `HttpReceive`, `HttpRouteSettings` or `HttpRouteStats`: no function changed its signature.

The stop in two steps and the limits of the load are off by default. A web cerver that stops now accepts the connections that already wait in its port, for up to 250 milliseconds, or 500 with threads when new ones do not stop coming; `cerver_set_stop_accept_timeout ()` changes it.

## New
- **A stop in two steps:** with `cerver_set_stop_delay ()` the first request to stop only tells the clients that the cerver is leaving. Its ready route answers 503, each HTTP/1.1 connection is closed after its next response and each HTTP/2 one gets its GOAWAY, while the port is still open. A second request to stop ends the wait. A signal that interrupts `cerver_start ()` starts it too, also when its handler does not call `cerver_shutdown ()`
- **A web cerver that stops accepts the connections that already wait in its port,** for up to 250 milliseconds (`cerver_set_stop_accept_timeout ()`, 0 to close it at once). Before, the stop reset them. The last thing that it does before it closes the port is to ignore the new connections for about a millisecond: their clients try again a second later, instead of losing a request
- **The time of a request:** `http_endpoint_set_timeout ()` and `http_group_set_timeout ()` set it, and a handler asks how much it has left with `http_receive_get_time_left ()`
- **Limits for the load:** `http_pool_set_queue_timeout ()`, `http_cerver_set_queue_timeout ()` and `http_pool_set_max_parked ()` answer 503 to the requests that waited too long for a thread, without running their handlers
- With event loops, the admin routes and the metrics have a thread of their own, so they are answered when the other ones are busy
- With event loops, the metrics count the requests that were refused, for each pool and for each endpoint
- Less work for each request: a known header is found by its length and two of its letters, the address of the client is not read again without trusted proxies, and the line of a request is not prepared when the log is quiet. The responses are the same, byte by byte
- A guide to restart a service behind nginx, `rolling-restart.md`, and an example, `examples/web/overload.c`

## What changes for an application
- Everything that reads `Cerver`, `HttpCerver`, `HttpReceive`, `HttpRouteSettings` or `HttpRouteStats` has to be built again: they have new fields. No function changed its signature
- A cerver with event loops and admin routes has one thread more, the pool `admin`
- With event loops, the 503 of a request that the cerver can not run asks its client to come back in 1, 2 or 3 seconds, in turns. Before it was always 1 in HTTP/1.1, and HTTP/2 did not say it
- With a stop delay, `cerver_start ()` returns when the delay and the drain end, not right after `cerver_shutdown ()`
- The port of a web cerver that stops can stay open for up to 500 milliseconds with threads
- When two threads call `cerver_teardown ()`, only one tears the cerver down, and the other one waits for it
- A client that sends a file to a cerver without files gets a `CERVER_ERROR_SEND_FILE`, and its connection ends

## Fixed
- With early data (off by default), an HTTP/2 request that arrived after the handshake could get a 425 that was not its own. The 2.1 and the 2.2 also do it

## Limits to know
- A handler that runs is never interrupted: the time only stops the requests that did not start
- The time in the queue is checked when a thread takes the request. While every thread is busy, nobody is answered
- The limits of the load need event loops (`CERVER_HANDLER_TYPE_EVENTS`): with threads there is no queue of requests
- A client that is far can still lose a connection whose handshake takes more than a millisecond when the port closes: a stop delay behind a balancer avoids it
- A client that connects in the last millisecond waits about a second until it tries again
- Where the system does not allow a filter in the port, a client of the same network whose packets start with 255 hops can still lose its connection in that last millisecond
- With event loops, the connections that still wait when the time to accept them ends are reset
- Every change is in `incompatibilities.md`
