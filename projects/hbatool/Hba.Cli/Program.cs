using System.Text;
using System.Text.Json;
using Hba.Core;

// hbacs - the C# headless tool for .hba archives, built on Hba.Core (the independent C#
// implementation of the format). Mirrors the C++ hbacli command set and doubles as the
// cross-language validator: it reads archives the C++ tool wrote and writes archives the
// C++ tool reads.

const string usage = """
hbacs - .hba archive tool (C# implementation)

Usage:
  hbacs create   <archive.hba> [--encrypt] [--keyfile <k>]
  hbacs genkey   <keyfile>
  hbacs peek     <archive.hba> [--json]
  hbacs add      <archive.hba> <path> <file> [--type data|image|spritesheet|audio] [--keyfile <k>]
  hbacs list     <archive.hba> [--json] [--keyfile <k>]
  hbacs tree     <archive.hba> [--keyfile <k>]
  hbacs inspect  <archive.hba> <path> [--json] [--keyfile <k>]
  hbacs extract  <archive.hba> <path> <outfile> [--keyfile <k>]
  hbacs remove   <archive.hba> <path> [<path> ...] [--keyfile <k>]
  hbacs train-dict <archive.hba> [--capacity <bytes>] [--keyfile <k>]
  hbacs stats    <archive.hba> [--json] [--keyfile <k>]
  hbacs verify   <archive.hba> [--json] [--keyfile <k>]
  hbacs split    <archive.hba> --part-size <bytes> [--keyfile <k>]
  hbacs finish-save <archive.hba> [--json] [--keyfile <k>]
  hbacs convert-client <client-root> <out-root> [--level N] [--part-mb N] [--no-split]

'peek' reads only the header (no key needed): a hint of what the file is, not a check; open is authoritative.
Every command that saves keeps a spanned set spanned at its recorded part size; 'split' changes
the part size ('--part-size 0' writes one file). 'finish-save' completes a save that was
interrupted between its file swaps, from the '.tmp' files it kept, once they verify.

A command that saves checks every entry it carries over and refuses, changing nothing, if any is
corrupt; it names each one. 'remove' takes several paths, so all of them can be removed in one save.
On an encrypted archive, list, tree, inspect, stats and verify check the key first and refuse a
wrong one ('error: wrong key for <archive>', exit 1).
Any command takes --profile: it prints where a save's time went (to stderr).
""";

const int DefaultDictionaryCapacity = 112640;

var jsonOpts = new JsonSerializerOptions { WriteIndented = true };

// Commands whose failure on an archive gets the finish-save hint when '.tmp' files stand next to it.
string[] archiveCommands = { "add", "list", "tree", "inspect", "extract", "remove", "train-dict", "stats", "verify", "split" };

if (args.Length == 0)
{
    Console.WriteLine(usage);
    return 1;
}

bool profile = HasFlag(args, "--profile");
long profileStart = System.Diagnostics.Stopwatch.GetTimestamp();
if (profile) Profile.Enabled = true;

