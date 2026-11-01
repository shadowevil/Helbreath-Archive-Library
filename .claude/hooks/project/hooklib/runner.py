"""The PreToolUse flow: read the event, run each rule module of the call's action, log the rows. Log-only: this
never prints and never denies."""
import json
import sys

from hooklib import output


def parse_event(raw):
    try:
        ev = json.loads(raw.decode("utf-8-sig", errors="replace"))
    except (ValueError, RecursionError):
        return None
    return ev if isinstance(ev, dict) else None


def run_rules(ev, actions_for_tool, modules, sink):
    """Run the rules of the event's tool. sink(row) receives every row. Returns the number of rows."""
    tool = ev.get("tool_name")
    ti = ev.get("tool_input")
    if not isinstance(ti, dict) or tool not in actions_for_tool:
        return 0
    ctx = {"tool": tool, "command": ti.get("command") if isinstance(ti.get("command"), str) else "",
           "cwd": ev.get("cwd") if isinstance(ev.get("cwd"), str) else ""}
    n = 0
    for action in actions_for_tool[tool]:
        for mod in modules.get(action, ()):
            try:
                rows = mod.check(ctx) or []
            except Exception as e:  # a broken rule is skipped, with a breadcrumb
                sink({"rule": getattr(mod, "ID", "?"), "verdict": "rule-error", "exc": type(e).__name__})
                continue
            for r in rows:
                r = dict(r)
                r["rule"] = mod.ID
                r["tool"] = tool
                r["session"] = str(ev.get("session_id") or "")[:8]
                sink(r)
                n += 1
    return n


def main_tool(actions_for_tool, modules):
    raw = sys.stdin.buffer.read(4 * 1024 * 1024)
    ev = parse_event(raw)
    if ev is None:
        return
    root = output.project_root()
    if not root:
        return
    run_rules(ev, actions_for_tool, modules, lambda row: output.append_hit(row, root))
