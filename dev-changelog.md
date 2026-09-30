## Damaged headers are rejected, listing never decodes payloads, and a cross-check harness exists

### Native

**Fixed**
- `open()` and `mount()` check the header against the footer before reading any trailer section (spec.md sect. 10, including the tiling rule); a damaged offset now gives "hba: header is inconsistent with the footer: <check>" instead of a seek failure or, for `index_offset += 16`, a ~52 GB allocation (HBA-0015).
- Every read checks that an entry's blob lies inside its volume and that the zstd frame's declared content size equals `raw_size` before allocating (`archive.cpp`, `codec.cpp`).
- Saving or modifying a mounted archive (`save`, `save_split`, `train_dictionary`, `set_dictionary`, `set_encryption`, `add`, `put`, `remove`, `move`) throws "archive is mounted read-only"; before, saves wrote empty payloads, `train_dictionary` cleared the dictionary, and `remove`/`put` made `materialize` return a neighbouring entry's bytes under a passing hash check (HBA-0011).
- `hbacli list`, `tree`, `inspect` and `stats` use `mount()` and never decode payloads, so one corrupt entry no longer stops them; output is byte-identical on 94 captured outputs across 12 archives, and list/stats on general.hba drop from ~175 ms to ~8.5 ms in Release (HBA-0012).

**Added**
- `entry::raw_size` in `include/hba/archive.h`; this changes `entry`'s layout, so the game must take `hba.lib` and the headers together (no code change needed).
- Selftest cases for damaged headers, the read-only mounted archive and record size checks.

**Changed**
- The header's `data_offset` is used instead of the constant 128, and the C++-only "trailer starts at the dictionary or meta" check is replaced by the spec's tiling rule.
- The `archive.h` header comment describes the current library (HBA-0013).

### .NET

**Fixed**
- `Archive.Open` validates the header against the footer, tiling included, before reading the trailer, and rejects the damaged `index_offset` it used to read through (HBA-0015).
- The lazy entry loader checks `[offset, offset + stored_size)` against its volume and the zstd frame's declared size against `raw_size` before sizing any buffer.
- `hbacs list`, `inspect` and `stats` read sizes and flags from the index instead of decoding payloads, so one corrupt entry no longer aborts them; output unchanged, 3-4x faster on general.hba (HBA-0012).
- zstd, AEAD and data-range failures name the entry (`zstd decode failed for '<path>'`, `decrypt failed for '<path>'`) (HBA-0016).

**Changed**
- `Archive.Open` uses the header's `data_offset` for the volume layout and no longer requires `trailer_offset` to equal `dict_offset` or `meta_offset`.
- HBA-0011 checked on the C# side: saving after the lazy `Archive.Open` writes correct payloads (add, remove, train-dict verified), so no change.

### Test

**Added**
- Harness runs on this set: Debug 2441/2441, and Release 2943/2943 with the real general.hba, spanned minimaps.hba and sounds.hba (test agent; the PM's own runs matched).
- Hand checks in Debug and Release: HBA-0011 via `hbacli selftest` PASS plus a remove, move, train-dict, compact and add sequence on a general.hba copy (43/43 sha256); HBA-0012 metadata commands on a corrupt copy in both CLIs, with identical JSON across the CLIs. HBA-0015: 26 header-damage cases x 4 variants and 16 truncation/footer cases, all rejected at 2-30 MB peak. HBA-0016: entry-named zstd and AEAD errors in hbacs. The zstd declared-size guard is unverified for hbacs; the forged frames were rejected, but it was not possible to tell which check fired.
- Measured median list/stats on general.hba: hbacli 13 ms, hbacs 107-118 ms (Release and Debug).
- Findings filed: HBA-0021 (unvalidated algo/flag fields; CLIs disagree on `encryption_algo` 0), HBA-0022 (hbacs metadata commands read the whole data region, verify peaks ~2 GB on minimaps), HBA-0023 (harness gaps), HBA-0024 (error wording, unchecked `--level`).

### Project

**Added**
- `tools/xcheck/xcheck.py`, the cross-validation harness (HBA-0004): each CLI writes clear, dictionary, encrypted and encrypted+dictionary archives and both read them (verify, list, stats, inspect, extract by sha256); an add/remove/move/compact sequence alternating the CLIs; 2 corrupt entries, 6 header-damage cases and truncation must be rejected alike; golden archives; optional `--real` archives; exits 1 on any disagreement, caps each CLI at 8 GB through a Windows job object, and removes its marked scratch folder.
- `tools/xcheck/golden/`: six golden archives (clear, dict, enc from each CLI), `manifest.json` and a public test key, regenerated only with `--regen-golden`; `.gitattributes` marks `*.hba`, `*.hbap*` and `*.key` binary so git never converts their line endings.

**Changed**
- `docs/hba/spec.md` sect. 10 and `spec.html`: header validation MUST (data_offset, data_used, index_size, hashtable_slots, dictionary flag and size, section ranges, and exact tiling of the trailer) and no allocation from an unchecked size; sect. 3: a compressed blob is exactly one zstd frame.
- `docs/hba/toolkit.md` lists the commands both CLIs actually have, drops `hba.slnx`, `helbreath.slnx` and the `xcheck` command, corrects where `--level` applies, and points at the harness (HBA-0003); `README.md`, `.claude/docs/team_workflow.md` and the `test` brief point at the harness too.
- New tickets from this pass: HBA-0017 (C++ save not atomic, high), HBA-0018, HBA-0019, HBA-0020.

Summary: Native and .NET readers enforce spec.md sect. 10's header validation and allocation guards, both CLIs list without decoding, C++ refuses to modify a mounted archive, and the project gains the xcheck harness with golden archives. (2026-09-30)
