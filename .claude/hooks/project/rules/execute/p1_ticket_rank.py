"""P1. A filed finding carries its rank: the body of `tickets.py new` opens `Rank: N/10 - <why>` with N >= 5.

User rule, 2026-10-31: "we need to focus on forward instead of minimal edge cases. For now, if we find an issue,
we rank it out of 10. If it falls below a 5 (being low) it is ignored. If it is above a 5 it is filed".
Recorded in CLAUDE.md, Tickets: a filed finding's body opens `Rank: N/10 - <why>`; requests from other sessions
(body opens "Requested by ...") and the user's own asks are exempt.

Class (c), partly checkable. Checked: that a rank line is present, well formed (N/10, a reason) and N >= 5.
Not checkable: whether N is the right rank. Log-only. Verdicts:
  ok       a well-formed rank line, N >= 5
  exempt   the body opens "Requested by", or --author user
  low      N < 5 (should not have been filed)
  nowhy    "Rank: N/10" with no reason after it
  invalid  N is not a number from 0 to 10
  missing  the body is visible and has no rank line (or there is no body)
  unseen   the body cannot be seen (a pipe from an earlier command, a file that is not there)
A hit is low, nowhy, invalid or missing."""
import os
import re

from hooklib import output, shellcmd

ID = "P1"
ACTION = "execute"
HITS = ("low", "nowhy", "invalid", "missing")
MIN_RANK = 5.0
BODY_READ_MAX = 8192

RANK_RE = re.compile(r"(?im)^[ \t\ufeff]*Rank:[ \t]*(\d+(?:\.\d+)?)[ \t]*/[ \t]*10\b(.*)$")
RANK_LOOSE_RE = re.compile(r"(?im)^[ \t\ufeff]*Rank:")
REQ_RE = re.compile(r"(?im)^[ \t\ufeff]*Requested by\b")

MESSAGE = ("P1: a finding is filed only at rank 5/10 or above (CLAUDE.md, Tickets); open the body with "
           "'Rank: N/10 - <why>'. Requests from other sessions and the user's own asks are exempt.")


def _default_read(path):
    try:
        with open(path, "rb") as f:
            return f.read(BODY_READ_MAX).decode("utf-8-sig", errors="replace")
    except OSError:
        return None


def _first_line(text):
    for line in text.splitlines():
        if line.strip():
            return line
    return ""


def _judge_text(text, opens_only):
    """(verdict, rank, why) for body text. opens_only: the rank/Requested line must be the first non-empty line
    (a body file); else it may sit at any line start (a body inside the command text)."""
    if opens_only:
        first = _first_line(text)
        if REQ_RE.match(first):
            return "exempt", None, "requested"
        m = RANK_RE.match(first)
        loose = RANK_LOOSE_RE.match(first)
    else:
        if REQ_RE.search(text):
            return "exempt", None, "requested"
        m = RANK_RE.search(text)
        loose = RANK_LOOSE_RE.search(text)
    if not m:
        return ("invalid", None, "malformed") if loose else ("missing", None, "no-rank-line")
    n = float(m.group(1))
    rest = m.group(2).strip().lstrip("-:\u2013\u2014 \t").strip()
    if n > 10:
        return "invalid", n, "over-10"
    if n < MIN_RANK:
        return "low", n, "below-5"
    if not rest:
        return "nowhy", n, "no-reason"
    return "ok", n, ""


def check_call(call, command, ctx):
    args = call["args"]
    row = {"summary": output.excerpt(shellcmd.get_opt(args, "summary") or "", 80)}
    author = (shellcmd.get_opt(args, "author") or "").lower()
    bf = shellcmd.get_opt(args, "body-file")
    if bf is None:
        row.update(verdict="missing", why="no-body-file", src="none")
    elif bf == "-":
        row["src"] = "stdin"
        if shellcmd.has_inline_body(command):
            v, n, why = _judge_text(command, False)
        else:
            v, n, why = "unseen", None, "stdin-not-in-command"
        row.update(verdict=v, rank=n, why=why)
    else:
        row["src"] = "file"
        base = ctx.get("cwd") or ""
        path = bf if os.path.isabs(bf) or not base else os.path.join(base, bf)
        text = (ctx.get("read") or _default_read)(path)
        if text is None:
            row.update(verdict="unseen", why="file-unreadable")
        else:
            v, n, why = _judge_text(text, True)
            row.update(verdict=v, rank=n, why=why)
    if author == "user" and row["verdict"] in HITS:
        row.update(verdict="exempt", why="author-user")
    row["author"] = output.excerpt(author, 12)
    return row


def check(ctx):
    """Rows for every `tickets.py new` in the command (a list; empty when there is none)."""
    cmd = ctx.get("command") or ""
    return [check_call(c, cmd, ctx) for c in shellcmd.find_calls(cmd, "new")
            if not re.search(r"(?<![\w-])(?:--help|-h)(?![\w-])", c["args"])]


def is_hit(row):
    return row.get("verdict") in HITS


# --- self-test: (name, command, files {path: text}, expected verdict or None for "no row") ---
NEW = 'python tools/tickets/tickets.py new --summary "S" --severity low --owner native --author pm'


