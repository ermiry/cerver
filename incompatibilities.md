# Incompatibilities

The changes of each version that can break code, binaries or peers built with the version before it, the newest first.
Unlike `CHANGELOG.md`, which only has the current version, every entry stays here.

## 1.9.10 (from 1.9.9)

The players of the clients that end. The ABI and the wire do not change, a 1.9.10 talks with a 1.9.9, and
`libcerver.so` exports the same symbols.

- **A client that is ending does not get a player:** `lobby_join ()` returns 1 and `lobby_create ()` returns NULL. The
  action of `CERVER_EVENT_LOBBY_LEAVE` can still join a client that is not ending to another lobby, or create one for it.
- **A client with a connection in a lobby does not create another one:** `lobby_create ()` returns NULL.
- When the cerver rejects a connection and its client has no other one, its player leaves the lobby, with
  `CERVER_EVENT_LOBBY_LEAVE`.
- `drop_client` of a `Client` is only set by the cerver, when the client is ending.

## 1.9.9 (from 1.9.8)

The requests for files of a custom cerver, the events that run once and the players of the lobbies. The ABI and the wire
do not change, a 1.9.9 talks with a 1.9.8, and `libcerver.so` exports the same symbols.

- **A `CERVER_TYPE_CUSTOM` handles the requests for files only with a `FileCerver`:** its data is a `FileCerver` that was
  set with `cerver_set_cerver_data ()` and `file_cerver_delete ()`. With any other data, or without it, the request is
  answered with `CERVER_ERROR_GET_FILE`, as in the types of cerver that do not have files.
- **An event with `drop_after_trigger` is unregistered before its action runs,** also the error events: the action runs
  once with any number of threads, and it can register another one for the same type, that is kept.
- An action can unregister or replace its own event, and other threads can do it while it runs: its arguments are
  deleted when the last trigger that uses them ends.
- **All the connections of a player are of its lobby,** also the ones that its client adds after it joined: with
  `CERVER_HANDLER_TYPE_POLL` the thread of the lobby receives from them, and with both handler types the player leaves
  the lobby when any of them ends.
- **The players of a lobby are released when `lobby_teardown ()` ends,** a reference to the lobby does not keep them.
  The end of the game type and `CERVER_EVENT_LOBBY_DESTROY` read them with `game_cerver_lock ()`.

## 1.9.8 (from 1.9.7)

The connection of the failed authentication events. The ABI and the wire do not change, a 1.9.8 talks with a 1.9.7, and
`libcerver.so` exports the same symbols.

- **The failed auth events have no connection when it was dropped:** `CERVER_EVENT_CLIENT_FAILED_AUTH` and
  `CERVER_EVENT_ADMIN_FAILED_AUTH` have a NULL `connection` after the last try of `max_auth_tries`, with credentials and
  with session tokens, so an action has to check it before it uses it.

## 1.9.7 (from 1.9.6)

The files that are received: a deadline for their next bytes, and what happens to the ones that fail. The ABI and the
wire do not change, a 1.9.7 talks with a 1.9.6, and `libcerver.so` exports the same symbols.

- **The next bytes of a received file have a deadline:** 4 times the receive timeout of its socket (`SO_RCVTIMEO`), or
  20 seconds when the socket has none, as with `CERVER_HANDLER_TYPE_POLL` or in a client with an update timeout of 0. It
  starts again with every byte that is received.
- **A received file that fails with bytes still to come ends its connection,** in a cerver and in a client, and what the
  connection already received is discarded, because what follows can not be told apart from the packets. A path that
  `file_receive_actual ()` can not open leaves the connection as it was, so its caller can try another one.
- **A received file whose last bytes can not be written is an error,** and the file is removed.

## 1.9.6 (from 1.9.5)

More than one address where a cerver listens, the drain of a thpool with a deadline and a linear sanitize. The wire does
not change, a 1.9.6 talks with a 1.9.5, and `libcerver.so` only adds symbols, but two structs are bigger.

- **`Cerver` and `Connection` have new fields at their end** (`listeners`, `n_listeners`, `listening_port` and
  `accepted_connections`; `listener`): the offsets of the others do not change, their sizes do, so a binary that
  allocates or embeds them, and a binding with their layouts, has to be built again.
