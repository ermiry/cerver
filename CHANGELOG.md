## Core
- Added a log format that writes each line as a JSON object

## Client
- Refusing the end of a client in the close event of its thread
- Reading the socket of one connection with its close mutex
- Receiving packets on connections without update threads

## HTTP
- Reading the trace id of the traceparent header of requests
- Logging the requests of the HTTP cervers with JSON lines
- Added counters, gauges & histograms for the applications
- Using strong entity tags for the files that are not changing
- Answering the ranges of files with only the bytes asked for
- Added the cache and compressed files of the static paths

## Tests
- Added the tests of the lines of the log when they are JSON
- Added the tests for the requests in the log and for their ids
- Added the tests of the metrics that the applications create
- Added the tests of the ranges and of the compressed files
- Added the tests of the logs & the metrics without memory
- Added the ranges and the traceparents to the fuzz targets
- Added the tests of the ranges of files with TLS and HTTP/2
- Testing the stop of cervers with requests in authentication
- Added the tests of the clients that end in their close event

## Examples
- Added the examples of the log, metrics and the static files

## General
- Added the changes of this 3.0b-33 to the incompatibilities