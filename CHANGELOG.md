We recommend to update every server that receives files. The code of an application does not change, and it does not need to be built again.

## Changed
- The header of a part of a `multipart/form-data` request can have up to 16 params, and so can the `Content-Type` of the request. A request that goes over it in any of them is answered with a 400
- A cerver can be stopped from another thread: `cerver_teardown ()` waits until the calls to `cerver_shutdown ()` that already started return

## To update from the 2.0.13
- Every change is in `incompatibilities.md`
