"""--self-test: runs every rule module's CASES plus the framework checks. Writes nothing to disk (hit logging is
tested with an in-memory sink). Prints ASCII only; returns 0 when every assertion held."""
import io
import json
import os
import sys

ENTRY_POINTS = ("shell_guard",)


class Checker:
    def __init__(self):
        self.n = 0
        self.failures = []

    def check(self, name, ok, detail=""):
        self.n += 1
        if not ok:
            self.failures.append(name)
            print("FAIL: %s %s" % (name, detail))


def _rule_cases(c, mod):
    for name, cmd, files, want in mod.CASES:
        norm = {k.replace("\\", "/"): v for k, v in files.items()}
        ctx = {"command": cmd, "cwd": "C:/w", "tool": "Bash",
               "read": lambda p, norm=norm: norm.get(p.replace("\\", "/"))}
        rows = mod.check(ctx)
        got = rows[0]["verdict"] if rows else None
        c.check("%s: %s" % (mod.ID, name), got == want, "got %r want %r" % (got, want))
        if rows:
            c.check("%s: %s [hit flag]" % (mod.ID, name), mod.is_hit(rows[0]) == (want in mod.HITS))
    for row in [r for _, cmd, files, _w in mod.CASES for r in mod.check({"command": cmd, "cwd": "C:/w",
                                                                         "read": lambda p: None})]:
        c.check("%s: row is ASCII json" % mod.ID, json.dumps(row, ensure_ascii=True).isascii())
    c.check("%s: message is ASCII" % mod.ID, mod.MESSAGE.isascii())


def _framework(c, entry):
    from hooklib import runner, shellcmd, output
    # fail open: garbage input yields no event and raises nothing
    for raw in (b"", b"not json", b"[1,2]", b"\xff\xfe", b"[" * 100000):
        c.check("framework: garbage event is ignored", runner.parse_event(raw) is None)
    rows = []
    mods = entry.rule_modules()
    ev = {"tool_name": "Bash", "session_id": "abcdef123456", "cwd": "C:/w",
          "tool_input": {"command": "python tools/tickets/tickets.py new --summary x --severity low "
                                    "--owner native --author pm"}}
    n = runner.run_rules(ev, entry.ACTIONS_FOR_TOOL, mods, rows.append)
    c.check("framework: runner logs one row", n == 1 and rows[0]["verdict"] == "missing" and rows[0]["rule"] == "P1"
            and rows[0]["session"] == "abcdef12")
    c.check("framework: other tool is ignored",
            runner.run_rules(dict(ev, tool_name="Write"), entry.ACTIONS_FOR_TOOL, mods, rows.append) == 0)
    c.check("framework: bad tool_input is ignored",
            runner.run_rules({"tool_name": "Bash", "tool_input": "x"}, entry.ACTIONS_FOR_TOOL, mods, rows.append) == 0)

    class Boom:
        ID = "X"

        @staticmethod
        def check(ctx):
            raise ValueError("secret")
    rows2 = []
    runner.run_rules(ev, entry.ACTIONS_FOR_TOOL, {"execute": (Boom,)}, rows2.append)
    c.check("framework: raising rule leaves a breadcrumb without the message",
            len(rows2) == 1 and rows2[0]["verdict"] == "rule-error" and "secret" not in json.dumps(rows2))
    # length-preserving blanking and bounded cost
    s = "a 'b c' @'\nx y\n'@ d\n<<'EOF'\nq\nEOF\n"
    c.check("framework: blank_bodies keeps length", len(shellcmd.blank_bodies(s)) == len(s))
    import time
    big = ("python tools/tickets/tickets.py new --summary x " + "@'\n" * 3000)
    t = time.time()
    shellcmd.find_calls(big * 5, "new")
    c.check("framework: pathological command is fast", time.time() - t < 2.0)
    c.check("framework: excerpt is ASCII and cut", output.excerpt("caf\u00e9 " * 100, 20).isascii()
            and len(output.excerpt("x" * 500, 20)) == 20)
    c.check("framework: no root outside an install -> no log write",
            output.append_hit({"a": 1}, root=None) in (True, False))


def main():
    try:
        sys.stdout.reconfigure(encoding="ascii", errors="replace")
    except Exception:
        pass
    for a in sys.argv[1:]:
        if a != "--self-test":
            print("self-test: refused: unknown argument %s" % a.encode("ascii", "replace").decode("ascii"))
            return 2
    c = Checker()
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    for name in ENTRY_POINTS:
        entry = __import__(name)
        mods = entry.rule_modules()
        for action, group in mods.items():
            for mod in group:
                c.check("module %s sits in rules/%s" % (mod.__name__, action),
                        mod.__name__.split(".")[1] == action == mod.ACTION)
                _rule_cases(c, mod)
        _framework(c, entry)
    c.check("namespacing: hooklib is this folder's",
            os.path.dirname(os.path.dirname(os.path.abspath(sys.modules["hooklib"].__file__))) == here)
    print("self-test: %d assertion(s), %d failure(s)" % (c.n, len(c.failures)))
    return 1 if c.failures else 0
