## General
- Added a function to know if a socket still sends some data
- Added the changes of this 3.0b-45 to the incompatibilities

## HTTP
- Refusing a long Host in the gateways that send it as it was
- Added what a redirection takes to other servers to its docs
- Refusing the limits of 0 connections in the HTTP gateways
- Keeping a server when its requests only waited for a place

## HTTP/2
- Waiting for the slow clients of HTTP/2 as connections end
- Giving the places of the connections that end to new ones
- Not waiting for the client of an HTTP/2 connection in error

## Tests
- Added the tests of the slow HTTP/2 clients which still read
- Added the test of slow HTTP/2 clients which have an error
- Testing a request that waits for a connection being opened