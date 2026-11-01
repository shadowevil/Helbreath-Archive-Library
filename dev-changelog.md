## Ticket system 1.4.2

### Project

**Changed**
- Ticket system 1.4.0 -> 1.4.2 from Ticket Master (HBA-0068): new `tools/tickets/tickets.py` and `author.py`; `done` now needs `--link-commit` (`set`, `new` and `author.py` refuse otherwise; `validate` warns on old tickets, none here). No schema or config change.
- `.claude/docs/tickets.md` merged with `release.py merge-doc --base` (3 conflicts resolved keeping our project lines; takes the new "close with evidence" wording and the done-without-commit `validate` warning).
- `tickets` skill takes the 1.4.2 text after a read-only review (PASS); hooks unchanged by the release. `release.py identify`: 15/15 product and 24/24 optional files match 1.4.2.

Summary: The ticket board moves to 1.4.2, which refuses `done` without a commit link; nothing changes for the libraries. (2026-11-01)
