## Viewer re-check after a quiet spell, and Ticket Master maintains the ticket tool

### Project

**Added**
- `CLAUDE.md` and `.claude/docs/tickets.md` sect. 4 record the rule: re-check the ticket viewer (`/api/health` on 18500) when work resumes after a long quiet gap (HBA-0006).
- `.claude/docs/tickets.md` sect. 6a: the board (tickets, tags, our settings) stays ours; the Ticket Master session maintains the ticket tool's source, versions and hooks; its update requests are filed, then applied to the tool only.

**Changed**
- Hooks for the viewer re-check (T1) and for local edits to the ticket tool (T2) were staged log-only and passed a read-only review, then handed to Ticket Master to own and distribute instead of being installed here (HBA-0006, blocked on that distribution).

Summary: Project records two ticket-system rules and hands their reviewed hooks to Ticket Master. (2026-09-30)
