# project hooks (hba-lib's own, log-only)

Hooks that belong to this project, not to the ticket system: `.claude/hooks/tickets/` is the Ticket Master
session's release and is never edited here. Same framework shape (user standard, 2026-09-28): thin entry
points, a shared `hooklib/` by concern, one module per rule under `rules/<action>/` carrying its check, message
and self-test cases. Stdlib-only Python, run as `python -I -S`. Log-only: nothing is ever printed to the tool call.

| id | rule | module | mode |
| --- | --- | --- | --- |
| P1 | a filed finding carries its rank: `tickets.py new` body opens `Rank: N/10 - <why>`, N >= 5 | `rules/execute/p1_ticket_rank.py` | log-only |

    <repo>/.claude/settings.json   PreToolUse Bash|PowerShell -> project/shell_guard.py (timeout 5, `|| exit 0`;
                                   a second group beside the tickets one)
    <repo>/.claude/hooks/project/
      shell_guard.py   PreToolUse Bash|PowerShell -> action execute (rule_modules() is the one rule list)
      replay.py        offline: the rule modules over recorded transcripts
      hooklib/         output.py (root, hit log)  shellcmd.py (static, linear, length-preserving command reader)
                       runner.py (event -> rules -> rows)  selftest.py (the --self-test collector)
      rules/execute/   p1_ticket_rank.py

Fail open: every error exits 0 with no output; a rule that raises leaves one `rule-error` row (type only).
Rows go to `build/hooks/project/hits.jsonl` (gitignored via `build/`; rotates to `.1` at 5 MB). A copy run from
anywhere but an installed `.claude/hooks/project/` (a staged copy) has no root and logs nothing.

    python -I -S -B .claude/hooks/project/shell_guard.py --self-test      (writes nothing)
    python .claude/hooks/project/replay.py [--show hit|ok|unseen|exempt] [--sample N] [--cutoff DATE] [--recurse]

Every hook write goes through a review phase (global rule). A global install needs the user's approval.

## P1. a filed finding carries its rank (class c, log-only)

User rule, 2026-10-31: "we need to focus on forward instead of minimal edge cases. For now, if we find an issue,
we rank it out of 10. If it falls below a 5 (being low) it is ignored. If it is above a 5 it is filed". Recorded
in `CLAUDE.md`, Tickets: a filed finding's body opens `Rank: N/10 - <why>` with N >= 5; requests from other
sessions (body opens "Requested by ...") and the user's own asks are exempt.

**Class (c), partly checkable.** Checked: the filing command (`tickets.py new`) carries a well-formed rank line
with N >= 5. Not checkable: whether N is the right rank (the judgement), and whether a finding below 5 was
quietly not filed (nothing happens, so no call to see). A git or CI check would see only the stored ticket,
after the fact; the PreToolUse call is the earlier place.

**The check.** For each real `tickets.py new` in a Bash/PowerShell command (found on a copy with heredoc and
here-string bodies and quoted strings blanked, so a mention in a commit message or a body is not a call;
`new --help` is not a filing):

1. Body source: `--body-file <path>` is read (first 8 KB, relative paths from the call's cwd); `--body-file -`
   is read from the heredoc or here-string in the command text; no `--body-file` is an empty body.
2. A file body must OPEN with the line (first non-empty line); a body inside the command text may have it at any
   line start (the parser cannot tell where a piped body begins).
3. Verdicts: `ok` (`Rank: N/10` with a reason after it, 5 <= N <= 10), `exempt` (body opens `Requested by`, or
   `--author user`), `low` (N < 5), `nowhy` (no reason), `invalid` (N > 10 or not N/10), `missing` (no rank line or
   no body), `unseen` (body not visible: piped from an earlier command, a path with a variable, a file that is
   not there). Hits are low, nowhy, invalid, missing. Every `new` call is logged, with `src`, `rank`, `why`,
   `author` and the first 80 characters of the summary, never the body.

Message when enforced (not wired): "P1: a finding is filed only at rank 5/10 or above (CLAUDE.md, Tickets); open
the body with 'Rank: N/10 - <why>'. Requests from other sessions and the user's own asks are exempt."

**Blind spots.** Two `new` calls in one command each judged on the same command text for stdin bodies (one
rank line can cover both). A user's own ask filed with `--author pm` and no `Requested by` line is a hit (in the
replay: the "Adopt the portable workflow" ticket, whose body quotes the user). Writes made inside an
interpreter are not seen. Rank is not range-checked beyond 0 to 10.

**Scope.** Project hook. The rule is this project's ticket convention (a CLAUDE.md paragraph, a `Rank:` line in
this board's bodies); another project would need its own statement of it. Not a global candidate.

**Enforce readiness.** Mechanics ready (fail open, 0.04 ms per matched call, about 135 ms per call through
`bash -c` with interpreter start). A deny would stop a filing that lacks the line, which is the rule. Left
log-only until the user decides; a reminder (not a deny) would be the gentler first step.
