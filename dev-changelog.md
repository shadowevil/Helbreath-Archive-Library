## Faster Debug zstd, and the team workflow adopted

### Native

**Changed**
- `external/zstd/zstd.vcxproj` Debug now compiles zstd with `/O2 /Ob2 /Oi`, basic runtime checks and Just My Code off, and `/Zi` instead of `/ZI`, keeping `/MDd`: decode rose from 71 to 1197 MB/s (Release 1344 MB/s), measured on 135 MB of real sprites (HBA-0001). Downstream: Helbreath re-vendors `build/bin/x64/debug/zstd.lib`.
- `external/zstd/zstd.vcxproj` header comment records that `ZSTD_DISABLE_ASM` is a no-op under MSVC (`ZSTD_ASM_SUPPORTED` is 0 for non-GNUC compilers), so Release has no asm decoder to gain.

### Project

**Added**
- `CLAUDE.md`, `.claude/docs/{portable_workflow,team_workflow,tickets,changelog_format}.md` and agent briefs `.claude/agents/{native,dotnet,test}.md`: the portable multi-agent workflow, with areas `native` / `dotnet`, the verifier `test`, and `docs/hba/spec.md` as the contract (HBA-0002).
- Ticket store `.claude/tickets/` (`HBA-NNNN`, schema, tags), CLI `tools/tickets/tickets.py` and read-only viewer `tools/tickets/serve.py` on port 18500, ported from hba-workshop with the vendored marked/dompurify.
- `tools/scripts/backup.ps1` for pre-change backup sets in `.claude/.backups/`.
- Rule for ticket requests from other sessions (`tickets.md` sect. 6): file a new ticket, and reply with only its number and JSON path.
- Findings HBA-0003 (stale toolkit.md references) and HBA-0004 (no cross-validation harness).

**Changed**
- `.gitignore` ignores `working/` and `.claude/.backups/`.
- `README.md` no longer cites the missing `hba.slnx` and `hbacli selftest`, and describes the Workbench link as a local junction.

Summary: Native makes the Debug zstd build optimized for the Helbreath Debug client; Project adopts the multi-agent workflow, ticket system and changelogs. (2026-09-30)
