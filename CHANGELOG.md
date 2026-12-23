## General
- Added the WebSockets queue fuzzer to the scheduled job
- Updated the roadmap and the CLAUDE.md for the 3.0b-21
- Added the changes of this 3.0b-21 to the incompatibilities

## Events
- Sharing a pass of epoll between handles that keep reading
- Added works with an owner to the event loops dispatchers

## HTTP
- Renamed the HTTP WebSockets with a cerver_http_ prefix
- Added a new public header with the codes of WebSockets
- Moved the HTTP WebSockets to the event loops of cerver

## Examples
- Updated the WebSockets example with queues & on_drain

## Benchmarks
- Using the WebSockets on event loops in the bench server

## Tests
- Added a test of the backend with handles that always read
- Added unit tests of the works with owner in the dispatcher
- Registering the tests of the dispatchers in the events tests
- Added the echo handlers that the WebSockets tests share
- Updated the WebSockets server tests with queues & turns
- Updated the WebSockets client tests with async connects
- Using a cerver memory budget in WebSocket deflate tests
- Updated the faults of the WebSockets that own no threads
- Added tests of the WebSockets of a pool that gets drained
- Giving the new WebSockets handlers to the listeners tests
- Using the event loops WebSockets in the receive unit tests
- Using the WebSockets settings in the keep alive unit tests
- Updated the routes tree tests without WebSockets setters
- Using the WebSockets queue in the web integration server
- Updated the autobahn server for WebSockets of the loops
- Using the async WebSockets client of the web tests client
- Updated the autobahn client with the client of event loops
- Added the unit tests of the events of WebSockets in a pool
- Registering the events tests in the WebSockets tests main
- Added a fuzzer of the queue of the frames of WebSockets
- Running the WebSockets queue fuzzer with the fuzz script
- Counting more WebSockets messages in allocations guard
- Running autobahn with backends for the WebSocket client
- Updated the valgrind suppressions with WebSockets tests