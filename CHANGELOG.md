## General
- Removed a suppression that scan-build does not find now
- Building the images of the tests with cerver's compression
- Running the CI with cerver's compression & the zlib oracle
- Added the values & the methods from zlib to thirdparty.md
- Updated the README with the own compression of cerver
- Updated the roadmap and the CLAUDE.md for the 3.0b-18
- Added the changes of this 3.0b-18 to the incompatibilities

## Compression
- Added both headers, the constants & the tables of deflate
- Added the inflate of cerver, with the limit of its output size
- Added the lengths & the codes of the Huffman of a deflate
- Added the search of the longest match along a hash chain
- Added the blocks of deflate: stored, fixed or with its codes
- Added the deflate of cerver with its ten levels & its flushes
- Added the gzip of cerver with its CRC-32 and the umbrella

## HTTP
- Compressing the HTTP responses using the gzip of cerver
- Using the inflate & the deflate of cerver in the WebSockets
- Added a budget for all the memory of permessage-deflate
- Fixed the messages that end in an empty last block for zlib

## Tests
- Added the tests of the inflate and of the bits of its streams
- Added the tests of the deflate: its levels, windows, flushes
- Added the tests of the gzip members and of their CRC-32
- Added the fuzzer of the inflate: pieces, no room & the limit
- Added the fuzzer of the deflate with its pieces and flushes
- Added the fuzzer of the gzip members and of its contents
- Added the differential fuzzer of the deflate & gzip with zlib
- Registered the tests & the fuzzers of the new compression
- Added the faults of the allocations inside the compression
- Added the tests of permessage-deflate over cerver's code
- Reading back the bodies of the test of the gzip responses