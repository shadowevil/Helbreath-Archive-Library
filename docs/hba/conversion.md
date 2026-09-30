# Client asset conversion (.pak -> .hba)

How the client's authored `.pak`/`.json`/`.ttf`/audio assets are packed into the shipping
`.hba` archive set. This is the CURRENT behavior of `hbacs convert-client`. The landed
decision is recorded in the ledger (`docs/decisions.md`, ".hba asset archive format +
toolkit"); companion docs are `spec.md` (byte layout, incl. spanning in section 11),
`toolkit.md` (toolkit architecture). The game client loads these archives in production.

---

## 1. Command

    hbacs convert-client <client-root> <out-root> [--level N] [--part-mb N] [--no-split]

- `<client-root>` - the client asset tree (`assets/client`), whose shipping payload is now
  the packed `.hba` set under `data/`.
- `<out-root>` - archives are written to `<out-root>/data/`.
- `--level N` - zstd compression level (default **9**, `Format.ZstdLevel`). Level mostly trades
  file size against pack time: on the client data, level 19 is 7.5-9.0% smaller than 9 but
  packs 11-15x slower, and its archives decode slightly slower (Release verify 11-15% slower;
  extract-to-disk shows no difference). Measured 2026-09-30 (HBA-0008).
- `--part-mb N` - per-file size cap in MB (default **99**). Larger categories spill into
  sidecar parts (section 4).
- `--no-split` - write each category as a single file regardless of size.
- No encryption (client archives ship in the clear).

The set that ships is produced by this one command; it replaces the loose `.pak` tree as
the client's deliverable.

---

## 2. Output: six category archives

`<out-root>/data/`:

| Archive        | Contents (virtual paths inside the archive)                                              |
|----------------|-------------------------------------------------------------------------------------------|
| `items.hba`    | `data/items.json`; `sprites/item_atlases/NN`; `sprites/items/<model>/NN`                   |
| `entity.hba`   | `data/entity_registry.json`; `sprites/entities/<name>/NN`; `sprites/{body,hair,underwear,equip_doll}_{male,female}/NN` |
| `tiles.hba`    | `data/{tiles_carnival,tiles_christmas,tiles_day_of_dead,tiles_easter,tiles_halloween,map_environments,light_emitters}.json`; `sprites/{tiles1,tiles2,tiles_<season>,objects}/NN` |
| `minimaps.hba` | `sprites/minimaps/<map>/NN` (the largest set; normally spans into sidecars)                |
| `sound.hba`    | `data/{sounds,music}.json`; `sounds/<file>`, `music/<file>` (audio, stored uncompressed)   |
| `general.hba`  | `data/lang.json`; `sprites/{ui_screens,ui_widgets,sprite_fonts,npc_portraits}/NN`; `fonts/<file>.ttf` |

Paths are globally unique across archives, so a client that mounts all six resolves any
path without ambiguity.

---

## 3. How a `.pak` becomes archive entries

Each pak is imported sprite-by-sprite:

- One `.hba` **spritesheet entry per pak sprite**, named `<prefix>/NN` where `NN` is the
  sprite's original zero-padded index (e.g. `sprites/ui_widgets/00`, `.../01`, ...). A whole
  directory of paks (entities, items) becomes `<base>/<pakStem>/NN`.
- Each entry stores **raw RGBA pixels** (the embedded PNG is decoded at convert time) plus
  the original frame table `(x, y, w, h, pivot_x, pivot_y)` in the entry meta. There is no
  PNG/zstd decode left for the client at load.
- **Empty sprite slots are skipped but keep their index**: a blank slot 5 produces no
  `.../05` entry while `.../04` and `.../06` remain. The index is the contract (see
  `client_migration.md` section 2), so a consumer must rebuild the ordered sprite list by
  parsing the numeric suffix and leaving gaps as empty sprites - never packing them densely.
- Non-image assets (`items.json`, `lang.json`, `*.ttf`) are stored as plain data entries;
  audio (`sounds/`, `music/`) is stored as audio entries, uncompressed (ogg is already
  compressed).

---

## 4. Splitting large archives (spanning)

To keep any single file under `--part-mb` (default 99 MB, binary MB), a category that
exceeds the cap is written as a PRIMARY `<name>.hba` plus ordered sidecar data files
`<name>.hbap1`, `<name>.hbap2`, ... (e.g. `minimaps.hba` + `minimaps.hbap1` + `.hbap2`).

- The primary holds the directory (everything needed to browse the archive) plus the first
  data volume; sidecars hold raw overflow data only.
- The split policy (on/off + the cap) is recorded INSIDE the primary `.hba`, so reopening
  it knows it is split.
- **All parts are required.** Opening a primary whose `.hbapN` sidecar is missing or the
  wrong size fails with a clear "missing / corrupt data part" error rather than reading
  wrong bytes.
- Byte layout and the reader's logical->physical mapping are specified in `spec.md`
  section 11. The change is additive: a category that fits the cap is a single ordinary
  `.hba`, byte-identical to a pre-splitting writer.

The default `--part-mb 99` means each shipped file stays comfortably under 99 MB.

---

## 5. Verifying a conversion

- `hbacs verify <name>.hba` - checks the footer/trailer hash and every entry's content
  hash (loads sidecars for a spanned archive, so it also validates the whole part set).
- `hbacs list <name>.hba` / `hbacs tree <name>.hba` - browse the produced entries.
- `hbacs splittest <dir>` (Debug builds only) - a self-contained round-trip in `<dir>` (use a
  scratch folder such as `working/.claude-working/<role>/`) that splits a synthetic archive at
  a small cap and confirms every part stays under the cap, every entry survives byte-for-byte
  across volume boundaries, and a missing sidecar is detected. `hbacs split <archive>
  --part-size <bytes>` re-splits a real archive in any build.

The C# Workbench opens the same archives for visual review (sprite frames, JSON, fonts,
audio playback), and can extract images back out to PNG/WebP.

