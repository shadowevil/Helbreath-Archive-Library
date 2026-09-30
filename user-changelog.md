## hbacs reads only what it needs, and a mounted archive is a snapshot

**Fixed**
- A mounted archive keeps reading its own content when another program re-saves it; before, some or all entries failed to read until it was mounted again.
- Saving an encrypted archive after moving entries in it no longer fails.

**Added**
- Hba.Core archives can be disposed, and have a verify method that reports every failing entry.

**Changed**
- `hbacs list`, `stats`, `inspect` and `tree` read only the archive's directory: on a 451 MB split archive they use 27 MB instead of 457 MB and run four times faster.
- `hbacs verify` checks one entry at a time: 78 MB instead of 2 GB on the same archive, and about twice as fast.
- An archive opened with Hba.Core keeps its files open and reads payloads from them when needed, instead of loading everything into memory.
- A mounted archive keeps its files open until it is released: copying over it in place is refused while it is mounted, and reading entries is about 10% faster.
- The C++ library's `archive.h` must be taken together with the new library: the archive object's layout changed.

Summary: hbacs and Hba.Core no longer load a whole archive into memory to list or verify it, and a mounted archive is no longer broken by another program's save. (2026-09-30)
