#!/bin/bash

DOCKER=${DOCKER:-docker}
SANITIZER=${SANITIZER:-}
IMAGE=${IMAGE:-ermiry/cerver:conformance${SANITIZER:+-${SANITIZER//,/-}}}
BUILD=${BUILD:-1}
SUITE=${SUITE:-/opt/conformance/hash}

if [ ! -f /.dockerenv ]; then
	if [ "$BUILD" -ne 0 ]; then
		$DOCKER build -t "$IMAGE" -f Dockerfile.conformance --build-arg SANITIZER="$SANITIZER" . || exit 1
	fi

	exec $DOCKER run --rm ${CERVER_TEST_KERNELS_REQUIRED:+-e CERVER_TEST_KERNELS_REQUIRED} "$IMAGE" bash test/conformance/hash.sh
fi

./test/bin/conformance/hash "$SUITE" test/conformance/hash.txt
