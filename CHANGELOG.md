## HTTP
- Added TLS and the protocol of a server to the HTTP client
- Refused the urls that have a path in the brackets of a host
- Refused the urls whose host is followed by some fragment
- Sending every request with the TLS that its client has then
- Resuming no session of TLS whose certificate has expired
- Sending the alert of each handshake of TLS that has failed
- Added bodies in pieces, pause and cancel to HTTP clients
- Keeping the paused requests that wait & bodies cut in half
- Reading the pools of the HTTP clients with an atomic load
- Looking for a host once when many HTTP requests need it

## Tests
- Added the tests of HTTP clients with TLS and its protocols
- Added the tests of the HTTP clients with bodies by pieces
- Added the faults of all the bodies in pieces of HTTP clients
- Added the tests of requests that wait for the same address

## Examples
- Added a service that uses https to the async web example
- Added a download by pieces to the async example of web

## General
- Added the changes of this 3.0b-41 to the incompatibilities