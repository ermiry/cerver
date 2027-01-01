Cerver 2.4.1 does less work for each request that has headers of its own, and for each client that connects with IPv6. An application of the 2.4 does not change and does not have to be built again: no type, function nor default value changed.

## Changed
- A header of a request that cerver does not know, a custom one, is created once with its value. Before, it was created empty and its value was set after
- The name of a custom header is only compared with the ones that have its length
- The text of the address of a client with IPv6 is written by cerver, without a `printf` for each one of its groups. It is the same text that `inet_ntop ()` writes
- The documentation of the cache of the answers says how much of its memory each one takes: its body counts twice, and again for its gzip. The cache itself did not change

## The same as before
- The custom headers of a request keep the order in which they were received, and one that is repeated has its values joined with a comma: there are more tests of both
- An old IPv6 address with an IPv4 after its zeros (`::a.b.c.d`) is still written by `inet_ntop ()`

## To update from the 2.4
- Nothing: it is enough to install the library
- The entry of this version in `incompatibilities.md` asks for nothing
