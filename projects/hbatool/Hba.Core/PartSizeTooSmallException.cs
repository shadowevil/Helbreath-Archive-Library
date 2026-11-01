namespace Hba.Core;

// Thrown by Archive.Save and Archive.SaveSplit, before anything is written, when the part size (cap)
// is too small for the primary file to hold the archive's directory (HBA-0062). MinimumBytes is what
// Archive.MinPartSizeBytes() returns for the archive as it was being saved; PartSizeBytes is the cap
// that was asked for.
public sealed class PartSizeTooSmallException : InvalidOperationException
{
    public long PartSizeBytes { get; }
    public long MinimumBytes { get; }

    public PartSizeTooSmallException(long partSizeBytes, long minimumBytes)
        : base($"part size {partSizeBytes} is too small; the smallest workable cap is {minimumBytes} bytes")
    {
        PartSizeBytes = partSizeBytes;
        MinimumBytes = minimumBytes;
    }
}
