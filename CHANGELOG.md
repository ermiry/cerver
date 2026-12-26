## Core
- Added the TLS settings of each client with its own context
- Added the TLS sessions of sockets with blocking methods
- Sending and receiving the data of each socket with its TLS
- Keeping the bytes received after an authentication packet
- Connecting the TCP clients to the cervers that require TLS
- Reading the packets of each client through its own socket
- Denying the routes of packets when a connection has TLS
- Writing the received files of TLS connections as decrypted
- Sending the info packet to each connection that uses TLS
- Reading again the sockets that have data in their sessions
- Running the handshakes of each cerver in its own threads
- Moving the authenticated TLS connections to their thread
- Documenting the events that can outlive their connections
- Waiting for the threads of the connections that are deleted

## Tests
- Added the unit tests of all the TLS sessions of the sockets
- Added more tests of all the cervers that can start with TLS
- Added the tests of the cervers that serve TLS in their polls
- Added the tests of the TCP clients that connect using TLS
- Added the faults tests of TLS sessions of blocking sockets
- Added more tests of connections taken out of their clients

## General
- Updated the roadmap and the CLAUDE.md to the 3.0b-28
- Added the changes of this 3.0b-28 to the incompatibilities