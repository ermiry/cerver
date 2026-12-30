Cerver 2.2.3 limits the memory that the messages of a WebSocket with compression take with event loops. Nothing changes in the API, and an application of the 2.2 does not have to be built again.

It is only about the event loops (`CERVER_HANDLER_TYPE_EVENTS`) with the compression of the WebSockets: both are optional and off by default. It is recommended to update a cerver that uses both.

## Fixed
- With event loops, the messages of a WebSocket with compression that are already decompressed and wait for its methods have a limit for each connection, so a cerver uses less memory. The methods get every message, in the same order as before

## To update from the 2.2.2
- Replace the library: there is nothing to change in an application
