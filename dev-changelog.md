## Saves are crash-safe in both libraries, and an interrupted split save can be finished

### Native

**Fixed**
- A crash or kill during any `hb::hba` save (`hbacli add/remove/move/compact/train-dict`) can no longer truncate or tear an archive: the in-place `write_file` is gone, and each volume is written to `<file>.tmp`, flushed, re-read and compared, then swapped into place with a single replacing rename (`FileRenameInfoEx` with POSIX semantics, fallback `MoveFileExW` REPLACE_EXISTING|WRITE_THROUGH), in the new internal `src/durable_file.{h,cpp}` (HBA-0017, spec.md sect. 8).
- A spanned save that fails after its first swap keeps the remaining `.tmp` files, the only complete copy of the new set, and its error names each final file still waiting; a failure before the first swap removes the `.tmp` files and changes nothing.
- Measured: before the fix, 10/10 kills of `hbacli add` left a torn archive; after it, 96 kill tests across Release/Debug and single/spanned left 0 torn files.

**Added**
- The end of a save removes `.tmp` orphans and sidecars beyond the new count left by an earlier failed or killed save.
- Debug selftest case 10: a failed save leaves the old files byte-identical; orphan cleanup; a reader holding the file; a failure after the first swap keeps and names the `.tmp` files, and renaming them gives a set identical to a clean save.

**Changed**
- A save fails cleanly, file unchanged, while another process holds the target open without delete sharing (sharing conflicts retried 20 x 50 ms); a reader with delete sharing, including a mapped view, keeps its old bytes while the save succeeds.
- `hbacli add` on general.hba costs +122 ms median (+5.8% Release, +5.4% Debug; ranges overlap); the flush costs about 25 ms and the re-read about 15 ms per 36 MB.
- `hba.vcxproj` adds `durable_file.cpp`; no public API or byte change, and no new link dependency.

### .NET

**Fixed**
- `SaveSplit` swaps each file in with the same single replacing rename as C++ (new internal `DurableFile.cs`) instead of `File.Replace`, whose `ReplaceFileW` can fail with no file left at the final name.
- A sidecar `.tmp` that fails part-way is registered for cleanup before it is written, so it is removed.
- A spanned save that fails after its first swap keeps the remaining `.tmp` files and throws an `IOException` naming each final file still waiting; before, the catch deleted them and both the old and new sets were lost.

**Changed**
- A save reads each `.tmp` back and compares it before the swap: `hbacs add` on general.hba 2605 -> 2622 ms median (Release, n=11).
- Kill tests (Release): 120 single-file and 75 spanned kills, 0 torn or missing files; mixed sets were all rejected.

### Test

**Added**
- Independent verification of HBA-0017, Debug and Release:
  - harness 2441/2441 (Debug), 2496/2496 with the real general.hba and 200/200 on the real spanned minimaps (Release);
  - 128 kills of `add` across both CLIs and configs: every archive was whole old or whole new and verified, and the next save swept every orphan `.tmp`;
  - mid-set swap failures in both writers kept and named the `.tmp` files, and renaming them gave a set both CLIs verify;
  - a reader with delete sharing kept the old bytes while the save succeeded.
- Measured `add` medians on general.hba: hbacli 2064 ms, hbacs 2538 ms (Release).
- Not covered: Release spanned writes (`splitwrite` is Debug-only) and `convert-client` end to end (noted on HBA-0023).
- HBA-0029 filed at Helbreath's request (HB-0216): Debug hash.cpp is unoptimized, so Debug materialize is +25-33% slower since HBA-0009.

### Project

**Changed**
- `docs/hba/spec.md` sect. 8 gains a "Saving" paragraph both writers follow: `.tmp` sibling, flush, swap, per-file guarantee, readers ignore `*.tmp`, keep and name the `.tmp` files after the first swap, and when orphans may be removed.
- New tickets: HBA-0025 (ticket system 1.1.0 upgrade, filed at Ticket Master's request), HBA-0026 (a mount is not a snapshot across another process's save), HBA-0027 (hbacli mutations collapse a spanned set), HBA-0028 (checked roll-forward for an interrupted spanned save).
- HBA-0006 records that the hooks ship in 1.1.0 and the user approved installing them with HBA-0025.

Summary: Native and .NET writers save through `.tmp` files with a flush, re-read and single replacing rename per spec.md sect. 8, keep the `.tmp` files when a spanned save fails mid-set, and were kill-tested with no torn file. (2026-09-30)
