## Every read checks the entry's content hash, and verify reports every bad entry

### Native

**Fixed**
- `hb::hba` `archive::open` and `archive::materialize` go through one `decode_entry()` helper, which decrypts, decompresses and compares `hash_content(raw)` with the record's `content_hash`; a mismatch throws "content hash mismatch" and returns no bytes, for clear, encrypted and spanned entries (HBA-0009, spec.md sect. 4).
- `hbacli extract` and `extract-all` exit 1 and write no file for a corrupt entry; `add`, `remove`, `move`, `compact` and `train-dict` refuse a corrupt archive instead of re-saving its bytes under a freshly computed hash.

**Changed**
- `archive::open()` and `archive::materialize()` now throw `std::runtime_error` on a hash mismatch (signatures unchanged); the game gets the check when it re-takes `hba.lib`, and its loader already handles these exceptions from trailer, AEAD and zstd errors.
- `hbacli verify` decodes entry by entry through `mount` and reports every failing entry with its reason (`FAIL - N of M entries failed verification:`; `--json` adds `failures: [{path, error}]`); `hbacli extract` decodes only the requested entry; a failed write removes its partial file.
- Measured on general.hba (92.27 MB raw, median of 9, two rounds): Release open and mount-read cost is within noise (hash about 6 ms, ~15 GB/s); Debug is +22-25% (hash ~1.9 GB/s).

**Added**
- Debug selftest case "corrupt entry rejected on open + materialize".

### .NET

**Fixed**
- `hbacs verify` reports every entry that fails (content hash, AEAD tag, zstd) instead of stopping at the first, with the same text and `--json` shape as hbacli (`entries`, `ok`, `mismatched`, `failures`) (HBA-0014, spec.md sect. 4).

**Changed**
- `hbacs verify` decodes one entry at a time and unloads it, so memory stays at one entry.

### Test

**Added**
- HBA-0009 verified in Debug and Release: two corrupted entries in a general.hba copy are listed by `verify`, refused by `extract` / `extract-all` / re-saving commands with no bytes written, on clear, encrypted (including a valid AEAD tag over a wrong stream) and spanned (minimaps, 188 entries, 1.09 GB raw) archives; intact archives from both tools cross-read with sha256 match.
- Findings filed: HBA-0011 (saving a mounted archive, unreproduced), HBA-0012 (list/tree/inspect/stats fail on one corrupt entry, both CLIs), HBA-0013 (stale `archive.h` comment), HBA-0014 (hbacs verify stopped at first failure, fixed here), HBA-0015 (spec silent on header offsets vs footer), HBA-0016 (hbacs zstd error text).

### Project

**Changed**
- `docs/hba/spec.md` sect. 4 and `spec.html` add the read-side check: every read path recomputes xxhash3-128 after decrypt and decompress and fails without returning bytes on a mismatch, for clear and encrypted entries; verify reports every mismatch.

Summary: Native and .NET readers enforce spec.md sect. 4's new read-side content-hash check on every path, verify lists every failure in both CLIs, and test verified it on clear, encrypted and spanned archives. (2026-09-30)
