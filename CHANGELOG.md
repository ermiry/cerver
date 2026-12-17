## General
- Opening the uploaded files only when their names are new
- Retrying the names of uploads with other random numbers
- Saving the files that a client receives with the same names
- Documented the bytes removed from a sanitized filename
- Updated the roadmap without the external names or hosts
- Updated the CLAUDE.md with the core of the 1.9.5 release
- Added the changes of the 2.0b-82 to the incompatibilities

## HTTP
- Growing the headers of the parts of multiparts in the arena
- Growing the values of the parts of multiparts in the arenas
- Growing the filenames of parts & cutting the saved names
- Kept the original filenames of the parts before the sanitize
- Splitting the params of each part with their quoted strings
- Sanitizing the filenames of the parts in a single linear pass
- Deprecated the two old sizes of the filenames & the values
- Warned about the memory that parts can take in the arena
- Added the content types for the mov & mkv videos (#374)
- Setting the chunk size of the videos of each cerver (#376)
- Added the whitelist of a cerver for the CORS of responses
- Releasing the errors of OpenSSL that an invalid key leaves

## Tests
- Added the tests of the received files with names that exist
- Added a test of the bytes that the sanitized filenames lose
- Added a test of the whitelist read while its cerver is ending
