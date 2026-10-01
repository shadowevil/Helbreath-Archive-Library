namespace Hba.Core;

// Thrown by a save (Archive.Save, Archive.SaveSplit) that found corrupt entries among those it had to
// carry over, and by Archive.TrainDictionary: the save refuses, removes its ".tmp" files and leaves
// every final file, and the archive in memory, as they were (spec sect. 8, "Unchanged entries").
// Entries lists every failing entry, sorted by path, with the error Archive.Verify() reports for it;
// Message holds the same list, one line per entry. Removing or replacing all of them makes the
// archive saveable again.
public sealed class CorruptEntriesException : IOException
{
    public IReadOnlyList<(string Path, string Error)> Entries { get; }

    public CorruptEntriesException(string what, IReadOnlyList<(string Path, string Error)> entries)
        : base(BuildMessage(what, entries))
    {
        Entries = entries;
    }

    private static string BuildMessage(string what, IReadOnlyList<(string Path, string Error)> entries)
    {
        var text = new System.Text.StringBuilder();
        text.Append($"{what}: {entries.Count} corrupt {(entries.Count == 1 ? "entry" : "entries")}; nothing was changed");
        foreach (var (path, error) in entries) text.Append($"\n  {path}: {error}");
        return text.ToString();
    }
}
