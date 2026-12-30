## HTTP
- Added a notice for a deferred request whose client is gone
- Added the Hosts & the errors of a gateway to HTTP clients
- Added the HTTP responses in pieces that say their lengths
- Added the low mark & the progress to deferred responses
- Added the paths that an HTTP gateway refuses & its tests
- Added the headers of a gateway with a corpus of requests
- Added the servers of a gateway with their weight & health
- Added a gateway that balances requests between servers

## Tests
- Added the tests of the deferred responses of the gateway
- Added the tests of the HTTP gateway with servers that fail
- Added the transfers of gateways with clients that are slow
- Added the faults of an HTTP gateway without any memory
- Added the fuzzer of the paths & the headers of a gateway

## Examples
- Added a gateway with two servers to the examples of web

## General
- Added the changes of this 3.0b-43 to the incompatibilities