- **A cerver can listen in more than one address (#39):** `cerver_listener_add ()`, before `cerver_start ()` and only
  with TCP; `cerver_get_n_listeners ()`, `cerver_listener_get_port ()`, `cerver_listener_get_accepted ()` and
  `connection_get_listener ()`. A cerver without them works as before. With them the start is all or nothing, and with
  `CERVER_HANDLER_TYPE_THREADS` the main socket is also non blocking, and any signal with a handler that arrives to the
  thread of `cerver_start ()` stops the cerver, also with `SA_RESTART`, as with `CERVER_HANDLER_TYPE_POLL`.
- **The report that a client gets has the port of the main listener,** also when it connected to another one.
- **A cerver with the port 0 logs the port that the kernel gave it,** and `Cerver::address` has it; `Cerver::port` keeps
  the 0. They had the 0, so nobody could read the port.
- **`thpool_drain_until ()`** drains with a deadline of `CLOCK_MONOTONIC`: one that already passed does not wait and
  rejects the queued jobs. `thpool_drain ()` does not change, its 0 is still without a limit.
- **`files_sanitize_filename ()` and `files_sanitize_complete_filename ()` take a linear time,** with the same results: a
  name of 1 MB of bytes to remove took minutes.

## 1.9.5 (from 1.9.4)

The names of the received files and the documentation. The ABI and the wire do not change, a 1.9.5 talks with a
1.9.4, and `libcerver.so` exports the same symbols, but a received file never overwrites another one.

- **A received file is opened with `O_EXCL`:** `file_receive_actual ()` does not open a path that already exists, it
  leaves it as it was and returns 1; it opened it with `O_TRUNC` and overwrote it.
- **The default upload handler of a files cerver tries another name while the one before exists:**
  `<time>-<random>-<filename>`, with another random number from 0 to `FILE_RECEIVE_NAME_RANDOM_MAX` (1000), up to
  `FILE_RECEIVE_NAME_ATTEMPTS` (8) names, both in `files/receive.h`. Two uploads of the same name in the same second
  that got the same number overwrote each other (1 of each 1001 times); now the second one takes another number, and
  when every name exists the upload fails like one that could not be saved.
- **The files that a client receives are saved as `<time>-<random>-<filename>`,** like the uploads of a files cerver,
  with the same retry; they were `<time>-<filename>`, so two files of the same name in the same second overwrote each
  other, always. An app that built the path of a received file from its name has to take it from `saved_filename`
  (the argument of the `file_upload_cb`).
- **`files_sanitize_filename ()` and `files_sanitize_complete_filename ()` do not change,** they are documented: they
  remove (not replace) the spaces, every byte that is not ASCII and the punctuation other than `-`, `_` and `.` (and
  `/`), so different names can end up the same, or empty.

## 1.9.4 (from 1.9.3)

The pending fixes of the core before the 2.0. The ABI and the wire do not change, a 1.9.4 talks with a 1.9.3, but
some setters release what they replace, and some functions return another value.

- **The setters of the data release the data that they replace:** `cerver_set_cerver_data ()`, `player_set_data ()`,
  `lobby_set_game_settings ()` and `lobby_set_game_data ()` release the value that was set before with its delete, or
  with `free ()` without one, like the teardown does; the same value again is kept. They replaced it without
  releasing it, so an app that kept using the old value, or released it after setting a new one, releases it once now
  (it leaked before). `cerver_set_cerver_data ()` on a game or a files cerver releases its game or its files cerver.
- **`xtoi ()` takes the value without sign:** 8 hex digits fill the int (`FFFFFFFF` is -1) and more keep the last 8;
  they overflowed the signed int, which is undefined.
- **`c_string_trim ()` takes a NULL string** (it returns NULL), and `c_string_remove_sub_after_token ()` and
  `c_string_remove_sub_after_token_with_idx ()` return NULL with a NULL sub when one of their copies can not be
  allocated (they returned the sub with a NULL result).
- **`job_queue_start ()` creates the thread once also when many threads start the queue at the same time** (each one
  could see it stopped), and it returns 1 for a NULL queue, as its code always did (its documentation said 0).
- **The stats are updated with atomics in every thread:** the ones of a files cerver, of the files of a client, of the
  packets of a client and a connection (with `CLIENT_STATS` and `CONNECTION_STATS`) and of the admin cerver. The
  structs do not change.
- **The stats requests can ask for some fields (§49 #12):** `client_request_cerver_stats_with_fields ()` sends a
  `CerverStatsRequest` (`cerver_stats_request_schema`, in `core/serialization.h`) with the `CerverStatsField` bits
  of the fields; the `CerverStatsSummary` of the answer has the others in 0. A request without data asks for every
  field, so a 1.9.3 client gets the same answer; a 1.9.3 cerver does not read the request and answers every field;
  a request that is not a `CerverStatsRequest` is answered with an error packet (`CERVER_ERROR_PACKET_ERROR`).
- **`cerver_shutdown ()` does not log**, so a signal handler can call it with `CERVER_DEBUG`; `cerver_start ()` logs
  the stop in its thread, and a start that fails logs it with the errno of the step that failed.
- **The scoreboard checks the copies of its names:** `game_score_add_player ()` returns 1 and adds nothing when the
  name can not be copied (it registered the player with a NULL name, that the next remove read),
  `game_score_add_scoreType ()` adds nothing, and `game_score_create ()` returns NULL when the copy of a type fails.
- **A fd of a poll without its client or its connection is not read:** when another thread removed them while the
  poll was waiting, the receive had no socket and the poll read from it, which crashed the cerver; now it is closed
  like a rogue fd.
- **`htab_print ()` takes the mutex of the table.** The parameters of the scores of `game/score.h` are `const char *`.
- **The analyzers:** ten of their sixteen suppressions are gone, the code that they warned about was rewritten (two
  were the bugs above); `test/suppressions.txt` keeps six false positives.

## 1.9.3 (from 1.9.2)

Three additions that are off by default, so a 1.9.3 behaves like a 1.9.2 until an app enables them. Nothing is removed
and no field moves: the new fields go at the end of `Cerver` and `Client`, which grow (a binary that allocates them
itself is built again, cerver allocates both).

- **The stats of a cerver for its clients (#54):** `CERVER_PACKET_TYPE_STATS` (a new row of
  `CERVER_PACKET_TYPE_MAP`), `cerver_set_stats_requests ()` and `client_request_cerver_stats ()`; the answer is a
  `CerverStatsSummary` (`cerver_stats_summary_schema`, in `core/serialization.h`) that `CLIENT_EVENT_CERVER_STATS`
  gets as its response data. A cerver without the option ignores the request like any cerver packet from a client,
  so a 1.9.3 client talks with a 1.9.2 cerver (it gets no answer), and a connection on hold never gets them.
- **The resync of a corrupted stream (#211):** `cerver_set_receive_resync ()` and `client_set_receive_resync ()`.
  With it, a header that does not decode or an invalid size continues at the next valid header of the received
  buffer instead of closing the connection; the bad bytes are one bad packet. Without it (the default), the
  connection is closed as before.
- **SHA-256 with the SHA-2 instructions of ARMv8 (#238):** `sha256_calc ()` uses them when the processor has them
  (`getauxval ()`), the same hashes, about 6.8 times faster on the machine of the tests; the other processors keep
  the scalar code (the SHA-NI of x86 is not there yet).

## 1.9.2 (from 1.9.1)

The ports between the lines and the backlog of the 1.9.1. The ABI and the wire do not change, a 1.9.2 talks with a
1.9.1, but some functions return NULL where they returned an object that was missing a part, and the drain waits
less.

- **The functions that create return NULL when an allocation of theirs fails:** `cerver_create ()` without the info,
  the stats or the data of a game or a files cerver; `client_create ()` without the list of its connections;
  `connection_create_empty ()` (and `connection_create ()`, `connection_create_complete ()`) without its socket;
  `client_connection_create ()` when the connection can not be registered to its client. They returned the object
  without that part, and the next use read a NULL (the connection whose register failed was lost, with its socket).
  `str_new ()`, `str_allocate ()` and `str_create_from_bytes ()` return NULL when the characters can not be
  allocated: they returned a String with a NULL `str` (and its `len`), that no method checks.
- **The drain of a cerver waits its timeout once:** the connections in the thpool and the ones in their own threads
  share the deadline of `cerver_teardown ()`, so a drain and its grace take their timeouts, not twice them. The
  waits of a `ThreadGroup` use the monotonic clock: a jump of the clock of the system does not move them.
- **`cerver_update_uptime ()` is deprecated** (`CERVER_PRIVATE`, nothing calls it): `CerverInfo::uptime` is not
  updated, the uptime of a running cerver is `time (NULL) - time_started`.
- **The build:** `RECYCLE=0` builds without the recycled objects, like a sanitizer, so `test/faults` sees every
  allocation. `test/headers.sh` compiles each installed header on its own with `-Wall -Wextra -Werror`.

## 1.9.1 (from 1.9)

A fix of the reads that a client makes in its own thread, without the update thread of the connection. The ABI and
the wire do not change, but these functions return another value, and keep their connection, when the cerver closes it.

- **`client_connect_to_cerver ()` returns 1 when the info of the cerver can not be read** (the cerver closes the
  connection or sends CLOSE_CONNECTION first). It returned 0 after the read had ended the connection and freed it.
  Now the connection is only closed and stays registered to the client, like one whose connect failed, and
  CLIENT_EVENT_CONNECTION_FAILED is triggered. The caller connects it again or ends it with
  `client_connection_end ()`. The balancer resets the connection of a service for its next attempt, which used to
  be a use after free.
- **`client_request_to_cerver ()` and `client_request_to_cerver_async ()` keep the connection** when its response
  can not be read: it is only closed, and the app ends it (it was ended and freed by the read). The sync request
  returns 1 when the connection is closed, also when the response was a CLOSE_CONNECTION. The async one triggers
  CLIENT_EVENT_CONNECTION_DATA with the connection closed.

## 1.9 (from 1.9b-3)

The release of the 1.9: the backlog of the core and the ports of the other lines to the files of the core, so they
are the same in the four lines. The wire does not change, a 1.9 talks with a 1.9b-3, but some structs grow (a binary
that allocates them itself is built again) and some functions change what they do.

- **A send that times out ends its connection:** a send to a peer that does not read in all its send timeout leaves
  it with a part of the packet, so its socket is shut down: the thread that receives the connection ends it, and the
  next sends fail at once (EPIPE) instead of waiting each one for its own timeout (a peer that never reads held a
  thread N × the timeout). It applies to the packets, the files and the balancer. **New:**
  `socket_end_on_send_timeout ()` (`CERVER_PRIVATE`)
- **`Thpool` grows** at its end with `waiter`, `num_threads_waiting` and `waiter_wakes`, the waiter of the 2.1b-19:
  without one, the thpool works as before. **New:** `ThpoolWaiter`, `ThpoolWaited`, `thpool_set_waiter ()` and
  `thpool_get_num_threads_waiting ()` (`CERVER_PRIVATE`)
- **The events and errors of a client share their arguments** like the ones of the cerver since the 1.9b-2:
  `ClientEvent` and `ClientEventData` have `shared_args` and `shared_response` at their end, `ClientError` and
  `ClientErrorData` have `shared_args`. An event or an error that is replaced or unregistered while the thread of a
  trigger still runs keeps its arguments (and its response) until that trigger releases its data (they were
  released at once); a thread that can not be created releases its data
- **`files_create_dir ()` of a directory that exists returns 0** (it returned 1 with a warning); a path that exists
  and is not a directory returns 1
- **`file_n_read ()` sets `n_read`** to the bytes that were read (it added them to its value), and it can be NULL
- **`file_receive_actual ()` removes a file that fails** after it was opened (it was left partially written)
- `files_image_get_type ()` and `files_image_get_type_from_file ()` find a BMP by its bytes (it was never found)

## 1.9b-3 (from 1.9b-2)

The port of `thpool_has_queued ()` of the 2.1b-17 (`nightly`), so `threads/thpool.c` is the same in the four lines:
`Thpool` has a new field at its end (a binary that allocates a `Thpool` itself is built again), the rest keeps its
ABI and the wire does not change.

- **`Thpool` has `queue_awaited`** at its end, the count of the jobs in its queue that `thpool_has_queued ()` reads
  without the mutex of the queue. **New:** `thpool_has_queued ()`
- The docs of `cerver_stop_request ()` and `cerver_shutdown ()` say what they do since the 1.9b-2 (its stop pipe):
  the request is async-signal-safe, and the shutdown too without `CERVER_DEBUG`

## 1.9b-2 (from 1.9b-1)

The fixes of the audit of the code: the wire does not change, a 1.9b-2 talks with a 1.9b-1, but some structs change
their fields (a binary built with the 1.9b-1 is built again) and some functions change what they do.

- **The structs change:** `Cerver` has `stop_pipe[2]` instead of `stop_mutex` / `stop_cond` (the stop wakes the
  sleeps with a pipe, so `cerver_shutdown ()` can be called from a signal handler) and no `auth_packet` (it was not
  used); `CerverStats` has `threshold_start`; `JobQueue` has `requests` instead of `waiting`, `requested_id` and
  `requested_job` (each thread in `job_queue_request ()` has its own request); `CerverEvent`, `CerverEventData`,
  `CerverErrorEvent` and `CerverErrorEventData` have `shared_args` at their end
- **The admins have their limits:** `admin_cerver_register_admin ()` rejects an admin beyond `max_admins` or a client
  with more than `max_admin_connections`, and **the default `ADMIN_CERVER_DEFAULT_MAX_ADMINS` is 1**: a second admin
  is rejected unless `admin_cerver_set_max_admins ()` raises the limit (0 is no limit). The admin cerver checks the
  packets of its admins with its own `admin_cerver_set_check_packets ()`, not with the one of the cerver
- **Replacing frees:** `cerver_set_app_handlers ()`, `cerver_set_custom_handler ()`, the ones of the admin and of the
  client and `connection_set_received_data ()` delete the handler (or the data) that they replace, when it is another
  pointer; a program that kept the old one to delete it later deletes it twice
- **The upload without an uploads path is rejected:** a files cerver without `file_cerver_set_uploads_path ()` sends
  `CERVER_ERROR_SEND_FILE` and ends the connection (it read the bytes of the file as packets)
- `client_unregister_connections_from_cerver_poll ()` does not drop the client, the caller does; `client_request_to_cerver ()`
  returns the result of the response (it always returned 0 after the send); `file_send ()` and `client_file_send ()`
  take a name without a `/` (they rejected it)
- **`str_set ()` grows** a string of `str_new ()` / `str_create ()` (it did nothing without a max len); `str_split ()`
  of a string without the delimiter gives 1 token, the whole string (it gave none)
- **`config.h` needs `_GNU_SOURCE`:** it does not define the `__USE_*` of glibc; a program built without
  `-D _GNU_SOURCE` stops with an `#error` that says so, even when it includes cerver first (48 of the 85 headers
  include their system headers before `config.h`); g++ defines it, gcc and clang do not
- The text of `RECEIVE_ERROR_TIMEOUT` is `"Timeout"` (it was `"Timeoout"`)
- **What fails without memory returns NULL:** `handler_create ()` without its job queue, `game_score_create ()` without
  its table or its types, `dlist_init ()` and `avl_init ()` without their mutex, `packet_create ()` without the copy
  of its data (it returned the packet empty); `bsem_init ()` leaves the semaphore without its mutex and its
  condition, and its post and its wait do nothing; a cerver, an admin cerver or a client without the lock of its
  handlers does not start them
- **What fails without memory keeps what it had:** `str_copy ()`, `str_n_copy ()`, `str_replace_with ()` (it left
  the String empty) and `str_n_replace_with ()` keep their characters, `packet_append_data ()` keeps the data of the
  packet (it lost it)
- `str_compare ()`, `str_comparator ()`, `str_copy ()` and `str_remove_char ()` take a String with NULL characters;
  `worker_get_state ()`, the setters of a worker and `worker_push_job*` () take a NULL worker
- `abs_int (INT_MIN)` is `INT_MAX`, `itoa ()` writes the digits of `INT_MIN`, `random_int_in_range ()` takes any two
  limits; `c_string_split ()` of a string of only delimiters returns NULL with 0 tokens (it returned an array with a
  NULL token)
- `admin_remove_connection_with_sock_fd ()` only removes the only connection of an admin when it has the socket (it
  removed it with any socket)
- `CerverStats::threshold_time` and `unique_clients` work: every `threshold_time` seconds the counters that grow are
  reset; `GameCerverStats::lobbys_created` and the stats of the admin cerver are written with `__atomic`
- **New:** `c_string_copy_bounded ()`, `dlist_get_apply ()`, `htab_get_apply ()`, `avl_get_node_data_apply ()`,
  `lobby_get_reference ()`, `lobby_search_with_id_reference ()`, `timer_get_gmt_time_r ()` and
  `timer_get_local_time_r ()`
- **Deprecated** (with `DEPRECATED ()`, they go away in the 3.0): `cerver_set_sockets_pool_init ()`,
  `game_set_player_comparator ()`, `lobby_stats_set_threshold_time ()`, `lobby_get ()` and `lobby_search_with_id ()`
  (they return a lobby without a reference), `timer_get_gmt_time ()` and `timer_get_local_time ()` (not reentrant);
  the docs mark the `threshold_time` of the connections, the admins and the lobbies, `CONNECTION_DEFAULT_BAD_PACKETS`,
  the `SERVICE_*` and `GAME_DEFAULT_*` macros and `ClientEvent::request_type`

## 1.9b-1 (from 1.8.2)

The structure of the tree of the 3.0 (`labs` 3.0b-2), its documentation and its license: every header changes its
path and the functions with `_by_` are named with `_with_`; the wire does not change, a 1.9b-1 talks with a 1.8.2.

- **The license is Apache-2.0** (`LICENSE.md`, `NOTICE`); `thirdparty.md` lists the code of other projects that cerver
  includes (sha-2 and fastbase64), with their licenses
- **Every include changes:** the headers are in folders by domain (`core/`, `admin/`, `auth/`, `client/`,
  `connection/`, `files/`, `handler/`, `load/`, `network/`, `packets/`, `system/`), e.g. `cerver/client.h` is
  `cerver/client/client.h`, `cerver/auth.h` is `cerver/auth/auth.h`, `cerver/sessions.h` is `cerver/auth/sessions.h`,
  `cerver/balancer.h` is `cerver/load/balancer.h`, `cerver/receive.h` is `cerver/handler/receive.h`,
  `cerver/socket.h` is `cerver/network/socket.h`, `cerver/serializer.h` is `cerver/packets/serializer.h`,
  `cerver/timer.h` is `cerver/system/timer.h` and `cerver/game/gametype.h` is `cerver/game/types.h`;
  `cerver/config.h` and `cerver/version.h` stay on top. There are no headers with the old paths
- **The big headers are split in parts,** and the main header of a module does not include its parts: a program
  that used `cerver_start ()` with `cerver/cerver.h` now includes `cerver/core/start.h` (or the umbrella). The parts
  are `cerver/core/{types,info,data,handler,start,update,end,report,serialization}.h`,
  `cerver/admin/{cerver,stats,lifecycle,handler,poll}.h`, `cerver/auth/hold.h`,
  `cerver/client/{events,connect,requests,handler}.h`,
  `cerver/connection/{stats,data,lifecycle,end,registry,update,send}.h`,
  `cerver/files/{cerver,images,send,receive}.h`, `cerver/load/{stats,service,start,route,end}.h` and
  `cerver/packets/header.h`
- **`<cerver/cerver.h>` is now the umbrella of the core:** it includes every public header. The `Cerver` is declared
  in `cerver/core/cerver.h`; a program that included `cerver/cerver.h` still compiles, with more headers
- **The functions with `_by_` are named with `_with_`:** `admin_comparator_with_id ()`,
  `admin_get_with_session_id ()`, `admin_get_with_sock_fd ()`, `admin_remove_connection_with_sock_fd ()`,
  `cerver_poll_get_idx_with_sock_fd ()`, `client_get_with_session_id ()`, `client_get_with_sock_fd ()`,
  `client_remove_connection_with_sock_fd ()`, `connection_get_with_sock_fd_from_admin ()`,
  `connection_get_with_sock_fd_from_client ()`, `connection_get_with_sock_fd_from_on_hold ()`,
  `dlist_merge_two_with_condition ()`, `dlist_remove_with_condition ()`, `dlist_split_with_condition ()`,
  `file_send_with_fd ()`, `files_image_get_type_with_extension ()`, `game_type_get_with_name ()`,
  `lobby_search_with_id ()`, `player_comparator_with_id ()` and `player_get_with_sock_fd_list ()`
- **New:** `cerver/crypto/random.h` with `cerver_crypto_random_bytes ()`, the random bytes of the kernel that the
  default session ids use (it was a static function of `sessions.c`)
- The header guards follow the paths (`_CERVER_CORE_CERVER_H_`, `_CERVER_CLIENT_CLIENT_H_`, …); `_CERVER_H_` is the
  umbrella. The internal declarations of the parts are in `src/cerver/<module>/internal.h`, never installed, and the
  build adds `-I src`
- `cerver_start (NULL)` returns 1, it dereferenced the NULL cerver; `cerver_set_admin_enable ()` called again keeps
  the admin cerver that the cerver already has (and returns 0), it created another one and lost the first
- **The fixes that the documentation found** (each one with its test), that change what a call returns:
  - with a NULL argument they fail or keep the current value instead of crashing: `connection_set_name ()`,
    `connection_set_values ()`, `client_set_name ()`, `client_get_with_session_id ()`, `packet_send ()`,
    `packet_send_unsafe ()`, `packet_send_split ()`, `packet_send_pieces ()`, `str_contains ()` (-1),
    `c_string_concat ()`, `bool_value_from_string ()`, `xtoi ()`, `cerver_log_with_date ()`, `job_reset ()`,
    `lobby_summary_packet_create ()`, `admin_get_with_session_id ()`, `admin_cerver_get_n_handlers_alive ()` (before
    the admin cerver starts), `balancer_get_type ()` (`BALANCER_TYPE_NONE`), `balancer_service_get_status ()`
    (`SERVICE_STATUS_NONE`) and `avl_is_not_empty ()` (false); `packet_send_to_socket ()`, `packet_generate ()` and
    `game_type_add_lobby_config ()` return 1 with a NULL argument (they returned 0)
  - `sock_set_timeout ()` returns 1 on error (it returned -1); `random_int_in_range ()` includes both limits (also
    when they are equal or reversed); `c_string_remove_sub_after_token_with_idx ()` returns NULL without the token
  - `str_set ()` and `str_set_with_args ()` do not change a String without `max_len` (they overflowed it);
    `str_n_copy ()` and `str_n_replace_with ()` keep the real length of a shorter source; `str_split ()` counts its
    tokens and returns NULL for a String of only delimiters
  - `arena_alloc ()` fails with the sizes that wrap around; `packet_append_data ()` fails when the size wraps;
    `packet_set_packet ()` releases the copy of a packet that was a reference; `c_string_create_with_ptrs ()` and
    `c_string_n_copy ()` (with 0) do not write out of their buffers; `receive_handle_new ()` starts without received
    bytes
- The headers are documented with Doxygen: `make docs` writes the reference in `reference/` (HTML and XML), with
  `Doxyfile`, `Dockerfile.docs` (Doxygen 1.9.8) and the `docs` job of `build.yml`, that fails with any warning; every
  clang build adds `-Wdocumentation -Wdocumentation-unknown-command -fcomment-block-commands=threadsafety`
- The tests binaries follow the folders: `test/bin/connection`, `files`, `handler`, `load` (balancer and routing),
  `network` (network, socket and udp), `packets`, `system` and `crypto` replace
  `test/bin/{connection,files,receive,balancer,routing,network,socket,udp,packets,system}`; the handler pair is
  `cerver/handler`; `test/test.h` scales the short timeouts with `TEST_TIME_SCALE` (valgrind and the sanitizers)

## 1.8.2 (from 1.8.1)

The wire and the ABI do not change: a 1.8.2 talks with a 1.8.1, and an application built with the 1.8.1 runs with it.

- `config.h` includes `<stdarg.h>`, `va_copy` is always the one of the compiler: without it, the fallback copied a `va_list` with `memcpy ()`, that in x86-64 copies the pointer of a `va_list` parameter and not the list
- `base64_encode_len ()`, `base64_decode_len ()` and `base64_encode_strlen ()` take their argument in parentheses: `base64_decode_len (size + 1)` divided the 1 before it added it to `size`
- A removed UDP peer is out of the stats of the cerver before `cerver_udp_peers_count ()` stops counting it (the count is released and acquired): the count dropped first, and a thread that waited for it could read the old stats
- New: `base64url_encode ()`, `base64url_decode ()`, `base64url_encode_length ()` and `base64url_decode_length ()`, the canonical base64url of RFC 4648 §5, and `CERVER_HIDDEN` in `config.h`; the beta and production workflows only clean the tests between gcc and g++ (`make clean-tests`)

## 1.8.1 (from 1.8)

The wire does not change: a 1.8.1 talks with a 1.8.

- The default session ids of `cerver_set_sessions ()` are `SESSION_ID_LENGTH` (64) hex characters of `SESSION_ID_RANDOM_BYTES` random bytes of the kernel (`getrandom ()`); they were the SHA-256 of the time and a random number, that could be guessed
- `cerver_set_sessions (cerver, NULL)` uses the default session id generator, it returned an error
- The data that an authenticate method sets in `AuthData.data` becomes the data of the new client (`client_set_data ()`), and without a new client it is released with its `delete_data`: it was never released, a method that released it by itself must stop doing it
- The data of a handler is released with its `data_delete` also when the handler never had a thread, like a direct handler or a handler of a cerver that never started; the handler releases it once
- With `cerver_set_multiple_handlers ()`, a direct handler (`handler_set_direct_handle ()`) runs in the thread that received the packet, its packets went to a queue that no thread took; the packets follow `cerver_set_app_handler_delete ()`
- `cerver_set_multiple_handlers ()` with 0 handlers or a second time is an error; `cerver_handlers_add ()` with an id that is not below the number of handlers or that already has a handler is an error, and the handler still belongs to the caller
- `cerver_get_n_handlers ()` can be called before the cerver starts (it crashed)
- `cerver_set_welcome_msg ()` with a `NULL` message is an error (it crashed); `cerver_set_receive_buffer_size ()`, `cerver_set_on_hold_receive_buffer_size ()`, `cerver_set_max_received_packet_size ()`, `connection_set_receive_buffer_size ()` and `admin_cerver_set_max_fds ()` ignore 0, and `admin_cerver_set_max_fds ()` ignores a call after the cerver started
- The registers, unregisters and triggers of the events and errors of a cerver and of a client fail with a type that is not below `CERVER_MAX_EVENTS`, `CERVER_MAX_ERRORS`, `CLIENT_MAX_EVENTS` or `CLIENT_MAX_ERRORS`: they wrote and read outside of their arrays
- An event or an error with `drop_after_trigger` gives its arguments to the data of its only trigger, that releases them with its `*_data_delete ()`; they were released when the event was dropped, while an action in its own thread still used them
- Changed fields (ABI): `CerverEventData` and `ClientEventData` (new `owns_action_args`), `CerverErrorEventData` and `ClientErrorData` (new `delete_action_args` and `owns_action_args`)
- A cerver that tears down sends `CERVER_PACKET_TYPE_TEARDOWN` to its clients before it shuts their connections down (it was sent after, so it never arrived), and a client that gets it triggers `CLIENT_EVENT_CERVER_TEARDOWN` and closes or reconnects only that connection, it used to stop the whole client
- A client triggers `CLIENT_EVENT_CERVER_INFO` when it gets the info of its cerver; an on hold connection that its client closes triggers `CERVER_EVENT_ON_HOLD_DISCONNECTED`, it triggered `CERVER_EVENT_ON_HOLD_DROPPED`
- A cerver that fails to bind, to listen or to set its socket options closes its socket once: the teardown closed the same fd number again, that could belong to another connection by then
- `connection_send_packet ()` deletes a packet that it can not queue, like with a connection without a send queue
- `file_read ()` sets the size to the bytes that it read, it set the size of the file, and it takes a `NULL` size
- `c_string_concat_safe ()` takes a `char *` destination, it was `const char *`
- A cerver that failed to start is released with `cerver_teardown ()`, the examples called the private `cerver_delete ()`
- New: `examples/start.c`, the echo cerver and client of the README, and `CLIENT_ARGUMENTS` in `test/pair.sh`; `.github/workflows/docs.yml` was removed, the wiki is published from the documentation repository

## 1.8 (from 1.8b-9)

The wire does not change: a 1.8 talks with a 1.8b-9.

- `files_create_recursive_dir ()` returns 0 for a path that already is a directory (it returned 1), also when another thread or process creates it at the same time; an empty path, `NULL` or a path that does not fit in `DIRNAME_DEFAULT_SIZE` returns 1 without creating anything (it was truncated)
- The sends of `socket_send_vector ()`, `socket_send_buffer ()` and `socket_send_file ()` end with their deadline also in a blocking socket: a send used to wait the `SO_SNDTIMEO` of the socket in each system call, now `sendmsg ()` uses `MSG_DONTWAIT` and waits for space in `poll ()`, and `sendfile ()` also waits for space in `poll ()` and sends only what fits in the send buffer of the socket (the kernel applies `SO_SNDTIMEO` to each piece of a `sendfile ()`, so one call could block longer than it), with the `SO_SNDTIMEO` limited to what is left of the deadline and restored after the file
- New: `socket_deadline_create_milliseconds ()`, and `socket_send_vector_until ()`, `socket_send_buffer_until ()` and `socket_send_file_until ()` (from an offset of the file, or its current one), that take a deadline that several sends can share

## 1.8b-9 (from 1.8b-8)

The wire of the game packets changes: their requests and answers are serializer objects, a 1.8b-9 game cerver does not talk with 1.8b-8 game clients. The other packets do not change.

- The game requests are the objects `LobbyCreate`, `LobbyJoin` (without a lobby id it searches a lobby of the game type with a place, and creates one when none has it) and `LobbyRequest` (init, start, leave, update and destroy), and every answer is a `LobbySummary` with the players (`LobbyPlayerSummary`) and the settings (`LobbySettingsSummary`) of the lobby; `game_request_send ()` sends a request
- Removed: `SLobby`, `SGameSettings`, `lobby_serialize ()`, the raw `LobbyJoin` with `SStringS`, `SStringSize`, `SStringS`, `SStringM`, `SStringL`, `SStringXL` and `str_selialize ()`, `checkPlayerTimeouts ()` and `lobby_init ()` (it is static); `Lobby` lost `sock_fd_player_map`
- Changed fields (ABI): `Lobby` (new `references`, `poll_connections`, `wake_fds`, `initialized`, `ended`, `handler_started`, `update_started`, `stop_mutex` and `stop_cond`; `max_players_fds` and `current_players_fds` are `u32`), `GameCerver` (new `lock`, `lobby_threads`, `lobby_threads_mutex` and `lobby_threads_cond`), `GameType` (new `init`, `player_timeout` and `fps`), `Player` (new `last_activity`), `Connection` (new `lobby`), `CerverEventData` (new `lobby`), `ClientEventData` (new `owns_response_data`)
- A lobby is released by its references: the game cerver, its threads and each packet and event of the lobby keep one, so `lobby_teardown ()` releases the one of its creator and the lobby is deleted when the last one is released (`lobby_reference ()`, `lobby_release ()`); `lobby_delete ()` releases it at once
- The lobbies, their players, their owner and the lobby of each connection are read and written with the recursive lock of the game cerver (`game_cerver_lock ()`), and the callbacks of the game types run with it
- `lobby_join ()` fails for a full lobby, a lobby in game, a lobby that ended, and a client that is already a player of a lobby; `lobby_create ()` takes `LOBBY_DEFAULT_MAX_PLAYERS` with 0 max players
- `lobby_leave ()` gives the owner to the next player in every case (also when a connection ends), releases the player and tears down the empty lobby; `player_unregister_from_lobby ()` no longer tears down an empty lobby
- The packets of a player carry its lobby (`packet->lobby`, it was always `NULL`), and its app packets go to the packet handler of the lobby (`lobby_set_packet_handler ()`) while the lobby runs
- The lobby poll receives the players with the receive of the cerver, only with `CERVER_HANDLER_TYPE_POLL`; with `CERVER_HANDLER_TYPE_THREADS` the lobby does not take the connections
- The update of a lobby (`lobby_set_update ()`) is called every frame (`game_type_set_fps ()`, `GAME_TYPE_DEFAULT_FPS`) while the lobby runs, it used to be called once; a player that does not send in `game_type_set_player_timeout ()` seconds leaves the lobby
- Only the owner inits (`GameType.init`), starts and destroys a game, a game is not started twice, and `start` and `end` can be `NULL`; `start` runs before the lobby threads start, and `end` only for a game that started
- A game cerver tears down its lobbies when it stops, before it ends its connections, and waits for their threads
- A cerver that is not a game cerver answers the game packets with a `CERVER_ERROR_PACKET_ERROR` (it crashed)
- The lobby ids of `lobby_default_id_generator ()` have a counter, the lobbies of the same second have different ids
- New map values: `CERVER_EVENT_LOBBY_DESTROY` (24, `UNKNOWN` is 25), `CERVER_ERROR_DESTROY_LOBBY` and `CLIENT_ERROR_DESTROY_LOBBY` (13, `UNKNOWN` is 14), `CLIENT_EVENT_LOBBY_UPDATE`, `CLIENT_EVENT_LOBBY_DESTROY` and `CLIENT_EVENT_GAME_INIT` (17 to 19, `UNKNOWN` is 20); the lobby events of the cerver and of the client are triggered now, the client ones with the `LobbySummary` as their response data
- The `action_args` of the `ClientErrorData` are the arguments of `client_error_register ()`, they were the `ClientError`
- `game_score_create ()` takes `unsigned int` counts (a `u8` before the variable arguments is undefined behaviour), and `game_score_add_lobby_players ()` takes the lobby and adds its players with an id
- The headers of game declare their functions with `CERVER_EXPORT`, `CERVER_PUBLIC` or `CERVER_PRIVATE`; the guard of `gametype.h` is `_CERVER_GAME_GAMETYPE_H_`
- Only a cerver with `CERVER_HANDLER_TYPE_THREADS` creates its thpool; with the other types, a cerver configured with threads still shuts its clients down when it drains
- A signal that interrupts the receive of a connection (`EINTR`) does not end it, with the threads and the poll handler types
- `thread_set_name ()`, `cerver_log* ()`, `str_create ()`, `str_set* ()`, `str_replace ()` and `c_string_create ()` are checked by the compiler as `printf` formats (`CERVER_PRINTF_FORMAT`), a call with arguments that do not match its format is a warning
- `CERVER_ZERO_INITIALIZER` (`config.h`) initializes a struct to zero both in C and in C++
- The makefile builds with g++ without `-fpermissive`, and with `WERROR=1` every warning is an error (the CI uses it); the tests, the examples, the fuzzers and the benchmarks build with the warnings of the library
- New: `include/cerver/game` lobby objects, `lobby_is_running ()`, `lobby_player_of_client ()`, `lobby_summary_set ()`, `lobby_send_to_players ()`, `game_type_set_init ()`, `game_type_set_player_timeout ()`, `game_type_set_fps ()`, `player_activity_now ()`, the `examples/client/game` example, the `cerver/game` and `examples/game` pairs and the `game` fuzzer

## 1.8b-8 (from 1.8b-7)

The wire does not change: a 1.8b-8 talks with a 1.8b-7.

- Changed fields (ABI): `Cerver` (`current_n_fds` is `u32`, it was `u16`; new `poll_max_connections`, `request_stats`, `request_handlers` and `request_handlers_size`); `Handler` (new `stats`); `Packet` (new `data_class` and `recycle_next`); `Balancer` (new `select_service` and `select_service_args`)
- `BALANCER_TYPE_MAP` has `XX(3, CUSTOM, Custom)`: a `BALANCER_TYPE_CUSTOM` balancer selects the service of each packet with the method of `balancer_set_select_service ()`, that gets the header and the body; without a method, or with an index that has no working service, the packet goes to the unavailable services
- The packets and their buffers of data up to 4096 bytes are recycled (a cache in each thread and shared lists): a `Packet` and its `data` must be released with `packet_delete ()`, and the data of a packet must not be replaced or released by hand; the builds with sanitizers do not recycle them
- `packet_set_data ()` makes the packet the owner of its new data, also when it had a reference before (`data_ref` is `false` after it)
- `file_move_to ()` does not run `mv` with `system ()`: it uses `rename ()` and, between file systems, copies and removes; it returns 0 on success and 1 on error (it returned the result of `system ()`), and it moves inside `saved_path` only when that directory exists
- A client that the main poll can not take (its max of `cerver_set_poll_fds ()`, or a failed realloc) is not dropped by `client_register_to_cerver ()` anymore: the caller releases it with its connections (`client_register_connections_to_cerver ()` and `client_register_connections_to_cerver_poll ()` do not drop it either)
- `cerver_set_poll_fds ()` and `cerver_set_on_hold_poll_fds ()` take the sizes before the cerver starts; the on hold poll uses `max_on_hold_connections` (`CERVER_DEFAULT_ON_HOLD_POLL_FDS`), it was replaced by `CERVER_DEFAULT_POLL_FDS / 2` when the auth started
- The handlers of the request types (`cerver_set_request_handler ()`) take the packets of their request type of `PACKET_TYPE_APP`, `PACKET_TYPE_APP_ERROR` and `PACKET_TYPE_CUSTOM` before the handler of the packet type and the multiple handlers by id
- A `WorkerManager` does not remove an idle worker while jobs wait in its queue
- Renamed defaults: `CERVER_DEFAULT_SOCKET_RECV_TIMEOUT` is `CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT` and moved from `handler.h` to `cerver.h`; `CERVER_DEFAULT_UPDATE_INTERVAL_SECS` and `ADMIN_CERVER_DEFAULT_UPDATE_INTERVAL_SECS` end in `_SECONDS`; `DEFAULT_PLAYER_TIMEOUT`, `DEFAULT_FPS`, `DEFAULT_MIN_PLAYERS` and `DEFAULT_MAX_PLAYERS` start with `GAME_`; `DEFAULT_SCORE_SIZE` is `SCORE_DEFAULT_SIZE`
- New: `include/cerver/utils/histogram.h`, `HandlerStats` (`handler_get_stats ()`, `handler_stats_print ()`), `RequestStats` (`cerver_get_request_stats ()`, `cerver_request_stats_print ()`, also in `cerver_stats_print ()`), the memory, load, cpu, host name and process values of `system.h`, `files_copy ()`, `files_copy_recursive ()` and `files_remove_recursive ()`
- The client prints the type of a cerver with its name from `CERVER_TYPE_MAP` (`Cerver type: Balancer`); the names were in upper case
- `test/allocations.sh` expects at most 4 allocations per connection in poll, 5 in threads and 0 per packet in handlers; `test/stress.sh` is new, and `load.sh` was removed
- Every example uses the app library of the examples (`examples/app/events.{h,c}` registers the events that the example did not register)

## 1.8b-7 (from 1.8b-6)

The wire changes: a 1.8b-7 does not talk with a 1.8b-6, clients, services and balancers are updated together.

- The `PacketHeader` travels in `PACKET_HEADER_SIZE` (32) bytes in network byte order, written field by field with `packet_header_encode ()` and read with `packet_header_decode ()`, it used to be sent as it is in memory (40 bytes in LP64, in the order of the host); a header with another `PACKET_HEADER_FORMAT`, unknown flags or reserved bytes that are not zero is a bad packet that closes the connection (a datagram is dropped), and the cerver answers it with an error that says the format it expects
- Changed fields (ABI): `PacketHeader` (`packet_size` is `u64`, `sock_fd` is now the `u32` `route_id`, new `flags`); `Packet` (new `encoded_header`, that a request packet sends: it is encoded again from `header` when it is sent); `ReceiveHandle` (`header` is the bytes of a split header)
- `sizeof (PacketHeader)` is not the size of the header in the wire anymore, `PACKET_HEADER_SIZE` is
- A service answers a request of a load balancer with its `route_id` (`packet_set_route_id ()` sets it in a generated packet); the balancer gives each client connection a route id with a slot of its own, that does not depend on its sock fd, and a generation that changes when the connection ends, so the response for a connection that ended is discarded even when its slot or its sock fd were given to another connection; up to `BALANCER_ROUTES_MAX` (2^20) connections are routed at the same time, `balancer_connection_start ()` returns the route id and `balancer_connection_end ()` takes it
- `packet_set_header_values ()` takes a `u32 route_id` (it was `u16 sock_fd`)
- `serializer.h` is new: the schemas, `SERIALIZER_DECLARE ()` / `SERIALIZER_DEFINE ()`, `serializer_encode ()` / `serializer_decode ()`, `packet_create_serialized ()` and `packet_get_object ()`; the old `SRelativePtr`, `SArray` and `s_*` functions were removed
- The info of a cerver is a `CerverSummary` object (`SCerver`, `S_CERVER_NAME_LENGTH` and `S_CERVER_WELCOME_LENGTH` were removed), `cerver_deserialize ()` takes it
- The session token is a `SessionToken` object (`SToken` was removed), sent with its own auth request types, `AUTH_PACKET_TYPE_CLIENT_TOKEN` and `AUTH_PACKET_TYPE_ADMIN_TOKEN`; a client sets it with `connection_set_auth_token ()` (the size of the auth data no longer tells a token from credentials)
- The error packets have an `ErrorMessage` object (`SError` was removed), its `timestamp` is an `i64` of seconds
- `FileHeader` is an object of its schema: `len` is `u64`, `file_header_get ()` takes the packet, a filename that does not fit in the header is not sent (it was cut), and the callbacks of the file uploads take a `struct FileHeader *` (it was `struct _FileHeader *`)
- New: `cerver_set_auth_schema ()`, the credentials are decoded and validated with it and the authenticate method gets the object; `connection_set_auth_object ()` sends them; the credentials as bytes still work without a schema
- New fields (ABI): `Cerver` (`auth_schema`), `Connection` (`auth_serialized`, `auth_token`, `route_id`), `BalancerRoute` (`generation`, `next_free`), `Balancer` (`routes_used`, `free_route`; `routes_size` is `u32`)
- An auth packet in an authenticated connection is answered with an error
- A connection that no handler could take is dropped and its client is removed from the cerver; the failed auth events of a connection that reached its max auth tries do not have the connection (it was deleted)
- Renamed field: `Cerver` (`isRunning` is now `running`); it is still read with `cerver_is_running ()`

## 1.8b-6 (from 1.8b-5)

The changes were made first in `http` (2.0b-64) and were brought back here.

- New field (ABI): `Socket` (`close_mutex`); the fd of a connection is closed with `socket_close ()`, replaced with `socket_replace ()` and shut down from other threads with `socket_shutdown ()`, all with that mutex, so a shutdown never reaches an fd that was closed and given to another connection; `socket_close ()` shuts the fd down and waits for a send of another thread (the write mutex) before it closes it, so it must not be called with the write mutex
- The check of the inactive clients shuts their sockets down after it releases the clients lock, with a reference to each socket
- `connection_connect ()` gives a connection without its mutex or its condition the ones that it has embedded, so its backoff can always be interrupted: the `sleep ()` of a connection without synchronization was removed
- A client connection whose connect failed, or that never connected, closes its socket: the failed connect closes it and `client_connection_end ()` closes it too (before, the fd stayed open after the teardown of the client)
- `worker_delete ()` is public
- `test/performance.sh` is now `test/allocations.sh`, that also counts the allocations per packet of a handler with its own queue
- The examples stop their cerver in the signal handler and release it after `cerver_start ()` returns, their event actions release their data, and the target of the balancer and service examples is `services` (it was `load`)

## 1.8b-5 (from 1.8b-4)

- New fields (ABI): `Connection` (`connect_timeout`), `Cerver` (`handlers_alive_cond`), `Worker` (`joinable`, `idle_since`, `owns_queue`, `state_changed`); `Pool` and `JobQueue` changed completely
- `Pool` is a stack on an array with its own mutex, without the `dlist`: the last element that was pushed is the first one that `pool_pop ()` takes (it was the first one pushed), and `pool_set_max_elements ()` limits it (an element pushed to a full pool is destroyed)
- `JobQueue` keeps its jobs in a ring per priority (`JOB_QUEUE_DEFAULT_PRIORITIES`, the default one in the middle), with one mutex and conditions: `queue`, `rwmutex` and the `bsem` `has_jobs` were removed; a thread waits with `job_queue_pull_timeout ()`, `job_queue_pull_interruptible ()` or `job_queue_wait ()`, and is woken with `job_queue_signal ()`
- A lower priority job is taken after `JOB_QUEUE_DEFAULT_STARVATION_LIMIT` jobs were taken ahead of it (`job_queue_set_starvation_limit ()`)
- The handlers take their jobs from the pool of their queue (`job_get ()` / `job_return ()`), a job of a handler queue must not be released with `job_delete ()`
- `cerver_get_n_handlers_working ()` and `admin_cerver_get_n_handlers_working ()` read an atomic counter, the handlers count themselves without the handlers lock
- `thpool.h` no longer includes `jobs.h`
- Workers have joinable threads: `worker_end ()` waits for the job that is running and joins the thread, `worker_delete ()` ends a running worker, `WORKER_SLEEP_TIME` was removed and `worker_stop ()` / `worker_end ()` wait in a condition instead of polling every 100 ms; `worker_get_state ()` is public
- A client connection tries every address that its host resolves to, alternating the families and starting with the preferred one (`use_ipv6`), each with a non blocking connect of up to `CONNECTION_DEFAULT_CONNECT_TIMEOUT` ms (`connection_set_connect_timeout ()`); `use_ipv6` stays as the preference, it is no longer replaced by the family of the resolved address
- The reconnection resolves the host again and tries each address, it used to connect again to the first address resolved when the connection was created
- `network_parse_address ()` takes a zone in a link local IPv6 address (`fe80::1%eth0` or `%2`), and a zone in any other address is not valid
- `sock_ip_to_string_actual ()` writes the zone of an address with a scope id, its buffer must be of `NETWORK_ADDRESS_STRING_SIZE` bytes (it was `INET6_ADDRSTRLEN`); `CERVER_BIND_ADDRESS_SIZE` and `CERVER_UDP_PEER_KEY_SIZE` grew with it
- `sock_ip_equal ()` takes an IPv4 mapped address (`::ffff:a.b.c.d`) as equal to the IPv4 and does not compare the flow info
- The bind address decides the family of the cerver's socket, even if `cerver_set_network_values ()` was called after `cerver_set_bind_address ()`
- The ready log of a cerver has its address: "Cerver <name> is ready in <address> port <port>!"
- `cerver_log_end ()` joins the thread that syncs the log file before it closes the file

## 1.8b-4 (from 1.8b-3)

- New fields (ABI): `Packet` (`release`, `release_args`), `Connection` (`shut_down`, `datagram_token`, `datagram_token_set`) and `Cerver` (`udp`, `udp_peer_timeout`, `udp_max_peers`, `udp_peers_count`)
- `packet_delete ()` calls the `release` of the packet before it releases it, a packet that is filled by hand must have it as NULL
- `MAX_UDP_PACKET_SIZE` is 65507 (the payload of an IPv4 UDP datagram), it was 65515: it is the default max received packet size of a cerver and of a client, so a TCP packet of 65508 to 65515 bytes is now too big by default
- `PROTOCOL_UDP` works: a cerver receives datagrams of a single packet each, one with another size is a bad packet, and `packet_send ()` sends a packet in a single datagram and fails when it does not fit
- An UDP cerver with authentication: a client sends its auth packet when it connects (the cerver does not ask for it), its success has the datagram token (after the session token with sessions), and every datagram after it carries the token after its packet, in both ways; the token stops a forged address but not someone who sees the traffic
- An UDP cerver does not take admins: `cerver_start ()` fails when it has one, and an admin auth packet is a bad packet
- An UDP cerver only sends its info to a peer that asks for it, and only answers a peer that did not authenticate up to `CERVER_UDP_AMPLIFICATION_FACTOR` times the bytes that it sent
- The request (files) and game packets are bad packets in UDP: they need the socket of a connection, a peer does not have one
- The auth packet of a cerver is sent by a TCP client when it gets the cerver info, an UDP client already sent it when it connected
- The on hold poll thread only runs in a TCP cerver
- An auth packet with a token of `sizeof (SToken)` bytes without its NUL is taken as credentials, it was read past the packet

## 1.8b-3 (from 1.8b-2)

- New fields (ABI): `Handler` (`joinable`), `Client` (`session_lock`, `teardown_requested`, `event_threads`, the storages of its stats, file stats and lock, `recycle_next`), `ClientStats` (the storages of its packets per type) and `Cerver` (`connection_threads`, `event_threads`)
- The stats, the file stats and the lock of a client live inside it: they must not be freed nor replaced
- Clients are recycled like connections: a pointer to a client is never valid after it was deleted
- `client->session_id` is set and read with the client's session lock: read it with `client_get_session_id ()`, not directly from another thread
- The handlers threads are joinable and the teardowns join them: a handler that never returns from its method blocks the teardown, it used to be polled every second forever
- The cerver and client teardowns wait for the event and error actions that run in their own threads (`create_thread`), and the cerver drain also waits for its detachable connection threads
- A drain that times out waits `CERVER_DRAIN_GRACE_TIMEOUT` more seconds before giving up
- The connect backoff of a connection stops when its client is torn down or the connection is ended, `connection_connect ()` returns 1 instead of waiting it
- A `FileHeader` of a packet is used only if its filename is a single NUL terminated name (no `/`, `.` or `..`): any other gets the "Missing or invalid file header" error
- The packets that are not taken by a handler are released: APP, APP_ERROR and CUSTOM without a handler or with a full queue, NONE and CERVER in a cerver, NONE in a client, and GAME after its handler
- `client_connection_get_next_packet ()` accepts packets up to the client's max received packet size, not `MAX_UDP_PACKET_SIZE`, and a packet with an invalid size closes the connection
- A cerver info packet smaller than `SCerver` is ignored, and `cerver_deserialize ()` takes a `const SCerver *`

## 1.8b-2 (from 1.8b-1)

- New fields (ABI): `Cerver` (`bind_address`, `ipv6_only`), `Connection` (`send_timeout`, the storages of its stats and synchronization values, `recycle_next`), `ConnectionStats` (the storages of its packets per type), `Socket` (`recycle_next`), `CerverReceive` (`recycle_next`), `Thpool` (`stats`) and `ThpoolJob` (`queued`)
- The stats, the state mutex, the cond and the mutex of a connection live inside it: they must not be freed nor replaced
- Connections, sockets and receives are recycled: a pointer to one of them is never valid after it was deleted, even if it still points to readable memory
- Every send uses `MSG_NOSIGNAL`: a closed peer returns `EPIPE` instead of raising `SIGPIPE`
- A send to a full non blocking socket waits up to the connection's send timeout (`CERVER_DEFAULT_SEND_TIMEOUT`) instead of failing with `EAGAIN`
- `packet_send_split_tcp` fails when the data was not sent completely, it used to succeed after sending the header
- `packet_send_to_socket` sets `total_sent` to every byte that was sent, it used to set only the bytes of the last `send ()`
- `file_send` and `file_send_by_fd` return -1 when the file was not sent completely
- `sock_ip_to_string_actual` and `sock_ip_to_string` write an IPv4 mapped address (`::ffff:a.b.c.d`) as `a.b.c.d`, so a connection's `ip` is the IPv4 of an IPv4 client of a dual stack cerver
- A client connection resolves its ip or host with `getaddrinfo ()` and the family of the socket is the one of the resolved address; an ip that does not resolve fails instead of connecting to `in6addr_any`
- An IPv6 cerver always sets `IPV6_V6ONLY`, by default to `false` (dual stack), instead of depending on the `net.ipv6.bindv6only` sysctl

## 1.8b-1 (from 1.7)

- `PacketHeader` has a `version` (40 bytes in LP64), the version is no longer sent in the data: a 1.8 cerver does not talk with a 1.7 client, service or balancer
- `cerver_sockets_pool_push` / `_pop` were removed, `cerver_set_sockets_pool_init` does nothing
- `ELEM_AT` is now `ARRAY_ELEM_AT`
- `thread_create_detachable` returns `unsigned int`
- `thpool_add_work` fails with a full queue, `thpool_is_full` means a full queue, the `Thpool` structure changed
- `sock_set_reusable` no longer sets `SO_REUSEPORT` (`sock_set_reusable_port`)
- `receive_handle_reset` was removed
- New fields (ABI): `Cerver`, `Client`, `Connection`, `Socket` and `ScoreBoard`
