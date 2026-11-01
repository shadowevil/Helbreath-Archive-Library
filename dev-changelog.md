## Ticket system 1.4.0

### Project

**Changed**
- Ticket system 1.3.0 -> 1.4.0 from Ticket Master (HBA-0067): new `tools/tickets/` `tickets.py`, `author.py`, `serve.py`, `app.js`, `index.html`, `style.css` (icons and `lib/` unchanged).
- `ticket.schema.json`: status enum gains `user_review` and `verified` (our request, Ticket Master B59); typed links `links.blocks` / `blocked_by` / `relates_to`, `comments`, `$defs.ticket_ids` (kept to our `HBA-` id pattern); other enums unchanged. `validate`: 67 tickets OK, no warnings.
- `.claude/docs/tickets.md` takes the 1.4.0 text for statuses, typed links, comments, mentions, validate checks and the localhost viewer; our project sections kept; sect. 6a item 6 notes T2 ties on `verified`.
- The viewer binds 127.0.0.1 by default (health on 18500 answers `bind 127.0.0.1`); `--all-interfaces` opts in to the LAN.
- `tickets` skill and the three changed hook files take the 1.4.0 text after a read-only review.

Summary: The ticket board moves to 1.4.0 with a `verified` status, typed links and comments; nothing changes for the libraries. (2026-11-01)
