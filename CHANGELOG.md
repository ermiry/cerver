## General
- Running the HTTP/2 script with the sanitizers in scheduled
- Updated the roadmap and the CLAUDE.md to the 3.0b-23
- Added the changes of this 3.0b-23 to the incompatibilities

## Core
- Handling the actions that end their own cerver event types
- Handling the actions that end their own cerver error types
- Checking whether the data of a custom cerver has its files

## HTTP
- Answering all the requests without memory for their values
- Checking the multi-part type with any case and its spaces
- Rejecting the multi-part bodies without their last boundary
- Printing the parts of the HTTP requests that have no name
- Keeping the files of the parts that the handlers had moved
- Opening the files of the responses before all their headers
- Handling the ranges & the HEAD requests of all the videos
- Continuing the outputs whose parts are all empty in a loop
- Answering a WebSocket close after its previous messages
- Checking the initial windows of the settings of HTTP/2 too
- Checking the idle times of HTTP/2 connections that expire
- Ending the streams of every HTTP/2 connection that failed
- Limiting the times of the HTTP/2 frames that are not whole
- Handling the frames of the streams that were reset before
- Resetting only the HTTP/2 stream whose file was cut short
- Added the time of HTTP/2 responses to their send timeout

## Tests
- Added the tests of the events and of the errors of a cerver
- Added new tests of the file requests in the custom cervers
- Added the faults tests of the values of each HTTP request
- Added more tests of the parts and the files of the requests
- Added tests of the close with messages in all the handlers
- Updated the unit test of the ranges of the HTTP/2 settings
- Added the steps of the server to the client of HTTP/2 tests
- Added more tests of the HTTP/2 servers in the event loops
- Added the tests of HTTP/2 that move the clock of the loop
- Waiting for the last queued request in the test of the drain
- Running the cuts of the HTTP/2 streams in the disconnect
- Added a fuzzer of the HTTP/2 connections with its corpus