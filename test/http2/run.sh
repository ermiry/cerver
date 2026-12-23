#!/bin/bash

SERVER=${SERVER:-./examples/bin/web/http2}
HOST=${HOST:-127.0.0.1}
PORT=${PORT:-8080}
PROXY_PORT=${PROXY_PORT:-8090}
MODES=(${MODES:-plain tls})
HANDLERS=(${HANDLERS:-threads events})
SECTIONS=(${SECTIONS:-generic hpack http2})
REPORTS=${REPORTS:-http2-reports}
CERTIFICATES=${CERTIFICATES:-http2-certificates}
WAIT_SECONDS=${WAIT_SECONDS:-30}
STOP_SECONDS=${STOP_SECONDS:-10}
H2SPEC_TIMEOUT=${H2SPEC_TIMEOUT:-2}
H2SPEC_PLAIN_EXPECTED='× 2: Sends invalid connection preface'
CURL_SECONDS=${CURL_SECONDS:-30}
IDLE_SECONDS=${IDLE_SECONDS:-2}

LARGE_SIZE=1048576
LARGE_PATTERN="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-"
ECHO_SIZE=204800
UPLOAD_SIZE=41943040
STREAMS=50
REQUESTS=200
CLIENTS=2
FIELD_SIZE=1024
VALUE_SIZE=1019
SMALL_VALUE_SIZE=95
LARGE_FIELDS=60
MANY_FIELDS=600
HUGE_FIELDS=100
FIELDS_SECONDS=10
STREAM_BODY=$'first piece\nsecond piece\nthird piece\nlast piece\n'
FILE=./examples/web/public/index.html
GOAWAY_HEADER="00000807"
PREFACE='PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n\x00\x00\x00\x04\x00\x00\x00\x00\x00'

export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-./bin}

SERVER_PID=""
PROXY_PID=""
FAILURES=()
WORK=""

pass () {
	echo "PASS [$HANDLER $MODE] $1"
}

fail () {
	echo "FAIL [$HANDLER $MODE] $1"
	FAILURES+=("[$HANDLER $MODE] $1")
}

verdict () {
	local result=$1 name=$2
	if [ "$result" -eq 0 ]; then pass "$name"; else fail "$name"; fi
}

listening () {
	local port_hex
	port_hex=$(printf '%04X' "$PORT")
	grep -q ":$port_hex 00000000:0000 0A" /proc/net/tcp 2> /dev/null
}

server_start () {
	local log="$REPORTS/server-$HANDLER-$MODE.log"

	unset CERVER_HTTP2_EVENTS
	if [ "$HANDLER" = "events" ]; then export CERVER_HTTP2_EVENTS=1; fi

	if [ "$MODE" = "tls" ]; then
		CERVER_HTTP2_TLS=1 CERVER_HTTP2_CERTIFICATE="$CERTIFICATES/server.pem" CERVER_HTTP2_KEY="$CERTIFICATES/server.key" \
			"$SERVER" > "$log" 2>&1 &
	else
		"$SERVER" > "$log" 2>&1 &
	fi
	SERVER_PID=$!

	for _ in $(seq 1 "$WAIT_SECONDS"); do
		if listening; then return 0; fi
		if ! kill -0 "$SERVER_PID" 2> /dev/null; then break; fi
		sleep 1
	done

	echo "the server never listened"
	tail -n 32 "$log"
	return 1
}

server_alive () {
	kill -0 "$SERVER_PID" 2> /dev/null
}

server_stop () {
	kill -TERM "$SERVER_PID" 2> /dev/null

	for _ in $(seq 1 "$((STOP_SECONDS * 10))"); do
		if ! server_alive; then
			wait "$SERVER_PID"
			return $?
		fi
		sleep 0.1
	done

	kill -KILL "$SERVER_PID" 2> /dev/null
	wait "$SERVER_PID" 2> /dev/null
	return 124
}

server_log_report () {
	local log="$REPORTS/server-$HANDLER-$MODE.log"
	local lines
	lines=$(grep -ciE "error|warning|sanitizer|runtime error" "$log")
	echo "server log [$HANDLER $MODE]: $lines error / warning lines (in $log)"
	grep -iE "error|warning|sanitizer|runtime error" "$log" | sed -E 's/^\[[^]]*\] //' | sort | uniq -c | sort -rn | head -n 20
}

files_create () {
	WORK=$(mktemp -d)

	head -c "$ECHO_SIZE" /dev/urandom > "$WORK/echo"
	head -c "$UPLOAD_SIZE" /dev/urandom > "$WORK/upload"
	yes "$LARGE_PATTERN" | head -c "$LARGE_SIZE" > "$WORK/large"
	printf '%s' "$STREAM_BODY" > "$WORK/stream"

	fields_create "$WORK/headers-large" "$LARGE_FIELDS" "$FIELD_SIZE"
}