try
{
    string command = args[0];
    byte[] key = LoadKey(args);
    bool json = HasFlag(args, "--json");

    switch (command)
    {
        case "genkey" when args.Length >= 2:
            File.WriteAllBytes(args[1], Codec.RandomBytes(Format.AeadKeySize));
            Console.WriteLine($"wrote {Format.AeadKeySize}-byte key to {args[1]}");
            return 0;

        // peek reads only the 128-byte header: no key, no footer, no trailer. A file that is not an
        // archive prints is_archive false and exits 0; a file it cannot read is an error (exit 1).
        case "peek" when args.Length >= 2:
        {
            var h = Archive.PeekHeader(args[1]);
            if (json)
            {
                Console.WriteLine(JsonSerializer.Serialize(new
                {
                    is_archive = h.IsArchive, encrypted = h.Encrypted, has_dictionary = h.HasDictionary,
                    any_entry_encrypted = h.AnyEntryEncrypted, version_minor = (int)h.VersionMinor
                }, jsonOpts));
                return 0;
            }
            Console.WriteLine($"is_archive:          {(h.IsArchive ? "yes" : "no")}");
            if (h.IsArchive)
            {
                Console.WriteLine($"encrypted:           {(h.Encrypted ? "yes" : "no")}");
                Console.WriteLine($"has_dictionary:      {(h.HasDictionary ? "yes" : "no")}");
                Console.WriteLine($"any_entry_encrypted: {(h.AnyEntryEncrypted ? "yes" : "no")}");
                Console.WriteLine($"version_minor:       {h.VersionMinor}");
            }
            return 0;
        }

        case "create" when args.Length >= 2:
        {
            var arc = new Archive();
            bool encrypt = HasFlag(args, "--encrypt");
            if (encrypt)
            {
                if (key.Length == 0) throw new InvalidOperationException("--encrypt requires --keyfile (see 'genkey')");
                arc.Encryption = EncryptionAlgo.Aes256Gcm;
            }
            arc.Save(args[1], key);
            Console.WriteLine($"created {args[1]}{(encrypt ? " [encrypted]" : "")} (uuid {ToHex(arc.Uuid)})");
            return 0;
        }

        case "add" when args.Length >= 4:
        {
            using var arc = Archive.Open(args[1], key);
            var type = ParseType(OptionValue(args, "--type") ?? "data");
            var e = new Entry { Path = args[2], Raw = File.ReadAllBytes(args[3]), Type = type };
            switch (type)
            {
                case EntryType.Image: e.Image = new ImageMeta(); break;
                case EntryType.Spritesheet: e.Sheet = new SpritesheetMeta(); break;
                case EntryType.Audio: e.Audio = new AudioMeta(); e.Compress = false; break;
            }
            long size = e.Raw.Length;
            if (arc.Contains(e.Path)) arc.Remove(e.Path);
            arc.Add(e);
            int level = int.TryParse(OptionValue(args, "--level"), out int lv) ? lv : Format.ZstdLevel;
            arc.Save(args[1], key, level);
            Console.WriteLine($"added {args[2]} ({type.ToString().ToLowerInvariant()}, {size} bytes)");
            return 0;
        }

        // list, inspect and stats (and tree) read only the directory: Archive.Open reads the header,
        // footer and trailer, and RawSize, StoredSize and the flags come from the index records, so
        // no payload is read or decoded and one corrupt entry cannot abort them. verify and extract
        // are the commands that read payloads. On an encrypted archive, list, tree, inspect, stats and
        // verify first check the key (OpenKeyChecked: a few small blobs' AEAD tags) and refuse a wrong one.
        case "list" when args.Length >= 2:
        {
            using var arc = OpenKeyChecked(args[1], key);
            if (json)
            {
                var rows = arc.Entries().Select(e => new
                {
                    path = e.Path, type = TypeName(e.Type), raw = (long)e.RawSize,
                    stored = e.StoredSize, flags = Format.FlagLetters(e.OnDiskFlags), content_hash = ToHex(e.ContentHash)
                });
                Console.WriteLine(JsonSerializer.Serialize(rows, jsonOpts));
                return 0;
            }
            Console.WriteLine($"{arc.Count} entries");
            Console.WriteLine($"  {"type",-12} {"raw",10} {"stored",10} {"flags",6}  path");
            foreach (var e in arc.Entries())
                Console.WriteLine($"  {TypeName(e.Type),-12} {e.RawSize,10} {e.StoredSize,10} {Format.FlagLetters(e.OnDiskFlags),6}  {e.Path}");
            return 0;
        }

        case "tree" when args.Length >= 2:
        {
            using var arc = OpenKeyChecked(args[1], key);
            Console.WriteLine(Path.GetFileName(args[1]));
            PrintTree(arc);
            return 0;
        }

        case "inspect" when args.Length >= 3:
        {
            using var arc = OpenKeyChecked(args[1], key);
            var e = arc.Find(args[2]);
            if (e == null) { Console.Error.WriteLine($"not found: {args[2]}"); return 1; }
            if (json)
            {
                Console.WriteLine(JsonSerializer.Serialize(new
                {
                    path = e.Path, type = TypeName(e.Type), raw = (long)e.RawSize, stored = e.StoredSize,
                    flags = Format.FlagLetters(e.OnDiskFlags), content_hash = ToHex(e.ContentHash), meta = MetaObject(e)
                }, jsonOpts));
                return 0;
            }
            Console.WriteLine($"path:         {e.Path}");
            Console.WriteLine($"type:         {TypeName(e.Type)}");
            Console.WriteLine($"raw size:     {e.RawSize} bytes");
            Console.WriteLine($"stored size:  {e.StoredSize} bytes ({Format.FlagLetters(e.OnDiskFlags)})");
            Console.WriteLine($"content_hash: {ToHex(e.ContentHash)}");
            if (e.Type == EntryType.Spritesheet && e.Sheet != null)
            {
                Console.WriteLine($"sheet:        {e.Sheet.SheetW}x{e.Sheet.SheetH}  ({e.Sheet.Frames.Count} frames)");
                for (int i = 0; i < e.Sheet.Frames.Count; i++)
                {
                    var f = e.Sheet.Frames[i];
                    Console.WriteLine($"  [{i,3}] x={f.X} y={f.Y} w={f.W} h={f.H} pivot=({f.PivotX},{f.PivotY})");
                }
            }
            return 0;
        }

        case "extract" when args.Length >= 4:
        {
            using var arc = Archive.Open(args[1], key);
            var e = arc.Find(args[2]);
            if (e == null) { Console.Error.WriteLine($"not found: {args[2]}"); return 1; }
            var dir = Path.GetDirectoryName(Path.GetFullPath(args[3]));
            if (dir != null) Directory.CreateDirectory(dir);
            File.WriteAllBytes(args[3], e.Raw);
            Console.WriteLine($"extracted {args[2]} -> {args[3]} ({e.Raw.Length} bytes)");
            return 0;
        }

        case "remove" when args.Length >= 3:
        {
            // Every path after the archive is removed in one save. All of them must exist: a missing
            // one fails the command before anything is saved. A path given twice is removed once.
            var paths = new List<string>();
            for (int i = 2; i < args.Length; i++)
            {
                if (args[i] == "--keyfile") { i++; continue; }
                if (args[i] == "--profile") continue;
                if (!paths.Contains(args[i])) paths.Add(args[i]);
            }
            if (paths.Count == 0) { Console.WriteLine(usage); return 1; }
            using var arc = Archive.Open(args[1], key);
            var missing = paths.Where(p => !arc.Contains(p)).ToList();
            if (missing.Count > 0)
            {
                foreach (string p in missing) Console.Error.WriteLine($"not found: {p}");
                return 1;
            }
            foreach (string p in paths) arc.Remove(p);
            arc.Save(args[1], key);
            foreach (string p in paths) Console.WriteLine($"removed {p}");
            return 0;
        }

        case "train-dict" when args.Length >= 2:
        {
            using var arc = Archive.Open(args[1], key);
            int capacity = int.TryParse(OptionValue(args, "--capacity"), out int c) ? c : DefaultDictionaryCapacity;
            int size = arc.TrainDictionary(capacity);
            // A save alone would encode again only the entries compressed with the dictionary this
            // replaces (spec sect. 8) and copy the rest; recompress puts every entry through the new one.
            arc.Save(args[1], key, recompress: true);
            Console.WriteLine(size == 0
                ? "no dictionary trained (corpus too small); archive left without one"
                : $"trained a {size}-byte dictionary and recompressed the archive");
            return 0;
        }

        case "stats" when args.Length >= 2:
        {
            using var arc = OpenKeyChecked(args[1], key);
            long raw = 0, stored = 0; int compressed = 0, encrypted = 0;
            foreach (var e in arc.Entries())
            {
                raw += (long)e.RawSize; stored += (long)e.StoredSize;
                if ((e.OnDiskFlags & Format.EntryFlagZstd) != 0) compressed++;
                if ((e.OnDiskFlags & Format.EntryFlagEncrypted) != 0) encrypted++;
            }
            double ratio = raw > 0 ? (double)stored / raw : 1.0;
            bool isEnc = arc.Encryption != EncryptionAlgo.None;
            if (json)
            {
                Console.WriteLine(JsonSerializer.Serialize(new
                {
                    entries = arc.Count, raw_bytes = raw, stored_bytes = stored, ratio,
                    compressed_entries = compressed, encrypted = isEnc, encrypted_entries = encrypted,
                    dictionary_bytes = arc.Dictionary.Count
                }, jsonOpts));
                return 0;
            }
            Console.WriteLine($"entries:      {arc.Count}");
            Console.WriteLine($"raw bytes:    {raw}");
            Console.WriteLine($"stored bytes: {stored}");
            Console.WriteLine($"ratio:        {ratio:0.000} ({compressed} compressed)");
            Console.WriteLine($"dictionary:   {arc.Dictionary.Count} bytes");
            Console.WriteLine($"encryption:   {(isEnc ? "aes-256-gcm" : "none")}");
            return 0;
        }

        case "verify" when args.Length >= 2:
        {
            using var arc = OpenKeyChecked(args[1], key);
            // Open validates the header, the trailer hash and the dictionary's AEAD tag, and the key
            // check refuses a wrong key before any entry is reported against it. Verify then
            // streams the entries one at a time (range, AEAD tag, zstd frame, content hash) and
            // records each failure against its entry, so the scan reports every bad entry instead
            // of stopping at the first (spec sect. 4).
            var failures = arc.Verify();
            var bad = failures.Select(f => f.Path).ToList();
            if (json)
            {
                Console.WriteLine(JsonSerializer.Serialize(new
                {
                    entries = arc.Count, ok = bad.Count == 0, mismatched = bad,
                    failures = failures.Select(f => new { path = f.Path, error = f.Error })
                }, jsonOpts));
                if (bad.Count > 0) PrintFinishSaveHint(Console.Error, args[1]); // stdout stays JSON
                return bad.Count == 0 ? 0 : 1;
            }
            if (bad.Count == 0) { Console.WriteLine($"OK - {arc.Count} entries, trailer + all content hashes valid"); return 0; }
            Console.WriteLine($"FAIL - {bad.Count} of {arc.Count} entries failed verification:");
            foreach (var f in failures) Console.WriteLine($"  {f.Path}: {f.Error}");
            PrintFinishSaveHint(Console.Out, args[1]);
            return 1;
        }

        case "split" when args.Length >= 2:
        {
            // Re-saves the archive at a new part size: a spanned set at that cap, or one file for 0
            // (sidecars removed). The only command that changes a set's shape (spec sect. 8).
            string? sizeText = OptionValue(args, "--part-size");
            if (sizeText == null || !long.TryParse(sizeText, out long partSize) || partSize < 0)
            {
                Console.Error.WriteLine("error: split needs --part-size <bytes> (0 writes a single file)");
                return 1;
            }
            if (partSize > uint.MaxValue)
            {
                Console.Error.WriteLine($"error: --part-size {partSize} is above {uint.MaxValue}, the largest part_size_bytes the parts table records (a u32)");
                return 1;
            }
            using var arc = Archive.Open(args[1], key);
            var files = arc.SaveSplit(args[1], partSize == 0 ? long.MaxValue : partSize, key);
            Console.WriteLine(files.Count == 1
                ? $"saved {args[1]} as one file ({new FileInfo(files[0]).Length} bytes)"
                : $"saved {args[1]} as {files.Count} files at a {partSize}-byte cap: " +
                  string.Join(", ", files.Select(f => $"{Path.GetFileName(f)} ({new FileInfo(f).Length})")));
            return 0;
        }

        case "finish-save" when args.Length >= 2:
        {
            // The explicit roll-forward of an interrupted save (spec sect. 8). A refusal changes nothing
            // and exits 1 with its reason; a failed swap or final verify throws (the error line below,
            // no JSON), and running finish-save again completes it.
            var result = Archive.FinishSave(args[1], key);
            string? reason = result.Reason switch
            {
                null => null,
                FinishSaveRefusal.NoTmp => "no-tmp",
                FinishSaveRefusal.CurrentSetVerifies => "current-set-verifies",
                FinishSaveRefusal.CandidatesInvalid => "candidates-invalid",
                FinishSaveRefusal.KeyRequired => "key-required",
                _ => throw new InvalidOperationException($"unknown refusal {result.Reason}"),
            };
            if (json)
            {
                Console.WriteLine(JsonSerializer.Serialize(new
                {
                    ok = result.Finished, finished = result.Finished,
                    swapped = result.Swapped.Select(Path.GetFileName), removed = result.Removed.Select(Path.GetFileName), reason
                }, jsonOpts));
                return result.Finished ? 0 : 1;
            }
            if (!result.Finished)
            {
                Console.Error.WriteLine($"finish-save refused ({reason}): {result.Detail}");
                return 1;
            }
            foreach (var f in result.Swapped) Console.WriteLine($"  swapped {Path.GetFileName(f)}.tmp -> {Path.GetFileName(f)}");
            foreach (var f in result.Removed) Console.WriteLine($"  removed {Path.GetFileName(f)}");
            Console.WriteLine($"finished {args[1]}: {result.Swapped.Count} swapped, {result.Removed.Count} removed, verify OK");
            return 0;
        }

#if DEBUG
        case "demo" when args.Length >= 2:
        {
            var arc = new Archive();
            string demoJson = "{\n  \"title\": \"HBA demo archive\",\n  \"frames\": 4,\n  \"tip\": \"select the spritesheet to see the frame + pivot overlay; scroll to zoom, drag to pan\"\n}";
            arc.Add(new Entry { Path = "data/config.json", Type = EntryType.Data, Raw = Encoding.UTF8.GetBytes(demoJson) });
            arc.Add(new Entry { Path = "data/notes.txt", Type = EntryType.Data, Raw = Encoding.UTF8.GetBytes("Plain text entries highlight too.\nThis archive was generated by 'hbacs demo'.") });

            const int fw = 64, fh = 64, frames = 4, w = fw * frames, h = fh;
            var rgba = new byte[w * h * 4];
            byte[][] pal = { new byte[] { 210, 90, 85 }, new byte[] { 90, 200, 130 }, new byte[] { 95, 150, 225 }, new byte[] { 220, 185, 95 } };
            for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                int f = x / fw, lx = x % fw;
                bool border = lx == 0 || lx == fw - 1 || y == 0 || y == fh - 1;
                double t = 0.35 + 0.65 * (y / (double)fh);
                int i = (y * w + x) * 4;
                if (border) { rgba[i] = 205; rgba[i + 1] = 200; rgba[i + 2] = 190; }
                else { rgba[i] = (byte)(pal[f][0] * t); rgba[i + 1] = (byte)(pal[f][1] * t); rgba[i + 2] = (byte)(pal[f][2] * t); }
                rgba[i + 3] = 255;
            }
            var sheet = new SpritesheetMeta { SheetW = w, SheetH = h, LogicalW = fw, LogicalH = fh };
            for (int f = 0; f < frames; f++)
                sheet.Frames.Add(new Frame { X = (ushort)(f * fw), Y = 0, W = fw, H = fh, PivotX = (short)(-fw / 2), PivotY = (short)(-fh) });
            arc.Add(new Entry { Path = "sprites/demo/hero", Type = EntryType.Spritesheet, Raw = rgba, Sheet = sheet });

            arc.Add(new Entry { Path = "sound/music/town.ogg", Type = EntryType.Audio, Compress = false,
                Raw = Encoding.ASCII.GetBytes("OggS placeholder"), Audio = new AudioMeta { SampleRate = 44100, Channels = 2, Codec = AudioCodec.OggVorbis } });

            arc.Save(args[1], key);
            Console.WriteLine($"wrote demo archive {args[1]} ({arc.Count} entries)");
            return 0;
        }
#endif

        case "import-items" when args.Length >= 3:
        {
            string clientRoot = args[1]; // e.g. assets/client
            string outPath = args[2];
            var arc = new Archive();

            string itemsJson = Path.Combine(clientRoot, "data", "items.json");
            if (File.Exists(itemsJson))
            {
                arc.Add(new Entry { Path = "data/items.json", Type = EntryType.Data, Raw = File.ReadAllBytes(itemsJson) });
            }

            int sheets = ImportPak(arc, Path.Combine(clientRoot, "sprites", "item_atlases.pak"), "sprites/item_atlases");

            string itemsDir = Path.Combine(clientRoot, "sprites", "items");
            if (Directory.Exists(itemsDir))
            {
                foreach (var pak in Directory.GetFiles(itemsDir, "*.pak").OrderBy(p => p, StringComparer.OrdinalIgnoreCase))
                {
                    string model = Path.GetFileNameWithoutExtension(pak);
                    sheets += ImportPak(arc, pak, $"sprites/items/{model}");
                }
            }

            arc.Save(outPath, key);
            Console.WriteLine($"built {outPath}: {arc.Count} entries ({sheets} sprite sheets)");
            return 0;
        }

        case "convert-client" when args.Length >= 3:
        {
            string client = args[1];
            string outRoot = args[2];
            int level = int.TryParse(OptionValue(args, "--level"), out int lv) ? lv : Format.ZstdLevel;
            int partMb = int.TryParse(OptionValue(args, "--part-mb"), out int pm) ? pm : 99;
            bool noSplit = args.Contains("--no-split");
            long partMax = noSplit ? long.MaxValue : (long)partMb * 1024 * 1024;
            string dataOut = Path.Combine(outRoot, "data");
            Directory.CreateDirectory(dataOut);

            string Sp(string p) => Path.Combine(client, "sprites", p);
            string Dp(string p) => Path.Combine(client, "data", p);
            void Build(string name, Action<Archive> fill)
            {
                var a = new Archive();
                fill(a);
                string outPath = Path.Combine(dataOut, name);
                var files = a.SaveSplit(outPath, partMax, default, level); // no encryption
                long total = files.Sum(f => new FileInfo(f).Length);
                string parts = files.Count > 1 ? $"  ({files.Count} parts)" : "";
                Console.WriteLine($"  {name,-14} {a.Count,5} entries   {total,12:N0} bytes{parts}");
            }

            string splitNote = noSplit ? "no split" : $"<={partMb}MB parts";
            Console.WriteLine($"convert-client {client} -> {outRoot} (level {level}, {splitNote}, no encryption)");

            Build("items.hba", a =>
            {
                AddDataFile(a, Dp("items.json"), "data/items.json");
                ImportPak(a, Sp("item_atlases.pak"), "sprites/item_atlases");
                ImportPakDir(a, Sp("items"), "sprites/items");
            });

            Build("entity.hba", a =>
            {
                AddDataFile(a, Dp("entity_registry.json"), "data/entity_registry.json");
                ImportPakDir(a, Sp("entities"), "sprites/entities");
                foreach (var p in new[] { "body_male", "body_female", "hair_male", "hair_female", "underwear_male", "underwear_female", "equip_doll_male", "equip_doll_female" })
                    ImportPak(a, Sp(p + ".pak"), "sprites/" + p);
            });

            Build("tiles.hba", a =>
            {
                foreach (var j in new[] { "tiles_carnival", "tiles_christmas", "tiles_day_of_dead", "tiles_easter", "tiles_halloween", "map_environments", "light_emitters" })
                    AddDataFile(a, Dp(j + ".json"), "data/" + j + ".json");
                foreach (var p in new[] { "tiles1", "tiles2", "tiles_carnival", "tiles_christmas", "tiles_day_of_dead", "tiles_easter", "tiles_halloween", "objects" })
                    ImportPak(a, Sp(p + ".pak"), "sprites/" + p);
            });

            Build("minimaps.hba", a => ImportPakDir(a, Sp("minimaps"), "sprites/minimaps"));

            Build("sound.hba", a =>
            {
                AddDataFile(a, Dp("sounds.json"), "data/sounds.json");
                AddDataFile(a, Dp("music.json"), "data/music.json");
                foreach (var sub in new[] { "sounds", "music" })
                {
                    string dir = Path.Combine(client, sub);
                    if (Directory.Exists(dir))
                        foreach (var f in Directory.GetFiles(dir).Where(f => !f.EndsWith(".gitkeep", StringComparison.OrdinalIgnoreCase)))
                            AddAudioFile(a, f, $"{sub}/{Path.GetFileName(f)}");
                }
            });

            Build("general.hba", a =>
            {
                AddDataFile(a, Dp("lang.json"), "data/lang.json");
                foreach (var p in new[] { "ui_screens", "ui_widgets", "sprite_fonts", "npc_portraits" })
                    ImportPak(a, Sp(p + ".pak"), "sprites/" + p);
                string fontsDir = Path.Combine(client, "fonts");
                if (Directory.Exists(fontsDir))
                    foreach (var f in Directory.GetFiles(fontsDir, "*.ttf"))
                        AddDataFile(a, f, "fonts/" + Path.GetFileName(f));
            });

            Console.WriteLine("done");
            return 0;
        }

#if DEBUG
        case "splittest" when args.Length >= 2:
        {
            // Round-trips a synthetic archive through SaveSplit at a small cap: verifies every
            // part stays under the cap, every entry survives byte-for-byte across the volume
            // boundaries, and a missing sidecar is reported rather than silently mis-read.
            // Writes test.hba and its parts into the directory given (the caller's scratch).
            string tmp = args[1];
            Directory.CreateDirectory(tmp);
            string basePath = Path.Combine(tmp, "test.hba");
            var rnd = new Random(1234);
            var arc = new Archive();
            var expected = new List<(string Path, byte[] Data)>();
            for (int i = 0; i < 200; i++)
            {
                var buf = new byte[40000 + rnd.Next(40000)];
                rnd.NextBytes(buf); // random => incompressible, exercises the raw/offset path
                string p = $"sprites/set/{i:D3}";
                arc.Add(new Entry { Path = p, Type = EntryType.Data, Raw = buf });
                expected.Add((p, buf));
            }
            long partMax = 4L * 1024 * 1024;
            var files = arc.SaveSplit(basePath, partMax, default, 9);
            Console.WriteLine($"wrote {files.Count} file(s): {string.Join(", ", files.Select(Path.GetFileName))}");
            bool over = false;
            foreach (var f in files)
            {
                long sz = new FileInfo(f).Length;
                if (sz > partMax + 16) { over = true; Console.WriteLine($"  OVER CAP {Path.GetFileName(f)} = {sz:N0} > {partMax:N0}"); }
                else Console.WriteLine($"  {Path.GetFileName(f),-14} {sz,12:N0} bytes");
            }

            using var re = Archive.Open(basePath);
            int bad = 0;
            foreach (var (p, data) in expected)
            {
                var e = re.Find(p);
                if (e == null || !e.Raw.AsSpan().SequenceEqual(data)) { bad++; if (bad <= 5) Console.WriteLine($"  MISMATCH {p}"); }
            }
            Console.WriteLine(bad == 0 && !over
                ? $"round-trip OK: {expected.Count} entries across {files.Count} file(s), all under cap"
                : $"FAIL: {bad} mismatch(es){(over ? ", a part exceeded the cap" : "")}");

            if (files.Count > 1)
            {
                re.Dispose();
                File.Delete(files[^1]);
                try { Archive.Open(basePath).Dispose(); Console.WriteLine("FAIL: a missing part was not detected"); }
                catch (Exception ex) { Console.WriteLine($"missing-part detected OK: {ex.Message}"); }
            }
            return bad == 0 && !over ? 0 : 1;
        }

        case "splitwrite" when args.Length >= 2:
        {
            // Writes the deterministic cross-language corpus as a spanned set (matches the C++
            // hbacli splitwrite), so the other implementation can read + verify it.
            var arc = new Archive();
            for (int i = 0; i < 250; i++)
            {
                var (p, d) = SplitBlob(i);
                arc.Add(new Entry { Path = p, Type = EntryType.Data, Raw = d, Compress = false });
            }
            int mb = int.TryParse(OptionValue(args, "--part-mb"), out int m) ? m : 4;
            var files = arc.SaveSplit(args[1], (long)mb * 1024 * 1024, default, 9);
            Console.WriteLine($"wrote {files.Count} file(s): {string.Join(" ", files.Select(Path.GetFileName))}");
            return 0;
        }

        case "splitread" when args.Length >= 2:
        {
            using var arc = Archive.Open(args[1]);
            int bad = 0;
            for (int i = 0; i < 250; i++)
            {
                var (p, d) = SplitBlob(i);
                var e = arc.Find(p);
                if (e == null || !e.Raw.AsSpan().SequenceEqual(d)) bad++;
            }
            Console.WriteLine($"splitread {Path.GetFileName(args[1])}: {arc.Count} entries, spanned={arc.IsSpanned}, cap={arc.PartSizeBytes} -> {(bad == 0 ? "OK" : "FAIL")}");
            return bad == 0 ? 0 : 1;
        }
#endif

        default:
            Console.WriteLine(usage);
            return 1;
    }
}
catch (WrongKeyException)
{
    // The same line as hbacli (HBA-0019). A wrong key is not an interrupted save: no finish-save hint.
    Console.Error.WriteLine($"error: wrong key for {args[1]}");
    return 1;
}
catch (Exception ex)
{
    // A save refused for corrupt entries (CorruptEntriesException) lands here too: its message names
    // each entry on a line of its own, and it removed its '.tmp' files, so the hint below is printed
    // only if '.tmp' files of some earlier save really stand next to the archive.
    Console.Error.WriteLine($"error: {ex.Message}");
    if (args.Length >= 2 && archiveCommands.Contains(args[0])) PrintFinishSaveHint(Console.Error, args[1]);
    return 1;
}
finally
{
    if (profile) PrintProfile(System.Diagnostics.Stopwatch.GetElapsedTime(profileStart).TotalMilliseconds);
}

