## Linux and CMake support, layered mounting with whiteouts, and a documented write API

### Native

**Added**
- Linux support for hb::hba and hbacli (HBA-0071): POSIX file IO for mounts (`open`/`pread`, `st_dev`/`st_ino` identity) and for the atomic save (temp, `fsync`, rename, folder `fsync`, re-read proof); AES-256-GCM through OpenSSL libcrypto (3.0+) with the same bytes and the zero-length tag check; random from `getrandom`; a standard `main` on Linux (`wmain` kept on Windows). Linux consumers link libcrypto and pthreads (the CMake targets carry them).
- CMake build beside the MSBuild solution: targets `hba` (alias `hb::hba`), `zstd`, `xxhash`, `nlohmann_json`, `hbacli`, optional `hba_pack_example` (`HBA_BUILD_PACK_EXAMPLE`); zstd and `hash.cpp` optimised in Debug as in MSBuild; no downloads. Build dirs `build/cmake-linux-<config>` and `build/cmake-windows`.
- Whiteout entries (type 4, spec sect. 5; HBA-0072): `entry_type::whiteout`, `whiteout_meta`, `archive::add_whiteout`; version_minor 1 is written only when a whiteout is present (`format_version_minor_whiteout`, `format_version_minor_max`); open rejects types above 4 and malformed whiteouts (`corrupt archive: unsupported entry type <n>`).
- `hb::hba::mount_stack` (`include/hba/mount_stack.h`, spec sect. 13): push/insert/remove layers, `find`, `which_layer`, `read`, `list`, `mount_not_found_error`; a spanned set is one layer.
- hbacli `whiteout`, `stack list [--json]`, `stack find`; selftest cases 32 and 33.

**Changed**
- Breaking for consumers: `entry_meta` gains a fifth alternative (`whiteout_meta`), so exhaustive `std::visit`/`switch` code needs a case, and the `archive` class layout changed (rebuild against the new headers and lib together). `materialize` throws `'<path>' is a whiteout`; `add`/`put` refuse whiteout-typed entries.
- A save creates each `.tmp` exclusively (`O_EXCL` / `CREATE_NEW`) and on failure removes only the `.tmp` files it created; stale `.tmp` files proven by the own-set verify are removed just before their name is reused (spec sect. 8, "One writer at a time").
- `durable_file.cpp` Windows saves share the writer and re-read proof with POSIX; the Win32 calls are unchanged.
- `extract-all` skips whiteouts and counts files written; `verify` accepts whiteouts.

**Fixed**
- finish-save's full verify skips whiteouts, so a set holding one counts as verifying (a good set is never replaced by stale `.tmp` files, and an interrupted save of it can be finished).
- Undefined read of a temporary name when ordering standing `.tmp` sidecars.

### .NET

**Added**
- Whiteout entries (`EntryType.Whiteout`, `Archive.AddWhiteout`), version_minor 1 only when present, open-time validation to match (HBA-0072).
- `Hba.Core.MountStack` (`Push`, `Insert`, `Remove`, `Find`, `WhichLayer`, `Read`, `List`; `MountLayer`, `MountFind`, `MountFindKind`, `MountListing`), layers indexed bottom (0) to top.
- hbacs `whiteout`, `stack list [--json]`, `stack find`.

**Changed**
- `Entries()` can return whiteout entries; reading `Entry.Raw` of one throws `InvalidDataException("'<path>' is a whiteout")`; `Archive.Add` refuses a whiteout entry; `list` shows `whiteout`; `extract-all` skips them and counts files written.
- A save creates each `.tmp` with `FileMode.CreateNew` and on failure removes only the `.tmp` files it created; stale `.tmp` files of an own set that verifies are removed first (HBA-0071).

### Test

**Added**
- `projects/hbatool/Hba.Tests`: a committed console test runner (no framework), 64 tests, Debug and Release 64/64 (measured): whiteouts and the mount stack, the hba-19 regression rules (open-time validation, path rules, standing `.tmp`, cap 0, shared blobs, wrong key, minimum part size, zstd level and frames, sidecar limit, hbacs extract-all), exclusive `.tmp` creation, finish-save with whiteouts (HBA-0074). Run: `dotnet run --project projects/hbatool/Hba.Tests -c <cfg> -- <scratch>`.
- Cross-OS: a spanned set and a re-saved archive are byte-identical between Windows and Linux (archive id aside); an encrypted, dictionary, spanned set written on either OS verifies and extracts on the other; all 8 golden archives verify on Linux (measured).
- xcheck section `whiteout`: whiteout archives written and read by both CLIs (`list`/JSON, `verify`, `extract` refusal, `extract-all` skip, version_minor 1 -> 0), forged type-5 and malformed-whiteout refusals, a 3-layer stack (spanned base, patch with a replacement and a whiteout, encrypted mod) with identical `stack list`/`stack find` output and exit codes.
- xcheck on the final build: Debug 8491/8491, Release 8490/8490 passed (measured; was 8391/8390).

### Project

**Changed**
- `docs/hba/spec.md`: entry type 4 whiteout (sect. 4, 5, 10), new sect. 13 Mount stack, sect. 8 "One writer at a time" (exclusive `.tmp` creation, created-only cleanup) and the POSIX note on in-place writes, sect. 9 OpenSSL note.
- `docs/hba/toolkit.md` sect. 8: the C++ write API for packers, with `docs/hba/examples/pack_example.cpp` (compiles with GCC `-Wall -Wextra` and MSVC `/W4`, 0 warnings; its output verifies on both OSes) (HBA-0073).
- `hba_full.slnx` includes `Hba.Tests`; the dotnet brief says tests live there.
- Filed HBA-0070 (more audio codec ids, requested by hba-workbench), HBA-0071 to HBA-0075.

Summary: Native gains a Linux/POSIX backend and a CMake build; both libraries add whiteout entries and a mount stack (spec sect. 5/10/13) and exclusive `.tmp` creation (sect. 8); the C# side gets a committed test suite; consumers of hb::hba must rebuild. (2026-11-24)
