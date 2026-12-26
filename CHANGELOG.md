Cerver 2.0.5 fixes how long the client and the connection of a packet last when its handler has its own thread, and how an UDP cerver counts the bad packets of a client. The code of an application does not change; one that uses the `sizeof` of a `Connection`, or has one or a `Client` by value, needs to be built again.

## Fixed
- A handler with its own thread can use the client and the connection of its packet, and its data, when they ended before the packet was handled
- A client that ended is not deleted again, and it does not get more connections or a player
- The packets that wait for a handler are deleted when it stops
- A request is not answered with a 503 when a place of its limiter is free

## UDP
- A client that is dropped while its player leaves its lobby is deleted once
- The datagrams without the token of an authenticated client do not count as its bad packets
- The version of each datagram is checked with `cerver_set_check_packets ()` and with `cerver_set_on_hold_check_packets ()`

## To update from the 2.0.4
- The `delete_data` of a client can run in the thread of a handler, after the event of its end
- Every change is in `incompatibilities.md`