// --profile: the library's save phase totals for the command, then what they leave of its wall time
// (opening the archive, reading the input file, process start-up).
static void PrintProfile(double wallMs)
{
    Console.Error.WriteLine($"profile: {"phase",-10} {"ms",10} {"bytes",14} {"calls",7}");
    double accounted = 0;
    foreach (var (name, ms, bytes, calls) in Profile.PhaseTimes())
    {
        Console.Error.WriteLine($"profile: {name,-10} {ms,10:0.0} {bytes,14} {calls,7}");
        accounted += ms;
    }
    Console.Error.WriteLine($"profile: {"other",-10} {wallMs - accounted,10:0.0}");
    Console.Error.WriteLine($"profile: {"total",-10} {wallMs,10:0.0}");
}

// Opens an archive and, when it is encrypted, checks the key against a few of its entries
// (Archive.VerifyKey): a wrong key throws WrongKeyException instead of reading as an archive whose
// metadata lists fine and whose every entry fails. A missing key is refused by Open, as before.
static Archive OpenKeyChecked(string path, byte[] key)
{
    var arc = Archive.Open(path, key);
    try
    {
        arc.VerifyKey();
        return arc;
    }
    catch
    {
        arc.Dispose();
        throw;
    }
}

// Spec sect. 8: a tool that fails to open or verify a set with a '.tmp' next to any of its files says
// so and points at finish-save. The line is the same in hbacli.
static void PrintFinishSaveHint(TextWriter to, string archive)
{
    try
    {
        if (Archive.FindSaveTempFiles(archive).Count == 0) return;
    }
    catch (Exception)
    {
        return; // an unusable path: the error already printed says why
    }
    to.WriteLine($"hint: '.tmp' files next to this archive may finish an interrupted save; run: finish-save {archive}");
}

