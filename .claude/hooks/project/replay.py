"""Offline: run the project's rule modules over recorded transcripts and report hits.

    python replay.py [--root <dir> ...] [--recurse] [--cutoff 2026-10-31] [--show hit|ok|unseen|exempt] [--sample N]

Default root: the project's transcript folder (top-level *.jsonl only; --recurse adds subagent transcripts).
Reads only; writes nothing. A body file that no longer exists reads as `unseen`."""
import glob
import json
import os
import random
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rules.execute import p1_ticket_rank as p1  # noqa: E402

DEFAULT_ROOT = r"C:\Users\ShadowEvil\.claude\projects\C--Users-ShadowEvil-source-Helbreath-SDL-hba-lib"


PS_PIPE = re.compile(r"@(['\"])[ \t]*\r?\n(.*?)\r?\n\1@[ \t]*\|[ \t]*(?:Set-Content|Out-File)[ \t]+(?:-\w+[ \t]+)*"
                     r"(?:-(?:LiteralPath|FilePath|Path)[ \t]+)?(['\"]?)([^\s'\"]+)\3", re.S)
BASH_CAT = re.compile(r"cat[ \t]*>[ \t]*(['\"]?)([^\s'\"<]+)\1[ \t]*<<-?[ \t]*(['\"]?)(\w+)\3[^\n]*\n(.*?)\n[ \t]*\4[ \t]*(?:\n|$)", re.S)


def _key(p):
    return p.replace("\\", "/").lower()


def _lookup(files, path):
    k = _key(path)
    if k in files:
        return files[k]
    tail = "/".join(k.split("/")[-3:])
    for fk, v in files.items():
        if fk.endswith(tail):
            return v
    return None


def _record(files, cwd, path, text):
    files[_key(path)] = text
    if cwd and not os.path.isabs(path):
        files[_key(os.path.join(cwd, path))] = text


def events(roots, recurse):
    """Yields (file, ts, cwd, tool, command, files) for every Bash/PowerShell call that mentions tickets.py.
    `files` is what the transcript shows being written before it (Write tool, `cat > f <<EOF`, here-string
    piped to Set-Content): a reconstruction, since the body files are deleted after each filing."""
    for root in roots:
        pat = os.path.join(root, "**", "*.jsonl") if recurse else os.path.join(root, "*.jsonl")
        for f in sorted(glob.glob(pat, recursive=recurse)):
            seen = set()
            files = {}
            for line in open(f, encoding="utf-8", errors="replace"):
                try:
                    o = json.loads(line)
                except ValueError:
                    continue
                c = (o.get("message") or {}).get("content")
                if not isinstance(c, list):
                    continue
                cwd = o.get("cwd") or ""
                for b in c:
                    if not (isinstance(b, dict) and b.get("type") == "tool_use"):
                        continue
                    dup = b.get("id") in seen  # the same call can be recorded on several lines
                    seen.add(b.get("id"))
                    inp = b.get("input") or {}
                    if b.get("name") == "Write" and isinstance(inp.get("file_path"), str):
                        _record(files, cwd, inp["file_path"], str(inp.get("content") or ""))
                    elif b.get("name") in ("Bash", "PowerShell") and isinstance(inp.get("command"), str):
                        cmd = inp["command"]
                        for m in BASH_CAT.finditer(cmd):
                            _record(files, cwd, m.group(2), m.group(5))
                        for m in PS_PIPE.finditer(cmd):
                            _record(files, cwd, m.group(4), m.group(2))
                        if "tickets.py" in cmd and not dup:
                            yield f, o.get("timestamp") or "", cwd, b["name"], cmd, files


def main(argv):
    roots, recurse, cutoff, show, sample = [], False, "2026-10-31", None, 8
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--root":
            roots.append(argv[i + 1]); i += 1
        elif a == "--recurse":
            recurse = True
        elif a == "--cutoff":
            cutoff = argv[i + 1]; i += 1
        elif a == "--show":
            show = argv[i + 1]; i += 1
        elif a == "--sample":
            sample = int(argv[i + 1]); i += 1
        i += 1
    roots = roots or [DEFAULT_ROOT]
    tally = {"pre": {}, "post": {}}
    shown = []
    calls = scanned = 0
    for f, ts, cwd, tool, cmd, files in events(roots, recurse):
        scanned += 1
        rows = p1.check({"command": cmd, "cwd": cwd, "tool": tool, "read": lambda p, files=files: _lookup(files, p)})
        for r in rows:
            calls += 1
            side = "post" if ts[:10] >= cutoff else "pre"
            v = r["verdict"]
            tally[side][v] = tally[side].get(v, 0) + 1
            if show and (v == show or (show == "hit" and p1.is_hit(r))):
                shown.append((side, ts[:19], os.path.basename(f)[:8], r))
    print("commands mentioning tickets.py: %d; `tickets.py new` calls: %d; cutoff %s" % (scanned, calls, cutoff))
    for side in ("pre", "post"):
        t = tally[side]
        hits = sum(n for v, n in t.items() if v in p1.HITS)
        print("%s-cutoff: %d new calls, %d hits  %s" % (side, sum(t.values()), hits, json.dumps(t, sort_keys=True)))
    random.seed(1)
    random.shuffle(shown)
    for side, ts, sid, r in sorted(shown[:sample], key=lambda x: x[:3]):
        print(" ", side, ts, sid, json.dumps({k: r.get(k) for k in ("verdict", "rank", "why", "src", "author", "summary")}))
    return 0


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="ascii", errors="replace")
    except Exception:
        pass
    sys.exit(main(sys.argv[1:]))
