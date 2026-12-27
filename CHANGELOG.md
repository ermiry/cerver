## HTTP
- Rejecting the managed headers that handlers set by name
- Added the pools whose requests the applications can take
- Added the external pools to the stats and metrics of HTTP

## Tests
- Added the tests of the managed headers that are replaced
- Added the tests of the external pools and of how they stop
- Added the tests of the external pools with HTTP/2 streams
- Added the tests of the external pools without any memory
- Waiting until the tunnels are open in the test of the trailers
- Waiting for the start of a cerver in the tests of its JSON log
- Comparing the wait for a place with the precision of a loop

## Examples
- Added the web example of threads that take their requests

## General
- Added the changes of this 3.0b-34 to the incompatibilities