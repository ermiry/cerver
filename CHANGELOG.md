Cerver 2.2.2 keeps connections that a very late event loop closed with data that it had already received. Nothing changes in the API, and an application of the 2.2 does not have to be built again.

All of it is only about the event loops (`CERVER_HANDLER_TYPE_EVENTS`), also what it says of TLS: they are optional and off by default.

## Fixed
- An event loop that is very late does not close a new connection whose first data it has not read yet, in its request or in its handshake of TLS: it is read when its turn comes, and its timeouts start then
- A connection that sends nothing is closed in time, as before

## Known limits
- Each part of a handshake of TLS that waited for its loop has the whole timeout again, so a handshake can last longer than it
- A loop that never catches up keeps those connections, up to the maximum of connections of the cerver, or until it reads them: a handler that takes long belongs in a pool
- A request that had already started, a kept connection that waits for its next request, and the streams of a connection of HTTP/2 have the same timeouts as before, also when their loop is late

## To update from the 2.2.1
- Replace the library: there is nothing to change in an application
