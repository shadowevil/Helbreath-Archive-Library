## Spanned sets stay spanned, interrupted saves can be finished, hbacs reads only what it needs, and a mounted archive is a snapshot

### Project

**Changed**
- `docs/hba/spec.md` sect. 8 (mirrored in `spec.html`): "Concurrency" rewritten for readers that hold their files (HBA-0026); new "Re-saving a spanned set" (keep spanned at part_size_bytes, one file when the data fits in the primary; HBA-0027) and "Finishing an interrupted save (roll-forward)" (explicit repair only; candidates = `.tmp` else final; proceed only when the current set fails and the candidates verify; the four refusals; a failed swap is an error; the `finish-save` hint; HBA-0028). Sect. 11's `part_size_bytes` is now the default cap of a re-save, and the cap is stated as a target: a blob larger than it gets an oversize volume of its own (seen on general.hba split at 1.5 MB: files up to 4.1 MB; HBA-0044).
- `tools/xcheck/xcheck.py` (HBA-0023): error text is asserted (the entry named, or "corrupt"/"truncated"/"missing" for damage, "key" for key errors); damage runs on clear, dictionary, encrypted and spanned archives, with a stored-raw and a zstd target (in a sidecar when spanned), six truncations and short or missing sidecars; list/stats/inspect/tree on a set with corrupt entries must equal the intact set and agree across the CLIs; a 256 MB peak-working-set ceiling on damaged inputs (`--damage-mem-mb`, measured per child); new sections keys (no key, wrong key, 31-byte keyfile), spanned (split, every mutation keeps the cap, re-split, join), finish (mixed sets finished by each CLI, the four refusals change no byte, a re-run completes, encrypted needs the key) and selftest (Debug); image, spritesheet and audio entries in the matrix; `--hbacli`/`--hbacs` to run copies; `--regen-golden` now writes only missing golden archives (`--regen-all` rewrites). Result: Debug 6068 checks, Release 6067, 0 failed; highest CLI peak 110 MB. Not covered, recorded: entry-level lies under a valid trailer hash (no xxh3-128 in Python's standard library).
- `tools/xcheck/golden/`: `native-spanned.hba` and `dotnet-spanned.hba` (+ `.hbap1`), written by the current writers at cap 1064960; the six existing archives and the recorded inputs are unchanged.
- `docs/hba/toolkit.md`: `split`, `finish-save`, spanned-set and holding-files behaviour, the harness sections. `docs/hba/conversion.md`: `hbacs splittest <dir>`.
- Ticket system 1.2.0 -> 1.2.1 (HBA-0040, Ticket Master's patch shipping our B35): `.claude/hooks/tickets/` replaced (the self-test writes nothing in the copy it runs from; live hook behaviour unchanged, still log-only) and the skill's version row; the tool folder is byte-identical. Read-only review PASS for both. The self-test ran on the staged copy with TMP in PM scratch: 308 assertions, 0 failures, scratch left empty; the installed hooks are byte-identical to it. identify: 1.2.1, 14/14 product files, 24/24 optional files, skill settings-only. An installed 1.2.1 self-test refuses a TMP inside the project, so under hba-lib's in-repo scratch rule it is run from a staged copy.

### Native

**Fixed**
- add, remove, move, compact and train-dict keep a spanned set spanned at its recorded part size; `save()` no longer rewrites it as one file and deletes its sidecars (HBA-0027). On a copy of the real minimaps set (4 sidecars, 99 MiB cap) all five kept 4 sidecars within the cap; compact 30.6 s spanned against 30.8 s as one file, Release, median of 5 (re-compressing about 450 MB dominates; HBA-0036).
- zstd-decode and decrypt failures name the entry's path (`... for <path>`) on materialize, extract and open (HBA-0035).
- A mounted archive no longer reads a re-saved file with its old index: `mount()` opens every volume once (read and delete sharing, no write sharing) and `materialize()` reads through those handles with positional reads, safe from several threads (new `mounted_file.{h,cpp}`). Repro, Release, entries failing after another process re-saved a mounted archive: `remove` 1 of 43 -> 0, `train-dict` 43 of 43 -> 0, spanned minimaps `remove` 187 of 188 -> 0; no misreads before or after. Debug selftest case 11 covers it (HBA-0026).
- `materialize()` on an `open()`ed (not mounted) archive indexed an empty vector (undefined behaviour); it now returns the entry's verified payload.

**Added**
- `hb::hba::finish_save(path, key)` (with `finish_save_result`, `finish_save_refusal`, `refusal_code`) and `hbacli finish-save [--json]`: the checked roll-forward of spec sect. 8 (HBA-0028). Kill tests: Debug with a pause after each swap, 12 of 12 kill points recovered (clear and encrypted), an interrupted finish-save re-run 2 of 2; Release, 80 random-time kills, 0 failures (4 mixed sets, all finished; the rest `no-tmp` or `current-set-verifies`, nothing changed).
- `hbacli split <archive> --part-size <bytes>` (0 = one file, at most 0xFFFFFFFF) and `archive::set_part_size_bytes`; `save()` writes the shape `part_size_bytes()` names. The in-memory archive keeps its cap after a save that fits in one file.
- Failures on a set with `.tmp` siblings end with the `finish-save` hint line, including the library's "save is incomplete" error.
- A Debug-only `HBA_TEST_SWAP_PAUSE_MS` hook between swaps, for kill tests; selftest cases 12-14.
- `mount()` checks, once all volumes are open, that each name still holds the file it opened, and retries up to 5 times 50 ms apart before failing with "mount again". Under continuous spanned re-saves: Release 26,756 mounts, 107 retried, 0 failed, 1.5 M reads without a failure (measured, 30 s).

**Changed**
- A mounted archive holds its files open (1 handle plus 1 per sidecar; the game's 7 archives hold 11) until the last copy is destroyed. Writing into them in place (copy over, robocopy) is refused while mounted; our save's POSIX rename still replaces them, and deleting a held sidecar still works. The `MoveFileExW` fallback cannot replace a mounted file (error 5); it is unreachable on NTFS.
- `materialize()` is about 10% faster (measured, medians: general 156 -> 139 ms, tiles 437 -> 390 ms, minimaps 2160 -> 1927 ms Release; Debug alike).
- **Binary-breaking for Helbreath:** the private layout of `hb::hba::archive` changed (`volume_ref::file` is now a shared handle; new private `mount_once`). No signature changed, but `archive.h` must be taken with the new `hba.lib`.

### .NET

**Fixed**
- Saving an archive opened from a spanned set (`Archive.Save`, hbacs add/remove/train-dict) keeps it spanned at its recorded `part_size_bytes` instead of rewriting it as one file (HBA-0027). hbacs add on the minimaps copy: 32.4 s spanned against 33.4 s before (one file), Release, median of 5; no measurable cost.
- Saving an encrypted archive after a `Move` failed ("decrypt failed ... authentication failed"): the decrypt used the entry's new path as AAD; it now uses the path the blob was written under. In the Workbench, moving a folder in an encrypted archive could not be saved.

**Added**
- `Archive.FinishSave`, `FinishSaveResult`, `FinishSaveRefusal` and `Archive.FindSaveTempFiles` (new `FinishSave.cs`), and hbacs `finish-save [--json]` (HBA-0028). Kill tests on minimaps copies: 53 kills (38 Release, 15 Debug), 0 torn files, 25 mixed sets all finished byte-identical to an uninterrupted save, 8 `current-set-verifies` with nothing changed; 27/27 deterministic cases in Debug and Release.
- hbacs `split --part-size <bytes>` (0 = one file, at most 4294967295), in Release too; failures on a set with `.tmp` siblings end with the `finish-save` hint.
- `Archive.Verify()` (every failure, entries from disk only) and `Archive : IDisposable`. An opened archive holds its files open, shared for read, write and delete; the Workbench should `Dispose()` an archive it closes or reloads (HBA-0022).

**Changed**
- `Archive.Open` reads only the header, footer and directory; payloads are read per entry from the file(s) on demand (new `Payload.cs`). `hbacs list`/`stats`/`inspect`/`tree` peak at 26.6 MB on the spanned minimaps set (was 457 MB) and take 61 ms (was 244 ms), Release; general.hba 26.4 MB (was 60.6 MB). Debug alike. All measured, median of 7 (HBA-0022).
- `hbacs verify` reads one entry at a time through reused buffers: 77.7 MB peak on minimaps (was 2082 MB) and 1648 ms (was 3147 ms), Release; general.hba 43.8 MB (was 190 MB). Every failure is still reported (HBA-0022).
- After a save, entries from disk read from the saved file(s) (a "save as" reads from the new path), and a save no longer leaves every entry resident. A file replaced by rename does not affect an open archive; a file rewritten in place makes reads fail through the size or hash check.
- Open refuses an index record whose path or meta slice reaches outside its own section.
- **Behaviour change for the Workbench:** `Archive.PartSizeBytes` is settable and chooses the shape `Save` writes (0 = one file); `SaveSplit` records its cap there; `IsSpanned` follows the last save. `Save` refuses a spanned set whose parts table records a cap of 0 until one is set (HBA-0042). The Workbench should offer `FinishSave` when `Open` fails and `FindSaveTempFiles` finds files.
- The mid-set save failure message points at `finish-save`; Debug `hbacs splittest` takes an output directory instead of writing to the system temp.

Summary: A mutation keeps a spanned set spanned, an interrupted spanned save can be finished with `finish-save` in both CLIs, hbacs and Hba.Core read only the directory for metadata and one entry at a time for verify, and a mounted `hb::hba` archive keeps reading its own snapshot while another process re-saves it; the cross-check harness covers all of it. (2026-09-30)
