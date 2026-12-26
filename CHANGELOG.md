## General
- Counting the packet handlers of each lobby without a lock
- Ending all the connections of clients that never connected
- Comparing the session ids of clients using their own locks
- Ending the accepted clients when calling client disconnect
- Removing the right connection of UDP clients with lobbies
- Ending the UDP peers from their connections in any thread
- Added a function that sends a packet to every single client
- Leaving the socket of stopped connections to their thread
- Using the since of the core in the events & thpool headers
- Added the new changes of 2.1b-40 to the incompatibilities

## HTTP
- Not serving hidden files of the static paths by default now
- Added a function that can abort the streams of responses
- Added the health listener with its own port and own thread
- Added the limiters for the rates and places of the requests
- Added the counters of the limiters to the stats and metrics
- Removing the uploads of all the requests that are rejected
- Added examples of the limits and for an aborted download
- Checking the cerver of a routes tree before compiling it all
- Rejecting the values of headers with a NUL in their formats
- Rejecting the named headers that only a cerver should set
- Resetting HTTP/1.0 clients when the send of a stream fails

## Tests
- Added the tests of the hidden files that a static path hides
- Added the tests for the aborted streams & named headers
- Added the tests of the health listener for every web cerver
- Added the tests of the limiters and of the rejected uploads
- Added the tests of session ids and of unused connections
- Added the tests for UDP peers that end or use the lobbies
- Added the tests for all the disconnects of accepted clients
- Added the tests for the packets to every client of a cerver
- Added the test of connections that other threads stopped
- Added the tests for lobbies that end connections in events
- Added the tests of the trailing slash redirects of long paths
- Added the tests of the invalid headers of all the responses
- Added the tests of the responses with headers of any size
- Added the tests of each content type & header of the map
- Added requests with values to the sweep of failed memory
- Added the sweeps of four HTTP requests to the faults test
- Added the sweep of the requests that save files in the disk
- Added the test of the named headers that only cerver sets
- Checking the same value that ended each wait of the tests
- Added the tests for the streams of clients that do not read
- Fuzzing the lists of headers with all of their operations too
- Sending larger responses in the tests of nginx disconnects