fields_create () {
	local file=$1 count=$2 size=$3
	local value
	value=$(head -c "$((size - 8))" /dev/zero | tr '\0' 'a')
	for index in $(seq 1 "$count"); do echo "x-a-$index: $value"; done > "$file"
}

certificates_create () {
	rm -rf "$CERTIFICATES"
	bash test/tls/certificates.sh "$CERTIFICATES" localhost 127.0.0.1 > "$REPORTS/certificates.log" 2>&1
}

base_url () {
	if [ "$MODE" = "tls" ]; then echo "https://$HOST:$PORT"; else echo "http://$HOST:$PORT"; fi
}

h2curl () {
	if [ "$MODE" = "tls" ]; then
		curl -s -k --http2 --max-time "$CURL_SECONDS" "$@"
	else
		curl -s --http2-prior-knowledge --max-time "$CURL_SECONDS" "$@"
	fi
}

h2spec_flags () {
	if [ "$MODE" = "tls" ]; then echo "-t -k"; fi
}

h2spec_expected_failures () {
	local output=$1

	if [ "$MODE" = "plain" ]; then
		sed -n '/^Failures:/,/^Finished/p' "$output" | grep -c "$H2SPEC_PLAIN_EXPECTED"
	else
		echo 0
	fi
}

h2spec_section () {
	local section=$1
	local output="$REPORTS/h2spec-$HANDLER-$MODE-$section.txt"

	h2spec "$section" -h "$HOST" -p "$PORT" -o "$H2SPEC_TIMEOUT" $(h2spec_flags) \
		-j "$REPORTS/h2spec-$HANDLER-$MODE-$section.xml" > "$output" 2>&1

	local counts=$(grep -E '^[0-9]+ tests,' "$output")
	local failed=$(sed -n '/^Failures:/,/^Finished/p' "$output" | grep -c '×')
	local expected=$(h2spec_expected_failures "$output")

	local result=1
	if [ -n "$counts" ] && [ "$failed" -eq "$expected" ]; then result=0; fi

	echo "h2spec $section [$HANDLER $MODE]: $counts ($expected expected)"
	sed -n '/^Failures:/,/^Finished/p' "$output" | grep -E '^  [0-9]|×|Expected|Actual' | head -n 60
	verdict "$result" "h2spec $section"

	if ! server_alive; then fail "server alive after h2spec $section"; return 1; fi
}

check_get () {
	local answer
	answer=$(h2curl -o "$WORK/root" -w '%{http_code} %{http_version}' "$(base_url)/")
	[ "$answer" = "200 2" ]
	verdict $? "GET / over HTTP/2 ($answer)"
}

check_http1 () {
	local answer
	answer=$(curl -s -k --http1.1 --max-time "$CURL_SECONDS" -o /dev/null -w '%{http_code} %{http_version}' "$(base_url)/")
	[ "$answer" = "200 1.1" ]
	verdict $? "GET / over HTTP/1.1 on the same port ($answer)"
}

check_json () {
	local body
	body=$(h2curl "$(base_url)/json")
	[ "$body" = '{"msg": "okay"}' ]
	verdict $? "GET /json ($body)"
}

check_file () {
	h2curl -o "$WORK/file" "$(base_url)/file" && cmp -s "$WORK/file" "$FILE"
	verdict $? "GET /file equals $FILE"
}

check_stream () {
	h2curl -o "$WORK/stream-answer" "$(base_url)/stream" && cmp -s "$WORK/stream-answer" "$WORK/stream"
	verdict $? "GET /stream equals its pieces"
}

check_echo () {
	h2curl -o "$WORK/echo-answer" -H 'Content-Type: application/octet-stream' --data-binary @"$WORK/echo" "$(base_url)/echo" \
		&& cmp "$WORK/echo-answer" "$WORK/echo"
	verdict $? "POST /echo of $ECHO_SIZE bytes is answered byte by byte"
}

check_large () {
	local size
	h2curl -o "$WORK/large-answer" "$(base_url)/large"
	size=$(stat -c %s "$WORK/large-answer" 2> /dev/null)
	cmp -s "$WORK/large-answer" "$WORK/large"
	verdict $? "GET /large is $LARGE_SIZE bytes of the pattern (got $size)"
}

check_h2load () {
	local output="$REPORTS/h2load-$HANDLER-$MODE.txt"
	h2load -n "$REQUESTS" -c "$CLIENTS" -m "$STREAMS" "$(base_url)/" > "$output" 2>&1
	grep -q "requests: $REQUESTS total, $REQUESTS started, $REQUESTS done, $REQUESTS succeeded, 0 failed, 0 errored" "$output" \
		&& grep -q "status codes: $REQUESTS 2xx" "$output"
	verdict $? "h2load -n $REQUESTS -c $CLIENTS -m $STREAMS: $(grep -E '^requests:' "$output")"
}

