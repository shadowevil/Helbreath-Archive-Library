"""Ticket viewer service: serves the read-only ticket site from the repo.

    python tools/tickets/serve.py               ensure it is running (idempotent), print the URLs
    python tools/tickets/serve.py --local-only  same, bound to 127.0.0.1 only (no firewall prompt)
    python tools/tickets/serve.py --stop        stop the recorded server (its PID only)
    python tools/tickets/serve.py --foreground  run in this console (debugging)

A plain start answers at once when our server already holds the port; otherwise it starts itself
DETACHED (no console window, survives the calling shell) and records its PID in
build/tickets/serve.pid. VIEW ONLY: GET on a fixed route table, nothing else; tickets are read fresh
from .claude/tickets on every /api/tickets request, and /api/events pushes a version to open pages
whenever a ticket file changes. Rules: .claude/docs/tickets.md.
"""

import argparse
import hashlib
import http.server
import ipaddress
import json
import os
import signal
import socket
import subprocess
import sys
import time
import urllib.request
from datetime import datetime, timezone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tickets as ticket_store  # noqa: E402 - the sibling module, found through the path above

viewer_dir = os.path.dirname(os.path.abspath(__file__))
repo_root = ticket_store.repo_root
state_dir = os.path.join(repo_root, "build", "tickets")
pid_path = os.path.join(state_dir, "serve.pid")
log_path = os.path.join(state_dir, "serve.log")
default_tickets_dir = ticket_store.tickets_dir

# Clear of the Helbreath (18480) and hba-workshop (18490) ticket viewers, the Workbench MCP server
# (4000) and the Agentic Kanban board (8787/8788).
default_port = 18500
lan_bind = "0.0.0.0"
local_bind = "127.0.0.1"
# Returned by /api/health so a start or a stop can tell our server from anything else on the port.
service_marker = "hba-lib-tickets"
health_path = "/api/health"
health_timeout_seconds = 1.5
events_path = "/api/events"
# How often a live page's stream checks the ticket folder for edits.
watch_poll_seconds = 1.0
# A comment line this often keeps an idle stream open and finds pages that have gone away.
heartbeat_seconds = 15.0
# The browser waits this long before reconnecting a dropped stream.
reconnect_ms = 3000
# A detached start is ready within a second on this machine; wait up to this before giving up.
start_wait_seconds = 8.0
start_poll_seconds = 0.2
# The log is a debugging aid only; start it fresh when it grows past this.
log_cap_bytes = 512 * 1024
# Windows process creation flags (winbase.h): no console, own process group.
detached_process = 0x00000008
create_new_process_group = 0x00000200
create_no_window = 0x08000000

content_types = {
	".html": "text/html; charset=utf-8",
	".js": "text/javascript; charset=utf-8",
	".css": "text/css; charset=utf-8",
	".webmanifest": "application/manifest+json; charset=utf-8",
	".png": "image/png",
}

# The whole site. Anything not listed is a 404: no directory listing and nothing a crafted path
# (../, %2e%2e, backslashes) can reach, because a request is matched exactly, never joined to a path.
routes = {
	"/": os.path.join(viewer_dir, "index.html"),
	"/index.html": os.path.join(viewer_dir, "index.html"),
	"/app.js": os.path.join(viewer_dir, "app.js"),
	"/style.css": os.path.join(viewer_dir, "style.css"),
	"/manifest.webmanifest": os.path.join(viewer_dir, "manifest.webmanifest"),
	"/icons/icon-192.png": os.path.join(viewer_dir, "icons", "icon-192.png"),
	"/icons/icon-512.png": os.path.join(viewer_dir, "icons", "icon-512.png"),
	"/icons/apple-touch-icon.png": os.path.join(viewer_dir, "icons", "apple-touch-icon.png"),
	"/lib/marked.min.js": os.path.join(viewer_dir, "lib", "marked", "marked.umd.min.js"),
	"/lib/purify.min.js": os.path.join(viewer_dir, "lib", "dompurify", "purify.min.js"),
}

# Scripts only from this origin (so a <script> that slipped past DOMPurify still cannot run);
# markdown images may come from anywhere.
content_security_policy = ("default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
	"img-src 'self' data: http: https:; connect-src 'self'; object-src 'none'; base-uri 'none'; "
	"frame-ancestors 'none'; form-action 'none'")


