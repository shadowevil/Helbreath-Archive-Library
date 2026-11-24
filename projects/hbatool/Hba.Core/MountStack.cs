using System.Text;

namespace Hba.Core;

/// <summary>One archive in a <see cref="MountStack"/>. It is the handle Push and Insert return and Remove takes.</summary>
public sealed class MountLayer
{
    internal MountLayer(Archive archive, string name, bool owned)
    {
        Archive = archive;
        Name = name;
        Owned = owned;
    }

    /// <summary>The opened archive (a spanned set is one archive).</summary>
    public Archive Archive { get; }

    /// <summary>The layer's identity for reports: the archive path as it was given to Push or Insert.</summary>
    public string Name { get; }

    // True when the stack opened the archive itself and so closes it on Remove and Dispose.
    internal bool Owned { get; }
}

/// <summary>How a path resolves in a <see cref="MountStack"/>.</summary>
public enum MountFindKind
{
    NotFound,
    Served,
    HiddenByWhiteout,
}

/// <summary>
/// The result of <see cref="MountStack.Find"/>. Layer is the serving layer (Served) or the layer whose
/// whiteout hides the path (HiddenByWhiteout); Entry is the serving entry, or that whiteout.
/// </summary>
public readonly record struct MountFind(MountFindKind Kind, MountLayer? Layer, Entry? Entry);

/// <summary>One visible path of a stack: the layer that serves it and its entry there.</summary>
public readonly record struct MountListing(string Path, MountLayer Layer, Entry Entry);

/// <summary>
/// A runtime view over several opened archives (spec sect. 13): not an on-disk structure, and it never
/// writes. Layers are ordered bottom (index 0, the base) to top (the last, highest priority). A path
/// resolves in the first layer, from the top down, that has an entry for that exact path: an ordinary
/// entry serves it, a whiteout hides it (and every layer below), no entry anywhere means not found.
///
/// Threading: Find, Read, WhichLayer, List and Layers are safe to call from several threads at once as
/// long as nothing changes the layer list at the same time. Push, Insert, Remove and Dispose are NOT safe
/// against any other call on the stack; stop the readers first. Reading an entry has Entry.Raw's own
/// rules (concurrent reads are safe).
/// </summary>
public sealed class MountStack : IDisposable
{
    private readonly List<MountLayer> _layers = new();

    /// <summary>The layers, bottom (index 0) first. A snapshot: it does not change when the stack does.</summary>
    public IReadOnlyList<MountLayer> Layers => _layers.ToArray();

    public int Count => _layers.Count;

    /// <summary>Opens the archive at path (with key when it is encrypted) as the new top layer. The stack closes it.</summary>
    public MountLayer Push(string path, ReadOnlySpan<byte> key = default) => Insert(_layers.Count, path, key);

    /// <summary>Makes an already opened archive the new top layer. The caller keeps ownership of it.</summary>
    public MountLayer Push(Archive archive, string name) => Insert(_layers.Count, archive, name);

    /// <summary>Opens the archive at path as a layer at index (0 = the bottom; Count = the top). The stack closes it.</summary>
    public MountLayer Insert(int index, string path, ReadOnlySpan<byte> key = default)
    {
        CheckIndex(index);
        var archive = Archive.Open(path, key);
        try
        {
            archive.VerifyKey(); // a wrong key is refused here, as the CLIs do, not as a layer whose every entry fails
        }
        catch
        {
            archive.Dispose();
            throw;
        }
        var layer = new MountLayer(archive, path, owned: true);
        _layers.Insert(index, layer);
        return layer;
    }

    /// <summary>Makes an already opened archive a layer at index (0 = the bottom; Count = the top). The caller keeps ownership.</summary>
    public MountLayer Insert(int index, Archive archive, string name)
    {
        ArgumentNullException.ThrowIfNull(archive);
        ArgumentNullException.ThrowIfNull(name);
        CheckIndex(index);
        var layer = new MountLayer(archive, name, owned: false);
        _layers.Insert(index, layer);
        return layer;
    }

    /// <summary>Removes a layer by its handle, keeping the others in order. False when it is not in the stack.</summary>
    public bool Remove(MountLayer layer)
    {
        if (!_layers.Remove(layer)) return false;
        if (layer.Owned) layer.Archive.Dispose();
        return true;
    }

    /// <summary>Where a path resolves: walks the layers top to bottom and stops at the first with an entry for the exact path.</summary>
    public MountFind Find(string path)
    {
        for (int i = _layers.Count - 1; i >= 0; i--)
        {
            var entry = _layers[i].Archive.Find(path);
            if (entry == null) continue;
            return entry.Type == EntryType.Whiteout
                ? new MountFind(MountFindKind.HiddenByWhiteout, _layers[i], entry)
                : new MountFind(MountFindKind.Served, _layers[i], entry);
        }
        return new MountFind(MountFindKind.NotFound, null, null);
    }

    /// <summary>The layer that serves path, or null when it is hidden by a whiteout or not found.</summary>
    public MountLayer? WhichLayer(string path)
    {
        var found = Find(path);
        return found.Kind == MountFindKind.Served ? found.Layer : null;
    }

    /// <summary>
    /// The bytes of the entry that serves path, with every check of a normal read (key, hash). Throws
    /// FileNotFoundException when the path is not found or hidden by a whiteout.
    /// </summary>
    public byte[] Read(string path)
    {
        var found = Find(path);
        return found.Kind switch
        {
            MountFindKind.Served => found.Entry!.Raw,
            MountFindKind.HiddenByWhiteout => throw new FileNotFoundException($"'{path}' is hidden by a whiteout in {found.Layer!.Name}"),
            _ => throw new FileNotFoundException($"'{path}' not found"),
        };
    }

    /// <summary>
    /// Each visible path once, with the layer and entry that serve it, sorted by the bytes of the path
    /// (UTF-8). A path hidden by a whiteout is not listed, and a whiteout that hides nothing is no path.
    /// </summary>
    public IReadOnlyList<MountListing> List()
    {
        var seen = new HashSet<string>(StringComparer.Ordinal); // decided at the highest layer that has the path
        var rows = new List<MountListing>();
        for (int i = _layers.Count - 1; i >= 0; i--)
        {
            var layer = _layers[i];
            foreach (var entry in layer.Archive.EntriesUnsorted())
            {
                if (!seen.Add(entry.Path)) continue;
                if (entry.Type != EntryType.Whiteout) rows.Add(new MountListing(entry.Path, layer, entry));
            }
        }
        var keys = rows.ToDictionary(r => r.Path, r => Encoding.UTF8.GetBytes(r.Path), StringComparer.Ordinal);
        rows.Sort((a, b) => keys[a.Path].AsSpan().SequenceCompareTo(keys[b.Path]));
        return rows;
    }

    /// <summary>Removes every layer, closing the archives the stack opened itself.</summary>
    public void Dispose()
    {
        foreach (var layer in _layers)
        {
            if (layer.Owned) layer.Archive.Dispose();
        }
        _layers.Clear();
    }

    private void CheckIndex(int index)
    {
        if (index < 0 || index > _layers.Count) throw new ArgumentOutOfRangeException(nameof(index));
    }
}
