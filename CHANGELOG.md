Cerver 2.0.6 fixes the end of the streams of HTTP/1.0, of the peers of an UDP cerver and of the files whose header is not valid. The code of an application does not change, and it does not need to be built again.

## Fixed
- An HTTP/1.0 client knows that a stream was not sent completely
- The packets in the send queue of an UDP peer do not keep it after it is removed

## Files
- A files cerver ends the connection of a client after the error of a file whose header is missing or not valid: the bytes of the file are not read as packets. This error does not end the connection of a load balancer

## Third-party
- `thirdparty.md` has the text of the BSD 3-Clause license of stringencoders, and the one of the MIT license of http_parser, Jansson and multipart-parser-c. It also says where the source code of libjwt is, that is under the MPL 2.0

## To update from the 2.0.5
- A client that sent a file with a header that is not valid needs to connect again
- Every change is in `incompatibilities.md`