#if DEBUG
// Deterministic synthetic content, byte-identical to the C++ hbacli split_blob (250 entries),
// for the cross-language spanned round-trip (splitwrite / splitread).
static (string Path, byte[] Data) SplitBlob(int i)
{
    int len = 30000 + (i * 997) % 50000;
    var buf = new byte[len];
    for (int j = 0; j < len; j++) buf[j] = (byte)((i * 131 + j * 17 + 7) & 0xFF);
    return ($"data/blob/{i:D3}", buf);
}
#endif

// Imports every non-empty sprite of a .pak as an .hba spritesheet entry under prefix.
static int ImportPak(Archive arc, string pakPath, string prefix)
{
    if (!File.Exists(pakPath))
    {
        return 0;
    }
    var sprites = PakReader.Read(File.ReadAllBytes(pakPath));
    int added = 0;
    for (int i = 0; i < sprites.Count; i++)
    {
        var s = sprites[i];
        if (s.Image.Length == 0)
        {
            continue;
        }
        var (rgba, w, h) = DecodeRgba(s.Image);
        var sheet = new SpritesheetMeta
        {
            SheetW = (ushort)w,
            SheetH = (ushort)h,
            LogicalW = (ushort)w,
            LogicalH = (ushort)h,
            Frames = s.Frames,
        };
        arc.Add(new Entry { Path = $"{prefix}/{i:D2}", Type = EntryType.Spritesheet, Raw = rgba, Sheet = sheet });
        added++;
    }
    return added;
}

