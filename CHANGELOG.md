## General
- Updated the third party code with sha-2 & fastbase64 out
- Updated the roadmap and the CLAUDE.md for the 3.0b-17
- Added the changes of the 3.0b-17 to the incompatibilities

## Crypto
- Added the SHA-1 & the SHA-256 of cerver & their kernels
- Removed the SHA-1 from the provider of the cryptography

## Core
- Using the hashes of cerver in the sessions & in the lobbies

## Utils
- Added the instructions of a processor for all of the kernels
- Removed the SHA-256 of sha-2 with its header & its tests
- Replaced the fastbase64 code with a strict base64 codec

## Benchmarks
- Measuring the base64 & hashes with each of their kernels
- Measuring the base64 of cerver against all its competitors
- Added the hashes of cerver against all of their competitors
- Building all the competitors of the base64 & of the hashes
- Added the arm64 results of base64 & hashes competitors

## Tests
- Testing the hashes of cerver with each one of their kernels
- Using the names of the base64 of cerver in all of the tests
- Testing the base64 & base64url of cerver with each kernel
- Added the conformance of the hashes with the NIST CAVP
- Added the conformance of the base64 with the RFC 4648
- Running the conformance of hashes & of base64 in the CI
- Added a fuzzer of the hashes against each of their kernels
- Added the fuzzer of the base64 against each of its kernels
- Added a differential fuzzer of the hashes against OpenSSL
- Added a base64 fuzzer against OpenSSL & the old version
- Running the new fuzzers of the hashes & base64 in the CI
- Fixed the data races of tests that change a running cerver
- Waiting longer for the sends of the tests of disconnections
- Printing the last recv & the wait of a cut that did not arrive