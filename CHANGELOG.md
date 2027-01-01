## General
- Added the changes of this 3.0b-51 to the incompatibilities

## HTTP
- Added a shared buffer for small messages of WebSockets
- Added the memory of the WebSocket queues to their docs
- Added what the stats of a buffer that was cut do not count

## Tests
- Added the test of WebSocket queues with small messages
- Added the tests of the small messages of HTTP/2 and TLS
- Added the tests of the small messages that share a buffer
- Fixed the small messages test to wait until its queue is full
- Fixed the fuzzer of the queue for the messages of a buffer