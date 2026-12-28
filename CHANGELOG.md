## Client
- Keeping one thread in the handlers of a client that restarts
- Waiting for all the handlers of a client that is being deleted

## Network
- Setting the send queue of connections with atomic stores
- Creating one send queue when two handlers set it at once

## HTTP
- Failing the piece of a stream in the last second of its drain
- Counting only the heads in the size of the response heads

## Tests
- Added the tests of the handlers of a client that reconnects
- Added the tests of clients deleted while their handlers run
- Added the test of a send queue that is set as its peer ends
- Added the test of handlers setting one send queue at once
- Checking the data that a TLS cerver releases after a drain
- Added the tests of the slow streams that a drain has to cut
- Added the tests of the heads that are bigger than the limit
- Added the test of a slow upload when its cerver is drained

## General
- Added the threads of a handler to the incompatibilities file
- Running the repeated tests of WebSockets in their own job
- Added the drain of the streams to the incompatibilities file
- Added the connection send queue to the incompatibilities