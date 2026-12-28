Cerver 2.0.11 fixes the connections of a client that are stopped while they work, and the notice of a teardown to clients that do not read. The code of an application does not change, and it does not need to be built again.

## Fixed
- The socket of a client connection is closed by its own update thread, not by the one that stops it
- A connection whose update thread could not start ends, and does not stay active
- The send queue and the handlers of a client start once when many threads start it
- A cerver that one of its handlers tears down keeps the memory that the handler still uses
- The packet that tells the clients about a teardown waits one second at most for all of them, and the one of the admins another second
- A files cerver behind a load balancer answers the requests of files with an error
- The files of the uploads and of the log are not inherited by the programs that an application runs

## Changed
- A response that cerver compresses has a weak `ETag`, also when the application set a strong one, and its `Vary` has `Accept-Encoding`
- `client_connect ()` waits up to 5 seconds for the thread of a connection that was stopped

## To update from the 2.0.10
- Call `cerver_shutdown ()` in a handler, and `cerver_teardown ()` in another thread
- Every change is in `incompatibilities.md`
