"""The `--self-test` collector: every rule module named by the entry points' rule_modules() runs its own
checks, then the checks that span modules - every message is ASCII, ENFORCE holds only ids the user chose,
the library is the one in this folder (never a project's own .claude/hooks/hooklib), a rule module that raises
is isolated (no output, one breadcrumb carrying the exception type but never its message), a logged sample
never carries a secret, a hostile JSON file reads as None, and the scratch folders lie outside this package
and its project, are removed even when a case raises, and are refused (one line, exit 2) rather than put
inside them. The reported count is the number of assertions actually made. Any entry point runs it,
installed or from a copy staged in any folder (it writes nothing inside either; -B, and the entry point
itself, keep __pycache__ out):

	python -I -S -B .claude/hooks/tickets/prompt_guard.py --self-test
"""
import json
import os
import sys
import time
import types

import hooklib
from hooklib import fixtures
from hooklib import jsonfile
from hooklib import output
from hooklib import paths
from hooklib import runner
from hooklib.policy import ENFORCE, USER_ENFORCED


ENTRY_POINTS = ("prompt_guard", "write_guard", "shell_guard")

# (text, secrets that must not survive in the sample, text that must survive)
REDACT_CASES = [
	("curl -H 'Authorization: Bearer abcDEF123456ghiJKL789xyz' https://api.example.test/x",
	 ["abcDEF123456ghiJKL789xyz"], "curl -H"),
	("curl -H \"Authorization: Basic dXNlcjpwYXNzd29yZA==\" http://127.0.0.1/", ["dXNlcjpwYXNzd29yZA"], "curl"),
	("export GITHUB_TOKEN=ghp_AbCdEf1234567890AbCdEf1234567890abcd && make", ["ghp_AbCdEf", "1234567890abcd"], "make"),
	("mysql --password=hunter2 -u root db", ["hunter2"], "-u root db"),
	("tool --token s3cr3t --verbose", ["s3cr3t"], "--verbose"),
	("$env:API_KEY = 'xyzzy-plugh'; python run.py", ["xyzzy-plugh"], "python run.py"),
	("git clone https://user:pa55word@git.example.test/repo.git", ["pa55word"], "user:"),
	('{"client_secret": "abc", "name": "n"}', ['"abc"'], '"name": "n"'),
	("New-Object PSCredential('u', (ConvertTo-SecureString -String 'Pw1!' -AsPlainText)) -Password 'Pw2!'",
	 ["Pw2!"], "New-Object"),
	("echo Zm9vYmFyQmF6cXV4c2VjcmV0MTIzNDU2Nzg5MA/QmF6cXV4c2VjcmV0MTIzNDU2 | base64 -d",
	 ["Zm9vYmFyQmF6cXV4c2VjcmV0MTIzNDU2Nzg5MA"], "base64 -d"),
	("aws configure set aws_secret_access_key wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY",
	 ["wJalrXUtnFEMI", "bPxRfiCYEXAMPLEKEY"], "aws configure"),
	("SESSION_ID=0123456789abcdef0123456789abcdef python x.py", ["0123456789abcdef"], "python x.py"),
]
# (text that must come through unchanged)
KEEP_CASES = [
	"cp a.py tools/tickets/serve.py",
	"python tools/tickets/tickets.py set TK-0002 --status done --author pm",
	"git log --oneline 7aeed49",
	"rules.write.t2_ticket_system_fork evaluate_tool RuntimeError",
	"C:\\Users\\Someone\\AppData\\Local\\Programs\\Python\\Python313\\python.exe -I -S x.py",
	"/c/Users/Someone/AppData/Local/Programs/Python/Python313/python.exe",
	"reset the password tokens for the keyboard author",
	"resume the codec work after lunch",
]


def collect_modules():
	"""Every rule module, once, in entry-point order - from the same rule_modules() the hooks run."""
	import importlib
	seen = []
	for name in ENTRY_POINTS:
		for mods in importlib.import_module(name).rule_modules().values():
			for mod in mods:
				if mod not in seen:
					seen.append(mod)
	return seen


