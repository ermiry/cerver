## Core
- Writing the binary semaphores again using only its header
- Deleting the elements that pools or the log could not keep

## Client
- Keeping the clients until the last packet of them is deleted
- Ending the send queue at the same time as its connection
- Ending the clients only once, also the UDP peers & admins
- A client that already ended does not get more connections
- Keeping the clients until the last one of the threads ended

## Network
- Checking the version in the header of each UDP datagram
- Dropping the UDP datagrams without the token of its peer

## Handlers
- Holding the connections of the packets that a handler has
- Deleting the packets that wait in the handlers that stopped
- Keeping the client & the connection of the queued packets

## Game
- A connection that leaves its client forgets its lobby as well

## HTTP
- Returning an error when a HTTP cerver has no routes tree
- Keeping the managed headers of responses for the cerver
- Printing the stats of the HTTP cervers without their routes

## Tests
- Added the tests for the semaphores with threads that wait
- Added the tests of the HTTP cervers without a routes tree
- Added the tests of the references of clients & connections
- Added the tests of the forged datagrams & of their version
- Added the tests of the lobby clients that a handler can end
- Added the test of the connections stopped in their handler
- Added the tests of clients that are deleted by their threads
- Added the tests of the managed headers in every function
- Added the tests of the maps, the parts and of empty trees
- Failing the analyzers with the files that gcc did not analyze

## General
- Setting a SONAME for the shared library without a version
- Added the changes of this 3.0b-32 to the incompatibilities