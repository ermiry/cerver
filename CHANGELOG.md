## General
- Keeping a balancer when its clients did not end in the stop
- Reading the socket of one connection with its close mutex
- Keeping a client until the last one of its threads has ended
- Setting the client of a connection that an application reads
- Refusing to tear down a client inside of its own close event
- Keeping what the admins are using in the cerver teardown
- Refusing the ciphers which do not authenticate or encrypt
- Added the exception of the balancers to the uploads docs
- Setting the send queue of a connection with atomic stores
- Creating one send queue when two handlers set it at once
- Added the new changes of 2.1b-42 to the incompatibilities

## HTTP
- Cancelling the responses that nobody is reading in a drain
- Cancelling the TLS responses that nobody reads in a drain
- Cancelling the HTTP/2 frames that nobody reads in a drain
- Ending the unread responses of event loops during a drain
- Sending the statuses without a body with just their header
- Writing the ids of a request in the log of its remote answer
- Failing the pieces of the streams when the drain must end
- Ending all the incomplete requests when the drain expires

## Tests
- Added the tests of the teardown of a balancer that is busy
- Added the tests of clients that are deleted by their threads
- Added the tests of client_receive () with a new connection
- Added the tests of the clients that end inside a close event
- Added the tests of the admins that work inside a teardown
- Failing the test of analyzers when one of them did not end
- Added the tests of the clients that do not read in the drain
- Added the tests of TLS clients that do not read in the drain
- Added the tests of the HTTP/2 clients that are not reading
- Added the tests of the responses that cannot have a body
- Added the tests of HTTP/2 for the statuses without a body
- Added the tests of the ciphers that a cerver never accepts
- Added the tests of the log lines of a remote authentication
- Giving one millisecond of margin to the tests of a pool wait
- Added the tests of the streams without an end in the drain
- Added the tests of HTTP/2 for the streams without an end
- Added the tests of the slow uploads while the cerver ends
- Added the test of the send queues set in the end of a peer
- Added the test of two handlers that set one queue at once
