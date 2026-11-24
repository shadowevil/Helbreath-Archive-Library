using System.Buffers.Binary;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace Hba.Core;

public sealed class Entry
{
    public string Path = "";
    public EntryType Type = EntryType.Data;
    public ImageMeta? Image;
    public SpritesheetMeta? Sheet;
    public AudioMeta? Audio;
    public byte[] ContentHash = new byte[16];

    // Whether a save may zstd-compress the payload when it encodes this entry. An entry that is
    // unchanged since it was read is not encoded again: its stored blob is copied as it is, whatever
    // this says (spec sect. 8). Changing it asks for the entry to be encoded again by the next save.
    public bool Compress = true;

    // Populated when loaded from disk (0 / unset for an in-memory entry not yet saved).
    public ulong StoredSize;
    public ushort OnDiskFlags;

    // Lazy payload: an entry opened from disk keeps only where its blob lives (_blob); the payload
    // is read from the file, decoded and hash-checked on first Raw access, and can be dropped again
    // with Unload(). Nothing of the data region is held in memory until then.
    private byte[]? _raw;
    private Blob? _blob;
    private ulong _rawSize;
    private bool _blobCompress; // Compress as it stood when _blob was attached

    /// <summary>
    /// The decoded, hash-checked payload. Concurrency contract (what the code does, no locks):
    /// <list type="bullet">
    /// <item>Raw vs Raw: safe. Two readers may both decode; the first to publish wins and a reader that
    /// loses returns the winner's array. The readers always get equal contents, normally the same array,
    /// but not always: a reader after an Unload decodes and publishes a fresh array.</item>
    /// <item>Raw vs Unload / Archive.UnloadAll: safe. The getter only returns a local, never the field, so
    /// it never returns null; at worst the payload is dropped again right after and the next read decodes it again.</item>
    /// <item>Raw vs a save (Rebind): safe. A save only changes which file the entry reads from; if the old
    /// file is closed under a read, the read is retried once against the new one; a failure on that retry
    /// (for example a second closed file, or a corrupt blob) propagates to the caller. A save also unloads entries
    /// it had to read itself (see Unload), which costs a re-decode and nothing else.</item>
    /// <item>RawSize, IsMaterialized: each reads the field once, so they never throw; a value read while
    /// another thread loads or unloads is simply the state at that instant.</item>
    /// <item>NOT safe: the Raw setter (and Unload on an entry whose blob it is clearing) against any other
    /// thread touching the same entry, or against a save that reads this entry. The setter writes three
    /// fields without ordering, so a concurrent getter, Unload or save can see an edit lost or a mix of
    /// old and new. Concretely: the setter racing Unload can lose the edit, leaving both _raw and _blob
    /// null, and Raw then returns Array.Empty (the entry reads as empty). Edit an entry from one thread,
    /// with no save or read of it running.</item>
    /// <item>Entry's other fields (Path, Type, Compress, metadata) have no synchronisation at all.</item>
    /// </list>
    /// To change the content, assign Raw. After a save the archive reads each unchanged entry from the files
    /// it wrote, so bytes changed in place in the array Raw returned, without assigning Raw, are not saved
    /// and are lost on the next save or reload.
    /// </summary>
    public byte[] Raw
    {
        get
        {
            if (Type == EntryType.Whiteout) throw new InvalidDataException($"'{Path}' is a whiteout");
            var cached = _raw;
            if (cached != null) return cached;
            var blob = _blob;
            if (blob == null) return Array.Empty<byte>();
            byte[] decoded;
            try
            {
                decoded = Payload.Decode(blob, Path, null).Array!;
            }
            catch (ObjectDisposedException) when (_blob is { } rebound && !ReferenceEquals(rebound, blob))
            {
                // A save rebound this entry to its new file and closed the old one mid-read.
                decoded = Payload.Decode(rebound, Path, null).Array!;
            }
            // Publish only into an empty slot, and return the local (never the field: an Unload may
            // have emptied it by now). A reader that lost the race returns the array that won.
            return Interlocked.CompareExchange(ref _raw, decoded, null) ?? decoded;
        }
        set
        {
            _raw = value;
            _blob = null;
            _rawSize = (ulong)value.Length;
        }
    }

    // Decoded byte length WITHOUT forcing a decode - the on-disk record already records it, so
    // status/summary views can size entries without paying to decompress the whole archive.
    public ulong RawSize
    {
        get
        {
            var raw = _raw; // one read: an Unload on another thread must not null it between test and use
            return raw != null ? (ulong)raw.Length : _rawSize;
        }
    }

    // True once the payload is decoded and resident in memory.
    public bool IsMaterialized => _raw != null;

    // The on-disk blob this entry reads from; null for an entry added or edited in memory.
    internal Blob? Blob => _blob;

    // True when Compress was changed after the blob was attached: the caller asks for another transform.
    internal bool CompressChanged => _blob != null && Compress != _blobCompress;

    // Attaches the on-disk blob; the payload stays on disk until first accessed.
    internal void SetBlob(Blob blob, ulong rawSize)
    {
        _blob = blob;
        _rawSize = rawSize;
        _raw = null;
        _blobCompress = Compress;
    }

    // Points the entry at the same content in a newly saved file. A resident payload is kept: it
    // holds the same, already verified bytes.
    internal void Rebind(Blob blob)
    {
        _blob = blob;
        _rawSize = blob.Raw;
        _blobCompress = Compress;
    }

    // Frees the decoded bytes when they can be reloaded on demand (a lazy, unedited entry).
    // A materialized-only entry (freshly added / edited, not on disk) is left untouched.
    public void Unload()
    {
        if (_blob != null) _raw = null;
    }
}

// In-memory model of a .hba archive plus load/save/mutation - the C# peer of hb::hba::archive,
// implementing the same on-disk spec (docs/hba/spec.md). save() writes a clean, dead-space-free
// file; the transform pipeline is raw -> zstd (optional shared dictionary) -> optional AES-GCM.
// A save runs that pipeline only for entries that changed; every other entry's stored blob is copied
// from the files the archive holds, and checked on the way: a save that would carry a corrupt entry
// over refuses with CorruptEntriesException and changes nothing (spec sect. 8, "Unchanged entries").
//
// Open reads only the header, footer and trailer (dictionary, meta, paths, index); payloads stay in
// the file(s) and are read per entry on demand. An opened archive therefore holds a handle to each of
// its files until Dispose (or finalization): the handles share read, write and delete, so they block
// neither other readers nor a replacing save of the same files.
public sealed partial class Archive : IDisposable
{
    private const uint EmptySlot = 0xFFFFFFFFu;
    private static readonly byte[] DictAad = Encoding.ASCII.GetBytes("hba:dictionary:v1");

    private readonly List<Entry> _entries = new();
    private readonly Dictionary<string, int> _index = new();
    private byte[] _dictionary = Array.Empty<byte>();
    private byte[] _uuid;
    private bool _spanned;
    private long _partSizeBytes;
    private bool _capUnknown; // opened from a spanned set whose parts table records no cap (part_size_bytes 0)
    private VolumeSet? _source; // the files lazy entries read from; null for an archive never opened or saved
    // The key _source was opened or last saved with (null when it is not encrypted): what a save reopens
    // the set with to verify it before it may replace standing ".tmp" files (CheckStandingTempFiles).
    private byte[]? _sourceKey;
    private bool _keyProvenAtOpen; // Open authenticated an encrypted dictionary under the key (VerifyKey has nothing to add)

    public EncryptionAlgo Encryption { get; set; } = EncryptionAlgo.None;
    public IReadOnlyList<byte> Uuid => _uuid;
    public IReadOnlyList<byte> Dictionary => _dictionary;
    public int Count => _entries.Count;

    // True when the files the archive reads from - as opened, or as last saved - are a spanned set
    // (primary .hba + .hbapN sidecars).
    public bool IsSpanned => _spanned;

    // The byte length of each file the archive reads from, as opened or last saved: the primary first,
    // then each sidecar. Empty for an archive never opened or saved. Its maximum is the largest volume,
    // which can exceed PartSizeBytes when one blob is larger than the cap (spec sect. 11; HBA-0044).
    public IReadOnlyList<long> VolumeFileLengths => _source?.FileLengths ?? Array.Empty<long>();

    // The size cap Save splits at; 0 writes a single file. Open sets it to a spanned set's recorded
    // part_size_bytes (spec sect. 11), so saving an archive opened from a spanned set writes a spanned
    // set again (spec sect. 8), and SaveSplit sets it to the cap it was given (0 for long.MaxValue).
    // Set it to choose the shape of the next Save; at most uint.MaxValue, the largest cap the parts
    // table records. It is kept in memory when a save fits in one file (which records no cap on disk),
    // so later saves in the same session still split at it.
    public long PartSizeBytes
    {
        get => _partSizeBytes;
        set
        {
            ArgumentOutOfRangeException.ThrowIfNegative(value);
            ArgumentOutOfRangeException.ThrowIfGreaterThan(value, (long)uint.MaxValue);
            _partSizeBytes = value;
            _capUnknown = false;
        }
    }

    public Archive()
    {
        _uuid = Codec.RandomBytes(16);
    }

    public void SetDictionary(byte[] dictionary) => _dictionary = dictionary;

    // Trains a shared dictionary on the payloads of the entries a save may compress, reading each one
    // (decoded and hash-checked). Corrupt entries are all collected: CorruptEntriesException names
    // them, and the dictionary is left as it was.
    //
    // Memory is bounded (HBA-0047): the samples are at most TrainingBudgetFactor * capacity bytes
    // (zstd's guidance is about 100 times the dictionary size), picked in proportion across the
    // entries when there are more; every entry is still read and checked, one at a time. An entry
    // that was not resident before is left unloaded again, so a following save reads it from disk
    // instead of holding every payload.
    private const long TrainingBudgetFactor = 100;
    private const int TrainingSampleBytes = 16 * 1024;

