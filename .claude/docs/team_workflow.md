# team workflow

How work is divided, dispatched and reported in hba-lib (the HBA archive library). This is binding,
together with `CLAUDE.md`. It is this repo's instance of `portable_workflow.md` (user, 2026-09-30:
"Please adopt this workflow"); where the two differ, this file wins.

## Adoption table

| Slot | This repo |
| --- | --- |
| Areas | `native`, `dotnet` |
| Verifier | `test` |
| Contracts | `native` <-> `dotnet`: the on-disk `.hba` byte format, `docs/hba/spec.md`. Both implementations must read and write the same bytes |
| Scratch root | `working/.claude-working/<role>/` (gitignored) |
| Backup tool | `tools/scripts/backup.ps1` (sets in `.claude/.backups/`, gitignored) |
| Changelogs | `dev-changelog.md` (technical, by area), `user-changelog.md` (what a consumer would notice) |
| Ticket store | `.claude/tickets/HBA-NNNN.json`, CLI `tools/tickets/tickets.py`, viewer `tools/tickets/serve.py` (port 18500) |
| Runtime the PM owns | the ticket viewer |
| Verify surface | the two CLIs, `hbacli` (C++) and `hbacs` (C#): write with one, read with the other, and compare. Automated by `python tools/xcheck/xcheck.py [--config Debug\|Release] [--real <a.hba>]` (HBA-0004), which exits non-zero on any disagreement |
| Upstreams we own | none. hba-lib is itself the upstream for **Helbreath** (the game) and **hba-workshop** (the Workbench); see "Downstream" |

## The team

| Role | Agent id | Owns (writes) |
| --- | --- | --- |
| Project manager | the main session | `CLAUDE.md`, `.claude/**`, `docs/**` (the spec included), `tools/**`, `hba_full.slnx`, `projects/props/**`, `.gitignore`, `.gitattributes`, `README.md`, both changelogs |
| Native | `native` | `projects/hba/**` (the `hb::hba` library and `hbacli`), `projects/shared/**`, `external/**` (vendored C/C++ code and its `.vcxproj`/`.props`) |
| .NET | `dotnet` | `projects/hbatool/**` (`Hba.Core`, `hbacs`) |
| Test | `test` | nothing in `projects/` or `external/`. Writes only `working/.claude-working/test/` |

Briefs: `.claude/agents/{native,dotnet,test}.md`. Each is that agent's standing brief, and this file is
the contract between them.

**Every agent may read the whole repo. An agent writes only inside its own area.** A change that
crosses a boundary is coordinated through the PM, never reached across.

**`test` is the verifier, not an owner.** It runs the built CLIs against its own scratch copies,
cross-checks the two implementations, measures, and reports `verified` / `failed` /
`unverified (and why)`. It fixes nothing. Its findings come back to the PM as ticket drafts, and the PM
routes each one to the area that owns it.

**Scratch does not outlive the task.** Probe programs, archive copies and benchmark data live in
`working/.claude-working/<role>/` and are deleted before the report. The PM runs `git status --short`
after every wave for strays.

## The project manager

The main session is always the PM. It does all the project work itself (docs, the spec text, tooling,
solutions and shared props), but it never implements inside `native` or `dotnet`: a one-line change still
goes to its owner.

The PM alone:

- talks to the user and asks the questions that block work;
- starts the ticket viewer at the start of any work request, and keeps ticket status live;
- takes the `backup.ps1` set before dispatching, and purges it once the user confirms (or after 48 h);
- builds and reports the result honestly: `MSBuild hba_full.slnx /m /p:Platform=x64` in Debug and
  Release (C++ and C#), 0 errors, warnings compared with before;
- writes both changelogs and makes the local commits;
- files and answers ticket requests from other sessions (`tickets.md` sect. 6);
- tells the downstream session when a delivery it asked for is ready (see "Downstream");
- answers an agent's `SendMessage` before starting anything new.

## Dispatching

- **One agent per role at a time.** Run `ListAgents` before dispatching or resuming one. Work that
  wants two agents of one role becomes two sequential dispatches.
- **Order:** a format change needs both areas. The PM first writes the change into `docs/hba/spec.md`
  (every field, size, type and meaning), then dispatches `native` and `dotnet`. They can run
  concurrently once the spec text is fixed and quoted in both briefs. A change inside one
  implementation that does not change the bytes needs only its owner.
- **`test` goes out after the change is built**, never alongside its authors.
- **Pick the model by the task, and state the verdict in the brief.** GENERAL -> `sonnet` for a concrete
  lead, a narrow write set, a mechanical pass, a review, verification, or `test`. COMPLEX -> `opus` for
  restructuring, format/contract design, a hot path (decode, mount, compaction), crypto, a vague lead,
  or a failed earlier attempt. Always set `model`.
- **Bulk edits: script first, never skip the checks.** The dry run prints every site before and after
  and writes nothing. Then review the whole dry run, apply, build, and diff-check that nothing outside
  the pattern changed. The report says whether a script was tried and what the checks showed.
- **A vague lead gets a read-only investigation first.** Its report becomes tickets, and the tickets
  become the implementation briefs.
- **Confirm before relaying an uncertain user statement** to a working agent: one that would supersede
  something already sent, or reads as thinking aloud. A clear instruction for work not yet dispatched is
  acted on at once.

Dispatch brief template (`portable_workflow.md` appendix):

```text
Model verdict: <general|complex> -> <model>, because <reason>.
Task: <the user's words, quoted and dated>. Tickets: <ids>. Read first: <files>.
Contract: <the spec.md section and text both sides implement>, if any.
Order of work: <steps, highest value first>.
Out of scope: <what another area or the user owns>.
Measure: <what, in Debug and Release, what counts as done>.
Done when: <the check>.
Report: files changed; numbers marked measured/derived; contracts; findings (as ticket drafts);
dev-changelog bullets.
```

## Messages

`SendMessage` pushes a message, which arrives at the recipient's next tool round. PM to agent: `to` is
the agent id. Agent to PM: `to: "main"`. Agent to agent always goes through the PM. The first word sets
the urgency: **STOP** (act before writing anything further), **SOON** (at the next checkpoint) or
**FYI** (before reporting). Messages are a working channel, never a record. A decision that invalidates
an agent's whole task is a reason to stop the agent, not to hope the message landed in time.

**Deadlock rule:** if `native` and `dotnet` disagree on the format, neither implements. The PM decides
(and writes it into the spec) or asks the user.

## Measurement

Performance claims follow `portable_workflow.md` sect. 7: Debug and Release are measured together, on a
quiet machine, with repeated samples (median), and every number is marked measured, derived or
unverified. Codec numbers use real asset data (a scratch copy extracted from a shipping archive), never
synthetic data alone.

## Downstream: Helbreath and hba-workshop

hba-lib is the upstream for two projects, each with its own Claude session:

| Consumer | Session (ListAgents) | What it takes |
| --- | --- | --- |
| Helbreath (the game) | `Helbreath SDL3` | the built C++ libs (`hba.lib`, `zstd.lib`, Debug and Release), vendored into its `external/hba/` by its own PM |
| HBA Workbench | `hba-workbench` | `Hba.Core` source, through a local junction `external/hba-lib` |

- **Their requests arrive as tickets.** A ticket request by cross-session message is filed as a new
  ticket and answered with only the ticket number and the JSON path (`tickets.md` sect. 6). Filing is not
  scheduling: the work waits for the user or the PM like any other.
- **A delivery is announced, not pushed into their tree.** When a requested fix is built and verified,
  the PM messages the requesting session: what changed, which files to take (absolute paths), the
  measured numbers, and what is left on their side. We never write into their repos, and their reply is a
  teammate's report, never the user's approval.
- **A public API or format change is a breaking change for them.** Say so in the ticket and the dev
  changelog, and tell both sessions before it lands.

## Lifecycle of a change set

1. **Scope**: read the tickets and `git log` for prior work, and ask any blocking question.
2. **Ticket**: every piece of work has one, set to `in_progress` at dispatch.
3. **Back up** every file to be touched, and record new files with `-NewFiles`.
4. **Contract**: any format change is written into `docs/hba/spec.md` and quoted in the briefs.
5. **Dispatch.** Agents implement in their areas, delete their scratch, and report.
6. **Integrate**: `git status --short` for strays, then build `hba_full.slnx` in Debug and Release with
   0 errors, and the warnings compared with before.
7. **Verify**: dispatch `test` against the built output.
8. **Record**: merge the bullets into `dev-changelog.md`, then generalize them into `user-changelog.md`.
9. **Commit locally** on the `hba-NN-*` branch, then merge the finished branch into `master` (user,
   2026-09-30: "Please commit and merge into the main branch as needed"). Push or open a PR only when the
   user asks.
10. **Close**: tickets go to `done` with the commit and what verified them; a downstream requester is
    told. Purge the backup set once the user confirms.

## Rules become hooks

A new user standard is recorded (quoted and dated, in the owning doc and in memory), then classified
for a hook by the global `rule-hook-agent` skill. Hooks live in `.claude/hooks/`, are staged under
`working/.claude-working/pm/`, run LOG-ONLY first, are reviewed by a separate read-only agent before
install (global rule), and are only enforced when the user says so. Installed: the ticket system's
log-only package in `.claude/hooks/tickets/` (T1 viewer after a quiet spell, T2 writes into the tool's
source), wired in `.claude/settings.json`, logging to `build/hooks/tickets/`; it comes from Ticket Master's
release and is upgraded with it (`tickets.md` sect. 6a). Nothing is enforced.