check_nghttp () {
	local output="$REPORTS/nghttp-$HANDLER-$MODE.txt"

	nghttp -n -s -m "$STREAMS" "$(base_url)/json" > "$output" 2>&1
	local result=$?
	local completed
	completed=$(grep -cE ' 200 +[0-9]+ /json$' "$output")
	[ "$result" -eq 0 ] && [ "$completed" -eq "$STREAMS" ]
	verdict $? "nghttp $STREAMS concurrent streams on one connection ($completed answered with 200)"
}

# the streams of the clients of nghttpx share its connections with the server
check_proxy () {
	local output="$REPORTS/nghttpx-$HANDLER-$MODE.txt"
	local backend="$HOST,$PORT;;proto=h2"
	if [ "$MODE" = "tls" ]; then backend="$backend;tls"; fi

	nghttpx --conf=/dev/null --workers=1 --insecure \
		--frontend="$HOST,$PROXY_PORT;no-tls" --backend="$backend" > "$output" 2>&1 &
	PROXY_PID=$!

	local url="http://$HOST:$PROXY_PORT" answer="" attempt
	for attempt in $(seq 1 "$WAIT_SECONDS"); do
		answer=$(curl -s --http2-prior-knowledge --max-time "$CURL_SECONDS" -o /dev/null -w '%{http_code}' "$url/json")
		if [ "$answer" = "200" ]; then break; fi
		sleep 1
	done
	[ "$answer" = "200" ]
	verdict $? "GET /json behind nghttpx ($answer)"

	curl -s --max-time "$CURL_SECONDS" -o "$WORK/proxy-large" "$url/large" && cmp -s "$WORK/proxy-large" "$WORK/large"
	verdict $? "GET /large behind nghttpx is byte by byte"

	curl -s --max-time "$CURL_SECONDS" -o "$WORK/proxy-echo" -H 'Content-Type: application/octet-stream' \
		--data-binary @"$WORK/echo" "$url/echo" && cmp -s "$WORK/proxy-echo" "$WORK/echo"
	verdict $? "POST /echo behind nghttpx is answered byte by byte"

	h2load -n "$REQUESTS" -c "$CLIENTS" -m "$STREAMS" "$url/" > "$output.load" 2>&1
	grep -q "status codes: $REQUESTS 2xx" "$output.load"
	verdict $? "h2load behind nghttpx: $(grep -E '^requests:' "$output.load")"

	kill -TERM "$PROXY_PID" 2> /dev/null
	wait "$PROXY_PID" 2> /dev/null
	PROXY_PID=""
}

probe_continue () {
	local answer
	answer=$(h2curl -o "$WORK/continue-answer" -w '%{http_code}' -H 'Expect: 100-continue' \
		--data-binary @"$WORK/echo" "$(base_url)/echo")
	[ "$answer" = "200" ] && cmp -s "$WORK/continue-answer" "$WORK/echo"
	verdict $? "POST /echo with Expect: 100-continue ($answer)"
}

probe_head () {
	local answer length
	answer=$(h2curl -I -o "$WORK/head" -w '%{http_code} %{size_download}' "$(base_url)/large")
	length=$(grep -i '^content-length:' "$WORK/head" | tr -d '\r' | awk '{ print $2 }')
	[ "$answer" = "200 0" ] && [ "$length" = "$LARGE_SIZE" ]
	verdict $? "HEAD /large ($answer, content-length $length)"
}

probe_missing () {
	local answer
	answer=$(h2curl -o /dev/null -w '%{http_code}' "$(base_url)/missing")
	[ "$answer" = "404" ]
	verdict $? "GET /missing is a 404 ($answer)"
}

probe_headers_curl () {
	local answer
	answer=$(h2curl -o /dev/null -w '%{http_code}' -H @"$WORK/headers-large" "$(base_url)/json")
	[ "$answer" = "200" ]
	verdict $? "GET /json with $LARGE_FIELDS distinct fields of $FIELD_SIZE bytes (curl) is a 200 ($answer)"
}

probe_fields () {
	local expected=$1 description=$2
	shift 2

	local flags=(--host "$HOST" --port "$PORT" --seconds "$FIELDS_SECONDS")
	if [ "$MODE" = "tls" ]; then flags+=(--tls); fi

	local output answer usable
	output=$(python3 test/http2/fields.py "${flags[@]}" "$@" 2>&1)
	answer=$(echo "$output" | sed -n 's/^large request [^:]*: //p')
	usable=$(echo "$output" | sed -n 's/^connection usable after it: //p')

	[[ "$answer" =~ $expected ]] && server_alive
	verdict $? "GET /json with $description: $answer, connection usable after it: $usable"
}

