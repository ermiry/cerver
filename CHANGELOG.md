## General
- Added the suppressions of the TLS copies for the analyzer
- Updated the roadmap and the CLAUDE.md to the 3.0b-24
- Added the changes of this 3.0b-24 to the incompatibilities

## Core
- Added an interface of TLS to the crypto provider of cerver
- Added the blocks of the records that a TLS reads & writes
- Added the sessions of TLS with OpenSSL as their provider
- Added the TLS settings of each cerver & all of its listeners
- Validating the TLS of every cerver before it starts listening

## HTTP
- Counting the zeros of a file that was cut short in its frames
- Added the steps of a TLS to the transports of connections
- Handling the TLS of web connections in all the event loops
- Running WebSockets over TLS in their loops without waits
- Added what the TLS of a connection knows to its requests
- Rejecting the early data & the misdirected requests of TLS
- Added the client certificates to the routes and their groups
- Added a redirect to https for the listeners without any TLS
- Added the Strict-Transport-Security of the TLS responses

## Tests
- Added the certificates & raw clients used by the TLS tests
- Added the unit tests of all TLS blocks, settings & contexts
- Added the tests of TLS sessions with OpenSSL as its peer
- Added the tests of TLS reloads for cervers & their listeners
- Added the faults tests of the memory & files that TLS uses
- Added a test of the sources that wake a loop that is awake
- Added the tests of HTTP/1.1, HTTP/2 & WebSockets in TLS
- Added the tests of listeners with TLS contexts of their own
- Added the fuzzers of TLS & HTTP over TLS & their corpus
- Running the autobahn cases over wss in the scheduled CIs