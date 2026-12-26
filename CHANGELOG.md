## Core
- Requiring the data of a web cerver before it can be started
- Returning an error from all the starts of a cerver that failed

## Client
- Ending the connections of the clients that did not connect
- Comparing the sessions of the clients with both their locks
- Ending the received connections of a client in their thread
- Taking the players of the dropped clients out of their lobby

## Network
- Dropping the clients of UDP cervers in their receive thread

## Files
- Added a minimum rate for the files that the cervers receive

## Game
- Keeping the data of a game until its packet handlers return
- Sending to the players of each lobby without its game lock
- Documenting lobby handlers that run before the join ends

## Events
- Reading the loops of a cerver with atomics in every thread
- Documenting the max connections with many event loops

## HTTP
- Keeping the header of a list when the new one does not fit
- Logging the headers of the responses that were not added
- Sending the custom headers with long values without cuts
- Rejecting all the default headers that are set after the start
- Answering 500 to the responses that do not have a header
- Answering 500 to the requests without memory for header
- Answering 431 to the preflights whose headers can not fit
- Sending each file only up to the sizes that its headers have
- Counting with 64 bits the bytes of each part of the request
- Moving each saved file of the HTTP uploads only one time
- Handling the multi-part forms with only their last boundary
- Repeating only the idempotent requests of the HTTP client
- Ending the requests whose resolve was dropped by a pool
- Releasing the large buffers of the connections that are idle
- Looking again at deferred requests that expire in a handler
- Documenting the connect inside the close of a WebSocket

## Tests
- Added the test of a cerver that starts again after its failure
- Added the test of all the clients that have never connected
- Added the threads that compare the session of the clients
- Added the tests of accepted clients that are disconnected
- Added the tests of rejected files that clients keep sending
- Added the tests of all the files that are sent byte after byte
- Added the tests of the UDP clients that end in each thread
- Added the test of the data that a packet handler still reads
- Added the tests of the lobbies with players that never read
- Added the tests of the players that leave while others send
- Added the test of the loops that are read as a cerver starts
- Added the tests of all the lists of headers that are replaced
- Added the tests of the responses with long or lost headers
- Added the sweep of the memory that an HTTP cerver uses
- Added the sweeps of the requests with no header memory
- Added the tests of the preflights that ask for long headers
- Added the test of a file that grows while a client receives it
- Added the tests of the multi-part forms that have no parts
- Added the checks of the parts that are moved or very long
- Added the test of the memory of all idle HTTP connections
- Added the tests of the methods that the client sends again
- Added the test of a resolve that the pool of a cerver drops
- Added the tests of the deferred that expire in their handler
- Added the test of the connects in the close of WebSockets
- Ending the waits of the HTTP/2 test client with its windows
- Reading again after the signals in the secure tests of HTTP

## Examples
- Added a minimum rate of the uploads to the files example

## General
- Hunting the flaky tests of http in a separate scheduled job
- Added the changes of this 3.0b-30 to the incompatibilities