using System.IO.Hashing;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace Hba.Core;

// File IO for the atomic save (docs/hba/spec.md section 8): a durable, streamed write with a re-read
// proof, and a single replacing rename for the swap. The Windows calls are P/Invoked because the BCL has
// no equivalent: File.Replace is ReplaceFileW, and File.Move(overwrite) is a plain MoveFileEx.
internal static class DurableFile
{
    private const int ProofChunk = 1 << 20;
    private const int SwapAttempts = 20;
    private const int SwapRetryDelayMs = 50;

    // One output file of a save, written piece by piece so that no volume is ever held in memory.
    // Commit does not return until the bytes are physically flushed to the device (Flush(true) =
    // FlushFileBuffers) and a fresh handle has read the same bytes back, so the subsequent swap can
    // never expose a partial or mis-written file. The caller owns cleanup of path on failure.
    //
    // The first headLength bytes are reserved and written last (the archive header, which records
    // offsets known only once the data is laid out); everything after them is written in order.
    internal sealed class Writer : IDisposable
    {
        private readonly string _path;
        private readonly int _headLength;
        private readonly XxHash128 _hash = new();
        private FileStream? _fs;
        private long _length;

        public Writer(string path, int headLength)
        {
            _path = path;
            _headLength = headLength;
            // No sharing while it is written: nothing else may read a half-written temp.
            // CreateNew: exclusive (spec sect. 8, HBA-0071). A name that already exists makes this throw
            // IOException and is neither truncated nor deleted: it was not created by this writer.
            _fs = new FileStream(path, FileMode.CreateNew, FileAccess.Write, FileShare.None, bufferSize: 1 << 16);
            try
            {
                _fs.Write(new byte[headLength]);
            }
            catch
            {
                // The file exists now and is this writer's: no caller holds the writer, so remove it here.
                _fs.Dispose();
                _fs = null;
                try { File.Delete(path); } catch { /* best effort; a leftover .tmp is inert */ }
                throw;
            }
            _length = headLength;
        }

        public long Length => _length;

        public void Write(ReadOnlySpan<byte> bytes)
        {
            long t = Profile.Start();
            _fs!.Write(bytes);
            _hash.Append(bytes);
            _length += bytes.Length;
            Profile.Stop(Profile.Phase.Write, t, bytes.Length);
        }

        // Appends zero bytes until the length reaches target (target must be >= Length).
        public void PadUntil(long target)
        {
            if (target < _length) throw new InvalidOperationException("DurableFile.Writer.PadUntil target is behind the cursor");
            Span<byte> zeros = stackalloc byte[(int)Math.Min(target - _length, 256)];
            zeros.Clear();
            while (_length < target) Write(zeros.Slice(0, (int)Math.Min(target - _length, zeros.Length)));
        }

        // Writes the reserved head, flushes the file to the device, closes it and runs the re-read proof.
        public void Commit(ReadOnlySpan<byte> head)
        {
            if (head.Length != _headLength) throw new InvalidOperationException("DurableFile.Writer.Commit head size mismatch");
            var fs = _fs!;
            long t = Profile.Start();
            fs.Position = 0;
            fs.Write(head);
            fs.Flush(flushToDisk: true);
            fs.Dispose();
            _fs = null;
            Profile.Stop(Profile.Phase.Flush, t, _length);
            t = Profile.Start();
            Prove(_path, head, _length, _hash.GetCurrentHashAsUInt128());
            Profile.Stop(Profile.Phase.Reread, t, _length);
        }

        public void Dispose()
        {
            _fs?.Dispose();
            _fs = null;
        }
    }

