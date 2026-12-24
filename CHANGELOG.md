## General
- Logging the sock fd saved before queueing its connection
- Changing the poll of the players after handling their buffer
- Removing the player of each connection thread that ended
- Ending the check of the timeouts when a lobby has ended
- Ending the lobbies also with the lock of their game cervers
- Answering with an error when an action ended their lobby
- Keeping the connections taken out of a client for its owner
- Changing the connections of a client with the game's lock
- Finding the client's connections with the mutex of their list
- Added the changes of the 2.0b-88 to the incompatibilities

## Tests
- Added the tests of the last player that leaves its own lobby
- Added the tests of the polls that receive the lobby players
- Added the tests of players that end with their own threads
- Added the tests of the lobbies that end with a slow update
- Added the tests of the lobbies that end inside their actions
- Added the tests of connections taken away from the client
- Added the test of connections that end while others come