def utc_now():
	return datetime.now(timezone.utc).replace(microsecond=0).strftime("%Y-%m-%dT%H:%M:%SZ")


def log_line(text):
	os.makedirs(state_dir, exist_ok=True)
	line = "{} {}".format(utc_now(), text)
	with open(log_path, "a", encoding="utf-8", newline="\n") as handle:
		handle.write(line + "\n")
	# Echoed too, so a foreground run (a Claude background task) shows its traffic live.
	if sys.stdout is not None:
		try:
			print(line.encode("ascii", "replace").decode("ascii"), flush=True)
		except (OSError, ValueError):
			pass


def tickets_payload():
	tickets, problems = ticket_store.load_all()
	try:
		tags = ticket_store.load_tags()
	except (OSError, ValueError) as error:
		tags = {}
		problems.append("tags.json: unreadable ({})".format(error))
	return {"generated": utc_now(), "tags": tags, "tickets": tickets, "problems": problems}


def tickets_version():
	"""A digest of every file's name, size and mtime in the ticket folder: it changes whenever a ticket does."""
	entries = []
	try:
		with os.scandir(ticket_store.tickets_dir) as scan:
			for entry in scan:
				if entry.is_file():
					stat = entry.stat()
					entries.append("{}|{}|{}".format(entry.name, stat.st_size, stat.st_mtime_ns))
	except OSError:
		return "unreadable"
	entries.sort()
	return hashlib.sha1("\n".join(entries).encode("utf-8")).hexdigest()


class viewer_handler(http.server.BaseHTTPRequestHandler):
	server_version = "wb-tickets"
	sys_version = ""

	def send_body(self, status, body, content_type, cache):
		self.send_response(status)
		self.send_header("Content-Type", content_type)
		self.send_header("Content-Length", str(len(body)))
		self.send_header("Cache-Control", cache)
		self.send_header("X-Content-Type-Options", "nosniff")
		self.send_header("Referrer-Policy", "no-referrer")
		self.send_header("Content-Security-Policy", content_security_policy)
		self.end_headers()
		self.wfile.write(body)

	def send_json(self, value):
		body = json.dumps(value, ensure_ascii=False).encode("utf-8")
		self.send_body(200, body, "application/json; charset=utf-8", "no-store")

	def stream_events(self):
		"""Server-sent events: a 'tickets' event carrying the folder version on connect and on every change."""
		self.send_response(200)
		self.send_header("Content-Type", "text/event-stream; charset=utf-8")
		self.send_header("Cache-Control", "no-store")
		self.send_header("X-Content-Type-Options", "nosniff")
		self.send_header("Content-Security-Policy", content_security_policy)
		self.end_headers()
		last_version = None
		quiet_seconds = 0.0
		try:
			self.wfile.write("retry: {}\n\n".format(reconnect_ms).encode("ascii"))
			while True:
				version = tickets_version()
				if version != last_version:
					self.wfile.write("event: tickets\ndata: {}\n\n".format(version).encode("ascii"))
					last_version = version
					quiet_seconds = 0.0
				elif quiet_seconds >= heartbeat_seconds:
					self.wfile.write(b": keep-alive\n\n")
					quiet_seconds = 0.0
				self.wfile.flush()
				time.sleep(watch_poll_seconds)
				quiet_seconds += watch_poll_seconds
		except OSError:
			# The page closed or the network dropped; the browser reconnects on its own.
			return

	def do_GET(self):
		path = self.path.split("?", 1)[0].split("#", 1)[0]
		if path == "/api/tickets":
			self.send_json(tickets_payload())
			return
		if path == events_path:
			self.stream_events()
			return
		if path == health_path:
			self.send_json({"service": service_marker, "pid": os.getpid(), "bind": self.server.bind_address})
			return
		target = routes.get(path)
		if target is None or not os.path.isfile(target):
			self.send_body(404, b"not found\n", "text/plain; charset=utf-8", "no-store")
			return
		with open(target, "rb") as handle:
			body = handle.read()
		content_type = content_types.get(os.path.splitext(target)[1], "application/octet-stream")
		# no-cache = revalidate every time, so an edited viewer shows on refresh.
		self.send_body(200, body, content_type, "no-cache")

	def refuse(self):
		self.send_response(405)
		self.send_header("Allow", "GET")
		self.send_header("Content-Length", "0")
		self.end_headers()

	do_HEAD = refuse
	do_POST = refuse
	do_PUT = refuse
	do_PATCH = refuse
	do_DELETE = refuse
	do_OPTIONS = refuse
	do_TRACE = refuse
	do_CONNECT = refuse

	def log_message(self, format, *args):
		log_line("{} {}".format(self.address_string(), format % args))