def _hd(first, tail=""):
    return NEW + " --body-file - <<'EOF'\n" + first + "\nmore text\nEOF\n" + tail


CASES = [
    # must fire (hit)
    ("fire: heredoc body without a rank line", _hd("The reader skips a check."), {}, "missing"),
    ("fire: no body-file at all", NEW, {}, "missing"),
    ("fire: rank below 5", _hd("Rank: 3/10 - cosmetic edge case"), {}, "low"),
    ("fire: rank 4.5", _hd("Rank: 4.5/10 - minor"), {}, "low"),
    ("fire: rank without a reason", _hd("Rank: 7/10"), {}, "nowhy"),
    ("fire: rank over 10", _hd("Rank: 11/10 - huge"), {}, "invalid"),
    ("fire: wrong form (Rank 7 of 10)", _hd("Rank: 7 of 10 - x"), {}, "invalid"),
    ("fire: body file without a rank", NEW + " --body-file b.md", {"C:/w/b.md": "Plain text.\n"}, "missing"),
    ("fire: body file, rank not first line", NEW + " --body-file b.md",
     {"C:/w/b.md": "Intro line.\nRank: 8/10 - why\n"}, "missing"),
    ("fire: PowerShell here-string pipe without rank",
     "$body = @'\nText only.\n'@\n$body | python tools/tickets/tickets.py new --summary \"S\" --severity low "
     "--owner native --author pm --body-file -", {}, "missing"),
    # must not fire (ok / exempt / unseen / no row)
    ("pass: heredoc body with rank 7", _hd("Rank: 7/10 - breaks the spec rule"), {}, "ok"),
    ("pass: rank exactly 5", _hd("Rank: 5/10 - borderline but real"), {}, "ok"),
    ("pass: rank 10", _hd("Rank: 10/10 - data loss"), {}, "ok"),
    ("pass: bom and indent", _hd("\ufeff  Rank: 6/10 - why"), {}, "ok"),
    ("pass: body file with rank first", NEW + " --body-file b.md",
     {"C:/w/b.md": "\n\nRank: 9/10 - corrupts archives\nBody.\n"}, "ok"),
    ("pass: PowerShell here-string pipe with rank",
     "$body = @'\nRank: 6/10 - real\nText.\n'@\n$body | python tools/tickets/tickets.py new --summary \"S\" "
     "--severity low --owner native --author pm --body-file -", {}, "ok"),
    ("pass: requested by (exempt)", _hd("Requested by Helbreath SDL3 (abc) on 2026-10-31 via cross-session message."),
     {}, "exempt"),
    ("pass: requested by in a body file", NEW + " --body-file b.md",
     {"C:/w/b.md": "Requested by hba-workbench (x) on 2026-10-31.\nBody\n"}, "exempt"),
    ("pass: author user (exempt)", NEW.replace("--author pm", "--author user") + " --body-file - <<'EOF'\nno rank\nEOF\n",
     {}, "exempt"),
    ("pass: body piped from an earlier command is unseen", "cat b.md | " + NEW + " --body-file -", {}, "unseen"),
    ("pass: body file not readable is unseen", NEW + " --body-file nope.md", {}, "unseen"),
    ("pass: body file followed by ; and another command",
     NEW + " --body-file b.md; python tools/tickets/tickets.py validate", {"C:/w/b.md": "Rank: 7/10 - real\n"}, "ok"),
    ("fire: body file followed by &&, no rank",
     NEW + " --body-file b.md && Remove-Item b.md", {"C:/w/b.md": "No rank here\n"}, "missing"),
    ("pass: two new calls in one command, both judged",
     NEW + " --body-file a.md; " + NEW + " --body-file b.md",
     {"C:/w/a.md": "Rank: 7/10 - x\n", "C:/w/b.md": "Rank: 2/10 - y\n"}, "ok"),
    ("pass: absolute body file", NEW + " --body-file D:/x/b.md", {"D:/x/b.md": "Rank: 5/10 - ok\n"}, "ok"),
    ("pass: tickets.py list is not new", "python tools/tickets/tickets.py list", {}, None),
    ("pass: tickets.py set is not new", "python tools/tickets/tickets.py set HBA-0001 --status done", {}, None),
    ("pass: mention inside a commit message",
     'git commit -m "docs: python tools/tickets/tickets.py new needs a rank"', {}, None),
    ("pass: mention inside a heredoc body of another command",
     "cat > f.md <<'EOF'\npython tools/tickets/tickets.py new --summary x\nEOF\n", {}, None),
    ("pass: new --help is not a filing", "python tools/tickets/tickets.py new --help", {}, None),
    ("pass: here-string operator <<< is not a heredoc",
     NEW + " --body-file - <<<'Rank: 6/10 - x'\nRank: 2/10 - tail\n", {}, "unseen"),
    ("pass: unrelated command", "git status", {}, None),
    ("pass: empty command", "", {}, None),
    ("pass: tickets.py newer is not new", "python tools/tickets/tickets.py newer", {}, None),
]
