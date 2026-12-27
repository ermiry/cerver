Cerver 2.0.7 fixes the end of a client inside of its own events, and the stop of a cerver with admins and of a load balancer that are still working. The code of an application does not change, and it does not need to be built again.

## Fixed
- `client_delete ()` and `client_teardown_async ()` can be called in the event of a connection that closes
- `client_teardown ()` returns an error in the threads that it would wait for, instead of waiting forever
- `client_receive ()` works with the first packet of a connection that was not started
- `cerver_teardown ()` does not release what a handler of the admins is using
- An admin that ends leaves its lobby
- `balancer_teardown ()` does not wait for a service that does not read, and does not release what a client is using

## To update from the 2.0.6
- Check the result of `client_teardown ()` when it is called in an event or in a handler: use `client_teardown_async ()` there
- Every change is in `incompatibilities.md`
