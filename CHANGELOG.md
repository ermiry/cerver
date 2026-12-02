## General
- Added the stats summary of a cerver & a new packet type
- Setting a cerver to answer the stats requests of the clients
- Answering the stats requests of the clients of every cerver
- Requesting the stats of a cerver & triggering a client event
- Setting the resync of corrupt streams for cervers & clients
- Resyncing a corrupted stream at its next valid header now
- Hashing each SHA-256 block with the ARMv8 instructions
- Added the SHA-2 instructions of ARMv8 to the third-party
- Updated the CLAUDE.md with the core of the 1.9.3 release
- Added the changes of the 2.0b-80 to the incompatibilities

## Tests
- Added the tests of the stats requests of a cerver & a client
- Added the resync tests of a stream with junk & large sizes
- Fuzzing the receive of a stream with the resync of cervers
- Added a test of the million characters of NIST in SHA-256