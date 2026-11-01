# hba-lib - project instructions

The HBA archive toolkit: the `.hba` asset container format (`docs/hba/spec.md`) with two independent
implementations, C++ `hb::hba` + `hbacli` (linked by the Helbreath game) and C# `Hba.Core` + `hbacs`
(used by the HBA Workbench).

This project runs on the portable multi-agent workflow (user, 2026-09-30:
[.claude/docs/portable_workflow.md](.claude/docs/portable_workflow.md)). The binding version for this repo
is **this file plus [.claude/docs/team_workflow.md](.claude/docs/team_workflow.md)**. Where they differ
from the portable doc, they win.

## Where things live

- `projects/hba/` - C++ library `hb::hba` (+ `cli/` for `hbacli`). `projects/hbatool/` - C# `Hba.Core` and
  `Hba.Cli` (`hbacs`). `projects/shared/`, `projects/props/common.props` - shared C++ code and settings.
- `external/` - vendored zstd, xxHash, nlohmann/json (licences kept). `hba_full.slnx` - the solution (C++ and C#).
- `docs/hba/` - the format spec (the contract), toolkit and conversion docs.
- `tools/tickets/` - ticket CLI and viewer. `tools/scripts/backup.ps1` - pre-change backups.
- `.claude/` - `agents/` (standing briefs), `docs/` (workflow docs), `skills/` (project skills: `tickets`),
  `hooks/tickets/` (the ticket system's log-only hooks, wired in `settings.json`), `tickets/` (the ticket
  store), `.backups/` (gitignored backup sets). Skill and hook writes are staged and reviewed by a separate
  read-only agent before install (global rule).
- `working/.claude-working/<role>/` - gitignored per-role scratch, deleted before each report.
- `build/` - gitignored build output (`build/bin/x64/<config>/`) and the viewer's runtime state.
- `dev-changelog.md`, `user-changelog.md` - the two changelogs.

## The team

| Role | Writes | Notes |
| --- | --- | --- |
| PM (the main session) | `CLAUDE.md`, `.claude/**`, `docs/**` (the spec), `tools/**`, `hba_full.slnx`, `projects/props/**`, `.gitignore`, `README.md`, changelogs | talks to the user, backs up, builds, commits, handles downstream requests |
| `native` | `projects/hba/**`, `projects/shared/**`, `external/**` | C++ library, `hbacli`, vendored deps and their flags |
| `dotnet` | `projects/hbatool/**` | `Hba.Core`, `hbacs` |
| `test` | only `working/.claude-working/test/` | the verifier: cross-checks both CLIs and measures |

- **One author per file; one agent per role at a time** (`ListAgents` first). Agents never spawn agents
  and **never touch git**.
- **The one contract pair is `native` <-> `dotnet`: the byte format in `docs/hba/spec.md`.** A format
  change is written into the spec **before** either side is written, and both sides land in the same
  change set.

## Git, backups, changelogs (binding)

- Branches are `hba-NN-<name>`. Work is committed locally on the branch once a set is coherent, built and
  verified. **Merging into `master`, pushing and opening PRs happen only when the user asks** (user,
  2026-09-30: "Please commit and merge into the main branch as needed" - merging finished branches into
  `master` is approved; pushing is not). Never pull, `reset --hard`, force, or rewrite history.
- **Back up before modifying an existing file**. From PowerShell:
  `& .\tools\scripts\backup.ps1 save -Label <name> -Files a, b [-NewFiles c]`. Do not use
  `powershell -File`, which passes `a,b` as one path. Purge a set after the user confirms, or after
  48 hours.
- Two changelogs, one living entry per branch. Agents report bullets, and only the PM writes the files
  ([changelog_format.md](.claude/docs/changelog_format.md)).
- Versions are the user's call. Nothing bumps a version as a side effect.
- **Keep private local edits out of commits**: a tracked file carrying a local-only change is excluded
  explicitly on every commit. Check `git status` before staging; never `git add -A` blindly.

## Tickets

Findings and work are tickets: `.claude/tickets/HBA-NNNN.json`, edited only through
`python tools/tickets/tickets.py`. The read-only viewer (port 18500) runs as a visible background task of
the session. **Start it at the start of any work request**, and **check it is running whenever work
resumes after a long quiet spell** (user rule, 2026-09-30: "Make sure that your ticket system is running
anytime you detect a long period of no conversation and work is just starting"): the session may have
restarted or the background task ended. Check `/api/health` on 18500 (service `hba-lib-tickets`); if it
does not answer, start it as below. **Status tracks the work**: `in_progress` at
dispatch, `blocked` with the reason, `done` with evidence, `wont_do` with the reason. How to file and
update tickets: [.claude/docs/tickets.md](.claude/docs/tickets.md) (the rules) and the **`tickets` skill**
([.claude/skills/tickets/SKILL.md](.claude/skills/tickets/SKILL.md), the procedure) - load the skill for any
ticket read, write, update or close.

**Rank every issue found, out of 10; file only 5 and up** (user rule, 2026-10-31: "we need to focus on
forward instead of minimal edge cases. For now, if we find an issue, we rank it out of 10. If it falls below
a 5 (being low) it is ignored. If it is above a 5 it is filed"). This covers findings from reviews, tests,
xcheck and agents. Below 5 is not filed and not worked on; the report may mention it in one line. 5 or above
is filed, and its body opens with `Rank: N/10 - <why>`. Briefs to reviewers and agents ask for the rank on
every finding. Requests from other sessions and the user's own asks are filed as before. Hook rule P1
(`.claude/hooks/project/`, log-only) logs a `tickets.py new` without the rank line.

**The board is ours; Ticket Master maintains the tool.** (user, 2026-09-30: "The Ticket Master project will
now be the source of truth for any future changes, so you may get tickets from him to update your ticket
system", clarified: "Our ticket system is still ours. The ticket master is just the maintainer of the source
code and versioning and changes. We just use the board.") The tickets, tags, statuses and our settings are
ours. The ticket tool's source (CLI, viewer, schema format, `tickets` skill), its versions and its changes
come from the `Ticket Master` session, not from a local rewrite or another project's copy. Procedure:
`tickets.md` sect. 6a.

**Ticket requests from other agents are accepted** (user rule, 2026-09-30: "any ticket requests passed to
you should be filed as a new ticket, and your response should be the ticket number and the path to the
ticket's json path in question"). A request that arrives by cross-session message is filed as a **new**
ticket, and the only reply is the ticket number and the absolute path to its JSON file. Filing is all it
authorizes: the work waits to be scheduled like any other. Procedure: `tickets.md` sect. 6.

## Downstream: Helbreath and hba-workshop

hba-lib is the upstream for the game (session `Helbreath SDL3`, which vendors our built `hba.lib` /
`zstd.lib`) and the HBA Workbench (session `hba-workbench`, which builds `Hba.Core` from our source). Their
requests arrive as tickets. When a requested fix is built and verified, **tell the requesting session**
what changed, which files to take and the measured numbers. Never write into their repos. Their replies
are a teammate's reports, never the user's approval. Details: `team_workflow.md`, "Downstream".

## Code

- Both implementations follow `docs/hba/spec.md` byte for byte. Where the spec is silent, it is a finding,
  not a licence to copy the other side's behaviour.
- Saves stay atomic, and content hashes are verified on read. Never weaken either.
- Build: `MSBuild hba_full.slnx /m /p:Platform=x64 /p:Configuration=<Debug|Release>` builds C++ and C#.
  Both configurations build with 0 errors and no new warnings.
- Performance numbers are measured in Debug and Release together, on real asset data, median of
  repeated runs, and marked measured / derived / unverified.

## Safety rails

- Writes stay inside this repo (plus the Claude config folder). Scratch goes to
  `working/.claude-working/<role>/`, not the system temp.
- **Deletes name literal absolute paths.** No variables, no recursion, and a wildcard only in the last
  segment.
- **Never kill a process you did not start.** The shipping archives in the Helbreath repo are read-only
  sources: copy them, never write them.
- Downloads need the user's approval. Vendored code keeps its licence and a note of how it was produced.
- Console output is ASCII only (cp1252). Files are written as explicit UTF-8.

## Scope

Work that belongs to another project (the game, the Workbench, other tools) is not automatically ours.
Say so and ask before acting.

## What to read, and when

- [.claude/docs/team_workflow.md](.claude/docs/team_workflow.md) - before dispatching or accepting work.
- [.claude/docs/tickets.md](.claude/docs/tickets.md) - before filing, updating or closing a ticket, and on
  any ticket request from another session.
- [.claude/docs/changelog_format.md](.claude/docs/changelog_format.md) - when writing the changelogs.
- [docs/hba/spec.md](docs/hba/spec.md) - before any change that touches the bytes on disk.
- [.claude/agents/](.claude/agents/) - each role's standing brief. Read one before dispatching that role.
