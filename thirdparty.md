# Third-party code

The code of other projects that cerver includes, with its license.

| Code | Files | Version | License | Changes |
|---|---|---|---|---|
| [C-Thread-Pool](https://github.com/Pithikos/C-Thread-Pool) | `src/cerver/threads/bsem.c`, `include/cerver/threads/bsem.h` | Imported in 2019 | MIT, Copyright (c) 2016 Johan Hanssen Seferidis | The binary semaphore of its thread pool, with the names and the style of cerver. The thread pool of cerver (`threads/thpool.c`) started from the one of this project in 2019 and was rewritten since: only some of its names are left |
| [zlib](https://zlib.net) | `src/cerver/compression/deflate.c`, `src/cerver/compression/match.c`, `src/cerver/compression/block.c`, `src/cerver/compression/huffman.c`, `src/cerver/compression/inflate.c`, `src/cerver/compression/internal.h` | 1.x, written from memory of its methods and not from a version of its files | zlib license, Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler; `contrib/puff/puff.c`, Copyright (C) 2002-2013 Mark Adler, with the same terms | No file and no line of zlib: the compression of cerver (3.0b-18) was written from RFC 1951 and RFC 1952, with the names and the style of cerver. It follows numbers and methods of zlib, written again. From its `deflate.c`: the four values of each level (`configuration_table`: good length, max lazy, nice length and max chain, in `deflate_levels`); the window of twice its size that slides with the tables of the last position of each hash and of the position before each one, with the position 0 as none (`fill_window ()`, `slide_hash ()`); the bytes that a position wants ahead (`MIN_LOOKAHEAD`) and the longest distance that follows from them; the search along the chain of a hash, that is cut to a quarter after a good match (`longest_match ()`, in `match.c`); the match of a position that waits for the one of the next (`deflate_slow ()`: the match that is available, and the length and the start of the one before); the distance over which a match of three bytes is dropped (`TOO_FAR`, 4096); and how the memory level sizes the hash and the symbols of a block. From its `trees.c`: a block is written as the cheapest of its three forms (in `block.c`), and the lengths of a code that pass the limit are moved as `gen_bitlen ()` does (in `huffman.c`). From `contrib/puff/puff.c`: the count of the codes of each length with what is left of the code, the symbols in the order of their lengths (`construct ()`), and the reading of a code bit by bit with those counts (`decode ()`), in `inflate.c` |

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

The zlib license asks that the origin of what comes from it is not misrepresented. Its notice, that `puff.c` shares
with its own copyright (Copyright (C) 2002-2013 Mark Adler):

```
Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.
2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.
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

The Zstandard of cerver (`cerver/compression/zstd/`) is written from RFC 8878 and RFC 9659. The tables of its codes and
the constants of its checksum are the ones that the format defines; the official library is not part of cerver.
