## General
- Added a warning about the threads that wait for slow data
- Keeping the cerver that a handler of its admins tears down
- Limiting how long the clients of a cerver hold its teardown
- Limiting how long the admins of a cerver hold its teardown
- Keeping the cerver that is torn down by one of its handlers
- Leaving a client that was not welcomed out of a broadcast
- Holding the stop of a connection until its handler connects
- Replaced the __strtok_r () of glibc by the POSIX strtok_r ()
- Releasing the chunks that an arena has over what it keeps
- Limiting how long the main poll waits for one client to read
- Limiting how long a client on hold keeps the others waiting
- Ending the sends of the poll of a cerver when it is stopped
- Added the changes of this 3.0b-44 to the incompatibilities
- Added the params of each part to the incompatibilities file
- Added the slow streams of HTTP/2 to the incompatibilities

## HTTP
- Sending the Vary and ETag that a compressed body needs
- Sending no body in the 503 and 504 of the HEAD requests
- Copying the descriptors of files to send with CLOEXEC on
- Described how a compression changes the ETag and Vary
- Opening the files of uploads and of the log with CLOEXEC
- Sending the parts of a deferred response in only one send
- Improved the time of the CRC-32 with steps of eight bytes
- Starting every request without an authentication that runs
- Telling the clients of a rejection that it ends its connection
- Keeping the connection of a body that cerver compressed
- Documenting the responses of the authentication handlers
- Rejecting a Transfer-Encoding that handlers set by its type
- Keeping the length that a handler sets for a HEAD request
- Keeping the length of a HEAD request only when it is valid
- Documenting when a rejection ends a HTTP/1.1 connection
- Never keeping the connection that an authentication ends
- Limiting the pairs of the query & of the form of any request
- Limiting the params of the header of the parts of a request

## HTTP/2
- Sending the files of HTTP/2 without a copy per each frame
- Keeping the streams of HTTP/2 while their clients are slow

## TLS
- Reading what a client of TLS sent before it reset its socket
- Ending a connection whose client ended its session before

## WebSockets
- Asking first for the last step at the end of the WebSockets

## Tests
- Added the tests of the Vary and the ETag of an application
- Added the tests of the HEADs with a 503 or a 504 answer
- Added the test of the descriptors that a new process gets
- Added the tests of HTTP/2 bodies with their authentication
- Failing the tests of the allocations when a count is missing
- Added the test of a zstd block that has a lot of sequences
- Added the test of frames from the official zstd compressor
- Added the tests of the admins that tear down their cervers
- Added the tests of a teardown with clients that do not read
- Added the tests of the descriptors of uploads and the logs
- Added the test of a teardown with admins that do not read
- Added the tests of files whose frames wait for their clients
- Added the tests of the handlers that stop their own cerver
- Added the tests of the responses whose parts go together
- Added the test of a broadcast to a client without welcome
- Waiting for the socket of the event in the tests of the polls
- Fixed a NULL input in the checks of the compression tests
- Fixed a NULL input in the checks of the tests of the deflate
- Added the tests of the rejections that write their response
- Added the tests of the compressed bodies that keep theirs
- Added the tests of the Transfer-Encoding set with its type
- Added the tests of the Content-Length that a handler sets
- Added the tests of the lengths of a HEAD that are not valid
- Added the tests of the requests that a cerver refuses early
- Added the tests of refusals whose request still has a body
- Added the tests of authentications which answer & accept
- Added the tests of continued requests & deferred verdicts
- Added the tests of the limit of the pairs of queries & forms
- Added the tests of the pairs limit in the streams of HTTP/2
- Added the tests of the bodies that arrive before their reset
- Added the test of clients that end their sessions and reset
- Sending the empty frames of the tests without their bytes
- Added the tests of a poll whose clients ask and never read
- Added the tests of clients on hold that ask and do not read
- Added the tests of files over TLS with clients that are slow
- Added the tests of the stops while the poll sends to clients
- Knowing the sanitizers of clang in the tests of the memory
- Added the tests of the limit of the params of a part header
- Added the tests of the limit of params of a part in a stream
- Added tests of the params in the content type of requests
- Giving back the window of the tests of HTTP/2 in big parts
- Added the tests of HTTP/2 responses whose client is slow