using System.Buffers.Binary;
using Hba.Core;

// Open-time validation (spec sect. 10, HBA-0018, HBA-0021, HBA-0061): every header and record rule has its
// own case, each asserting a phrase only that rule produces (an earlier check fires first, so a loose
// phrase could pass on the wrong rule). The key checks (VerifyKey, an encrypted dictionary) are here too.

static partial class Tests
{
    static IEnumerable<(string, Action<string>)> OpenRuleTests() => new (string, Action<string>)[]
    {
        ("open_baseline_opens", OpenBaselineOpens),
        ("open_header_rules", OpenHeaderRules),
        ("open_header_tiling_rules", OpenHeaderTilingRules),
        ("open_footer_and_trailer_rules", OpenFooterAndTrailerRules),
        ("open_record_rules", OpenRecordRules),
        ("open_encrypted_record_rules", OpenEncryptedRecordRules),
        ("open_spanned_table_rules", OpenSpannedTableRules),
        ("open_key_required", OpenKeyRequired),
        ("verify_key_wrong_key", VerifyKeyWrongKey),
        ("open_encrypted_dictionary_wrong_key", OpenEncryptedDictionaryWrongKey),
    };

    // Header field offsets (spec sect. 2).
    const int HVersion = 4, HFlags = 6, HEncAlgo = 24, HKdfAlgo = 28, HDataOffset = 32, HDataUsed = 40, HDictOffset = 48,
        HDictSize = 56, HMetaOffset = 64, HPathOffset = 80, HIndexOffset = 96, HIndexSize = 104, HHashOffset = 112,
        HEntryCount = 120, HSlots = 124;

    // An archive of stored-raw entries (Compress off), so a record's stored_size equals its raw_size.
    static void MakeRaw(string file, params (string Path, string Text)[] files)
    {
        using var arc = new Archive();
        foreach (var (p, t) in files) arc.Add(new Entry { Path = p, Raw = Bytes(t), Compress = false });
        arc.Save(file);
    }

    // Edits the bytes of a file in place, without sealing the trailer hash again. For fields the hash does
    // not cover (the header and the footer), and for deliberate hash mismatches.
    static void Raw(string file, Action<byte[]> patch)
    {
        byte[] b = File.ReadAllBytes(file);
        patch(b);
        File.WriteAllBytes(file, b);
    }

    // Runs act, which must throw T (or a subclass), and returns it.
    static T Catch<T>(Action act) where T : Exception
    {
        try { act(); }
        catch (T ex) { return ex; }
        throw new Exception($"expected {typeof(T).Name}");
    }

