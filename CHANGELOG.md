## General
- Running the fuzzers of HTTP/2 in the script & in scheduled
- Added a Dockerfile with h2spec & nghttp2 for the h2 tests
- Updated the roadmap and the CLAUDE.md to the 3.0b-22
- Added the changes of this 3.0b-22 to the incompatibilities

## Core
- Handling the events of the failed auths with no connection
- Ending the handling of the buffer of a dropped connection

## Events
- Limiting the looks of a late event loop by their time as well

## Files
- Handling the end of each file that is received by its pieces

## HTTP
- Checking the routes of a cerver before the ones of its files
- Ending the connections whose file is shorter than its head
- Added the Huffman code of HPACK with its decode tables
- Added the HPACK encoder & decoder with dynamic tables
- Added the frames of HTTP/2 with their readers and writers
- Added the states & the windows of the streams of HTTP/2
- Added the checks of the headers of the HTTP/2 messages
- Added the settings and the stats of HTTP/2 in web cervers
- Added the connections of HTTP/2 that the event loops run

## Examples
- Added an example of a web cerver that serves HTTP/2 too

## Tests
- Added a new test of the looks of a loop with a slow source
- Added tests of the files that a client leaves without its end
- Added a test of the packets that are left after a disconnect
- Added a client of the HTTP/2 frames for the tests of cerver
- Added the unit tests of the Huffman code in HPACK blocks
- Added the unit tests of the HPACK encoder & the decoder
- Added the unit tests of the frames of HTTP/2 connections
- Added the unit tests of the windows of all HTTP/2 streams
- Added the unit tests of the headers of an HTTP/2 message
- Added the unit tests of the settings of the HTTP/2 cervers
- Added the unit tests of the limits of an HTTP/2 connection
- Added the unit tests of the preface of HTTP/2 connections
- Added the unit tests of the requests of all HTTP/2 streams
- Added the unit tests of the responses of an HTTP/2 cerver
- Added the unit tests of the output of every HTTP/2 stream
- Added the tests of the server of HTTP/2 in the event loops
- Registering the tests of HTTP/2 in the makefile & its script
- Added the faults tests of the HTTP/2 connections in a loop
- Added a fuzzer of the blocks of HPACK with a seed corpus
- Added a fuzzer of the HTTP/2 frames with its seed corpus
- Added a differential fuzzer of HPACK against nghttp2 now
- Added the script that runs h2spec & the probes of HTTP/2