#!/usr/bin/env python3
# lattice-daemon-ask.py - ask the lattice daemon something from a script
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
"""A minimal client of the lattice daemon (docs/architecture/daemon.org)."""

import argparse
import hashlib
import json
import os
import socket
import sys
import time

LICENSE: str = "AGPL-3.0-or-later; see lattice --license"


class DaemonClient(object):
	"""One connection: JSON-RPC 2.0, one message per line."""

	def __init__(self, passphrase: str | None = None) -> None:
		self.passphrase: str | None = passphrase
		self.next_id: int = 0
		self.rooms: dict[str, str] = {}
		self.sock: socket.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
		self.sock.connect(socket_path())
		self.lines = self.sock.makefile("r", encoding="utf-8")

	def send(self, message: dict) -> None:
		message["jsonrpc"] = "2.0"
		self.sock.sendall((json.dumps(message) + "\n").encode())

	def take(self) -> dict:
		"""The next message; questions and room lists are dealt with here."""
		line: str = self.lines.readline()
		if line == "":
			raise ConnectionError("the daemon closed the connection")
		message: dict = json.loads(line)
		if message.get("method") == "passphrase.ask":
			if self.passphrase is None:
				self.send({"id": message["id"], "error": {"code": -32800, "message": "Cancelled"}})
			else:
				self.send({"id": message["id"], "result": {"passphrase": self.passphrase}})
		elif message.get("method") == "rooms.changed":
			for room in message["params"].get("rooms", []):
				self.rooms[room["room_id"]] = room.get("name", "")
		return message

	def ask(self, method: str, params: dict) -> dict:
		self.next_id += 1
		wanted: int = self.next_id
		self.send({"id": wanted, "method": method, "params": params})
		while True:
			message: dict = self.take()
			if "method" not in message and message.get("id") == wanted:
				if "error" in message:
					raise RuntimeError(message["error"].get("message", "refused"))
				return message.get("result", {})


def socket_path() -> str:
	data: str = os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"), "lattice")
	name: str = hashlib.sha256(data.encode()).hexdigest()[:16] + ".sock"
	runtime: str = os.environ.get("XDG_RUNTIME_DIR") or os.path.expanduser("~/.cache")
	return os.path.join(runtime, "lattice", name)


def connect(passphrase: str | None) -> DaemonClient:
	client: DaemonClient = DaemonClient(passphrase)
	client.ask("hello", {"protocol": 1, "name": "ask"})
	return client


def main() -> int:
	parser = argparse.ArgumentParser(
		description="Ask the lattice daemon one thing and print the answer as JSON.",
		formatter_class=argparse.RawDescriptionHelpFormatter,
		epilog="Examples:\n"
		"  lattice-daemon-ask.py daemon.status\n"
		"  lattice-daemon-ask.py --find-room Lobby\n"
		"  lattice-daemon-ask.py chat.text '{\"room\":\"!id:server\",\"text\":\"hello\"}'\n")
	parser.add_argument("method", nargs="?", help="a method, e.g. chat.text")
	parser.add_argument("params", nargs="?", default="{}", help="its parameters, a JSON object")
	parser.add_argument("--passphrase", help="answer the store's passphrase question with this (tests only: it shows "
		"in the process list)")
	parser.add_argument("--find-room", metavar="NAME", help="print the id of the room with this name")
	parser.add_argument("--serve", type=float, metavar="SECONDS",
		help="stay connected that long, connecting again when the daemon restarts")
	parser.add_argument("--license", action="store_true", help="print the license and exit")
	args = parser.parse_args()
	if args.license:
		print(LICENSE)
		return 0
	if args.serve is not None:
		end: float = time.monotonic() + args.serve
		while time.monotonic() < end:
			try:
				client = connect(args.passphrase)
				while time.monotonic() < end:
					client.take()
			except (OSError, RuntimeError, ValueError):
				time.sleep(0.05)
		return 0
	try:
		client = connect(args.passphrase)
		if args.find_room is not None:
			end = time.monotonic() + 15
			client.sock.settimeout(15)
			while time.monotonic() < end:
				for room_id, name in client.rooms.items():
					if name == args.find_room:
						print(room_id)
						return 0
				client.take()
			return 1
		if args.method is None:
			parser.error("name a method")
		print(json.dumps(client.ask(args.method, json.loads(args.params))))
	except (OSError, RuntimeError, ValueError) as error:
		print(f"lattice-daemon-ask.py: {error}", file=sys.stderr)
		return 1
	return 0


if __name__ == "__main__":
	sys.exit(main())
