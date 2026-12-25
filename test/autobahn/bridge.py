import argparse
import asyncio
import base64
import hashlib

import h2.config
import h2.connection
import h2.events
import h2.settings

# a client of WebSockets of HTTP/1.1 reaches a cerver through a stream of HTTP/2 (RFC 8441): the bridge answers its
# upgrade with what the cerver said to the CONNECT, and then it only moves bytes, in both ways

ACCEPT_KEY = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
READ_SIZE = 65536
WINDOW_SIZE = (1 << 20) - 1

# the fields of the upgrade that the CONNECT has too
PASSED = ("sec-websocket-version", "sec-websocket-extensions", "sec-websocket-protocol", "origin")


def arguments():
	parser = argparse.ArgumentParser(description="WebSockets of HTTP/1.1 over streams of HTTP/2")
	parser.add_argument("--port", type=int, default=9001)
	parser.add_argument("--server", required=True)
	parser.add_argument("--server-port", type=int, default=9001)
	return parser.parse_args()


class Tunnel:

	def __init__(self, options, reader, writer):
		self.options = options
		self.reader = reader
		self.writer = writer

		self.connection = h2.connection.H2Connection(h2.config.H2Configuration(client_side=True, header_encoding="utf-8"))
		self.stream_id = None

		self.changed = asyncio.Event()
		self.settings = False
		self.status = None
		self.fields = {}
		self.ended = False
		self.reset = False

	async def flush(self):
		self.server_writer.write(self.connection.data_to_send())
		await self.server_writer.drain()

	async def wait(self, done):
		while not done() and not self.ended and not self.reset:
			self.changed.clear()
			await self.changed.wait()

	async def start(self, path, fields):
		self.server_reader, self.server_writer = await asyncio.open_connection(self.options.server, self.options.server_port)
		self.connection.initiate_connection()
		self.connection.update_settings({h2.settings.SettingCodes.INITIAL_WINDOW_SIZE: WINDOW_SIZE})
		self.connection.increment_flow_control_window(WINDOW_SIZE)
		await self.flush()

		self.receiving = asyncio.create_task(self.receive())

		await self.wait(lambda: self.settings)
		if self.connection.remote_settings.enable_connect_protocol != 1:
			raise RuntimeError("the server does not take the extended CONNECT")

		self.stream_id = self.connection.get_next_available_stream_id()
		self.connection.send_headers(self.stream_id, [
			(":method", "CONNECT"), (":protocol", "websocket"), (":scheme", "http"), (":path", path),
			(":authority", f"{self.options.server}:{self.options.server_port}"),
			*[(name, value) for name, value in fields if name in PASSED]
		])
		await self.flush()

		await self.wait(lambda: self.status is not None)

	async def on_event(self, event):
		if isinstance(event, h2.events.RemoteSettingsChanged):
			self.settings = True
		elif isinstance(event, h2.events.ResponseReceived):
			fields = dict(event.headers)
			self.status = int(fields[":status"])
			self.fields = fields
			# before the bytes that follow it in the same read
			if self.status == 200:
				self.accept()
		elif isinstance(event, h2.events.DataReceived):
			self.writer.write(event.data)
			await self.writer.drain()
			self.connection.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
		elif isinstance(event, h2.events.StreamEnded):
			self.ended = True
		elif isinstance(event, (h2.events.StreamReset, h2.events.ConnectionTerminated)):
			self.reset = True

	def accept(self):
		digest = base64.b64encode(hashlib.sha1((self.key + ACCEPT_KEY).encode()).digest()).decode()
		lines = [
			"HTTP/1.1 101 Switching Protocols", "Upgrade: websocket", "Connection: Upgrade", f"Sec-WebSocket-Accept: {digest}"
		]
		lines += [f"{name}: {self.fields[name]}" for name in PASSED[1:3] if name in self.fields]
		self.writer.write(("\r\n".join(lines) + "\r\n\r\n").encode())

	async def receive(self):
		try:
			while not self.ended and not self.reset:
				data = await self.server_reader.read(READ_SIZE)
				if not data:
					self.reset = True
				else:
					for event in self.connection.receive_data(data):
						await self.on_event(event)
					await self.flush()
				self.changed.set()
		except OSError:
			self.reset = True
		self.changed.set()

		# the stream ended: its client sees the end of its connection
		self.writer.close()

	async def send(self, data):
		while data and not self.ended and not self.reset:
			await self.wait(lambda: self.connection.local_flow_control_window(self.stream_id) > 0)
			if self.ended or self.reset:
				return
			size = min(
				len(data), self.connection.local_flow_control_window(self.stream_id), self.connection.max_outbound_frame_size
			)
			self.connection.send_data(self.stream_id, data[:size])
			data = data[size:]
			await self.flush()

	async def run(self):
		head = (await self.reader.readuntil(b"\r\n\r\n")).decode()
		request, *lines = head.split("\r\n")
		fields = [(name.strip().lower(), value.strip()) for name, _, value in (line.partition(":") for line in lines if line)]
		self.key = dict(fields)["sec-websocket-key"]

		await self.start(request.split(" ")[1], fields)
		if self.status != 200:
			raise RuntimeError(f"the server answered {self.status}")

		while not self.ended and not self.reset:
			data = await self.reader.read(READ_SIZE)
			if not data:
				break
			await self.send(data)

		if not self.ended and not self.reset:
			self.connection.end_stream(self.stream_id)
			await self.flush()

		await self.receiving
		self.server_writer.close()


async def main():
	options = arguments()

	async def client(reader, writer):
		try:
			await Tunnel(options, reader, writer).run()
		except (OSError, asyncio.IncompleteReadError):
			pass
		finally:
			writer.close()

	server = await asyncio.start_server(client, "0.0.0.0", options.port, limit=READ_SIZE)
	async with server:
		await server.serve_forever()


asyncio.run(main())
