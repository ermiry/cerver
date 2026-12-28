## General
- Keeping one thread in the handlers of a client that restarts
- Waiting for all the handlers of a client that is being deleted
- Sending files with kTLS only while the client can take them
- Writing the records of kTLS without blocking on the socket
- Added the new changes of 2.1b-43 to the incompatibilities

## HTTP
- Waiting less for clients that do not close as the drain ends
- Marking the lists of pairs that a request has as deprecated

## Tests
- Added the tests of the handlers in a client that starts again
- Starting the tests of each HTTP cerver with its threads idle
- Added the test of a late response with a client that is open
- Added the tests of kTLS with clients that do not read at all
- Waiting for the line of each request in the tests of the logs
