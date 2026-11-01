## Stricter, safer archives: damaged or unsafe archives are refused at open, saves protect interrupted work, extract cannot escape its folder, and both CLIs match command for command

### Native

**Fixed**
- Open rejects unsupported encryption_algo/kdf_algo, undefined header flags, and index records that reach outside their sections, set undefined bits, are encrypted against the header, or store an uncompressed blob whose size disagrees with raw_size, with `corrupt archive: ...` (spec sect. 10; HBA-0018, HBA-0021).
- Entry paths are validated per spec sect. 6 (`invalid_path_reason()`, `printable_path()`): refused on add/move with `invalid entry path '<path>': <reason>` and rejected at open; device names include COM/LPT + superscript digits and ignore trailing spaces before the first '.' ("CON .txt") (HBA-0065).
- `hbacli extract-all` joins and normalises each output path, refuses one outside the output folder, and refuses links (reparse points) below it; relative non-existent output folders work (HBA-0065).
- A save of a set recording part_size_bytes 0 is refused with the contract message (spec sect. 8; HBA-0042).
- A save refuses standing `.tmp` files of any file it will write or remove (directory scan for `<name>p<digits>.tmp`, so gaps are covered) unless saving over its own set and a full verify passes; the check runs before any copy or encode; the message lists them in sidecar-number order (HBA-0051).
- Re-save and compact keep shared unencrypted blobs shared, keyed by volume and physical offset, and check each once (spec sect. 4; HBA-0052).
- A wrong key on an archive with an encrypted dictionary says `wrong key for <archive>` (HBA-0061).
- `split --part-size` and `--capacity` reject bad values with `invalid --part-size '<value>': expected a number of bytes`; a too-small cap says `part size <N> is too small; the smallest workable cap is <M> bytes` (HBA-0043, HBA-0062).
- Non-cp1252 file names no longer throw: hbacli uses `wmain` and paths are compared as wide strings (`detail::path_text`).
- The selftest writes only under its own scratch folder (`--scratch`) and removes it; it never uses the system temp (HBA-0020).

**Added**
- `--recompress` and `--level N` on hbacli's saving commands, level range-checked (HBA-0045, HBA-0024).
- `largest volume: <N> bytes` in `split` and `stats`, `largest_volume_bytes` in their JSON, and `split --json` (HBA-0044).
- Library calls `archive::set_compress`, `set_compression_level`, `volumes`, `cap_unrecorded`, `min_part_size_bytes`, `detail::sidecars_with_temps`.
- Selftest cases 18-31 and 27b, including the concurrent re-save stress test of `open()` (HBA-0034).

**Changed**
- Consumers must rebuild: `save()`/`save_split()` are non-const and the `archive` class layout changed; after a successful save the archive reads from the files it wrote, also when created in memory (HBA-0046).
- A changed compress choice re-encodes just that entry; a re-seal failure fails the save before any swap, naming the entry (HBA-0046).
- zstd: a declared content size must equal raw_size, a frame without one must decode to exactly raw_size; failures read `entry '<path>': zstd decode failed: <detail>` (HBA-0031, HBA-0024).
- `train-dict` uses `edit()` with a 64 MiB sample cap: peak 456 -> 144 MB and 5.8 -> 4.0 s on effects.hba, Release (measured) (HBA-0047).
- Open and verify times on the shipping archives unchanged within noise; all 7 shipping archive copies (7289 entries) verify under the new rules (measured).

### .NET

