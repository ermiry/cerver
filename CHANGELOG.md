## General
- Added a drain of the thpools until the deadline of its caller
- Removing the bytes of the sanitized filenames in one pass
- Added more than one address & port to listen in the cerver
- Added the id of the listener that accepted the connections
- Opening & binding all of the listeners when a cerver starts
- Accepting connections in every one of the cerver listeners
- Closing the sockets of all the listeners when a cerver ends
- Added the connections of each listener to the cerver stats
- Updated the docs submodule with the wikis up to the 1.9.6
- Updated the README & the CLAUDE.md for the 1.9.6 plan
- Added the changes of the 1.9.6 to the incompatibilities file

## Tests
- Added the tests of the thpool drained until some deadlines
- Added the tests of the sanitized filenames in just one pass
- Added the tests of the cervers with more than one listener
- Added the cervers with listeners to the sweep of the faults
- Fixed the data races of tests that change a running cerver
- Fixed the missed signals in the test of interrupted receives