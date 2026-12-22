## General
- Updated the CLAUDE.md with the list of response headers
- Added the changes of the 2.0b-84 to the incompatibilities

## HTTP
- Rejecting line breaks in the values of all response headers
- Added a list of headers that grows with the size of its lines
- Using the list of headers in the responses & in the cervers
- Added the max size of all of the headers of each response
- Added the headers that repeat their type in the responses
- Rejecting the default headers of cervers that have started
- Sending every trailing slash redirect with its whole location
- Answering with a 431 the preflights with too many headers
- Limiting the total time to read the rest of rejected requests
- Checking the cerver of a routes tree before compiling it all
- Rejecting the requests with headers that can not be saved

## Tests
- Added the tests of the names & the values of each header
- Added the tests of the invalid headers of all the responses
- Added the tests of the list of headers with each of its limits
- Added the tests of the responses with headers of any size
- Added the tests of the trailing slash redirects of long paths
- Added the tests of the preflights that ask for long headers
- Added the tests of the responses to the rejected requests
- Added a request with a long header to the sweep of faults
- Sending larger responses in the tests of nginx disconnects
- Added faults in the memory that the response headers use
- Fuzzing the lists of headers with all of their operations too