class viewer_server(http.server.ThreadingHTTPServer):
	daemon_threads = True
	# Never share the port with a second server (Windows allows a silent double bind otherwise).
	allow_reuse_address = False

	def __init__(self, bind_address, port):
		self.bind_address = bind_address
		super().__init__((bind_address, port), viewer_handler)


def lan_addresses():
	"""Private IPv4 addresses of this PC, the default-route adapter first."""
	found = []
	probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
	try:
		# connect() on UDP only picks the outgoing interface; nothing is sent.
		probe.connect(("192.0.2.1", 9))
		found.append(probe.getsockname()[0])
	except OSError:
		pass
	finally:
		probe.close()
	try:
		for entry in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
			found.append(entry[4][0])
	except OSError:
		pass
	result = []
	for text in found:
		address = ipaddress.ip_address(text)
		if address.is_private and not address.is_loopback and not address.is_link_local and text not in result:
			result.append(text)
	return result


def print_urls(port, bind_address):
	print("ticket viewer: http://127.0.0.1:{}/".format(port))
	if bind_address == lan_bind:
		addresses = lan_addresses()
		for address in addresses:
			print("on the LAN:    http://{}:{}/".format(address, port))
		if not addresses:
			print("on the LAN:    no private IPv4 address found on this PC")
	else:
		print("LAN access:    off (bound to 127.0.0.1; start without --local-only for the phone)")


def health(port):
	try:
		with urllib.request.urlopen("http://127.0.0.1:{}{}".format(port, health_path),
				timeout=health_timeout_seconds) as response:
			value = json.loads(response.read().decode("utf-8"))
	except (OSError, ValueError):
		return None
	if isinstance(value, dict) and value.get("service") == service_marker:
		return value
	return {}


def port_taken(port):
	probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
	probe.settimeout(health_timeout_seconds)
	try:
		return probe.connect_ex(("127.0.0.1", port)) == 0
	finally:
		probe.close()


def read_pid_file():
	try:
		with open(pid_path, "r", encoding="utf-8") as handle:
			return json.load(handle)
	except (OSError, ValueError):
		return None


def write_pid_file(pid, port, bind_address):
	os.makedirs(state_dir, exist_ok=True)
	record = {"pid": pid, "port": port, "bind": bind_address, "script": os.path.abspath(__file__),
		"started": utc_now()}
	with open(pid_path, "w", encoding="utf-8", newline="\n") as handle:
		json.dump(record, handle, indent=2)
		handle.write("\n")


def remove_pid_file():
	if os.path.isfile(pid_path):
		os.remove(pid_path)


def command_line_of(pid):
	"""The process's command line (Windows, through CIM), or '' when it is gone or unreadable."""
	if os.name != "nt":
		try:
			with open("/proc/{}/cmdline".format(int(pid)), "rb") as handle:
				return handle.read().replace(b"\0", b" ").decode("utf-8", "replace")
		except OSError:
			return ""
	query = "(Get-CimInstance Win32_Process -Filter 'ProcessId={}').CommandLine".format(int(pid))
	try:
		result = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", query],
			capture_output=True, text=True, timeout=20, creationflags=create_no_window)
	except (OSError, subprocess.SubprocessError):
		return ""
	return result.stdout.strip()


