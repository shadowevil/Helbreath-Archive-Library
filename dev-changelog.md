## Ticket system 1.1.0, with its log-only hooks

### Project

**Changed**
- Ticket system upgraded from 1.0.0 to Ticket Master's release 1.1.0 (HBA-0025, UPGRADING.md sect. 4): `tools/tickets/` replaced whole from the release, `lib/` included (same marked 18.0.14 and DOMPurify 3.4.16), with no local code edits left. `index.html` and `manifest.webmanifest` are now templates filled from `config.json`.
- `.claude/tickets/config.json` adds `short_name` `HBA Tickets`, `viewer_port` 18500 and `theme_key` `wb-tickets-theme` (pinned so the browser keeps the user's theme). The hba-workshop leftover `server_version` `wb-tickets` is dropped, so the HTTP `Server` header is now `hba-lib-tickets`.
- `ticket.schema.json` adds the `in_review` status.
- `.claude/docs/tickets.md` takes the release's rules: the config keys table, `lib/` and the hooks in sect. 1; `in_review` in the fields, the CLI and "status tracks the work" (a reviewed ticket is `done` only after the review passes); the viewer's config-driven port, theme and icons, and the unique-port rule; sect. 5a with a peers table (tickets folders, the `downstream` tag); and 6a as "the ticket system itself" (no local fork, plain-message reports, releases, hooks). hba-lib's sect. 6 request rules and its dated quotes are kept.
- The `tickets` skill is the release's 1.1.0 text with only hba-lib's Settings rows. The request rules (B16) now ship in it; a read-only review passed before install.
- Icons re-baked (`HBA`, drawn larger in 1.1.0); `tools/tickets/lib/README.md` (hba-lib's own) says the libraries now arrive with each release.
- `team_workflow.md` and `CLAUDE.md` record the installed hooks.

**Added**
- `.claude/hooks/tickets/` (24 files, byte-identical to the release) and `.claude/settings.json` wiring its three commands (`UserPromptSubmit`, `PreToolUse` for writes and for shell), as the release snippet. T1 logs when work resumes after a quiet spell of 30 minutes or more and the viewer is not answering; T2 logs a write into `tools/tickets/` that no Ticket Master request covers. Log-only (`ENFORCE` empty), logging to `build/hooks/tickets/`; installed with the user's approval after a read-only review (PASS); self-test 272 assertions, 0 failures. Closes the loop on HBA-0006.

Summary: Project runs ticket system 1.1.0 (identify: 14/14 product files, 24/24 hook files, skill settings-only) with the viewer's title and marker unchanged, and the ticket hooks installed log-only. (2026-09-30)
