"""Project root, the hit log. Log-only: nothing is ever printed to the tool call.

Rows go to <root>/build/hooks/project/hits.jsonl (build/ is gitignored), rotating to .1 past 5 MB. The root is
CLAUDE_PROJECT_DIR, else the project this file is installed in (a folder holding .claude/hooks/project); a copy
run from anywhere else (a staged copy) has no root and logs nothing."""
import json
import os
import time

LOG_MAX_BYTES = 5 * 1024 * 1024
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # .../hooks/project


def project_root():
    env = os.environ.get("CLAUDE_PROJECT_DIR")
    if env and os.path.isdir(env):
        return os.path.abspath(env)
    d = HERE
    for _ in range(4):
        d = os.path.dirname(d)
        if os.path.normcase(os.path.abspath(HERE)) == os.path.normcase(
                os.path.join(d, ".claude", "hooks", "project")):
            return d
    return None


def ascii_text(s):
    return str(s).encode("ascii", "replace").decode("ascii")


def excerpt(s, limit=100):
    return ascii_text(" ".join(str(s).split())[:limit])


def log_path(root):
    return os.path.join(root, "build", "hooks", "project", "hits.jsonl")


def append_hit(row, root=None):
    """Append one row; any failure is swallowed (a hook never blocks)."""
    try:
        root = root or project_root()
        if not root:
            return False
        path = log_path(root)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        try:
            if os.path.getsize(path) > LOG_MAX_BYTES:
                os.replace(path, path + ".1")
        except OSError:
            pass
        row = dict(row)
        row["ts"] = int(time.time())
        with open(path, "a", encoding="ascii", errors="replace") as f:
            f.write(json.dumps(row, ensure_ascii=True, separators=(",", ":")) + "\n")
        return True
    except BaseException:
        return False
