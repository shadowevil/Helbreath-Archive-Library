using System.Diagnostics;
using Hba.Core;

// hbacs behaviours that live in the tool, not in Hba.Core: extract-all's escape, link and verify-first rules
// (spec sect. 6, HBA-0065), the wrong-key refusal of every command (HBA-0061), and the finish-save hint.
// The built hbacs.dll of the same configuration is run as a process; the project builds it first.

static partial class Tests
{
    static IEnumerable<(string, Action<string>)> CliTests() => new (string, Action<string>)[]
    {
        ("cli_extract_all_writes_and_skips_whiteouts", CliExtractAllWritesAndSkipsWhiteouts),
        ("cli_extract_all_verifies_first", CliExtractAllVerifiesFirst),
        ("cli_extract_all_refuses_escaping_paths", CliExtractAllRefusesEscapingPaths),
        ("cli_extract_all_refuses_a_link", CliExtractAllRefusesALink),
        ("cli_wrong_key_refused_on_every_command", CliWrongKeyRefusedOnEveryCommand),
        ("cli_finish_save_hint", CliFinishSaveHint),
    };

    // hbacs.dll next to this build: ..\..\..\..\Hba.Cli\bin\<config>\net8.0 from bin\<config>\net8.0\.
    static string HbacsDll()
    {
        string baseDir = AppContext.BaseDirectory.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        string config = Path.GetFileName(Path.GetDirectoryName(baseDir)!);
        string dll = Path.GetFullPath(Path.Combine(baseDir, "..", "..", "..", "..", "Hba.Cli", "bin", config, "net8.0", "hbacs.dll"));
        Check(File.Exists(dll), $"hbacs.dll not found at {dll} (build the Hba.Cli project)");
        return dll;
    }

    static (int Exit, string Out, string Err) Hbacs(params string[] args)
    {
        var psi = new ProcessStartInfo("dotnet")
        {
            RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false, CreateNoWindow = true,
        };
        psi.ArgumentList.Add(HbacsDll());
        foreach (string a in args) psi.ArgumentList.Add(a);
        using var p = Process.Start(psi)!;
        var err = p.StandardError.ReadToEndAsync();
        string output = p.StandardOutput.ReadToEnd();
        p.WaitForExit();
        return (p.ExitCode, output, err.Result);
    }

    static void CliExtractAllWritesAndSkipsWhiteouts(string dir)
    {
        string f = Path.Combine(dir, "a.hba"), outDir = Path.Combine(dir, "out");
        Make(f, new[] { "gone" }, ("a/b.txt", "bee"), ("c.txt", "sea"));
        var r = Hbacs("extract-all", f, outDir);
        Check(r.Exit == 0 && r.Out.Contains("extracted 2 entries", StringComparison.Ordinal), $"exit {r.Exit}: {r.Out}{r.Err}");
        Check(File.ReadAllText(Path.Combine(outDir, "a", "b.txt")) == "bee" && File.ReadAllText(Path.Combine(outDir, "c.txt")) == "sea", "files written");
        Check(!File.Exists(Path.Combine(outDir, "gone")), "a whiteout is skipped");
    }

    static void CliExtractAllVerifiesFirst(string dir)
    {
        string f = Path.Combine(dir, "a.hba"), outDir = Path.Combine(dir, "out");
        MakeRaw(f, ("abc", "payload"), ("def", "other"), ("sub/ghi", "third"));
        Raw(f, b => b[(int)Format.FirstDataOffset] ^= 0x01); // one entry's payload
        var r = Hbacs("extract-all", f, outDir);
        Check(r.Exit == 1 && r.Err.Contains("extract-all of", StringComparison.Ordinal) && r.Err.Contains("refused", StringComparison.Ordinal), $"exit {r.Exit}: {r.Err}");
        Check(!Directory.Exists(outDir) || Directory.GetFileSystemEntries(outDir).Length == 0, "nothing written, not even folders");
    }

    static void CliExtractAllRefusesEscapingPaths(string dir)
    {
        // An escaping path cannot be added or opened, so forge it into the path blob of an archive; the open
        // refuses it and extract-all writes nothing, inside or outside the output folder.
        string f = Path.Combine(dir, "a.hba"), outDir = Path.Combine(dir, "out", "deep");
        foreach (string bad in new[] { "../x", "..\\x", "a/../../x", "/abs", "C:/x", "a/..", "x/.." })
        {
            ForgePath(f, Bytes(bad));
            var r = Hbacs("extract-all", f, outDir);
            Check(r.Exit == 1 && r.Err.Contains("corrupt archive: invalid entry path", StringComparison.Ordinal), $"'{bad}': exit {r.Exit}: {r.Err}");
            Check(!Directory.Exists(outDir) && !File.Exists(Path.Combine(dir, "x")) && !File.Exists(Path.Combine(dir, "out", "x")),
                $"'{bad}': nothing written");
        }
    }

