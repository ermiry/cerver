## General
- Added the tasks that the other threads can leave to a loop
- Keeping the requests that wait for a pool in the event loop
- Looking at what is ready before the timers of a loop expire
- Retrying the requests that wait for a pool before the timers
- Updated the roadmap with HTTP/2 in the event loops now
- Updated the CLAUDE.md with HTTP/2 in the events model
- Added the new changes of 2.1b-32 to the incompatibilities

## HTTP
- Moved the internals of HTTP/2 connections to their header
- Sending every frame of HTTP/2 through its own transports
- Limiting the bodies that each connection of HTTP/2 keeps
- Answering a 413 to the bodies over the memory of HTTP/2
- Added a deadline for the blocks of headers sent by pieces
- Added the queue of the output of the HTTP/2 connections
- Added the connections of HTTP/2 that the event loops run
- Detecting the prefaces of HTTP/2 in event loops by pieces
- Running the requests of HTTP/2 in the pool of its endpoint
- Ending the idle connections of HTTP/2 that a loop handles
- Starting the cervers with HTTP/2 in the event loops as well
- Releasing the rejected requests of a connection that ends
- Releasing the removed remote sockets after the loop step

## Examples
- Updated the example of HTTP/2 to choose its handler type
- Added a benchmark for many HTTP/2 connections at once

## Tests
- Added the tests of the tasks & the waiters of an event loop
- Added the tests of the event loops that come back too late
- Added the tests of the queue of the output of HTTP/2 now
- Running every test of the HTTP/2 server in the two models
- Added the tests of the limits of bodies & blocks in HTTP/2
- Added the tests of HTTP/2 that run only in the event loops
- Added a fuzzer of the frames that an HTTP/2 loop receives
- Added the faults tests of the HTTP/2 connections in a loop
- Running the clients & h2spec of HTTP/2 in the two models
- Added the tests of a cerver that is behind an HTTP/2 proxy
- Added the faults tests of the requests that a thpool rejects
- Added more tests of the remote requests of an event loop
