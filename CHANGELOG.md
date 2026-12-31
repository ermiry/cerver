## General
- Giving the wiped arenas of the requests back to their loop
- Wiping everything that an arena had, also before its resets
- Saying that an arena wipes only the chunks that it still has
- Looking at sixteen idle connections at most to take a place
- Added the changes of this 3.0b-46 to the incompatibilities

## HTTP
- Creating the requests of a connection with their first bytes
- Sharing the small buffers of each loop with its connections
- Saying what the shared buffers of a loop have and cleanse

## HTTP/2
- Giving the places of idle HTTP/2 connections to new ones
- Growing the HPACK tables of a connection with their fields
- Refusing to grow an HPACK table that is already at its limit

## TLS
- Taking the TLS output blocks of a connection from its loop
- Added a note on the loop that owns the TLS output blocks

## Tests
- Added the tests of the idle HTTP/2 connections at the limit
- Added the test of an idle connection that still has a reader
- Testing the request heads that make an HPACK table grow
- Testing the responses that make the table of a client grow
- Making the video of a send timeout larger than any socket
- Suppressing two false warnings of the arenas & of HPACK