## General
- Waiting for the next bytes of a received file with a deadline
- Failing when the last chunk of a received file is not written
- Ending the connections of the files that fail before the end
- Added the wait & the failures of a file to its documentation
- Added the changes of the 1.9.7 to the incompatibilities file

## Tests
- Added the tests of the files that stop or fail when received
- Added the tests of the received files that are not complete