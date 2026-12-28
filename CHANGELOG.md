Cerver 2.1 adds an event loop, WebSocket, TLS and HTTP/2 to the HTTP server of the 2.0. An application of the 2.0 has to be built again with the new headers, and some names changed: the guide is in the wiki, in Migration: From 2.0 to 2.1.

The event loop is optional and off by default. It passed the whole gate, but it has not run for days with real applications yet.

## Security
- In the betas from the 2.1b-22 to the 2.1b-43, a route that requires the certificate of the client could run its handler without one: update from any of them

## HTTP
- `CERVER_HANDLER_TYPE_EVENTS`: event loops with epoll that read every connection and give the requests to the pools
- Keep alive and pipelining, with their limits
- Named pools for the endpoints that must not wait for others
- WebSocket for servers & clients, with rooms, compression and a bounded queue
- HTTP/2, with priorities, trailers and WebSockets over its streams
- A client of HTTP requests, with HTTP/1.1, HTTP/2, TLS and a pool of connections
- The body of a request read by pieces while it arrives
- A remote authentication that asks another service (with `CURL=1`)
- llhttp in its strict mode as the parser

## TLS
- TLS 1.2 and 1.3 in every TCP cerver & client, with OpenSSL 3
- SNI, ALPN, mTLS, tickets that rotate, OCSP and keys in a token
- The certificates are loaded again without a restart
- Each address of a cerver uses its own TLS, or none

## To update from the 2.0
- It has every fix of the 2.0.11
- Build the applications, their libraries and their bindings again: a program of the 2.0 loads the new library without an error, and fails later
- Use pycerver 1.2b-37 or a newer one: pycerver 1.1 is only for the 2.0
- Read the params and the values of a form with their getters: the fields `query_params` and `body_values` are NULL, and the compiler warns about them
- `RequestMethod` is `HttpRequestMethod`, and the `*_string ()` and `*_str ()` functions are `*_to_string ()`
- Install libcurl where the library of an image of cerver is copied
- A status or a header that changes after a response was compiled is sent, it was ignored
- A limit of 0 for the url or the headers is the default one, not no limit
- Every change is in `incompatibilities.md`

## The 2.0
- The branch `http-2.0` keeps it, only for serious fixes and security fixes
