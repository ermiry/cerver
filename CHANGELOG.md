Cerver 2.0 adds an HTTP server to the core. An application of the core builds without changes: the 2.0 keeps every function, macro and structure of the 1.9.

## HTTP
- An HTTP/1.1 server with keep alive, pipelining and limits
- Routes in a tree, with groups, params, wildcards & middlewares
- JSON to read the bodies and to build the responses
- Uploads of multi-part forms, with their own limits
- JWT authentication with HMAC, RSA & ECDSA keys
- Responses with files, streams, ETag, chunks & gzip (with `ZLIB=1`)
- CORS by origin, trusted proxies & the id of each request
- Metrics and admin routes to inspect a running cerver

## To update from the 1.9
- OpenSSL is required to build and to run
- Build the applications again with the new headers
- A cerver of type `CERVER_TYPE_WEB` is now an HTTP server
- Connections, clients and lobbies can end after the call that ends them returns: check what your code releases after it
- The guide is in the wiki, in Migration: From 1.9 to 2.0

## The 1.9
- The 1.9.10 is its last release, also for security fixes
- The next releases and fixes are only in the 2.0
