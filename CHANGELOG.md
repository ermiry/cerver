Cerver 2.0.8 fixes the stop of a web cerver whose clients do not read, and the responses with a status that does not have a body. The code of an application does not change, and it does not need to be built again.

## Fixed
- A web cerver that ends does not wait for the responses that its clients are not reading: they are cancelled when its drain times out
- A response with a status 1xx, 204 or 304 is sent without its body, also with a file or a stream, and it logs a warning
- A response with a status 1xx or 204 is sent without `Content-Length` and without `Transfer-Encoding`

## To update from the 2.0.7
- Use another status in the handlers that send a body with a 1xx, a 204 or a 304
- Every change is in `incompatibilities.md`