    static ushort U16(byte[] b, int at) => BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(at));
    static uint U32(byte[] b, int at) => BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(at));
    static ulong U64(byte[] b, int at) => BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(at));
    static void Put16(byte[] b, int at, int v) => BinaryPrimitives.WriteUInt16LittleEndian(b.AsSpan(at), (ushort)v);
    static void Put32(byte[] b, int at, uint v) => BinaryPrimitives.WriteUInt32LittleEndian(b.AsSpan(at), v);
    static void Put64(byte[] b, int at, ulong v) => BinaryPrimitives.WriteUInt64LittleEndian(b.AsSpan(at), v);

    // Opens f and expects the open to refuse it; the message must carry corrupt archive and the phrase.
    static void OpenRefuses(string f, string phrase, string prefix = "corrupt archive:")
    {
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), prefix);
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), phrase);
    }

    static void OpenBaselineOpens(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        MakeRaw(f, ("abc", "data"));
        using var arc = Archive.Open(f);
        Check(arc.Count == 1 && Text(arc.Find("abc")!.Raw) == "data", "an archive written by Save opens");
    }

    static void OpenHeaderRules(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        void Case(string label, string phrase, Action<byte[]> patch, string prefix = "corrupt archive:")
        {
            MakeRaw(f, ("abc", "data"));
            Raw(f, patch);
            try { OpenRefuses(f, phrase, prefix); }
            catch (Exception ex) { throw new Exception($"{label}: {ex.Message}"); }
        }
        Case("bad magic", "bad magic", b => b[0] = (byte)'X', "");
        Case("encryption_algo 2 (reserved)", "unsupported encryption_algo 2", b => Put32(b, HEncAlgo, 2));
        Case("encryption_algo 9", "unsupported encryption_algo 9", b => Put32(b, HEncAlgo, 9));
        Case("kdf_algo 1", "unsupported kdf_algo 1", b => Put32(b, HKdfAlgo, 1));
        Case("header_flags bit 2", "header_flags 0x0004 sets a reserved bit", b => Put16(b, HFlags, 4));
        Case("header_flags bit 15", "header_flags 0x8000 sets a reserved bit", b => Put16(b, HFlags, 0x8000));
        Case("data_offset below 128", "data_offset 64 is below 128", b => Put64(b, HDataOffset, 64));
        Case("trailer_offset past the file", "lies outside the file", b => Put64(b, b.Length - Format.FooterSize, (ulong)b.Length));
        Case("trailer_offset below data_offset", "is below data_offset", b => Put64(b, b.Length - Format.FooterSize, 100));
        Case("data_used off by one", "does not equal trailer_offset", b => Put64(b, HDataUsed, U64(b, HDataUsed) + 1));
        Case("index_size", "is not entry_count 1 * 80", b => Put64(b, HIndexSize, U64(b, HIndexSize) + 80));
        Case("slots not a power of two", "hashtable_slots 3 is not a power of two", b => Put32(b, HSlots, 3));
        Case("slots not above entry_count", "hashtable_slots 1 is not a power of two greater than entry_count 1", b => Put32(b, HSlots, 1));
        Case("has_dictionary without a dictionary", "dict_size 0 disagrees with header_flags has_dictionary (set)", b => Put16(b, HFlags, 1));
        Case("dict_offset with no dictionary", "dict_offset 16 is non-zero but dict_size is 0", b => Put64(b, HDictOffset, 16));
        Case("dictionary without the flag", "disagrees with header_flags has_dictionary (clear)", b => Put64(b, HDictSize, 8));
        File.WriteAllBytes(f, new byte[100]);
        OpenRefuses(f, "file too small", "");
    }

    static void OpenHeaderTilingRules(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        void Case(string label, string phrase, Action<byte[]> patch)
        {
            MakeRaw(f, ("abc", "data"));
            Raw(f, patch);
            try { OpenRefuses(f, phrase); }
            catch (Exception ex) { throw new Exception($"{label}: {ex.Message}"); }
        }
        // A section that leaves the trailer range, and one that stays inside but leaves a gap.
        Case("index past the trailer", "index section [", b => Put64(b, HIndexOffset, U64(b, HIndexOffset) + 1_000_000));
        Case("path blob past the trailer", "path blob section [", b => Put64(b, HPathOffset, U64(b, HPathOffset) + 1_000_000));
        Case("hash table past the trailer", "hash table section [", b => Put64(b, HHashOffset, U64(b, HHashOffset) + 1_000_000));
        Case("overflowing offset", "lies outside the trailer range", b => Put64(b, HIndexOffset, ulong.MaxValue - 10));
        Case("path blob shifted by one", "path blob section starts at", b => Put64(b, HPathOffset, U64(b, HPathOffset) + 1));
        Case("index shifted into a gap", "index section starts at", b => Put64(b, HIndexOffset, U64(b, HIndexOffset) + 1));
        // A size, not an offset, so the section still lies inside the range but leaves a gap after it.
        Case("path blob shortened", "index section starts at", b => Put64(b, HPathOffset + 8, U64(b, HPathOffset + 8) - 1));
    }

    static void OpenFooterAndTrailerRules(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        MakeRaw(f, ("abc", "data"));
        Raw(f, b => b[^1] ^= 0xFF); // footer magic
        OpenRefuses(f, "bad footer magic", "");
        MakeRaw(f, ("abc", "data"));
        // A byte of the path blob damaged: the header and footer still agree, the trailer hash does not.
        Raw(f, b => b[(int)U64(b, HPathOffset)] ^= 0xFF);
        OpenRefuses(f, "trailer hash mismatch", "corrupt archive");
        MakeRaw(f, ("abc", "data"));
        Raw(f, b => b[(int)U64(b, b.Length - Format.FooterSize + 0) + 3] ^= 0x01); // a byte inside the trailer
        OpenRefuses(f, "trailer hash mismatch", "corrupt archive");
        MakeRaw(f, ("abc", "data"));
        Raw(f, b => b[(int)Format.FirstDataOffset] ^= 0x01); // data region: opens (lazy), the entry fails on read
        using var arc = Archive.Open(f);
        Check(arc.Verify().Count == 1, "a damaged payload opens and fails verify");
    }

    static void OpenRecordRules(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        void Case(string label, string phrase, Action<byte[], int> record, Action<byte[]>? header = null)
        {
            MakeRaw(f, ("abc", "data"));
            Patch(f, record, header);
            try { OpenRefuses(f, phrase); }
            catch (Exception ex) { throw new Exception($"{label}: {ex.Message}"); }
        }
        // Sanity: patching nothing leaves a file that opens.
        MakeRaw(f, ("abc", "data"));
        Patch(f, (_, _) => { });
        Archive.Open(f).Dispose();
        Case("entry_flags bit 4", "entry_flags 0x0010 or reserved 0x0000 sets a reserved bit", (b, i) => Put16(b, i + 56, 0x10));
        Case("entry_flags bit 15", "entry_flags 0x8000", (b, i) => Put16(b, i + 56, 0x8000));
        Case("reserved field", "or reserved 0x0001 sets a reserved bit", (b, i) => Put16(b, i + 78, 1));
        Case("encrypted flag, encryption_algo 0", "entry 0 is flagged encrypted but the header says encryption_algo 0",
            (b, i) => Put16(b, i + 56, 2));
        Case("stored_size above raw_size", "stored_size 99 does not match raw_size 4 for a blob stored without zstd",
            (b, i) => Put64(b, i + 32, 99));
        Case("raw_size above stored_size", "does not match raw_size 5 for a blob stored without zstd", (b, i) => Put64(b, i + 40, 5));
        Case("path_offset outside the blob", "path [100, +3) lies outside the path blob (3 bytes)", (b, i) => Put32(b, i + 48, 100));
        Case("path_length outside the blob", "path [0, +4) lies outside the path blob (3 bytes)", (b, i) => Put16(b, i + 52, 4));
        Case("meta_offset with meta_size 0", "meta [1, +0) lies outside the meta region", (b, i) => Put32(b, i + 58, 1));
        Case("meta_size over an empty region", "meta [0, +4) lies outside the meta region (0 bytes)", (b, i) => Put32(b, i + 62, 4));

        // Record 1 of two: the index in the message names the record.
        MakeRaw(f, ("a", "x"), ("b", "y"));
        Patch(f, (b, i) => Put16(b, i + Format.EntryRecordSize + 56, 0x20));
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "entry 1:");
    }

    static void OpenEncryptedRecordRules(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        byte[] key = new byte[32];
        new Random(11).NextBytes(key);
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "s", Raw = Bytes("secret"), Compress = false });
            arc.Save(f, key);
        }
        using (var ok = Archive.Open(f, key)) Check(Text(ok.Find("s")!.Raw) == "secret", "baseline opens with the key");
        // The encrypted flag needs header_flags bit1; the converse is allowed.
        Patch(f, (_, _) => { }, b => Put16(b, HFlags, U16(b, HFlags) & ~2));
        Throws<InvalidDataException>(() => Archive.Open(f, key).Dispose(),
            "entry 0 is flagged encrypted but the header says no entry is encrypted (header_flags bit1 clear)");

        // Encrypted blob: stored_size = raw_size + 16 when not zstd.
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "s", Raw = Bytes("secret"), Compress = false });
            arc.Save(f, key);
        }
        Patch(f, (b, i) => Put64(b, i + 32, U64(b, i + 32) - 16));
        Throws<InvalidDataException>(() => Archive.Open(f, key).Dispose(), "does not match raw_size 6 for a blob stored without zstd");

        // Header bit1 set with no encrypted record is valid: an unencrypting archive whose flag is raised.
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Save(Path.Combine(dir, "empty.hba"), key);
        }
        Check(Archive.PeekHeader(Path.Combine(dir, "empty.hba")).AnyEntryEncrypted, "an empty encrypting archive sets header bit1");
        using (var empty = Archive.Open(Path.Combine(dir, "empty.hba"), key)) Check(empty.Count == 0, "and opens");
    }

    // A spanned set: six incompressible entries of 40000 bytes at a 70000-byte cap.
    static string MakeSpanned(string dir, string name = "s.hba")
    {
        string f = Path.Combine(dir, name);
        var rng = new Random(21);
        using var arc = new Archive();
        for (int i = 0; i < 6; i++)
        {
            byte[] d = new byte[40000];
            rng.NextBytes(d);
            arc.Add(new Entry { Path = $"d/{i}", Raw = d, Compress = false });
        }
        arc.SaveSplit(f, 70000);
        Check(arc.IsSpanned && arc.VolumeFileLengths.Count > 2, "forged set is spanned with sidecars");
        return f;
    }

    // Offset of the parts table: the footer's parts_len bytes before the footer.
    static int PartsTableAt(byte[] b) => b.Length - Format.FooterSize - (int)U32(b, b.Length - Format.FooterSize + 24);

    static void OpenSpannedTableRules(string dir)
    {
        string f = MakeSpanned(dir);
        Patch(f, (_, _) => { }, b => Put16(b, PartsTableAt(b), 2));
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "unsupported spanned parts table version 2");

        f = MakeSpanned(dir);
        Patch(f, (_, _) => { }, b => Put16(b, PartsTableAt(b) + 2, 60000)); // sidecar_count past the table
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "spanned parts table is out of range");

        f = MakeSpanned(dir);
        File.AppendAllText(f + "p1", "x"); // a sidecar of the wrong length
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "data part 's.hbap1' is the wrong size");

        f = MakeSpanned(dir);
        File.Delete(f + "p1");
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "data part 's.hbap1' is missing");

        f = MakeSpanned(dir);
        using var good = Archive.Open(f);
        Check(good.IsSpanned && good.Verify().Count == 0, "an untouched set opens and verifies");
    }

    static void OpenKeyRequired(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        byte[] key = new byte[32];
        new Random(2).NextBytes(key);
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "s", Raw = Bytes("secret") });
            arc.Save(f, key);
        }
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "a 32-byte key is required");
        Throws<InvalidDataException>(() => Archive.Open(f, new byte[16]).Dispose(), "a 32-byte key is required");
        var hdr = Archive.PeekHeader(f);
        Check(hdr.IsArchive && hdr.Encrypted && hdr.AnyEntryEncrypted && !hdr.HasDictionary, "peek reports an encrypted archive");
    }

    static void VerifyKeyWrongKey(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        byte[] key = new byte[32], wrong = new byte[32];
        new Random(3).NextBytes(key);
        new Random(4).NextBytes(wrong);
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "a", Raw = Bytes("alpha") });
            arc.Add(new Entry { Path = "b", Raw = Bytes("bravo") });
            arc.Save(f, key);
        }
        using (var good = Archive.Open(f, key)) good.VerifyKey();
        using var bad = Archive.Open(f, wrong); // open alone proves nothing without an encrypted dictionary
        var ex = Catch<WrongKeyException>(() => bad.VerifyKey());
        Check(ex.Message == $"wrong key for {f}" && ex.ArchivePath == f, $"message and ArchivePath name the archive: '{ex.Message}'");
        Throws<InvalidDataException>(() => _ = bad.Find("a")!.Raw, "");
        // An unencrypted archive has nothing to probe.
        string plain = Path.Combine(dir, "p.hba");
        MakeRaw(plain, ("x", "y"));
        using var p = Archive.Open(plain);
        p.VerifyKey();
    }

    static void OpenEncryptedDictionaryWrongKey(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        byte[] key = new byte[32], wrong = new byte[32];
        new Random(5).NextBytes(key);
        new Random(6).NextBytes(wrong);
        byte[] dict = Bytes(string.Concat(Enumerable.Repeat("the quick brown fox jumps over the lazy dog; ", 40)));
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.SetDictionary(dict);
            arc.Add(new Entry { Path = "t", Raw = Bytes("the quick brown fox") });
            arc.Save(f, key);
        }
        Check(Archive.PeekHeader(f).HasDictionary, "the archive carries a dictionary");
        var ex = Catch<WrongKeyException>(() => Archive.Open(f, wrong).Dispose());
        Check(ex.ArchivePath == f && ex.Message == $"wrong key for {f}", "Open names the archive");
        using var re = Archive.Open(f, key); // the dictionary authenticated: the key is proven at open
        re.VerifyKey();
        Check(re.Dictionary.Count > 0 && Text(re.Find("t")!.Raw) == "the quick brown fox", "right key reads");
        // A damaged dictionary is a corrupt archive (the trailer hash rules it out first), not a wrong key.
        re.Dispose();
        Raw(f, b => b[(int)U64(b, HDictOffset) + 20] ^= 0xFF);
        Throws<InvalidDataException>(() => Archive.Open(f, key).Dispose(), "trailer hash mismatch (corrupt archive)");
        Throws<InvalidDataException>(() => Archive.Open(f, wrong).Dispose(), "trailer hash mismatch (corrupt archive)");
    }
}
