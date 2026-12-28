We recommend to update every server that gets requests from the internet. The code of an application does not change, and it does not need to be built again.

## Changed
- The query of a request, and its form, can have 4096 fields at most. A request with more is answered with a 400, and its connection is closed; in HTTP/2 only its stream ends
- `http_pairs_set_max ()` sets another limit for the whole process, and with 0 there is none
- `http_parse_query_into_pairs ()` returns `NULL` for a query with more fields than the limit
- `arena_reset ()` keeps up to a mebibyte of the chunks of an arena

## The 2.0
- Its development is in the branch `http-work`, and its releases in `http-2.0`

## To update from the 2.1
- Set a bigger limit if a query or a form of your application has more than 4096 fields
- Every change is in `incompatibilities.md`
