using Hba.Core;

// Save rules (spec sect. 4, 8, 10, 11): standing .tmp files, a set with no recorded cap, shared blobs, the
// minimum part size, the zstd level range, zstd frames with no declared size, and the sidecar-count limit.

static partial class Tests
{
    static IEnumerable<(string, Action<string>)> SaveRuleTests() => new (string, Action<string>)[]
    {
        ("find_save_temp_files_naming_and_order", FindSaveTempFilesNamingAndOrder),
        ("standing_tmp_other_set_refused", StandingTmpOtherSetRefused),
        ("standing_tmp_gap_and_message_order", StandingTmpGapAndMessageOrder),
        ("standing_tmp_own_set_verifies_first", StandingTmpOwnSetVerifiesFirst),
        ("standing_tmp_own_set_corrupt_refused", StandingTmpOwnSetCorruptRefused),
        ("standing_tmp_own_set_unopenable_refused", StandingTmpOwnSetUnopenableRefused),
        ("cap_zero_refused_until_explicit", CapZeroRefusedUntilExplicit),
        ("resave_keeps_the_recorded_cap", ResaveKeepsTheRecordedCap),
        ("shared_blobs_kept_on_resave", SharedBlobsKeptOnResave),
        ("shared_blobs_kept_when_one_is_replaced", SharedBlobsKeptWhenOneIsReplaced),
        ("min_part_size_formula", MinPartSizeFormula),
        ("part_size_too_small_refused", PartSizeTooSmallRefused),
        ("zstd_level_range", ZstdLevelRange),
        ("zstd_frame_without_declared_size", ZstdFrameWithoutDeclaredSize),
        ("zstd_frame_size_mismatch_rejected", ZstdFrameSizeMismatchRejected),
        ("sidecar_count_over_65535_refused", SidecarCountOver65535Refused),
    };

    static void Touch(string path, string text = "junk") => File.WriteAllText(path, text);

