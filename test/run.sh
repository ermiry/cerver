#!/bin/bash

RUNNER=${RUNNER:-}
BACKENDS=(${BACKENDS:-uring epoll})

# 0 for an OpenSSL without QUIC, whose tests are not run then
export CERVER_TEST_QUIC=${CERVER_TEST_QUIC:-1}

if [ -n "$RUNNER" ]; then
	export TEST_TIME_SCALE=${TEST_TIME_SCALE:-4}
fi

run () {
	$RUNNER "$@" || { echo "$1 failed"; exit 1; }
}

run_backends () {
	for backend in "${BACKENDS[@]}"; do
		CERVER_TEST_BACKEND=$backend run "$@"
	done
}

run ./test/bin/types

run ./test/bin/cerver/test

run ./test/bin/cerver/core

run ./test/bin/cerver/listeners

run ./test/bin/cerver/lobby

run ./test/bin/cerver/peers

run ./test/bin/cerver/references

run ./test/bin/cerver/events
run ./test/bin/cerver/stream

run ./test/bin/client/test

run ./test/bin/client/lifecycle

run ./test/bin/client/features

run ./test/bin/client/files

run ./test/bin/connection

run ./test/bin/load

run ./test/bin/collections --quiet

run ./test/bin/files

run ./test/bin/game

run ./test/bin/handler

run ./test/bin/network

run ./test/bin/packets

run ./test/bin/system

run ./test/bin/threads

run ./test/bin/utils

run ./test/bin/crypto

run ./test/bin/events

run ./test/bin/tls

run ./test/bin/quic

run_backends ./test/bin/http3

if [ -z "$RUNNER" ] && [ -x ./test/bin/faults ]; then
	run_backends ./test/bin/faults
fi

run_backends ./test/bin/http

run_backends ./test/bin/http2

run_backends ./test/bin/websockets

run ./test/bin/compression

run ./test/bin/json

run ./test/bin/jwt

run ./test/bin/version
