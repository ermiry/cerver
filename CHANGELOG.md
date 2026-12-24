## General
- Waiting for the next bytes of a file up to their own deadline
- Creating TLS sessions only with the data of their callbacks
- Removing the connections from the poll when there is one
- Ending the buffer of clients that asked to be disconnected
- Ending the buffer of an admin when a connection is closed
- Using the common failed authentication for session tokens
- Documented the events of failed auths with no connection
- Updated the CLAUDE.md with the changes of the 2.1b-35
- Updated the roadmap with the new changes of the 2.1b-35
- Added the new changes of 2.1b-35 to the incompatibilities

## HTTP
- Letting the routes decide ahead of the files of a static path
- Rejecting the custom auths that leave their request waiting
- Sending the whole url in the Location of the slash redirects
- Answering 500 to a request without memory for a header
- Answering 500 to the requests without memory for the url
- Failing the bodies of a client that TLS ends without a notify

## Examples
- Using only the cerver in the failed auth events of examples

## Tests
- Added the tests of the files that the routes of a path cover
- Added the tests of the files that stop or fail while received
- Added the tests of the uploads that stop in the file cervers
- Added the test of auths that must return the pending value
- Added the test of the redirect of a long url with a last slash
- Added the faults of the HTTP/1.1 requests without memory
- Checking the query & headers of HTTP/2 requests in faults
- Waiting for the answers in the test of a server that has left
- Added tests of the responses that end with the connection
- Added the faults of the TLS of the connections of a cerver
- Printing the upstream resets that nginx logs along its tests
- Added the tests of the streams of clients, tokens & admins
- Added the test of the streams in the script of the unit tests
