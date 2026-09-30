## Every read checks the entry's content hash, and verify reports every bad entry

**Fixed**
- The C++ library and `hbacli` now reject a corrupted entry in an unencrypted archive instead of returning wrong bytes; `extract` and `extract-all` fail and write nothing for it.
- Editing commands no longer re-save a corrupted archive as if it were valid.
- `verify` in both CLIs lists every bad entry instead of stopping at the first, and `hbacs verify --json` now prints valid JSON.

**Changed**
- Loading an archive in a Release build costs no measurable extra time for the check; Debug builds load about a quarter slower.

Summary: Corrupted archive data is now always caught on read, in both libraries and both CLIs. (2026-09-30)
