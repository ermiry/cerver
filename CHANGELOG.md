## Core
- Taking the player of a rejected connection out of the lobby
- Polling only the main places of a cerver up to the last used
- Giving a place to the connections that return from a lobby

## Game
- Denying another player to the clients that are being ended
- Keeping the player when one of its connections is rejected
- Polling only the connections of the players in their lobbies
- Ending the lobbies that can no longer receive from players
- Documenting the lock of the game data in packet handlers

## Tests
- Added the test of a player whose connection was rejected
- Added the tests of the clients that join lobbies as they end
- Added the tests of players that have a rejected connection
- Added the tests of the max connections with some lobbies
- Added the tests of polls that have places for many players
- Added the test of a lobby that ends when its poll has failed
- Running the server tests that fork before the other threads
- Running the compressed tests of Autobahn in their wstest
- Setting the address of the tests in the HTTP/2 test servers
- Giving the long fuzzing jobs the time to run both backends

## General
- Added the changes of this 3.0b-27 to the incompatibilities