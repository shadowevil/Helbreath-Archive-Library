# .hba archive format spec (HBA1)

Status: IMPLEMENTED and shipping (HBA1, minor version 0). Both implementations exist and
are cross-validated: the C++ library hb::hba (projects/hba) and the C# library Hba.Core.
The game client mounts .hba archives (including split/spanned sets) in production; the
hbacli and hbacs tools author and inspect them. This document remains the single source of
truth for the on-disk bytes.
Scope: this document is the single source of truth for the on-disk byte layout. The
C++ library and the C# library are two INDEPENDENT implementations of this spec, kept
honest against each other with golden files. When code and this doc disagree, the doc
is wrong or the code is wrong - never "whatever the struct happens to serialize".

All multi-byte integers are LITTLE-ENDIAN. No compiler struct packing is assumed on
either side: every field is read/written by explicit offset. ASCII only.


## 0. Design intent (why the bytes are shaped this way)

- Path-addressed, not slot-addressed. Every asset has a UTF-8 path (e.g.
  "sprites/items/longsword"). Lookup is O(1) via a hash table. "Folders" are virtual:
  they are just shared path prefixes, never stored as objects. Move/rename a folder =
  bulk edit of path strings for the affected entries; zero pixel data moves.
- mmap-friendly. A reader maps the whole file and seeks to an entry's data_offset. Data
  blobs are 16-byte aligned.
- Mutable via append + compact. Updating an asset appends a new blob at the data tail
  and rewrites only the (small) trailer. The old blob becomes dead space, reclaimed by
  an explicit compact/vacuum pass.
- Compress then encrypt. raw bytes -> zstd (optional shared dictionary) -> optional
  per-entry AEAD. Never the reverse (ciphertext does not compress).
- Self-describing. Frame tables, sheet dimensions, logical sizes, and audio format all
  live UNCOMPRESSED in a meta region, so a tool reads geometry without touching pixels.


## 1. Physical layout

    +-----------------------------+  offset 0
    | header (128 bytes, fixed)   |
    +-----------------------------+  header.data_offset (128)
    | data region                 |  append-only; live + dead blobs interleaved
    |   blob, blob, blob, ...      |  each blob 16-byte aligned
    +-----------------------------+  <- trailer starts here (rewritten on every save)
    | dictionary blob (optional)  |
    | meta region                 |  uncompressed per-entry side-data
    | path blob                   |  concatenated UTF-8 path strings
    | index region                |  fixed-size entry records
    | hash table                  |  name_hash -> entry index
    +-----------------------------+
    | footer (32 bytes, fixed)    |  at EOF; enables end-scan validation
    +-----------------------------+

The header carries absolute offsets to every trailer section, so section order inside
the trailer is not load-bearing (the order above is what the writer emits). The footer
lets a reader validate from EOF and detect truncation.


## 2. Header (128 bytes at offset 0)

    off  size  field                type    notes
    0    4     magic                char[4] 'H','B','A','1' (major version is the '1')
    4    2     version_minor        u16     backward-compatible additions bump this
    6    2     header_flags         u16     bit0 has_dictionary
                                            bit1 any_entry_encrypted
    8    16    archive_uuid         u8[16]  random at creation; stable across rewrites
    24   4     encryption_algo      u32     0 none, 1 aes-256-gcm, 2 chacha20-poly1305
    28   4     kdf_algo             u32     0 none, 1 hkdf-sha256, 2 argon2id
    32   8     data_offset          u64     start of data region (normally 128)
    40   8     data_used            u64     bytes from data_offset to trailer start
    48   8     dict_offset          u64     0 if no dictionary
    56   8     dict_size            u64
    64   8     meta_offset          u64
    72   8     meta_size            u64
    80   8     pathblob_offset      u64
    88   8     pathblob_size        u64
    96   8     index_offset         u64
    104  8     index_size           u64     == entry_count * entry_record_size
    112  8     hashtable_offset     u64
    120  4     entry_count          u32
    124  4     hashtable_slots      u32     power of two; slot size 4 bytes

