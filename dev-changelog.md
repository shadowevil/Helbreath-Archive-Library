## hbacs reads only what it needs, and a mounted archive is a snapshot

### Native

**Fixed**
- A mounted archive no longer reads a re-saved file with its old index: `mount()` opens every volume once (read and delete sharing, no write sharing) and `materialize()` reads through those handles with positional reads, safe from several threads (new `mounted_file.{h,cpp}`). Repro, Release, entries failing after another process re-saved a mounted archive: `remove` 1 of 43 -> 0, `train-dict` 43 of 43 -> 0, spanned minimaps `remove` 187 of 188 -> 0; no misreads before or after. Debug selftest case 11 covers it (HBA-0026).
- `materialize()` on an `open()`ed (not mounted) archive indexed an empty vector (undefined behaviour); it now returns the entry's verified payload.

**Added**
- `mount()` checks, once all volumes are open, that each name still holds the file it opened, and retries up to 5 times 50 ms apart before failing with "mount again". Under continuous spanned re-saves: Release 26,756 mounts, 107 retried, 0 failed, 1.5 M reads without a failure (measured, 30 s).

**Changed**
- A mounted archive holds its files open (1 handle plus 1 per sidecar; the game's 7 archives hold 11) until the last copy is destroyed. Writing into them in place (copy over, robocopy) is refused while mounted; our save's POSIX rename still replaces them, and deleting a held sidecar still works. The `MoveFileExW` fallback cannot replace a mounted file (error 5); it is unreachable on NTFS.
- `materialize()` is about 10% faster (measured, medians: general 156 -> 139 ms, tiles 437 -> 390 ms, minimaps 2160 -> 1927 ms Release; Debug alike).
- **Binary-breaking for Helbreath:** the private layout of `hb::hba::archive` changed (`volume_ref::file` is now a shared handle; new private `mount_once`). No signature changed, but `archive.h` must be taken with the new `hba.lib`.

### .NET

**Fixed**
- Saving an encrypted archive after a `Move` failed ("decrypt failed ... authentication failed"): the decrypt used the entry's new path as AAD; it now uses the path the blob was written under. In the Workbench, moving a folder in an encrypted archive could not be saved.

**Added**
- `Archive.Verify()` (every failure, entries from disk only) and `Archive : IDisposable`. An opened archive holds its files open, shared for read, write and delete; the Workbench should `Dispose()` an archive it closes or reloads (HBA-0022).

**Changed**
- `Archive.Open` reads only the header, footer and directory; payloads are read per entry from the file(s) on demand (new `Payload.cs`). `hbacs list`/`stats`/`inspect`/`tree` peak at 26.6 MB on the spanned minimaps set (was 457 MB) and take 61 ms (was 244 ms), Release; general.hba 26.4 MB (was 60.6 MB). Debug alike. All measured, median of 7 (HBA-0022).
- `hbacs verify` reads one entry at a time through reused buffers: 77.7 MB peak on minimaps (was 2082 MB) and 1648 ms (was 3147 ms), Release; general.hba 43.8 MB (was 190 MB). Every failure is still reported (HBA-0022).
- After a save, entries from disk read from the saved file(s) (a "save as" reads from the new path), and a save no longer leaves every entry resident. A file replaced by rename does not affect an open archive; a file rewritten in place makes reads fail through the size or hash check.
- Open refuses an index record whose path or meta slice reaches outside its own section.

Summary: hbacs and Hba.Core read only the directory for metadata and one entry at a time for verify, so memory no longer grows with the archive; a mounted `hb::hba` archive keeps reading its own snapshot while another process re-saves it. (2026-09-30)