def scratch_checks(ck):
	"""The scratch folders: outside this package and its project (a staged copy stays unchanged), removed
	afterwards also when a case raises, a refusal instead of a write into a protected folder, and a note whenever
	one is left."""
	import io
	import tempfile
	ok = ck.check
	j = os.path.join
	with fixtures.scratch_root() as root:
		fixtures.write_text(j(root, "build", "hooks", "tickets", "x.txt"), "x")
		ok(fixtures.outside_package(root), "the scratch folder %s lies inside %s"
		   % (output.ascii_text(root), output.ascii_text(fixtures.protected_roots())))
	ok(not os.path.exists(root), "the scratch folder was not removed: %s" % output.ascii_text(root))
	try:
		with fixtures.scratch_root() as root:
			fixtures.write_text(j(root, "a", "b.txt"), "x")
			raise RuntimeError("forced")
	except RuntimeError:
		pass
	ok(not os.path.exists(root), "the scratch folder survived a raising case: %s" % output.ascii_text(root))

	# what is protected: the package folder always; the tree above it only in an installed or exported shape, so
	# a copy staged in any plain folder runs (never an arbitrary ancestor three levels up)
	for hooks, tree in ((j("S", "stage", "hooks", "tickets"), None), (j("S", "stage", "tickets"), None),
						(j("S", "tickets"), None), (j("P", ".claude", "hooks", "tickets"), "P"),
						(j("P", ".Claude", "Hooks", "Tickets"), "P"),
						(j("X", "payload", "dot-claude", "hooks", "tickets"), j("X", "payload")),
						(j("S", "claude", "hooks", "tickets"), None),
						(j("P", "x", "..", ".claude", "hooks", "tickets"), "P")):
		# the shape is read from the real path (8.3 names, junctions and `..` resolved)
		want = [os.path.realpath(hooks)] + ([os.path.realpath(tree)] if tree else [])
		got = fixtures.protected_roots(hooks)
		ok(got == want, "protected_roots(%r) = %r, want %r" % (hooks, got, want))

	# trailing separators, verbatim prefixes and this machine's admin shares compare equal (text only)
	if os.name == "nt":
		host = __import__("socket").gethostname()
		for a, b in (("\\\\host\\share\\", "\\\\host\\share"), ("C:\\", "C:"),
					 (os.path.dirname("\\\\host\\share\\tickets-selftest-x"), "\\\\host\\share"),
					 (os.path.dirname("C:\\tickets-selftest-x"), "C:\\"),
					 ("\\\\?\\C:\\Temp\\X", "c:\\temp\\x"), ("\\\\?\\UNC\\host\\share\\x", "\\\\host\\share\\x"),
					 ("\\\\.\\C:\\x", "C:\\x"), ("\\\\localhost\\c$\\Temp", "C:\\Temp"),
					 ("\\\\127.0.0.1\\C$\\Temp\\", "c:\\temp"), ("\\\\%s\\d$\\x" % host, "D:\\x"),
					 ("\\\\localhost\\c$", "C:\\")):
			ok(fixtures.norm_text(a) == fixtures.norm_text(b), "norm_text(%r) != norm_text(%r)" % (a, b))
		ok(fixtures.norm_text("\\\\otherhost\\c$\\x") != fixtures.norm_text("C:\\x"), "another host's share read as local")

	# the temp folder: inside the package -> a clean refusal (nothing created); a verbatim alias of a usable one
	# works; one that cannot hold a folder -> a refusal, not a traceback
	real_tempdir = tempfile.tempdir
	try:
		base = fixtures.scratch_base()
		for label, tmp in (("the package folder", j(paths.HOOKS_DIR, "hooklib")),
						   ("a verbatim alias of it", "\\\\?\\" + j(os.path.realpath(paths.HOOKS_DIR), "hooklib"))):
			if label.startswith("a verbatim") and os.name != "nt":
				continue
			tempfile.tempdir = tmp
			try:
				fixtures.scratch_base()
				why = None
			except fixtures.ScratchRefused as exc:
				why = str(exc)
			ok(why is not None and "\n" not in why and all(ord(c) < 128 for c in why),
			   "a temp folder in %s was not refused cleanly: %r" % (label, why))
		if os.name == "nt":
			tempfile.tempdir = "\\\\?\\" + base
			try:
				with fixtures.scratch_root() as root:
					fixtures.write_text(j(root, "a", "b", "c.txt"), "x")
					made = os.path.isfile(j(root, "a", "b", "c.txt")) and not root.startswith("\\\\?\\")
			except (OSError, fixtures.ScratchRefused):
				made = False
			ok(made, "a \\\\?\\ temp folder did not give a plain, usable scratch folder")
		tempfile.tempdir = real_tempdir
		with fixtures.scratch_root() as root:
			tempfile.tempdir = j(root, "missing", "deeper")
			try:
				with fixtures.scratch_root():
					why = None
			except fixtures.ScratchRefused as exc:
				why = str(exc)
			tempfile.tempdir = real_tempdir
			ok(why is not None and not os.path.exists(j(root, "missing")), "an unusable temp folder was not refused: %r"
			   % (why,))
			# a folder remove_scratch() declines is left and named on stderr
			stray = j(root, fixtures.SCRATCH_PREFIX + "nested")
			os.makedirs(stray)
			real_stderr = sys.stderr
			sys.stderr = captured = io.StringIO()
			try:
				gone = fixtures.remove_scratch(stray, base)
			finally:
				sys.stderr = real_stderr
			note = captured.getvalue()
			ok(not gone and os.path.isdir(stray) and note.startswith("self-test: left ") and "not directly under" in note,
			   "a declined folder was removed or not named: %r" % note)
	finally:
		tempfile.tempdir = real_tempdir
	out = io.StringIO()
	real_stdout = sys.stdout
	sys.stdout = out
	try:
		code = refused(fixtures.ScratchRefused("the temp folder C:\\x lies inside C:\\x;\npoint TMP elsewhere"))
	finally:
		sys.stdout = real_stdout
	text = out.getvalue()
	ok(code == 2 and text.count("\n") == 1 and text.startswith("self-test: refused: ") and all(ord(c) < 128 for c in text),
	   "a refusal is not one ASCII line with exit 2: %r" % text)