entry_record_size is fixed at 80 (see section 4). hashtable size in bytes =
hashtable_slots * 4.


## 3. Data region

A sequence of blobs. Each blob is one entry's payload after the transform pipeline:

    raw asset bytes
      -> (if entry_flags.zstd) zstd compress, using the shared dictionary if
         entry_flags.dict is set
      -> (if entry_flags.encrypted) AEAD encrypt with a fresh 12-byte nonce; the
         16-byte auth tag is APPENDED to the ciphertext

stored_size in the entry record counts the on-disk bytes (compressed + tag if any).
A zstd-compressed blob is exactly one zstd frame (with or without the shared dictionary).
The zstd compression level is NOT part of the format: it is the writer's choice, is not
recorded in the file, and a reader MUST decode a blob written at any level. (Non-normative:
both toolkit writers, hb::hba and Hba.Core, default to level 9; the level may differ per save.)
Blobs start on 16-byte boundaries; padding between blobs is undefined dead bytes.
Dead space (superseded blobs after an update) is simply not referenced by any live
entry and is reclaimed by compact (section 8).


## 4. Index region: entry records (80 bytes each)

    off  size  field           type     notes
    0    16    content_hash    u8[16]   xxhash3-128 of the RAW (pre-transform) bytes
    16   8     name_hash       u64      xxhash3-64 of the path (for hash-table probe)
    24   8     data_offset     u64      absolute offset of this entry's blob
    32   8     stored_size     u64      on-disk blob size (post-transform, incl. tag)
    40   8     raw_size        u64      uncompressed, pre-encryption size
    48   4     path_offset     u32      byte offset into the path blob
    52   2     path_length     u16      path length in bytes (UTF-8, not terminated)
    54   2     type            u16      0 data, 1 image, 2 spritesheet, 3 audio,
                                        4 whiteout (version_minor 1; section 5)
    56   2     entry_flags     u16      bit0 zstd, bit1 encrypted, bit2 dict,
                                        bit3 dead (skipped by readers; used mid-compact)
    58   4     meta_offset     u32      byte offset into the meta region (0 if type=data)
    62   4     meta_size       u32
    66   12    nonce           u8[12]   AEAD nonce; all-zero if not encrypted
    78   2     reserved        u16      must be 0

content_hash doubles as the dedup key: two entries with identical raw bytes may share a
single blob (same data_offset/stored_size, entry_flags, raw_size and content_hash). Only an
unencrypted blob can be shared, since the AAD below binds a ciphertext to one path. A
reader reads each sharing entry as an ordinary entry. A save keeps the sharing: unchanged
entries that shared a blob still share one copy of it, and the save-time check (section 8)
checks that blob once (HBA-0052). Whether a writer deduplicates new content on add is its
choice (section 12). AEAD additional-authenticated-data (AAD)
is the entry's path bytes concatenated with content_hash, binding a ciphertext to its
identity so blobs cannot be swapped between entries.

Read-side check (MUST, every read path): after reversing the pipeline (decrypt, then
decompress), a reader recomputes xxhash3-128 over the resulting raw bytes and compares it
with content_hash. On a mismatch the read fails with an error and the bytes are NOT
returned. This holds for clear and encrypted entries alike (the AEAD tag does not replace
it), for a whole-archive open, a lazy or mounted per-entry read, and an extract. A verify
operation reports every mismatching entry instead of stopping at the first.


## 5. Meta region (uncompressed, type-specific)

Referenced by entry.meta_offset / meta_size. Never compressed or encrypted, so tools
read it without a key or a codec.

type = 0 (data): no meta record (meta_offset/size = 0). Blob is arbitrary bytes
  (json, registries, text, ...).

type = 1 (image): a single raw RGBA8 image.
    off  size  field
    0    2     width       u16   pixels
    2    2     height      u16
    4    2     logical_w   u16   on-screen footprint (== width unless HD-baked)
    6    2     logical_h   u16
  Blob = width * height * 4 raw RGBA bytes (pre-zstd).

