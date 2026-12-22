## General
- Updated the roadmap with the deprecations in the 2.1b-29
- Updated the CLAUDE.md with the warnings of the 2.1b-29
- Added the changes of the 2.1b-29 to the incompatibilities

## HTTP
- Added the content types for the mov & mkv videos (#374)
- Setting the chunk size of the videos of each cerver (#376)
- Added the whitelist of a cerver for the CORS of responses
- Holding the lock of the producer while reading its whitelist
- Holding the lock of the producer while reading its headers
- Releasing the errors of OpenSSL that an invalid key leaves
- Warning when a web cerver starts with the first routes API
- Warning when a web cerver starts with a thread for clients
- Marked the first routes API as deprecated in its comments

## Tests
- Added a test of the whitelist read while its cerver is ending
- Added the tests of the warnings for the first API & threads
