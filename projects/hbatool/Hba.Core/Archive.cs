using System.Security.Cryptography;
using System.Text;

namespace Hba.Core;

public sealed class Entry
{
    public string Path = "";
    public EntryType Type = EntryType.Data;
    public ImageMeta? Image;
    public SpritesheetMeta? Sheet;
    public AudioMeta? Audio;
    public byte[] ContentHash = new byte[16];
    public bool Compress = true;

    // Populated when loaded from disk (0 / unset for an in-memory entry not yet saved).
    public ulong StoredSize;
    public ushort OnDiskFlags;

    // Lazy payload: an archive opened from disk attaches a decoder here instead of eagerly
    // decompressing every entry (which blew a 400MB archive up to 2GB in RAM). The decoded
    // bytes are materialized on first Raw access and can be dropped again with Unload().
    private byte[]? _raw;
    private Func<byte[]>? _loader;
    private ulong _rawSize;

    public byte[] Raw
    {
        get
        {
            if (_raw != null) return _raw;
            if (_loader != null)
            {
                _raw = _loader();
                return _raw;
            }
            return Array.Empty<byte>();
        }
        set
        {
            _raw = value;
            _loader = null;
            _rawSize = (ulong)value.Length;
        }
    }

    // Decoded byte length WITHOUT forcing a decode - the on-disk record already records it, so
    // status/summary views can size entries without paying to decompress the whole archive.
    public ulong RawSize => _raw != null ? (ulong)_raw.Length : _rawSize;

    // True once the payload is decoded and resident in memory.
    public bool IsMaterialized => _raw != null;

    // Attaches a deferred decoder; the payload stays on disk until first accessed.
    internal void SetLazy(Func<byte[]> loader, ulong rawSize)
    {
        _loader = loader;
        _rawSize = rawSize;
        _raw = null;
    }

    // Frees the decoded bytes when they can be reloaded on demand (a lazy, unedited entry).
    // A materialized-only entry (freshly added / edited, no loader) is left untouched.
    public void Unload()
    {
        if (_loader != null) _raw = null;
    }
}

// In-memory model of a .hba archive plus load/save/mutation - the C# peer of hb::hba::archive,
// implementing the same on-disk spec (docs/hba/spec.md). save() writes a clean, dead-space-free
// file; the transform pipeline is raw -> zstd (optional shared dictionary) -> optional AES-GCM.
public sealed class Archive
{
    private const uint EmptySlot = 0xFFFFFFFFu;
    private static readonly byte[] DictAad = Encoding.ASCII.GetBytes("hba:dictionary:v1");

    private readonly List<Entry> _entries = new();
    private readonly Dictionary<string, int> _index = new();
    private byte[] _dictionary = Array.Empty<byte>();
    private byte[] _uuid;
    private bool _spanned;
    private long _partSizeBytes;

    public EncryptionAlgo Encryption { get; set; } = EncryptionAlgo.None;
    public IReadOnlyList<byte> Uuid => _uuid;
    public IReadOnlyList<byte> Dictionary => _dictionary;
    public int Count => _entries.Count;

    // True when the archive was opened from a spanned set (primary .hba + .hbapN sidecars);
    // PartSizeBytes echoes the size cap it was split at (0 when single-file).
    public bool IsSpanned => _spanned;
    public long PartSizeBytes => _partSizeBytes;

    public Archive()
    {
        _uuid = Codec.RandomBytes(16);
    }

    public void SetDictionary(byte[] dictionary) => _dictionary = dictionary;

    public int TrainDictionary(int capacity)
    {
        var samples = new List<byte[]>();
        foreach (var e in _entries)
        {
            if (e.Compress && e.Raw.Length > 0)
            {
                samples.Add(e.Raw);
            }
        }
        _dictionary = Codec.TrainDictionary(samples, capacity);
        return _dictionary.Length;
    }

    public Entry? Find(string path) => _index.TryGetValue(path, out int i) ? _entries[i] : null;

    public bool Contains(string path) => _index.ContainsKey(path);

    public IReadOnlyList<Entry> Entries()
    {
        var list = new List<Entry>(_entries);
        list.Sort((a, b) => string.CompareOrdinal(a.Path, b.Path));
        return list;
    }

    // The backing entry list in insertion order, without the sort-and-copy that Entries() pays.
    // For callers that only sum or fingerprint every entry (status totals, the dirty-state hash)
    // and do not care about order; use Entries() when a stable sorted view is needed.
    public IReadOnlyList<Entry> EntriesUnsorted() => _entries;

