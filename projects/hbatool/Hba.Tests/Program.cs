using System.Buffers.Binary;
using System.Text;
using Hba.Core;

// Tests for whiteouts and the mount stack (HBA-0072; spec sect. 5, 10, 13). A plain runner: each test is
// a method, run in turn; a failed check throws and is reported. Scratch files go under the folder given as
// the first argument (default: .\hba-tests next to the working directory), removed per test.

var root = Path.GetFullPath(args.Length > 0 ? args[0] : "hba-tests");
Directory.CreateDirectory(root);
int failed = 0, passed = 0;
foreach (var (name, test) in Tests.All())
{
    string dir = Path.Combine(root, name);
    if (Directory.Exists(dir)) Directory.Delete(dir, true);
    Directory.CreateDirectory(dir);
    try
    {
        test(dir);
        passed++;
        Console.WriteLine($"PASS {name}");
    }
    catch (Exception ex)
    {
        failed++;
        Console.WriteLine($"FAIL {name}: {ex.Message}");
    }
    try { Directory.Delete(dir, true); } catch (IOException) { /* a handle may linger; the next run clears it */ }
}
Console.WriteLine($"{passed} passed, {failed} failed");
return failed == 0 ? 0 : 1;

// The tests live in several files, one partial class: this file holds the runner, the shared helpers and
// the whiteout and mount-stack tests; OpenRuleTests.cs, PathRuleTests.cs, SaveRuleTests.cs and
// CliTests.cs hold the regression tests of the open, path and save rules (HBA-0074).
static partial class Tests
{
    static void Check(bool ok, string what)
    {
        if (!ok) throw new Exception(what);
    }

    static void Throws<T>(Action act, string contains) where T : Exception
    {
        try { act(); }
        catch (T ex)
        {
            Check(ex.Message.Contains(contains, StringComparison.Ordinal), $"message '{ex.Message}' lacks '{contains}'");
            return;
        }
        throw new Exception($"expected {typeof(T).Name} containing '{contains}'");
    }

    static byte[] Bytes(string text) => Encoding.UTF8.GetBytes(text);

    static string Text(byte[] b) => Encoding.UTF8.GetString(b);

    static void Make(string file, params (string Path, string Text)[] files)
    {
        using var arc = new Archive();
        foreach (var (p, t) in files) arc.Add(new Entry { Path = p, Raw = Bytes(t) });
        arc.Save(file);
    }

    // Saves an archive holding the given data entries and whiteouts.
    static void Make(string file, string[] whiteouts, params (string Path, string Text)[] files)
    {
        using var arc = new Archive();
        foreach (var (p, t) in files) arc.Add(new Entry { Path = p, Raw = Bytes(t) });
        foreach (string w in whiteouts) arc.AddWhiteout(w);
        arc.Save(file);
    }

