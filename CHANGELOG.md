## General
- Running the session, response & TLS fuzzers in scheduled
- Updated the roadmap and the CLAUDE.md to the 3.0b-26
- Added the changes of this 3.0b-26 to the incompatibilities

## HTTP
- Added the settings of HTTP/2 to the HTTP client of cerver
- Added the sessions of an HTTP client that speaks HTTP/2
- Sending the requests of the clients in HTTP/2 connections
- Limiting the requests to the HTTP/2 servers that end early

## Tests
- Added the tests of the HTTP/2 settings of the HTTP client
- Added the unit tests of the HTTP/2 sessions of each client
- Added the tests of the connections of clients with HTTP/2
- Added tests of the clients of HTTP/2 servers that end early
- Added the faults tests of the HTTP/2 requests of the client
- Added a fuzzer of the HTTP/2 sessions of the HTTP client