    public void Add(Entry item)
    {
        if (string.IsNullOrEmpty(item.Path)) throw new ArgumentException("entry path is empty");
        if (Contains(item.Path)) throw new InvalidOperationException($"entry already exists: {item.Path}");
        item.ContentHash = Hashing.HashContent(item.Raw);
        _index[item.Path] = _entries.Count;
        _entries.Add(item);
    }

    public bool Remove(string path)
    {
        if (!_index.TryGetValue(path, out int i)) return false;
        _entries.RemoveAt(i);
        RebuildIndex();
        return true;
    }

    // Removes prefix itself plus every entry under prefix + '/' (a virtual folder delete),
    // rebuilding the index once rather than per entry. Returns the number removed.
    public int RemoveWhere(string prefix)
    {
        string dir = prefix + "/";
        int removed = _entries.RemoveAll(e => e.Path == prefix || e.Path.StartsWith(dir, StringComparison.Ordinal));
        if (removed > 0) RebuildIndex();
        return removed;
    }

    // Renames every entry whose path == oldPrefix or begins with oldPrefix + '/' (a virtual
    // folder move). Returns the number of entries repathed. Throws on a target collision.
    public int Move(string oldPrefix, string newPrefix)
    {
        string oldDir = oldPrefix + "/";
        var moves = new List<(int Index, string Target)>();
        var targets = new HashSet<string>(StringComparer.Ordinal);
        for (int i = 0; i < _entries.Count; i++)
        {
            string path = _entries[i].Path;
            string next;
            if (path == oldPrefix) next = newPrefix;
            else if (path.StartsWith(oldDir, StringComparison.Ordinal)) next = newPrefix + path.Substring(oldPrefix.Length);
            else continue;
            if (!targets.Add(next)) throw new InvalidOperationException($"move collides on {next}");
            moves.Add((i, next));
        }
        foreach (var (index, target) in moves)
        {
            if (_index.TryGetValue(target, out int occupant) && !targets.Contains(_entries[occupant].Path))
            {
                throw new InvalidOperationException($"move target already exists: {target}");
            }
        }
        foreach (var (index, target) in moves)
        {
            _entries[index].Path = target;
        }
        RebuildIndex();
        return moves.Count;
    }

    private void RebuildIndex()
    {
        _index.Clear();
        for (int i = 0; i < _entries.Count; i++)
        {
            _index[_entries[i].Path] = i;
        }
    }

    private static ulong AlignUp(ulong value, ulong alignment) => (value + alignment - 1) / alignment * alignment;

    private static uint NextPow2Slots(int entryCount)
    {
        ulong capacity = ((ulong)entryCount * 10 + 6) / 7;
        ulong slots = 1;
        while (slots < capacity) slots <<= 1;
        return (uint)slots;
    }

    private static byte[] BuildEntryAad(string path, byte[] contentHash)
    {
        var pathBytes = Encoding.UTF8.GetBytes(path);
        var aad = new byte[pathBytes.Length + contentHash.Length];
        Buffer.BlockCopy(pathBytes, 0, aad, 0, pathBytes.Length);
        Buffer.BlockCopy(contentHash, 0, aad, pathBytes.Length, contentHash.Length);
        return aad;
    }

    private static void SerializeMeta(ByteWriter w, Entry e)
    {
        switch (e.Type)
        {
            case EntryType.Data:
                break;
            case EntryType.Image:
            {
                var m = e.Image ?? new ImageMeta();
                w.PutU16(m.Width); w.PutU16(m.Height); w.PutU16(m.LogicalW); w.PutU16(m.LogicalH);
                break;
            }
            case EntryType.Spritesheet:
            {
                var m = e.Sheet ?? new SpritesheetMeta();
                w.PutU16(m.SheetW); w.PutU16(m.SheetH); w.PutU16(m.LogicalW); w.PutU16(m.LogicalH);
                w.PutU32((uint)m.Frames.Count);
                foreach (var f in m.Frames)
                {
                    w.PutU16(f.X); w.PutU16(f.Y); w.PutU16(f.W); w.PutU16(f.H);
                    w.PutI16(f.PivotX); w.PutI16(f.PivotY);
                }
                break;
            }
            case EntryType.Audio:
            {
                var m = e.Audio ?? new AudioMeta();
                w.PutU32(m.SampleRate); w.PutU16(m.Channels); w.PutU16((ushort)m.Codec); w.PutU32(m.FrameCount);
                break;
            }
            default:
                throw new InvalidDataException("serialize meta: unknown entry type");
        }
    }