    // Opens a copy-patched file: reads the bytes, lets patch edit them, fixes trailer_hash, writes it back.
    static void Patch(string file, Action<byte[], int> patchRecord0, Action<byte[]>? patchHeader = null)
    {
        byte[] b = File.ReadAllBytes(file);
        int index = (int)BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(96));
        patchRecord0(b, index);
        patchHeader?.Invoke(b);
        int footer = b.Length - Format.FooterSize;
        ulong trailerOffset = BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(footer));
        byte[] hash = Hashing.HashContent(b.AsSpan((int)trailerOffset, footer - (int)trailerOffset));
        hash.CopyTo(b, footer + 8);
        File.WriteAllBytes(file, b);
    }

    public static IEnumerable<(string, Action<string>)> All() =>
        WhiteoutAndStackTests().Concat(OpenRuleTests()).Concat(PathRuleTests()).Concat(SaveRuleTests()).Concat(CliTests());

    static IEnumerable<(string, Action<string>)> WhiteoutAndStackTests() => new (string, Action<string>)[]
    {
        ("whiteout_round_trip", WhiteoutRoundTrip),
        ("whiteout_replaces_entry", WhiteoutReplacesEntry),
        ("version_minor_follows_whiteouts", VersionMinorFollowsWhiteouts),
        ("whiteout_in_encrypted_archive", WhiteoutInEncryptedArchive),
        ("whiteout_copied_by_resave", WhiteoutCopiedByResave),
        ("whiteout_in_spanned_archive", WhiteoutInSpannedArchive),
        ("open_rejects_unknown_type", OpenRejectsUnknownType),
        ("open_rejects_malformed_whiteouts", OpenRejectsMalformedWhiteouts),
        ("stack_shadowing", StackShadowing),
        ("stack_remove_order", StackRemoveOrder),
        ("stack_whiteouts", StackWhiteouts),
        ("stack_whiteout_hides_exact_path_only", StackWhiteoutExactPathOnly),
        ("stack_readd_over_whiteout", StackReaddOverWhiteout),
        ("stack_spanned_layer", StackSpannedLayer),
        ("stack_insert_and_owned_layers", StackInsertAndOwnedLayers),
        ("stack_list_sorted_by_bytes", StackListSortedByBytes),
        ("stack_encrypted_layer_wrong_key", StackEncryptedLayer),
        ("save_refused_over_standing_tmp_touches_nothing", SaveRefusedOverStandingTmp),
        ("save_never_deletes_a_tmp_it_did_not_create", SaveKeepsForeignTmp),
        ("own_set_save_removes_verified_stale_tmp", OwnSetSaveRemovesStaleTmp),
        ("finish_save_refused_when_current_set_with_whiteout_verifies", FinishSaveWhiteoutCurrentVerifies),
        ("finish_save_completes_a_whiteout_set", FinishSaveWhiteoutCompletes),
    };

    // A set holding a whiteout verifies: finish-save must see a good current set, not one that fails on the
    // whiteout (no blob to read), so the stale candidate is not swapped over it.
    static void FinishSaveWhiteoutCurrentVerifies(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, new[] { "gone" }, ("p", "one"));
        File.Copy(f, f + ".tmp", true); // a valid candidate: still refused, the current set is good
        var r = Archive.FinishSave(f);
        Check(!r.Finished && r.Reason == FinishSaveRefusal.CurrentSetVerifies, $"refused as current set verifies ({r.Reason}: {r.Detail})");
        using var re = Archive.Open(f);
        Check(re.Verify().Count == 0 && re.Find("gone")!.Type == EntryType.Whiteout, "current set untouched");
    }

    // The current set is broken and the ".tmp" is a complete set holding a whiteout: finish-save completes it.
    static void FinishSaveWhiteoutCompletes(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, new[] { "gone" }, ("p", "one"));
        File.Copy(f, f + ".tmp", true);
        byte[] b = File.ReadAllBytes(f);
        b[128] ^= 0xFF; // the first blob: the current set opens but its entry fails its hash
        File.WriteAllBytes(f, b);
        var r = Archive.FinishSave(f);
        Check(r.Finished, $"finish-save completed ({r.Reason}: {r.Detail})");
        Check(!File.Exists(f + ".tmp"), "the .tmp was swapped into place");
        using var re = Archive.Open(f);
        Check(re.Verify().Count == 0 && re.Find("gone")!.Type == EntryType.Whiteout && Text(re.Find("p")!.Raw) == "one",
            "the finished set verifies and keeps the whiteout");
    }

    // HBA-0071 (spec sect. 8): ".tmp" files are created exclusively, and a failing save removes only those it created.
    static readonly byte[] Sentinel = Bytes("not a save of this process");

    // A new archive saved over a name with a standing ".tmp": refused before anything is created.
    static void SaveRefusedOverStandingTmp(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        File.WriteAllBytes(f + ".tmp", Sentinel);
        using var arc = new Archive();
        arc.Add(new Entry { Path = "p", Raw = Bytes("x") });
        Throws<IOException>(() => arc.Save(f), "interrupted save files present");
        Check(File.ReadAllBytes(f + ".tmp").AsSpan().SequenceEqual(Sentinel), "the standing .tmp is untouched");
        Check(!File.Exists(f), "no archive written");
    }

    // A ".tmp" that appears after the standing check (another writer) is never truncated or deleted by the
    // save that then fails on its exclusive create; the ".tmp" it did create is removed.
    static void SaveKeepsForeignTmp(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        var rng = new Random(11);
        using var arc = new Archive();
        for (int i = 0; i < 4; i++)
        {
            byte[] d = new byte[40000];
            rng.NextBytes(d);
            arc.Add(new Entry { Path = $"d/{i}", Raw = d, Compress = false });
        }
        arc.PartSizeBytes = 70000;
        // The first progress report comes after entry 0 is written and before sidecar 1 is created.
        var progress = new CallbackProgress(() => File.WriteAllBytes(f + "p1.tmp", Sentinel));
        Throws<IOException>(() => arc.Save(f, progress: progress), "p1.tmp");
        Check(File.ReadAllBytes(f + "p1.tmp").AsSpan().SequenceEqual(Sentinel), "the foreign .tmp is neither truncated nor deleted");
        Check(!File.Exists(f + ".tmp"), "the primary .tmp this save created is removed");
        Check(!File.Exists(f), "no final file written");
    }

    // An own-set save that verifies removes the stale ".tmp" files first and then succeeds.
    static void OwnSetSaveRemovesStaleTmp(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, ("p", "one"));
        using var arc = Archive.Open(f);
        File.WriteAllBytes(f + ".tmp", Sentinel);
        File.WriteAllBytes(f + "p1.tmp", Sentinel);
        arc.Add(new Entry { Path = "q", Raw = Bytes("two") });
        arc.Save(f);
        Check(!File.Exists(f + ".tmp") && !File.Exists(f + "p1.tmp"), "stale .tmp files are gone");
        using var re = Archive.Open(f);
        Check(re.Count == 2 && re.Verify().Count == 0, "the set saved and verifies");

        // The set does not verify: refused, and the standing files stay as they were.
        re.Dispose();
        byte[] b = File.ReadAllBytes(f);
        b[128] ^= 0xFF; // the first blob's first byte: the set opens, its entry fails its hash
        File.WriteAllBytes(f, b);
        File.WriteAllBytes(f + ".tmp", Sentinel);
        using var broken = Archive.Open(f);
        Throws<IOException>(() => broken.Save(f), "does not verify");
        Check(File.ReadAllBytes(f + ".tmp").AsSpan().SequenceEqual(Sentinel), "a refusal leaves the .tmp alone");
    }

    sealed class CallbackProgress(Action first) : IProgress<double>
    {
        private bool _done;

        public void Report(double value)
        {
            if (_done) return;
            _done = true;
            first();
        }
    }

    static void WhiteoutRoundTrip(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        using (var arc = new Archive())
        {
            arc.Add(new Entry { Path = "keep.txt", Raw = Bytes("keep") });
            arc.AddWhiteout("gone/x.bin");
            arc.Save(f);
        }
        Check(Archive.PeekHeader(f).VersionMinor == 1, "version_minor is 1");
        using var re = Archive.Open(f);
        var w = re.Find("gone/x.bin");
        Check(w != null && w.Type == EntryType.Whiteout, "whiteout entry present with its type");
        Check(w!.RawSize == 0 && w.StoredSize == 0 && w.OnDiskFlags == 0, "whiteout sizes and flags are 0");
        Check(w.ContentHash.AsSpan().SequenceEqual(Hashing.HashContent(ReadOnlySpan<byte>.Empty)), "hash of empty input");
        Throws<InvalidDataException>(() => _ = w.Raw, "'gone/x.bin' is a whiteout");
        Check(re.Verify().Count == 0, "verify accepts a whiteout");
        Check(Text(re.Find("keep.txt")!.Raw) == "keep", "ordinary entry still reads");
        Check(re.Count == 2, "both entries listed");
    }

    static void WhiteoutReplacesEntry(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        using var arc = new Archive();
        arc.Add(new Entry { Path = "p", Raw = Bytes("data") });
        arc.AddWhiteout("p");
        Check(arc.Count == 1 && arc.Find("p")!.Type == EntryType.Whiteout, "whiteout replaced the entry");
        arc.AddWhiteout("p"); // again: still one entry
        Check(arc.Count == 1, "second whiteout replaces the first");
        Throws<InvalidOperationException>(() => arc.Add(new Entry { Path = "p", Raw = Bytes("x") }), "already exists");
        Check(arc.Remove("p"), "remove drops a whiteout");
        arc.Add(new Entry { Path = "p", Raw = Bytes("again") });
        arc.Save(f);
        Check(Archive.PeekHeader(f).VersionMinor == 0, "no whiteout left: version_minor 0");
        Throws<ArgumentException>(() => arc.AddWhiteout(""), "empty");
        Throws<ArgumentException>(() => arc.AddWhiteout("/abs"), "/abs");
    }

    static void VersionMinorFollowsWhiteouts(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, ("a", "1"));
        Check(Archive.PeekHeader(f).VersionMinor == 0, "plain archive writes version_minor 0");
        using (var arc = Archive.Open(f))
        {
            arc.AddWhiteout("b");
            arc.Save(f);
        }
        Check(Archive.PeekHeader(f).VersionMinor == 1, "with a whiteout: 1");
        using (var arc = Archive.Open(f))
        {
            arc.Remove("b");
            arc.Save(f);
        }
        Check(Archive.PeekHeader(f).VersionMinor == 0, "whiteout removed: back to 0");
        Patch(f, (_, _) => { }, b => b[4] = 2); // version_minor 2 is newer than supported
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "newer than supported");
    }

    static void WhiteoutInEncryptedArchive(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        byte[] key = new byte[32];
        new Random(1).NextBytes(key);
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "secret", Raw = Bytes("shh") });
            arc.AddWhiteout("secret2");
            arc.Save(f, key);
        }
        using var re = Archive.Open(f, key);
        re.VerifyKey();
        var w = re.Find("secret2")!;
        Check(w.OnDiskFlags == 0, "a whiteout is never encrypted");
        Check((re.Find("secret")!.OnDiskFlags & Format.EntryFlagEncrypted) != 0, "the data entry is");
        Check(re.Verify().Count == 0, "verify ok");
        Check(Text(re.Find("secret")!.Raw) == "shh", "reads");
    }

    static void WhiteoutCopiedByResave(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, new[] { "old" }, ("a", new string('x', 5000)), ("b", "bee"));
        using (var arc = Archive.Open(f))
        {
            arc.Add(new Entry { Path = "c", Raw = Bytes("sea") });
            arc.AddWhiteout("a"); // replaces the 5000-byte entry
            arc.Save(f);
            Check(arc.Verify().Count == 0, "verify after save");
        }
        using var re = Archive.Open(f);
        Check(re.Count == 4, "four entries: old, a, b, c");
        Check(re.Find("a")!.Type == EntryType.Whiteout && re.Find("old")!.Type == EntryType.Whiteout, "whiteouts kept");
        Check(Text(re.Find("c")!.Raw) == "sea" && Text(re.Find("b")!.Raw) == "bee", "data intact");
        Check(re.Verify().Count == 0, "verify");
        Check(re.VolumeFileLengths.Count == 1, "one file");
    }

    static void WhiteoutInSpannedArchive(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        var rng = new Random(7);
        using (var arc = new Archive())
        {
            for (int i = 0; i < 6; i++)
            {
                byte[] d = new byte[40000];
                rng.NextBytes(d);
                arc.Add(new Entry { Path = $"d/{i}", Raw = d, Compress = false });
            }
            arc.AddWhiteout("d/gone");
            arc.SaveSplit(f, 70000);
            Check(arc.IsSpanned, "spanned");
        }
        using var re = Archive.Open(f);
        Check(re.IsSpanned && re.Verify().Count == 0, "spanned set verifies with a whiteout");
        var w = re.Find("d/gone")!;
        Check(w.Type == EntryType.Whiteout && w.StoredSize == 0, "whiteout in spanned set");
    }

    static void OpenRejectsUnknownType(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        Make(f, ("a", "1"));
        Patch(f, (b, i) => b[i + 54] = 5);
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "corrupt archive: unsupported entry type 5");
        Make(f, ("a", "1"));
        Patch(f, (b, i) => BinaryPrimitives.WriteUInt16LittleEndian(b.AsSpan(i + 54), 0xFFFF));
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "unsupported entry type 65535");
    }

    static void OpenRejectsMalformedWhiteouts(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        void Case(string label, string expect, Action<byte[], int> patch, Action<byte[]>? header = null)
        {
            Make(f, new[] { "w" }); // a single whiteout, record 0
            Patch(f, patch, header);
            Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), expect);
        }
        // sanity: the untouched file opens
        Make(f, new[] { "w" });
        Archive.Open(f).Dispose();
        Case("version_minor 0", "version_minor", (_, _) => { }, b => b[4] = 0);
        Case("data_offset", "data_offset", (b, i) => b[i + 24] = 16);
        Case("stored_size", "stored_size", (b, i) => b[i + 32] = 1);
        Case("raw_size", "raw_size", (b, i) => b[i + 40] = 1);
        Case("entry_flags", "entry_flags", (b, i) => b[i + 56] = 1);
        Case("meta_size", "meta", (b, i) => b[i + 62] = 1);
        Case("nonce", "nonce", (b, i) => b[i + 70] = 1);
        Case("content_hash", "content_hash", (b, i) => b[i] ^= 0xFF);
    }

    static MountStack Stack(string dir, params string[] names)
    {
        var s = new MountStack();
        foreach (string n in names) s.Push(Path.Combine(dir, n));
        return s;
    }

    static void StackShadowing(string dir)
    {
        Make(Path.Combine(dir, "base.hba"), ("x", "base-x"), ("y", "base-y"));
        Make(Path.Combine(dir, "patch.hba"), ("x", "patch-x"), ("z", "patch-z"));
        using var s = Stack(dir, "base.hba", "patch.hba");
        Check(Text(s.Read("x")) == "patch-x", "top shadows base");
        Check(Text(s.Read("y")) == "base-y", "falls through to base");
        Check(Text(s.Read("z")) == "patch-z", "patch-only");
        var f = s.Find("x");
        Check(f.Kind == MountFindKind.Served && f.Layer!.Name.EndsWith("patch.hba") && f.Entry!.Path == "x", "find reports the serving layer");
        Check(s.WhichLayer("y")!.Name.EndsWith("base.hba"), "which layer");
        Check(s.Find("nope").Kind == MountFindKind.NotFound && s.WhichLayer("nope") == null, "not found");
        Throws<FileNotFoundException>(() => s.Read("nope"), "'nope' not found");
        var list = s.List();
        Check(list.Select(r => r.Path).SequenceEqual(new[] { "x", "y", "z" }), "each path once, sorted");
        Check(list[0].Layer.Name.EndsWith("patch.hba") && list[1].Layer.Name.EndsWith("base.hba"), "listing carries the serving layer");
    }

    static void StackRemoveOrder(string dir)
    {
        Make(Path.Combine(dir, "l0.hba"), ("p", "0"));
        Make(Path.Combine(dir, "l1.hba"), ("p", "1"));
        Make(Path.Combine(dir, "l2.hba"), ("p", "2"));
        using var s = new MountStack();
        var h0 = s.Push(Path.Combine(dir, "l0.hba"));
        var h1 = s.Push(Path.Combine(dir, "l1.hba"));
        var h2 = s.Push(Path.Combine(dir, "l2.hba"));
        Check(Text(s.Read("p")) == "2", "top wins");
        Check(s.Remove(h1), "remove the middle");
        Check(s.Layers.Select(l => l.Name).SequenceEqual(new[] { h0.Name, h2.Name }), "others keep their order");
        Check(!s.Remove(h1), "second remove is false");
        Check(Text(s.Read("p")) == "2", "top still wins");
        s.Remove(h2);
        Check(Text(s.Read("p")) == "0", "base shows once the upper layers are gone");
        s.Remove(h0);
        Check(s.Find("p").Kind == MountFindKind.NotFound && s.Count == 0, "empty stack");
    }

    static void StackWhiteouts(string dir)
    {
        Make(Path.Combine(dir, "base.hba"), ("keep", "k"), ("del", "d"));
        Make(Path.Combine(dir, "patch.hba"), new[] { "del", "never-existed" });
        using var s = Stack(dir, "base.hba", "patch.hba");
        var f = s.Find("del");
        Check(f.Kind == MountFindKind.HiddenByWhiteout && f.Layer!.Name.EndsWith("patch.hba") && f.Entry!.Type == EntryType.Whiteout,
            "hidden, with the hiding layer");
        Check(s.WhichLayer("del") == null, "which_layer of a hidden path is none");
        Throws<FileNotFoundException>(() => s.Read("del"), "hidden by a whiteout");
        var over = s.Find("never-existed"); // a whiteout over nothing: not served, reported as hidden
        Check(over.Kind == MountFindKind.HiddenByWhiteout, "whiteout over nothing hides nothing but is still a whiteout hit");
        Check(s.List().Select(r => r.Path).SequenceEqual(new[] { "keep" }), "list omits hidden paths and whiteouts over nothing");

        // A whiteout in the bottom layer hides nothing below it and is not listed.
        Make(Path.Combine(dir, "only.hba"), new[] { "w" }, ("a", "1"));
        using var single = Stack(dir, "only.hba");
        Check(single.Find("w").Kind == MountFindKind.HiddenByWhiteout, "bottom-layer whiteout is found as a whiteout");
        Check(single.List().Select(r => r.Path).SequenceEqual(new[] { "a" }), "bottom-layer whiteout is not listed");
    }

    static void StackWhiteoutExactPathOnly(string dir)
    {
        Make(Path.Combine(dir, "base.hba"), ("dir/a", "a"), ("dir/b", "b"), ("dir", "file"));
        Make(Path.Combine(dir, "patch.hba"), new[] { "dir" });
        using var s = Stack(dir, "base.hba", "patch.hba");
        Check(s.Find("dir").Kind == MountFindKind.HiddenByWhiteout, "the exact path is hidden");
        Check(s.Find("dir/a").Kind == MountFindKind.Served && s.Find("dir/b").Kind == MountFindKind.Served, "paths under it are not");
    }

    static void StackReaddOverWhiteout(string dir)
    {
        Make(Path.Combine(dir, "base.hba"), ("p", "old"));
        Make(Path.Combine(dir, "mid.hba"), new[] { "p" });
        Make(Path.Combine(dir, "top.hba"), ("p", "new"));
        using var s = Stack(dir, "base.hba", "mid.hba");
        Check(s.Find("p").Kind == MountFindKind.HiddenByWhiteout, "hidden with base + mid");
        var top = s.Push(Path.Combine(dir, "top.hba"));
        Check(Text(s.Read("p")) == "new" && s.WhichLayer("p") == top, "a real entry above the whiteout serves");
        Check(s.List().Single().Layer == top, "listed once, from the top");
        s.Remove(top);
        Check(s.Find("p").Kind == MountFindKind.HiddenByWhiteout, "hidden again without the top layer");
    }

    static void StackSpannedLayer(string dir)
    {
        string big = Path.Combine(dir, "big.hba");
        var rng = new Random(3);
        using (var arc = new Archive())
        {
            for (int i = 0; i < 5; i++)
            {
                byte[] d = new byte[30000];
                rng.NextBytes(d);
                arc.Add(new Entry { Path = $"b/{i}", Raw = d, Compress = false });
            }
            arc.SaveSplit(big, 50000);
            Check(arc.IsSpanned, "base is spanned");
        }
        Make(Path.Combine(dir, "patch.hba"), new[] { "b/1" }, ("b/2", "replaced"));
        using var s = Stack(dir, "big.hba", "patch.hba");
        Check(s.Layers[0].Archive.IsSpanned, "a spanned set is one layer");
        Check(s.Count == 2, "two layers");
        Check(s.Read("b/0").Length == 30000 && s.Read("b/4").Length == 30000, "reads across the set's volumes");
        Check(s.Find("b/1").Kind == MountFindKind.HiddenByWhiteout, "whiteout hides into a spanned layer");
        Check(Text(s.Read("b/2")) == "replaced", "patch shadows a spanned entry");
        Check(s.List().Select(r => r.Path).SequenceEqual(new[] { "b/0", "b/2", "b/3", "b/4" }), "listing");
    }

    static void StackInsertAndOwnedLayers(string dir)
    {
        Make(Path.Combine(dir, "a.hba"), ("p", "a"));
        Make(Path.Combine(dir, "b.hba"), ("p", "b"));
        Make(Path.Combine(dir, "c.hba"), ("p", "c"));
        using var s = new MountStack();
        s.Push(Path.Combine(dir, "a.hba"));
        s.Push(Path.Combine(dir, "c.hba"));
        s.Insert(1, Path.Combine(dir, "b.hba")); // between a and c
        Check(s.Layers.Select(l => Path.GetFileName(l.Name)).SequenceEqual(new[] { "a.hba", "b.hba", "c.hba" }), "insert at an index");
        Check(Text(s.Read("p")) == "c", "top is still c");
        s.Insert(0, Path.Combine(dir, "b.hba")); // a second copy at the very bottom
        Check(s.Count == 4, "four layers");
        Throws<ArgumentOutOfRangeException>(() => s.Insert(9, Path.Combine(dir, "a.hba")), "index");

        // An archive pushed already opened stays the caller's: removing the layer does not close it.
        using var open = Archive.Open(Path.Combine(dir, "a.hba"));
        var h = s.Push(open, "named");
        Check(h.Name == "named" && s.WhichLayer("p") == h, "pushed archive is the top");
        s.Remove(h);
        Check(Text(open.Find("p")!.Raw) == "a", "the caller's archive is still open");
    }

    static void StackListSortedByBytes(string dir)
    {
        // U+FF5E (3 bytes, EF BD 9E) sorts after U+1F600 (4 bytes, F0 9F 98 80)? No: EF < F0, so U+FF5E first
        // in UTF-8 bytes, while UTF-16 code-unit order puts the surrogate pair (D83D) first.
        Make(Path.Combine(dir, "a.hba"), ("\U0001F600", "e"), ("～", "t"), ("b", "b"), ("B", "B"));
        using var s = Stack(dir, "a.hba");
        Check(s.List().Select(r => r.Path).SequenceEqual(new[] { "B", "b", "～", "\U0001F600" }), "sorted by UTF-8 bytes");
    }

    static void StackEncryptedLayer(string dir)
    {
        byte[] key = new byte[32];
        new Random(5).NextBytes(key);
        string f = Path.Combine(dir, "enc.hba");
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "s", Raw = Bytes("secret") });
            arc.Save(f, key);
        }
        using var s = new MountStack();
        s.Push(f, key);
        Check(Text(s.Read("s")) == "secret", "an encrypted layer reads with its key");
        byte[] wrong = new byte[32];
        Throws<WrongKeyException>(() => s.Push(f, wrong), "wrong key");
        Check(s.Count == 1, "a refused layer is not added");
    }
}
