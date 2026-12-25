Cerver 2.0.1 fixes the HTTP server, the files, the lobbies and the UDP cervers of the 2.0. An application builds without changes.

## HTTP
- Saved files of more than 4 GB, with `http_multi_part_get_saved_size ()`
- A form with only its last boundary is an empty form
- A saved file of a form is moved only once
- A file that grows while it is sent keeps its `Content-Length`

## Files
- Uploads have a minimum rate, 1024 bytes per second by default
- `file_cerver_set_min_receive_rate ()` changes it, and 0 turns it off

## Lobbies
- A player that does not read does not stop the other lobbies
- The data of a game stays until the packet handlers return
- A lobby whose poll fails ends, and its players go back to the cerver
- A client without connections that is dropped leaves its lobby

## Cerver
- `client_drop ()` can be used in the events of an UDP cerver
- `cerver_start ()` returns 1 again after a start that failed

## To update from the 2.0
- Build the applications again with the new headers
- Check the uploads of slow clients, and the forms that can come without parts
- Every change is in `incompatibilities.md`
