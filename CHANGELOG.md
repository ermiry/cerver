Cerver 2.4 can keep the answers of an endpoint, answer the client of a handler that takes too long, and free the threads that wait for clients that do not read, when it is told to. An application of the 2.3 has to be built again with the new headers when it reads `Balancer`, `BalancerRoute`, `HttpReceive`, `HttpCerver`, `HttpRouteSettings` or `HttpRouteStats`: no function changed its signature.

The three are off by default. Without the last one, a pool is as in the 2.3: with as many clients that do not read their responses as it has threads, its other requests wait until a send timeout ends. `http_cerver_set_send_pressure_relief ()` turns it on. It can also end the response of a client that does read, so read its limits below before.

## New
- Responses cache: `http_cerver_create_cache ()` and `http_endpoint_set_cache ()` keep the answers of the GET of an endpoint in memory, separated by its scope (`HttpCacheScope`), that is mandatory. `http_receive_add_cache_tag ()` and `http_cache_invalidate ()` remove them by tag. There is an example, `examples/web/cache.c`
- `http_endpoint_set_timeout_answer ()` and `http_group_set_timeout_answer ()`: when the time of the endpoint ends (`http_endpoint_set_timeout ()`) and nobody started the response, cerver sends a 503. A handler with this option can still defer its response
- Relief of the pools, off by default (`http_cerver_set_send_pressure_relief ()`): while all the threads of a pool but one wait for their clients, and a request waits for a thread, cerver ends the response whose client takes the least, if it takes less than 8 KiB per second
- The metrics have the counters of each cache, and `cerver_http_requests_timed_out_total` and `cerver_http_requests_timed_out_running` for each endpoint

## What changes for an application
- Everything that reads `Balancer`, `BalancerRoute`, `HttpReceive`, `HttpCerver`, `HttpRouteSettings` or `HttpRouteStats` has to be built again: they have new fields
- Only in a cerver that turns the relief on: a client that does not read, or reads slowly, can lose its response before its send timeout. Its connection is reset in HTTP/1.x, and only its stream ends in HTTP/2, except without event loops when its thread was writing in the shared socket. `http_cerver_set_send_pressure_min_rate ()` changes the minimum
- A slot of the routes of a load balancer rests for one hour after its last generation, so the route id of a connection that ended is not used again before

## Limits to know
- **A kept answer skips its handler:** a permission that the handler checks is not checked for the requests that get it. The scope has to add everything that the handler reads to answer. The authentication and the middlewares do run for every request
- `http_cache_scope_public ()` only sees the credentials that cerver knows: an endpoint that uses a header of its own needs a scope of its own
- Only a GET with a 200 is kept, and only a whole response. A request with a body always runs its handler
- Only the endpoints of the routes tree (`HttpEndpoint`) can keep their answers, not the routes of the first API (`HttpRoute`)
- Each process has its own cache: with two copies of a service, what one invalidates is still served by the other until its seconds end
- The requests that ask for the same answer at the same time do not wait for the first one: with nothing kept, each one runs its handler
- The cache and the 503 of a late handler need event loops (`CERVER_HANDLER_TYPE_EVENTS`): with another handler type the cerver starts, says it in its log, and every request runs its handler as before
- A late handler is not interrupted and keeps its thread. What it sends later is discarded. It does not work for WebSockets, live events nor bodies that are read by pieces
- An HTTP/1.1 connection is closed after that 503. An HTTP/2 one goes on, but its stream keeps its place until the handler returns
- Without the relief, as many clients that do not read as a pool has threads keep all of them until a send timeout ends. Three things help, also with the relief: a pool of its own for the large responses (`http_cerver_pool_create ()` and `http_group_set_pool ()`), more threads (`cerver_set_thpool_n_threads ()`), and fewer of those responses at a time (`http_limiter_set_max_concurrent ()`)
- With the relief, a client that does read can lose its response while the pool is under pressure: in HTTP/2, one that only tells what it read every few megabytes, also at some hundreds of KiB per second; one that slows down after a fast start; and in HTTP/1.x one that stops for some seconds after it
- With the relief, while the pool is under pressure, a client that reads in bursts can be taken for one that does not read, and so can one that reads less than around 50 KiB per second from a buffer of its own
- The relief does not remove the cost of those clients: each one still keeps a thread for around two seconds and a half, and one that is far away for around four and a half, or longer when it takes some of its response before it stops
- With the relief, a client that reads and is far away is judged only after two round trips to it, two seconds and a half at most: with a round trip of more than around 1.1 seconds it can still be taken for one that does not read
- The relief only counts and ends the responses that a thread of their pool sends: one that another thread sends after `http_receive_defer ()` keeps its whole send timeout. Without event loops, the thread of its handler waits for it too, and with two of those in a pool the relief does not act
- A route that answers when it is late costs more CPU for each request, above all with few connections and a handler that answers at once
- Every change is in `incompatibilities.md`
