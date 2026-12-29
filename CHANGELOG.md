## General
- Limiting how long the main poll waits for one client to read
- Limiting how long a client on hold keeps the others waiting
- Ending the sends of the poll of a cerver when it is stopped
- Added the new changes of Beta 2.2b-3 to incompatibilities

## HTTP
- Limiting the params of the header of the parts of a request

## HTTP/2
- Documented which slow HTTP/2 clients are not waited for
- Removing the broken link to the event loops from the limits

## WebSockets
- Taking a WebSocket connection only out of the park it is in

## Tests
- Added the tests of WebSockets that are taken from a park
- Added the tests of a poll whose clients ask and never read
- Added the tests of clients on hold that ask and do not read
- Added the tests of the stops while the poll sends to clients
- Added the tests of the limit of the params of a part header
- Added the tests of the limit of params of a part in a stream
- Added tests of the params in the content type of requests

## Known limits
- A client of HTTP/2 that reads nothing for longer than the idle timeout (5 seconds by default) can still lose the end of its last response
