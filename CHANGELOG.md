## Core
- Added the decompression of zstd in pieces and with limits
- Added the compression of zstd with one level for its speed

## HTTP
- Added zstd to the HTTP responses of routes that ask for it

## Tests
- Added the tests of zstd with frames that its own tool made
- Added the fuzz target of the frames of zstd with its corpus
- Added the tests of HTTP responses compressed with zstd

## General
- Added zstd to the readme and to the third party document
- Added the changes of this 3.0b-37 to the incompatibilities