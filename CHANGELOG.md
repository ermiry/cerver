Cerver 2.0.10 fixes the clients with handlers that connect again, and the stop of a web cerver that has just rejected a request. The code of an application does not change, and it does not need to be built again.

## Fixed
- A client that connects again after its last connection ended keeps one thread in each of its handlers, and its teardown waits for all of them
- `client_delete ()` can be called on a client whose handlers have their own threads, also from one of them
- A web cerver that ends does not wait for the client of a rejected request to close its connection

## Changed
- The functions that replace the handlers of a client wait for the thread of the one that was set before
- `client_teardown_async ()` cancels the connections that are waiting to connect again

## To update from the 2.0.9
- Set the handlers of a client while it has no connections, and never in the event of a connection that closes
- Every change is in `incompatibilities.md`
