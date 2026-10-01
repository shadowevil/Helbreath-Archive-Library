## Spanned sets stay spanned, interrupted saves can be finished, hbacs reads only what it needs, and a mounted archive is a snapshot

**Fixed**
- Adding, removing, moving, compacting or training a dictionary on a split archive keeps it split at its recorded part size, instead of turning it into one large file.
- A mounted archive keeps reading its own content when another program re-saves it; before, some or all entries failed to read until it was mounted again.
- Saving an encrypted archive after moving entries in it no longer fails.
- `hbacli` names the entry when a damaged compressed or encrypted entry fails to read.

**Added**
- `finish-save <archive>` in both CLIs completes a split-archive save that was interrupted between its files, but only when the leftover files form a complete archive that verifies; otherwise it changes nothing and says why.
- When a command fails on an archive with leftover `.tmp` files next to it, the error ends with a hint to run `finish-save`.
- `split <archive> --part-size <bytes>` in both CLIs, in every build, re-saves an archive as a split set (or as one file with 0).
- Hba.Core archives can be disposed, have a verify method that reports every failing entry, and can finish an interrupted save.

**Changed**
- `hbacs list`, `stats`, `inspect` and `tree` read only the archive's directory: on a 451 MB split archive they use 27 MB instead of 457 MB and run four times faster.
- `hbacs verify` checks one entry at a time: 78 MB instead of 2 GB on the same archive.
- An archive opened with Hba.Core keeps its files open and reads payloads from them when needed, instead of loading everything into memory; its save writes the shape its part size names.
- A mounted archive keeps its files open until it is released: copying over it in place is refused while it is mounted, and reading entries is about 10% faster.
- The C++ library's `archive.h` must be taken together with the new library: the archive object's layout changed.

Summary: Split archives stay split and an interrupted save can be finished safely, hbacs no longer loads a whole archive into memory to list or verify it, and a mounted archive is no longer broken by another program's save. (2026-09-30)
