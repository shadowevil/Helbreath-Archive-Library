## hbacs reads only what it needs

**Fixed**
- Saving an encrypted archive after moving entries in it no longer fails.

**Added**
- Hba.Core archives can be disposed, and have a verify method that reports every failing entry.

**Changed**
- `hbacs list`, `stats`, `inspect` and `tree` read only the archive's directory: on a 451 MB split archive they use 27 MB instead of 457 MB and run four times faster.
- `hbacs verify` checks one entry at a time: 78 MB instead of 2 GB on the same archive, and about twice as fast.
- An archive opened with Hba.Core keeps its files open and reads payloads from them when needed, instead of loading everything into memory.

Summary: hbacs and Hba.Core no longer load a whole archive into memory to list or verify it. (2026-09-30)
