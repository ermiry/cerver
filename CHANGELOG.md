## General
- Handling the files of custom cervers only with a FileCerver
- Documented the data of a custom cerver that handles files
- Taking the events with a mutex before running the actions
- Taking each error event with a mutex before its action runs
- Logging the sock fd saved before queueing its connection
- Changing the poll of the players after handling their buffer
- Removing the player of each connection thread that ended
- Ending the check of the timeouts when a lobby has ended
- Changing the connections of a client with the game's lock
- Finding the client's connections with the mutex of their list
- Added the changes of the 1.9.9 to the incompatibilities file

## Tests
- Added the tests of the requests for files of custom cervers
- Added the tests of events that change inside their actions
- Added the test of the events to the runner of the unit tests
- Added the tests of the last player that leaves its own lobby
- Added the tests of the polls that receive the lobby players
- Added the tests of players that end with their own threads
- Added the tests of the lobbies that end with a slow update
- Added the test of connections that end while others come