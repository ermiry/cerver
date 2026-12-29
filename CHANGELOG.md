We recommend to update every server that gets requests from the internet. The code of an application does not change, and it does not need to be built again.

## Changed
- The rest of a request that was rejected before its body arrived is read for up to 30 seconds, or 5 without data, before its connection is closed
- With threads, one named `cerver-rejected` waits for those clients, and the ones that handle the requests do not
- The pongs of a WebSocket take a place in its queue, like the messages
- Every request that has a byte of the early data of its connection is one of it, and in HTTP/2 only the streams of the early data are
- A request that asks for another protocol in the early data is answered with a 425

## Fixed
- A WebSocket connection is only taken out of the park it is in

## To update from the 2.1.1
- Leave room for up to 288 more connections in the limit of open files
- Every change is in `incompatibilities.md`