type = 2 (spritesheet): one raw RGBA8 sheet + a frame table.
    off  size  field
    0    2     sheet_w     u16
    2    2     sheet_h     u16
    4    2     logical_w   u16
    6    2     logical_h   u16
    8    4     frame_count u32
    12   ...   frames      frame_count * frame_record (12 bytes each)
  frame_record (mirrors the 1999 layout, the field the whole project already speaks):
    off  size  field
    0    2     x           u16   atlas sample rect into the sheet
    2    2     y           u16
    4    2     w           u16
    6    2     h           u16
    8    2     pivot_x     i16   anchor offset; draw dest = anchor + pivot
    10   2     pivot_y     i16
  Blob = sheet_w * sheet_h * 4 raw RGBA bytes.

type = 3 (audio): the ORIGINAL encoded audio file (ogg/wav), stored as-is. Unlike
images, audio is not decoded to PCM: ogg is already entropy-coded, there is no GPU
zero-decode win, and decoding balloons size. zstd is typically left OFF for ogg (flag
it per entry). Meta records format for quick inspection without decoding:
    off  size  field
    0    4     sample_rate u32   Hz
    4    2     channels    u16
    6    2     codec       u16   0 wav/pcm, 1 ogg-vorbis
    8    4     frame_count u32   sample frames (0 if unknown without decode)

type = 4 (whiteout; HBA-0072): a deletion marker with no content, used by a mount stack
  (section 13) to hide the same path in lower layers. A whiteout record MUST have
  data_offset 0, stored_size 0, raw_size 0, entry_flags 0, an all-zero nonce, meta_offset 0
  and meta_size 0, and content_hash = xxhash3-128 of zero bytes. Its path is a valid path
  (section 6) and it takes a hash-table slot like any entry; one path still has one entry,
  so adding a whiteout for a path replaces that path's entry in the same archive.
  Reading a single archive: a whiteout is listed (with its type), but reading its content
  fails with "'<path>' is a whiteout"; verify accepts it (there is no blob to check);
  extract and extract-all skip it. It is never encrypted, compressed or shared.
  A writer records version_minor = 1 when the archive holds at least one whiteout, and 0
  otherwise, so archives without whiteouts stay readable by version_minor 0 readers.


## 6. Path blob

Concatenated UTF-8 path bytes for all entries, no separators, no terminators. Each
entry slices it with path_offset / path_length. Paths use '/' as the virtual folder
separator, no leading slash, case-sensitive. There is no directory object: the folder
tree a tool shows is derived by splitting paths on '/'.

A valid path (MUST; HBA-0065) is non-empty, valid UTF-8, and split on '/' gives segments
that are each non-empty, not "." or "..", free of '\', ':' and control characters
(U+0000-U+001F, U+007F), not ending in '.' or ' ', and not a reserved device name (CON, PRN,
AUX, NUL, COM1-COM9, LPT1-LPT9, and COM/LPT followed by superscript one, two or three
(U+00B9, U+00B2, U+00B3), compared without case, alone or before a '.' extension; the part before the first '.' is
compared with trailing spaces removed, so "CON .txt" is reserved too). So a
path can never be absolute, carry a drive or root name, climb out of a folder, or name
something other than its own file when extracted on Windows. A writer refuses to add or move to an invalid path; a reader rejects
an archive holding one at open (record validation, section 10). A tool that writes entries
to disk (extract) additionally checks that each output path, once joined and normalised,
lies inside the output folder, and refuses the entry otherwise; it does not follow a link
(symlink, junction or other reparse point) found below the output folder.


## 7. Hash table (name lookup)

hashtable_slots u32 slots (power of two). Empty slot = 0xFFFFFFFF. Insert/lookup:

    slot = name_hash & (hashtable_slots - 1)
    linear-probe forward (wrapping) until the slot's entry has a matching name_hash
    AND a byte-equal path (name_hash collisions are confirmed against the real path).

