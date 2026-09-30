# changelog format

Every completed change is recorded in **two** files at the repo root, written as one step each:

| File | Audience | Content |
| --- | --- | --- |
| `user-changelog.md` | the consumers: the game and Workbench teams, and anyone running `hbacli` / `hbacs` | Generalized fixes, additions and changes - what a consumer of the library or the CLIs would notice (speed, formats, commands, API) |
| `dev-changelog.md` | the team | Verbose and technical, split by the area that did the work |

Both hold **exactly one living entry** covering everything done so far ON THIS BRANCH, and
**both are cleared when a NEW BRANCH is cut - never at a commit**. They are not running histories, but
they are not per-commit either: the entry accumulates across every commit on the branch, so that when the
branch is PR'd it already describes the whole effort. Committed history is `git log`.

## When to clear

**Clearing is a BRANCH event, not a commit event.** Cut a new working branch -> clear both files as
the first act on it, before any work lands. That is the only time either file is emptied.

A commit never clears them. The entry that produced the commit message stays in place and the next
piece of work on that branch merges into it, so the files always describe the branch, not the last
commit.

## Before writing either file

**Read the file itself** - the tree's state is irrelevant, because a clean tree right after a
commit still has a live entry that must be kept:

- **File empty** -> write a fresh entry (this is a newly cut branch).
- **File non-empty** -> **merge** the new work into the existing entry: drop each new bullet into
  its category, revise the title so it covers everything the branch has done, and revise the
  summary and date. Never stack a second titled entry below the first.

**The consequence for commit messages, stated so it is not a surprise:** the message is assembled
from `user-changelog.md`, and that entry grows over the branch - so a later commit's message
restates work already described by an earlier one. That is intended. The message describes the
branch's state at that commit, and the final one is the complete entry the PR wants. Do not trim
the entry to make one commit message tidier; the entry belongs to the branch.

The two files always describe the SAME pending change set and carry the SAME title. Write the
dev entry first (it is assembled from what the agents reported), then generalize it into the user
entry - never the reverse, or detail gets invented rather than summarized.

## `user-changelog.md`

1. First line: `## <title>` - one plain sentence describing the pending set. **No dates in the
   title.**
2. Category sections, in this fixed order, including **only** the non-empty ones:
   `**Fixed**`, `**Added**`, `**Changed**`, `**Removed**`.
3. Last line: `Summary: <one or two short sentences> (YYYY-MM-DD)`.

Rules:

- **One sentence per bullet** (two only if truly needed). Terse.
- No file paths, function names, compiler flags or agent names. Command names and archive terms a
  consumer already uses are fine.
- Describe the change a consumer would notice, never how it was built.
- Documentation, tooling, build and refactor work does **not** appear here unless a consumer would
  actually notice it. That work lives in the dev changelog's Project section.
- The summary is a plain-language recap of the whole set, not a feature-by-feature walk-through.
  If it runs past two sentences, cut it back.

## `dev-changelog.md`

1. First line: `## <title>` - the same title as `user-changelog.md`.
2. Area sections, in this fixed order, including **only** the non-empty ones:
   `### Native`, `### .NET`, `### Test`, `### Project`.
3. Inside each area section, category sub-groups in this fixed order, including only the
   non-empty ones: `**Fixed**`, `**Added**`, `**Changed**`, `**Removed**`.
4. Last line: `Summary: <one or two technical sentences naming the areas touched> (YYYY-MM-DD)`.

What goes in which section:

- **Native** - `projects/hba/` (`hb::hba`, `hbacli`), `projects/shared/` and the vendored C/C++ code in
  `external/` (with its build flags).
- **.NET** - `projects/hbatool/` (`Hba.Core`, `hbacs`).
- **Test** - the verifier: the verification passes, cross-checks, measurements and fixtures.
- **Project** - work owned by no specialist: documentation (the format spec included), solution and
  props, tooling, repo layout, agent definitions.

Rules:

- Technical detail is wanted here: file paths, symbol names, compiler flags, spec sections, measured numbers.
- Still **one sentence per bullet**. Verbose means precise, not rambling - no implementation
  walk-throughs.
- A cross-boundary change appears in **both** sections it touched, each from that side's point of
  view, and each naming the contract (for example `matches the new footer field in docs/hba/spec.md sect. 4`).
- A change a downstream consumer must act on (re-vendor, API or format change) says so explicitly.
- Each agent reports its own bullets; the project manager merges them. Agents never edit this
  file directly - `.claude/docs/team_workflow.md`, reporting.

## Why

The two files answer two different questions. `user-changelog.md` is the human-facing record for
someone who does not read code, and the next commit message is assembled from it.
`dev-changelog.md` is the engineering record of the same set, split so it is obvious which area
each change landed in and which contracts crossed a boundary. Keeping one living entry in each
means a commit is described by a single current pair rather than a stack of stale fragments.
