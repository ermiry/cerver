#!/bin/bash

RUNNER=${RUNNER:-}

if [ -n "$RUNNER" ]; then
	export TEST_TIME_SCALE=${TEST_TIME_SCALE:-4}

	# valgrind does not let a program pass its soft limit of open files, and the deferred responses need more than 1024
	[ "$(ulimit -Sn)" = "unlimited" ] || [ "$(ulimit -Sn)" -ge 4096 ] || ulimit -Sn 4096
fi

# without it, a test that has an error of UBSan prints it and passes
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}

run () {
	$RUNNER "$@" || { echo "$1 failed"; exit 1; }
}

run_models () {
	run "$@"

	CERVER_TEST_HANDLER=events run "$@"
}

run ./test/bin/sanitizer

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

run ./test/bin/tls

run ./test/bin/utils

run ./test/bin/crypto

run ./test/bin/events

if [ -z "$RUNNER" ] && [ -x ./test/bin/faults ]; then
	run_models ./test/bin/faults
fi

run ./test/bin/http

run ./test/bin/http2

run ./test/bin/clients

run_models ./test/bin/websockets

run ./test/bin/json

run ./test/bin/jwt

run ./test/bin/version
