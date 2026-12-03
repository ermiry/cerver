## General
- Rewrote the code of the core that the analyzers warned on
- Starting a job queue only once when many threads start it
- Checked the hex conversion & the copies of strings in utils
- Taking the mutex of the hash table when it is being printed
- Checking the scoreboard names & taking them as constants
- Releasing the data that a cerver or a game object replaces
- Logging a failed start with its errno & the stop in its thread
- Requesting some fields of the stats of a cerver by schema
- Updated the stats of packets, clients & admins atomically
- Answering the stats fields & not reading polls without socket
- Updated the CLAUDE.md with the core of the 1.9.4 release
- Added the changes of the 2.0b-81 to the incompatibilities

## Tests
- Added the tests of the stats, the job queue & the hash table
- Added the tests of the strings, the scores & the game data
- Added the tests of the starts, the polls & the stats fields
- Separated the ports of the tests that run one after another