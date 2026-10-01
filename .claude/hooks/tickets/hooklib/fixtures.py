"""Self-test fixtures shared by rule modules: a throwaway project root under the system temp folder (never
inside this package or the project it sits in, so a staged copy that is not installed yet can be self-tested
without changing it), stub projects in the 1.0.0 and 1.1.0 shapes, and loopback servers for the viewer probe.
Used only by `--self-test`, never by a live hook call."""
import json
import os
import re
import shutil
import socket
import sys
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


SCRATCH_PREFIX = "tickets-selftest-"
# the parent folders that make HOOKS_DIR part of a real tree: an installed copy (<project>/.claude/hooks/tickets)
# or a release export (<export>/payload/dot-claude/hooks/tickets); anywhere else only the folder itself counts
TREE_SHAPES = ((".claude", "hooks", "tickets"), ("dot-claude", "hooks", "tickets"))
LOCAL_HOSTS = ("localhost", "127.0.0.1")
ADMIN_SHARE = re.compile(r"^\\\\([^\\]+)\\([A-Za-z])\$(\\.*)?\Z")


class ScratchRefused(Exception):
	"""The self-test cannot get a scratch folder outside this package: selftest.main() prints the message as
	one ASCII line and exits 2, before or instead of running any case."""


def ascii_path(p):
	return str(p).encode("ascii", "backslashreplace").decode("ascii")


def unverbatim(p):
	"""`p` without a Windows `\\\\?\\` or `\\\\.\\` prefix: `\\\\?\\C:\\x` is `C:\\x`, `\\\\?\\UNC\\h\\s` is `\\\\h\\s`.
	Any other path is returned as given."""
	p = str(p)
	if os.name != "nt" or not p.startswith(("\\\\?\\", "\\\\.\\", "//?/", "//./")):
		return p
	rest = p[4:]
	if rest[:4].upper() in ("UNC\\", "UNC/"):
		return "\\\\" + rest[4:]
	return rest


def norm_text(p):
	"""`p` as a comparable string, from the text alone (the filesystem is never touched): no `\\\\?\\` prefix, this
	machine's admin shares (`\\\\localhost\\c$\\x`, `\\\\127.0.0.1\\c$`, `\\\\<hostname>\\c$`) as drive paths,
	normalized, case-folded on Windows, and with no trailing separator, so `\\\\host\\share\\` equals
	`\\\\host\\share` and `C:\\` equals `C:`."""
	p = os.path.normpath(unverbatim(p))
	if os.name == "nt":
		m = ADMIN_SHARE.match(p)
		if m and m.group(1).lower() in LOCAL_HOSTS + (socket.gethostname().lower(),):
			p = m.group(2).upper() + ":" + (m.group(3) or "\\")
		p = os.path.normcase(p)
	return p.rstrip("\\/")


def canonical(p):
	"""norm_text() of `p`'s real path: 8.3 short names, links and `..` resolved."""
	return norm_text(os.path.realpath(unverbatim(p)))


def inside(path, root):
	"""True when `path` is `root` or lies under it (both canonical())."""
	p, r = canonical(path), canonical(root)
	return p == r or p.startswith(r + os.sep)


def protected_roots(hooks_dir=None):
	"""The folders the self-test must never write in: this package's own folder, and the tree it sits in when
	its parents have a known shape (TREE_SHAPES: the project it is installed in, or an export's payload/). A copy
	staged anywhere else protects only its own folder, never an arbitrary ancestor three levels up. The shape is
	read from the real path, so a start through an 8.3 name or a junction is judged as the folder it reaches."""
	hooks = os.path.realpath(unverbatim(hooks_dir or paths.HOOKS_DIR))
	parts = []
	d = hooks
	for _ in range(3):
		parts.insert(0, os.path.basename(d).lower())
		d = os.path.dirname(d)
	roots = [hooks]
	if tuple(parts) in TREE_SHAPES:
		roots.append(d)
	return roots


def outside_package(path):
	"""True when `path` lies outside every protected_roots() folder."""
	return not any(inside(path, root) for root in protected_roots())


def scratch_base():
	"""The system temp folder (tempfile.gettempdir(), from TMP / TEMP) as a plain real path, the parent of every
	scratch folder. Raises ScratchRefused when there is none, or when it lies inside a protected folder (TMP
	pointing into the package or its project, or tempfile's last-resort fallback to the working directory)."""
	try:
		base = unverbatim(os.path.realpath(unverbatim(tempfile.gettempdir())))
	except (OSError, ValueError) as exc:
		raise ScratchRefused("no usable temp folder (%s); point TMP at a writable folder" % type(exc).__name__)
	for root in protected_roots():
		if inside(base, root):
			raise ScratchRefused("the temp folder %s lies inside %s; point TMP elsewhere"
								 % (ascii_path(base), ascii_path(root)))
	return base


@contextmanager
def scratch_root():
	"""A fresh directory tickets-selftest-* directly under the system temp folder, removed afterwards even when a
	check fails or raises. Nothing is written inside this package or its project. Raises ScratchRefused when the
	temp folder is unusable or lies inside them."""
	base = scratch_base()
	try:
		tmp = tempfile.mkdtemp(prefix=SCRATCH_PREFIX, dir=base)
	except (OSError, ValueError) as exc:
		raise ScratchRefused("cannot create a scratch folder in %s (%s); point TMP at a writable folder"
							 % (ascii_path(base), type(exc).__name__))
	try:
		yield tmp
	finally:
		remove_scratch(tmp, base)


def preflight():
	"""Proves the scratch base usable before any case runs: one scratch folder with a nested file, removed.
	Raises ScratchRefused when it is not."""
	with scratch_root() as tmp:
		try:
			write_text(os.path.join(tmp, "a", "b", "c.txt"), "x")
		except (OSError, ValueError) as exc:
			raise ScratchRefused("cannot write in a scratch folder under %s (%s); point TMP at a writable folder"
								 % (ascii_path(os.path.dirname(tmp)), type(exc).__name__))


def decline_reason(tmp, base):
	"""Why remove_scratch() must not delete `tmp`, or None when it may: `tmp` must be a real directory (not a
	link or a junction) named tickets-selftest-* directly under `base`, and outside every protected folder."""
	is_junction = getattr(os.path, "isjunction", None)
	if canonical(os.path.dirname(tmp)) != canonical(base):
		return "not directly under the temp folder"
	if not os.path.basename(tmp).startswith(SCRATCH_PREFIX):
		return "not a %s* folder" % SCRATCH_PREFIX
	if not outside_package(tmp):
		return "inside this package or its project"
	if os.path.islink(tmp) or (is_junction is not None and is_junction(tmp)):
		return "a link, not a folder"
	if not os.path.isdir(tmp):
		return "not a folder"
	return None


def remove_scratch(tmp, base):
	"""Deletes `tmp`, the folder scratch_root() created, and nothing else (decline_reason()). Whenever it leaves
	the folder, declined or not removable (a file still held open), it names it on stderr; the folder stays in
	the temp folder, never in the project. Returns True when `tmp` is gone."""
	if not os.path.lexists(tmp):
		return True
	why = decline_reason(tmp, base)
	if why is None:
		shutil.rmtree(tmp, ignore_errors=True)
		if not os.path.lexists(tmp):
			return True
		why = "could not remove it (a file still held open?)"
	sys.stderr.write("self-test: left %s: %s\n" % (ascii_path(tmp), why))
	return False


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
