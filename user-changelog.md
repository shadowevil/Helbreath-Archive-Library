## Damaged headers are rejected, listing never decodes payloads, and a cross-check harness exists

**Fixed**
- Both libraries now reject an archive whose header is damaged, instead of misreading it or, in one case, trying to allocate tens of gigabytes.
- The C++ library refuses to save or modify an archive opened with `mount()`; before, doing so could write empty entries or serve one entry's bytes under another's name.
- `list`, `tree`, `inspect` and `stats` in both CLIs work on an archive with a corrupt entry, and are much faster because they no longer decompress anything.
- Decode errors in `hbacs` name the entry that failed.

**Added**
- The C++ `entry` gains a `raw_size` field; take the new headers and library together.

Summary: Damaged archives are caught earlier and more safely, listing is fast, and both implementations are now checked against each other automatically. (2026-09-30)
