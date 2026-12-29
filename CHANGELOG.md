## General
- Releasing the chunks that an arena has over what it keeps
- Added the new changes of Beta 2.2b-2 to incompatibilities

## HTTP
- Limiting the pairs of the query & of the form of any request
- Telling the clients of remote rejections that they are closed
- Never keeping the connection that an authentication ends

## HTTP/2
- Keeping the idle HTTP/2 connections of a client that reads
- Documented when idle HTTP/2 connections are kept open
- Waiting for the slow clients of HTTP/2 as connections end
- Keeping the slow HTTP/2 connections when the limit is full
- Documented how long the slow HTTP/2 client is waited for

## Tests
- Added the tests of idle HTTP/2 clients that are still reading
- Added the tests of the slow HTTP/2 clients which still read
- Added the tests of remote rejections that write a response
- Added the tests of authentications which answer & accept
- Added the tests of the limit of the pairs of queries & forms
- Added the tests of the pairs limit in the streams of HTTP/2

## Known limits
- A client of HTTP/2 that reads nothing for longer than the idle timeout (5 seconds by default) can still lose the end of its last response
