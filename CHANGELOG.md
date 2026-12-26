Cerver 2.0.4 adds the log in JSON, the metrics of the application, and the ranges, the cache and the compressed files of the static paths. The code of an application does not change; one that declares a `HttpCerver`, a `HttpRequest` or a `HttpStaticPath` by value, copies it whole or uses its `sizeof` needs to be built again.

## New
- `cerver_log_set_format ()` writes each line of the log as a JSON object, with the id of its request. The text is still the default and it does not change
- `http_cerver_set_trace_context ()` takes the trace id of the `traceparent` header, for the log and for `http_request_get_trace_id ()`
- Counters, gauges and histograms of the application in the metrics of the cerver: `http_cerver_metric_counter ()`, `http_cerver_metric_gauge ()` and `http_cerver_metric_histogram ()`
- `http_static_path_set_cache_control ()` sets the `Cache-Control` of the files of a static path
- `http_static_path_set_precompressed ()` sends the `.gz` that is next to a file to the clients that accept it

## Files
- A download can be resumed: a `Range` is answered with a 206, or with a 416 when the file does not have those bytes. A request with `If-Match` or `If-Unmodified-Since` still gets the whole file
- The entity tags of the files are strong, and they change when a file changes twice in the same second
- A client downloads each file again one time after the update, because its entity tag is another one

## Fixed
- A HTTP cerver that was created without memory for its routes, or for one of its groups, returns an error when it starts
- A pool and the log do not lose an element that could not be kept without memory

## Build
- `libcerver.so` has a `SONAME`, without a version
- `threads/bsem.c` was written again, with the same functions

## To update from the 2.0.3
- From the 2.0.1, also build again the applications that the 2.0.2 says
- With many replicas, the same file has another entity tag in each one
- Every change is in `incompatibilities.md`
