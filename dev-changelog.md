## hbacs reads only what it needs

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

Summary: hbacs and Hba.Core read only the directory for metadata and one entry at a time for verify, so memory no longer grows with the archive. (2026-09-30)