    public int TrainDictionary(int capacity)
    {
        long total = 0;
        foreach (var e in _entries)
        {
            if (e.Compress) total += (long)e.RawSize;
        }
        long budget = Math.Max(1, capacity) * TrainingBudgetFactor;
        double share = total <= budget ? 1.0 : (double)budget / total;
        double credit = 0;

        var samples = new List<byte[]>();
        var failures = new List<(string Path, string Error)>();
        using var scratch = new DecodeScratch();
        foreach (var e in _entries)
        {
            if (!e.Compress || e.RawSize == 0) continue;
            try
            {
                var blob = e.Blob;
                // Read through the scratch buffers: an entry that was not resident stays unloaded.
                ReadOnlySpan<byte> raw = e.IsMaterialized || blob == null
                    ? e.Raw
                    : Payload.Decode(blob, e.Path, scratch).AsSpan();
                if (share >= 1.0)
                {
                    samples.Add(raw.ToArray());
                    continue;
                }
                // Over the budget: share of every entry, as TrainingSampleBytes pieces spread evenly
                // across it, so every entry is represented (credit carries the remainder forward).
                credit += share * raw.Length;
                int piece = Math.Min(TrainingSampleBytes, raw.Length);
                int pieces = (int)Math.Min(credit / piece, raw.Length / piece);
                if (pieces == 0) continue;
                credit -= (double)pieces * piece;
                long stride = pieces > 1 ? (raw.Length - piece) / (pieces - 1) : 0;
                for (int k = 0; k < pieces; k++)
                {
                    samples.Add(raw.Slice((int)Math.Min(k * stride, raw.Length - piece), piece).ToArray());
                }
            }
            catch (InvalidDataException ex)
            {
                failures.Add((e.Path, ex.Message));
            }
        }
        if (failures.Count > 0)
        {
            failures.Sort((a, b) => string.CompareOrdinal(a.Path, b.Path));
            throw new CorruptEntriesException("cannot train a dictionary", failures);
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
        EntryPath.Require(item.Path); // spec sect. 6 (HBA-0065)
        if (item.Type == EntryType.Whiteout) throw new ArgumentException("a whiteout has no content; use AddWhiteout");
        if (Contains(item.Path)) throw new InvalidOperationException($"entry already exists: {item.Path}");
        item.ContentHash = Hashing.HashContent(item.Raw);
        _index[item.Path] = _entries.Count;
        _entries.Add(item);
    }

    // Adds a whiteout for path (spec sect. 5): a marker with no content that a MountStack reads as "this
    // path is deleted here". One path has one entry, so an entry already at path (a whiteout or not) is
    // replaced. Add, by contrast, still refuses a path that exists. Saving it sets version_minor 1.
    public void AddWhiteout(string path)
    {
        if (string.IsNullOrEmpty(path)) throw new ArgumentException("entry path is empty");
        EntryPath.Require(path); // spec sect. 6
        var whiteout = new Entry
        {
            Path = path, Type = EntryType.Whiteout, Compress = false, ContentHash = Hashing.HashContent(ReadOnlySpan<byte>.Empty),
        };
        if (_index.TryGetValue(path, out int i))
        {
            _entries[i] = whiteout;
            return;
        }
        _index[path] = _entries.Count;
        _entries.Add(whiteout);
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
            EntryPath.Require(next); // spec sect. 6 (HBA-0065); checked before anything is renamed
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
        _index.EnsureCapacity(_entries.Count); // one allocation, no rehash as it fills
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

    private static void SerializeMeta(ByteWriter w, Entry e)
    {
        switch (e.Type)
        {
            case EntryType.Data:
            case EntryType.Whiteout:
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
            case EntryType.Whiteout:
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

    // How a save writes one entry (spec sect. 8, "Unchanged entries").
    private enum SaveKind
    {
        Copy,    // unchanged: the stored blob is checked and copied as it is, with its flags, sizes, hash and nonce
        Recrypt, // only the AEAD layer changes: checked, then encrypted again or left decrypted, compressed form kept
        Encode,  // new or replaced content, or a transform that must change: the whole pipeline
    }

    // Identifies one stored blob for sharing (spec sect. 4): records share a blob only when they agree
    // on its bytes' place and on everything the read pipeline checks them against.
    private readonly record struct SharedBlobKey(VolumeSet Volumes, ulong Offset, ulong Stored, ushort Flags, ulong Raw,
        ulong HashLo, ulong HashHi)
    {
        public SharedBlobKey(Blob blob)
            : this(blob.Volumes, blob.Offset, blob.Stored, blob.Flags, blob.Raw,
                System.Buffers.Binary.BinaryPrimitives.ReadUInt64LittleEndian(blob.Hash),
                System.Buffers.Binary.BinaryPrimitives.ReadUInt64LittleEndian(blob.Hash.AsSpan(8)))
        {
        }
    }

    private SaveKind PlanEntry(Entry e, bool encrypting, byte[]? keyArr, bool recompress)
    {
        if (e.Type == EntryType.Whiteout) return SaveKind.Encode; // no blob: the record alone is written
        var blob = e.Blob;
        // No blob: added or edited in memory. A blob whose files were closed (Dispose) cannot be
        // copied; a resident payload is then encoded as before, and one that is not fails on its read.
        if (blob == null || blob.Volumes.IsDisposed) return SaveKind.Encode;
        if (recompress || e.CompressChanged) return SaveKind.Encode;
        // Compressed with a shared dictionary that was since replaced or removed.
        if ((blob.Flags & Format.EntryFlagDict) != 0 && !blob.Dictionary.AsSpan().SequenceEqual(_dictionary))
        {
            return SaveKind.Encode;
        }
        bool wasEncrypted = (blob.Flags & Format.EntryFlagEncrypted) != 0;
        if (wasEncrypted != encrypting) return SaveKind.Recrypt; // encryption turned on or off
        // The AAD binds the path, and the tag the key (spec sect. 9).
        if (encrypting && (e.Path != blob.StoredPath || !blob.Key.AsSpan().SequenceEqual(keyArr))) return SaveKind.Recrypt;
        return SaveKind.Copy;
    }

    // The full pipeline for one entry: compress (optional shared dictionary) then optionally encrypt.
    private (byte[] Stored, ushort Flags, byte[] Nonce, ulong RawSize, byte[] Hash)
        EncodeEntry(Entry e, bool encrypting, byte[]? keyArr, int compressionLevel)
    {
        bool wasResident = e.IsMaterialized;
        byte[] raw = e.Raw; // an entry on disk is read, decoded and hash-checked here (spec sect. 4)
        byte[] hash = Hashing.HashContent(raw);
        ushort flags = 0;
        byte[] stage = raw;
        if (e.Compress && raw.Length > 0)
        {
            byte[]? dict = _dictionary.Length > 0 ? _dictionary : null;
            byte[] compressed = Codec.ZstdCompress(raw, compressionLevel, dict);
            if (compressed.Length < raw.Length)
            {
                stage = compressed;
                flags |= Format.EntryFlagZstd;
                if (_dictionary.Length > 0) flags |= Format.EntryFlagDict;
            }
        }
        byte[] nonce = new byte[Format.AeadNonceSize];
        if (encrypting)
        {
            nonce = Codec.RandomBytes(Format.AeadNonceSize);
            stage = Codec.AeadEncrypt(keyArr!, nonce, stage, Payload.BuildEntryAad(e.Path, hash));
            flags |= Format.EntryFlagEncrypted;
        }
        if (!wasResident) e.Unload(); // read for this save only: leave residency as it was
        return (stage, flags, nonce, (ulong)raw.Length, hash);
    }

    // Changes only the AEAD layer of a stored blob. inner is the blob with its AEAD layer taken off (its
    // compressed form, or its raw bytes), from the check that just decoded it (Payload.DecodeStored);
    // it is encrypted under a fresh nonce, the current key and the current path when the archive is
    // encrypted, and written as it is when it is not. The compressed form is not encoded again.
    private static (ArraySegment<byte> Stored, ushort Flags, byte[] Nonce) ResealEntry(Entry e, Blob blob,
        ArraySegment<byte> inner, bool encrypting, byte[]? keyArr)
    {
        ushort flags = (ushort)(blob.Flags & ~Format.EntryFlagEncrypted);
        byte[] nonce = new byte[Format.AeadNonceSize];
        if (!encrypting) return (inner, flags, nonce);
        nonce = Codec.RandomBytes(Format.AeadNonceSize);
        byte[] sealedBytes = Codec.AeadEncrypt(keyArr!, nonce, inner.ToArray(), Payload.BuildEntryAad(e.Path, blob.Hash));
        return (sealedBytes, (ushort)(flags | Format.EntryFlagEncrypted), nonce);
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
    // any stale sidecars. Returns the list of files written (primary first). The cap becomes
    // PartSizeBytes, the one later Save calls use: long.MaxValue asks for a single file (0), and a cap
    // above uint.MaxValue is kept as uint.MaxValue, which is what the parts table records.
    //
    // An entry unchanged since it was read (or last saved) is written by copying its stored blob, not
    // by decoding and encoding it again (spec sect. 8): compressionLevel applies only to the entries
    // this save encodes. recompress asks for every entry to be encoded again, at compressionLevel and
    // with the current dictionary. progress runs from 0 to 1 by the bytes handled (an encoded byte
    // weighing more than a copied one) and reaches 1 when every file is written, flushed and read
    // back, just before the swaps.
    //
    // Every blob the save copies is checked as it is copied (decrypt, decompress, content hash; the
    // decoded bytes are discarded). If any entry is corrupt the save refuses: it throws
    // CorruptEntriesException naming every such entry, removes its ".tmp" files, and leaves every
    // final file and this archive as they were. Removing or replacing all the entries it names (in
    // one save) makes the archive saveable again; the entries a save removes or replaces are not
    // copied, so they are not checked.
    public List<string> SaveSplit(string basePath, long partMaxBytes, ReadOnlySpan<byte> key = default,
        int compressionLevel = Format.ZstdLevel, IProgress<double>? progress = null, bool recompress = false)
    {
        var written = SaveCore(basePath, partMaxBytes, key, compressionLevel, progress, recompress);
        PartSizeBytes = partMaxBytes == long.MaxValue ? 0 : Math.Min(partMaxBytes, uint.MaxValue);
        return written;
    }

    // The smallest part size (cap) SaveSplit and Save accept for the archive as it stands now: the
    // primary must hold the header, the whole trailer (dictionary, meta, paths, index, hash table),
    // room for the largest parts table the save could write, the footer, and at least one aligned
    // data slot. It depends on the entries' paths and metadata, the dictionary and Encryption, so it
    // changes when they do. A cap below it makes a save throw PartSizeTooSmallException (HBA-0062).
    // At this minimum the primary holds little or no data, and each blob larger than the cap still
    // fills a volume of its own (the cap is a target, not a bound: spec sect. 11).
    public long MinPartSizeBytes()
    {
        bool encrypting = Encryption != EncryptionAlgo.None;
        long dict = _dictionary.Length == 0 ? 0 : _dictionary.Length + (encrypting ? Format.AeadNonceSize + Format.AeadTagSize : 0);
        var metaW = new ByteWriter();
        long paths = 0;
        foreach (var e in _entries)
        {
            if (e.Type != EntryType.Data) SerializeMeta(metaW, e);
            paths += Encoding.UTF8.GetByteCount(e.Path);
        }
        int count = _entries.Count;
        long trailerLen = dict + metaW.Length + paths + (long)count * Format.EntryRecordSize + (long)NextPow2Slots(count) * 4;
        return MinPartSize(trailerLen, count);
    }

    // Room for the parts table: its 8-byte head plus 8 bytes per sidecar. A save opens a sidecar only
    // for an entry that does not fit the volume before it, so there are at most count sidecars, and
    // never more than the u16 sidecar_count records.
    private static long PartsTableReserve(int count) => 8 + 8L * Math.Min(count, ushort.MaxValue);

    private static long MinPartSize(long trailerLen, int count) =>
        Format.HeaderSize + trailerLen + Format.FooterSize + PartsTableReserve(count) + (long)Format.DataAlignment;

    // Writes the archive in the shape PartSizeBytes names: a single file when it is 0, else a spanned
    // set at that cap. An archive opened from a spanned set therefore stays spanned (spec sect. 8);
    // a save whose data all fits in the primary still writes one file (no parts table), as SaveSplit does.
    // Unchanged entries are copied, and compressionLevel, progress and recompress mean what they do there.
    public void Save(string path, ReadOnlySpan<byte> key = default, int compressionLevel = Format.ZstdLevel,
        IProgress<double>? progress = null, bool recompress = false)
    {
        if (_capUnknown)
        {
            // Spec sect. 8 (HBA-0042): never silently turned into one file. Setting PartSizeBytes (0 for
            // a single file) or calling SaveSplit is the explicit choice. The wording is both toolkits'.
            throw new InvalidOperationException(
                "the set records no cap (part_size_bytes 0); give an explicit cap or ask for a single file");
        }
        SaveCore(path, _partSizeBytes > 0 ? _partSizeBytes : long.MaxValue, key, compressionLevel, progress, recompress);
    }

    // Standing ".tmp" files (spec sect. 8, HBA-0051). A ".tmp" next to a file this save writes may be the
    // material of an interrupted save, which only finish-save may use; this save would overwrite it,
    // or remove it on failure. Saving over the archive's own source set, it first verifies every
    // entry of that set as it stands on disk, the ones this save removes or replaces included:
    // if they all pass, roll-forward would refuse those ".tmp" files (the current set verifies), so
    // they are stale and the save goes on and replaces or removes them as usual. Otherwise (a failure,
    // or a save to any other set) it refuses before writing anything.
    //
    // Returns the stale ".tmp" files that stand (empty when none): the save removes them before it creates
    // its own ".tmp" files exclusively (spec sect. 8, HBA-0071). A refusal touches nothing.
    private IReadOnlyList<string> CheckStandingTempFiles(string basePath)
    {
        var standing = FindSaveTempFiles(basePath);
        if (standing.Count == 0) return standing;
        string refusal = $"interrupted save files present: {string.Join(", ", standing)}; run finish-save";

        var source = _source;
        var comparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        if (source == null ||
            !string.Equals(Path.GetFullPath(basePath), Path.GetFullPath(source.PrimaryPath), comparison))
        {
            throw new IOException($"save of {basePath} refused: {refusal}");
        }

        // The set as it stands on disk now, opened afresh under the key it was opened or saved with:
        // every record of it, so the entries this save removes or replaces are verified too. A set that
        // does not open counts as failing.
        IReadOnlyList<(string Path, string Error)> failures;
        try
        {
            using var current = Open(source.PrimaryPath, _sourceKey);
            failures = current.Verify();
        }
        catch (Exception ex) when (ex is InvalidDataException or IOException or UnauthorizedAccessException)
        {
            failures = new[] { (source.PrimaryPath, ex.Message) };
        }
        if (failures.Count == 0) return standing;
        var text = new StringBuilder($"save of {basePath} refused: the current set does not verify " +
            $"({failures.Count} {(failures.Count == 1 ? "entry fails" : "entries fail")})");
        foreach (var (path, error) in failures) text.Append($"\n  {path}: {error}");
        text.Append('\n').Append(refusal);
        throw new IOException(text.ToString());
    }

    private static string SidecarCountRefusal(long partMaxBytes, string needed) =>
        $"part size {partMaxBytes} would need {needed} sidecars; a set records at most {ushort.MaxValue}; use a larger part size";

    // The parts table records sidecar_count as a u16 (spec sect. 11), so a save whose layout needs more
    // than 65535 sidecars is refused here, before any file is written. Most saves are cleared without
    // encoding anything:
    // - every sidecar begins with a blob the primary does not hold, so at most count - 1 sidecars; and
    // - blobs are placed in order, a volume closing only when the next blob does not fit, so any two
    //   neighbouring volumes together hold more than the smallest cap (the primary's): with T the data
    //   bytes at each blob's largest stored size, aligned, there are fewer than 2 * T / cap + 1 sidecars.
    // Past both, the layout is worked out exactly as the write pass will place it, which needs the
    // stored size of each blob this save encodes: those are encoded now and returned, indexed by entry,
    // for the write pass to use as they are (null for the others, or when nothing was encoded). An entry
    // that fails to decode here stops the check: the write pass then refuses the save for it.
    private (byte[] Stored, ushort Flags, byte[] Nonce, ulong RawSize, byte[] Hash)?[]? CheckSidecarCount(
        SaveKind[] kinds, bool encrypting, byte[]? keyArr, int compressionLevel, long partMaxBytes, long primaryDataCap)
    {
        int count = _entries.Count;
        if (count - 1 <= ushort.MaxValue || partMaxBytes == long.MaxValue) return null;
        ulong tag = encrypting ? (ulong)Format.AeadTagSize : 0;
        UInt128 total = 0;
        for (int i = 0; i < count; i++)
        {
            var e = _entries[i];
            ulong largest = kinds[i] switch
            {
                SaveKind.Copy => e.Blob!.Stored,
                // The compressed form (or raw bytes) is kept; only the tag comes or goes.
                SaveKind.Recrypt => e.Blob!.Stored - ((e.Blob.Flags & Format.EntryFlagEncrypted) != 0 ? (ulong)Format.AeadTagSize : 0) + tag,
                // Compressed bytes are kept only when smaller than the raw bytes.
                _ => e.RawSize + tag,
            };
            total += AlignUp(largest, Format.DataAlignment);
        }
        if (total * 2 / (ulong)primaryDataCap + 1 <= ushort.MaxValue) return null;

        var pre = new (byte[] Stored, ushort Flags, byte[] Nonce, ulong RawSize, byte[] Hash)?[count];
        var shared = new Dictionary<ulong, int>();
        ulong cursor = Format.FirstDataOffset, volStart = Format.FirstDataOffset;
        long sidecars = 0;
        for (int i = 0; i < count; i++)
        {
            var e = _entries[i];
            if (e.Type == EntryType.Whiteout) continue; // takes no data space
            var blob = e.Blob;
            ulong size;
            if (kinds[i] == SaveKind.Encode)
            {
                try
                {
                    long t = Profile.Start();
                    pre[i] = EncodeEntry(e, encrypting, keyArr, compressionLevel);
                    Profile.Stop(Profile.Phase.Encode, t, (long)pre[i]!.Value.RawSize);
                }
                catch (InvalidDataException) when (blob != null)
                {
                    return pre;
                }
                size = (ulong)pre[i]!.Value.Stored.Length;
            }
            else
            {
                // The same sharing rule as the write pass: one copy per shared unencrypted blob.
                if (kinds[i] == SaveKind.Copy && (blob!.Flags & Format.EntryFlagEncrypted) == 0)
                {
                    if (shared.TryGetValue(blob.Offset, out int first) &&
                        new SharedBlobKey(_entries[first].Blob!) == new SharedBlobKey(blob))
                    {
                        continue;
                    }
                    shared.TryAdd(blob.Offset, i);
                }
                size = kinds[i] == SaveKind.Copy
                    ? blob!.Stored
                    : blob!.Stored - ((blob.Flags & Format.EntryFlagEncrypted) != 0 ? (ulong)Format.AeadTagSize : 0) + tag;
            }
            ulong cap = (ulong)(sidecars == 0 ? primaryDataCap : partMaxBytes);
            if (cursor != volStart && AlignUp(cursor + size, Format.DataAlignment) - volStart > cap)
            {
                sidecars++;
                volStart = cursor;
            }
            cursor = AlignUp(cursor + size, Format.DataAlignment);
        }
        if (sidecars > ushort.MaxValue)
        {
            throw new InvalidOperationException(SidecarCountRefusal(partMaxBytes, sidecars.ToString()));
        }
        return pre;
    }

    private List<string> SaveCore(string basePath, long partMaxBytes, ReadOnlySpan<byte> key,
        int compressionLevel, IProgress<double>? progress, bool recompress)
    {
        Codec.CheckLevel(compressionLevel);
        int count = _entries.Count;
        bool encrypting = Encryption != EncryptionAlgo.None;
        if (encrypting && key.Length != Format.AeadKeySize)
        {
            throw new InvalidOperationException("a 32-byte key is required to save an encrypted archive");
        }
        byte[]? keyArr = encrypting ? key.ToArray() : null;
        // Stale ".tmp" files of an interrupted save of this set (verified stale above) go before the
        // exclusive creates below; each is removed by name, and only after the check passed.
        foreach (string stale in CheckStandingTempFiles(basePath)) File.Delete(stale);

        // What each entry needs, and the progress weight of it: a copied or re-encrypted byte counts
        // once or twice, plus once for each byte its check decodes, and a byte to compress EncodeWeight
        // times (zstd at the default level is that much slower than a copy, roughly). The last
        // ProgressTail of the bar is the primary's flush and proof.
        const double EncodeWeight = 16, ProgressTail = 0.05;
        var kinds = new SaveKind[count];
        var weights = new double[count];
        double totalWeight = 0;
        int copyCount = 0;
        for (int i = 0; i < count; i++)
        {
            var e = _entries[i];
            kinds[i] = PlanEntry(e, encrypting, keyArr, recompress);
            if (kinds[i] == SaveKind.Copy) copyCount++;
            weights[i] = kinds[i] switch
            {
                SaveKind.Copy => (double)e.Blob!.Stored + e.Blob.Raw,
                SaveKind.Recrypt => 2.0 * e.Blob!.Stored + e.Blob.Raw,
                _ => EncodeWeight * e.RawSize,
            };
            totalWeight += weights[i];
        }

        // Trailer sections whose sizes do not depend on where data lands (so the primary's data budget
        // is known before the first blob is written).
        byte[] dictSection = BuildDictSection(encrypting, keyArr);
        ulong dictStored = (ulong)dictSection.Length;

        var metaW = new ByteWriter();
        var metaOff = new uint[count];
        var metaSz = new uint[count];
        for (int i = 0; i < count; i++)
        {
            if (_entries[i].Type is EntryType.Data or EntryType.Whiteout) continue; // no meta: meta_offset stays 0
            metaOff[i] = (uint)metaW.Length;
            SerializeMeta(metaW, _entries[i]);
            metaSz[i] = (uint)metaW.Length - metaOff[i];
        }

        // The path blob, encoded once: each name_hash is taken from the bytes just written, and the
        // index and hash table below reuse it (HBA-0064: no per-entry path arrays).
        long pathBlobBytes = 0;
        foreach (var e in _entries) pathBlobBytes += Encoding.UTF8.GetByteCount(e.Path);
        var pathW = new ByteWriter(checked((int)pathBlobBytes));
        var pathOff = new uint[count];
        var pathLen = new ushort[count];
        var nameHashes = new ulong[count];
        for (int i = 0; i < count; i++)
        {
            pathOff[i] = (uint)pathW.Length;
            string path = _entries[i].Path;
            // A surrogate with no partner has no UTF-8 form (the encoder would write U+FFFD in its
            // place), so a path holding one is refused; the check on the encoded bytes below cannot see it.
            if (path.AsSpan().ContainsAnyInRange('\uD800', '\uDFFF') && EntryPath.Problem(path) is { } unencodable)
            {
                throw new InvalidOperationException($"invalid entry path '{EntryPath.Printable(path)}': {unencodable}");
            }
            pathW.PutText(path);
            int length = pathW.Length - (int)pathOff[i];
            if (length > ushort.MaxValue)
            {
                throw new InvalidOperationException($"entry path is {length} bytes long; path_length records at most {ushort.MaxValue}");
            }
            pathLen[i] = (ushort)length;
            var pathBytes = pathW.AsSpan((int)pathOff[i], length);
            // Entry.Path is settable, so a path is checked here too, before anything is written (spec sect. 6).
            if (EntryPath.Problem(pathBytes) is { } problem)
            {
                throw new InvalidOperationException($"invalid entry path '{EntryPath.Printable(_entries[i].Path)}': {problem}");
            }
            nameHashes[i] = Hashing.HashName(pathBytes);
        }

        ulong indexSize = (ulong)count * Format.EntryRecordSize;
        uint slots = NextPow2Slots(count);
        ulong hashtableSize = (ulong)slots * 4;
        long trailerLen = (long)dictStored + metaW.Length + pathW.Length + (long)indexSize + (long)hashtableSize;

        // The primary's data budget is the cap minus its fixed overhead, which includes room for the
        // largest parts table this save can write (PartsTableReserve), so the volume count need not be
        // known before the first blob is placed.
        long partsReserve = PartsTableReserve(count);
        long minimum = MinPartSize(trailerLen, count);
        if (partMaxBytes < minimum) throw new PartSizeTooSmallException(partMaxBytes, minimum);
        long primaryDataCap = partMaxBytes - Format.HeaderSize - trailerLen - Format.FooterSize - partsReserve;
        var preEncoded = CheckSidecarCount(kinds, encrypting, keyArr, compressionLevel, partMaxBytes, primaryDataCap);

        // Index record fields, filled as each entry is written.
        var dataOffsets = new ulong[count]; // LOGICAL: contiguous across all volumes, 16-byte aligned
        var storedSizes = new ulong[count];
        var flags = new ushort[count];
        var nonces = new byte[count][];
        var rawSizes = new ulong[count];
        var hashes = new byte[count][];

        // Two-phase commit: every volume is first written to a sibling ".tmp", flushed to the device
        // and read back (DurableFile.Writer), then each tmp is swapped over its final name in one
        // replacing rename (DurableFile.Swap). Each final path therefore holds either the complete old file or the
        // complete new file - never a torn write, never a stale file with a touched mtime, never
        // (unlike File.Replace) a missing one.
        //
        // Scope of that guarantee, precisely:
        // - It covers process death (kill / crash), which is what the rename buys us. It is NOT a
        //   power-loss guarantee: the file CONTENTS are flushed to the device, but the directory
        //   entry the rename updates is not, so an unflushed metadata journal can still lose the
        //   swap itself across a hard power cut.
        // - It is PER FILE. A spanned archive commits its volumes one rename at a time, so a kill
        //   mid-sequence can leave a mixed set. That is detected, not silently served: every volume
        //   is written with a fresh index, and the per-entry content hash is verified on every
        //   payload read, so a stale part fails loudly. A mixed set whose part lengths differ
        //   is rejected outright at open time by the parts-table length check.
        //
        // Failure handling follows the same line. Before the first swap nothing final has changed,
        // so every ".tmp" this save created is removed (a save refused for corrupt entries ends here). Once a swap has happened the ".tmp" files
        // still waiting are the only copy of the new volumes, so they are kept and the error names
        // each final file they belong to. FinishSave (the CLIs' finish-save) completes the set from
        // them once it has checked they form a verifying set; renaming each by hand does the same.
        var written = new List<string> { basePath };
        var swaps = new List<(string Final, string Tmp)> { (basePath, basePath + ".tmp") };
        int swapped = 0;
        var created = new List<string>(); // the ".tmp" files this save created: the only ones its cleanup may delete
        var ends = new List<ulong>(); // ends[v] = logical end of volume v
        ulong footerAbs = 0;
        DurableFile.Writer? primary = null, sidecar = null;
        try
        {
            // The data is streamed: each entry's blob goes straight to the ".tmp" of the volume it
            // lands in, one entry in memory at a time. A blob never straddles a volume boundary, so a
            // blob that would pass the cap opens the next volume. The primary stays open across the
            // sidecars; its trailer, footer and (last) header follow once every offset is known.
            //
            // A copied blob is read once, whole, into a buffer reused across entries; those bytes
            // are checked (the read pipeline and the content hash, spec sect. 8) and then written,
            // so what was checked is what lands in the new file, and the source is not read a
            // second time. Memory stays at the largest entry. A corrupt entry is recorded and
            // nothing more is written: the rest of the pass only checks, so that the refusal names
            // every corrupt entry, not just the first.
            primary = new DurableFile.Writer(basePath + ".tmp", Format.HeaderSize); // exclusive: throws if it exists
            created.Add(basePath + ".tmp");
            using var scratch = new DecodeScratch();
            var failures = new List<(string Path, string Error)>();
            // Shared (deduplicated) blobs, spec sect. 4 (HBA-0052): an unencrypted blob copied unchanged
            // is checked and written once; every later record on the same source blob (same offset,
            // size, flags, raw_size and hash) points at that one copy. Maps a source blob's offset to the
            // entry that wrote it, sized up front (no rehash; HBA-0064); a hit is a share only when the
            // whole SharedBlobKey agrees, else the record is an ordinary entry.
            var shared = new Dictionary<ulong, int>(copyCount);
            ulong cursor = Format.FirstDataOffset;
            ulong volStart = Format.FirstDataOffset;
            double doneWeight = 0;
            for (int i = 0; i < count; i++)
            {
                var e = _entries[i];
                if (e.Type == EntryType.Whiteout)
                {
                    // Spec sect. 5: no blob, so nothing is read, encrypted or placed; the record's content
                    // fields are all zero (the nonce too) and its hash is that of empty input.
                    nonces[i] = new byte[Format.AeadNonceSize];
                    hashes[i] = e.ContentHash;
                    doneWeight += weights[i];
                    continue;
                }
                var blob = e.Blob;
                ArraySegment<byte> stored = default;
                bool shareable = kinds[i] == SaveKind.Copy && (blob!.Flags & Format.EntryFlagEncrypted) == 0;
                bool reuse = false;
                int first = 0;
                if (shareable && shared.TryGetValue(blob!.Offset, out first))
                {
                    // A record that differs from the one at this offset is an ordinary entry.
                    reuse = new SharedBlobKey(_entries[first].Blob!) == new SharedBlobKey(blob);
                    shareable = reuse;
                }
                if (reuse)
                {
                    // Already checked and written (or checked, once the save is refused): one copy.
                    dataOffsets[i] = dataOffsets[first];
                    storedSizes[i] = storedSizes[first];
                    flags[i] = blob!.Flags;
                    nonces[i] = blob.Nonce;
                    rawSizes[i] = blob.Raw;
                    hashes[i] = blob.Hash;
                    doneWeight += weights[i];
                    if (totalWeight > 0) progress?.Report(doneWeight / totalWeight * (1 - ProgressTail));
                    continue;
                }
                try
                {
                    long t;
                    if (failures.Count > 0)
                    {
                        // The save is already refused: check what is left of the entries on disk.
                        if (kinds[i] != SaveKind.Encode || (blob is { Volumes.IsDisposed: false } && !e.IsMaterialized))
                        {
                            t = Profile.Start();
                            Payload.Decode(blob!, e.Path, scratch);
                            Profile.Stop(Profile.Phase.Verify, t, (long)blob!.Stored);
                            if (shareable) shared.TryAdd(blob.Offset, i);
                        }
                    }
                    else if (kinds[i] == SaveKind.Encode)
                    {
                        t = Profile.Start();
                        byte[] encoded;
                        (encoded, flags[i], nonces[i], rawSizes[i], hashes[i]) =
                            preEncoded?[i] ?? EncodeEntry(e, encrypting, keyArr, compressionLevel);
                        if (preEncoded != null) preEncoded[i] = null; // held only until written
                        stored = encoded;
                        Profile.Stop(Profile.Phase.Encode, t, (long)rawSizes[i]);
                    }
                    else
                    {
                        var source = blob!; // Copy and Recrypt are planned only for an entry with a blob
                        t = Profile.Start();
                        stored = Payload.ReadStored(source, e.Path, scratch);
                        Profile.Stop(Profile.Phase.Read, t, stored.Count);

                        t = Profile.Start();
                        Payload.DecodeStored(source, e.Path, stored, scratch, out ArraySegment<byte> inner);
                        Profile.Stop(Profile.Phase.Verify, t, stored.Count);

                        flags[i] = source.Flags;
                        nonces[i] = source.Nonce;
                        rawSizes[i] = source.Raw;
                        hashes[i] = source.Hash;
                        if (kinds[i] == SaveKind.Recrypt)
                        {
                            t = Profile.Start();
                            (stored, flags[i], nonces[i]) = ResealEntry(e, source, inner, encrypting, keyArr);
                            Profile.Stop(Profile.Phase.Encode, t, stored.Count);
                        }
                    }
                }
                catch (InvalidDataException ex) when (blob != null)
                {
                    // The entry on disk does not decode or does not match its content hash.
                    failures.Add((e.Path, ex.Message));
                }
                doneWeight += weights[i];
                if (failures.Count > 0)
                {
                    if (totalWeight > 0) progress?.Report(doneWeight / totalWeight * (1 - ProgressTail));
                    continue;
                }
                storedSizes[i] = (ulong)stored.Count;

                bool firstInVol = cursor == volStart;
                ulong cap = (ulong)(ends.Count == 0 ? primaryDataCap : partMaxBytes);
                // The blob's padded end is what the volume holds, so only a single blob larger than
                // the cap can make a volume exceed it.
                if (!firstInVol && AlignUp(cursor + storedSizes[i], Format.DataAlignment) - volStart > cap)
                {
                    if (ends.Count >= ushort.MaxValue)
                    {
                        // CheckSidecarCount refused such a layout before anything was written; this is
                        // reached only if its pass stopped at a corrupt entry and the save is refused anyway.
                        throw new InvalidOperationException(SidecarCountRefusal(partMaxBytes, "more than 65535"));
                    }
                    sidecar?.Commit(default); // complete, flushed and read back before the next one starts
                    sidecar?.Dispose();
                    ends.Add(cursor);
                    volStart = cursor;
                    string name = basePath + "p" + ends.Count;
                    // Registered for cleanup BEFORE it is written, so a write that fails part-way
                    // does not leave its ".tmp" behind.
                    swaps.Add((name, name + ".tmp"));
                    sidecar = new DurableFile.Writer(name + ".tmp", 0);
                    created.Add(name + ".tmp");
                    written.Add(name);
                }
                var volume = sidecar ?? primary;
                // Volume 0 sits behind the header in the primary; a sidecar's data starts at its offset 0.
                ulong volBase = sidecar == null ? Format.FirstDataOffset : 0;

                dataOffsets[i] = cursor;
                if (shareable) shared.TryAdd(blob!.Offset, i);
                volume.Write(stored);
                cursor = AlignUp(cursor + storedSizes[i], Format.DataAlignment);
                volume.PadUntil((long)(cursor - volStart + volBase));

                if (totalWeight > 0) progress?.Report(doneWeight / totalWeight * (1 - ProgressTail));
            }
            if (failures.Count > 0)
            {
                // Nothing was swapped: the catch below removes every ".tmp" and the files stay as they were.
                failures.Sort((a, b) => string.CompareOrdinal(a.Path, b.Path));
                throw new CorruptEntriesException($"save of {basePath} refused", failures);
            }
            sidecar?.Commit(default);
            sidecar?.Dispose();
            sidecar = null;
            ends.Add(cursor);

            ulong dataUsed = cursor - Format.FirstDataOffset;
            int sidecarCount = ends.Count - 1;
            ulong primaryDataEnd = ends[0];

            byte[] partsTable = Array.Empty<byte>();
            if (sidecarCount > 0)
            {
                var pw = new ByteWriter();
                pw.PutU16(1); // parts table version
                pw.PutU16((ushort)sidecarCount);
                pw.PutU32((uint)Math.Min(partMaxBytes, (long)uint.MaxValue));
                for (int v = 1; v <= sidecarCount; v++)
                {
                    pw.PutU64(ends[v] - ends[v - 1]);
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
            footerAbs = partsAbs + partsLen;

            // The hashed range: trailer sections, then the parts table. It is streamed to the primary
            // and hashed on the way, the index and hash table through one reused chunk, so a save holds
            // no copy of the whole trailer (HBA-0064).
            ulong trailerOffset = dictStored != 0 ? dictAbs : metaAbs;
            if (primary.Length != (long)trailerOffset)
            {
                throw new InvalidOperationException("internal trailer layout mismatch");
            }
            var trailerHash = new System.IO.Hashing.XxHash128();
            static void Emit(DurableFile.Writer to, System.IO.Hashing.XxHash128 hash, ReadOnlySpan<byte> bytes)
            {
                to.Write(bytes);
                hash.Append(bytes);
            }
            const int ChunkBytes = 1 << 16;
            var trailer = new ByteWriter(ChunkBytes + Format.EntryRecordSize);
            static void EmitChunk(DurableFile.Writer to, System.IO.Hashing.XxHash128 hash, ByteWriter chunk, bool force)
            {
                if (chunk.Length < ChunkBytes && !force) return;
                Emit(to, hash, chunk.AsSpan());
                chunk.Clear();
            }
            Emit(primary, trailerHash, dictSection);
            Emit(primary, trailerHash, metaW.AsSpan());
            Emit(primary, trailerHash, pathW.AsSpan());
            for (int i = 0; i < count; i++)
            {
                var e = _entries[i];
                EmitChunk(primary, trailerHash, trailer, false);
                trailer.PutBytes(hashes[i]);
                trailer.PutU64(nameHashes[i]);
                trailer.PutU64(dataOffsets[i]); // LOGICAL offset, spanning volumes
                trailer.PutU64(storedSizes[i]);
                trailer.PutU64(rawSizes[i]);
                trailer.PutU32(pathOff[i]);
                trailer.PutU16(pathLen[i]);
                trailer.PutU16((ushort)e.Type);
                trailer.PutU16(flags[i]);
                trailer.PutU32(metaOff[i]);
                trailer.PutU32(metaSz[i]);
                trailer.PutBytes(nonces[i]);
                trailer.PutU16(0);
            }

            var table = new uint[slots];
            Array.Fill(table, EmptySlot);
            for (int i = 0; i < count; i++)
            {
                uint slot = (uint)nameHashes[i] & (slots - 1);
                while (table[slot] != EmptySlot) slot = (slot + 1) & (slots - 1);
                table[slot] = (uint)i;
            }
            foreach (uint slot in table)
            {
                EmitChunk(primary, trailerHash, trailer, false);
                trailer.PutU32(slot);
            }
            EmitChunk(primary, trailerHash, trailer, true);
            Emit(primary, trailerHash, partsTable);

            if ((ulong)primary.Length != footerAbs)
            {
                throw new InvalidOperationException("internal trailer layout mismatch");
            }
            var footer = new ByteWriter(Format.FooterSize);
            footer.PutU64(trailerOffset);
            footer.PutBytes(Hashing.Canonical(trailerHash.GetCurrentHashAsUInt128()));
            footer.PutU32((uint)partsLen); // footer reserved := parts-table length (0 => single file)
            footer.PutBytes(Format.Magic);
            primary.Write(footer.AsSpan());

            var header = new ByteWriter();
            header.PutBytes(Format.Magic);
            // Spec sect. 5: 1 when a whiteout is held, else 0, so archives without one stay readable by older readers.
            header.PutU16(_entries.Any(e => e.Type == EntryType.Whiteout) ? Format.VersionMinorWhiteout : Format.VersionMinor);
            ushort headerFlags = 0;
            if (dictStored != 0) headerFlags |= Format.HeaderFlagHasDictionary;
            if (encrypting) headerFlags |= Format.HeaderFlagAnyEncrypted;
            header.PutU16(headerFlags);
            header.PutBytes(_uuid);
            header.PutU32((uint)Encryption);
            header.PutU32((uint)KdfAlgo.None);
            header.PutU64(Format.FirstDataOffset);
            header.PutU64(dataUsed);
            header.PutU64(dictStored != 0 ? dictAbs : 0);
            header.PutU64(dictStored);
            header.PutU64(metaAbs);
            header.PutU64((ulong)metaW.Length);
            header.PutU64(pathAbs);
            header.PutU64((ulong)pathW.Length);
            header.PutU64(indexAbs);
            header.PutU64(indexSize);
            header.PutU64(hashtableAbs);
            header.PutU32((uint)count);
            header.PutU32(slots);
            if (header.Length != Format.HeaderSize) throw new InvalidOperationException("internal header size mismatch");
            primary.Commit(header.ToArray());
            primary.Dispose();
            primary = null;
            progress?.Report(1.0);

            // Every blob was checked and copied, or encoded, above, so the files this archive was opened from
            // may be the ones replaced here. Its own handles share delete, which the replacing rename
            // needs; only on a file system without that rename (DurableFile.Swap's MoveFileEx
            // fallback) do they block it, and then they are let go and the swap tried once more.
            foreach (var (final, tmp) in swaps)
            {
                long t = Profile.Start();
                try
                {
                    DurableFile.Swap(tmp, final);
                }
                catch (IOException) when (_source != null && _source.Release())
                {
                    DurableFile.Swap(tmp, final);
                }
                Profile.Stop(Profile.Phase.Swap, t, 0);
                swapped++;
            }
        }
        catch (Exception ex)
        {
            primary?.Dispose();
            sidecar?.Dispose();
            if (swapped == 0)
            {
                foreach (string tmp in created) // never a ".tmp" this save did not create (spec sect. 8)
                {
                    try { File.Delete(tmp); } catch { /* best effort; a leftover .tmp is inert */ }
                }
                throw;
            }

            // Mid-sequence: keep the remaining ".tmp" files and say which finals still wait for one.
            var waiting = swaps.Skip(swapped).Where(s => File.Exists(s.Tmp))
                .Select(s => $"{s.Final} (complete new contents in {s.Tmp})");
            throw new IOException(
                $"save of {basePath} failed after {swapped} of {swaps.Count} files were swapped, so the set on disk mixes old and new volumes " +
                $"({ex.Message}). The remaining new volumes were kept: finish-save (Archive.FinishSave) completes the new set after " +
                $"checking them, as does renaming each .tmp over its final name. Still waiting: {string.Join("; ", waiting)}",
                ex);
        }
        int volumeCount = ends.Count;
        _spanned = volumeCount > 1;


        // The new files hold every entry now, so every entry is pointed at its blob there (an entry
        // added or edited in memory too: it keeps its resident payload, and the next save copies its
        // blob) and the old files are let go (before the sweep below, which may delete some). This
        // holds for an archive created in memory as well (spec sect. 8, HBA-0046): from its first
        // save on it reads from, and holds handles to, the files it wrote, until Dispose.
        {
            var paths = written.ToArray();
            var fileLengths = new long[volumeCount];
            var starts = new long[volumeCount];
            var bases = new long[volumeCount];
            var lens = new long[volumeCount];
            fileLengths[0] = (long)footerAbs + Format.FooterSize;
            starts[0] = bases[0] = (long)Format.FirstDataOffset;
            lens[0] = (long)(ends[0] - Format.FirstDataOffset);
            for (int v = 1; v < volumeCount; v++)
            {
                starts[v] = (long)ends[v - 1];
                lens[v] = fileLengths[v] = (long)(ends[v] - ends[v - 1]);
            }
            var handles = new SafeFileHandle?[volumeCount];
            for (int v = 0; v < volumeCount; v++)
            {
                try { handles[v] = VolumeSet.OpenRead(paths[v]); } catch (IOException) { /* opened on first read instead */ }
            }
            var saved = new VolumeSet(paths, fileLengths, starts, bases, lens, handles);
            for (int i = 0; i < count; i++)
            {
                var e = _entries[i];
                if (e.Type == EntryType.Whiteout) continue; // no blob to point at
                var rebound = new Blob
                {
                    Volumes = saved, Offset = dataOffsets[i], Stored = storedSizes[i], Raw = rawSizes[i],
                    Flags = flags[i], Nonce = nonces[i], Hash = hashes[i], StoredPath = e.Path,
                    Dictionary = (flags[i] & Format.EntryFlagDict) != 0 ? _dictionary : null,
                    Key = encrypting ? keyArr : null, Spanned = _spanned,
                };
                e.Rebind(rebound);
                e.StoredSize = storedSizes[i];
                e.OnDiskFlags = flags[i];
            }
            _source?.Dispose();
            _source = saved;
            _sourceKey = keyArr;
        }

        // Sweep away any sidecars left by a previous, larger split of this archive, plus any ".tmp"
        // siblings of it orphaned by an earlier save that was killed or failed after its first swap
        // (the failure path keeps those on purpose). This save's own ".tmp" files are already
        // swapped away, so what is found here belongs to no set.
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

    private static InvalidDataException HeaderBad(string check) =>
        new($"corrupt archive: the header is inconsistent with the footer ({check})");

    // A header section [offset, offset + size) must lie wholly inside the trailer range
    // [start, end). Written so offset + size is never computed (no ulong overflow).
    private static void CheckSection(string name, ulong offset, ulong size, ulong start, ulong end)
    {
        if (offset < start || offset > end || size > end - offset)
        {
            throw HeaderBad($"{name} section [{offset}, +{size}) lies outside the trailer range [{start}, {end})");
        }
    }

    // Opens an archive by reading only its header, footer and trailer (dictionary, meta, path blob,
    // index, parts table); no payload is read here. Each entry reads, decodes and hash-checks its
    // own blob on first Raw access (or through Verify), from handles to the archive's files that
    // the returned archive holds until Dispose.
    //
    // A spanned save swaps its volumes one at a time (spec sect. 8, "Concurrency"), so an open that
    // races one can see old and new volumes. Once every volume is open, each name is checked to still
    // hold the file opened; that, a missing sidecar or one of the wrong length is retried (up to
    // OpenAttempts tries, OpenRetryDelayMs apart: a save in progress settles in milliseconds). What
    // persists fails with its own message. A read never proceeds on a mixed set.
    public static Archive Open(string path, ReadOnlySpan<byte> key = default) =>
        Open(path, key, k => SidecarPath(path, k), OpenAttempts);

    private const int OpenAttempts = 5;
    private const int OpenRetryDelayMs = 50;

    // An open that saw the set change under it; Inner is what to report if retrying does not help.
    private sealed class SetChangedException(InvalidDataException inner) : Exception(inner.Message, inner)
    {
        public InvalidDataException Inner { get; } = inner;
    }

    // Opens the set whose primary is the file at primaryPath and whose sidecar K (1-based) is the file
    // sidecarPath(K), trying up to attempts times while the set changes under it. Open passes the set's
    // own names; FinishSave passes a candidate set (one attempt: the candidates are not being saved).
    private static Archive Open(string primaryPath, ReadOnlySpan<byte> key, Func<int, string> sidecarPath, int attempts = 1)
    {
        for (int attempt = 1; ; attempt++)
        {
            var handles = new List<SafeFileHandle>();
            try
            {
                return OpenFrom(primaryPath, key, handles, sidecarPath);
            }
            catch (SetChangedException changed)
            {
                foreach (var handle in handles) handle.Dispose();
                if (attempt >= attempts) throw changed.Inner;
            }
            catch
            {
                foreach (var handle in handles) handle.Dispose();
                throw;
            }
            Thread.Sleep(OpenRetryDelayMs);
        }
    }

    private static string SidecarPath(string primaryPath, int k) => primaryPath + "p" + k;

    private static Archive OpenFrom(string path, ReadOnlySpan<byte> key, List<SafeFileHandle> handles,
        Func<int, string> sidecarPath)
    {
        SafeFileHandle primary = VolumeSet.OpenRead(path);
        handles.Add(primary);
        long fileLength = RandomAccess.GetLength(primary);
        if (fileLength < Format.HeaderSize + Format.FooterSize)
        {
            throw new InvalidDataException("file too small to be an archive");
        }
        var head = new byte[Format.HeaderSize];
        var foot = new byte[Format.FooterSize];
        VolumeSet.ReadExactly(primary, head, 0, path);
        VolumeSet.ReadExactly(primary, foot, fileLength - Format.FooterSize, path);

        var r = new ByteReader(head);
        foreach (byte expected in Format.Magic)
        {
            if (r.U8() != expected) throw new InvalidDataException("bad magic (not an HBA1 archive)");
        }
        ushort version = r.U16();
        if (version > Format.MaxVersionMinor)
        {
            throw new InvalidDataException($"archive minor version {version} is newer than supported {Format.MaxVersionMinor}");
        }
        ushort headerFlags = r.U16();

        var arc = new Archive();
        arc._uuid = r.Bytes(16).ToArray();
        uint encryptionAlgo = r.U32();
        uint kdfAlgo = r.U32();
        // Spec sect. 10: only the algorithms this version reads (chacha20-poly1305 is reserved), and
        // no header flag this version does not define. Checked before the key is looked at.
        if (encryptionAlgo > (uint)EncryptionAlgo.Aes256Gcm)
        {
            throw new InvalidDataException($"corrupt archive: unsupported encryption_algo {encryptionAlgo}");
        }
        if (kdfAlgo != (uint)KdfAlgo.None)
        {
            throw new InvalidDataException($"corrupt archive: unsupported kdf_algo {kdfAlgo}");
        }
        if ((headerFlags & ~(Format.HeaderFlagHasDictionary | Format.HeaderFlagAnyEncrypted)) != 0)
        {
            throw new InvalidDataException($"corrupt archive: header_flags 0x{headerFlags:x4} sets a reserved bit (bits 2-15 must be 0)");
        }
        arc.Encryption = (EncryptionAlgo)encryptionAlgo;
        ulong dataOffset = r.U64();
        ulong dataUsed = r.U64();
        ulong dictOffset = r.U64();
        ulong dictSize = r.U64();
        ulong metaAbs = r.U64();
        ulong metaSize = r.U64();
        ulong pathAbs = r.U64();
        ulong pathSize = r.U64();
        ulong indexAbs = r.U64();
        ulong indexSize = r.U64();
        ulong hashtableOffset = r.U64();
        uint entryCount = r.U32();
        uint slots = r.U32();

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
        var footer = new ByteReader(foot);
        ulong trailerOffset = footer.U64();
        byte[] storedTrailerHash = footer.Bytes(16).ToArray();
        uint spannedLen = footer.U32(); // 0 = single file; else the spanned parts-table byte length
        foreach (byte expected in Format.Magic)
        {
            if (footer.U8() != expected) throw new InvalidDataException("bad footer magic (truncated or corrupt)");
        }

        // Header validation (spec sect. 10): the header is not covered by trailer_hash, so it is
        // checked against the footer here, before any trailer section is located or read.
        if (dataOffset < Format.FirstDataOffset)
        {
            throw HeaderBad($"data_offset {dataOffset} is below {Format.FirstDataOffset}");
        }
        ulong footerStart = (ulong)(fileLength - Format.FooterSize);
        if ((ulong)spannedLen > footerStart || trailerOffset > footerStart - spannedLen)
        {
            throw HeaderBad($"trailer_offset {trailerOffset} lies outside the file (footer at {footerStart}, parts_len {spannedLen})");
        }
        ulong trailerEnd = footerStart - spannedLen; // the trailer range is [trailerOffset, trailerEnd)
        if (trailerOffset < dataOffset)
        {
            throw HeaderBad($"trailer_offset {trailerOffset} is below data_offset {dataOffset}");
        }
        if (spannedLen == 0 && (dataUsed > ulong.MaxValue - dataOffset || dataOffset + dataUsed != trailerOffset))
        {
            throw HeaderBad($"data_offset + data_used ({dataOffset} + {dataUsed}) does not equal trailer_offset {trailerOffset}");
        }
        if (indexSize != (ulong)entryCount * Format.EntryRecordSize)
        {
            throw HeaderBad($"index_size {indexSize} is not entry_count {entryCount} * {Format.EntryRecordSize}");
        }
        if (slots == 0 || (slots & (slots - 1)) != 0 || slots <= entryCount)
        {
            throw HeaderBad($"hashtable_slots {slots} is not a power of two greater than entry_count {entryCount}");
        }
        bool hasDictionary = (headerFlags & Format.HeaderFlagHasDictionary) != 0;
        if ((dictSize > 0) != hasDictionary)
        {
            throw HeaderBad($"dict_size {dictSize} disagrees with header_flags has_dictionary ({(hasDictionary ? "set" : "clear")})");
        }
        if (dictSize == 0 && dictOffset != 0)
        {
            throw HeaderBad($"dict_offset {dictOffset} is non-zero but dict_size is 0");
        }
        ulong hashtableSize = (ulong)slots * 4;
        if (dictSize > 0) CheckSection("dictionary", dictOffset, dictSize, trailerOffset, trailerEnd);
        CheckSection("meta", metaAbs, metaSize, trailerOffset, trailerEnd);
        CheckSection("path blob", pathAbs, pathSize, trailerOffset, trailerEnd);
        CheckSection("index", indexAbs, indexSize, trailerOffset, trailerEnd);
        CheckSection("hash table", hashtableOffset, hashtableSize, trailerOffset, trailerEnd);

        // The sections with size > 0 must tile the trailer range exactly (in any order): the
        // first starts at trailer_offset, each starts where the previous ends, the last ends at
        // the end of the range. Every section is already inside the range, so offset + size
        // cannot overflow here. This rejects a damaged offset or size that still points inside.
        var tiles = new List<(string Name, ulong Offset, ulong Size)>(5);
        if (dictSize > 0) tiles.Add(("dictionary", dictOffset, dictSize));
        if (metaSize > 0) tiles.Add(("meta", metaAbs, metaSize));
        if (pathSize > 0) tiles.Add(("path blob", pathAbs, pathSize));
        if (indexSize > 0) tiles.Add(("index", indexAbs, indexSize));
        tiles.Add(("hash table", hashtableOffset, hashtableSize)); // slots >= 1, so never empty
        tiles.Sort((a, b) => a.Offset.CompareTo(b.Offset));
        ulong expectStart = trailerOffset;
        foreach (var t in tiles)
        {
            if (t.Offset != expectStart)
            {
                throw HeaderBad($"{t.Name} section starts at {t.Offset} but the previous section ends at {expectStart} (sections must tile the trailer range exactly)");
            }
            expectStart = t.Offset + t.Size;
        }
        if (expectStart != trailerEnd)
        {
            throw HeaderBad($"sections end at {expectStart} but the trailer range ends at {trailerEnd} (sections must tile the trailer range exactly)");
        }

        // Only now is anything sized from the header: the hashed range [trailer_offset, footer) -
        // trailer sections plus the parts table - is read in one piece and checked. Every section
        // was validated inside it above, so each is addressed below relative to trailer_offset.
        ulong hashedLen = footerStart - trailerOffset;
        if (hashedLen > (ulong)Array.MaxLength)
        {
            throw new InvalidDataException($"the archive directory ({hashedLen} bytes) is too large to read");
        }
        var trailer = new byte[hashedLen];
        VolumeSet.ReadExactly(primary, trailer, (long)trailerOffset, path);
        if (!Hashing.HashContent(trailer).AsSpan().SequenceEqual(storedTrailerHash))
        {
            throw new InvalidDataException("trailer hash mismatch (corrupt archive)");
        }
        int Rel(ulong absolute) => (int)(absolute - trailerOffset);

        // Dictionary decode.
        if (dictOffset != 0 && dictSize != 0)
        {
            var dictBytes = trailer.AsSpan(Rel(dictOffset), (int)dictSize);
            if (encrypted)
            {
                if (dictBytes.Length < Format.AeadNonceSize + Format.AeadTagSize)
                {
                    throw new InvalidDataException("dictionary section too small to be encrypted");
                }
                byte[] dnonce = dictBytes.Slice(0, Format.AeadNonceSize).ToArray();
                byte[] ciphertext = dictBytes.Slice(Format.AeadNonceSize).ToArray();
                try
                {
                    arc._dictionary = Codec.AeadDecrypt(keyArr!, dnonce, ciphertext, DictAad);
                }
                catch (InvalidDataException ex) when (ex.InnerException is System.Security.Cryptography.AuthenticationTagMismatchException)
                {
                    // The trailer hash already passed, so the dictionary's bytes are the ones written:
                    // a tag that does not authenticate means the key is not the archive's (HBA-0061).
                    throw new WrongKeyException(path);
                }
                arc._keyProvenAtOpen = true;
            }
            else
            {
                arc._dictionary = dictBytes.ToArray();
            }
        }

        // The data volumes. A single-file archive has one: [data_offset, trailer_offset) of the
        // primary. A spanned archive keeps only its first data volume in the primary .hba; the rest
        // live in sidecar files (path + "p1", "p2", ...) which MUST all be present at the length
        // the parts table records (spec sect. 11). Their payloads are not read here.
        long c0 = (long)(trailerOffset - dataOffset); // primary (volume 0) data byte length
        var volPaths = new List<string> { path };
        var volFileLengths = new List<long> { fileLength };
        var volStarts = new List<long> { (long)dataOffset }; // logical start of the volume
        var volBases = new List<long> { (long)dataOffset };  // physical base within its file
        var volLens = new List<long> { c0 };
        if (spannedLen != 0)
        {
            if (spannedLen < 8)
            {
                throw new InvalidDataException("spanned parts table is out of range (corrupt archive)");
            }
            var pr = new ByteReader(trailer);
            pr.Seek(Rel(trailerEnd)); // the parts table starts where the trailer range ends
            ushort ptVersion = pr.U16();
            if (ptVersion != 1)
            {
                throw new InvalidDataException($"unsupported spanned parts table version {ptVersion}");
            }
            int sidecarCount = pr.U16();
            arc._spanned = true;
            arc._partSizeBytes = pr.U32(); // part_size_bytes: the UI's echo, and the cap Save keeps
            arc._capUnknown = arc._partSizeBytes == 0;
            if (8 + 8L * sidecarCount > spannedLen)
            {
                throw new InvalidDataException("spanned parts table is out of range (corrupt archive)");
            }
            var sidecarLens = new long[sidecarCount];
            for (int k = 0; k < sidecarCount; k++)
            {
                sidecarLens[k] = (long)pr.U64();
            }

            long logical = (long)dataOffset + c0;
            for (int k = 0; k < sidecarCount; k++)
            {
                string sidecar = sidecarPath(k + 1);
                SafeFileHandle part;
                try
                {
                    part = VolumeSet.OpenRead(sidecar);
                }
                catch (FileNotFoundException ex)
                {
                    throw new SetChangedException(new InvalidDataException(
                        $"archive is split but data part '{Path.GetFileName(sidecar)}' is missing - all .hbapN parts must sit alongside the .hba", ex));
                }
                handles.Add(part);
                long partLength = RandomAccess.GetLength(part);
                if (partLength != sidecarLens[k])
                {
                    throw new SetChangedException(new InvalidDataException(
                        $"data part '{Path.GetFileName(sidecar)}' is the wrong size (expected {sidecarLens[k]}, found {partLength}) - the archive is corrupt or incomplete"));
                }
                volPaths.Add(sidecar);
                volFileLengths.Add(partLength);
                volStarts.Add(logical);
                volBases.Add(0);
                volLens.Add(sidecarLens[k]);
                logical += sidecarLens[k];
            }
            if (logical != (long)dataOffset + (long)dataUsed)
            {
                throw new InvalidDataException("spanned data length does not match the header (corrupt or incomplete archive)");
            }

            // Every volume is open: each name must still hold the file opened here, or a save swapped
            // some of them meanwhile and these handles may mix old and new volumes.
            for (int v = 0; v < handles.Count; v++)
            {
                if (!VolumeSet.SameFile(handles[v], volPaths[v]))
                {
                    throw new SetChangedException(new InvalidDataException(
                        $"{Path.GetFileName(volPaths[v])} was replaced while the set was being opened (a save is in progress or was interrupted; reopen the archive)"));
                }
            }
        }
        var volumes = new VolumeSet(volPaths.ToArray(), volFileLengths.ToArray(), volStarts.ToArray(),
            volBases.ToArray(), volLens.ToArray(), handles.ToArray());

        arc._entries.Capacity = (int)entryCount;
        arc._sourceKey = keyArr;
        // The sections were checked above to lie inside the trailer, the index at entry_count * 80 bytes.
        ReadRecords(arc, trailer.AsSpan(Rel(indexAbs), checked((int)indexSize)),
            trailer.AsSpan(Rel(pathAbs), checked((int)pathSize)), trailer.AsSpan(Rel(metaAbs), checked((int)metaSize)),
            entryCount, volumes, keyArr, encrypted, (headerFlags & Format.HeaderFlagAnyEncrypted) != 0, spannedLen != 0, version);
        arc._source = volumes;
        arc.RebuildIndex();
        return arc;
    }

    // Reads the index records in one pass (kept out of OpenFrom so the per-record loop is compiled on
    // its own). Each record is read at its fixed field offsets (spec sect. 5) and checked (spec sect. 10)
    // before anything is read through it, then becomes an Entry with its path, meta, and a Blob naming
    // where its payload lives.
    private static void ReadRecords(Archive arc, ReadOnlySpan<byte> index, ReadOnlySpan<byte> pathBlob,
        ReadOnlySpan<byte> meta, uint entryCount, VolumeSet volumes, byte[]? keyArr, bool encrypted,
        bool headerAnyEncrypted, bool spanned, ushort versionMinor)
    {
        byte[] emptyHash = Hashing.HashContent(ReadOnlySpan<byte>.Empty);
        const ushort knownEntryFlags = Format.EntryFlagZstd | Format.EntryFlagEncrypted | Format.EntryFlagDict | Format.EntryFlagDead;
        ulong pathSize = (ulong)pathBlob.Length, metaSize = (ulong)meta.Length;
        for (uint i = 0; i < entryCount; i++)
        {
            ReadOnlySpan<byte> rec = index.Slice((int)i * Format.EntryRecordSize, Format.EntryRecordSize);
            ushort flags = BinaryPrimitives.ReadUInt16LittleEndian(rec.Slice(56));
            ushort reserved = BinaryPrimitives.ReadUInt16LittleEndian(rec.Slice(78));
            ulong entryOffset = BinaryPrimitives.ReadUInt64LittleEndian(rec.Slice(24));
            ulong stored = BinaryPrimitives.ReadUInt64LittleEndian(rec.Slice(32));
            ulong raw = BinaryPrimitives.ReadUInt64LittleEndian(rec.Slice(40));
            uint pathOff = BinaryPrimitives.ReadUInt32LittleEndian(rec.Slice(48));
            ushort pathLen = BinaryPrimitives.ReadUInt16LittleEndian(rec.Slice(52));
            ushort type = BinaryPrimitives.ReadUInt16LittleEndian(rec.Slice(54));
            uint metaOff = BinaryPrimitives.ReadUInt32LittleEndian(rec.Slice(58));
            uint metaSz = BinaryPrimitives.ReadUInt32LittleEndian(rec.Slice(62));

            if (type > (ushort)EntryType.Whiteout)
            {
                throw new InvalidDataException($"corrupt archive: unsupported entry type {type}");
            }
            if (type == (ushort)EntryType.Whiteout)
            {
                // Spec sect. 5 and 10: every content field of a whiteout is zero, its hash is that of empty input.
                string? bad =
                    versionMinor < Format.VersionMinorWhiteout ? "needs version_minor 1 or higher" :
                    entryOffset != 0 ? "data_offset is not 0" :
                    stored != 0 ? "stored_size is not 0" :
                    raw != 0 ? "raw_size is not 0" :
                    flags != 0 ? "entry_flags is not 0" :
                    metaOff != 0 || metaSz != 0 ? "meta_offset and meta_size are not 0" :
                    rec.Slice(66, Format.AeadNonceSize).IndexOfAnyExcept((byte)0) >= 0 ? "nonce is not all zero" :
                    !rec.Slice(0, 16).SequenceEqual(emptyHash) ? "content_hash is not the hash of empty input" : null;
                if (bad != null) throw new InvalidDataException($"corrupt archive: entry {i}: whiteout record {bad}");
            }
            if ((flags & ~knownEntryFlags) != 0 || reserved != 0)
            {
                throw new InvalidDataException(
                    $"corrupt archive: entry {i}: entry_flags 0x{flags:x4} or reserved 0x{reserved:x4} sets a reserved bit");
            }
            if ((flags & Format.EntryFlagEncrypted) != 0 && (!encrypted || !headerAnyEncrypted))
            {
                throw new InvalidDataException(
                    $"corrupt archive: entry {i} is flagged encrypted but the header says " +
                    (!encrypted ? "encryption_algo 0" : "no entry is encrypted (header_flags bit1 clear)"));
            }
            // A blob stored without zstd is the raw bytes, plus the AEAD tag when encrypted.
            if ((flags & Format.EntryFlagZstd) == 0 &&
                stored != raw + ((flags & Format.EntryFlagEncrypted) != 0 ? (ulong)Format.AeadTagSize : 0))
            {
                throw new InvalidDataException(
                    $"corrupt archive: entry {i}: stored_size {stored} does not match raw_size {raw} for a blob stored without zstd");
            }
            if ((ulong)pathOff + pathLen > pathSize)
            {
                throw new InvalidDataException($"corrupt archive: entry {i}: path [{pathOff}, +{pathLen}) lies outside the path blob ({pathSize} bytes)");
            }
            if (metaSz == 0 ? metaOff != 0 : (ulong)metaOff + metaSz > metaSize)
            {
                throw new InvalidDataException($"corrupt archive: entry {i}: meta [{metaOff}, +{metaSz}) lies outside the meta region ({metaSize} bytes)");
            }

            // The path is checked on its stored bytes (spec sect. 6) before a string is made of it.
            var pathBytes = pathBlob.Slice((int)pathOff, pathLen);
            if (EntryPath.Problem(pathBytes) is { } pathProblem)
            {
                throw new InvalidDataException(
                    $"corrupt archive: invalid entry path '{EntryPath.Printable(Encoding.UTF8.GetString(pathBytes))}': {pathProblem}");
            }
            byte[] hash = rec.Slice(0, 16).ToArray(); // name_hash (16..24) is rebuilt, not read
            var e = new Entry
            {
                Path = Encoding.UTF8.GetString(pathBytes),
                Type = (EntryType)type,
                ContentHash = hash,
                StoredSize = stored,
                OnDiskFlags = flags,
                // What a save does if it has to encode the entry again; until then its blob is copied
                // as stored, compressed or not (spec sect. 8).
                Compress = (EntryType)type != EntryType.Audio,
            };

            if (e.Type == EntryType.Whiteout)
            {
                e.Compress = false;
                arc._entries.Add(e); // no blob: there is nothing on disk to read or verify
                continue;
            }

            if (metaSz > 0 && e.Type != EntryType.Data)
            {
                var metaReader = new ByteReader(meta);
                metaReader.Seek((int)metaOff);
                ParseMeta(ref metaReader, e);
            }

            var blob = new Blob
            {
                Volumes = volumes, Offset = entryOffset, Stored = stored, Raw = raw, Flags = flags,
                Nonce = rec.Slice(66, Format.AeadNonceSize).ToArray(), Hash = hash, StoredPath = e.Path,
                Dictionary = (flags & Format.EntryFlagDict) != 0 ? arc._dictionary : null,
                Key = keyArr, Spanned = spanned,
            };
            e.SetBlob(blob, raw);

            arc._entries.Add(e);
        }
    }

    // Re-reads every entry that lives on disk through the whole read pipeline (range check, AEAD
    // tag, zstd frame, content hash; spec sect. 4) and returns one failure per bad entry, sorted by
    // path, so a scan reports every bad entry rather than stopping at the first. Entries are read one
    // at a time, in data order, into buffers reused across entries: memory stays at the largest
    // entry, and nothing is kept on the entries. Entries added or edited in memory since the open (or
    // the last save) have nothing on disk and are skipped.
    public IReadOnlyList<(string Path, string Error)> Verify()
    {
        var failures = new List<(string Path, string Error)>();
        using var scratch = new DecodeScratch();
        foreach (var e in _entries.Where(e => e.Blob != null).OrderBy(e => e.Blob!.Offset))
        {
            try
            {
                Payload.Decode(e.Blob!, e.Path, scratch);
            }
            catch (Exception ex)
            {
                failures.Add((e.Path, ex.Message));
            }
        }
        failures.Sort((a, b) => string.CompareOrdinal(a.Path, b.Path));
        return failures;
    }

    private const int KeyProbeCount = 3;

    // Checks that the key the archive was opened with is the one it was written with (HBA-0054), which
    // Open alone proves only when there is an encrypted dictionary to authenticate. It trial-decrypts
    // the stored blobs of up to KeyProbeCount of the smallest encrypted entries on disk (by stored_size,
    // ties by path, ordinal): the AEAD layer only, with no decompress and no content hash.
    // - Every probe fails AEAD authentication: throws WrongKeyException ("wrong key for <archive>").
    // - At least one probe authenticates: returns. Another entry failing later is still an entry-level
    //   error (wrong key or tampered), as before.
    // - No probe authenticates and one failed for another reason (a bad range, a blob too short for a
    //   tag, a short read): that entry's InvalidDataException is thrown, since it says nothing of the key.
    // - Unencrypted archive, no encrypted entry on disk, or an encrypted dictionary that Open already
    //   authenticated: returns at once, reading nothing.
    // What is encrypted is decided from each entry's blob, the record as opened or last saved, never
    // from the settable Encryption property, so setting it before the call cannot skip the check.
    // Read-only: nothing is decoded onto the entries or cached, so it may run alongside readers (Raw).
    public void VerifyKey()
    {
        if (_keyProvenAtOpen) return;
        var probes = new List<(Entry Entry, Blob Blob)>();
        foreach (var e in _entries)
        {
            var blob = e.Blob; // one read: a save may rebind it on another thread
            if (blob is { Key: not null } && (blob.Flags & Format.EntryFlagEncrypted) != 0) probes.Add((e, blob));
        }
        if (probes.Count == 0) return;
        probes.Sort((a, b) =>
        {
            int bySize = a.Blob.Stored.CompareTo(b.Blob.Stored);
            return bySize != 0 ? bySize : string.CompareOrdinal(a.Entry.Path, b.Entry.Path);
        });

        using var scratch = new DecodeScratch();
        InvalidDataException? other = null;
        for (int i = 0; i < Math.Min(KeyProbeCount, probes.Count); i++)
        {
            var (e, blob) = probes[i];
            try
            {
                try
                {
                    Payload.Authenticate(blob, e.Path, scratch);
                }
                catch (ObjectDisposedException) when (e.Blob is { } rebound && !ReferenceEquals(rebound, blob))
                {
                    // A save rebound this entry to its new file and closed the old one mid-read (as Entry.Raw).
                    Payload.Authenticate(rebound, e.Path, scratch);
                }
                return; // one entry authenticates under this key
            }
            catch (InvalidDataException ex) when (ex.InnerException is System.Security.Cryptography.AuthenticationTagMismatchException)
            {
                // The tag does not authenticate: a wrong key, or this one entry tampered.
            }
            catch (InvalidDataException ex)
            {
                other ??= new InvalidDataException($"key check could not read '{e.Path}': {ex.Message}", ex);
            }
        }
        if (other != null) throw other;
        throw new WrongKeyException(_source?.PrimaryPath ?? "<unsaved archive>");
    }

    // Closes the archive's file handles. Entries already resident keep their bytes; reading a
    // payload that is not resident afterwards throws ObjectDisposedException. Saving still works
    // for entries that are resident or added in memory (they are encoded again: there is no file
    // left to copy their blobs from).
    public void Dispose()
    {
        _source?.Dispose();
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