    static void CliExtractAllRefusesALink(string dir)
    {
        if (!OperatingSystem.IsWindows()) return; // the junction is made with mklink
        string f = Path.Combine(dir, "a.hba"), outDir = Path.Combine(dir, "out");
        string elsewhere = Path.Combine(dir, "elsewhere"), link = Path.Combine(outDir, "sub");
        Make(f, ("sub/f.txt", "inside"), ("other.txt", "other"));
        Directory.CreateDirectory(elsewhere);
        Directory.CreateDirectory(outDir);
        var psi = new ProcessStartInfo("cmd.exe") { RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false, CreateNoWindow = true };
        psi.Arguments = $"/c mklink /J \"{link}\" \"{elsewhere}\""; // one string: ArgumentList would escape the quotes
        using (var p = Process.Start(psi)!)
        {
            string said = p.StandardOutput.ReadToEnd() + p.StandardError.ReadToEnd();
            p.WaitForExit();
            if (p.ExitCode != 0)
            {
                Console.WriteLine($"  (skipped: mklink /J failed: {said.Trim()})");
                return;
            }
        }
        try
        {
            var r = Hbacs("extract-all", f, outDir);
            Check(r.Exit == 1 && r.Err.Contains($"refused: '{link}' (on the way to entry 'sub/f.txt') is a link", StringComparison.Ordinal), $"exit {r.Exit}: {r.Err}");
            Check(Directory.GetFileSystemEntries(elsewhere).Length == 0, "nothing was written through the junction");
            Check(!File.Exists(Path.Combine(outDir, "other.txt")), "refused before the first write");
        }
        finally
        {
            Directory.Delete(link); // the junction only, never its target
        }
    }

    static void CliWrongKeyRefusedOnEveryCommand(string dir)
    {
        string f = Path.Combine(dir, "a.hba"), key = Path.Combine(dir, "k.key"), wrong = Path.Combine(dir, "w.key");
        byte[] k = new byte[32], w = new byte[32];
        new Random(8).NextBytes(k);
        new Random(9).NextBytes(w);
        File.WriteAllBytes(key, k);
        File.WriteAllBytes(wrong, w);
        using (var arc = new Archive { Encryption = EncryptionAlgo.Aes256Gcm })
        {
            arc.Add(new Entry { Path = "dir/a", Raw = Bytes("alpha") });
            arc.Add(new Entry { Path = "b", Raw = Bytes("bravo") });
            arc.Save(f, k);
        }
        string input = Path.Combine(dir, "in.bin");
        File.WriteAllText(input, "new");
        byte[] before = File.ReadAllBytes(f);
        var commands = new string[][]
        {
            new[] { "list", f }, new[] { "tree", f }, new[] { "inspect", f, "b" }, new[] { "stats", f }, new[] { "verify", f },
            new[] { "extract", f, "b", Path.Combine(dir, "o1") }, new[] { "extract-all", f, Path.Combine(dir, "o2") },
            new[] { "add", f, "c", input }, new[] { "remove", f, "b" }, new[] { "move", f, "dir", "moved" },
            new[] { "compact", f }, new[] { "split", f, "--part-size", "0" }, new[] { "whiteout", f, "b" },
            new[] { "train-dict", f },
        };
        foreach (var cmd in commands)
        {
            var r = Hbacs(cmd.Concat(new[] { "--keyfile", wrong }).ToArray());
            Check(r.Exit == 1 && r.Err.Contains($"error: wrong key for {f}", StringComparison.Ordinal), $"{cmd[0]}: exit {r.Exit}: {r.Err}");
            Check(!r.Err.Contains("finish-save", StringComparison.Ordinal), $"{cmd[0]}: a wrong key is not an interrupted save");
        }
        Check(File.ReadAllBytes(f).SequenceEqual(before) && Directory.GetFiles(dir).Length == 4, "no command changed or wrote anything");
        Check(!File.Exists(Path.Combine(dir, "o1")) && !Directory.Exists(Path.Combine(dir, "o2")), "no output");
        // The right key works through the same path.
        var ok = Hbacs("verify", f, "--keyfile", key);
        Check(ok.Exit == 0, $"verify with the right key: {ok.Out}{ok.Err}");
    }

    static void CliFinishSaveHint(string dir)
    {
        string f = Path.Combine(dir, "a.hba");
        MakeRaw(f, ("abc", "payload"));
        Raw(f, b => b[(int)Format.FirstDataOffset] ^= 0x01);
        Touch(f + ".tmp");
        var r = Hbacs("verify", f);
        Check(r.Exit != 0 && r.Err.Contains($"hint: '.tmp' files next to this archive may finish an interrupted save; run: finish-save {f}", StringComparison.Ordinal) ||
              r.Out.Contains("finish-save", StringComparison.Ordinal), $"exit {r.Exit}: {r.Out}{r.Err}");
        // Without a .tmp there is no hint.
        File.Delete(f + ".tmp");
        var plain = Hbacs("verify", f);
        Check(!plain.Err.Contains("finish-save", StringComparison.Ordinal) && !plain.Out.Contains("finish-save", StringComparison.Ordinal), "no hint without a .tmp");
    }
}
