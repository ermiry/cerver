## General
- Limiting the open files of the responses in a whole process
- Moving the description of the HTTP cerver back to its type
- Added the changes of this 3.0b-47 to the incompatibilities

## HTTP
- Freeing the threads whose client does not read responses
- Added a limit to the files that each connection keeps open
- Sending the files over the limit without keeping them open
- Documenting the open files that a whole process can keep
- Raised to 64 the open files that each connection can keep
- Sending a video as other files are, without a thread waiting
- Documenting what a video does over the limit of open files

## HTTP/2
- Counting each file of HTTP/2 once and not in all its frames

## Tests
- Added the tests of the clients that do not read a response
- Added the tests of the slow readers for HTTP/2 responses
- Testing the stops with some clients who do not read them
- Moving the tests of the send timeouts to their connections
- Waiting for the thread of the last reader before the checks
- Testing the videos that are sent over the limit of open files
- Testing the descriptors that the responses of videos close
- Fixed the broadcast tests to wait for clients that are ready