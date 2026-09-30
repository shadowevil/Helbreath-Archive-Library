## Ticket system 1.2.0

### Project

**Changed**
- Ticket system upgraded from 1.1.0 to Ticket Master's release 1.2.0 (HBA-0030, UPGRADING.md sect. 5): `tools/tickets/` replaced whole from the release, with real changes only in `tickets.py`, `serve.py` and `make_icons.py` (B31 `icon_color`, B34 values ending in a line break are rejected); `validate` passes on all 30 tickets. Icons re-baked on the default `#007acc`, byte-identical to 1.1.0's, so `icon_color` stays unset.
- `.claude/docs/tickets.md`: the `icon_color` and `tool_dir` rows in the config keys table, and the icons baked on `icon_color`.
- The `tickets` skill is the release's 1.2.0 text (B29 triggers, B30 sections by name) with hba-lib's Settings rows; the Rules doc row maps the section names to ours (severity scale 2, rules 5, peer exchange 5a and 6, ticket system 6a). A read-only review passed before install.
- `.claude/hooks/tickets/` replaced with the release's (B34 in `paths.py` and `ticket_store.py`, 7 new T2 assertions), still log-only (`ENFORCE` empty) and wired as before; a read-only review passed before install; self-test 279 assertions, 0 failures.

**Added**
- `.gitattributes` keeps the ticket system's files LF (`tools/tickets/**`, the skill, the hooks, the tickets) and the icons binary (B33), so a branch switch no longer rewrites them with CRLF.

Summary: Project runs ticket system 1.2.0 (identify: 14/14 product files, 24/24 hook files, skill settings-only), with the viewer's service marker and title unchanged. (2026-09-30)