    // Edits a file another handle holds open (an archive opened lazily shares for read, write and delete).
    static void PatchInPlace(string file, Action<byte[]> patch)
    {
        byte[] b;
        using (var read = new FileStream(file, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
        {
            b = new byte[read.Length];
            read.ReadExactly(b);
        }
        patch(b);
        using var write = new FileStream(file, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
        write.Write(b);
    }

    static void FindSaveTempFilesNamingAndOrder(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Check(Archive.FindSaveTempFiles(f).Count == 0, "none standing");
        // In sidecar order, not name order: .tmp first, then p1, p2, p10 (a shorter digit string first), gaps allowed.
        foreach (string n in new[] { "a.hbap10.tmp", "a.hbap2.tmp", "a.hba.tmp", "a.hbap1.tmp", "a.hbap4.tmp", "a.hbap100.tmp" })
        {
            Touch(Path.Combine(dir, n));
        }
        // Not sidecar temp files: no digits, other characters, another set, a final sidecar, another suffix.
        foreach (string n in new[] { "a.hbap.tmp", "a.hbapx.tmp", "a.hbap1x.tmp", "a.hbap-1.tmp", "b.hbap1.tmp", "a.hbap1", "a.hbap1.tmp2",
                     "a.hbap1.tmp.tmp", "xa.hba.tmp", "a.hbap 1.tmp" })
        {
            Touch(Path.Combine(dir, n));
        }
        var found = Archive.FindSaveTempFiles(f);
        string[] want = { "a.hba.tmp", "a.hbap1.tmp", "a.hbap2.tmp", "a.hbap4.tmp", "a.hbap10.tmp", "a.hbap100.tmp" };
        Check(found.SequenceEqual(want.Select(w => Path.Combine(dir, w))), $"found [{string.Join(", ", found.Select(Path.GetFileName))}]");

        // Named from the primary's spelling, whatever case the files have on disk (Windows matches without case).
        if (OperatingSystem.IsWindows())
        {
            string upper = Path.Combine(dir, "A.HBA");
            var up = Archive.FindSaveTempFiles(upper);
            Check(up.Count == want.Length && up[0] == upper + ".tmp" && up[1] == upper + "p1.tmp" && up[^1] == upper + "p100.tmp",
                $"spelled as asked: [{string.Join(", ", up)}]");
        }
        // A folder that is not there holds nothing.
        Check(Archive.FindSaveTempFiles(Path.Combine(dir, "missing", "a.hba")).Count == 0, "missing folder");
    }

    static void StandingTmpOtherSetRefused(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Touch(f + ".tmp");
        using (var fresh = new Archive())
        {
            fresh.Add(new Entry { Path = "x", Raw = Bytes("1") });
            var ex = Catch<IOException>(() => fresh.Save(f));
            Check(ex.Message == $"save of {f} refused: interrupted save files present: {f}.tmp; run finish-save", $"'{ex.Message}'");
            Check(!File.Exists(f), "nothing written");
            Check(File.ReadAllText(f + ".tmp") == "junk", "the .tmp is untouched");
            Throws<IOException>(() => fresh.SaveSplit(f, 100_000), "run finish-save");
        }
        // An archive opened from another file saves to this set as "another set": refused too, even over a good file.
        string g = Path.Combine(dir, "g.hba");
        Make(g, ("a", "1"));
        Make(Path.Combine(dir, "h.hba"), ("b", "2"));
        Touch(g + ".tmp", "g-junk");
        using (var other = Archive.Open(Path.Combine(dir, "h.hba")))
        {
            Throws<IOException>(() => other.Save(g), $"save of {g} refused: interrupted save files present");
        }
        using (var re = Archive.Open(g)) Check(re.Count == 1 && re.Find("a") != null, "the good file stays as it was");
        Check(File.ReadAllText(g + ".tmp") == "g-junk", "and its .tmp");
        // A new in-memory archive over an existing good file is another set as well.
        using (var fresh = new Archive())
        {
            fresh.Add(new Entry { Path = "z", Raw = Bytes("9") });
            Throws<IOException>(() => fresh.Save(g), "run finish-save");
        }
        // Without a standing .tmp the same saves succeed.
        File.Delete(g + ".tmp");
        using (var fresh = new Archive())
        {
            fresh.Add(new Entry { Path = "z", Raw = Bytes("9") });
            fresh.Save(g);
        }
    }

    static void StandingTmpGapAndMessageOrder(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        // Only p4.tmp stands: no p1 to p3, no .tmp of the primary. A listing by name probes would miss it.
        Touch(f + "p4.tmp");
        using (var fresh = new Archive())
        {
            fresh.Add(new Entry { Path = "x", Raw = Bytes("1") });
            Throws<IOException>(() => fresh.Save(f), $"save of {f} refused: interrupted save files present: {f}p4.tmp; run finish-save");
            Check(!File.Exists(f), "nothing written");
        }
        // Every file is named, in sidecar-number order, joined by ", ", and the hint comes last.
        Touch(f + ".tmp");
        Touch(f + "p10.tmp");
        Touch(f + "p1.tmp");
        using (var fresh = new Archive())
        {
            fresh.Add(new Entry { Path = "x", Raw = Bytes("1") });
            var ex = Catch<IOException>(() => fresh.Save(f));
            Check(ex.Message == $"save of {f} refused: interrupted save files present: {f}.tmp, {f}p1.tmp, {f}p4.tmp, {f}p10.tmp; run finish-save",
                $"'{ex.Message}'");
        }
        foreach (string n in new[] { ".tmp", "p1.tmp", "p4.tmp", "p10.tmp" }) Check(File.ReadAllText(f + n) == "junk", $"{n} untouched");
    }

    static void StandingTmpOwnSetVerifiesFirst(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, ("a", new string('x', 3000)), ("b", "bee"));
        using var arc = Archive.Open(f);
        arc.Add(new Entry { Path = "c", Raw = Bytes("sea") });
        // The set on disk verifies, so these are leftovers of a save killed before its first swap: the save goes on.
        Touch(f + ".tmp");
        Touch(f + "p3.tmp"); // past a gap
        arc.Save(f);
        Check(!File.Exists(f + ".tmp"), "the standing .tmp was replaced by the save's own swap");
        using var re = Archive.Open(f);
        Check(re.Count == 3 && re.Verify().Count == 0 && Text(re.Find("c")!.Raw) == "sea", "saved and verifies");
        // The save is not an invitation for a second one over the same leftovers while the set is bad, see the next tests.
    }

    static void StandingTmpOwnSetCorruptRefused(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        MakeRaw(f, ("abc", "payload"), ("def", "other"));
        Raw(f, b => b[(int)Format.FirstDataOffset] ^= 0x01); // damages one entry's payload; Open is lazy
        byte[] before = File.ReadAllBytes(f);
        using var arc = Archive.Open(f);
        arc.Add(new Entry { Path = "ghi", Raw = Bytes("new") });
        Touch(f + ".tmp");
        var ex = Catch<IOException>(() => arc.Save(f));
        string m = ex.Message;
        int refused = m.IndexOf($"save of {f} refused: the current set does not verify (1 entry fails)", StringComparison.Ordinal);
        int line = m.IndexOf("\n  ", StringComparison.Ordinal);
        int hint = m.IndexOf($"\ninterrupted save files present: {f}.tmp; run finish-save", StringComparison.Ordinal);
        Check(refused == 0 && line > refused && hint > line, $"message order (verify failure, entry lines, hint): '{m}'");
        Check(m.Substring(line).Contains("abc: ", StringComparison.Ordinal) || m.Substring(line).Contains("def: ", StringComparison.Ordinal),
            "an entry line names the failing entry");
        Check(File.ReadAllBytes(f).SequenceEqual(before), "the final file is as it was");
        Check(File.ReadAllText(f + ".tmp") == "junk", "the .tmp is untouched");
    }

    static void StandingTmpOwnSetUnopenableRefused(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, ("abc", "payload"));
        using var arc = Archive.Open(f);
        arc.Add(new Entry { Path = "def", Raw = Bytes("new") });
        // The set is damaged after this archive opened it: opened afresh it does not open, which counts as failing.
        PatchInPlace(f, b => b[(int)U64(b, HPathOffset)] ^= 0xFF);
        Touch(f + ".tmp");
        var ex = Catch<IOException>(() => arc.Save(f));
        Check(ex.Message.Contains("the current set does not verify (1 entry fails)", StringComparison.Ordinal) &&
              ex.Message.Contains($"{f}: ", StringComparison.Ordinal) &&
              ex.Message.Contains("trailer hash mismatch", StringComparison.Ordinal) &&
              ex.Message.EndsWith($"\ninterrupted save files present: {f}.tmp; run finish-save", StringComparison.Ordinal), $"'{ex.Message}'");
        Check(File.ReadAllText(f + ".tmp") == "junk", "the .tmp is untouched");
    }

    // Opens a spanned set and returns its cap: patches part_size_bytes of the parts table to cap.
    static void SetRecordedCap(string f, uint cap) => Patch(f, (_, _) => { }, b => Put32(b, PartsTableAt(b) + 4, cap));

    static void CapZeroRefusedUntilExplicit(string dir)
    {
        string f = MakeSpanned(dir);
        SetRecordedCap(f, 0);
        byte[][] before = Directory.GetFiles(dir).OrderBy(p => p, StringComparer.Ordinal).Select(File.ReadAllBytes).ToArray();
        string[] names = Directory.GetFiles(dir).OrderBy(p => p, StringComparer.Ordinal).ToArray();
        using var arc = Archive.Open(f); // a set with no recorded cap reads normally
        Check(arc.IsSpanned && arc.Verify().Count == 0 && arc.PartSizeBytes == 0, "reads normally, cap unknown");
        arc.Add(new Entry { Path = "extra", Raw = Bytes("e") });
        Throws<InvalidOperationException>(() => arc.Save(f),
            "the set records no cap (part_size_bytes 0); give an explicit cap or ask for a single file");
        for (int i = 0; i < names.Length; i++) Check(File.ReadAllBytes(names[i]).SequenceEqual(before[i]), $"{Path.GetFileName(names[i])} unchanged");
        Check(Directory.GetFiles(dir).Length == names.Length, "no .tmp left behind");
        // An explicit cap or an explicit single file is the way out.
        arc.PartSizeBytes = 70000;
        arc.Save(f);
        using (var re = Archive.Open(f)) Check(re.IsSpanned && re.PartSizeBytes == 70000 && re.Count == 7, "explicit cap: spanned again");

        f = MakeSpanned(dir, "t.hba");
        SetRecordedCap(f, 0);
        using var single = Archive.Open(f);
        single.PartSizeBytes = 0;
        single.Save(f);
        using (var re = Archive.Open(f)) Check(!File.Exists(f + "p1") && !re.IsSpanned, "explicit single file: no sidecars, stale ones removed");

        f = MakeSpanned(dir, "u.hba");
        SetRecordedCap(f, 0);
        using var split = Archive.Open(f);
        split.SaveSplit(f, 90000);
        using (var re = Archive.Open(f)) Check(re.IsSpanned && re.PartSizeBytes == 90000, "SaveSplit records the cap given");
    }

    static void ResaveKeepsTheRecordedCap(string dir)
    {
        string f = MakeSpanned(dir);
        using (var arc = Archive.Open(f))
        {
            Check(arc.PartSizeBytes == 70000, "Open reads the recorded cap");
            arc.Add(new Entry { Path = "extra", Raw = Bytes("e") });
            arc.Save(f);
            Check(arc.IsSpanned, "a spanned set stays spanned");
        }
        using var re = Archive.Open(f);
        Check(re.IsSpanned && re.PartSizeBytes == 70000 && re.Verify().Count == 0, "still spanned at the same cap, verifies");
    }

    // The data_offset of every record of a saved file, in index order.
    static ulong[] RecordOffsets(string file)
    {
        byte[] b = File.ReadAllBytes(file);
        int index = (int)U64(b, HIndexOffset), count = (int)U32(b, HEntryCount);
        var offsets = new ulong[count];
        for (int k = 0; k < count; k++) offsets[k] = U64(b, index + k * Format.EntryRecordSize + 24);
        return offsets;
    }

    // Two records on one blob (spec sect. 4), forged: the writer here never creates sharing itself. Returns the file.
    static string MakeShared(string dir, string name = "a.hba")
    {
        string f = Path.Combine(dir, name);
        string body = new('x', 5000);
        MakeRaw(f, ("a", body), ("b", body), ("c", "tail"));
        byte[] b = File.ReadAllBytes(f);
        int index = (int)U64(b, HIndexOffset);
        // Find the records by path order of writing: a and b are the 5000-byte ones.
        var big = Enumerable.Range(0, 3).Where(k => U64(b, index + k * Format.EntryRecordSize + 32) == 5000).ToArray();
        Check(big.Length == 2, "two 5000-byte records");
        Patch(f, (r, i) =>
        {
            ulong first = U64(r, i + big[0] * Format.EntryRecordSize + 24);
            Put64(r, i + big[1] * Format.EntryRecordSize + 24, first); // the second record points at the first's blob
        });
        var offsets = RecordOffsets(f);
        Check(offsets.Distinct().Count() == 2, "forged: two records share one offset");
        return f;
    }

    static void SharedBlobsKeptOnResave(string dir)
    {
        string f = MakeShared(dir);
        using (var arc = Archive.Open(f))
        {
            Check(arc.Verify().Count == 0, "the shared set verifies");
            Check(Text(arc.Find("a")!.Raw) == Text(arc.Find("b")!.Raw), "both read");
            arc.Save(Path.Combine(dir, "copy.hba"));
            arc.Save(f); // in place: a compact
        }
        foreach (string g in new[] { Path.Combine(dir, "copy.hba"), f })
        {
            Check(RecordOffsets(g).Distinct().Count() == 2, $"{Path.GetFileName(g)}: still one blob for the two records");
            using var re = Archive.Open(g);
            Check(re.Verify().Count == 0 && re.Count == 3, $"{Path.GetFileName(g)} verifies");
            Check(re.Find("a")!.Raw.Length == 5000 && re.Find("b")!.Raw.Length == 5000, "both entries intact");
        }
        // The saved file holds the shared bytes once: it is smaller than a file with two copies would be.
        string two = Path.Combine(dir, "two.hba");
        MakeRaw(two, ("a", new string('x', 5000)), ("b", new string('x', 5000)), ("c", "tail"));
        Check(new FileInfo(f).Length <= new FileInfo(two).Length - 5000 + 64, $"{new FileInfo(f).Length} bytes vs {new FileInfo(two).Length} with two copies");    }

    static void SharedBlobsKeptWhenOneIsReplaced(string dir)
    {
        string f = MakeShared(dir);
        using (var arc = Archive.Open(f))
        {
            arc.Remove("a");
            arc.Add(new Entry { Path = "a", Raw = Bytes("replaced") });
            arc.Save(f);
        }
        using var re = Archive.Open(f);
        Check(Text(re.Find("a")!.Raw) == "replaced" && re.Find("b")!.Raw.Length == 5000, "the other record keeps its blob");
        Check(re.Verify().Count == 0, "verifies");
        // Removing the first of the sharing pair leaves the second readable (the blob is copied for it).
        string g = MakeShared(dir, "g.hba");
        using (var arc = Archive.Open(g))
        {
            arc.Remove("a");
            arc.Remove("b");
            arc.Add(new Entry { Path = "b", Raw = Bytes("again") });
            arc.Save(g);
        }
        using var re2 = Archive.Open(g);
        Check(re2.Count == 2 && Text(re2.Find("b")!.Raw) == "again" && re2.Verify().Count == 0, "both removed or replaced");
    }

    // The minimum part size, by the spec's layout: header, trailer (paths, records, hash table), footer, the
    // largest parts table, one aligned slot.
    static long ExpectedMinPart(int count, long pathBytes, long dictBytes = 0)
    {
        ulong capacity = ((ulong)count * 10 + 6) / 7, slots = 1;
        while (slots < capacity) slots <<= 1;
        long trailer = dictBytes + pathBytes + count * 80L + (long)slots * 4;
        return 128 + trailer + 32 + 8 + 8L * Math.Min(count, 65535) + 16;
    }

    static void MinPartSizeFormula(string dir)
    {
        using var one = new Archive();
        one.Add(new Entry { Path = "abc", Raw = Bytes("x") });
        Check(one.MinPartSizeBytes() == 283, $"one entry, 3-byte path: {one.MinPartSizeBytes()}"); // the number hbacli gives
        Check(one.MinPartSizeBytes() == ExpectedMinPart(1, 3), "matches the layout");

        using var seven = new Archive();
        string[] names = { "file0", "file1", "file2", "file3", "file4", "file05", "file06" }; // 37 path bytes
        foreach (string n in names) seven.Add(new Entry { Path = n, Raw = Bytes(n) });
        Check(seven.MinPartSizeBytes() == 901, $"seven entries, 37 path bytes: {seven.MinPartSizeBytes()}"); // the number hbacli gives
        Check(seven.MinPartSizeBytes() == ExpectedMinPart(7, 37), "matches the layout");

        // A dictionary adds its bytes, encrypted adds a nonce and tag; the minimum follows the entries.
        long plain = seven.MinPartSizeBytes();
        seven.SetDictionary(new byte[100]);
        Check(seven.MinPartSizeBytes() == plain + 100, "a 100-byte dictionary");
        seven.Encryption = EncryptionAlgo.Aes256Gcm;
        Check(seven.MinPartSizeBytes() == plain + 100 + 28, "encrypted dictionary: nonce and tag");
        seven.Add(new Entry { Path = "g", Raw = Bytes("g") });
        Check(seven.MinPartSizeBytes() == ExpectedMinPart(8, 38, 128), "follows the entries added");
        // A whiteout is a record and a path, with no meta or data.
        using var w = new Archive();
        w.AddWhiteout("gone");
        Check(w.MinPartSizeBytes() == ExpectedMinPart(1, 4), "a whiteout");
    }

    static void PartSizeTooSmallRefused(string dir)
    {
        string g = Path.Combine(dir, "g.hba");
        using var arc = new Archive();
        for (int i = 0; i < 7; i++) arc.Add(new Entry { Path = $"file{i}", Raw = Bytes(new string('d', 500 + i)), Compress = false });
        long min = arc.MinPartSizeBytes();
        var ex = Catch<PartSizeTooSmallException>(() => arc.SaveSplit(g, min - 1));
        Check(ex.PartSizeBytes == min - 1 && ex.MinimumBytes == min, $"{ex.PartSizeBytes} / {ex.MinimumBytes}");
        Check(ex.Message == $"part size {min - 1} is too small; the smallest workable cap is {min} bytes", $"'{ex.Message}'");
        Check(ex is InvalidOperationException, "derives from InvalidOperationException");
        Check(!File.Exists(g) && !File.Exists(g + ".tmp") && Directory.GetFiles(dir).Length == 0, "nothing written");
        // Save (not SaveSplit) at a cap set on the archive refuses the same way.
        arc.PartSizeBytes = 100;
        var ex2 = Catch<PartSizeTooSmallException>(() => arc.Save(g));
        Check(ex2.PartSizeBytes == 100 && ex2.MinimumBytes == min, "Save refuses with the same minimum");
        // At the minimum it works: the primary holds the directory and little data; every blob fills a volume of its own.
        arc.SaveSplit(g, min);
        using var re = Archive.Open(g);
        Check(re.IsSpanned && re.Count == 7 && re.Verify().Count == 0, "a save at exactly the minimum reads back");
        Check(re.Find("file3")!.Raw.Length == 503, "entries intact");
        // An empty archive: a one-slot table; the same rule.
        using var empty = new Archive();
        long emin = empty.MinPartSizeBytes();
        Throws<PartSizeTooSmallException>(() => empty.SaveSplit(Path.Combine(dir, "e.hba"), emin - 1), "smallest workable cap");
        empty.SaveSplit(Path.Combine(dir, "e.hba"), emin);
    }

    static void ZstdLevelRange(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        using var arc = new Archive();
        arc.Add(new Entry { Path = "t", Raw = Bytes(new string('z', 4000)) });
        foreach (int bad in new[] { 23, 100, -131073, int.MaxValue, int.MinValue })
        {
            var ex = Catch<ArgumentOutOfRangeException>(() => arc.Save(f, compressionLevel: bad));
            Check(ex.ParamName == "compressionLevel" && ex.Message.Contains($"level {bad} is outside zstd's range -131072 to 22", StringComparison.Ordinal),
                $"Save {bad}: '{ex.Message}'");
            Catch<ArgumentOutOfRangeException>(() => arc.SaveSplit(f, 100_000, compressionLevel: bad));
            Catch<ArgumentOutOfRangeException>(() => Codec.ZstdCompress(Bytes("abc"), bad, null));
        }
        Check(!File.Exists(f) && !File.Exists(f + ".tmp"), "a refused level writes nothing");
        foreach (int level in new[] { -131072, -5, 0, 1, 9, 22 })
        {
            arc.Save(f, compressionLevel: level);
            using var re = Archive.Open(f);
            Check(re.Verify().Count == 0 && re.Find("t")!.Raw.Length == 4000, $"level {level} round trips");
        }
        byte[] c = Codec.ZstdCompress(Bytes("hello hello hello hello"), 22, null);
        Check(Text(Codec.ZstdDecompress(c, 23, null)) == "hello hello hello hello", "Codec at the top level");
    }

    // A zstd frame carrying no content size: the streaming compressor never knows the size at the start.
    static byte[] UndeclaredFrame(byte[] raw)
    {
        using var ms = new MemoryStream();
        using (var cs = new ZstdSharp.CompressionStream(ms, 3, leaveOpen: true)) cs.Write(raw);
        byte[] frame = ms.ToArray();
        Check(frame.Length > 6 && frame[0] == 0x28 && frame[1] == 0xB5 && frame[2] == 0x2F && frame[3] == 0xFD, "a zstd frame");
        Check((frame[4] & 0xC0) == 0 && (frame[4] & 0x20) == 0, "the frame header declares no content size");
        return frame;
    }

    // An archive of one stored-zstd entry "z" whose blob is forged to the given frame: raw_size and content_hash
    // are those of decoded, stored_size is the frame's length.
    static string ForgeZstdEntry(string dir, string name, byte[] frame, byte[] decoded, ulong rawSize)
    {
        string f = Path.Combine(dir, name);
        MakeRaw(f, ("z", new string('q', frame.Length + 32))); // a blob region big enough to overwrite
        Patch(f, (b, i) =>
        {
            int blob = (int)U64(b, i + 24);
            Array.Clear(b, blob, frame.Length + 32);
            frame.CopyTo(b, blob);
            Hashing.HashContent(decoded).CopyTo(b, i);
            Put64(b, i + 32, (ulong)frame.Length);
            Put64(b, i + 40, rawSize);
            Put16(b, i + 56, Format.EntryFlagZstd);
        });
        return f;
    }

    static void ZstdFrameWithoutDeclaredSize(string dir)
    {
        byte[] raw = Bytes(string.Concat(Enumerable.Range(0, 400).Select(n => $"line {n % 17} of the undeclared frame\n")));
        byte[] frame = UndeclaredFrame(raw);
        string f = ForgeZstdEntry(dir, "a.hba", frame, raw, (ulong)raw.Length);
        using (var arc = Archive.Open(f))
        {
            var e = arc.Find("z")!;
            Check((e.OnDiskFlags & Format.EntryFlagZstd) != 0 && e.StoredSize == (ulong)frame.Length, "the record says zstd");
            Check(arc.Verify().Count == 0, "verify accepts it");
            Check(e.Raw.AsSpan().SequenceEqual(raw), "decodes into raw_size bytes");
            // Saving copies the blob as stored (the frame is kept as is); then recompress writes a declared frame.
            arc.Save(Path.Combine(dir, "copy.hba"));
            arc.Save(Path.Combine(dir, "re.hba"), recompress: true);
        }
        foreach (string g in new[] { "copy.hba", "re.hba" })
        {
            using var re = Archive.Open(Path.Combine(dir, g));
            Check(re.Verify().Count == 0 && re.Find("z")!.Raw.AsSpan().SequenceEqual(raw), $"{g} round trips");
        }
        byte[] copyBytes = File.ReadAllBytes(Path.Combine(dir, "copy.hba"));
        Check(copyBytes.AsSpan((int)Format.FirstDataOffset, frame.Length).SequenceEqual(frame), "the copy holds the very same frame");
    }

    static void ZstdFrameSizeMismatchRejected(string dir)
    {
        byte[] raw = Bytes(string.Concat(Enumerable.Repeat("0123456789abcdef", 200)));
        byte[] undeclared = UndeclaredFrame(raw);
        byte[] declared = Codec.ZstdCompress(raw, 3, null);
        Check((declared[4] & 0xC0) != 0 || (declared[4] & 0x20) != 0, "the writer's frame declares its size");
        void Case(string label, byte[] frame, ulong rawSize)
        {
            string f = ForgeZstdEntry(dir, label + ".hba", frame, raw, rawSize);
            using var arc = Archive.Open(f); // the open is lazy: the blob is checked when read
            var failures = arc.Verify();
            Check(failures.Count == 1 && failures[0].Path == "z", $"{label}: verify reports the entry ({failures.Count})");
            Throws<InvalidDataException>(() => _ = arc.Find("z")!.Raw, "");
        }
        Case("declared_size_not_raw_size", declared, (ulong)raw.Length - 1);
        Case("undeclared_frame_too_long", undeclared, (ulong)raw.Length - 1); // produces more bytes than raw_size
        Case("undeclared_frame_too_short", undeclared, (ulong)raw.Length + 1); // produces fewer
        // The same frames at the true raw_size are fine.
        foreach (var (label, frame) in new[] { ("ok_declared", declared), ("ok_undeclared", undeclared) })
        {
            string f = ForgeZstdEntry(dir, label + ".hba", frame, raw, (ulong)raw.Length);
            using var arc = Archive.Open(f);
            Check(arc.Verify().Count == 0, label);
        }
    }

    static void SidecarCountOver65535Refused(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        const int count = 65537; // count - 1 > 65535 is where the limit can be reached at all
        using (var arc = new Archive())
        {
            for (int i = 0; i < count; i++) arc.Add(new Entry { Path = i.ToString("x"), Raw = Bytes("x"), Compress = false });
            arc.Save(f);
        }
        // Every record claims a distinct 20 MB blob (stored = raw, so it opens): none fits the primary or
        // shares a volume with another, so the layout needs one sidecar per blob after the first.
        const ulong big = 20_000_000;
        Patch(f, (b, i) =>
        {
            for (int k = 0; k < count; k++)
            {
                int rec = i + k * Format.EntryRecordSize;
                Put64(b, rec + 24, Format.FirstDataOffset + 16UL * (ulong)k);
                Put64(b, rec + 32, big);
                Put64(b, rec + 40, big);
            }
        });
        using var forged = Archive.Open(f);
        Check(forged.Count == count, "the forged set opens");
        long cap = forged.MinPartSizeBytes();
        string g = Path.Combine(dir, "g.hba");
        var ex = Catch<InvalidOperationException>(() => forged.SaveSplit(g, cap));
        Check(ex.Message == $"part size {cap} would need 65536 sidecars; a set records at most 65535; use a larger part size", $"'{ex.Message}'");
        Check(!File.Exists(g) && !File.Exists(g + ".tmp") && !File.Exists(g + "p1.tmp") && !File.Exists(g + "p1"),
            "refused before any file was written");
        Check(Directory.GetFiles(dir).Length == 1, "only the source remains in the folder");
    }
}