    private static void ParseMeta(ref ByteReader r, Entry e)
    {
        switch (e.Type)
        {
            case EntryType.Data:
                break;
            case EntryType.Image:
                e.Image = new ImageMeta { Width = r.U16(), Height = r.U16(), LogicalW = r.U16(), LogicalH = r.U16() };
                break;
            case EntryType.Spritesheet:
            {
                var m = new SpritesheetMeta { SheetW = r.U16(), SheetH = r.U16(), LogicalW = r.U16(), LogicalH = r.U16() };
                uint frameCount = r.U32();
                for (uint i = 0; i < frameCount; i++)
                {
                    m.Frames.Add(new Frame { X = r.U16(), Y = r.U16(), W = r.U16(), H = r.U16(), PivotX = r.I16(), PivotY = r.I16() });
                }
                e.Sheet = m;
                break;
            }
            case EntryType.Audio:
                e.Audio = new AudioMeta { SampleRate = r.U32(), Channels = r.U16(), Codec = (AudioCodec)r.U16(), FrameCount = r.U32() };
                break;
            default:
                throw new InvalidDataException("parse meta: unknown entry type on disk");
        }
    }

    // Compress (optional shared dictionary) then optionally encrypt every entry, returning the
    // on-disk blob plus its flags/nonce/raw-size/content-hash. Shared by Save and SaveSplit.
    private (byte[][] blobs, ushort[] flags, byte[][] nonces, ulong[] rawSizes, byte[][] hashes)
        Transform(int count, bool encrypting, byte[]? keyArr, int compressionLevel, IProgress<double>? progress)
    {
        var blobs = new byte[count][];
        var flags = new ushort[count];
        var nonces = new byte[count][];
        var rawSizes = new ulong[count];
        var hashes = new byte[count][];
        for (int i = 0; i < count; i++)
        {
            var e = _entries[i];
            rawSizes[i] = (ulong)e.Raw.Length;
            hashes[i] = Hashing.HashContent(e.Raw);
            byte[] stage = e.Raw;
            if (e.Compress && e.Raw.Length > 0)
            {
                byte[]? dict = _dictionary.Length > 0 ? _dictionary : null;
                byte[] compressed = Codec.ZstdCompress(e.Raw, compressionLevel, dict);
                if (compressed.Length < e.Raw.Length)
                {
                    stage = compressed;
                    flags[i] |= Format.EntryFlagZstd;
                    if (_dictionary.Length > 0) flags[i] |= Format.EntryFlagDict;
                }
            }
            byte[] nonce = new byte[Format.AeadNonceSize];
            if (encrypting)
            {
                nonce = Codec.RandomBytes(Format.AeadNonceSize);
                stage = Codec.AeadEncrypt(keyArr!, nonce, stage, BuildEntryAad(e.Path, hashes[i]));
                flags[i] |= Format.EntryFlagEncrypted;
            }
            nonces[i] = nonce;
            blobs[i] = stage;
            progress?.Report((i + 1) / (double)count); // compression is the bulk of save time
        }
        return (blobs, flags, nonces, rawSizes, hashes);
    }

    private byte[] BuildDictSection(bool encrypting, byte[]? keyArr)
    {
        if (_dictionary.Length == 0) return Array.Empty<byte>();
        if (!encrypting) return _dictionary;
        byte[] dnonce = Codec.RandomBytes(Format.AeadNonceSize);
        byte[] ciphertext = Codec.AeadEncrypt(keyArr!, dnonce, _dictionary, DictAad);
        var section = new byte[dnonce.Length + ciphertext.Length];
        Buffer.BlockCopy(dnonce, 0, section, 0, dnonce.Length);
        Buffer.BlockCopy(ciphertext, 0, section, dnonce.Length, ciphertext.Length);
        return section;
    }

