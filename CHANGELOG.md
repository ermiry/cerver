We recommend to update every server with threads and keep alive. The code of an application does not change, unless it walks the jobs of a `Thpool`. It only needs to be built again when it does, or when it has a `Thpool` or a `ThpoolJob` of its own, because they have new fields.

## Fixed
- With threads and a full queue, the idle connections that are kept go back to the queue when others wait, and their threads answer the ones that wait
- With threads, a client of a rejected request that still waits is not closed to make a place for an idle connection that the cerver closes
- A response with its own `Connection` header also says `Connection: close` when its connection is closed after it

## Changed
- `thpool_get_queued ()` also counts the idle connections that went back to the queue, so it can be more than `thpool_get_queue_size ()`
- `thpool_set_queue_size ()` returns 1 with more than `THPOOL_MAX_QUEUE_SIZE`

## To update from the 2.1.3
- Every change is in `incompatibilities.md`
