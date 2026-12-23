## General
- Updated the roadmap and the CLAUDE.md for the 3.0b-19
- Added the changes of the 3.0b-19 to the incompatibilities

## Core
- Draining all the steps of a cerver until one shared deadline

## Events
- Removing a timer that expired with the one being reported
- Ending the parked requests of a loop with its pools closed
- Clearing the stop of a handle whose accept is asked again
- Asking again for the accept that a backend ended by itself
- Looking at the backend before the timers of the late loops
- Giving the free places of a pool before its own waits expire

## Threads
- Added a drain of the thpools until the deadline of its caller

## HTTP
- Fixed the HTTP client request left once its connection fails
- Keeping the connection of a HTTP request that was resent
- Added the connections limit by destination to HTTP clients

## Tests
- Added the tests of the thpool drained until some deadlines
- Added the test of a timer removed by one reported before
- Added the tests of the drain deadline & of its second pass
- Added the test of an accept error after the stop in io_uring
- Added the test of the accept that its backend ended alone
- Added the tests of a loop that comes back late to its timer
- Added the test of a parked request with a place & late loop
- Added the faults test of a connection failing once resolved
- Added the check of a connection kept by a resent request
- Added the tests of the connection limit of the HTTP clients
- Added the fault tests of the connections limit of the clients
- Added the test of a limit in the HTTP client of a web cerver