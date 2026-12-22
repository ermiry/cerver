#!/bin/bash

set -e

SOURCE=benchmarks/competitors
OUTPUT=$SOURCE/bin

FLAGS="-O3 -march=native -D _GNU_SOURCE"
CERVER="-I ./include -Wl,-rpath=/opt/cerver/bin -L ./bin -l cerver"

rm -rf "$OUTPUT"
mkdir -p "$OUTPUT"

gcc $FLAGS -c $SOURCE/measure.c -o $OUTPUT/measure.o
gcc $FLAGS -c $SOURCE/json/driver.c -o $OUTPUT/json.o
gcc $FLAGS -c $SOURCE/jwt/driver.c -o $OUTPUT/jwt.o
gcc $FLAGS -c $SOURCE/parser/driver.c -o $OUTPUT/parser.o

gcc $FLAGS $SOURCE/json/cerver.c $OUTPUT/json.o $OUTPUT/measure.o -o $OUTPUT/json-cerver $CERVER

gcc $FLAGS -I "$COMPETITORS/jansson/include" $SOURCE/json/jansson.c $OUTPUT/json.o $OUTPUT/measure.o \
	-o $OUTPUT/json-jansson -L "$COMPETITORS/jansson/lib" -l:libjansson.a

gcc $FLAGS -I "$COMPETITORS/yyjson/src" $SOURCE/json/yyjson.c "$COMPETITORS/yyjson/src/yyjson.c" \
	$OUTPUT/json.o $OUTPUT/measure.o -o $OUTPUT/json-yyjson

g++ $FLAGS -std=c++17 -I "$COMPETITORS/simdjson/singleheader" $SOURCE/json/simdjson.cpp \
	"$COMPETITORS/simdjson/singleheader/simdjson.cpp" $OUTPUT/json.o $OUTPUT/measure.o -o $OUTPUT/json-simdjson

g++ $FLAGS -std=c++17 -I "$COMPETITORS/rapidjson/include" $SOURCE/json/rapidjson.cpp \
	$OUTPUT/json.o $OUTPUT/measure.o -o $OUTPUT/json-rapidjson

gcc $FLAGS $SOURCE/jwt/cerver.c $OUTPUT/jwt.o $OUTPUT/measure.o -o $OUTPUT/jwt-cerver $CERVER

gcc $FLAGS -I "$COMPETITORS/libjwt/include" $SOURCE/jwt/libjwt.c $OUTPUT/jwt.o $OUTPUT/measure.o \
	-o $OUTPUT/jwt-libjwt -L "$COMPETITORS/libjwt/lib" -l:libjwt.a -L "$COMPETITORS/jansson/lib" -l:libjansson.a -l crypto

gcc $FLAGS -I "$COMPETITORS/l8w8jwt/include" $SOURCE/jwt/l8w8jwt.c $OUTPUT/jwt.o $OUTPUT/measure.o \
	-o $OUTPUT/jwt-l8w8jwt "$COMPETITORS/l8w8jwt-build/libl8w8jwt.a" \
	"$COMPETITORS/l8w8jwt-build/mbedtls/library/libmbedx509.a" "$COMPETITORS/l8w8jwt-build/mbedtls/library/libmbedcrypto.a"

g++ $FLAGS -std=c++17 -I "$COMPETITORS/jwt-cpp/include" $SOURCE/jwt/jwtcpp.cpp $OUTPUT/jwt.o $OUTPUT/measure.o \
	-o $OUTPUT/jwt-jwtcpp -l crypto

gcc $FLAGS $SOURCE/parser/cerver.c $OUTPUT/parser.o $OUTPUT/measure.o -o $OUTPUT/parser-cerver $CERVER

gcc $FLAGS -I "$COMPETITORS/llhttp/include" $SOURCE/parser/llhttp.c "$COMPETITORS"/llhttp/src/*.c \
	$OUTPUT/parser.o $OUTPUT/measure.o -o $OUTPUT/parser-llhttp

gcc $FLAGS -I "$COMPETITORS/picohttpparser" $SOURCE/parser/picohttpparser.c "$COMPETITORS/picohttpparser/picohttpparser.c" \
	$OUTPUT/parser.o $OUTPUT/measure.o -o $OUTPUT/parser-picohttpparser

gcc $FLAGS -I "$COMPETITORS/http-parser" $SOURCE/parser/joyent.c "$COMPETITORS/http-parser/http_parser.c" \
	$OUTPUT/parser.o $OUTPUT/measure.o -o $OUTPUT/parser-joyent

gcc $FLAGS -c $SOURCE/multipart/driver.c -o $OUTPUT/multipart.o

gcc $FLAGS $SOURCE/multipart/cerver.c $OUTPUT/multipart.o $OUTPUT/measure.o -o $OUTPUT/multipart-cerver $CERVER

gcc $FLAGS -I "$COMPETITORS/multipart" $SOURCE/multipart/legacy.c "$COMPETITORS/multipart/multipart_parser.c" \
	$OUTPUT/multipart.o $OUTPUT/measure.o -o $OUTPUT/multipart-legacy

gcc $FLAGS -c $SOURCE/base64/driver.c -o $OUTPUT/base64.o

gcc $FLAGS $SOURCE/base64/cerver.c $OUTPUT/base64.o $OUTPUT/measure.o -o $OUTPUT/base64-cerver $CERVER

gcc $FLAGS -D BASE64_CERVER_SCALAR $SOURCE/base64/cerver.c $OUTPUT/base64.o $OUTPUT/measure.o \
	-o $OUTPUT/base64-cerver-scalar $CERVER

gcc $FLAGS -I "$COMPETITORS/legacy/include" -I ./include $SOURCE/base64/legacy.c \
	"$COMPETITORS/legacy/src/cerver/utils/base64.c" $OUTPUT/base64.o $OUTPUT/measure.o -o $OUTPUT/base64-legacy

gcc $FLAGS $SOURCE/base64/openssl.c $OUTPUT/base64.o $OUTPUT/measure.o -o $OUTPUT/base64-openssl -l crypto

gcc $FLAGS -I "$COMPETITORS/aklomp/include" $SOURCE/base64/aklomp.c $OUTPUT/base64.o $OUTPUT/measure.o \
	-o $OUTPUT/base64-aklomp -L "$COMPETITORS/aklomp/lib" -l:libbase64.a

g++ $FLAGS -std=c++17 -I "$COMPETITORS/simdutf/include" $SOURCE/base64/simdutf.cpp $OUTPUT/base64.o $OUTPUT/measure.o \
	-o $OUTPUT/base64-simdutf -L "$COMPETITORS/simdutf/lib" -l:libsimdutf.a

gcc $FLAGS -c $SOURCE/hash/driver.c -o $OUTPUT/hash.o

gcc $FLAGS $SOURCE/hash/cerver.c $OUTPUT/hash.o $OUTPUT/measure.o -o $OUTPUT/hash-cerver $CERVER

gcc $FLAGS -D HASH_CERVER_SCALAR $SOURCE/hash/cerver.c $OUTPUT/hash.o $OUTPUT/measure.o \
	-o $OUTPUT/hash-cerver-scalar $CERVER

gcc $FLAGS -I "$COMPETITORS/legacy/include" -I ./include $SOURCE/hash/legacy.c \
	"$COMPETITORS/legacy/src/cerver/utils/sha256.c" $OUTPUT/hash.o $OUTPUT/measure.o -o $OUTPUT/hash-legacy

gcc $FLAGS $SOURCE/hash/openssl.c $OUTPUT/hash.o $OUTPUT/measure.o -o $OUTPUT/hash-openssl -l crypto
