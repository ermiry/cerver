Cerver 2.5 can give the send timeout again to a response while the system of its client confirms enough of it, so many large responses for slow clients are no longer cut. It does it in a cerver that turns the relief of its pools on, with `http_cerver_set_send_pressure_relief ()`: it is off by default, as in the 2.4. Until now the send timeout, 32 seconds by default, was all the time that a response had, so a large one could be cut in the middle with a clean close. It is the last version of the 2.x with new features.

## Added
- The send timeout of a response is given again each time that the system of its client confirmed at least 8 KiB per second in it, for up to 10 minutes. It works with HTTP/1.1 and HTTP/2, with threads and with event loops, with TLS, with files, and with deferred responses. Only in a cerver with the relief of the pools on
- Each piece of a stream, that already had a send timeout of its own, is given it again in the same way. A slow client of HTTP/2 can still lose a response that is sent by pieces, as What to know says
- `http_cerver_set_send_progress ()`, to turn it off, and `http_cerver_set_send_max_milliseconds ()`, to change the 10 minutes; each one with its `get`

## Changed
- The relief counts what a client already took of its response before it ends it, so one that reads by large parts keeps its thread for longer
- A cerver that stops answers the whole requests that already arrived in its idle connections. Before, some of them were closed without an answer, or got a 503
- A response does not wait for the others of its process to know how its relief is set

## What to know
- It only applies when nobody chose a send timeout. With `cerver_set_send_timeout ()` or `http_cerver_set_send_timeout_milliseconds ()` that one is still all the time of a response
- It needs the relief of the pools on, and it is off by default: without it the send timeout is as before. The relief can also end the response of a client that does read, while its pool is under pressure, so read its limits in `http_cerver_set_send_pressure_relief ()` before. One that stops has a second for each 64 KiB that it took before, two minutes at most, and can lose its response if it stops for longer. One that took nothing or almost nothing yet can lose it when it stops for around 3 seconds or more. The relief of this version was not measured in a machine without CPU left
- A slow response keeps its thread of the pool for longer. A cerver with many large responses and slow clients needs more threads, or event loops
- What is counted is what the system of the client confirmed, or the proxy that is in front of cerver, and not what its application read
- A slow client can still be ended by its send timeout, also well above that rate: systems confirm what they receive in large steps, and one that receives a lot at once, and then confirms nothing, or too little, for longer than a send timeout, looks like one that does not read. It is not rare for a client with a large buffer or window, mostly for one that limits its own speed by receiving a lot and then waiting. Many clients that read all the time at 16 KiB per second can still lose a large response, with the relief on. A longer send timeout for the cerver avoids it when it is enough for the whole response, because it is not given again
- In HTTP/2, also with the relief on, a client that fills its window at once, and opens it again after more than a send timeout, can still lose its response. One that fits in the window of the client does not wait for it to be opened again: it is 10 MiB in curl 8.5.0. When it is sent by pieces, with a thread for each connection, it is what usually happens to a client of about 160 KiB per second or less, and still happens to some at 192 and 256 KiB per second, where most of them have their whole response. With event loops, or when the response is whole, it happens less. But a client that limits its own speed to about 128 KiB per second almost always loses a response that does not fit in its window, and many do at 160; some clients whose program reads slowly also lose it at 160

## To update from the 2.4 or the 2.4.1
- Build the application again: the structures of the public headers have new fields
- To have the send timeout given again, turn the relief on. A cerver that already turned it on has all of this when it is updated. In both, without a send timeout of your own, check that nothing depended on a slow response ending after 32 seconds
- The entry of this version in `incompatibilities.md` has the details