Target load factor <= 0.70; the writer grows slots to the next power of two as needed.
name_hash is xxhash3-64 of the path bytes.


## 8. Mutation semantics

- add(path, bytes, type, meta): append a blob to the data tail, add an entry, rewrite
  the trailer. If content_hash already exists, reuse that blob (dedup).
- replace(path, ...): append the new blob, repoint the entry, leave the old blob dead.
- remove(path): drop the entry (and its hash-table slot); its blob becomes dead.
- move/rename(old_prefix, new_prefix): rewrite path strings + name_hash + hash table
  for every entry under the prefix. No blob moves.
- compact/vacuum: stream live blobs into a fresh file in index order, dropping dead
  space, rebuild dict/meta/path/index/hashtable/footer. This is the only operation that
  reclaims space; everything else only appends.

Concurrency: a writer never writes an existing file in place; it swaps a complete new
file over the name (Saving, below). So a reader that holds its files open with delete
sharing (and without write sharing) keeps reading the snapshot it opened while the set is
re-saved; the toolkit's mount holds every volume of the set this way, so an in-place
write over a mounted file fails with a sharing violation on Windows. POSIX has no such
sharing mode, so on Linux the native mount cannot refuse an in-place write; as with
Hba.Core below, its later reads of changed entries fail the size or content-hash check
(HBA-0071). Hba.Core holds its files shared
for read, write and delete; an in-place write by another program then succeeds, and the
holder's later reads of changed entries fail the size or content-hash check rather than
returning wrong bytes. Writing an archive in place is outside this format's writer
practice either way. A reader that
reopens files by name must first re-read the directory. Because a spanned save swaps
volumes one at a time, a reader opening a spanned set checks, once all volumes are open,
that each name still holds the file it opened, and retries if not. Many readers may hold
a set at once.

One writer at a time (HBA-0071): the format defines no lock between writers, so two saves
of the same set at the same time (two processes, or two archive objects in one process)
are not supported. Their outcome is undefined - the set may be left missing, mixed or
holding either save - except that no reader ever returns wrong bytes (the trailer and
content hashes still decide). A tool that may race another writer serialises its saves
itself. A writer creates each ".tmp" exclusively (failing, not truncating, when the name
already exists at that moment) and on failure removes only the ".tmp" files it created.

Saving (writer practice, not part of the bytes; both toolkit writers do this): a save never
writes into an existing archive file in place. Each output file (the primary, and each
sidecar name.hbapK) is written in full to a sibling "<file>.tmp", flushed to the device,
and only then swapped over its final name (replace when the target exists, else rename).
Before the first swap each ".tmp" is read back and proven equal to what the writer meant
to write: byte for byte (hb::hba; a copied blob against a second read of its source), or
by its length and an XXH3-128 digest taken while writing (Hba.Core).
Each final path therefore holds either its complete old contents or its complete new
contents, whatever happens to the process. The guarantee is per file: a spanned set
interrupted between swaps can mix old and new volumes, which a reader rejects (section 11
lengths, content hashes), never misreads. Every ".tmp" is complete and flushed before the
first swap, so it is the material to finish an interrupted set by hand. Readers ignore
"*.tmp". A writer removes the ".tmp" files it created when it fails BEFORE its first swap;
once any swap has happened it must NOT delete the remaining ".tmp" files, and its error
names each final file still waiting for its ".tmp" (renaming each over its final name
completes the new set). A later successful save may remove orphaned "<file>.tmp" siblings
of the set it saves, plus sidecars beyond the new sidecar_count.
Standing ".tmp" files (HBA-0051): when a ".tmp" sibling of any file the save will write or
remove (the primary, its sidecars, and sidecars beyond the new sidecar_count) already exists
before the save starts, this check runs first, before any entry is copied or encoded, so
its refusal always names the ".tmp" files. Such a ".tmp" may be the material of an interrupted save. If the
save writes over the archive's own source set, it first runs a full verify of that current
set (every entry, including those it removes or replaces; section 8 roll-forward rule 2(c)
terms). If that passes, the ".tmp" files are provably stale (roll-forward would refuse them)
and the save overwrites or removes them as usual. If it fails, or the save writes to any
other set, the save refuses before writing anything, changes nothing, and its error names
the ".tmp" files and points at `finish-save`. Scope: process death (crash,
kill); a power loss can still lose the directory entry of the last swap.

