# .hba toolkit architecture

Status: LANDED and shipping. Companion to spec.md (the byte layout). All four
deliverables below are implemented, cross-validated, and in production use.

Resolved (was a scope guard during initial development): the game is now wired onto
.hba - the client mounts .hba archives (including split/spanned sets) and the loose
.pak/.epak pipeline has been retired. The libraries and tools shipped as their own
solution (hba.slnx / hba_full.slnx); the game consumes the C++ library hb::hba as a
prebuilt static library plus headers.


## 1. Deliverables

1. C++ library (hb::hba) - read / write / mount / compact + zstd + AEAD. Runtime-grade.
2. C# library (Hba.Core) - independent implementation of the same spec.
3. C# GUI tool (Hba.Workbench) - Avalonia, VSCode-style asset workbench.
4. Headless CLI - author / inspect .hba with rich output; also the cross-test harness.

The two libraries are independent implementations of spec.md, cross-validated on golden
files: pack with C++, verify with C#, and vice versa.


## 2. Proposed project layout (all new, isolated)

    projects/hba/                 C++ static library (hb::hba)
      include/hba/*.h
      src/*.cpp
    projects/hba/cli/             C++ headless CLI (links hb::hba)
    projects/hbatool/             C# side (its own .sln, does not touch helbreath.slnx)
      Hba.Core/                   C# library
      Hba.Cli/                    C# headless (cross-validation counterpart)
      Hba.Workbench/              Avalonia GUI tool
    docs/hba/                     this spec + design (done)

Root stays clean; everything sits under projects/ and docs/. The C++ projects share
projects/props/common.props by include only (read, not modified). Registering the new
C++ projects for the standard MSBuild command is the one place we would edit an existing
file (helbreath.slnx) - see open questions.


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

Human and JSON output modes (--json) for scripting and for me to parse. Commands:
- create <archive> [--encrypt aes-gcm|chacha20 --keyfile K]
- add <archive> <path> <file> [--type auto|data|image|spritesheet|audio] [--no-zstd]
- extract <archive> <path> <out>   / extract-all
- remove <archive> <path>
- move <archive> <old> <new>       (single entry or a folder prefix)
- list / tree <archive>            (folder view)
- inspect <archive> <path>         (entry record + meta, no pixel decode)
- dump-meta <archive>              (all frame tables + hashes, no pixel decode)
- verify <archive>                 (footer hash, per-entry content_hash, dedup check)
- compact <archive>
- train-dict <archive>             (build/refresh the shared zstd dictionary)
- xcheck <archive>                 (cross-impl: read with the other library, diff)

zstd level: both writers default to **9** (`hb::hba::default_zstd_level`, `Format.ZstdLevel`).
`hbacs` takes `--level N` on writing commands; `hbacli` always writes at the default. The level is
not part of the format (spec.md sect. 3): any level reads back.

"Extensive output" = per-entry sizes (raw / stored / ratio), dead-space accounting,
dictionary hit stats, and structured verify results, so I can drive the whole format
from the terminal and confirm both libraries agree.


## 6. Phased build plan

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

- Solution wiring: the C++ projects ship in their own solution (hba.slnx / hba_full.slnx);
  the game does NOT build them - it links the prebuilt hb::hba static library plus headers.
- .NET target for the C# side: net8.0; Avalonia 11.2.x.
- Audio codecs at launch: wav + ogg.
- Golden .hba fixtures live with the cross-validation harness (hbacli/hbacs xcheck).
