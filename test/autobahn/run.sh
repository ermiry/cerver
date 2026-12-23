#!/bin/bash

DOCKER=${DOCKER:-docker}
SANITIZER=${SANITIZER:-}
BUILD=${BUILD:-1}
AUTOBAHN=${AUTOBAHN:-crossbario/autobahn-testsuite:25.10.1}
PYTHON_IMAGE=${PYTHON_IMAGE:-gcc:16.2}
REPORTS=${REPORTS:-autobahn-reports}
MODES=(${MODES:-server client})
HANDLER=${HANDLER:-threads}
SCHEME=${SCHEME:-ws}
TRANSPORT=${TRANSPORT:-http1}
NETWORK=${NETWORK:-cerver-autobahn}
WAIT_SECONDS=${WAIT_SECONDS:-60}
CERTIFICATES=${CERTIFICATES:-autobahn-certificates}

AUTOBAHN_PORT=9001
RELAY_PORT=9002
SERVER=cerver-autobahn-server
FUZZER=cerver-autobahn-fuzzer
RELAY=cerver-autobahn-relay

TAG=test
if [ -n "$SANITIZER" ]; then
	TAG="$TAG-$(echo "$SANITIZER" | tr ',' '-')"
fi

IMAGE=${IMAGE:-ermiry/cerver:$TAG}

SUFFIX=""
SERVER_TLS=()
CLIENT_TLS=()
CERTIFICATES_VOLUME=()
if [ "$SCHEME" = "wss" ]; then
	SUFFIX="-wss"
	CERTIFICATES_VOLUME=(-v "$(pwd)/$CERTIFICATES:/certificates:ro")
	SERVER_TLS=(-e TLS_CERTIFICATE=/certificates/server.pem -e TLS_KEY=/certificates/server.key)
	CLIENT_TLS=(-e TLS_AUTHORITY=/certificates/authority.pem)
fi

SERVER_HTTP2=()
if [ "$TRANSPORT" = "h2" ]; then
	if [ "$SCHEME" != "ws" ] || [ "${MODES[*]}" != "server" ]; then
		echo "TRANSPORT=h2 only runs the server over ws: MODES=server SCHEME=ws"
		exit 1
	fi

	SUFFIX="-h2"
	SERVER_HTTP2=(-e CERVER_TEST_HTTP2=1)
fi

if [ "$BUILD" -ne 0 ]; then
	echo "Building $IMAGE..."
	$DOCKER build -t "$IMAGE" --build-arg SANITIZER="$SANITIZER" -f Dockerfile.test . || exit 1
fi

RUN_FLAGS=(
	--network "$NETWORK"
	--security-opt seccomp=unconfined
	-e ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=0}"
	-e UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"
	-e TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=1:second_deadlock_stack=1}"
)

cleanup () {
	$DOCKER rm -f "$SERVER" "$FUZZER" "$RELAY" > /dev/null 2>&1
	$DOCKER network rm "$NETWORK" > /dev/null 2>&1
}

certificates_create () {
	rm -rf "$CERTIFICATES"
	mkdir -p "$CERTIFICATES" || return 1

	$DOCKER run --rm -v "$(pwd)/$CERTIFICATES:/certificates" "$IMAGE" \
		bash test/tls/certificates.sh /certificates cerver autobahn localhost 127.0.0.1
}

wait_listening () {
	local container=$1 port=${2:-$AUTOBAHN_PORT}
	local port_hex
	port_hex=$(printf '%04X' "$port")
	for _ in $(seq 1 "$WAIT_SECONDS"); do
		if $DOCKER exec "$container" grep -q ":$port_hex 00000000:0000 0A" /proc/net/tcp 2> /dev/null; then
			return 0
		fi
		sleep 1
	done
	echo "$container never listened"
	return 1
}

fuzzer_report () {
	echo "wstest: $($DOCKER inspect --format 'exit {{.State.ExitCode}} - out of memory {{.State.OOMKilled}} - running {{.State.Running}} {{.State.Error}}' "$FUZZER" 2>&1)"
	free -m 2> /dev/null
	(sudo -n dmesg 2> /dev/null || dmesg 2> /dev/null) | grep -i "out of memory\|killed process\|oom-kill" | tail -n 8
}

# the fuzzer only speaks HTTP/1.1: a relay opens each one of its WebSockets over a stream of HTTP/2 and copies their bytes
relay_start () {
	$DOCKER run -d --name "$RELAY" --network "$NETWORK" --network-alias relay \
		-v "$(pwd)/test/autobahn:/config:ro" \
		"$IMAGE" python3 /config/relay.py --listen "$RELAY_PORT" --host cerver --port "$AUTOBAHN_PORT" > /dev/null || return 1

	wait_listening "$RELAY" "$RELAY_PORT" || { $DOCKER logs "$RELAY" | tail -n 64; return 1; }
}

