#!/bin/bash

DOCKER=${DOCKER:-docker}
SANITIZER=${SANITIZER:-}
BUILD=${BUILD:-1}
AUTOBAHN=${AUTOBAHN:-crossbario/autobahn-testsuite:25.10.1}
PYTHON_IMAGE=${PYTHON_IMAGE:-gcc:16.2}
REPORTS=${REPORTS:-autobahn-reports}
MODES=(${MODES:-server client})
BACKEND=${BACKEND:-}
NETWORK=${NETWORK:-cerver-autobahn}
WAIT_SECONDS=${WAIT_SECONDS:-60}
CERVER_LIMITS=(${CERVER_LIMITS:-})
FUZZER_LIMITS=(${FUZZER_LIMITS:-})

# the runs of wstest against a server, suffix=cases: the first one has every case but the ones of the others
CLIENT_APART='"12.*", "13.*"'
CLIENT_PARTS=(
	'="*"'
	'-12-1="12.1.*"' '-12-2="12.2.*"' '-12-3="12.3.*"' '-12-4="12.4.*"' '-12-5="12.5.*"'
	'-13-1="13.1.*"' '-13-2="13.2.*"' '-13-3="13.3.*"' '-13-4="13.4.*"'
	'-13-5="13.5.*"' '-13-6="13.6.*"' '-13-7="13.7.*"'
)

AUTOBAHN_PORT=9001
SERVER=${SERVER:-cerver-autobahn-server}
FUZZER=${FUZZER:-cerver-autobahn-fuzzer}
BRIDGE=${BRIDGE:-cerver-autobahn-bridge}

TAG=test
if [ -n "$SANITIZER" ]; then
	TAG="$TAG-$(echo "$SANITIZER" | tr ',' '-')"
fi

IMAGE=${IMAGE:-ermiry/cerver:$TAG}

if [ "$BUILD" -ne 0 ]; then
	echo "Building $IMAGE..."
	$DOCKER build -t "$IMAGE" --build-arg SANITIZER="$SANITIZER" -f Dockerfile.test . || exit 1
fi

RUN_FLAGS=(
	"${CERVER_LIMITS[@]}"
	--network "$NETWORK"
	--security-opt seccomp=unconfined
	-e ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=0}"
	-e UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"
	-e TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=1:second_deadlock_stack=1}"
)

cleanup () {
	$DOCKER rm -f "$SERVER" "$FUZZER" "$BRIDGE" > /dev/null 2>&1
	$DOCKER network rm "$NETWORK" > /dev/null 2>&1
}

