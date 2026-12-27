Cerver 2.0.9 fixes the stop of a web cerver with a stream that does not end or with a client that sends its request slowly, and the send queue of a connection that two threads use. The code of an application does not change, and it does not need to be built again.

## Fixed
- A web cerver that ends does not wait for a stream without an end: `http_response_stream_write ()` returns 1 when the drain can not wait more, also with a client that reads
- A web cerver that ends does not wait for a client that sends its request slowly: it is answered with a 408 when the drain can not wait more
- The send queue of a connection can be set while another thread ends the connection, or by two handlers at once

## Changed
- The log of a stream that was cut has the reason: its handler aborted it, or the cerver is ending

## To update from the 2.0.8
- Return from a handler that sends a stream when `http_response_stream_write ()` returns 1
- Every change is in `incompatibilities.md`