// Imports every *.pak in a directory as sprites/<basePrefix>/<pakName>/NN.
static void ImportPakDir(Archive arc, string dir, string basePrefix)
{
    if (!Directory.Exists(dir)) return;
    foreach (var pak in Directory.GetFiles(dir, "*.pak").OrderBy(p => p, StringComparer.OrdinalIgnoreCase))
    {
        ImportPak(arc, pak, $"{basePrefix}/{Path.GetFileNameWithoutExtension(pak)}");
    }
}

// Adds a file's bytes as a plain data entry (json, ttf, ...).
static void AddDataFile(Archive arc, string filePath, string entryPath)
{
    if (File.Exists(filePath))
    {
        arc.Add(new Entry { Path = entryPath, Type = EntryType.Data, Raw = File.ReadAllBytes(filePath) });
    }
}

// Adds an audio file (stored encoded, not zstd-compressed).
static void AddAudioFile(Archive arc, string filePath, string entryPath)
{
    if (!File.Exists(filePath)) return;
    var codec = filePath.EndsWith(".ogg", StringComparison.OrdinalIgnoreCase) ? AudioCodec.OggVorbis : AudioCodec.WavPcm;
    arc.Add(new Entry { Path = entryPath, Type = EntryType.Audio, Compress = false, Raw = File.ReadAllBytes(filePath), Audio = new AudioMeta { Codec = codec } });
}