---

## 6. assetc output inventory (what feeds the conversion)

`assetc` (`projects/tools/assetc/main.cpp`) is the C++ compiler that produces the canonical
`.pak` art the converter consumes. Its shipped-to-client outputs (all under
`assets/client/sprites/`), with on-disk `.pak` (PNG-payload) sizes:

| Source | Producer | Files | On-disk PNG |
|---|---|---|---|
| `ui_screens, ui_widgets, sprite_fonts, npc_portraits, item_atlases, body_*, hair_*, underwear_*, equip_doll_*` | 13 recipes | 13 paks | ~40 MB (ui_screens alone 31 MB) |
| `entities/<name>.pak` | `recipes/entities/*.json` | 80 paks | 162 MB |
| `items/<model>.pak` | `recipes/items/*.json` | 96 paks | 87 MB |
| `tiles.pak` | `assetc tiles` (always `save_split`, 90 MB cap) | `tiles1.pak`+`tiles2.pak` | 117 MB |
| `tiles_<season>.pak` | `assetc tiles-variant` | 5 paks | ~22 MB |
| `objects.pak` | `assetc objects` (single file) | 1 pak | 17 MB |
| `minimaps/<map>.pak` | `assetc minimap-pak` (single file per map) | 47 paks | 663 MB |

`tiles.pak` is the ONLY assetc pak that is itself multi-file (`save_split` -> `tiles1`,
`tiles2`; concatenated by `load_split` preserving global sprite indices). Everything else is
single-file `save`. assetc also emits registries (`tile_registry.json`,
`object_registry.json`), `.map` files + server sidecars, per-recipe `manifest.json`
provenance, and inspection-only minimap PNGs - none of which are client sprite paks.

### Which categories actually split at 99 MB

Splitting keys on the FINAL zstd-compressed `.hba` size, not the raw pixels. At the observed
compressed sizes only **`minimaps.hba` (~452 MB) exceeds 99 MB and spans** (into ~5 parts);
`items` (~61), `entity` (~96, close to the line), `tiles` (~81), `general` (~34), and
`sound` (~5) stay single files. So the "only oversized files split, the rest stay whole"
behavior is already what `convert-client` does at the default cap - no code change needed.

---

## 7. Coverage vs. assetc, and the one gap to watch

For the actual `.pak` art, `convert-client` coverage is COMPLETE: entities, items, and
minimaps are directory-scanned (`ImportPakDir`), so new paks in those trees are picked up
automatically, and the fixed lists for the rest match what the bake scripts produce today.

Deliberately NOT packed (correct): per-recipe `manifest.json`, `tile_registry.json` /
`object_registry.json` (build/server intermediates - the client uses `map_environments.json`
/ `light_emitters.json` instead), and `.map` + map sidecars (server-owned).

Not produced by assetc but pulled in from disk by the converter (they come from other
generators / hand-authoring): the data JSONs (`items.json`, `entity_registry.json`,
`map_environments.json`, `light_emitters.json`, `lang.json`, `sounds.json`, `music.json`),
the TTF fonts, and the audio files. `AddDataFile`/`AddAudioFile` guard on existence, so a
missing input is silently skipped rather than erroring.

**The one real fragility:** the seasonal-tile list and the `general`/body/hair/etc. pak lists
in the converter are HARD-CODED by name (unlike the directory-scanned trees). A newly baked
`tiles_<newtag>.pak` (or any new fixed-list category) would be silently dropped until the
converter is updated. Worth either directory-scanning those too, or keeping the list in step
with the bake scripts.

---

## 8. Where the conversion should live (assetc vs hbacs)

Recommendation: **keep pak -> hba packaging in `hbacs` (C#), not in `assetc`.** assetc's clean
role is "produce the canonical `.pak`/registry assets"; the converter's role is "package the
whole `assets/client` tree (paks + data JSON + fonts + audio) into distributable `.hba`," with
zstd level, optional dictionary/encryption, and 99 MB splitting - archive-domain logic assetc
does not otherwise need. Folding it into assetc would force a C++ dependency on an hba WRITER
with spanned-volume support; the C++ `hb::hba` library exists but its writer is single-file
only today (spanning was added on the C# side). If a single-language pipeline is later wanted,
the right sequence is: add the spanned-volume writer to C++ `hb::hba` (the client already
READS split archives), then give assetc a thin
`convert`/`pack` subcommand that calls it. Until then, `hbacs convert-client` already does the
complete job.

---

## 9. Current status

- The migration is complete. `hbacs convert-client` writes the packed archive set directly
  under `assets/client/data/`; the interim `assets/client_new/` staging folder is gone and
  `assets/client` is the single, hba-only client asset folder.
- The C++ client loads `.hba` in production, including spanned sets: its `hb::hba` reader
  performs spanned-archive open and mounts split archives such as `minimaps.hba` together
  with their `.hbap1`, `.hbap2`, ... sidecars.
