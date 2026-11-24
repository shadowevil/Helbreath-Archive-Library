using System.Text;
using Hba.Core;

// Entry path rules (spec sect. 6, HBA-0065): what a reader rejects at open (paths forged into the path
// blob), what a writer refuses on add, move and save, and which names pass.

static partial class Tests
{
    static IEnumerable<(string, Action<string>)> PathRuleTests() => new (string, Action<string>)[]
    {
        ("path_open_rejects_forbidden_bytes", PathOpenRejectsForbiddenBytes),
        ("path_open_rejects_bad_segments", PathOpenRejectsBadSegments),
        ("path_open_rejects_device_names", PathOpenRejectsDeviceNames),
        ("path_open_rejects_empty_path", PathOpenRejectsEmptyPath),
        ("path_valid_names_round_trip", PathValidNamesRoundTrip),
        ("path_add_refuses_invalid", PathAddRefusesInvalid),
        ("path_move_refuses_invalid", PathMoveRefusesInvalid),
        ("path_save_refuses_surrogates", PathSaveRefusesSurrogates),
        ("path_save_refuses_edited_path", PathSaveRefusesEditedPath),
        ("path_length_limit", PathLengthLimit),
    };

    // Writes a one-entry archive whose path blob is then overwritten, same length, with bad (any bytes),
    // and the trailer hash sealed again, so only the path rule can refuse it.
    static void ForgePath(string f, byte[] bad)
    {
        MakeRaw(f, (new string('x', bad.Length), "d"));
        Patch(f, (_, _) => { }, b => bad.CopyTo(b, (int)U64(b, HPathOffset)));
    }