// Decodes an embedded image (PNG/BMP) to straight-alpha RGBA8 pixels via SkiaSharp.
static (byte[] rgba, int width, int height) DecodeRgba(byte[] imageBytes)
{
    using var data = SkiaSharp.SKData.CreateCopy(imageBytes);
    using var codec = SkiaSharp.SKCodec.Create(data);
    if (codec is null)
    {
        throw new InvalidDataException("could not decode embedded image");
    }
    int w = codec.Info.Width, h = codec.Info.Height;
    var info = new SkiaSharp.SKImageInfo(w, h, SkiaSharp.SKColorType.Rgba8888, SkiaSharp.SKAlphaType.Unpremul);
    var rgba = new byte[info.BytesSize];
    var handle = System.Runtime.InteropServices.GCHandle.Alloc(rgba, System.Runtime.InteropServices.GCHandleType.Pinned);
    try
    {
        var result = codec.GetPixels(info, handle.AddrOfPinnedObject());
        if (result != SkiaSharp.SKCodecResult.Success && result != SkiaSharp.SKCodecResult.IncompleteInput)
        {
            throw new InvalidDataException($"could not read pixels: {result}");
        }
    }
    finally
    {
        handle.Free();
    }
    return (rgba, w, h);
}

static bool HasFlag(string[] args, string flag) => Array.IndexOf(args, flag) >= 0;