    // The re-read proof: the file at path holds exactly what was written. Read through a new handle
    // after the flush, so it checks what the file system accepted, not the writer's buffers. The head
    // is compared byte for byte; the rest is compared by length and XXH3-128, the digest the writer
    // took of each piece as it handed it to the file system, so the proof needs no second copy of a
    // volume in memory.
    private static void Prove(string path, ReadOnlySpan<byte> head, long length, UInt128 digest)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, bufferSize: 1,
            FileOptions.SequentialScan);
        if (fs.Length != length)
        {
            throw new IOException($"re-read proof failed for {path}: {fs.Length} bytes on disk, {length} written");
        }
        var buffer = new byte[Math.Max(head.Length, (int)Math.Min(length, ProofChunk))];
        fs.ReadExactly(buffer, 0, head.Length);
        if (!buffer.AsSpan(0, head.Length).SequenceEqual(head))
        {
            throw new IOException($"re-read proof failed for {path}: the header on disk differs from the one written");
        }
        var hash = new XxHash128();
        long done = head.Length;
        while (done < length)
        {
            int want = (int)Math.Min(length - done, buffer.Length);
            fs.ReadExactly(buffer, 0, want);
            hash.Append(buffer.AsSpan(0, want));
            done += want;
        }
        if (hash.GetCurrentHashAsUInt128() != digest)
        {
            throw new IOException($"re-read proof failed for {path}: the bytes on disk differ from those written");
        }
    }

    // Replaces final with tmp (or renames it when final does not exist) in ONE file-system rename,
    // so a kill can only land before it (final is the complete old file) or after it (final is the
    // complete new file).
    //
    // Why not File.Replace: it is ReplaceFileW, which can fail with ERROR_UNABLE_TO_MOVE_REPLACEMENT
    // after it has moved the target away, leaving NO file at the final name. Why not
    // File.Move(overwrite: true): it is MoveFileEx(MOVEFILE_REPLACE_EXISTING), atomic too, but it
    // fails whenever the target is open at all. The rename used here,
    // SetFileInformationByHandle(FileRenameInfoEx) with REPLACE_IF_EXISTS | POSIX_SEMANTICS, also
    // succeeds while a reader holds the target open with FILE_SHARE_DELETE (a mapped view
    // included); that reader keeps its old bytes. It is the same call the C++ writer makes.
    // MoveFileEx (with WRITE_THROUGH) is the fallback where the file system lacks it.
    //
    // A target another process holds open WITHOUT delete sharing cannot be replaced by any of these;
    // the save then fails after a short retry and the target is untouched.
    public static void Swap(string tmp, string final)
    {
        if (!OperatingSystem.IsWindows())
        {
            File.Move(tmp, final, overwrite: true); // rename(2): atomic replace
            return;
        }

        string target = Path.GetFullPath(final);
        int error = 0;
        for (int attempt = 1; ; attempt++)
        {
            error = RenameOnce(tmp, target);
            if (error == ErrorSuccess) return;
            if (!IsTransient(error) || attempt >= SwapAttempts) break;
            Thread.Sleep(SwapRetryDelayMs);
        }
        throw new IOException(
            $"cannot replace {final} (Win32 error {error}{(error == ErrorSharingViolation ? ", another process has it open without FILE_SHARE_DELETE" : "")}); it is unchanged",
            unchecked((int)0x80070000 | error));
    }

    // Another process holding a file for a moment (a reader mid-read, a virus scanner on a fresh
    // .tmp) shows up as one of these; it is worth waiting out.
    private static bool IsTransient(int error) =>
        error == ErrorSharingViolation || error == ErrorAccessDenied || error == ErrorLockViolation;

    private static int RenameOnce(string tmp, string target)
    {
        using SafeFileHandle source = CreateFileW(tmp, Delete, FileShareReadWriteDelete, IntPtr.Zero,
            OpenExisting, FileAttributeNormal, IntPtr.Zero);
        if (source.IsInvalid) return Marshal.GetLastWin32Error();

        // FILE_RENAME_INFO: { DWORD Flags; HANDLE RootDirectory; DWORD FileNameLength; WCHAR FileName[] }
        // with the handle pointer-aligned, so FileName sits at 2 * IntPtr.Size + 4.
        int nameBytes = target.Length * sizeof(char);
        int nameOffset = 2 * IntPtr.Size + 4;
        var info = new byte[nameOffset + nameBytes + sizeof(char)];
        BitConverter.TryWriteBytes(info.AsSpan(0, 4), RenameReplaceIfExists | RenamePosixSemantics);
        BitConverter.TryWriteBytes(info.AsSpan(2 * IntPtr.Size, 4), nameBytes);
        System.Text.Encoding.Unicode.GetBytes(target, info.AsSpan(nameOffset));

        if (SetFileInformationByHandle(source, FileRenameInfoEx, info, info.Length)) return ErrorSuccess;
        int error = Marshal.GetLastWin32Error();
        if (error != ErrorInvalidParameter && error != ErrorNotSupported && error != ErrorInvalidFunction)
        {
            return error;
        }

        source.Close();
        if (MoveFileExW(tmp, target, MoveReplaceExisting | MoveWriteThrough)) return ErrorSuccess;
        return Marshal.GetLastWin32Error();
    }

    private const int ErrorSuccess = 0;
    private const int ErrorInvalidFunction = 1;
    private const int ErrorAccessDenied = 5;
    private const int ErrorSharingViolation = 32;
    private const int ErrorLockViolation = 33;
    private const int ErrorNotSupported = 50;
    private const int ErrorInvalidParameter = 87;

    private const uint Delete = 0x00010000;
    private const uint FileShareReadWriteDelete = 0x7;
    private const uint OpenExisting = 3;
    private const uint FileAttributeNormal = 0x80;
    private const int FileRenameInfoEx = 22; // FILE_INFO_BY_HANDLE_CLASS
    private const int RenameReplaceIfExists = 0x1;
    private const int RenamePosixSemantics = 0x2;
    private const uint MoveReplaceExisting = 0x1;
    private const uint MoveWriteThrough = 0x8;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFileW(string fileName, uint access, uint share, IntPtr security,
        uint disposition, uint flags, IntPtr template);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SetFileInformationByHandle(SafeFileHandle file, int infoClass, byte[] info, int size);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool MoveFileExW(string existing, string target, uint flags);
}
