# Third-party code

The code of other projects that cerver includes, with its license.

| Code | Files | Version | License | Changes |
|---|---|---|---|---|
| [C-Thread-Pool](https://github.com/Pithikos/C-Thread-Pool) | `src/cerver/threads/bsem.c`, `include/cerver/threads/bsem.h` | Imported in 2019 | MIT, Copyright (c) 2016 Johan Hanssen Seferidis | The binary semaphore of its thread pool, with the names and the style of cerver. The thread pool of cerver (`threads/thpool.c`) started from the one of this project in 2019 and was rewritten since: only some of its names are left |

The MIT license asks that its copyright and permission notice is kept with the code. The header of the files of
C-Thread-Pool was removed in 2020, so its notice is kept here:

```
The MIT License (MIT)

Copyright (c) 2016 Johan Hanssen Seferidis

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

An origin review of `threads/` and of `collections/avl.c` and `collections/htab.c` was made for the 3.0b-17, with the
history of the repository. The origin of `collections/avl.c` and of the `collections/htab.c` of 2019 could not be
determined: they came complete in one commit, without the header of an author, and they do not match the projects
that they were compared with; the hash table was rewritten since, the tree keeps a part of its first code. The review
of the rest of the tree is pending before the phase L6 of `roadmap.md` is closed.

What cerver included, and what replaced it:

| Code | Until | License | Replaced by |
|---|---|---|---|
| http_parser of Joyent | 2.1b-7 | MIT | llhttp, in the 2.1b-8 |
| [Jansson](https://github.com/akheron/jansson) 2.13 | 3.0b-5 | MIT | The JSON of cerver, `cerver/json/` (3.0b-6 and 3.0b-7) |
| The JWT that came from [libjwt](https://github.com/benmcollins/libjwt) 1.12 | 3.0b-7 | MPL 2.0 | The JWT of cerver, `cerver/jwt/` (3.0b-8), written from RFC 7515, 7517, 7518, 7519 and 8037 |
| llhttp 9.4.3 and multipart-parser-c | 3.0b-8 | MIT | The parsers of cerver, `cerver/http/parser/` (3.0b-9) |
| [sha-2](https://github.com/amosnier/sha-2), `utils/sha256.c` | 3.0b-16 | Unlicense or Zero Clause BSD | The SHA-256 of cerver, `cerver/crypto/` (3.0b-17), written from FIPS 180-4 |
| [fastbase64](https://github.com/lemire/fastbase64), `utils/base64.c` | 3.0b-16 | BSD 2-Clause | The base64 of cerver, `cerver/utils/base64.c` (3.0b-17), written from RFC 4648 |

None of the files of these six is in cerver. The conformance of HTTP, the differential fuzzers and the benchmarks
download some of them (`Dockerfile.conformance`, `Dockerfile.fuzz`, `Dockerfile.competitors`) to compare with them:
they are not part of cerver.

The vectors of the base64 of cerver follow a published technique, not the code of a project: Wojciech Muła and Daniel
Lemire, "Faster Base64 Encoding and Decoding using AVX2 Instructions", ACM Transactions on the Web 12 (3), 2018.
