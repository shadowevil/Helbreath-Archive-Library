namespace Hba.Core;

// Thrown by Archive.VerifyKey when no probed encrypted entry authenticates under the archive's key:
// the key is not the one the archive was written with (HBA-0054). Archive.Open throws it too when an
// encrypted dictionary's tag does not authenticate (HBA-0061; the trailer hash, checked first, rules
// out a damaged dictionary). An entry read that fails its AEAD tag still throws InvalidDataException
// (wrong key or tampered), as before.
// It derives from IOException, like CorruptEntriesException, and not from InvalidDataException,
// which is sealed. Message is "wrong key for <archive>"; ArchivePath names the primary file as it
// was opened (or last saved).
public sealed class WrongKeyException : IOException
{
    public string ArchivePath { get; }

    public WrongKeyException(string archivePath)
        : base($"wrong key for {archivePath}")
    {
        ArchivePath = archivePath;
    }
}
