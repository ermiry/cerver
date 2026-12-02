## General
- Added the changes of the 3.0b-14 to the incompatibilities

## Client
- Reading a cerver info without freeing the client connection
- Keeping the connection of a request whose response fails

## Core
- Logging the errno of a start of a cerver that fails anywhere
- Refusing the connections that arrive while the cerver stops

## HTTP
- Computing the uptime metric of a cerver for each response
- Returning the values of the http getters without their const
- Renamed the public http functions that had the old names
- Marking the exports of the internal http headers as private
- Added the timeouts, origins, JWT & uploads of the routes
- Giving up the deferred requests nobody completes in time
- Remembering the addresses of the hosts in an HTTP client

## Tests
- Added tests of the connects & requests that cervers close
- Watching the allocations & their frees in the faults binaries
- Added a faults test for the client update thread that leaked
- Checking the start of the cervers of the tests with its errno
- Testing the settings that the groups & the endpoints have
- Testing the deferred requests that nobody completes at all
- Testing the requests that come in while a cerver is stopping
- Reading the responses of each piece that the fuzzers feed
- Testing the addresses of hosts that the HTTP client keeps
- Added the integration pair of the HTTP client & with nginx
