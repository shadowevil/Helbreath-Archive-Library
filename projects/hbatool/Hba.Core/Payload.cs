using System.Security.Cryptography;
using System.Text;
using Microsoft.Win32.SafeHandles;
using ZstdSharp;

namespace Hba.Core;

// The data files an archive opened from disk reads its payloads from: the primary .hba and, for a
// spanned set, each .hbapN sidecar (spec sect. 11), plus the map from a LOGICAL data offset to the
// volume and physical offset that hold it.
//
// Open keeps a handle to every volume, so what the archive reads later is the snapshot it validated.
// The handles share read, write and delete: other readers are never blocked, and a writer's replacing
// rename (DurableFile.Swap, or the C++ writer's) succeeds while they are held, the handle keeping the
// old bytes. Release() drops them (the next read reopens the file by path and checks its length);
// Dispose() drops them for good.
internal sealed class VolumeSet : IDisposable
{
    private readonly string[] _paths;
    private readonly long[] _fileLengths;
    private readonly long[] _starts; // logical start of each volume's data
    private readonly long[] _bases;  // physical offset of that data within its file
    private readonly long[] _lens;   // byte length of each volume's data
    private readonly bool _spanned;
    private readonly SafeFileHandle?[] _handles;
    private readonly object _gate = new();
    private bool _disposed;

    public VolumeSet(string[] paths, long[] fileLengths, long[] starts, long[] bases, long[] lens,
        SafeFileHandle?[] handles)
    {
        _paths = paths;
        _fileLengths = fileLengths;
        _starts = starts;
        _bases = bases;
        _lens = lens;
        _spanned = paths.Length > 1;
        _handles = handles;
    }

    public int VolumeCount => _paths.Length;

    // The primary .hba, as its path was given to Open or to the save that wrote it.
    public string PrimaryPath => _paths[0];

    public static SafeFileHandle OpenRead(string path) =>
        File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete,
            FileOptions.RandomAccess);

    // Reads exactly dest.Length bytes at offset, or throws: a short read means the file changed.
    public static void ReadExactly(SafeFileHandle handle, Span<byte> dest, long offset, string path)
    {
        while (dest.Length > 0)
        {
            int n = RandomAccess.Read(handle, dest, offset);
            if (n <= 0)
            {
                throw new InvalidDataException($"{Path.GetFileName(path)} ended at {offset}, before the bytes the archive expects there");
            }
            dest = dest.Slice(n);
            offset += n;
        }
    }

    // Maps [lo, lo + stored) to the one volume holding it. Checks the whole range lies inside that
    // volume, so a damaged index record can never size a buffer or read out of range (spec sect. 10).
    public (int Volume, long Offset) Locate(ulong lo, ulong stored)
    {
        if (!_spanned)
        {
            ulong start = (ulong)_starts[0], end = start + (ulong)_lens[0];
            if (lo < start || lo > end || stored > end - lo)
            {
                throw new InvalidDataException($"data [{lo}, +{stored}) lies outside the data region [{start}, {end})");
            }
            return (0, _bases[0] + (long)(lo - start));
        }
        if (lo > (ulong)long.MaxValue || (long)lo < _starts[0])
        {
            throw new InvalidDataException($"data offset {lo} lies outside the data region");
        }
        int v = _starts.Length - 1;
        while (v > 0 && (long)lo < _starts[v]) v--;
        long inVolume = (long)lo - _starts[v];
        if (inVolume > _lens[v] || stored > (ulong)(_lens[v] - inVolume))
        {
            throw new InvalidDataException($"data [{lo}, +{stored}) lies outside its volume {v} ({_lens[v]} bytes)");
        }
        return (v, _bases[v] + inVolume);
    }

    public void Read(int volume, long offset, Span<byte> dest)
    {
        try
        {
            ReadExactly(Handle(volume), dest, offset, _paths[volume]);
        }
        catch (ObjectDisposedException) when (!IsDisposed)
        {
            // Release() closed the handle between Handle() and the read: reopen and read again.
            ReadExactly(Handle(volume), dest, offset, _paths[volume]);
        }
    }

    // True once Dispose has closed the files for good: nothing can be read or copied from them.
    public bool IsDisposed
    {
        get { lock (_gate) return _disposed; }
    }

    private SafeFileHandle Handle(int volume)
    {
        lock (_gate)
        {
            ObjectDisposedException.ThrowIf(_disposed, this);
            if (_handles[volume] is { } held) return held;
            var handle = OpenRead(_paths[volume]);
            if (RandomAccess.GetLength(handle) != _fileLengths[volume])
            {
                handle.Dispose();
                throw new InvalidDataException(
                    $"{Path.GetFileName(_paths[volume])} changed on disk since the archive was opened (reopen the archive)");
            }
            _handles[volume] = handle;
            return handle;
        }
    }

    // Closes every held handle; a later read reopens its file by path. Returns true if any was open.
    public bool Release()
    {
        lock (_gate)
        {
            bool any = false;
            for (int v = 0; v < _handles.Length; v++)
            {
                if (_handles[v] is not { } handle) continue;
                handle.Dispose();
                _handles[v] = null;
                any = true;
            }
            return any;
        }
    }

    public void Dispose()
    {
        lock (_gate)
        {
            _disposed = true;
        }
        Release();
    }
}