Unchanged entries (writer practice): a save writes an entry whose content and transform
have not changed since it was read by copying its stored blob - the on-disk bytes, with the
same entry_flags, stored_size, raw_size, content_hash and nonce - without decoding or
re-encoding it. So an entry stored raw stays raw, a compressed entry keeps the level it was
written at, and the cost of a save is the copy plus what changed. A writer re-encodes an
entry only when it must:
- its content was replaced (add over an existing path, replace);
- it is encrypted and its path changed: the AAD binds the path, so the blob is decrypted
  and encrypted again under a fresh nonce; its compressed form is kept;
- the shared dictionary it was compressed with is replaced or removed (dictionary training);
- the archive's encryption changes (on, off, or another key): every blob is decrypted
  and/or encrypted again; its compressed form is kept (raw stays raw, a zstd frame stays
  the same frame);
- the caller explicitly asks for a recompress: every entry is decoded, verified and encoded
  again by the writer's current choice (which may compress an entry that was stored raw);
- the caller changed that entry's own transform choice (whether it is compressed): the
  entry is decoded, verified and encoded again by the new choice; every other entry is
  copied (HBA-0046). A loaded entry's choice starts at the writer's default (both toolkit
  writers: compress unless the type is audio), not at its on-disk state, so "changed" means
  changed from that starting value; this is also the choice a recompress follows.
An entry the save must re-seal (path or key changed) whose blob fails authentication or its
content hash makes the save fail like any other failing entry: before any swap, naming the
entry, with every final file left as it was.
After a successful save the writer reads the archive from the files it just wrote, so a
later save of the same instance copies unchanged blobs from there. This holds for an
archive created in memory too: its first save encodes everything, and later saves copy.
A save verifies every blob it copies (user, 2026-09-30: a corrupt entry must not be carried
along silently; the save refuses): before any ".tmp" is swapped, each copied blob is run
through the read pipeline (decrypt, decompress) and its content_hash is checked (section 4),
and the decoded bytes are discarded - nothing is re-encoded. Memory stays bounded by a few entries, not the archive: a writer may check several entries at once (hb::hba uses up to 4 threads; Hba.Core checks one at a time, from the same read that feeds the copy). An entry the save does re-encode or re-seal is decoded and checked in any case, and its failure is reported with the rest. If any
entry fails, the save fails, names every failing entry, removes its ".tmp" files and leaves
every final file as it was. An entry the save removes or replaces is not copied, so it is
not checked: removing or replacing the corrupt entries (all of them in one save) is how a
damaged archive is made saveable again. Opening stays lazy: an open or mount does not check
every entry; each read does, and verify checks all.
Blobs may move (offsets change; compact drops dead space); their bytes do not.

Re-saving a spanned set (writer practice): a save of an archive that was opened from a
spanned set writes a spanned set again, with the set's part_size_bytes (section 11) as its
cap, unless the caller explicitly asks for a single file or a different cap. Mutations
(add, replace, remove, move, compact, dictionary training) never turn a spanned set into
one file as a side effect. The sidecar count may change; sidecars beyond the new count are
removed as above. One exception: when all the data now fits in the primary under the cap,
the writer writes a single file (no parts table), as a first split does; the cap is then
no longer recorded on disk, and a later save that grows the archive past it writes one
file unless the caller asks for a cap again. (A parts table with sidecar_count 0 would keep
the cap; it is not part of HBA1 minor 0.)
A writer never records part_size_bytes 0. A set whose parts table records 0 reads normally,
but a save of it without an explicit cap or an explicit request for a single file refuses
before writing anything, saying the set records no cap (HBA-0042); it is never silently
turned into one file.