    static void ExpectPathRefused(string f, byte[] bad, string phrase)
    {
        ForgePath(f, bad);
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "corrupt archive: invalid entry path");
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), phrase);
    }

    static void PathOpenRejectsForbiddenBytes(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        void Case(string path, string phrase)
        {
            try { ExpectPathRefused(f, Bytes(path), phrase); }
            catch (Exception ex) { throw new Exception($"path '{path.Replace('\0', '?')}': {ex.Message}"); }
        }
        Case("a\\b", "it contains '\\' (the separator is '/')");
        Case("a:b", "it contains ':'");
        Case("C:/x", "it contains ':'");
        Case("a\u0000b", "it contains a control character");
        Case("a\u0001b", "it contains a control character");
        Case("a\tb", "it contains a control character");
        Case("a\nb", "it contains a control character");
        Case("a\u001fb", "it contains a control character");
        Case("a\u007fb", "it contains a control character");
        // Not UTF-8: a lone continuation byte, a truncated sequence, an overlong form, a UTF-8 encoded surrogate.
        ExpectPathRefused(f, new byte[] { 0x61, 0x80, 0x62 }, "it is not valid UTF-8");
        ExpectPathRefused(f, new byte[] { 0x61, 0xE2, 0x82 }, "it is not valid UTF-8");
        ExpectPathRefused(f, new byte[] { 0x61, 0xC0, 0xAF }, "it is not valid UTF-8");
        ExpectPathRefused(f, new byte[] { 0xED, 0xA0, 0x80, 0x61 }, "it is not valid UTF-8");
        // A forbidden byte is reported before invalid UTF-8 (the order Problem documents).
        ExpectPathRefused(f, new byte[] { 0x80, 0x5C }, "it contains '\\'");
    }

    static void PathOpenRejectsBadSegments(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        void Case(string path, string phrase)
        {
            try { ExpectPathRefused(f, Bytes(path), phrase); }
            catch (Exception ex) { throw new Exception($"path '{path}': {ex.Message}"); }
        }
        const string empty = "it has an empty segment (a leading, trailing or doubled '/')";
        Case("a//b", empty);
        Case("/abc", empty);
        Case("abc/", empty);
        Case("//", empty);
        const string dots = "it has a '.' or '..' segment";
        Case("./a", dots);
        Case("a/.", dots);
        Case("a/./b", dots);
        Case("..", dots);
        Case("../x", dots);
        Case("a/../b", dots);
        const string end = "a segment ends in '.' or ' '";
        Case("abc.", end);
        Case("abc ", end);
        Case("a/b./c", end);
        Case("a/b /c", end);
        Case("a/...", end);
        Case("x. ", end);
        // The check applies to every segment, not only the last.
        Case("dir /file", end);
        // Trailing dot or space before an extension is only a problem at the end of a segment.
        string ok = Path.Combine(dir, "ok.hba");
        MakeRaw(ok, ("a .b", "1"), ("c. d", "2"), ("..e", "3"), ("f..g", "4"));
        using var re = Archive.Open(ok);
        Check(re.Count == 4, "'a .b', 'c. d', '..e' and 'f..g' are valid");
    }

    static void PathOpenRejectsDeviceNames(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        const string device = "a segment is a reserved device name";
        var names = new[]
        {
            "con", "CON", "Con", "prn", "PRN", "aux", "AUX", "nul", "NUL", "NuL",
            "com1", "COM1", "com5", "COM9", "lpt1", "LPT1", "lpt9", "Lpt3",
            "aux.txt", "CON.tar.gz", "nul.x", "prn.", // "prn." ends in '.', reported first as such
            "CON .txt", "nul .x", "aux  .y", // trailing spaces of the stem are ignored
            "com\u00B9", "LPT\u00B2", "com\u00B3.dat", "LPT\u00B9 .log", // superscript 1, 2, 3
            "dir/aux", "a/b/NUL.txt", "con/x",
        };
        foreach (string name in names)
        {
            string phrase = name == "prn." ? "a segment ends in '.' or ' '" : device;
            try { ExpectPathRefused(f, Bytes(name), phrase); }
            catch (Exception ex) { throw new Exception($"name '{name}': {ex.Message}"); }
        }
    }

    static void PathOpenRejectsEmptyPath(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        MakeRaw(f, ("abc", "d"));
        Patch(f, (b, i) => Put16(b, i + 52, 0)); // path_length 0
        Throws<InvalidDataException>(() => Archive.Open(f).Dispose(), "corrupt archive: invalid entry path '': the path is empty");
    }

    static void PathValidNamesRoundTrip(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        // Names that look like device names but are not, other near misses, and non-ASCII.
        var names = new[]
        {
            "console", "com10", "com0", "lpt0", "comm", "cons", "au", "null", "conx.txt", "a.con", "xcon", "a/com10/b",
            "COM\u2074", "lpt\u00B9x", "com\u00B4", "con\u00B9", // superscript four is not a port; con takes no superscript
            ".hidden", "..a", "a b/c d", "a.b/c..d", "dir/.cfg", "Z",
            "\u00FCn\u00EF/\u65E5\u672C/\U0001F600.png", "\U0001F600", // a surrogate pair is valid
        };
        using (var arc = new Archive())
        {
            foreach (string n in names) arc.Add(new Entry { Path = n, Raw = Bytes(n) });
            arc.Save(f);
        }
        using var re = Archive.Open(f);
        Check(re.Count == names.Length, $"all {names.Length} names stored");
        foreach (string n in names) Check(re.Find(n) != null && Text(re.Find(n)!.Raw) == n, $"'{n}' reads back");
        Check(re.Verify().Count == 0, "verify");
    }

    static void PathAddRefusesInvalid(string dir)
    {
        using var arc = new Archive();
        void Add(string path) => arc.Add(new Entry { Path = path, Raw = Bytes("x") });
        void Refused(string path, string phrase)
        {
            try { Throws<ArgumentException>(() => Add(path), phrase); }
            catch (Exception ex) { throw new Exception($"path '{path}': {ex.Message}"); }
            Check(arc.Count == 0, $"'{path}' was not added");
        }
        Throws<ArgumentException>(() => Add(""), "entry path is empty");
        Refused("a\\b", "invalid entry path 'a\\b': it contains '\\'");
        Refused("a:b", "invalid entry path 'a:b': it contains ':'");
        Refused("/a", "empty segment");
        Refused("a/", "empty segment");
        Refused("a//b", "empty segment");
        Refused(".", "'.' or '..'");
        Refused("..", "'.' or '..'");
        Refused("a/./b", "'.' or '..'");
        Refused("a/../b", "'.' or '..'");
        Refused("x ", "ends in '.' or ' '");
        Refused("x.", "ends in '.' or ' '");
        Refused("CON", "reserved device name");
        Refused("a/NUL.txt", "reserved device name");
        Refused("CON .txt", "reserved device name");
        Refused("com\u00B9", "reserved device name");
        Refused("lpt\u00B3.x", "reserved device name");
        Refused("a\uD800", "unpaired surrogate");
        Refused("\uDC00", "unpaired surrogate");
        Refused("\uDC00\uD800", "unpaired surrogate");
        // A control character is shown as '?' so the message stays one line.
        var ex = Catch<ArgumentException>(() => Add("a\u0001b\nc"));
        Check(ex.Message.Contains("invalid entry path 'a?b?c'", StringComparison.Ordinal) && !ex.Message.Contains('\n'), $"printable: '{ex.Message}'");
        Throws<ArgumentException>(() => arc.AddWhiteout("a:b"), "invalid entry path");
        Throws<ArgumentException>(() => arc.AddWhiteout("CON"), "reserved device name");
        Check(arc.Count == 0, "no whiteout added either");
    }

    static void PathMoveRefusesInvalid(string dir)
    {
        using var arc = new Archive();
        arc.Add(new Entry { Path = "dir/a", Raw = Bytes("1") });
        arc.Add(new Entry { Path = "dir/b", Raw = Bytes("2") });
        foreach (string target in new[] { "a:b", "x\\y", "CON", "com\u00B2", "t/", "/t", "t.", "a/../b", "\uD800" })
        {
            try { Catch<ArgumentException>(() => arc.Move("dir", target)); }
            catch (Exception ex) { throw new Exception($"move to '{target}': {ex.Message}"); }
        }
        Check(arc.Find("dir/a") != null && arc.Find("dir/b") != null && arc.Count == 2, "a refused move changes nothing");
        Check(arc.Move("dir", "moved") == 2 && arc.Find("moved/a") != null, "a valid move still works");
    }

    static void PathSaveRefusesSurrogates(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        // Add refuses a lone surrogate, but Entry.Path is settable after Add: Save must refuse it too, and
        // before anything is written (the UTF-8 encoder would write U+FFFD in its place).
        foreach (string bad in new[] { "a\uD800", "\uDC00x", "a\uD800b", "\uDC00\uD800" })
        {
            using var arc = new Archive();
            var e = new Entry { Path = "fine", Raw = Bytes("x") };
            arc.Add(e);
            e.Path = bad;
            var ex = Catch<InvalidOperationException>(() => arc.Save(f));
            Check(ex.Message.Contains("invalid entry path", StringComparison.Ordinal) &&
                  ex.Message.Contains("unpaired surrogate", StringComparison.Ordinal), $"'{ex.Message}'");
            Check(!File.Exists(f) && !File.Exists(f + ".tmp"), "nothing written");
        }
        // A well-formed pair saves.
        using var ok = new Archive();
        ok.Add(new Entry { Path = "\U0001F680/\uD83D\uDE00", Raw = Bytes("x") });
        ok.Save(f);
        using var re = Archive.Open(f);
        Check(re.Find("\U0001F680/\U0001F600") != null, "a surrogate pair round trips as one code point");
    }

    static void PathSaveRefusesEditedPath(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        foreach (string bad in new[] { "a:b", "a\\b", "CON", "a/", "x ", "a/../b" })
        {
            using var arc = new Archive();
            var e = new Entry { Path = "fine", Raw = Bytes("x") };
            arc.Add(e);
            e.Path = bad;
            Throws<InvalidOperationException>(() => arc.Save(f), "invalid entry path");
            Check(!File.Exists(f) && !File.Exists(f + ".tmp"), $"'{bad}': nothing written");
        }
    }

    static void PathLengthLimit(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        // path_length is a u16: 65535 bytes is the most a record holds, and a longer path is refused, not truncated.
        string longest = new('a', ushort.MaxValue);
        using (var arc = new Archive())
        {
            arc.Add(new Entry { Path = longest, Raw = Bytes("x") });
            arc.Save(f);
        }
        using (var re = Archive.Open(f)) Check(re.Find(longest) != null, "65535 bytes round trips");
        string g = Path.Combine(dir, "b.hba");
        using var big = new Archive();
        big.Add(new Entry { Path = new string('a', 65536), Raw = Bytes("x") });
        Throws<InvalidOperationException>(() => big.Save(g), "entry path is 65536 bytes long");
        // Counted in UTF-8 bytes, not chars: 32768 two-byte characters.
        using var wide = new Archive();
        wide.Add(new Entry { Path = new string('\u00E9', 32768), Raw = Bytes("x") });
        Throws<InvalidOperationException>(() => wide.Save(g), "entry path is 65536 bytes long");
        Check(!File.Exists(g) && !File.Exists(g + ".tmp"), "nothing written");
    }
}
