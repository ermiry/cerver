## General
- Changing the poll of the players after handling their buffer
- Removing the player of each connection thread that ended
- Ending the check of the timeouts when a lobby has ended
- Ending the lobbies also with the lock of their game cervers
- Answering with an error when the action ended their lobby
- Keeping the connections taken out of a client for its owner
- Changing the connections of a client with the game's lock
- Finding the client's connections with the mutex of their list
- Added the function to get the version of the loaded library
- Fixing the links that doxygen could not find in the headers
- Limiting the messages of TLS without data that go in a row
- Added the new changes of 2.1b-37 to the incompatibilities

## HTTP
- Sending the answers of the last messages before its close
- Comparing content types without their case & parameters
- Finding the types of html with parameters or without them
- Answering with 415 the multi-parts of routes without them
- Using the multi-part modifier in the custom auth examples
- Printing the parts of requests that arrive without any name
- Answering with 400 a multi-part without the last boundary
- Keeping a file that has the path of the one that was moved
- Taking multi-part types without their params as multi-part
- Opening the files & the videos before sending the headers
- Keeping the algorithm in the copy of a JWT without its key
- Documented the limit of the parser and of the JWT getters
- Counting the files & the values of requests as unsigned int
- Documented that the claims of a header are always tested
- Answering the preflight of admin routes without their auth
- Allowing the headers that a preflight of the admin asks for
- Rejecting the queries of a URL that do not fit after its path

## Tests
- Added the tests of the last player that leaves its own lobby
- Added the tests of the polls that receive the lobby players
- Added the tests of players that end with their own threads
- Added the tests of the lobbies that end with a slow update
- Added the tests of the lobbies that end inside their actions
- Added the tests of connections taken away from the client
- Added the test of connections that end while others come
- Added the tests of the last messages before a close frame
- Added tests of upload modes, moved files & render status
- Testing the counters of the chunked bodies with no ending
- Added a test of the count of the files & values of a request
- Added the tests of the main routes with params in the path
- Added the tests of the admin routes with auth and workers
- Added the tests of the limit of TLS messages without data
- Added the tests of the longest query of URLs without path
