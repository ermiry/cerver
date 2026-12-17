## General
- Updated the roadmap and the CLAUDE.md for the 3.0b-16
- Added the changes of the 3.0b-16 to the incompatibilities

## Core
- Opening the uploaded files only when their names are new
- Retrying the names of uploads with other random numbers
- Documented the bytes removed from a sanitized filename

## Client
- Saving the files that a client receives with the same names

## HTTP
- Growing the headers, filenames & values of parts in arenas
- Moved the custom & part headers of HTTP into the library

## Tests
- Added the tests of the received files with names that exist
- Added a test of the bytes that the sanitized filenames lose
- Added the tests of the long values & filenames of the parts
- Waiting for the cut of a response as long as the sends wait