Finishing an interrupted save (roll-forward). Only an explicit repair operation may do this
(the toolkit CLIs' `finish-save`). Opening, mounting, reading and ordinary saves never
rename a ".tmp" into place. For a primary P:
1. The candidate for each file F of the set is "F.tmp" when it exists, else F itself. The
   candidate primary ("P.tmp" or P) defines the set: its parts table gives the sidecar
   count N (0 for a single file), and the candidates for P, P's hbap1 .. hbapN are the
   candidate set.
2. Proceed only if all of these hold, else change nothing and report which failed:
   (a) at least one candidate is a ".tmp";
   (b) the current set (the final files alone) fails to open or fails a full verify, so a
       set that still verifies is never replaced (its ".tmp" files are leftovers of a save
       killed before its first swap; the next save removes them);
   (c) the candidate set passes a full verify: header validation and trailer hash (section
       10), section 11 lengths measured on the candidates, and every entry's content hash
       (section 4). An encrypted set needs its key; without it, refuse.
3. Swap each ".tmp" candidate over its final name with the same replacing rename a save
   uses, in any order. A swap does not change the candidate set, so an interrupted
   roll-forward can simply be run again. A swap that fails, or a final verify that fails,
   is an error (not a refusal): it names the files already swapped and says that running
   the roll-forward again completes it.
4. Remove sidecars (and their ".tmp") with index greater than N, as a save does, then
   verify the finished set from its final names.
Tools that fail to open or verify a set with a ".tmp" sibling of any of its files say so
in the error and point at `finish-save`.


## 9. Encryption

- Encryption is OPTIONAL and per archive: header.encryption_algo = none leaves every blob
  in the clear. When set, it currently means aes-256-gcm (chacha20-poly1305 is reserved).
- A 32-byte master key is supplied to the library at open()/save() time and is NEVER stored
  in the archive. v0 takes the key raw from a keyfile; header.kdf_algo stays none (passphrase
  KDF via argon2id/hkdf is reserved for a later version).
- Order is compress THEN encrypt. Each encrypted entry uses a fresh random 12-byte nonce
  (stored in the record); the 16-byte GCM tag is APPENDED to the ciphertext, so
  stored_size = ciphertext + 16. AAD = path bytes || content_hash (both on-disk plaintext,
  so available at decrypt time; this binds a ciphertext to its exact entry).
- The dictionary section is encrypted the same way when encryption is on, laid out as
  nonce(12) || ciphertext || tag(16), with a fixed AAD of the ASCII bytes "hba:dictionary:v1".
- The meta region and path blob are NOT encrypted (they are geometry/paths, not asset
  payload) - deliberate, so a tool browses structure without the key. Hiding names too would
  be a future whole-trailer mode, not v0.
- Implementation note: on Windows the C++ library uses CNG (BCrypt) for AES-256-GCM, and on
  Linux/POSIX OpenSSL libcrypto (EVP, 3.0 or later; HBA-0071); the C#
  library uses System.Security.Cryptography.AesGcm. Both are standard AES-256-GCM and
  interoperate on the same bytes.


## 10. Footer (32 bytes at EOF)

    off  size  field           notes
    0    8     trailer_offset  u64   start of the trailer (dict/meta/path/index/hash)
    8    16    trailer_hash    u8[16] xxhash3-128 over [trailer_offset .. footer start)
    24   4     parts_len       u32   0 = single file; else spanned parts-table byte length (see 12)
    28   4     magic           char[4] 'H','B','A','1'

A reader validates by seeking to EOF-32, checking the magic, then hashing the trailer
and comparing. A mismatch means truncation or corruption. `parts_len` was `reserved`
(must-be-0) through the single-file era, so a single-file archive is byte-identical to a
pre-spanning writer; a non-zero value marks a spanned set (section 12).

Header validation (MUST, at open, before any trailer section is read). The header is not
covered by trailer_hash, so a reader checks it against the footer and rejects the archive
as corrupt if any of these fails. "Trailer range" is [trailer_offset, EOF - 32 - parts_len)
in the file that holds the header (the primary, for a spanned set):

- magic is 'HBA1' and data_offset >= 128;
- single file (parts_len = 0): data_offset + data_used = trailer_offset. Spanned: the
  section 11 rules (data_offset + c0 = trailer_offset, c0 + sum(sidecar_len) = data_used);
- index_size = entry_count * 80, and hashtable_slots is a power of two greater than
  entry_count;
- dict_size > 0 exactly when header_flags bit0 (has_dictionary) is set; dict_offset = 0
  when dict_size = 0;
- each section [offset, offset + size) lies wholly inside the trailer range: the dictionary
  (when present), meta (meta_size), path blob (pathblob_size), index (index_size) and hash
  table (hashtable_slots * 4). Offset + size is computed without overflow;
- the sections tile the trailer range exactly. Take the sections with size > 0 and sort
  them by offset (their order is still not load-bearing): the first starts at
  trailer_offset, each one starts where the previous one ends, and the last one ends at
  the end of the trailer range. A section with size 0 has its offset inside
  [trailer_offset, end of trailer range], and a dictionary with size 0 has offset 0 (above).

- encryption_algo is 0 or 1 (2, chacha20-poly1305, is reserved: a reader rejects it as
  unsupported), kdf_algo is 0 (section 9), and header_flags bits 2-15 are 0.

Writers already satisfy all of these; this makes a reader's acceptance of a damaged header
deterministic, since the two libraries otherwise locate sections differently. The tiling
rule means any single damaged offset or size field is rejected, even one that still
points inside the trailer.

Record validation (MUST, at open, once the index is read; HBA-0018, HBA-0021). A reader
rejects the archive as corrupt if any record fails one of these:
- its path slice [path_offset, path_offset + path_length) lies inside the path blob
  (pathblob_size), and its meta slice [meta_offset, meta_offset + meta_size) lies inside the
  meta region (meta_size) when meta_size > 0; meta_offset is 0 when meta_size is 0;
- entry_flags bits 4-15 and the reserved field are 0;
- type is 0-4; a type-4 (whiteout) record has exactly the field values section 5 gives, and
  the header's version_minor is at least 1 (HBA-0072). A reader rejects any other type as
  unsupported (`corrupt archive: unsupported entry type <n>`);
- its path is a valid path (section 6);
- a blob without entry_flags bit0 (zstd) has stored_size = raw_size, plus 16 when it is
  encrypted (the tag);
- entry_flags bit1 (encrypted) is set only when encryption_algo is not 0 and header_flags
  bit1 (any_entry_encrypted) is set. The converse is not required: header_flags bit1 with
  no encrypted record is valid (an encrypting writer sets it for an empty archive too), so
  bit1 reads as "may hold encrypted entries".
Writers already satisfy these. The trailer hash covers the records, so this only matters for
a buggy or hostile writer; it keeps a record from reading a neighbouring section's bytes and
makes both readers refuse the same files.

A reader also never allocates from an unchecked size: before reading an entry it checks
that [data_offset, data_offset + stored_size) lies inside its volume. A zstd frame that
declares a content size must declare raw_size, else the blob is rejected before decoding.
Writers MUST declare the content size. A reader MUST still accept a frame that declares
none (HBA-0031): it decodes into a buffer of exactly raw_size bytes and rejects the blob if
the frame produces more or fewer bytes; the content-hash check (section 4) follows as usual.


## 11. Spanned volumes (splitting a large archive across files)

To keep any single file under a size cap (e.g. 99 MB, so hosts/tools that dislike huge
files stay happy), an archive may be written as a PRIMARY `name.hba` plus ordered sidecar
data files `name.hbap1`, `name.hbap2`, ... All parts are required to reopen the set.

The logical byte stream is unchanged - the directory (header + trailer + footer) still
addresses data by a single contiguous logical offset space starting at `data_offset`
(128). Splitting is purely physical:

- The PRIMARY holds `header + volume-0 data + trailer + parts_table + footer`. Its trailer
  section offsets in the header (dict/meta/path/index/hashtable) are therefore the PHYSICAL
  positions in the primary, sitting right after volume-0 data (not after all data). For a
  single-file archive physical == logical, so this is the same as sections 1-10.
- Each sidecar `name.hbapK` is raw `volume-K data` only (no header/footer). A blob never
  straddles a volume boundary; boundaries fall on 16-byte-aligned blob starts. So the cap is
  a target, not a bound: a blob larger than the cap occupies a volume of its own that
  exceeds it.
- Index records still store LOGICAL data offsets. A reader maps a logical offset to a
  (file, physical offset) using: volume 0 = `[data_offset, data_offset + c0)` in the
  primary where `c0 = trailer_offset - data_offset`; volume K = the next
  `sidecar_len[K]` bytes, physically at offset 0 of `name.hbapK`.

Parts table (immediately before the footer, inside the hashed trailer range; length =
footer `parts_len`):

    off  size  field            notes
    0    2     version          u16   = 1
    2    2     sidecar_count     u16   N (number of .hbapK files)
    4    4     part_size_bytes   u32   the cap the writer used (UI, and the default cap
                                          when the set is saved again, section 8)
    8    8*N   sidecar_len[]     u64   byte length of each sidecar, in order

Open-time validation: the sum `c0 + sum(sidecar_len)` must equal `data_used`; every
`name.hbapK` must exist and match `sidecar_len[K]` exactly, otherwise the archive is
reported as corrupt / missing a data part. A pre-spanning (single-file-only) reader that
opens a spanned primary reads `parts_len` as the old `reserved` and ignores it, then fails
cleanly (seek past end) on the first entry whose data lives in a sidecar - it never returns
wrong bytes.


## 12. Open questions / to settle before implementation

- entry_record_size is frozen at 80; adding fields later means a version_minor bump and
  a reserved-field reinterpretation, or an HBA2 major.
- Do we need a per-archive "listfile"-style human name table beyond paths? (Probably no;
  paths already are the names.)
- Argon2id parameters (memory/iterations) if passphrase KDF is used.
- Whether dedup (shared blobs) is on by default or opt-in per add.


## 13. Mount stack (layered archives; HBA-0072)

A mount stack is a runtime view over several opened archives, not an on-disk structure.
Both libraries implement it with these semantics, so a game, a packer and the Workbench
resolve the same paths the same way (MPQ-style patching: a base set, then patches, then a
mod).

- A stack holds an ordered list of layers. Each layer is one archive as opened normally (a
  spanned set is one layer; each layer has its own key). The top layer has the highest
  priority. A layer can be pushed on top, inserted at a given position, or removed by its
  handle; removing one keeps the others in their order.
- Lookup of a path walks the layers from top to bottom and stops at the first layer that
  has an entry for that exact path:
  - an ordinary entry: that layer serves the path;
  - a whiteout: the path is not found in the stack (lower layers are hidden);
  - no layer has the path: not found.
  Paths compare as exact bytes (section 6 already fixes their form). A whiteout hides
  only its exact path, never a folder prefix.
- The stack reports which layer served a path (or which whiteout hid it), for debugging.
- Listing the stack yields each path once: the entry from the layer that serves it, with
  whiteouts applied. A whiteout that hides nothing below it is not listed as a path.
- Reads through the stack are reads of the serving layer's entry, with every check of
  sections 4 and 10 unchanged.
- The stack never writes. A patch archive that removes a base path holds a whiteout for it;
  a patch that changes a path holds the new entry.