    // Saves the archive so no single file exceeds partMaxBytes. Everything but the bulk data
    // stays in the primary basePath (.hba): header, the whole directory/trailer, a small parts
    // table, and the footer, followed by the first data volume. Overflow data spills into sidecar
    // files basePath + "p1", "p2", ... All parts are required to reopen the archive. When the
    // whole archive fits, this writes a single ordinary .hba (byte-identical to Save) and deletes
    // any stale sidecars. Returns the list of files written (primary first).
    public List<string> SaveSplit(string basePath, long partMaxBytes, ReadOnlySpan<byte> key = default,
        int compressionLevel = Format.ZstdLevel, IProgress<double>? progress = null)
    {
        int count = _entries.Count;
        bool encrypting = Encryption != EncryptionAlgo.None;
        if (encrypting && key.Length != Format.AeadKeySize)
        {
            throw new InvalidOperationException("a 32-byte key is required to save an encrypted archive");
        }
        byte[]? keyArr = encrypting ? key.ToArray() : null;

        var (blobs, flags, nonces, rawSizes, hashes) = Transform(count, encrypting, keyArr, compressionLevel, progress);

        // Logical data layout (contiguous across all volumes, 16-byte aligned) - identical to Save.
        var dataOffsets = new ulong[count];
        ulong cursor = Format.FirstDataOffset;
        for (int i = 0; i < count; i++)
        {
            dataOffsets[i] = cursor;
            cursor = AlignUp(cursor + (ulong)blobs[i].Length, Format.DataAlignment);
        }
        ulong dataEnd = cursor;
        ulong dataUsed = dataEnd - Format.FirstDataOffset;

        // Trailer sections (their sizes do not depend on where data physically lands).
        byte[] dictSection = BuildDictSection(encrypting, keyArr);
        ulong dictStored = (ulong)dictSection.Length;

        var metaW = new ByteWriter();
        var metaOff = new uint[count];
        var metaSz = new uint[count];
        for (int i = 0; i < count; i++)
        {
            if (_entries[i].Type == EntryType.Data) continue;
            metaOff[i] = (uint)metaW.Length;
            SerializeMeta(metaW, _entries[i]);
            metaSz[i] = (uint)metaW.Length - metaOff[i];
        }

        var pathW = new ByteWriter();
        var pathOff = new uint[count];
        var pathLen = new ushort[count];
        for (int i = 0; i < count; i++)
        {
            pathOff[i] = (uint)pathW.Length;
            pathW.PutText(_entries[i].Path);
            pathLen[i] = (ushort)Encoding.UTF8.GetByteCount(_entries[i].Path);
        }

        ulong indexSize = (ulong)count * Format.EntryRecordSize;
        uint slots = NextPow2Slots(count);
        ulong hashtableSize = (ulong)slots * 4;
        long trailerLen = (long)dictStored + metaW.Length + pathW.Length + (long)indexSize + (long)hashtableSize;

        // The primary's data budget is the cap minus its fixed overhead. A generous parts-table
        // reserve avoids a chicken-and-egg between the volume count and the parts-table size.
        const long partsReserve = 1 << 20;
        long primaryDataCap = partMaxBytes - Format.HeaderSize - trailerLen - Format.FooterSize - partsReserve;
        if (primaryDataCap < (long)Format.DataAlignment)
        {
            throw new InvalidOperationException($"part size {partMaxBytes} is too small to hold the archive directory");
        }

        // Assign blobs to volumes; a blob never straddles a volume boundary. ends[v] = logical end.
        var ends = new List<ulong>();
        ulong volStartLogical = Format.FirstDataOffset;
        int currentVol = 0;
        for (int i = 0; i < count; i++)
        {
            bool firstInVol = dataOffsets[i] == volStartLogical;
            long posInVol = (long)dataOffsets[i] - (long)volStartLogical;
            long blobEnd = posInVol + blobs[i].Length;
            long cap = currentVol == 0 ? primaryDataCap : partMaxBytes;
            if (!firstInVol && blobEnd > cap)
            {
                ends.Add(dataOffsets[i]);
                volStartLogical = dataOffsets[i];
                currentVol++;
            }
        }
        ends.Add(dataEnd);
        int volumeCount = ends.Count;
        int sidecarCount = volumeCount - 1;

        ulong c0 = ends[0] - Format.FirstDataOffset;
        ulong primaryDataEnd = Format.FirstDataOffset + c0;

        byte[] partsTable = Array.Empty<byte>();
        if (sidecarCount > 0)
        {
            var pw = new ByteWriter();
            pw.PutU16(1); // parts table version
            pw.PutU16((ushort)sidecarCount);
            pw.PutU32((uint)Math.Min(partMaxBytes, (long)uint.MaxValue));
            ulong prevEnd = ends[0];
            for (int v = 1; v < volumeCount; v++)
            {
                pw.PutU64(ends[v] - prevEnd);
                prevEnd = ends[v];
            }
            partsTable = pw.ToArray();
        }
        ulong partsLen = (ulong)partsTable.Length;

        // Trailer absolute offsets within the PRIMARY file (right after volume-0 data).
        ulong dictAbs = primaryDataEnd;
        ulong metaAbs = dictAbs + dictStored;
        ulong pathAbs = metaAbs + (ulong)metaW.Length;
        ulong indexAbs = pathAbs + (ulong)pathW.Length;
        ulong hashtableAbs = indexAbs + indexSize;
        ulong partsAbs = hashtableAbs + hashtableSize;
        ulong footerAbs = partsAbs + partsLen;

        var indexW = new ByteWriter();
        for (int i = 0; i < count; i++)
        {
            var e = _entries[i];
            indexW.PutBytes(hashes[i]);
            indexW.PutU64(Hashing.HashName(e.Path));
            indexW.PutU64(dataOffsets[i]); // LOGICAL offset, spanning volumes
            indexW.PutU64((ulong)blobs[i].Length);
            indexW.PutU64(rawSizes[i]);
            indexW.PutU32(pathOff[i]);
            indexW.PutU16(pathLen[i]);
            indexW.PutU16((ushort)e.Type);
            indexW.PutU16(flags[i]);
            indexW.PutU32(metaOff[i]);
            indexW.PutU32(metaSz[i]);
            indexW.PutBytes(nonces[i]);
            indexW.PutU16(0);
        }

        var table = new uint[slots];
        Array.Fill(table, EmptySlot);
        for (int i = 0; i < count; i++)
        {
            uint slot = (uint)Hashing.HashName(_entries[i].Path) & (slots - 1);
            while (table[slot] != EmptySlot) slot = (slot + 1) & (slots - 1);
            table[slot] = (uint)i;
        }
        var hashtableW = new ByteWriter();
        foreach (uint slot in table) hashtableW.PutU32(slot);

        var file = new ByteWriter();
        file.PutBytes(Format.Magic);
        file.PutU16(Format.VersionMinor);
        ushort headerFlags = 0;
        if (dictStored != 0) headerFlags |= Format.HeaderFlagHasDictionary;
        if (encrypting) headerFlags |= Format.HeaderFlagAnyEncrypted;
        file.PutU16(headerFlags);
        file.PutBytes(_uuid);
        file.PutU32((uint)Encryption);
        file.PutU32((uint)KdfAlgo.None);
        file.PutU64(Format.FirstDataOffset);
        file.PutU64(dataUsed);
        file.PutU64(dictStored != 0 ? dictAbs : 0);
        file.PutU64(dictStored);
        file.PutU64(metaAbs);
        file.PutU64((ulong)metaW.Length);
        file.PutU64(pathAbs);
        file.PutU64((ulong)pathW.Length);
        file.PutU64(indexAbs);
        file.PutU64(indexSize);
        file.PutU64(hashtableAbs);
        file.PutU32((uint)count);
        file.PutU32(slots);
        if (file.Length != Format.HeaderSize) throw new InvalidOperationException("internal header size mismatch");

        for (int i = 0; i < count; i++)
        {
            if (dataOffsets[i] >= primaryDataEnd) break; // the rest live in sidecars
            file.PadUntil(dataOffsets[i]);
            file.PutBytes(blobs[i]);
        }
        file.PadUntil(primaryDataEnd);

        file.PutBytes(dictSection);
        file.PutBytes(metaW.ToArray());
        file.PutBytes(pathW.ToArray());
        file.PutBytes(indexW.ToArray());
        file.PutBytes(hashtableW.ToArray());
        file.PutBytes(partsTable);
        if ((ulong)file.Length != footerAbs) throw new InvalidOperationException("internal trailer layout mismatch");

        ulong trailerOffset = dictStored != 0 ? dictAbs : metaAbs;
        byte[] trailerHash = Hashing.HashContent(file.AsSpan((int)trailerOffset, (int)(footerAbs - trailerOffset)));
        file.PutU64(trailerOffset);
        file.PutBytes(trailerHash);
        file.PutU32((uint)partsLen); // footer reserved := parts-table length (0 => single file)
        file.PutBytes(Format.Magic);

        // Two-phase commit: every volume is first written to a sibling ".tmp" and flushed to the
        // device, then each tmp is atomically swapped over its final name. Each final path therefore
        // holds either the complete old file or the complete new file - never a torn write, never a
        // stale file with a touched mtime.
        //
        // Scope of that guarantee, precisely:
        // - It covers process death (kill / crash), which is what the rename buys us. It is NOT a
        //   power-loss guarantee: the file CONTENTS are flushed to the device, but the directory
        //   entry the rename updates is not, so an unflushed metadata journal can still lose the
        //   swap itself across a hard power cut.
        // - It is PER FILE. A spanned archive commits its volumes one rename at a time, so a kill
        //   mid-sequence can leave a mixed set. That is detected, not silently served: every volume
        //   is written with a fresh index, and the per-entry content hash is verified on decode in
        //   Open's lazy loader, so a stale part fails loudly. A mixed set whose part lengths differ
        //   is rejected outright at open time by the parts-table length check.
        var written = new List<string> { basePath };
        var swaps = new List<(string Final, string Tmp)> { (basePath, basePath + ".tmp") };
        try
        {
            WriteDurable(basePath + ".tmp", file.ToArray());

            ulong sidecarStart = ends[0];
            for (int v = 1; v < volumeCount; v++)
            {
                var w = new ByteWriter();
                for (int i = 0; i < count; i++)
                {
                    if (dataOffsets[i] < sidecarStart || dataOffsets[i] >= ends[v]) continue;
                    w.PadUntil(dataOffsets[i] - sidecarStart);
                    w.PutBytes(blobs[i]);
                }
                w.PadUntil(ends[v] - sidecarStart);
                string sidecar = basePath + "p" + v;
                WriteDurable(sidecar + ".tmp", w.ToArray());
                swaps.Add((sidecar, sidecar + ".tmp"));
                written.Add(sidecar);
                sidecarStart = ends[v];
            }

            foreach (var (final, tmp) in swaps) SwapDurable(tmp, final);
        }
        catch
        {
            foreach (var (_, tmp) in swaps)
            {
                try { File.Delete(tmp); } catch { /* best effort; a leftover .tmp is inert */ }
            }
            throw;
        }

        // Sweep away any sidecars left by a previous, larger split of this archive, plus any ".tmp"
        // volumes orphaned by an earlier save that was killed between writing and swapping (the
        // in-flight cleanup below only runs for exceptions, never for a kill).
        for (int v = volumeCount; ; v++)
        {
            string stale = basePath + "p" + v;
            bool any = false;
            foreach (string path in new[] { stale, stale + ".tmp" })
            {
                if (!File.Exists(path)) continue;
                try { File.Delete(path); any = true; } catch { /* leave it; it is inert */ }
            }
            if (!any) break;
        }

        return written;
    }

