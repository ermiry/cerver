Cerver 2.0.2 protects a web cerver that is on the internet: it does not serve hidden files, it can limit each client, and it can answer the health checks when it is busy.

## A change that can affect you
- The static paths no longer serve hidden files, like `.env` or `.git/config`. They are answered as files that do not exist
- `/.well-known` is still served
- A link to a hidden file is also hidden, so a volume of a ConfigMap or a Secret of Kubernetes needs `http_static_path_set_hidden_files ()`

## New
- Limits for each client, by its address or by your own key: the ones that go over it get a 429
- A max number of requests at the same time for the cerver, a group or a route: the ones without a place get a 503
- Metrics of what each limiter rejected, also in the admin stats
- `GET /health` and `GET /ready` in their own port and thread, with `http_cerver_set_health_listener ()`
- `http_response_stream_abort ()` ends a download that failed, so its client knows that it is not complete
- `http_response_header_add_with_name ()` adds a header that cerver does not know

## Fixed
- A request that cerver rejects, or that fails its authentication, never leaves its uploaded files
- A request whose route can not be selected without memory gets a 500, instead of the answer of a path without a route

## To update from the 2.0.1
- Build again the applications in C that read the structures of the routes or of the static paths
- The limits and the health listener are off until they are created