// Where one entry's payload lives and how to decode it: its index record as read (or as last saved)
// plus the archive state decoding needs. StoredPath is the path the blob was written under, which is
// the AEAD AAD (spec sect. 9) even after a Move renames the entry.
internal sealed class Blob
{
    public required VolumeSet Volumes;
    public required ulong Offset;
    public required ulong Stored;
    public required ulong Raw;
    public required ushort Flags;
    public required byte[] Nonce;
    public required byte[] Hash;
    public required string StoredPath;
    public byte[]? Dictionary; // set when the dict flag is
    public byte[]? Key;        // set when the encrypted flag is
    public bool Spanned;
}

// Buffers and codec state reused across a run of decodes (Archive.Verify), so memory stays at the
// largest entry instead of growing with garbage. Each buffer grows to a size only after the decode
// has checked that size (spec sect. 10).
internal sealed class DecodeScratch : IDisposable
{
    private byte[] _stage = Array.Empty<byte>();
    private byte[] _plain = Array.Empty<byte>();
    private byte[] _raw = Array.Empty<byte>();
    private Decompressor? _zstd;
    private Decompressor? _zstdDict;
    private byte[]? _zstdDictBytes;
    private AesGcm? _gcm;
    private byte[]? _gcmKey;

    public byte[] Stage(int size) => _stage.Length >= size ? _stage : _stage = new byte[size];
    public byte[] Plain(int size) => _plain.Length >= size ? _plain : _plain = new byte[size];
    public byte[] Raw(int size) => _raw.Length >= size ? _raw : _raw = new byte[size];

    public Decompressor Zstd(byte[]? dictionary)
    {
        if (dictionary is not { Length: > 0 }) return _zstd ??= new Decompressor();
        if (_zstdDict == null || !ReferenceEquals(_zstdDictBytes, dictionary))
        {
            _zstdDict?.Dispose();
            _zstdDict = new Decompressor();
            _zstdDict.LoadDictionary(dictionary);
            _zstdDictBytes = dictionary;
        }
        return _zstdDict;
    }

    public AesGcm Gcm(byte[] key)
    {
        if (_gcm == null || !ReferenceEquals(_gcmKey, key))
        {
            _gcm?.Dispose();
            _gcm = new AesGcm(key, Format.AeadTagSize);
            _gcmKey = key;
        }
        return _gcm;
    }

    public void Dispose()
    {
        _zstd?.Dispose();
        _zstdDict?.Dispose();
        _gcm?.Dispose();
    }
}

internal static class Payload
{
    // Reads one blob and reverses its pipeline (decrypt, then decompress), then checks the result
    // against the content hash (spec sect. 4: MUST on every read path); on any failure it throws and
    // returns no bytes. Every failure names the entry (displayPath). Nothing is sized from stored_size
    // or raw_size until it has been checked (spec sect. 10).
    //
    // Without scratch every stage is a fresh array of its exact size, and the result is the whole of
    // the last one (owned by the caller). With scratch the stages reuse its buffers, and the result is
    // valid only until the next decode through the same scratch.
    public static ArraySegment<byte> Decode(Blob blob, string displayPath, DecodeScratch? scratch) =>
        DecodeStored(blob, displayPath, ReadStored(blob, displayPath, scratch), scratch, out _);

    // Reads a blob's stored bytes, as they are on disk, without reversing any of the pipeline; the
    // range is checked against its volume first (spec sect. 10). With scratch the bytes land in its
    // stage buffer and are valid only until the next read through the same scratch.
    public static ArraySegment<byte> ReadStored(Blob blob, string displayPath, DecodeScratch? scratch)
    {
        int volume;
        long physical;
        try
        {
            (volume, physical) = blob.Volumes.Locate(blob.Offset, blob.Stored);
            if (blob.Stored > (ulong)Array.MaxLength)
            {
                throw new InvalidDataException($"stored_size {blob.Stored} is too large to read");
            }
        }
        catch (InvalidDataException ex)
        {
            throw new InvalidDataException($"bad data range for '{displayPath}': {ex.Message}", ex);
        }
        int stored = (int)blob.Stored;
        byte[] read = scratch?.Stage(stored) ?? new byte[stored];
        blob.Volumes.Read(volume, physical, read.AsSpan(0, stored));
        return new ArraySegment<byte>(read, 0, stored);
    }

