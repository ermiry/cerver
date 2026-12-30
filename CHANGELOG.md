We recommend to update every server that receives files behind a middleware or has an admin cerver. The code of an application does not change, unless a middleware stops a request and uses its files after it. It does not need to be built again.

## Fixed
- The uploaded files of a request that a middleware stops are deleted when the request ends, unless the middleware kept them
- A broadcast to the admins does not hold the connections that authenticate while it waits for one of them

## Changed
- `cerver_teardown ()` waits for the broadcasts to the admins that already started

## To update from the 2.0.14
- A middleware that answers a request and wants its uploaded files calls `http_request_multi_part_keep_files ()` before it returns `HTTP_MIDDLEWARE_RESULT_STOP`
- Every change is in `incompatibilities.md`
