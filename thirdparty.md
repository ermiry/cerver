# Third-party code

The code of other projects that cerver includes, with its license. Each file keeps its copyright and permission
notice.

| Code | Files | Version | License | Changes |
|---|---|---|---|---|
| [sha-2](https://github.com/amosnier/sha-2) | `src/cerver/utils/sha256.c` | Imported in 2019 | Unlicense or Zero Clause BSD, Alain Mosnier | The SHA-256 of the session ids and of the lobbies, behind `cerver/utils/sha256.h`; the compression of each chunk in its own function, with the SHA-2 instructions of ARMv8 when the processor has them (1.9.3), cerver's own |
| [fastbase64](https://github.com/lemire/fastbase64) | `src/cerver/utils/base64.c` | Imported in 2020 | BSD 2-Clause, Copyright (c) 2015-2016, Wojciech Muła, Alfred Klomp, Daniel Lemire; the scalar code of [stringencoders](https://github.com/client9/stringencoders) (modp_b64), BSD, Copyright (c) 2005-2007, Nick Galbreath; the AVX2 code of [base64simd](https://github.com/WojciechMula/base64simd), BSD 2-Clause, Copyright (c) 2015-2018, Wojciech Muła, and of [base64](https://github.com/aklomp/base64), BSD 2-Clause, Copyright (c) 2013-2022, Alfred Klomp | The canonical base64url encode and decode of cerver (2.0b-67), the AVX2 code only compiled with `__AVX2__` |

The http_parser of Joyent (MIT), used until the 2.1b-7, was replaced by llhttp in the 2.1b-8. The copy of
[Jansson](https://github.com/akheron/jansson) 2.13 (MIT) was replaced by the JSON of cerver (`cerver/json/`, 3.0b-6
and 3.0b-7), and the JWT that came from [libjwt](https://github.com/benmcollins/libjwt) 1.12 (MPL 2.0) by the JWT of
cerver (`cerver/jwt/`, 3.0b-8), written from RFC 7515, 7517, 7518, 7519 and 8037: none of their files is in the
3.0b-8. llhttp 9.4.3 (MIT) and the copy of multipart-parser-c (MIT) were replaced in the 3.0b-9 by the parsers of
cerver, `cerver/http/parser/`; the conformance of HTTP and the differential fuzzers download them
(`Dockerfile.conformance`, `Dockerfile.fuzz`) to compare with them, they are not part of cerver.

The MIT license of each project asks that its copyright and permission notice is kept with the code. The BSD
licenses of the base64 code ask that their copyright notices, their conditions and their disclaimer are kept with
the code:

```
Copyright (c) 2005-2007, Nick Galbreath
Copyright (c) 2013-2022, Alfred Klomp
Copyright (c) 2015-2018, Wojciech Muła
Copyright (c) 2015-2016, Wojciech Muła, Alfred Klomp, Daniel Lemire
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED
TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```
