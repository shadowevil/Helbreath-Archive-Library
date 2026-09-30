# Vendored browser libraries (ticket viewer only)

| Library | Version | Licence | Files |
| --- | --- | --- | --- |
| marked | 18.0.14 | MIT | `marked/marked.umd.min.js`, `marked/LICENSE`, `marked/refresh.md` |
| dompurify | 3.4.16 | MPL-2.0 or Apache-2.0 (taken as Apache-2.0) | `dompurify/purify.min.js`, `dompurify/LICENSE`, `dompurify/refresh.md` |

Served by `../serve.py` to the ticket viewer. They are linked into no binary and ship with nothing.

How they were produced: first copied on 2026-09-30 from the Helbreath repo's `external/marked/` and
`external/dompurify/` (downloaded from cdnjs and checked against its SRI hash); since ticket system
1.1.0 they ship in the release payload, and this folder is replaced with the rest of `tools/tickets/`
on each upgrade (same versions as above in 1.1.0). Each `refresh.md` records the pin, the source URL
and the sha256. Refreshes come from Ticket Master (the tool's maintainer), not local edits; update
this table when a release changes them. This README is hba-lib's own and not part of the release.
