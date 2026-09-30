## Saves are crash-safe in both libraries, and an interrupted split save can be finished

**Fixed**
- A crash or kill in the middle of saving an archive with the C++ library or `hbacli` can no longer destroy it: the file on disk is always the complete old archive or the complete new one.
- The C# library's save can no longer fail in a way that leaves no archive at its name.
- If a split archive's save stops part-way, the new files are kept next to the old ones and the error says which to rename to finish it, instead of losing both versions.

**Changed**
- Saving takes slightly longer (about 5% on a 36 MB archive) because each file is flushed and checked before it replaces the old one.
- A save now fails cleanly, leaving the archive untouched, if another program holds the file open without allowing it to be replaced.

Summary: Archive saves are now crash-safe in both libraries, at a small cost in save time. (2026-09-30)
