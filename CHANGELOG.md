## General
- Added the new changes of Beta 2.2b-1 to incompatibilities

## HTTP
- Keeping the connection of a body that cerver compressed
- Never compressing a body that sets its Transfer-Encoding
- Telling the clients of a rejection that it ends its connection
- Documenting the responses of the authentication handlers
- Stopping the parser at the end of a request that is refused
- Documenting when a rejection ends a HTTP/1.1 connection

## Tests
- Added the tests of the compressed bodies in connections
- Added the tests of bodies without a length or with chunks
- Added the tests of the rejections that write their response
- Added the test of the end of the requests that are refused
- Stopping the tests of a build with UBSan at their first error
- Leaving the generated parser of llhttp out of the coverage
- Reading the head of a stream with its fields in the h2 tests
