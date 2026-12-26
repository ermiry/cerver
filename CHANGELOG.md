Cerver 2.0.3 fixes how the clients and their connections end, in the TCP and the UDP cervers, and makes the packets of the lobbies faster. An application builds without changes.

## New
- `cerver_broadcast_to_all_clients ()` sends a packet to every client. No lock of the cerver is held while it waits for one that does not read

## Fixed
- `client_disconnect ()` can be used with a client that the cerver accepted
- A connection that never connected can be ended, also with its client
- `client_broadcast_to_all_avl ()` can be used while the clients connect and leave
- The session ids of the clients are compared with their lock, also the ones of the admins
- A client can join a lobby that runs in the action of `CERVER_EVENT_CLIENT_CONNECTED`, and the lobby can end its connection
- `client_connection_stop ()` can be used with a connection that a cerver receives from

## UDP
- `client_connection_drop ()` and `connection_end ()` remove the peer of the connection
- A client with many peers keeps the right ones when one of them ends
- The player of a client leaves its lobby when the client is removed

## Lobbies
- The packet handler of a lobby starts and ends without the lock of the game cerver

## To update from the 2.0.2
- The applications do not need to be built again
- `client_broadcast_to_all_avl ()` no longer sends to a node that is not of the cerver: use `cerver_broadcast_to_all_clients ()`
- Check the code that uses a client after `client_disconnect ()`
- Every change is in `incompatibilities.md`
