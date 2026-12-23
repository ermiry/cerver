## General
- Removing the connections from the poll when there is one
- Ending the buffer of clients that asked to be disconnected
- Ending the buffer of an admin when a connection is closed
- Using the common failed authentication for session tokens
- Documented the events of failed auths with no connection
- Using only the cerver in the failed auth events of examples
- Added the changes of the 2.0b-86 to the incompatibilities

## HTTP
- Answering with a 500 when the values could not be saved

## Tests
- Added the tests of the streams of clients, tokens & admins
- Added the test of the streams in the script of the unit tests
- Added requests with values to the sweep of failed memory