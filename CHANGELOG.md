Cerver 2.0.13 changes how a connection is closed after its request was rejected. The code of an application does not change, and it does not need to be built again.

## Changed
- The rest of a request that was rejected before its body arrived is read for up to 30 seconds, or 5 without data, before its connection is closed
- A thread of the cerver, `cerver-rejected`, waits for those clients, and the ones that handle the requests do not

## To update from the 2.0.12
- Leave room for up to 288 more connections in the limit of open files
- Every change is in `incompatibilities.md`
