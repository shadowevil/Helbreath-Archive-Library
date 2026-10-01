## Saves copy unchanged entries instead of recompressing them, check what they copy, and refuse a corrupt archive

**Fixed**
- Adding, removing, moving, compacting or splitting no longer recompresses the whole archive: on a 451 MB split archive `hbacli` takes about 2 s instead of 45 s, and `hbacs` about 3-5 s instead of 39 s.
- Those commands use about 110 MB (`hbacli`) and 90 MB (`hbacs`) on that archive instead of 2.3 GB.
- An entry that was stored uncompressed on purpose stays uncompressed when the archive is saved again.

**Added**
- `remove <archive> <path> [<path> ...]` in both CLIs removes several entries in one save.
- `--profile` on any command in both CLIs prints the time spent in each phase of a save.
- Hba.Core reports corrupt entries found by a save as one error that lists every entry and its cause, and has an explicit recompress option on save.
- The C++ library can open an archive for editing without decoding its payloads, and has an explicit recompress-all.

**Changed**
- Every save checks each entry it carries over, and if one is corrupt it fails, names every corrupt entry and changes nothing on disk; removing or replacing all of them in one command makes the archive saveable again.
- Opening, listing and mounting stay fast and do not check every entry; `verify` does.
- Training a dictionary is now the one command that recompresses every entry.
- The C++ library's headers must be taken together with the new library: the archive object's layout changed, and an opened archive now keeps its files open.
- Hba.Core callers that caught an invalid-data error around a save must catch the new corrupt-entries error instead.

Summary: Saving a large archive takes seconds instead of most of a minute, and a save now refuses to carry a corrupt entry along instead of copying it silently. (2026-09-30)