static string? OptionValue(string[] args, string name)
{
    for (int i = 0; i + 1 < args.Length; i++)
        if (args[i] == name) return args[i + 1];
    return null;
}

static byte[] LoadKey(string[] args)
{
    var path = OptionValue(args, "--keyfile");
    if (path == null) return Array.Empty<byte>();
    var key = File.ReadAllBytes(path);
    if (key.Length != Format.AeadKeySize)
        throw new InvalidOperationException($"keyfile must be exactly {Format.AeadKeySize} bytes, got {key.Length}");
    return key;
}

static EntryType ParseType(string text) => text switch
{
    "data" => EntryType.Data,
    "image" => EntryType.Image,
    "spritesheet" => EntryType.Spritesheet,
    "audio" => EntryType.Audio,
    _ => throw new InvalidOperationException($"unknown --type: {text}"),
};

static string TypeName(EntryType type) => type.ToString().ToLowerInvariant();

static string ToHex(IReadOnlyList<byte> bytes)
{
    var sb = new StringBuilder(bytes.Count * 2);
    foreach (byte b in bytes) sb.Append(b.ToString("x2"));
    return sb.ToString();
}

static object? MetaObject(Entry e) => e.Type switch
{
    EntryType.Image when e.Image != null => new { width = e.Image.Width, height = e.Image.Height, logical_w = e.Image.LogicalW, logical_h = e.Image.LogicalH },
    EntryType.Spritesheet when e.Sheet != null => new
    {
        sheet_w = e.Sheet.SheetW, sheet_h = e.Sheet.SheetH, logical_w = e.Sheet.LogicalW, logical_h = e.Sheet.LogicalH,
        frame_count = e.Sheet.Frames.Count,
        frames = e.Sheet.Frames.Select(f => new { x = f.X, y = f.Y, w = f.W, h = f.H, pivot_x = f.PivotX, pivot_y = f.PivotY })
    },
    EntryType.Audio when e.Audio != null => new { sample_rate = e.Audio.SampleRate, channels = e.Audio.Channels, codec = (int)e.Audio.Codec, frame_count = e.Audio.FrameCount },
    _ => null,
};

static void PrintTree(Archive arc)
{
    var children = new SortedDictionary<string, List<string>>(StringComparer.Ordinal);
    foreach (var e in arc.Entries())
    {
        string prefix = "";
        int start = 0;
        while (true)
        {
            int slash = e.Path.IndexOf('/', start);
            if (slash < 0)
            {
                children.TryAdd(prefix, new List<string>());
                children[prefix].Add(e.Path.Substring(start));
                break;
            }
            string segment = e.Path.Substring(start, slash - start);
            children.TryAdd(prefix, new List<string>());
            children[prefix].Add(segment + "/");
            prefix = prefix.Length == 0 ? segment : prefix + "/" + segment;
            start = slash + 1;
        }
    }
    void Print(string folder, int depth)
    {
        if (!children.TryGetValue(folder, out var names)) return;
        var seen = new HashSet<string>();
        foreach (var name in names)
        {
            if (!seen.Add(name)) continue;
            Console.WriteLine(new string(' ', depth * 2) + name);
            if (name.EndsWith('/'))
            {
                string leaf = name[..^1];
                Print(folder.Length == 0 ? leaf : folder + "/" + leaf, depth + 1);
            }
        }
    }
    Print("", 1);
}
