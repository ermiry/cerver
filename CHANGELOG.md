## General
- Leaving the received connections of clients to their thread
- Releasing the errors of OpenSSL after using the JWT keys
- Returning the error of a start of the cervers that had failed
- Taking dropped clients without connections out of lobbies
- Ending the lobbies that failed their poll & returning players
- Added a minimum rate for all the files that the clients send
- Dropping the clients of UDP cervers in their receive thread
- Keeping the data of games until their packet handlers end
- Sending to the players of a lobby without its game lock on
- Added notes of the events that can not tear down a cerver
- Added the new changes of 2.1b-39 to the incompatibilities

## HTTP
- Limiting the headers of all the responses by their total size
- Adding the default headers when each response gets sent
- Denying more default headers when the cerver has started
- Answering with a 431 the preflights with too many headers
- Checking that there is memory for the data of web cervers
- Keeping the TLS settings of the clients while they connect
- Sending DATA frames of up to 65536 bytes in the threads
- Sending all the web responses without waiting for the ACK
- Sending a file only up to the size that its HTTP header has
- Handling the multi-part forms with only their last boundary
- Moving each saved file of the HTTP uploads only one time
- Counting all the bytes of the HTTP uploads over 4 GB size

## Tests
- Added the tests of the received connections of the clients
- Added the tests of responses with more than 256 headers
- Added tests of the default headers of compiled responses
- Added the tests for the preflights with many more headers
- Added the tests of the clients whose TLS is replaced often
- Added the tests of the largest DATA frames of the threads
- Keeping the settings that arrive after a preface in the tests
- Added the test of the errors of JWT keys that are released
- Running the HTTP server tests that use fork before others
- Added the tests of connections that respond without delay
- Added tests for the starts & UDP peers that were dropped
- Added the tests of the slow uploads that keep the min rate
- Added tests for empty forms, big files & moves of uploads
- Added tests of the polls & the broadcasts of game lobbies
- Added the broadcasts & lobby polls to the tests with faults
