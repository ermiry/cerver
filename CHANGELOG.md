## Core
- Removing the player of each connection thread that ended
- Changing the connections of a client with the game's lock
- Finding the client's connections with the mutex of their list
- Receiving in every one of the polls without waiting for data

## Game
- Changing the poll of the players after handling their buffer
- Ending the check of the timeouts when a lobby has ended
- Ending the lobbies also with the lock of their game cervers
- Answering with an error when the action ended their lobby

## Events
- Giving the places of a pool to its connections in their turns

## HTTP/2
- Checking all the fields of the responses of HTTP/2 servers
- Added the priorities of the HTTP/2 streams from RFC 9218
- Added the scheduler of the HTTP/2 streams with a priority
- Sending the responses of a connection with their priorities
- Handling the PRIORITY_UPDATE frames that a client sends
- Giving more time to the responses that wait for their turns
- Taking every CONNECT request that asks for a WebSocket
- Sending the settings of the priorities and of all the tunnels

## WebSockets
- Added the transport of the connections and their methods
- Added the WebSockets that have a stream of a connection

## HTTP
- Added a priority to the endpoints and to all of their groups
- Added a method that sets the priority of a single response
- Telling the deferred requests that the clients had left them

## Examples
- Added an echo WebSocket to the web example of HTTP/2

## Tests
- Added the tests of the last player that leaves its own lobby
- Added the tests of the polls that receive the lobby players
- Added the tests of players that end with their own threads
- Added the tests of the lobbies that end with a slow update
- Added the tests of the lobbies that end inside their actions
- Added the test of connections that end while others come
- Added the test of the players that come back to a poll slot
- Added more tests of the fields in the responses of HTTP/2
- Added the unit tests of the priorities and of their scheduler
- Added all the tests of the WebSockets that are in a stream
- Added the tests of the priorities inside the HTTP/2 cervers
- Added all the tests of the deadlines and turns with a clock
- Changing the tests to read all the event loops with atomics
- Waiting for the client and its place in the WebSocket faults
- Running the h2 client in Python with its WebSocket stream
- Running the WebSocket conformance suite in HTTP/2 also

## Fuzz
- Added a fuzzer of the values of the HTTP/2 priority header
- Opening also WebSockets in the fuzzer of the connections

## General
- Updated the roadmap and the CLAUDE.md to the 3.0b-25
- Added the changes of this 3.0b-25 to the incompatibilities