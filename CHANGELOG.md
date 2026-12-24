## General
- Handling the files of custom cervers only with a FileCerver
- Documented the data of a custom cerver that handles files
- Taking the events with a mutex before running the actions
- Taking each error event with a mutex before its action runs
- Logging the sock fd saved before queueing its connection
- Setting the client of the connections when they are added
- Waiting for the sends of a socket before a new one is used
- Doing the TLS handshake each time that a client connects
- Added the new changes of 2.1b-36 to the incompatibilities

## HTTP
- Answering with a 500 when an attribute was not allocated
- Answering 500 to a request without memory for its values

## Tests
- Added the tests of the requests for files of custom cervers
- Added the tests of events that change inside their actions
- Added the test of the events to the runner of the unit tests
- Added the requests to the tests of memory that is missing
- Added the tests of the packets routed through the sockets
- Added the tests of the TLS with the connections of a client
- Added the test of a balancer that connects again with TLS
- Added the faults of the clients when they add connections
- Scaling the idle timeouts of the cervers in the tests of TLS
- Running the compressed tests of Autobahn in their wstest
