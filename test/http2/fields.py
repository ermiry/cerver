import argparse
import socket
import ssl
import sys
import time

import h2.config
import h2.connection
import h2.events

FIELD_NAME = "x-a"
NEXT_PATH = "/json"
NEXT_BODY = b'{"msg": "okay"}'
READ_SIZE = 65536


def arguments():
	parser = argparse.ArgumentParser(description="a request with many header fields, then another one on the same connection")
	parser.add_argument("--host", default="127.0.0.1")
	parser.add_argument("--port", type=int, default=8080)
	parser.add_argument("--tls", action="store_true")
	parser.add_argument("--fields", type=int, required=True)
	parser.add_argument("--size", type=int, required=True, help="the bytes of the value of each field")
	parser.add_argument("--distinct", action="store_true", help="x-a-1, x-a-2... instead of the same name")
	parser.add_argument("--character", default="a", help="the value repeats it: '~' has no shorter Huffman code")
	parser.add_argument("--path", default="/json")
	parser.add_argument("--seconds", type=float, default=10)
	return parser.parse_args()


def connect(options):
	sock = socket.create_connection((options.host, options.port), timeout=options.seconds)
	if options.tls:
		context = ssl.create_default_context()
		context.check_hostname = False
		context.verify_mode = ssl.CERT_NONE
		context.set_alpn_protocols(["h2"])
		sock = context.wrap_socket(sock, server_hostname=options.host)
	return sock


def request_headers(options, path):
	scheme = "https" if options.tls else "http"
	return [(":method", "GET"), (":scheme", scheme), (":authority", f"{options.host}:{options.port}"), (":path", path)]


def fields(options):
	value = options.character * options.size
	names = [f"{FIELD_NAME}-{index}" if options.distinct else FIELD_NAME for index in range(options.fields)]
	return [(name, value) for name in names]


class Outcome:

	def __init__(self):
		self.status = {}
		self.body = {}
		self.ended = set()
		self.reset = {}
		self.goaway = None
		self.closed = False
		self.send_failed = False


# a server that closes while the request is sent can still have sent why: it is read after
def send(sock, connection, outcome):
	try:
		sock.sendall(connection.data_to_send())
	except OSError:
		outcome.send_failed = True


def receive(sock, connection, outcome, stream_id, deadline):
	while (stream_id not in outcome.ended) and (stream_id not in outcome.reset) and (outcome.goaway is None) and not outcome.closed:
		if time.monotonic() > deadline:
			return False
		try:
			data = sock.recv(READ_SIZE)
		except socket.timeout:
			return False
		except OSError:
			outcome.closed = True
			break
		if not data:
			outcome.closed = True
			break
		for event in connection.receive_data(data):
			record(connection, outcome, event)
		send(sock, connection, outcome)
	return True


def record(connection, outcome, event):
	if isinstance(event, h2.events.ResponseReceived):
		outcome.status[event.stream_id] = dict(event.headers).get(":status", "?")
	elif isinstance(event, h2.events.DataReceived):
		outcome.body[event.stream_id] = outcome.body.get(event.stream_id, b"") + event.data
		connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
	elif isinstance(event, h2.events.StreamEnded):
		outcome.ended.add(event.stream_id)
	elif isinstance(event, h2.events.StreamReset):
		outcome.reset[event.stream_id] = str(event.error_code)
	elif isinstance(event, h2.events.ConnectionTerminated):
		outcome.goaway = str(event.error_code)


def describe(outcome, stream_id):
	if stream_id in outcome.status:
		return f"status {outcome.status[stream_id]}"
	if stream_id in outcome.reset:
		return f"RST_STREAM {outcome.reset[stream_id]}"
	if outcome.goaway is not None:
		return f"GOAWAY {outcome.goaway}"
	if outcome.closed:
		return "closed"
	return "nothing (timeout)"


def main():
	options = arguments()

	sock = connect(options)
	config = h2.config.H2Configuration(client_side=True, validate_outbound_headers=False, header_encoding="utf-8")
	connection = h2.connection.H2Connection(config=config)
	connection.initiate_connection()
	sock.sendall(connection.data_to_send())

	outcome = Outcome()

	first = connection.get_next_available_stream_id()
	connection.send_headers(first, request_headers(options, options.path) + fields(options), end_stream=True)
	send(sock, connection, outcome)

	# the encoder of h2 takes seconds with the largest blocks: the time of the server starts when they are sent
	deadline = time.monotonic() + options.seconds
	answered = receive(sock, connection, outcome, first, deadline)

	interrupted = " (the server closed while it was sent)" if outcome.send_failed else ""
	print(f"large request ({options.fields} fields of {options.size} bytes): {describe(outcome, first)}{interrupted}")

	usable = answered and (outcome.goaway is None) and not outcome.closed
	if usable:
		following = connection.get_next_available_stream_id()
		connection.send_headers(following, request_headers(options, NEXT_PATH), end_stream=True)
		send(sock, connection, outcome)
		receive(sock, connection, outcome, following, deadline)

		usable = (outcome.status.get(following) == "200") and (outcome.body.get(following) == NEXT_BODY)
		print(f"next request on the same connection: {describe(outcome, following)}")

	sock.close()

	print(f"connection usable after it: {'yes' if usable else 'no'}")

	return 0 if answered else 1


if __name__ == "__main__":
	sys.exit(main())