    // Writes bytes to path and does not return until they are physically flushed to the device
    // (Flush(true) = FlushFileBuffers), so the subsequent swap can never expose a partial file.
    private static void WriteDurable(string path, byte[] bytes)
    {
        using var fs = new FileStream(path, FileMode.Create, FileAccess.Write, FileShare.None);
        fs.Write(bytes, 0, bytes.Length);
        fs.Flush(flushToDisk: true);
    }

    // Atomically replaces final with tmp: ReplaceFile when the target exists, else a plain rename.
    private static void SwapDurable(string tmp, string final)
    {
        if (File.Exists(final))
        {
            File.Replace(tmp, final, destinationBackupFileName: null, ignoreMetadataErrors: true);
        }
        else
        {
            File.Move(tmp, final);
        }
    }

    // Writes a single-file .hba. This is exactly SaveSplit with an unbounded part size (which
    // takes the byte-identical single-volume path and writes no sidecars); the returned file
    // list is discarded.
    public void Save(string path, ReadOnlySpan<byte> key = default, int compressionLevel = Format.ZstdLevel,
        IProgress<double>? progress = null)
        => SaveSplit(path, long.MaxValue, key, compressionLevel, progress);

    public static Archive Open(string path, ReadOnlySpan<byte> key = default)
    {
        byte[] bytes = File.ReadAllBytes(path);
        if (bytes.Length < Format.HeaderSize + Format.FooterSize)
        {
            throw new InvalidDataException("file too small to be an archive");
        }

        var r = new ByteReader(bytes);
        foreach (byte expected in Format.Magic)
        {
            if (r.U8() != expected) throw new InvalidDataException("bad magic (not an HBA1 archive)");
        }
        ushort version = r.U16();
        if (version > Format.VersionMinor)
        {
            throw new InvalidDataException($"archive minor version {version} is newer than supported {Format.VersionMinor}");
        }
        r.Skip(2); // header_flags

        var arc = new Archive();
        arc._uuid = r.Bytes(16).ToArray();
        arc.Encryption = (EncryptionAlgo)r.U32();
        r.Skip(4); // kdf
        r.Skip(8); // data_offset
        ulong dataUsed = r.U64();
        ulong dictOffset = r.U64();
        ulong dictSize = r.U64();
        ulong metaAbs = r.U64();
        r.Skip(8); // meta_size
        ulong pathAbs = r.U64();
        r.Skip(8); // pathblob_size
        ulong indexAbs = r.U64();
        r.Skip(8); // index_size
        r.Skip(8); // hashtable_offset
        uint entryCount = r.U32();
        r.Skip(4); // slots

        bool encrypted = arc.Encryption != EncryptionAlgo.None;
        byte[]? keyArr = null;
        if (encrypted)
        {
            if (key.Length != Format.AeadKeySize)
            {
                throw new InvalidDataException("this archive is encrypted; a 32-byte key is required to open it");
            }
            keyArr = key.ToArray();
        }

        // Footer / trailer hash validation.
        var footer = new ByteReader(bytes);
        footer.Seek(bytes.Length - Format.FooterSize);
        ulong trailerOffset = footer.U64();
        byte[] storedTrailerHash = footer.Bytes(16).ToArray();
        uint spannedLen = footer.U32(); // 0 = single file; else the spanned parts-table byte length
        foreach (byte expected in Format.Magic)
        {
            if (footer.U8() != expected) throw new InvalidDataException("bad footer magic (truncated or corrupt)");
        }
        ulong expectedTrailer = dictOffset != 0 ? dictOffset : metaAbs;
        if (trailerOffset != expectedTrailer || trailerOffset > (ulong)(bytes.Length - Format.FooterSize))
        {
            throw new InvalidDataException("footer trailer offset is inconsistent");
        }
        byte[] actualTrailerHash = Hashing.HashContent(
            bytes.AsSpan((int)trailerOffset, (bytes.Length - Format.FooterSize) - (int)trailerOffset));
        if (!actualTrailerHash.AsSpan().SequenceEqual(storedTrailerHash))
        {
            throw new InvalidDataException("trailer hash mismatch (corrupt archive)");
        }

        // Dictionary decode.
        if (dictOffset != 0 && dictSize != 0)
        {
            var dictBytes = bytes.AsSpan((int)dictOffset, (int)dictSize);
            if (encrypted)
            {
                if (dictBytes.Length < Format.AeadNonceSize + Format.AeadTagSize)
                {
                    throw new InvalidDataException("dictionary section too small to be encrypted");
                }
                byte[] dnonce = dictBytes.Slice(0, Format.AeadNonceSize).ToArray();
                byte[] ciphertext = dictBytes.Slice(Format.AeadNonceSize).ToArray();
                arc._dictionary = Codec.AeadDecrypt(keyArr!, dnonce, ciphertext, DictAad);
            }
            else
            {
                arc._dictionary = dictBytes.ToArray();
            }
        }

        // Physical resolver: maps an entry's LOGICAL data offset to the byte source + offset that
        // holds it. A single-file archive is trivially (bytes, offset). A spanned archive keeps
        // only its first data volume in the primary .hba; the remainder live in sidecar files
        // (path + "p1", "p2", ...) which MUST all be present, or the archive is incomplete.
        Func<ulong, byte[]> sourceOf;
        Func<ulong, int> offsetOf;
        if (spannedLen == 0)
        {
            sourceOf = _ => bytes;
            offsetOf = lo => (int)lo;
        }
        else
        {
            int partsAbs = (bytes.Length - Format.FooterSize) - (int)spannedLen;
            if (partsAbs < (int)trailerOffset)
            {
                throw new InvalidDataException("spanned parts table is out of range (corrupt archive)");
            }
            var pr = new ByteReader(bytes);
            pr.Seek(partsAbs);
            ushort ptVersion = pr.U16();
            if (ptVersion != 1)
            {
                throw new InvalidDataException($"unsupported spanned parts table version {ptVersion}");
            }
            int sidecarCount = pr.U16();
            arc._spanned = true;
            arc._partSizeBytes = pr.U32(); // part_size_bytes (echoed to the UI)
            var sidecarLens = new long[sidecarCount];
            for (int k = 0; k < sidecarCount; k++)
            {
                sidecarLens[k] = (long)pr.U64();
            }

            ulong trailerStart = dictOffset != 0 ? dictOffset : metaAbs;
            long c0 = (long)trailerStart - Format.HeaderSize; // primary (volume 0) data byte length
            if (c0 < 0)
            {
                throw new InvalidDataException("spanned primary layout is inconsistent (corrupt archive)");
            }

            var volSources = new List<byte[]> { bytes };
            var volStart = new List<long> { (long)Format.FirstDataOffset }; // logical start of the volume
            var volBase = new List<long> { (long)Format.FirstDataOffset };  // physical base within its source
            long logical = (long)Format.FirstDataOffset + c0;
            for (int k = 0; k < sidecarCount; k++)
            {
                string sidecar = path + "p" + (k + 1);
                if (!File.Exists(sidecar))
                {
                    throw new InvalidDataException(
                        $"archive is split but data part '{Path.GetFileName(sidecar)}' is missing - all .hbapN parts must sit alongside the .hba");
                }
                byte[] sbytes = File.ReadAllBytes(sidecar);
                if (sbytes.LongLength != sidecarLens[k])
                {
                    throw new InvalidDataException(
                        $"data part '{Path.GetFileName(sidecar)}' is the wrong size (expected {sidecarLens[k]}, found {sbytes.LongLength}) - the archive is corrupt or incomplete");
                }
                volSources.Add(sbytes);
                volStart.Add(logical);
                volBase.Add(0);
                logical += sidecarLens[k];
            }
            if (logical != (long)Format.FirstDataOffset + (long)dataUsed)
            {
                throw new InvalidDataException("spanned data length does not match the header (corrupt or incomplete archive)");
            }

            var starts = volStart.ToArray();
            var sources = volSources.ToArray();
            var bases = volBase.ToArray();
            int Volume(ulong lo)
            {
                for (int v = starts.Length - 1; v >= 0; v--)
                {
                    if ((long)lo >= starts[v]) return v;
                }
                return 0;
            }
            sourceOf = lo => sources[Volume(lo)];
            offsetOf = lo => { int v = Volume(lo); return (int)(bases[v] + ((long)lo - starts[v])); };
        }

        // Index records.
        var records = new (byte[] hash, ulong dataOffset, ulong stored, ulong raw, uint pathOff,
            ushort pathLen, ushort type, ushort flags, uint metaOff, uint metaSz, byte[] nonce)[entryCount];
        r.Seek((int)indexAbs);
        for (uint i = 0; i < entryCount; i++)
        {
            byte[] hash = r.Bytes(16).ToArray();
            r.Skip(8); // name_hash
            ulong dataOffset = r.U64();
            ulong stored = r.U64();
            ulong raw = r.U64();
            uint pathOff = r.U32();
            ushort pathLen = r.U16();
            ushort type = r.U16();
            ushort flags = r.U16();
            uint metaOff = r.U32();
            uint metaSz = r.U32();
            byte[] nonce = r.Bytes(Format.AeadNonceSize).ToArray();
            r.Skip(2); // reserved
            records[i] = (hash, dataOffset, stored, raw, pathOff, pathLen, type, flags, metaOff, metaSz, nonce);
        }

        foreach (var rec in records)
        {
            var e = new Entry
            {
                Type = (EntryType)rec.type,
                ContentHash = rec.hash,
                StoredSize = rec.stored,
                OnDiskFlags = rec.flags,
            };
            e.Path = Encoding.UTF8.GetString(bytes.AsSpan((int)(pathAbs + rec.pathOff), rec.pathLen));

            if (rec.metaSz > 0 && e.Type != EntryType.Data)
            {
                var metaReader = new ByteReader(bytes);
                metaReader.Seek((int)(metaAbs + rec.metaOff));
                ParseMeta(ref metaReader, e);
            }

            // Defer the decode: capture the (immutable) file snapshot and this record. The
            // payload is only decompressed when Raw is read, and can be dropped again. Reading
            // from the retained snapshot (rather than re-reading the file) keeps an in-place
            // Save safe even after the on-disk layout changes.
            var capturedRec = rec;
            bool encEntry = (rec.flags & Format.EntryFlagEncrypted) != 0;
            bool zstdEntry = (rec.flags & Format.EntryFlagZstd) != 0;
            byte[]? entryDict = (rec.flags & Format.EntryFlagDict) != 0 ? arc._dictionary : null;
            var self = e;
            e.SetLazy(() =>
            {
                byte[] source = sourceOf(capturedRec.dataOffset);
                int physOffset = offsetOf(capturedRec.dataOffset);
                byte[] stage = source.AsSpan(physOffset, (int)capturedRec.stored).ToArray();
                if (encEntry)
                {
                    stage = Codec.AeadDecrypt(keyArr!, capturedRec.nonce, stage, BuildEntryAad(self.Path, capturedRec.hash));
                }
                if (zstdEntry)
                {
                    stage = Codec.ZstdDecompress(stage, (int)capturedRec.raw, entryDict);
                }
                // Verify the decoded payload against the index's content hash (XXH3-128 over the raw
                // bytes, so this costs far less than the decompression above). Without it a data blob
                // that does not match its index entry reads back as valid content: the trailer hash
                // covers only the primary's directory, and sidecars are checked by length alone, so a
                // spanned archive whose volumes come from different saves (a kill between the per-file
                // swaps in SaveSplit) would silently serve stale bytes under a fresh index.
                if (!Hashing.HashContent(stage).AsSpan().SequenceEqual(capturedRec.hash))
                {
                    throw new InvalidDataException(
                        $"content hash mismatch for '{self.Path}' (stale or corrupt data" +
                        (spannedLen != 0 ? "; a spanned part may be from a different save)" : ")"));
                }
                return stage;
            }, capturedRec.raw);
            e.Compress = e.Type != EntryType.Audio;

            arc._entries.Add(e);
        }

        arc.RebuildIndex();
        return arc;
    }

    // Drops every reloadable entry's decoded payload, returning to the just-opened memory
    // footprint. Freshly added / edited entries (no lazy loader) are preserved. Callers use
    // this after a save, or when navigating away, to keep only what is on screen resident.
    public void UnloadAll()
    {
        foreach (var e in _entries)
        {
            e.Unload();
        }
    }
}
