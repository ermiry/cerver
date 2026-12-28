## Crypto
- Keeping the hashes of the secret of every HMAC in its key
- Signing and verifying HMACs from the hashes of their key
- Writing over what the hashes of a secret leave in the stack
- Writing only a block over what the hashes of secrets leave

## HTTP
- Added the send of a file that is given to its own connection
- Sending the files without asking for their status nor a copy
- Removed the check of a file that fails without its own error
- Writing status lines & lengths of responses with no format
- Writing the dates of all responses without the libc formats

## Tests
- Added the tests of the descriptors of the files that are sent
- Added the tests of the bytes of status lines & their lengths
- Added the tests of the dates of years that have four digits
- Added the dates of years 1 & 999 to the tests of the dates
- Added the tests of the HMACs of every size with RFC 2104
- Added the HMACs of messages that end in a block of hash
- Lowered to 1 the allocations that a bearer of HS256 can do

## General
- Added the changes of this 3.0b-39 to the incompatibilities
- Updated the allocations of bearers in the guide & roadmap