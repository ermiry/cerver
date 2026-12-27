## Core
- Keeping the balancers with clients that did not end in time
- Describing the balancers & admins that did not end in time
- Describing when a running cerver accepts its connections

## Client
- Closing the client sockets from inside their update threads
- Ending the connections whose update thread did not start
- Starting the handlers of any of the clients from one thread

## Network
- Clearing the send queue of an UDP peer that was removed

## Admin
- Keeping what all admins use when the cerver is torn down
- Checking the connection that gets removed from its admin

## Events
- Limiting the number of bytes in each send of the backends

## Crypto
- Refusing the ciphers which do not authenticate or encrypt

## HTTP
- Ending the connections of files when their header is invalid
- Ending the unread responses in the grace time of the drain
- Sending the file of a pipeline before taking its next request
- Sending the statuses without body using only their header
- Cutting only the sockets that are full until the drain is over
- Describing which of the responses are cut inside of a drain

## Tests
- Added the tests of the teardown of a balancer that is used
- Added the tests of the admins that work during a teardown
- Added the tests of the UDP peers with packets in a queue
- Added the tests of files that have a header that is not valid
- Added the tests of the streams that a client does not read
- Added the tests of the ciphers that are refused by a cerver
- Added the tests of the client connections that are stopped
- Added the tests of the stops whose clients are not reading
- Added the tests of pipelines that are requesting many files
- Added the test of the sends with more than 32 bits of size
- Waiting for the previous connection inside the tests of TLS
- Added the test of an end while the update thread is failing
- Added the tests of the statuses that never have their body
- Added the tests of the threads that start one client at once
- Added the tests of the stops whose clients are still reading
- Failing the test of analyzers when any of them did not end
- Analyzing the source files of cryptography with clang-tidy
- Yielding the CPU inside the tests of a stop that comes late
- Yielding the CPU in the test of the starts done at one time
- Waiting for the loops of cervers in the tests of WebSockets
- Setting the options of the cervers before they start in tests

## General
- Added the changes in the stops to the incompatibilities file
- Added the statuses without a body to the incompatibilities
- Added the end of the drain time to the incompatibilities file