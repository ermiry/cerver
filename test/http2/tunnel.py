import argparse
import os
import socket
import struct

import h2.config
import h2.connection
import h2.events

# a WebSocket in a stream of a connection of HTTP/2 (RFC 8441), opened by the h2 of Python: its messages come back
# while the same connection has other requests, and its stream ends with its Close

READ_SIZE = 65536
SIZES = (0, 5, 125, 126, 65535, 65536, 200000)
OPCODE_BINARY = 2
OPCODE_CLOSE = 8
CLOSE_NORMAL = 1000


def arguments():
	parser = argparse.ArgumentParser(description="an echo of WebSocket in a stream of HTTP/2")
	parser.add_argument("--host", default="127.0.0.1")
	parser.add_argument("--port", type=int, default=8080)
	parser.add_argument("--path", default="/socket")
	parser.add_argument("--seconds", type=float, default=10)
	return parser.parse_args()


def frame(opcode, payload):
	size = len(payload)
	if size < 126:
		length = struct.pack("!B", 0x80 | size)
	elif size < 65536:
		length = struct.pack("!BH", 0x80 | 126, size)
	else:
		length = struct.pack("!BQ", 0x80 | 127, size)
	mask = os.urandom(4)
	masked = (int.from_bytes(payload, "big") ^ int.from_bytes((mask * (size // 4 + 1))[:size], "big")).to_bytes(size, "big")
	return bytes([0x80 | opcode]) + length + mask + masked


class Client:

	def __init__(self, options):
		self.options = options
		self.sock = socket.create_connection((options.host, options.port), timeout=options.seconds)
		self.connection = h2.connection.H2Connection(h2.config.H2Configuration(client_side=True, header_encoding="utf-8"))
		self.settings = False
		self.status = {}
		self.bytes = {}
		self.ended = set()
		self.connection.initiate_connection()
		self.flush()
		self.until(lambda: self.settings)

	def flush(self):
		self.sock.sendall(self.connection.data_to_send())

	def until(self, done):
		while not done():
			data = self.sock.recv(READ_SIZE)
			if not data:
				raise RuntimeError("the server closed the connection")
			for event in self.connection.receive_data(data):
				self.on_event(event)
			self.flush()

	def on_event(self, event):
		if isinstance(event, h2.events.RemoteSettingsChanged):
			self.settings = True
		elif isinstance(event, h2.events.ResponseReceived):
			self.status[event.stream_id] = dict(event.headers)[":status"]
		elif isinstance(event, h2.events.DataReceived):
			self.bytes[event.stream_id] = self.bytes.get(event.stream_id, b"") + event.data
			self.connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
		elif isinstance(event, h2.events.StreamEnded):
			self.ended.add(event.stream_id)
		elif isinstance(event, (h2.events.StreamReset, h2.events.ConnectionTerminated)):
			raise RuntimeError(f"the server ended the stream or the connection: {event}")

	def request(self, headers, end_stream):
		stream_id = self.connection.get_next_available_stream_id()
		authority = f"{self.options.host}:{self.options.port}"
		self.connection.send_headers(stream_id, [(":scheme", "http"), (":authority", authority), *headers], end_stream=end_stream)
		self.flush()
		self.until(lambda: stream_id in self.status)
		return stream_id

	def send(self, stream_id, data, end_stream=False):
		while data:
			self.until(lambda: self.connection.local_flow_control_window(stream_id) > 0)
			size = min(len(data), self.connection.local_flow_control_window(stream_id), self.connection.max_outbound_frame_size)
			self.connection.send_data(stream_id, data[:size], end_stream=end_stream and size == len(data))
			data = data[size:]
			self.flush()

	# the next frame of the server: its opcode and its payload
	def take(self, stream_id):
		def pending():
			return self.bytes.get(stream_id, b"")

		def need(size):
			self.until(lambda: len(pending()) >= size)

		need(2)
		size, start = pending()[1], 2
		if size == 126:
			need(4)
			size, start = struct.unpack("!H", pending()[2:4])[0], 4
		elif size == 127:
			need(10)
			size, start = struct.unpack("!Q", pending()[2:10])[0], 10
		need(start + size)
		data = pending()
		self.bytes[stream_id] = data[start + size:]
		return data[0] & 0x0F, data[start:start + size]


def main():
	options = arguments()
	client = Client(options)

	if client.connection.remote_settings.enable_connect_protocol != 1:
		raise RuntimeError("the server does not take the extended CONNECT")

	tunnel = client.request([
		(":method", "CONNECT"), (":protocol", "websocket"), (":path", options.path), ("sec-websocket-version", "13")
	], False)
	if client.status[tunnel] != "200":
		raise RuntimeError(f"the server answered {client.status[tunnel]}")

	for size in SIZES:
		payload = os.urandom(size)
		client.send(tunnel, frame(OPCODE_BINARY, payload))

		other = client.request([(":method", "GET"), (":path", "/json")], True)
		if client.status[other] != "200":
			raise RuntimeError(f"a request beside the tunnel was answered with {client.status[other]}")

		if client.take(tunnel) != (OPCODE_BINARY, payload):
			raise RuntimeError(f"the echo of {size} bytes is not the message")

	client.send(tunnel, frame(OPCODE_CLOSE, struct.pack("!H", CLOSE_NORMAL)), end_stream=True)
	if client.take(tunnel) != (OPCODE_CLOSE, struct.pack("!H", CLOSE_NORMAL)):
		raise RuntimeError("the Close was not answered")
	client.until(lambda: tunnel in client.ended)

	print(f"{len(SIZES)} messages of up to {max(SIZES)} bytes, and the Close")


main()
