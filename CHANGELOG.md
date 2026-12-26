## Core
- Leaving in the socket the data that follows authentications
- Reserving the place of every admin before accepting them
- Added internal methods to find the data of the collections
- Closing the sockets without holding the mutex of the close
- Closing each connection in the thread that receives from it
- Adding the connections of admins with their client's mutex
- Releasing the places of connections taken by applications
- Logging the queued connections with the fd that they had
- Removing the TLS connections that ended in their handler
- Not reading on hold the connections taken by their events

## Client
- Removing each connection of a client in only a single step
- Removing the connections of a client that is disconnecting
- Removing closed connections of the clients from the maps
- Asking the received connections of dropped clients to end
- Releasing the place of the connections taken in their event
- Leaving the received connections of clients to their thread
- Setting the client of each connection with atomic methods
- Reading if a connection is ending without taking its mutex
- Asking the connections that are stopped in a cerver to end
- Triggering the event of the clients dropped during another

## Game
- Taking players out of their lobby before their client is gone
- Leaving the connections of a lobby to the thread of its poll

## Tests
- Added the test of connections removed by a single thread
- Added the tests of the clients that disconnect while in use
- Added the tests of the packets behind the authentications
- Added the tests of the packets behind an admin credential
- Added more tests of events that end their own connection
- Added the test of a socket whose close waits for the linger
- Added the tests of the connections that other threads end
- Added the tests of clients dropped by many other threads
- Added the tests of connections dropped by their handlers
- Added the tests of split packets and of teardowns on hold
- Added the tests of the connections taken by event actions
- Added the tests of the received connections of the clients
- Added the tests of the sessions with an ending connection
- Added the test of TLS connections that their handler ends
- Added the test of the TLS connections taken in their event
- Added the tests of the TLS tokens that do not fit in the poll
- Added the tests of the connections that end in their lobby
- Added the test of a client that joins & disconnects at once
- Added the tests of the connections that stop in their lobby
- Added the tests of clients stopped while the lobby is busy

## General
- Added the changes of this 3.0b-29 to the incompatibilities