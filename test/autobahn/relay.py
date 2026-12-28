import argparse
import base64
import hashlib
import select
import socket
import sys
import threading

import h2.config
import h2.connection
import h2.events
import h2.exceptions
import h2.settings

ACCEPT_GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
HEAD_END = b"\r\n\r\n"
HEAD_MAX_SIZE = 16384
READ_SIZE = 65536
BACKLOG = 128
WINDOW_SIZE = 1 << 24
FORWARDED = ("sec-websocket-protocol", "sec-websocket-extensions", "sec-websocket-version", "origin")
RETURNED = ("sec-websocket-protocol", "sec-websocket-extensions")
REFUSED = b"HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"


def arguments():
	parser = argparse.ArgumentParser(
		description="takes the WebSockets of HTTP/1.1 and opens each one over a stream of HTTP/2 (RFC 8441), copying their bytes"
	)
	parser.add_argument("--listen", type=int, default=9002)
	parser.add_argument("--host", default="cerver")
	parser.add_argument("--port", type=int, default=9001)
	parser.add_argument("--seconds", type=float, default=30)
	return parser.parse_args()


def log(message):
	print(message, file=sys.stderr, flush=True)


# the head of the upgrade of the client, and the bytes that it sent after it
def read_head(client):
	received = b""
	while HEAD_END not in received:
		if len(received) > HEAD_MAX_SIZE:
			return None, None, b""
		piece = client.recv(READ_SIZE)
		if not piece:
			return None, None, b""
		received += piece

	head, rest = received.split(HEAD_END, 1)
	lines = head.decode("latin-1").split("\r\n")
	parts = lines[0].split(" ")
	if len(parts) != 3:
		return None, None, b""

	fields = {}
	for line in lines[1:]:
		name, _, value = line.partition(":")
		fields[name.strip().lower()] = value.strip()

	return parts[1], fields, rest


def accept_value(key):
	return base64.b64encode(hashlib.sha1(key.encode("latin-1") + ACCEPT_GUID).digest()).decode("latin-1")


def switching(fields, returned):
	lines = [
		"HTTP/1.1 101 Switching Protocols",
		"Upgrade: websocket",
		"Connection: Upgrade",
		f"Sec-WebSocket-Accept: {accept_value(fields.get('sec-websocket-key', ''))}",
	]
	for name, value in returned:
		lines.append(f"{name}: {value}")
	return ("\r\n".join(lines) + "\r\n\r\n").encode("latin-1")


class Tunnel:

	def __init__(self, options, client):
		self.options = options
		self.client = client
		self.server = None
		self.connection = None
		self.stream = 0
		self.fields = {}
		self.opened = False
		self.server_ended = False
		self.client_ended = False
		self.stream_ended = False
		self.pending = b""
		self.failed = False

	def flush(self):
		data = self.connection.data_to_send()
		if data:
			self.server.sendall(data)

	def connect(self, path):
		self.server = socket.create_connection((self.options.host, self.options.port), timeout=self.options.seconds)

		config = h2.config.H2Configuration(client_side=True, header_encoding="latin-1", validate_outbound_headers=False)
		self.connection = h2.connection.H2Connection(config=config)
		self.connection.initiate_connection()
		self.connection.increment_flow_control_window(WINDOW_SIZE)
		self.flush()

		headers = [
			(":method", "CONNECT"),
			(":protocol", "websocket"),
			(":scheme", "http"),
			(":path", path),
			(":authority", f"{self.options.host}:{self.options.port}"),
		]
		for name in FORWARDED:
			if name in self.fields:
				headers.append((name, self.fields[name]))

		self.stream = self.connection.get_next_available_stream_id()
		self.connection.send_headers(self.stream, headers)
		self.connection.increment_flow_control_window(WINDOW_SIZE, stream_id=self.stream)
		self.flush()

	# the bytes of the client leave as DATA while the windows of the stream have space
	def send_pending(self):
		while self.pending and not self.server_ended:
			window = self.connection.local_flow_control_window(self.stream)
			size = min(window, self.connection.max_outbound_frame_size, len(self.pending))
			if size <= 0:
				break
			self.connection.send_data(self.stream, self.pending[:size])
			self.pending = self.pending[size:]

		if self.client_ended and not self.stream_ended and not self.pending and not self.server_ended:
			self.connection.end_stream(self.stream)
			self.stream_ended = True

		self.flush()

	def opened_with(self, event):
		status = ""
		returned = []
		for name, value in event.headers:
			if name == ":status":
				status = value
			elif name in RETURNED:
				returned.append((name, value))

		if status != "200":
			log(f"the stream was answered with {status}")
			self.client.sendall(REFUSED)
			self.failed = True
			return

		self.client.sendall(switching(self.fields, returned))
		self.opened = True

	def handle(self, event):
		if isinstance(event, h2.events.ResponseReceived):
			self.opened_with(event)

		elif isinstance(event, h2.events.DataReceived):
			if event.data:
				self.client.sendall(event.data)
			self.connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)

		elif isinstance(event, (h2.events.StreamEnded, h2.events.StreamReset, h2.events.ConnectionTerminated)):
			self.server_ended = True

	def from_server(self):
		data = self.server.recv(READ_SIZE)
		if not data:
			self.server_ended = True
			return

		for event in self.connection.receive_data(data):
			self.handle(event)

		self.send_pending()

	# returns False when the client closed its side: the stream ends after the bytes that wait
	def from_client(self):
		data = self.client.recv(READ_SIZE)
		if data:
			self.pending += data
		else:
			self.client_ended = True

		self.send_pending()

		return bool(data)

	def copy(self):
		client_open = True
		while not self.server_ended and not self.failed:
			sockets = [self.server, self.client] if client_open else [self.server]
			readable, _, _ = select.select(sockets, [], [], self.options.seconds)
			if not readable:
				log("the tunnel waited too long")
				break

			if self.server in readable:
				self.from_server()

			if client_open and self.client in readable and not self.server_ended:
				client_open = self.from_client()

	def run(self):
		try:
			path, fields, rest = read_head(self.client)
			if path is None:
				return

			self.fields = fields
			self.pending = rest
			self.connect(path)
			self.copy()

		except (OSError, h2.exceptions.H2Error) as error:
			log(f"the tunnel failed: {error!r}")

		finally:
			for sock in (self.client, self.server):
				if sock:
					try:
						sock.close()
					except OSError:
						pass


def main():
	options = arguments()

	listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
	listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
	listener.bind(("0.0.0.0", options.listen))
	listener.listen(BACKLOG)

	log(f"relay listening on {options.listen} for {options.host}:{options.port}")

	while True:
		client, _ = listener.accept()
		client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
		threading.Thread(target=Tunnel(options, client).run, daemon=True).start()


if __name__ == "__main__":
	main()
