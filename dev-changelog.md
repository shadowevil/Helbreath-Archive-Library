## Saves copy unchanged entries instead of recompressing them, check what they copy, and refuse a corrupt archive

### Native

**Fixed**
- A re-save no longer recompresses every entry: `save()` copies the stored blob of each entry it does not touch (spec sect. 8, "Unchanged entries"), so an entry stored raw on purpose stays raw (HBA-0039) and `hbacli remove` on the minimaps set (188 entries, 451 MB stored, 4 sidecars) went from 45.4 s and 2355 MB peak to 1.85 s and 111 MB in Release, 1.91 s Debug (measured, median of 5; recompression was 81-90% of the old save) (HBA-0036).
- `archive::open()` of a spanned set holds every volume and re-checks their identity with retries, like `mount()` (HBA-0034).

**Added**
- `archive::edit(path, key)`: opens for mutation without decoding payloads; `hbacli` add, remove, move, compact and split use it.
- `archive::recompress_all()`: the explicit recompress, which re-decides compression per entry; `train-dict` uses it.
- `include/hba/profile.h` (`phase_times()`), `src/phase_timer.h`, `src/profile.cpp` and `hbacli <command> --profile`: per-phase save timings (read, hash, verify, compress, write, flush, reread, swap) on stderr.
- `hbacli remove <archive> <path> [<path> ...]`: several entries in one save; a missing path fails before saving, a repeated path is removed once.
- Debug selftest: a corrupt entry (raw, zstd, encrypted, in a sidecar) refuses add, remove-of-another, move, compact, split, recompress and encryption-off with every file byte-identical and no `.tmp`; two corrupt entries are both named; removing or replacing both in one save succeeds.

**Changed**
- A save verifies every blob it copies before writing any `.tmp` (decode and content hash, up to 4 threads - `verify_threads_max` in `archive.cpp` - decoded bytes dropped), and throws `std::runtime_error` naming every failing entry by its on-disk path; nothing is written and every file stays as it was (user decision, 2026-09-30; spec sect. 8). Blobs already decoded by `open()` are not checked twice; re-sealed and recompressed entries are collected into the same refusal. The check costs about 0.8 s on minimaps (verify phase, measured) and raises the peak from 11 MB to 111 MB (33 MB with one thread, 2.2 s).
- An encryption change re-seals each blob and keeps its compressed form.
- **Binary-breaking for Helbreath:** the layout of `hb::hba::archive` changed again and `open()` now holds the archive's files; `archive.h` and the new `profile.h` must be taken with the new `hba.lib`.

### .NET

**Fixed**
- `Archive.Save` / `SaveSplit` copy the stored blob of every entry they do not touch through a streaming `DurableFile.Writer`, so stored-raw entries stay raw (HBA-0039) and `hbacs add` / `remove` on minimaps went from about 39 s and 2.3 GB to about 3-5 s and 88 MB (measured, median of 5, two series; flush on this disk swings 0.4-2.9 s) (HBA-0036).

**Added**
- `CorruptEntriesException : IOException` with `Entries` as `(Path, Error)` sorted by path, in `Verify()` wording.
- `Save(..., bool recompress = false)` and `SaveSplit(..., bool recompress = false)`: the explicit recompress.
- `Hba.Core.Profile` (`Enabled`, `PhaseTimes()`) and `hbacs <command> --profile`.
- `hbacs remove <archive> <path> [<path> ...]`: several paths in one save; a missing path fails before saving, a repeated path is removed once.

**Changed**
- A save checks every blob it carries over (decrypt, decompress, content hash) from the single read that feeds the copy, one entry at a time in reused buffers; a corrupt entry makes it throw `CorruptEntriesException` naming every corrupt entry, remove its `.tmp` files and leave every final file and the `Archive` object as they were (user decision, 2026-09-30; spec sect. 8). The check is 1.7-3.7 s on minimaps (measured; managed zstd, single thread; HBA-0050).
- **Workbench must act:** catch `CorruptEntriesException` before a general `IOException` handler; a `catch (InvalidDataException)` around `Save` or `TrainDictionary` no longer sees corrupt entries; recovery is removing or replacing every listed entry in one save.
- `Archive.TrainDictionary` throws `CorruptEntriesException` listing all corrupt entries (was `InvalidDataException` for the first) and leaves the dictionary unchanged.
- Save progress is byte-weighted and reaches 1.0 only after the last file is proven; content edits go through the `Raw` setter.
- The re-read proof compares length and an XXH3-128 digest taken while writing (hb::hba compares byte for byte); recorded in spec sect. 8.

**Removed**
- Internal `Payload.CopyStored` and `Archive.RecryptEntry`, replaced by `ReadStored` / `DecodeStored` / `ResealEntry`.

### Test

**Added**
- `tools/xcheck/xcheck.py`: `check_blobs_kept` asserts that every untouched entry's stored bytes, size and flags survive each mutation (matrix, spanned, re-split); the damage section asserts that `add` and a single `remove` on a set with corrupt entries exit 1, name them and change no byte, in both CLIs, and that `remove <t0> <t1>` then succeeds and verifies. Result: Debug 6244 checks, Release 6243, 0 failed; highest CLI peak 92 MB.

- Independent verification on copies of the real minimaps set and general.hba, both CLIs, Debug and Release: after every mutation both CLIs verify OK, the stored blob bytes of all untouched entries are identical, the set stays spanned at its cap; two and five corrupt entries are all named by every mutating command with every file SHA-256 identical and no `.tmp`; cross-CLI 7-step chains 32/32; stays-raw on a synthetic set 36/36 (no real entry is stored raw). Measured medians: `hbacli` 1.6-3.1 s and 102-112 MB, `hbacs` 2.5-5.3 s and 85-88 MB (flush noise dominates the spread); a refused save takes 0.7 s (`hbacli`) and 1.7-2.0 s (`hbacs`). Not tested: encrypted real archives, the pre-change baseline.

### Project

**Changed**
- `docs/hba/spec.md` sect. 8 (mirrored in `spec.html`): new "Unchanged entries" (blob copy; the cases that re-encode; an encryption change keeps the compressed form; a save verifies every blob it copies, may check several at once, and refuses naming every failing entry; opening stays lazy) and the two re-read proofs.
- `docs/hba/toolkit.md`: saves copy and check, `remove` with several paths, `--profile`, measured save times, holding files for `mount()`, `open()` and `edit()`.
- Ticket system 1.2.1 -> 1.2.2 (HBA-0049): `tickets.py` (exclusive create, temp-then-replace writes, import), hooks self-test `--scratch`; read-only review PASS; self-test 365 assertions, 0 failures, staged and installed; identify 14/14, 24/24; `.gitignore` ignores `.claude/tickets/*.tmp`.
- Filed HBA-0045 to HBA-0048 and HBA-0050 to HBA-0052 (all low).

Summary: Native and .NET saves copy unchanged blobs and verify them before any swap, refusing on corruption; the spec, harness and toolkit doc follow, and the ticket system is 1.2.2. (2026-09-30)
