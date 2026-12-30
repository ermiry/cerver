Cerver 2.2.1 tells more clients when their connection is closed. It has no new functions, and an application of the 2.2 does not have to be built again.

## Fixed
- A client of HTTP/1.0 that asked to keep its connection and gets a stream is told that the connection is closed: the response said `keep-alive`, and cerver closed it at its end
- When a cerver is asked to stop while a handler works, its response says `Connection: close`. A stop that is asked after the header was sent can not be told
- The examples `upload.c`, `multiple.c` and `auth.c` do not crash when their form does not have the `key` field

## Tests
- The test of a process without free descriptors does not fail anymore when the free ones are not together
- The web tests that wait for a blocked request end with an error when it never arrives

## Known limits
- A response with a known length, from the memory or from a file, that takes longer than the send timeout (32 seconds by default) is cut, and its status was already sent. For big downloads with slow clients set a longer one with `http_cerver_set_send_timeout_milliseconds ()`, or send the response by pieces with a stream

## To update from the 2.2
- Both changes of the responses are in `incompatibilities.md`