relay_stop () {
	$DOCKER logs "$RELAY" > "$REPORTS/server-relay.log" 2>&1
	$DOCKER rm -f "$RELAY" > /dev/null
}

run_server () {
	echo "Autobahn fuzzingclient against the server of cerver with $HANDLER ($SCHEME, $TRANSPORT)..."

	$DOCKER run -d --name "$SERVER" --network-alias cerver "${RUN_FLAGS[@]}" "${CERTIFICATES_VOLUME[@]}" \
		-e CERVER_TEST_ADDRESS=0.0.0.0 -e CERVER_TEST_HANDLER="$HANDLER" "${SERVER_TLS[@]}" "${SERVER_HTTP2[@]}" -w /opt/cerver/test/web \
		"$IMAGE" ../bin/web/autobahn > /dev/null || return 1

	wait_listening "$SERVER" || { $DOCKER logs "$SERVER" | tail -n 64; return 1; }

	if [ "$TRANSPORT" = "h2" ]; then
		relay_start || return 1
	fi

	$DOCKER run --name "$FUZZER" --platform linux/amd64 --network "$NETWORK" \
		-v "$(pwd)/test/autobahn:/config" -v "$(pwd)/$REPORTS:/reports" \
		"$AUTOBAHN" wstest -m fuzzingclient -s "/config/fuzzingclient$SUFFIX.json" > "$REPORTS/server.log" 2>&1
	local result=$?

	if [ "$result" -ne 0 ]; then
		fuzzer_report
	fi

	$DOCKER rm -f "$FUZZER" > /dev/null

	if [ "$TRANSPORT" = "h2" ]; then
		relay_stop
	fi

	$DOCKER stop -t 30 "$SERVER" > /dev/null
	local status
	status=$($DOCKER wait "$SERVER")
	$DOCKER logs "$SERVER" > "$REPORTS/server-cerver.log" 2>&1
	$DOCKER rm "$SERVER" > /dev/null

	if [ "$result" -ne 0 ] || [ "$status" -ne 0 ]; then
		echo "the server failed: wstest $result, cerver $status"
		tail -n 64 "$REPORTS/server-cerver.log"
		return 1
	fi
}

run_client () {
	echo "Autobahn fuzzingserver against the client of cerver ($SCHEME)..."

	$DOCKER run -d --name "$FUZZER" --platform linux/amd64 --network "$NETWORK" --network-alias autobahn \
		-v "$(pwd)/test/autobahn:/config" -v "$(pwd)/$REPORTS:/reports" "${CERTIFICATES_VOLUME[@]}" \
		"$AUTOBAHN" wstest -m fuzzingserver -s "/config/fuzzingserver$SUFFIX.json" > /dev/null || return 1

	wait_listening "$FUZZER" || { $DOCKER logs "$FUZZER" | tail -n 64; return 1; }

	$DOCKER run --rm "${RUN_FLAGS[@]}" "${CERTIFICATES_VOLUME[@]}" "${CLIENT_TLS[@]}" \
		-e AUTOBAHN_URL="$SCHEME://autobahn:$AUTOBAHN_PORT" \
		"$IMAGE" ./test/bin/client/web/autobahn > "$REPORTS/client-cerver.log" 2>&1
	local result=$?

	$DOCKER logs "$FUZZER" > "$REPORTS/client.log" 2>&1

	if [ "$result" -ne 0 ]; then
		fuzzer_report
	fi

	$DOCKER rm -f "$FUZZER" > /dev/null

	if [ "$result" -ne 0 ]; then
		echo "the client failed: $result"
		tail -n 64 "$REPORTS/client-cerver.log"
		return 1
	fi
}

cleanup
rm -rf "$REPORTS"
mkdir -p "$REPORTS"
chmod 777 "$REPORTS"

if [ "$SCHEME" = "wss" ]; then
	certificates_create || { echo "the certificates could not be made"; exit 1; }
fi

$DOCKER network create "$NETWORK" > /dev/null || exit 1

FAILED=()
INDEXES=()
for mode in "${MODES[@]}"; do
	if "run_$mode"; then
		INDEXES+=("$REPORTS/$mode/index.json")
	else
		FAILED+=("$mode")
	fi
done

cleanup
rm -rf "$CERTIFICATES"

if [ ${#INDEXES[@]} -gt 0 ]; then
	if ! $DOCKER run --rm -v "$(pwd):/src" -w /src "$PYTHON_IMAGE" python3 test/autobahn/check.py "${INDEXES[@]}"; then
		FAILED+=("reports")
	fi
fi

if [ ${#FAILED[@]} -gt 0 ]; then
	echo "autobahn failed: ${FAILED[*]}"
	exit 1
fi

echo "autobahn passed"