def ensure_running(port, bind_address):
	status = health(port)
	if status:
		print("already serving (pid {}, bound to {})".format(status.get("pid"), status.get("bind")))
		if status.get("bind") != bind_address:
			print("note: it is bound to {}; run --stop, then start again to change that".format(status.get("bind")))
		print_urls(port, status.get("bind"))
		return 0
	if status is not None or port_taken(port):
		print("ERROR port {} is held by something that is not the ticket viewer; not starting".format(port))
		return 1
	os.makedirs(state_dir, exist_ok=True)
	if os.path.isfile(log_path) and os.path.getsize(log_path) > log_cap_bytes:
		os.remove(log_path)
	arguments = [sys.executable, os.path.abspath(__file__), "--foreground", "--port", str(port)]
	if bind_address == local_bind:
		arguments.append("--local-only")
	if ticket_store.tickets_dir != default_tickets_dir:
		arguments += ["--data-dir", ticket_store.tickets_dir]
	options = {"stdin": subprocess.DEVNULL, "stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL,
		"cwd": state_dir, "close_fds": True}
	if os.name == "nt":
		options["creationflags"] = detached_process | create_new_process_group | create_no_window
	else:
		options["start_new_session"] = True
	child = subprocess.Popen(arguments, **options)
	write_pid_file(child.pid, port, bind_address)
	deadline = time.monotonic() + start_wait_seconds
	while time.monotonic() < deadline:
		status = health(port)
		if status and status.get("pid") == child.pid:
			print("started (pid {}, bound to {})".format(child.pid, bind_address))
			print_urls(port, bind_address)
			return 0
		if child.poll() is not None:
			break
		time.sleep(start_poll_seconds)
	remove_pid_file()
	print("ERROR the server did not come up; see {}".format(os.path.relpath(log_path, repo_root)))
	return 1


def stop():
	record = read_pid_file()
	if not record:
		print("nothing recorded in {}; nothing stopped".format(os.path.relpath(pid_path, repo_root)))
		return 0
	pid = int(record.get("pid", 0))
	status = health(int(record.get("port", default_port)))
	confirmed = bool(status) and status.get("pid") == pid
	if not confirmed:
		command_line = command_line_of(pid)
		if not command_line:
			remove_pid_file()
			print("recorded pid {} is not running; cleared the pid file".format(pid))
			return 0
		# A detached start passes this script's absolute path, so a match is our server and nothing else.
		confirmed = os.path.abspath(__file__).lower() in command_line.lower()
	if not confirmed:
		print("ERROR recorded pid {} is not this ticket server; not stopping it".format(pid))
		return 1
	os.kill(pid, signal.SIGTERM)
	remove_pid_file()
	print("stopped the ticket viewer (pid {})".format(pid))
	return 0


def run_foreground(port, bind_address):
	server = viewer_server(bind_address, port)
	# Recorded here too, so --stop and the idempotent start also know a foreground run.
	write_pid_file(os.getpid(), port, bind_address)
	log_line("serving on {}:{} (pid {})".format(bind_address, port, os.getpid()))
	if sys.stdout is not None:
		try:
			print_urls(port, bind_address)
			print("Ctrl+C to stop")
		except (OSError, ValueError):
			pass
	try:
		server.serve_forever()
	except KeyboardInterrupt:
		pass
	finally:
		server.server_close()
		log_line("stopped (pid {})".format(os.getpid()))
		remove_pid_file()
	return 0


def use_data_dir(path):
	ticket_store.tickets_dir = path
	ticket_store.tags_path = os.path.join(path, "tags.json")
	ticket_store.schema_path = os.path.join(path, "ticket.schema.json")


def main():
	parser = argparse.ArgumentParser(description="hba-lib ticket viewer (read-only).")
	parser.add_argument("--port", type=int, default=default_port)
	parser.add_argument("--local-only", action="store_true", help="bind 127.0.0.1 instead of the LAN")
	parser.add_argument("--foreground", action="store_true", help="run in this console")
	parser.add_argument("--stop", action="store_true", help="stop the recorded server")
	parser.add_argument("--data-dir", help="serve tickets from this directory instead (a test fixture)")
	args = parser.parse_args()
	if args.data_dir:
		use_data_dir(os.path.abspath(args.data_dir))
	bind_address = local_bind if args.local_only else lan_bind
	if args.stop:
		return stop()
	if args.foreground:
		return run_foreground(args.port, bind_address)
	return ensure_running(args.port, bind_address)


if __name__ == "__main__":
	sys.exit(main())
