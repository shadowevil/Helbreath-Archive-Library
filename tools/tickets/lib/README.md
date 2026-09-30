# Vendored browser libraries (ticket viewer only)

| Library | Version | Licence | Files |
| --- | --- | --- | --- |
| marked | 18.0.14 | MIT | `marked/marked.umd.min.js`, `marked/LICENSE`, `marked/refresh.md` |
| dompurify | 3.4.16 | MPL-2.0 or Apache-2.0 (taken as Apache-2.0) | `dompurify/purify.min.js`, `dompurify/LICENSE`, `dompurify/refresh.md` |

Served by `../serve.py` to the ticket viewer. They are linked into no binary and ship with nothing.

How they were produced: copied byte-for-byte on 2026-09-30 from the Helbreath repo's `external/marked/`
and `external/dompurify/`, which were downloaded from cdnjs and checked against its SRI hash. Each
`refresh.md` records the pin, the source URL and the sha256. To refresh one, follow its `refresh.md`,
and update this table.