def refused(exc):
	"""Prints a ScratchRefused as one ASCII line; the self-test's exit code is 2."""
	text = str(exc).replace("\r", " ").replace("\n", " ")
	print("self-test: refused: " + text.encode("ascii", "backslashreplace").decode("ascii"))
	return 2


def framework_checks(ck, modules):
	ok = ck.check
	msgs = {}
	for mod in modules:
		msgs.update(mod.MSG)
	for rid, msg in msgs.items():
		ok(all(ord(ch) < 128 for ch in msg), "%s message is not ASCII" % rid)
	ok(ENFORCE <= USER_ENFORCED, "ENFORCE holds an id the user did not choose to enforce")

	# namespacing: the library and the rules are this folder's, whatever else is on sys.path
	here = os.path.normcase(paths.HOOKS_DIR)
	ok(os.path.normcase(os.path.dirname(os.path.dirname(os.path.abspath(hooklib.__file__)))) == here,
	   "hooklib was imported from %s, not from this folder" % output.ascii_text(hooklib.__file__))
	ok(all(os.path.normcase(os.path.abspath(m.__file__)).startswith(here + os.sep) for m in modules),
	   "a rule module was imported from outside this folder")
	ok(os.path.normcase(os.path.abspath(sys.path[0])) == here, "this folder is not first on sys.path")
	ok(paths.runtime_dir("R").replace("\\", "/") == "R/build/hooks/tickets", "runtime dir is not build/hooks/tickets")

	scratch_checks(ck)

	# a logged sample never carries a secret; ordinary commands and paths come through
	for text, secrets, keep in REDACT_CASES:
		got = output.sample_text(text)
		ok(not any(s in got for s in secrets) and keep in got and output.MASK in got,
		   "redact(%r) = %r" % (text[:40], got))
	for text in KEEP_CASES:
		got = output.sample_text(text)
		ok(got == output.excerpt(text), "over-masked %r -> %r" % (text[:40], got))
	# masking happens before the cut: a secret straddling the excerpt limit leaves no fragment
	pad = "x " * ((output.EXCERPT_MAX - 20) // 2)
	got = output.sample_text(pad + "--password=CorrectHorseBatteryStaple1234567890 tail")
	ok("Correct" not in got and len(got) <= output.EXCERPT_MAX, "a secret at the cut left a fragment: %r" % got[-40:])
	got = output.sample_text(pad + "k " + "aB3dE5fG7hJ9kL1mN2pQ4rS6tU8vW0xYz")
	ok("aB3dE" not in got, "a key at the cut left a fragment: %r" % got[-40:])
	started = time.perf_counter()
	got = output.sample_text("--token=" + "a" * 5000000)
	ok((time.perf_counter() - started) < 1.0 and "aaaa" not in got, "a 5 MB sample was slow or leaked")

	# the isolation of a raising module, and hostile JSON files
	def boom(*_args):
		raise RuntimeError("secret detail")
	broken = types.SimpleNamespace(__name__="rules.x.broken", evaluate_prompt=boom, log_rows=boom, decide=boom, MSG={})
	half = types.SimpleNamespace(__name__="rules.x.half", evaluate_prompt=lambda _e, _c: [{"x": 1}],
								 log_rows=boom, decide=boom, MSG={})
	with fixtures.scratch_root() as root:
		ctx = {"root": root, "now": time.time(), "kind": "human", "previous": None, "gap_s": None}
		rows, texts = runner.run({}, ctx, [broken, half], enforce=frozenset({"X"}))
		ok(not rows and output.prompt_context(texts) is None, "a raising module produced rows or context")
		try:
			with open(paths.hits_path(root), encoding="ascii") as fh:
				crumbs = [json.loads(line) for line in fh.read().splitlines()]
		except OSError:
			crumbs = []
		samples = sorted(c["sample"][0] for c in crumbs if c.get("rule") == "hook-error")
		ok(samples == ["rules.x.broken evaluate_prompt RuntimeError", "rules.x.half decide RuntimeError",
					   "rules.x.half log_rows RuntimeError"], "breadcrumbs: %r" % (samples,))
		ok(not any("secret detail" in json.dumps(c) for c in crumbs), "a breadcrumb carried the exception message")
		ok(paths.hits_path(root).replace("\\", "/").endswith("/build/hooks/tickets/hits.jsonl"),
		   "the hit log is not under build/hooks/tickets/")

		deep = os.path.join(root, "deep.json")
		fixtures.write_text(deep, "[" * 200000 + "]" * 200000)
		ok(jsonfile.load(deep) is None, "deeply nested JSON did not read as None")
		fixtures.write_text(deep, '{"a": ' * 100000 + "1" + "}" * 100000)
		ok(jsonfile.load_dict(deep, 10 ** 7) == {}, "deeply nested JSON object did not read as {}")
		fixtures.write_text(deep, '{"a": 1')
		ok(jsonfile.load(deep) is None and jsonfile.load(os.path.join(root, "missing.json")) is None,
		   "truncated or missing JSON did not read as None")
		with open(deep, "wb") as fh:
			fh.write(b'{"a": "\xff\xfe"}')
		ok(jsonfile.load(deep) is None, "a file that is not UTF-8 did not read as None")
		with open(deep, "wb") as fh:
			fh.write(b'\xef\xbb\xbf{"id_prefix": "BOM-"}')
		ok(jsonfile.load_dict(deep) == {"id_prefix": "BOM-"}, "a config.json with a UTF-8 BOM was not read")


def main():
	"""Runs every check; exit 0 when all pass, 1 on a failure, 2 when no safe scratch folder can be had (one
	ASCII line, no traceback, nothing written)."""
	try:
		fixtures.preflight()
		return run_all()
	except fixtures.ScratchRefused as exc:
		return refused(exc)


def run_all():
	modules = collect_modules()
	ck = fixtures.Checker("framework")
	n_cases = 0
	failures = []
	per_rule = []
	for mod in modules:
		count, found = mod.run_self_test()
		per_rule.append("%s %d" % (mod.RULE, count))
		n_cases += count
		failures.extend(found)
	framework_checks(ck, modules)
	count, found = ck.result()
	per_rule.append("framework %d" % count)
	n_cases += count
	failures.extend(found)
	n_rules = len({rid for mod in modules for rid in mod.MSG})
	print("self-test: %d assertions (%s), %d rule(s), %d failure(s)"
		  % (n_cases, ", ".join(per_rule), n_rules, len(failures)))
	for f in failures:
		print("  FAIL " + f.encode("ascii", "backslashreplace").decode("ascii"))
	return 0 if not failures else 1
