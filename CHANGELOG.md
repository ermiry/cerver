We recommend to update every server that receives files behind a middleware, has an admin cerver or runs the methods of its WebSockets in the loop. The code of an application does not change, unless a middleware stops a request and uses its files after it. It does not need to be built again.

## Fixed
- The uploaded files of a request that a middleware stops are deleted when the request ends, unless the middleware kept them
- A broadcast to the admins does not hold the connections that authenticate while it waits for one of them

## Changed
- With `http_web_socket_settings_set_loop_callbacks ()`, the methods of the messages of a WebSocket that arrived together run in turns of about a millisecond, so the other connections and the timers of the loop do not wait for all of them
- `cerver_teardown ()` waits for the broadcasts to the admins that already started

## To update from the 2.1.4
- Every change is in `incompatibilities.md`
