# .hba toolkit architecture

Status: LANDED and shipping. Companion to spec.md (the byte layout). All four
deliverables below are implemented, cross-validated, and in production use.

Resolved (was a scope guard during initial development): the game is now wired onto
.hba - the client mounts .hba archives (including split/spanned sets) and the loose
.pak/.epak pipeline has been retired. The libraries and tools ship as their own
solution (`hba_full.slnx`, C++ and C#); the game consumes the C++ library hb::hba as a
prebuilt static library plus headers.


## 1. Deliverables

1. C++ library (hb::hba) - read / write / mount / compact + zstd + AEAD. Runtime-grade.
2. C# library (Hba.Core) - independent implementation of the same spec.
3. C# GUI tool (Hba.Workbench) - Avalonia, VSCode-style asset workbench.
4. Headless CLI - author / inspect .hba with rich output; also the cross-test harness.

The two libraries are independent implementations of spec.md, cross-validated by
`tools/xcheck/xcheck.py` (section 5): pack with C++, verify with C#, and vice versa, plus
committed golden archives from each side.


## 2. Project layout (this repo)

    projects/hba/                 C++ static library (hb::hba)
      include/hba/*.h
      src/*.cpp
    projects/hba/cli/             C++ headless CLI hbacli (links hb::hba)
    projects/hbatool/             C# side
      Hba.Core/                   C# library
      Hba.Cli/                    C# headless CLI hbacs (cross-validation counterpart)
    docs/hba/                     this spec + design
    tools/xcheck/                 cross-validation harness and golden archives

The Avalonia GUI (Hba.Workbench) lives in its own repository (hba-workshop). The C++
projects share projects/props/common.props, and `hba_full.slnx` builds C++ and C# together.


## 3. Dependencies

C++:
- zstd (compression + dictionary trainer) - vendor under external/.
- xxhash (xxhash3-64 / -128) - single-header, vendor under external/.
- AEAD: libsodium (chacha20-poly1305 + aes-256-gcm) - vendor, or a vetted single-file
  impl. Decide at implementation time.

C#:
- ZstdSharp - pure-managed zstd incl. dictionary API (no native interop).
- System.IO.Hashing - in-box XxHash3 / XxHash128.
- System.Security.Cryptography - in-box AesGcm / ChaCha20Poly1305 (no dependency).
- Avalonia + Avalonia.Themes.Fluent - shell, dark/light.
- Dock.Avalonia - VSCode paneling (activity bar / explorer / tabbed editor / panel).
- AvaloniaEdit + TextMateSharp - JSON editor with VSCode's TextMate grammar highlighting.
- NAudio + NVorbis - wav / ogg playback (Windows first). ManagedBass / LibVLCSharp are
  the fallbacks if broader codec / cross-platform playback is needed.


## 4. GUI tool (Hba.Workbench) feature map

VSCode-style shell (Dock.Avalonia), dark/light toggle (Fluent themes):
- Explorer (left): the virtual folder tree derived from entry paths. Full CRUD -
  extract, insert, remove, move/rename entries AND folders (folder ops = path-prefix
  edits per spec section 8). Drag to reorder / reparent.
- Tabbed editors (center), chosen by entry type:
  - data/json  -> AvaloniaEdit + TextMateSharp syntax highlighting, format/validate.
  - image      -> zoom/pan canvas, raw RGBA rendered to a bitmap.
  - spritesheet-> the image canvas PLUS full rectangle drawing: every frame's (x,y,w,h)
                  rect and (px,py) pivot overlaid, selectable and drag-editable; edits
                  write straight back to the meta frame table.
  - audio      -> transport (play/pause/seek) via NAudio/NVorbis + waveform.
- Bottom panel: operation log, archive stats (entry count, dead-space %, compression
  ratio), and a "compact" action.
- Encryption: open/create encrypted archives with a keyfile or passphrase; the meta and
  path data stay readable so the tree browses without a key (per spec section 9).

Rectangle editor (the spritesheet canvas) is the tool's centerpiece: a custom Avalonia
Control with a matrix RenderTransform for zoom/pan and hit-testing for rect select/drag.


## 5. Headless CLI (my authoring + cross-test harness)

Two CLIs, one per implementation: `hbacli` (C++) and `hbacs` (C#). Human and JSON output
modes (`--json` on list, inspect, stats, verify). An encrypted archive takes `--keyfile K` on
every command. Commands as built (run either tool with no arguments for its usage):
- create <archive> [--encrypt] [--keyfile K]         (AES-256-GCM)
- genkey <keyfile>                                   (random 32-byte key)
- add <archive> <path> <file> [--type data|image|spritesheet|audio]
- extract <archive> <path> <out>
- extract-all <archive> <outdir>                     (hbacli only)
- remove <archive> <path> [<path> ...]
- move <archive> <old-prefix> <new-prefix>           (hbacli only)
- list / tree <archive>                              (metadata only, no payload decode)
- inspect <archive> <path>                           (entry record + meta)
- stats <archive>
- verify <archive>                                   (trailer hash, every entry's content hash;
                                                      lists every failing entry)
- compact <archive>                                  (hbacli only)
- train-dict <archive> [--capacity <bytes>]          (build/refresh the shared zstd dictionary)
- split <archive> --part-size <bytes>                (re-save as a spanned set with that cap;
                                                      0 = one file; at most 4294967295)
- finish-save <archive> [--json]                     (finish an interrupted save from its
                                                      ".tmp" files; spec.md sect. 8)
- convert-client <client-root> <out-root> ...        (hbacs only; see conversion.md)
- peek <archive> [--json]                            (hbacs only; header only, no key: is it an
                                                      archive, encrypted, dictionary, minor version)

Spanned sets (spec.md sect. 8, 11): every command that saves keeps a spanned set spanned at the
cap recorded in its parts table, unless the data now fits in the primary, when it writes one
file. Both writers reserve 1 MiB of the primary for the parts table, so a cap must exceed about
1 MiB plus the directory (a smaller one is refused: "part size ... is too small to hold the
archive directory"). The cap is a target: a blob never straddles two volumes, so a blob larger
than the cap gets a volume of its own that exceeds it (general.hba split at 1.5 MB has files up
to 4.1 MB).

Saves copy what did not change (spec.md sect. 8, "Unchanged entries"): add, remove, move,
compact and split copy the stored blob of every entry they do not touch, without decoding it,
so a save costs the copy, a check and what changed. The check: every copied entry is decoded
and its content hash verified before anything is swapped, and nothing is re-encoded. A save
that finds a corrupt entry fails, names every corrupt entry and changes nothing. To make such an
archive saveable, remove (or replace) all the corrupt entries in one command:
`remove <archive> <path> [<path> ...]` (one save; a path that does not exist fails the command
before anything is saved; a path given twice is removed once). Measured on the 451 MB minimaps
set: `hbacli` about 1.9 s and 111 MB peak (4 checking threads), `hbacs` about 3-5 s and 88 MB
(one thread); before blob copy both took 26-45 s and up to 2.3 GB. Opening stays lazy (list, stats and the game's mount do
not check every entry). `train-dict` recompresses every entry against the new dictionary. 
`hbacli <command> --profile` and `hbacs <command> --profile` print the time spent per phase (read, verify, write, flush, reread, swap) to stderr.

Interrupted saves: a save writes every file to "<file>.tmp" before swapping any into place. If
it is interrupted between swaps, the set is mixed and every reader refuses it; a failing command
then ends with `hint: '.tmp' files next to this archive may finish an interrupted save; run:
finish-save <archive>` (on stderr for `--json` output). `finish-save` swaps the ".tmp" files in
only when the current set does not verify and the ".tmp" candidates do; otherwise it changes
nothing and says why. `--json` prints `{"ok", "finished", "swapped", "removed", "reason"}`, with
`ok` equal to `finished` and `reason` one of `no-tmp`, `current-set-verifies`,
`candidates-invalid`, `key-required` (exit 1). A failed swap is an error (exit 1, no JSON) that
names the files already swapped; running it again completes the set.

Holding files: an `hb::hba` archive, however it was opened (`mount()`, `open()`, `edit()`),
keeps every volume open (read and delete sharing, no write
sharing) until the last copy of the archive is gone, so it reads its own snapshot while another
process re-saves the set, and copying over a mounted file in place is refused. An `Hba.Core`
archive also holds its files (shared for read, write and delete; call `Dispose()`), reading
payloads on demand (HBA-0037 tracks the difference).

Hba.Core for callers (the Workbench):
- `Archive.PeekHeader(path)` returns a `HeaderInfo` (`IsArchive`, `Encrypted`, `HasDictionary`,
  `AnyEntryEncrypted`, `VersionMinor`) from the 128-byte header alone: no key, no trailer read
  (HBA-0055). A non-HBA or short file gives `IsArchive = false`; a missing or unreadable file
  throws. On a spanned set only the primary file is an archive. It is a hint for UI flow (ask
  for a keyfile before opening): the header is not covered by `trailer_hash`, so `Open` stays
  authoritative.
- `Entry` concurrency (HBA-0056; the XML doc on `Entry.Raw` is the full contract): `Raw`,
  `RawSize` and `IsMaterialized` are safe against each other, against `Unload` / `UnloadAll`,
  and against a save's rebind. `Raw` never returns null; a concurrent unload costs at most a
  re-decode. The `Raw` setter and `Unload` racing each other, or the setter racing a save, are
  NOT safe: serialise edits against unloads and saves yourself.

Wrong-key check (HBA-0054; no format change): `Archive.VerifyKey()` (C#) and
`hb::hba::archive::verify_key()` (C++) are opt-in after opening. They trial-decrypt (AEAD only)
up to 3 of the smallest encrypted entries, smallest `stored_size` first, ties by path.
- **All probes fail the tag check:** throws the wrong-key error, `WrongKeyException : IOException`
  in C# (with `ArchivePath`) or `hb::hba::wrong_key_error` in C++.
- **One probe passes:** returns.
- **No probe passes, but one failed for another reason:** throws an ordinary read error.
- **Returns at once** for an unencrypted archive, one with no encrypted entries on disk, or one
  with an encrypted dictionary (opening already proved the key).

Limits:
- If all 3 smallest entries are tampered, a right key reads as wrong (AES-GCM can't tell them
  apart).
- An archive with no encrypted entries yet can't prove a key: a wrong key passes, and entries
  added under it are sealed with that key.

Both CLIs refuse a wrong key on list, tree, inspect, stats and verify with
`error: wrong key for <archive>` (exit 1). hbacli also refuses on extract, extract-all,
train-dict and the saving commands, before anything is written (HBA-0061 tracks aligning hbacs).

There is no `xcheck` command in either CLI. Cross-validation is a separate script that drives
both built CLIs: `python tools/xcheck/xcheck.py [--config Debug|Release] [--real <a.hba>]
[--hbacli <exe>] [--hbacs <exe>]`. Its sections:
- matrix / mutate: writes with each CLI and reads with both (clear, trained dictionary,
  encrypted, both; image, spritesheet and audio entries included), then an add/remove/move/
  compact sequence alternating the CLIs;
- damage: on clear, dictionary, encrypted and spanned archives, corrupt entries (stored raw and
  zstd), damaged header fields, six truncations and short or missing sidecars; both CLIs must
  refuse the same things, name the entry or the damage in the error, keep metadata commands
  working on corrupt entries, and stay under a 256 MB peak (`--damage-mem-mb`);
- keys: no key, a wrong key, a short keyfile;
- spanned: split, mutations, re-split and join with both CLIs (HBA-0027);
- finish: interrupted spanned saves finished by each CLI, and the four refusals (HBA-0028);
- golden: the committed archives in `tools/xcheck/golden/` (written once by each CLI, spanned
  included; `--regen-golden` writes only missing ones, `--regen-all` rewrites them, deliberately);
- selftest: `hbacli selftest` (Debug only).
It exits non-zero on any disagreement. Not covered: entry-level lies under a valid trailer
hash (Python has no xxh3-128); the C++ Debug selftest covers them for hbacli only.

zstd level: both writers default to **9** (`hb::hba::default_zstd_level`, `Format.ZstdLevel`).
`hbacs` takes `--level N` on `add` and `convert-client` only (the value is passed to zstd
unchecked); `hbacli` always writes at the default. The level is
not part of the format (spec.md sect. 3): any level reads back.

"Extensive output" = per-entry sizes (raw / stored / ratio), dead-space accounting,
dictionary hit stats, and structured verify results, so I can drive the whole format
from the terminal and confirm both libraries agree.


## 6. Phased build plan (historical)

The plan the toolkit was built to. The golden files and xcheck it names were not committed
at the time; the harness in section 5 (tools/xcheck, HBA-0004) now plays that role.

Phase 1  C++ lib: header + index + path blob + hashtable + footer; add/remove/list;
         NO compression/encryption yet. Round-trip + golden files. + C++ CLI skeleton.
Phase 2  C++ lib: zstd (+ dictionary), then per-entry AEAD. verify/compact.
Phase 3  C# lib (Hba.Core): full read then full write; xcheck passes against C++ goldens.
Phase 4  Hba.Workbench: shell + explorer tree + json/image viewers; then the spritesheet
         rectangle editor; then audio; then encryption UX; dark/light throughout.
Phase 5  Polish: compaction stats, drag/drop, dedup, dictionary retraining, docs.

Each phase ends with the headless xcheck green (both libraries agree byte-for-byte on
the goldens) before the next begins.


## 7. Open questions (all resolved)

- Solution wiring: the C++ and C# projects ship in their own solution (`hba_full.slnx`);
  the game does NOT build them - it links the prebuilt hb::hba static library plus headers.
- .NET target for the C# side: net8.0; Avalonia 11.2.x.
- Audio codecs at launch: wav + ogg.
- Golden .hba fixtures live with the cross-validation harness, in `tools/xcheck/golden/`.


## 8. C++ write API for packers (HBA-0073)

For a program that builds `.hba` files itself (the Helbreath-Heldenian packer, any asset
pipeline) through `hb::hba` in `projects/hba/include/hba/archive.h`. A complete, compiled
example is `docs/hba/examples/pack_example.cpp`. The calls below are the stable surface; the
header comments are the full contract.

| Step | Call | Notes |
| --- | --- | --- |
| Create | `hb::hba::archive pack;` | New, empty, random uuid. To change an existing file use `archive::edit(path, key)`; it reads only the directory. |
| Spritesheet | `pack.add(entry)` with `entry.meta = spritesheet_meta{sheet_w, sheet_h, logical_w, logical_h, frames}` and `entry.raw` = `sheet_w * sheet_h * 4` RGBA8 bytes | One entry per sprite; each `frame` is `{x, y, w, h, pivot_x, pivot_y}` (spec sect. 5), draw dest = anchor + pivot. |
| Image | `entry.meta = image_meta{width, height, logical_w, logical_h}`, `raw` = `width * height * 4` RGBA8 | |
| Data | `entry.meta` left as `std::monostate` (the default) | json, fonts, registries, any bytes. |
| Audio | `entry.meta = audio_meta{sample_rate, channels, codec, frame_count}`, `raw` = the original file, `entry.compress = false` | Codecs today: `wav_pcm`, `ogg_vorbis` (more proposed, HBA-0070). `frame_count` 0 when unknown. |
| Replace / remove / move | `put(entry)`, `remove(path)`, `move(old_prefix, new_prefix)` | `add` throws when the path exists; `put` adds or replaces. |
| Paths | `invalid_path_reason(path)` | Returns why a path is refused (spec sect. 6); `add`/`put`/`move` throw `invalid entry path '<p>': <reason>`. Use '/' separators, no leading slash. |
| Compression | `set_compression_level(level)` (default `default_zstd_level` = 9), per entry `entry.compress`; optional `train_dictionary(capacity)` | Range `zstd_min_level()`..`zstd_max_level()`, else `std::invalid_argument`. |
| Encryption | `set_encryption(encryption_algo::aes_256_gcm)`, then `save(path, key)` with a 32-byte key | The key is never stored in the archive. |
| Save, one file | `pack.save(path[, key])` | Atomic per file (temp, flush, re-read, rename). Throws on failure and leaves the old file as it was. |
| Save, spanned | `pack.save_split(path, cap_bytes[, key])` | Primary `name.hba` + `name.hbapN` sidecars; returns the files written. `min_part_size_bytes()` is the smallest cap it accepts (`part size <N> is too small; ...`). |
| Check | `archive::open(path[, key])` | Decodes and checks every entry; `mount()` is the game's lazy read path. |

`add`/`put` compute `content_hash` and `raw_size`; the caller fills only `path`, `raw`, `meta`
and (optionally) `compress`. One `archive` object is not thread-safe for writes; build it on
one thread.

Likely to change (plan for these):
- **Entry types** (HBA-0072): entry type 4 `whiteout` joins `entry_type`, and `entry_meta`
  gains an alternative for it. Code that switches on `entry::type()` or visits `entry_meta`
  exhaustively needs a case for it; a packer that never writes whiteouts is otherwise
  unaffected. Patch archives that hold whiteouts record `version_minor` 1.
- **Audio codec ids** (HBA-0070, proposed): `audio_codec` may gain values (mp3, aac, flac,
  opus, wav variants). Treat unknown values as opaque.
- **Build** (HBA-0071): a CMake build (GCC on Linux, MSVC on Windows) arrives next to the
  MSBuild projects; the API is the same on both.
- `save()`/`save_split()` are non-const since hba-19 (they rebind the archive to the files
  written). No other signature change is planned.
