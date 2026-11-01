"""Static, length-preserving reading of a typed shell command. Never runs anything.

blank_bodies() overwrites heredoc / here-string bodies and quoted strings with filler of the same length, so a
match offset found in the blanked text is the same offset in the original. find_calls() uses it to find real
`tickets.py <sub>` invocations (not a mention inside a commit message or a ticket body). One pass over the
lines, so the cost is linear in the command's length."""
import re

CAP = 1 << 20  # only the first MiB of a command is read
LINE_MAX = 8192  # a longer line is only scanned for openers in its head

HD_OPEN = re.compile(r"(?<!<)<<(?!<)-?[ \t]*(['\"]?)(\w+)\1")
QUOTED = re.compile(r"\"[^\"\n]*[\s][^\"\n]*\"|'[^'\n]*[\s][^'\n]*'")
SEP = r"(?:^|[;&|\n(`{])"


def _fill_quoted(m):
    return m.group(0)[0] + "_" * (len(m.group(0)) - 2) + m.group(0)[-1]


def blank_bodies(cmd):
    """Same-length copy of cmd with heredoc/here-string bodies and quoted strings (with a space in them) blanked."""
    cmd = cmd[:CAP]
    out = []
    end = None  # None, or the closing token of the body being skipped
    for line in cmd.splitlines(True):
        body = line.rstrip("\r\n")
        eol = line[len(body):]
        if end is not None:
            if body.strip() == end:
                end = None
                out.append(line)
            else:
                out.append(" " * len(body) + eol)
            continue
        head = body[:LINE_MAX]
        out.append(QUOTED.sub(_fill_quoted, head) + body[LINE_MAX:] + eol)
        t = body.rstrip()
        if t.endswith("@'") or t.endswith('@"'):
            end = t[-1] + "@"
        else:
            m = HD_OPEN.search(head)
            if m:
                end = m.group(2)
    return "".join(out)


def call_re(sub):
    return re.compile(SEP + r"[ \t]*(?:&[ \t]+)?(?:(?:python|python3|py)(?:\.exe)?[ \t]+(?:-[A-Za-z]+[ \t]+)*)?"
                      r"[\"']?[^\s\"'|;&]*tickets\.py[\"']?[ \t]+" + re.escape(sub) + r"(?![\w-])", re.I)


def arg_line(cmd, end):
    """The call's argument text: from `end` to the first newline not escaped by a trailing backslash/backtick."""
    i = end
    n = len(cmd)
    while i < n:
        if cmd[i] == "\n":
            j = i - 1
            if j >= end and cmd[j] == "\r":
                j -= 1
            if j >= end and cmd[j] in "\\`":
                i += 1
                continue
            break
        i += 1
    return cmd[end:i]


def find_calls(cmd, sub):
    """Each real `tickets.py <sub>` invocation in cmd: [{'args': <argument text>, 'start': offset}]."""
    if "tickets.py" not in cmd:
        return []
    cmd = cmd[:CAP]
    blank = blank_bodies(cmd)
    return [{"args": arg_line(cmd, m.end()), "start": m.start()} for m in call_re(sub).finditer(blank)]


def get_opt(args, name):
    """Value of --name (as `--name v` or `--name=v`, v quoted or bare), else None."""
    m = re.search(r"(?<![\w-])--" + re.escape(name) + r"(?:=|[ \t]+)(\"[^\"]*\"|'[^']*'|[^\s;|&)]+)", args)
    if not m:
        return None
    v = m.group(1)
    if len(v) >= 2 and v[0] == v[-1] and v[0] in "\"'":
        v = v[1:-1]
    return v


def has_inline_body(cmd):
    """True if the command text itself can carry a stdin body: a heredoc or a here-string."""
    return bool(re.search(r"(?<!<)<<(?!<)|@['\"][ \t]*\r?\n", cmd[:CAP]))
