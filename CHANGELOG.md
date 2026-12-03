## General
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
- Removed the suppressions of the code that was rewritten
- Updated the README & the CLAUDE.md for the 1.9.4 plan
- Added the changes of the 1.9.4 to the incompatibilities file

## Tests
- Added the tests of the file stats requested in many threads
- Added a test of a job queue that the threads start at once
- Added the tests of the copies of strings & the score names
- Added the tests of the data that a cerver & a game replace
- Added a test of a hash table printed while a thread inserts
- Checking the start of the tests with the errno of the failure
- Added a test of a poll whose fd lost its client & connection
- Added the tests of the stats requests with fields of cervers
- Separated the ports of the tests that run one after another