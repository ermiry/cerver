## General
- Updated the CLAUDE.md with the priorities & the h2 loops
- Updated the roadmap with the end of F9b & its last results
- Added the new changes of 2.1b-33 to the incompatibilities

## HTTP
- Taking turns between the listeners at the connections limit
- Reading the rest of rejected requests for a second at most
- Added the priorities of RFC 9218 with their parser & writer
- Added a scheduler of h2 streams ordered by their urgency
- Added the method to set the priority of an HTTP response
- Added the priority of the endpoints & groups to the routes
- Counting every h2 frame that asks for nothing as an abuse
- Taking the priorities & the updates that an h2 client sends
- Ordering the h2 requests that wait for a thread by urgency
- Taking turns between the DATA of the streams in the loops
- Sending the DATA of the threads as the scheduler orders it
- Sharing the h2 window of WebSockets with the responses
- Counting the idle time of threads since their last response
- Added the timeout of the last GOAWAY in HTTP/2 settings
- Ending connections of HTTP/2 with two GOAWAY & a PING
- Waiting for the last GOAWAY before the drain of the thpool
- Refusing each of the h2 requests that wait as a drain ends
- Running the WebSockets of h2 streams in the event loops
- Waking the next stream only & sending more in its h2 turn
- Sending the small files of HTTP/2 together with their head
- Warning about the threads of the cervers of HTTP/2 again

## Examples
- Added a group with its own priority to the HTTP/2 example

## Tests
- Added the tests of the turns of the listeners in event loops
- Added the tests of the reads that follow a rejected request
- Added the tests of the parser of the priorities of RFC 9218
- Added the tests of the scheduler of the streams of HTTP/2
- Added the tests of the priorities of the responses & routes
- Added the fuzzer of the priorities of RFC 9218 & its corpus
- Keeping each GOAWAY & PING in the client of the h2 tests
- Added a test of the small h2 files without memory for them
- Added the tests of the frames that are an abuse in HTTP/2
- Added the tests of the WebSockets over h2 in event loops
- Added the test of the late pong of WebSockets on streams
- Added the tests of the order of the responses over HTTP/2
- Added the tests of the small files & their heads on HTTP/2
- Added the tests of the two GOAWAY of a connection in h2
- Added the test of the clients that ask while a cerver drains