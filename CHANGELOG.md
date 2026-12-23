## General
- Updated the roadmap and the CLAUDE.md to the 3.0b-20
- Added the changes of the 3.0b-20 to the incompatibilities

## Core
- Removing the bytes of the sanitized filenames in one pass
- Added more than one address & port to listen in the cerver
- Added the id of the listener that accepted the connections
- Opening & binding all of the listeners when a cerver starts
- Accepting connections in every one of the cerver listeners
- Closing the sockets of all the listeners when a cerver ends
- Added the connections of each listener to the cerver stats
- Sharing the port of every listener between the event loops

## Events
- Opening the sockets of the event loops in a given address
- Accepting the connections of every listener in event loops
- Logging the address & port of all the listeners when ready
- Taking turns between the listeners at the connections limit

## HTTP
- Added the cerver_http_context_listener () of the requests
- Added the listener to the settings that every route inherits
- Building the Allow & the CORS of the routes of all listeners
- Matching only the routes that each listener of a cerver has
- Answering with a 404 the routes that other listeners serve
- Added the listeners of the routes to their JSON & their log
- Checking the listener of every route in the CORS preflights
- Logging the url of the requests answered without their file
- Building the Location of the 308 redirects with its own size

## Tests
- Added the tests of the sanitized filenames in just one pass
- Added the tests of the cervers with more than one listener
- Added the cervers with listeners to the sweep of the faults
- Fixed the missed signals in the test of interrupted receives
- Added the fault test of cervers that can not read their port
- Added the test of the accept that ends in a loop that stops
- Added the tests of an event loop that accepts in two ports
- Added the fault test of a loop without memory for listeners
- Added the tests of listeners with more than one event loop
- Added the test of web cervers that stop with two listeners
- Added the tests of listeners in the cervers that do not start
- Added the tests of the turns of the listeners of event loops
- Added the tests of the routes that only one listener serves
- Running the tests of the routes of listeners with the others
- Added a fault in the memory of the listeners of every route
- Added the test of the 308 of a trailing slash with a long url