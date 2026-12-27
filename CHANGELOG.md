## Client
- Added a function that sends a packet to every single client

## Crypto
- Added the SipHash of the keys that the clients can choose

## HTTP
- Denying the hidden files that are inside of the static paths
- Reading the types of contents without case or parameters
- Added the content types of the mov and of the mkv videos
- Reading the quoted strings of the params of all multi-parts
- Cutting the long names of the files of the multi-part forms
- Dropping the files of a form that has no path to save them
- Added the filename of each part exactly as its client sent it
- Limiting the headers of the parts like the ones of a request
- Counting all the files and the values of a request past 255
- Answering 415 to multi-parts that their route does not take
- Answering the preflights of every admin route without auth
- Added a max size of all the headers of a response of HTTP
- Rejecting the names of the headers that only a cerver sets
- Added the abort of the streams that a handler can not end
- Answering 503 to the deferred requests that expect a 100
- Ending a late deferred request behind a pending response
- Added the size of the pieces of the videos for each cerver
- Setting the status of a request with a failed authentication
- Added the limiters of the rate and of the requests at a time
- Added the limiters to the metrics and to the stats of HTTP
- Added the health listener, that has its own port and thread

## Tests
- Added the tests of the broadcast to the clients of a cerver
- Added the tests of a broadcast to a client without memory
- Added the tests of SipHash with all of its reference vectors
- Added the checks of the version and of the HTTP umbrella
- Added the tests of the content types that have parameters
- Added the tests of the params and of the files of the parts
- Added the tests of the routes that take no multi-part forms
- Added the tests of the hidden files that are in a static path
- Added the tests of the CORS preflights of the admin route
- Added the tests of the responses that have larger headers
- Added the tests of the headers that a handler can not add
- Added the tests of the streams that a handler has aborted
- Added the tests of the deferred requests that no one ends
- Added the tests of all the sizes of the pieces of the videos
- Added the tests of the health listener of the HTTP cervers
- Added the tests of the limiters of the rate and their places
- Added the tests of the limiters with the streams of HTTP/2
- Added the sweeps of the memory of limiters and of health

## Examples
- Added the web examples of limiters and of the downloads

## General
- Added a method that gets the version of the loaded library
- Added the changes of this 3.0b-31 to the incompatibilities