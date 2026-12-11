## General
- Building the library without recycling with RECYCLE=0 flag
- Building the benchmarks, the faults & the headers in its CI
- Added the SHA-2 instructions of ARMv8 to the third-party
- Updated the roadmap and the CLAUDE.md for the 3.0b-15
- Added the changes of the 3.0b-15 to the incompatibilities

## Core
- Using one deadline for both the thpool & threads in a drain
- Waiting for each thread group until its monotonic deadline
- Releasing a new cerver that is missing its info or stats now
- Checking the connection list of new clients & the registers
- Returning no new connection that has no allocated socket
- Returning no string when its characters were not allocated
- Deprecated cerver_update_uptime () since nothing calls it
- Using constant pointers for the static strings of the cerver
- Added the stats summary of a cerver & a new packet type
- Setting a cerver to answer the stats requests of the clients
- Answering the stats requests of the clients of every cerver
- Requesting the stats of a cerver & triggering a client event
- Setting the resync of corrupt streams for cervers & clients
- Resyncing a corrupted stream at its next valid header now
- Hashing each SHA-256 block with the ARMv8 instructions
- Counting the files of the cervers & clients with atomic stats
- Updated the packet stats of the clients & connections too
- Counting the packets of an admin cerver with atomic stats
- Starting a job queue only once when many threads start it
- Checked the hex conversion & the copies of strings in utils
- Releasing the data that a cerver or a game object replaces
- Taking the mutex of the hash table when it is being printed
- Checking the scoreboard names & taking them as constants
- Logging a failed start with its errno & the stop in its thread
- Not reading the fd of a poll that has no socket in its receive
- Requesting some fields of the stats of a cerver by schema
- Rewrote the serializer code that the analyzers warned on
- Rewrote the lists, rings & lobbies that analyzers warned on

## Client
- Trying first the address of a host that worked the last time

## Tests
- Failing an allocation after some calls & sweeping the paths
- Added the sweeps of four core paths into the faults binary
- Added a faults test of a thread group while its clock jumps
- Added a faults test of the strings that lose their characters
- Registering the sweeps & the clock tests in the faults main
- Added a drain test of a thpool & a connection in its thread
- Added a script that compiles every header of cerver alone
- Logging how the supervised servers ended in their last run
- Added the tests of the stats requests of a cerver & a client
- Added the resync tests of a stream with junk & large sizes
- Fuzzing the receive of a stream with the resync of cervers
- Added a test of the million characters of NIST in SHA-256
- Removed the suppressions of the code that was rewritten
- Added the tests of the file stats requested in many threads
- Added a test of a job queue that the threads start at once
- Added the tests of the copies of strings & the score names
- Added the tests of the data that a cerver & a game replace
- Added a test of a hash table printed while a thread inserts
- Checking the start of the tests with the errno of the failure
- Added a test of a poll whose fd lost its client & connection
- Added the tests of the stats requests with fields of cervers
- Separated the ports of the tests that run one after another
- Added a test of the first address that an HTTP client keeps
- Separated the ports of the HTTP suites that share a binary