## Ticket system 1.5.2

### Project

**Changed**
- Ticket system 1.4.2 -> 1.5.2 from Ticket Master (HBA-0069), the last manual upgrade: updated `tools/tickets/` `tickets.py`, `serve.py`, `app.js`, `index.html`, `style.css`; new `VERSION`, `updater.py`, `updater_helper.py`, `schema_merge.py`.
- `ticket.schema.json` merged by `schema_merge.py` (adds `x-project-owned`; our enums and `HBA-` id patterns kept); `config.json` gains `update_source` (Ticket Master's folder on this PC), so the viewer offers one-click updates that stage the skill, hooks and rules doc for review and commit nothing.
- New `.claude/tickets/README.md` (agents' what-changed notes, from `tickets.py readme`).
- `.claude/docs/tickets.md` merged with `release.py merge-doc --base` (4 conflicts resolved keeping our project lines); `tickets` skill takes the 1.5.2 text after a read-only review (PASS); hooks unchanged by the release.
- Verified: `release.py identify` 19/19 product and 24/24 optional files match 1.5.2; `validate` 69 OK; viewer `/api/update` reports installed 1.5.2, state current.

Summary: The ticket board moves to 1.5.2, after which updates install from the viewer with review of the skill and hooks; nothing changes for the libraries. (2026-11-01)
