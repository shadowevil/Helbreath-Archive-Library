## Ticket skill adopted

### Project

**Added**
- `.claude/skills/tickets/SKILL.md`: Helbreath's `tickets` skill (read, file, update, close, peer boards), adapted to hba-lib's paths and port, with a section for ticket requests from other sessions; staged and installed after a read-only review (HBA-0005).
- `.claude/tickets/config.json` holds the store's id prefix (`HBA-`), first number and name.

**Changed**
- `tools/tickets/tickets.py` reads `config.json` and builds its id patterns from the prefix, and `set --append-body-file` appends to a body without rewriting it (ported from Helbreath).
- `.claude/docs/tickets.md` documents `config.json`, appending, peer boards (sect. 5a) and points to the skill; `CLAUDE.md` indexes the skill.

Summary: Project adopts the tickets skill and brings the ticket CLI up to Helbreath's config-driven version. (2026-09-30)
