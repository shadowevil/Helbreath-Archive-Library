"""Self-test fixtures shared by rule modules: a throwaway project root under this project's gitignored
build/hooks/tickets/selftest/ (never the system temp; nothing is written outside the project), stub projects
in the 1.0.0 and 1.1.0 shapes, and loopback servers for the viewer probe. Used only by `--self-test`, never
by a live hook call."""
import json
import os
import socket
import tempfile
import threading
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, HTTPServer

from hooklib import paths

PREFIX = "TK-"


class Checker:
	"""Counts assertions as they run: `count` is the number of check() calls made, so the self-test's
	reported case count is the real number of assertions, never a hand-kept constant."""

	def __init__(self, prefix):
		self.prefix = prefix
		self.count = 0
		self.failures = []

	def check(self, ok, message):
		self.count += 1
		if not ok:
			self.failures.append("%s %s" % (self.prefix, message))
		return bool(ok)

	def result(self):
		return self.count, list(self.failures)


def write_text(path, text):
	os.makedirs(os.path.dirname(path), exist_ok=True)
	with open(path, "w", encoding="utf-8", newline="\n") as fh:
		fh.write(text)


def write_json(path, value):
	write_text(path, json.dumps(value))


def write_config(root, config):
	write_json(os.path.join(root, ".claude", "tickets", "config.json"), config)


def write_pid_file(root, port):
	"""build/tickets/serve.pid as a running viewer writes it."""
	write_json(os.path.join(root, "build", "tickets", "serve.pid"),
			   {"pid": 1, "port": port, "bind": "127.0.0.1", "script": "serve.py", "started": "x"})


def write_ticket(root, tid, status, body, prefix=PREFIX):
	""".claude/tickets/<tid>.json with the fields the rules read (and config.json's id_prefix)."""
	cfg = os.path.join(root, ".claude", "tickets", "config.json")
	if not os.path.isfile(cfg):
		write_json(cfg, {"id_prefix": prefix, "first_ticket_number": 1, "store_name": "t"})
	write_json(os.path.join(root, ".claude", "tickets", tid + ".json"),
			   {"id": tid, "summary": "s", "body": body, "status": status, "tags": ["workflow"]})


def stdin_bytes(payload):
	"""A stand-in for sys.stdin with a .buffer, like the real one: the hook reads the bytes as UTF-8."""
	import io
	data = payload if isinstance(payload, bytes) else payload.encode("utf-8")
	return io.TextIOWrapper(io.BytesIO(data), encoding="cp1252", errors="replace")


SERVE_STUB_100 = ('"""stub viewer for the hook self-test (1.0.0 shape: constants in the script)"""\n'
				  'default_port = %d\n'
				  'service_marker = "%s"\n'
				  'health_path = "/api/health"\n')
SERVE_STUB_110 = ('"""stub viewer for the hook self-test (1.1.0 shape: port and marker from config.json)"""\n'
				  'health_path = "/api/health"\n'
				  'default_port = config.get("viewer_port")\n')


@contextmanager
def scratch_root():
	"""A fresh directory under <this project>/build/hooks/tickets/selftest/, removed afterwards together with
	any parent directory this call had to create."""
	runtime = paths.runtime_dir(paths.FILE_ROOT)
	base = os.path.join(runtime, "selftest")
	chain = []
	d = base
	while d != paths.FILE_ROOT and not os.path.isdir(d):
		chain.append(d)
		d = os.path.dirname(d)
	os.makedirs(base, exist_ok=True)
	try:
		with tempfile.TemporaryDirectory(prefix="t_", dir=base) as tmp:
			yield tmp
	finally:
		for d in chain:  # deepest first
			try:
				os.rmdir(d)
			except OSError:
				pass


def write_stub_project(root, port, service, config=None, tool="tools/tickets"):
	"""A minimal 1.0.0-shape project at `root`: <tool>/tickets.py and a serve.py carrying the three constants,
	and optionally a .claude/tickets/config.json."""
	write_text(os.path.join(root, tool, "tickets.py"), '"""stub CLI"""\n')
	write_text(os.path.join(root, tool, "serve.py"), SERVE_STUB_100 % (port, service))
	if config is not None:
		write_config(root, config)


def write_stub_project_110(root, config, tool="src/tools/tickets"):
	"""A minimal 1.1.0-shape project: <tool>/tickets.py, a serve.py with no port or marker constant, and the
	config.json that carries them."""
	write_text(os.path.join(root, tool, "tickets.py"), '"""stub CLI"""\n')
	write_text(os.path.join(root, tool, "serve.py"), SERVE_STUB_110)
	write_config(root, config)


@contextmanager
def http_server(body, status=200):
	"""A loopback HTTP server answering every GET with `body` (JSON-encoded unless bytes); yields its port."""
	payload = body if isinstance(body, bytes) else json.dumps(body).encode("ascii")

	class Handler(BaseHTTPRequestHandler):
		def do_GET(self):
			self.send_response(status)
			self.send_header("Content-Type", "application/json")
			self.send_header("Content-Length", str(len(payload)))
			self.end_headers()
			self.wfile.write(payload)

		def log_message(self, *_args):
			pass

	srv = HTTPServer(("127.0.0.1", 0), Handler)
	thread = threading.Thread(target=srv.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
	thread.start()
	try:
		yield srv.server_address[1]
	finally:
		srv.shutdown()
		srv.server_close()


@contextmanager
def silent_listener():
	"""A loopback socket that accepts connections and never answers; yields its port."""
	sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
	sock.bind(("127.0.0.1", 0))
	sock.listen(8)
	try:
		yield sock.getsockname()[1]
	finally:
		sock.close()


def closed_port():
	"""A loopback port that was free a moment ago (bound, then released)."""
	sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
	sock.bind(("127.0.0.1", 0))
	port = sock.getsockname()[1]
	sock.close()
	return port