probe_headers () {
	probe_headers_curl

	probe_fields "^status 431$" "$LARGE_FIELDS x-a fields of $FIELD_SIZE bytes, one name (cerver joins them, like HTTP/1.1)" \
		--fields "$LARGE_FIELDS" --size "$VALUE_SIZE"
	probe_fields "^status 431$" "$MANY_FIELDS x-a fields of $((SMALL_VALUE_SIZE + 5)) bytes" \
		--fields "$MANY_FIELDS" --size "$SMALL_VALUE_SIZE"
	probe_fields "^status 431$" "$HUGE_FIELDS distinct fields of $FIELD_SIZE bytes (100 KiB, Huffman makes the block smaller)" \
		--fields "$HUGE_FIELDS" --size "$VALUE_SIZE" --distinct
	probe_fields "^(status 431|RST_STREAM|GOAWAY)" "$HUGE_FIELDS distinct fields of $FIELD_SIZE bytes of '~' (a block larger than 100 KiB)" \
		--fields "$HUGE_FIELDS" --size "$VALUE_SIZE" --distinct --character '~'

	check_get
}

probe_upload () {
	local url
	url=$(base_url)
	local flags=(-s -k --max-time "$CURL_SECONDS" -o /dev/null -w '%{http_code} %{num_connects}\n')
	if [ "$MODE" = "tls" ]; then flags+=(--http2); else flags+=(--http2-prior-knowledge); fi

	local answer
	answer=$(curl "${flags[@]}" --data-binary @"$WORK/upload" "$url/echo" --next "${flags[@]}" "$url/json" | tr '\n' ' ')
	[ "$answer" = "413 1 200 0 " ]
	verdict $? "POST /echo of $UPLOAD_SIZE bytes is a 413 and the connection is reused (status connects: $answer)"
}

idle_open () {
	if [ "$MODE" = "tls" ]; then
		( printf "$PREFACE"; sleep "$((STOP_SECONDS + IDLE_SECONDS))" ) | \
			openssl s_client -quiet -connect "$HOST:$PORT" -alpn h2 > "$WORK/idle" 2> /dev/null &
	else
		( exec 3<> "/dev/tcp/$HOST/$PORT"; printf "$PREFACE" >&3; cat <&3 > "$WORK/idle" ) &
	fi
	IDLE_PID=$!
}

probe_shutdown () {
	idle_open
	sleep "$IDLE_SECONDS"

	local start status elapsed
	start=$(date +%s.%N)
	server_stop
	status=$?
	elapsed=$(awk -v start="$start" -v now="$(date +%s.%N)" 'BEGIN { printf "%.1f", now - start }')

	sleep 1
	kill "$IDLE_PID" 2> /dev/null
	wait "$IDLE_PID" 2> /dev/null

	local goaway="no GOAWAY"
	if od -An -tx1 -v "$WORK/idle" | tr -d ' \n' | grep -q "$GOAWAY_HEADER"; then goaway="a GOAWAY"; fi

	[ "$status" -eq 0 ]
	verdict $? "SIGTERM with an idle HTTP/2 connection: exit $status in ${elapsed}s, the client got $goaway"
	tail -n 12 "$REPORTS/server-$HANDLER-$MODE.log"
}

run_mode () {
	echo
	echo "HTTP/2 over $MODE with $HANDLER..."

	server_start || { fail "server start"; return 1; }

	for section in "${SECTIONS[@]}"; do
		h2spec_section "$section" || return 1
	done

	check_get
	check_http1
	check_json
	check_file
	check_stream
	check_echo
	check_large
	check_h2load
	check_nghttp
	check_proxy

	probe_continue
	probe_head
	probe_missing
	probe_headers
	probe_upload

	if ! server_alive; then fail "server alive after the checks"; return 1; fi

	probe_shutdown
	server_log_report
}

cleanup () {
	if [ -n "$PROXY_PID" ]; then kill -KILL "$PROXY_PID" 2> /dev/null; fi
	if [ -n "$SERVER_PID" ]; then kill -KILL "$SERVER_PID" 2> /dev/null; fi
	if [ -n "$WORK" ]; then rm -rf "$WORK"; fi
}

trap cleanup EXIT

mkdir -p "$REPORTS" || exit 1
files_create
certificates_create || { echo "the certificates could not be created"; exit 1; }

for HANDLER in "${HANDLERS[@]}"; do
	for MODE in "${MODES[@]}"; do
		run_mode
		SERVER_PID=""
	done
done

echo
if [ ${#FAILURES[@]} -gt 0 ]; then
	echo "${#FAILURES[@]} failures:"
	printf '  %s\n' "${FAILURES[@]}"
	exit 1
fi

echo "All the HTTP/2 checks passed"
