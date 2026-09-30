## zstd level 9 is the writer default, and the level is no longer part of the format

### Native

**Changed**
- `hb::hba::default_zstd_level` (`include/hba/codec.h`) is 9, not 19, and its comment says it is a writer default, not part of the format (spec.md sect. 3); archives the game's tools save get about 8-10% larger and pack 11-15x faster, and readers are unaffected.

### .NET

**Changed**
- `Format.ZstdLevel` is 9, not 19; it is the default for `Archive.Save` / `SaveSplit` and for `hbacs` commands without `--level`; callers compiled against the old const keep 19 until rebuilt, and the Workbench picks up 9 on its next build (it passes its own setting, default 9, anyway).
- `hbacs convert-client` takes its `--level` default from `Format.ZstdLevel` instead of a hardcoded 9 (behaviour unchanged).

**Removed**
- The "must match hb::hba::default_zstd_level for cross-writes" claim on `Format.ZstdLevel`.

### Test

**Added**
- HBA-0008 verified in Debug and Release on real client data (general.hba, 92.27 MB raw): cross-check both ways 44/44 sha256, hbacli and hbacs write byte-identical archives at level 9, dictionary and `--encrypt` cross-checks pass, and archives at levels 1/3/9/19 read in both tools.
- Measured level 9 against 19 (median of 5): Release pack 2.78 s vs 38.18 s (hbacs), 35,995,884 vs 33,314,876 bytes; level 19 is 7.5-9.0% smaller over three client sets and verifies 11-15% slower in Release.
- Found that the C++ reader skips the `content_hash` check on clear entries, so `hbacli extract` writes corrupt bytes with exit 0 (HBA-0009, high, open).

### Project

**Changed**
- `docs/hba/spec.md` sect. 3 and `spec.html`: the zstd level is the writer's choice, is not recorded in the file, and readers must decode any level; the "level 19, must match" pin is gone and both toolkit writers default to 9 (non-normative).
- `docs/hba/conversion.md` sect. 1 gives the measured level trade-off instead of "does NOT affect runtime decode speed"; `docs/hba/toolkit.md` sect. 5 notes the default and `hbacs --level`.
- HBA-0007 records Ticket Master's confirmation that our reported items ship in ticket system 1.1.0.

Summary: Native and .NET writers default to zstd level 9, and spec.md sect. 3 makes the level a writer choice; test verified the cross-check and measured 9 against 19, and filed HBA-0009. (2026-09-30)