**Fixed**
- Header and record checks at open with `corrupt archive:` messages, in one `ReadRecords` pass; entry paths validated on their stored UTF-8 bytes without allocating (`EntryPath.Problem`) (HBA-0018, HBA-0021, HBA-0065).
- Open cost at 250k entries at parity with before the wave: Release plain 281.8 -> 254.6 ms, encrypted 267.3 -> 282.0 ms (second run 300.2 -> 291.1 ms); Debug plain 368.3 -> 329.4 ms, encrypted 322.6 -> 326.4 ms (measured, medians, noisy machine).
- Invalid entry paths refused on add/move (`ArgumentException`) and on save (`InvalidOperationException`, including unpaired surrogates); extract-all verifies first, then checks for escapes and links before creating folders and again before each write (HBA-0065).
- zstd frames with no declared size are accepted (HBA-0031).
- Shared blobs stay shared on re-save and compact (HBA-0052).
- An archive created in memory copies on its second save (HBA-0046).
- Standing `.tmp` files are protected; `FindSaveTempFiles` lists the folder for `<name>p<digits>.tmp` (gaps included), names them from the primary's spelling in sidecar-number order, and is used by the save, finish-save and the hbacs hint (HBA-0051).
- Spanned open re-checks the parts and retries: failed opens under concurrent re-save 147/10,035 -> 0/5,139 (measured) (HBA-0041).
- Wrong key refused on every hbacs command (HBA-0061).
- More than 65,535 sidecars is refused before any file is written; paths over 65,535 bytes are refused instead of truncated.
- CS8602 warning (HBA-0063).

**Added**
- hbacs `move`, `compact`, `extract-all`, `--recompress`, `--level`, `split --json`, and the largest-volume line/field (HBA-0024, HBA-0044, HBA-0045).
- `Archive.MinPartSizeBytes()`, `PartSizeTooSmallException`, `Archive.VolumeFileLengths` (HBA-0062, HBA-0044); minimum part size matches hbacli (901 for 7 entries, 283 for 1, measured).

**Changed**
- The save path allocates about 260 B per entry instead of about 1.1 KB; save 1391 -> 998 ms at 250k entries, Release (measured) (HBA-0064).
- `train-dict` uses bounded samples and leaves entries unloaded: 188 -> 142 MB on general.hba (measured) (HBA-0047).
- The zstd level range (-131072..22) is enforced inside Hba.Core (`Save`, `SaveSplit`, `Codec.ZstdCompress`) with `ArgumentOutOfRangeException`.
- Cap-0 refusal and zstd error wording follow the contract (HBA-0042, HBA-0024).
- `Entry.Raw` docs: bytes changed in place without assigning `Raw` are not saved.
- Workbench API notes: `ArgumentException` on invalid paths, `PartSizeTooSmallException`, file handles kept after a save, Open may wait about 200 ms during a spanned swap.

**Removed**
- Stale `bin/x64` and `obj/x64` build output (HBA-0058).

### Test

**Added**
- Hba.Core test suite 105 -> 137 tests, all passing in Debug and Release.
- xcheck extended with sections `rules`, `zstdframe`, `shared`, `standing`, `cap`, `wrongkey`, `cross` and `late` (header/record/path refusals, undeclared zstd frames, shared blobs through compact/move, standing `.tmp` incl. gaps and message order, cap 0, minimum part size, largest volume, wrong key on 15 commands, cross recompress/split); new `tools/xcheck/forge.py` (re-seals patched archives) and `tools/xcheck/xxh3.py` (pure-Python XXH3-64/128).
- xcheck on the final build: Debug 8391/8391, Release 8390/8390 passed (measured; was 6244 checks).

### Project

**Changed**
- `docs/hba/spec.md`: sect. 4 shared blobs, sect. 6 valid entry paths, sect. 8 unchanged entries / standing `.tmp` / cap 0 / concurrency (HBA-0037), sect. 10 header, record and zstd validation.
- Filed HBA-0062 to HBA-0066 (HBA-0066 closed wont_do at rank 3/10); HBA-0048 stays blocked on an exFAT/FAT/SMB volume.
- CLAUDE.md: findings are ranked out of 10 and only 5+ is filed (user rule, 2026-10-31); new log-only project hook P1 (`.claude/hooks/project/`, wired in `.claude/settings.json`, reviewed PASS, self-test 102/0) logs a `tickets.py new` without the rank line.
- `.gitignore`: `.claude/scratch/`.
- Requested a `verified` ticket status from Ticket Master (their B59, planned for 1.4.0).

Summary: Native and .NET implement the new spec sect. 4/6/8/10 rules (open-time validation, path safety, standing-.tmp protection, shared blobs, cap 0), the CLIs reach parity, and xcheck is extended; consumers of hb::hba must rebuild. (2026-10-31)
