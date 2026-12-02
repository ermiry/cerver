## General
- Updated the roadmap with what the 2.1b-26 did of HTTP/2
- Updated the CLAUDE.md with the HTTP/2 code & its tests
- Added the changes of the 2.1b-26 to the incompatibilities

## HTTP
- Added the frames of HTTP/2 with their incremental parser
- Added the Huffman code of HPACK with its table of codes
- Added HPACK with its tables, its integers & its two coders
- Added the states of a stream of HTTP/2 & its flow windows
- Added the checks of the fields of a request & of its trailers
- Added the bridge between a stream of HTTP/2 & HTTP/1.1
- Added the settings & the stats of HTTP/2 of HTTP cervers
- Added the connection of HTTP/2 with its thread & streams
- Added the stream of HTTP/2 of a receive & cerver settings
- Sending the response of a request of HTTP/2 by its stream
- Added the trailers to the end of a streamed response body
- Giving the connections that speak HTTP/2 to their threads
- Added the metrics of HTTP/2 connections & their streams
- Included the HTTP/2 headers in the HTTP umbrella header
- Added an example of a web cerver that serves HTTP/2 too

## TLS
- Offering h2 in the ALPN of web cervers that serve HTTP/2

## Tests
- Building the tests of HTTP/2 & running them with the units
- Added unit tests of the Huffman code of HPACK of HTTP/2
- Added unit tests of HPACK with the examples of RFC 7541
- Added the unit tests of the frames of HTTP/2 in every split
- Added unit tests of the states of a stream & of its windows
- Added the unit tests of the checks of the fields of a stream
- Added the unit tests of the bridge of HTTP/2 with HTTP/1.1
- Added a client of raw frames of HTTP/2 to the server tests
- Added the tests of cervers that serve HTTP/2 connections
- Registered every test of HTTP/2 in the main of their binary
- Added the faults tests of the allocations of HTTP/2 coders
- Added a fuzzer of the blocks of HPACK with a seed corpus
- Added a fuzzer of the HTTP/2 frames with its seed corpus
- Running the fuzzers of HTTP/2 in the script & in scheduled
- Added a Dockerfile with h2spec & nghttp2 for the h2 tests
- Added the script that runs h2spec & the probes of HTTP/2
- Fixed a test of TLS whose stuck clients read their answers
- Suppressing a false positive of scan-build in HTTP/2 code