wait_listening () {
	local container=$1
	local port_hex
	port_hex=$(printf '%04X' "$AUTOBAHN_PORT")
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

# the fuzzingclient against the server of cerver: its mode (server, or secure for the one with TLS), its
# configuration, and the variables of its server
run_fuzzingclient () {
	local mode=$1 config=$2 alias=$3
	shift 3

	echo "Autobahn fuzzingclient against the $mode server of cerver with $BACKEND..."

	$DOCKER run -d --name "$SERVER" --network-alias "$alias" "${RUN_FLAGS[@]}" "$@" \
		-e CERVER_TEST_ADDRESS=0.0.0.0 -e CERVER_TEST_BACKEND="$BACKEND" \
		-w /opt/cerver/test/web \
		"$IMAGE" ../bin/web/autobahn > /dev/null || return 1

	wait_listening "$SERVER" || { $DOCKER logs "$SERVER" | tail -n 64; return 1; }

	# the compressed cases (12.x & 13.x) are the ones that take the memory of wstest: each group of them runs
	# in a wstest of its own, against the same server, with the configuration of the first one & its own cases
	local result=0 status part name cases exclude
	for part in "${CLIENT_PARTS[@]}"; do
		name=$mode${part%%=*}
		cases=${part#*=}
		exclude=""
		if [ "$cases" = '"*"' ]; then
			exclude=$CLIENT_APART
		fi

		sed -e "s#\"outdir\": \"/reports/$mode\"#\"outdir\": \"/reports/$name\"#" \
			-e "s#\"cases\": \\[\"\\*\"\\]#\"cases\": [$cases]#" \
			-e "s#\"exclude-cases\": \\[\\]#\"exclude-cases\": [$exclude]#" \
			"test/autobahn/$config" > "$REPORTS/$name.json"

		$DOCKER run --name "$FUZZER" --platform linux/amd64 "${FUZZER_LIMITS[@]}" --network "$NETWORK" \
			-v "$(pwd)/$REPORTS:/reports" \
			"$AUTOBAHN" wstest -m fuzzingclient -s "/reports/$name.json" > "$REPORTS/$name.log" 2>&1
		status=$?

		if [ "$status" -ne 0 ]; then
			fuzzer_report
			result=$status
		fi

		$DOCKER rm -f "$FUZZER" > /dev/null
	done

	$DOCKER stop -t 30 "$SERVER" > /dev/null
	status=$($DOCKER wait "$SERVER")
	$DOCKER logs "$SERVER" > "$REPORTS/$mode-cerver.log" 2>&1
	$DOCKER rm "$SERVER" > /dev/null

	if [ "$result" -ne 0 ] || [ "$status" -ne 0 ]; then
		echo "the $mode server failed: wstest $result, cerver $status"
		tail -n 64 "$REPORTS/$mode-cerver.log"
		return 1
	fi
}

run_server () {
	run_fuzzingclient server fuzzingclient.json cerver
}

# the same cases over TLS (wss): the server has the certificate of the tests, that the fuzzingclient does not check
run_secure () {
	run_fuzzingclient secure fuzzingclient-secure.json cerver -e CERVER_TEST_TLS=1
}

# the same cases over HTTP/2: the fuzzingclient connects to the bridge, that opens a stream for each connection
run_http2 () {
	$DOCKER run -d --name "$BRIDGE" --network "$NETWORK" --network-alias cerver \
		"$IMAGE" python3 test/autobahn/bridge.py --server cerver-http2 > /dev/null || return 1

	wait_listening "$BRIDGE" || { $DOCKER logs "$BRIDGE" | tail -n 64; return 1; }

	run_fuzzingclient http2 fuzzingclient-http2.json cerver-http2 -e CERVER_TEST_HTTP2=1
	local result=$?

	$DOCKER logs "$BRIDGE" > "$REPORTS/http2-bridge.log" 2>&1
	$DOCKER rm -f "$BRIDGE" > /dev/null

	return "$result"
}

run_client () {
	echo "Autobahn fuzzingserver against the client of cerver with $BACKEND..."

	$DOCKER run -d --name "$FUZZER" --platform linux/amd64 "${FUZZER_LIMITS[@]}" --network "$NETWORK" --network-alias autobahn \
		-v "$(pwd)/test/autobahn:/config" -v "$(pwd)/$REPORTS:/reports" \
		"$AUTOBAHN" wstest -m fuzzingserver -s /config/fuzzingserver.json > /dev/null || return 1

	wait_listening "$FUZZER" || { $DOCKER logs "$FUZZER" | tail -n 64; return 1; }

	$DOCKER run --rm "${RUN_FLAGS[@]}" -e AUTOBAHN_URL="ws://autobahn:$AUTOBAHN_PORT" \
		-e CERVER_TEST_BACKEND="$BACKEND" \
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

$DOCKER network create "$NETWORK" > /dev/null || exit 1

FAILED=()
INDEXES=()
for mode in "${MODES[@]}"; do
	if "run_$mode"; then
		if [ "$mode" = "client" ]; then
			INDEXES+=("$REPORTS/$mode/index.json")
		else
			INDEXES+=("$(printf "$REPORTS/$mode%s/index.json," "${CLIENT_PARTS[@]%%=*}" | sed 's/,$//')")
		fi
	else
		FAILED+=("$mode")
	fi
done

cleanup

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
