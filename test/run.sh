#!/bin/bash

RUNNER=${RUNNER:-}

if [ -n "$RUNNER" ]; then
	export TEST_TIME_SCALE=${TEST_TIME_SCALE:-4}
fi

run () {
	$RUNNER "$@" || { echo "$1 failed"; exit 1; }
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

run ./test/bin/http

run ./test/bin/json

run ./test/bin/jwt

# the faults binary defines the allocators: it is not built with a sanitizer and does not run under valgrind
if [ -z "$RUNNER" ] && [ -x ./test/bin/faults ]; then
	run ./test/bin/faults
fi

run ./test/bin/version