    // The read pipeline over stored bytes already in memory (stage, as ReadStored returned them):
    // decrypt, decompress, content hash. inner is the stage between the two layers - the compressed
    // form (or the raw bytes of an entry stored raw) with the AEAD layer taken off - which a save
    // that changes only the encryption writes back. It lies in stage or in a scratch buffer.
    public static ArraySegment<byte> DecodeStored(Blob blob, string displayPath, ArraySegment<byte> stage,
        DecodeScratch? scratch, out ArraySegment<byte> inner)
    {
        if ((blob.Flags & Format.EntryFlagEncrypted) != 0)
        {
            try
            {
                stage = Decrypt(blob, stage, scratch);
            }
            catch (Exception ex)
            {
                throw new InvalidDataException($"decrypt failed for '{displayPath}': {ex.Message}", ex);
            }
        }
        inner = stage;

        if ((blob.Flags & Format.EntryFlagZstd) != 0)
        {
            try
            {
                // The frame header's declared content size must equal raw_size, and raw_size must be
                // plausible for the frame's length (a zstd block of up to 128 KiB needs at least 3
                // bytes) before an output buffer is sized from it.
                if (blob.Raw > int.MaxValue || blob.Raw > ((ulong)stage.Count / 3 + 1) * 131072UL)
                {
                    throw new InvalidDataException($"raw_size {blob.Raw} is not plausible for a {stage.Count}-byte frame");
                }
                ulong declared = Decompressor.GetDecompressedSize(stage);
                if (declared != blob.Raw)
                {
                    throw new InvalidDataException($"frame declares {declared} bytes but the index says raw_size {blob.Raw}");
                }
                int rawLen = (int)blob.Raw;
                byte[] raw = scratch?.Raw(rawLen) ?? new byte[rawLen];
                int written;
                if (scratch != null)
                {
                    written = scratch.Zstd(blob.Dictionary).Unwrap(stage, raw.AsSpan(0, rawLen));
                }
                else
                {
                    using var decompressor = new Decompressor();
                    if (blob.Dictionary is { Length: > 0 }) decompressor.LoadDictionary(blob.Dictionary);
                    written = decompressor.Unwrap(stage, raw.AsSpan(0, rawLen));
                }
                if (written != rawLen)
                {
                    throw new InvalidDataException($"frame decoded to {written} bytes but the index says raw_size {blob.Raw}");
                }
                stage = new ArraySegment<byte>(raw, 0, rawLen);
            }
            catch (Exception ex)
            {
                // ZstdSharp's own message names neither the entry nor the stage.
                throw new InvalidDataException($"zstd decode failed for '{displayPath}': {ex.Message}", ex);
            }
        }

        // Verify the decoded payload against the index's content hash (XXH3-128 over the raw bytes,
        // so this costs far less than the decompression above). Without it a data blob that does not
        // match its index entry reads back as valid content: the trailer hash covers only the
        // primary's directory, and sidecars are checked by length alone, so a spanned archive whose
        // volumes come from different saves (a kill between the per-file swaps in SaveSplit) would
        // silently serve stale bytes under a fresh index.
        if (!Hashing.HashContent(stage).AsSpan().SequenceEqual(blob.Hash))
        {
            throw new InvalidDataException(
                $"content hash mismatch for '{displayPath}' (stale or corrupt data" +
                (blob.Spanned ? "; a spanned part may be from a different save)" : ")"));
        }
        return stage;
    }

    // The AEAD layer of an encrypted blob's stored bytes: authenticates and decrypts under the blob's
    // key, nonce and AAD (spec sect. 9). Throws as Codec.AeadDecrypt does; the plaintext lies in a
    // scratch buffer when scratch is given.
    private static ArraySegment<byte> Decrypt(Blob blob, ArraySegment<byte> stage, DecodeScratch? scratch)
    {
        int plainLen = Math.Max(0, stage.Count - Format.AeadTagSize);
        byte[] plain = scratch?.Plain(plainLen) ?? new byte[plainLen];
        byte[] aad = BuildEntryAad(blob.StoredPath, blob.Hash);
        if (scratch != null)
        {
            Codec.AeadDecrypt(scratch.Gcm(blob.Key!), blob.Nonce, stage, plain.AsSpan(0, plainLen), aad);
        }
        else
        {
            using var gcm = new AesGcm(blob.Key!, Format.AeadTagSize);
            Codec.AeadDecrypt(gcm, blob.Nonce, stage, plain.AsSpan(0, plainLen), aad);
        }
        return new ArraySegment<byte>(plain, 0, plainLen);
    }

    // Reads an encrypted blob and takes off only its AEAD layer: no decompress, no content hash
    // (Archive.VerifyKey). Throws on a bad range or a short read, and as Codec.AeadDecrypt does on a
    // tag that does not authenticate. The plaintext is discarded.
    public static void Authenticate(Blob blob, string displayPath, DecodeScratch scratch) =>
        Decrypt(blob, ReadStored(blob, displayPath, scratch), scratch);

    public static byte[] BuildEntryAad(string path, byte[] contentHash)
    {
        var pathBytes = Encoding.UTF8.GetBytes(path);
        var aad = new byte[pathBytes.Length + contentHash.Length];
        Buffer.BlockCopy(pathBytes, 0, aad, 0, pathBytes.Length);
        Buffer.BlockCopy(contentHash, 0, aad, pathBytes.Length, contentHash.Length);
        return aad;
    }
}
