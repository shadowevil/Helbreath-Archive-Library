using System.Security.Cryptography;
using ZstdSharp;

namespace Hba.Core;

// Transform primitives matching hba/codec.h: zstd (+ optional shared dictionary) and
// AES-256-GCM. zstd comes from ZstdSharp.Port (managed) and AES-GCM from the in-box
// System.Security.Cryptography.AesGcm - both are standard formats that interoperate with
// the C++ side (C zstd + Windows CNG) on the same bytes.
public static class Codec
{
    // zstd's whole level range (the negative levels are its fast modes). A level outside it is refused,
    // as hb::hba refuses it, rather than left to the codec to clamp.
    internal static void CheckLevel(int level)
    {
        if (level < Compressor.MinCompressionLevel || level > Compressor.MaxCompressionLevel)
        {
            throw new ArgumentOutOfRangeException("compressionLevel",
                $"compression level {level} is outside zstd's range {Compressor.MinCompressionLevel} to {Compressor.MaxCompressionLevel}");
        }
    }

    public static byte[] ZstdCompress(byte[] raw, int level, byte[]? dictionary)
    {
        CheckLevel(level);
        using var compressor = new Compressor(level);
        if (dictionary is { Length: > 0 })
        {
            compressor.LoadDictionary(dictionary);
        }
        return compressor.Wrap(raw).ToArray();
    }

    public static byte[] ZstdDecompress(byte[] compressed, int rawSize, byte[]? dictionary)
    {
        using var decompressor = new Decompressor();
        if (dictionary is { Length: > 0 })
        {
            decompressor.LoadDictionary(dictionary);
        }
        return decompressor.Unwrap(compressed, rawSize).ToArray();
    }

    public static byte[] TrainDictionary(IReadOnlyList<byte[]> samples, int capacity)
    {
        // ZstdSharp exposes the trainer via DictBuilder.
        if (samples.Count < 4)
        {
            return Array.Empty<byte>();
        }
        try
        {
            var dict = DictBuilder.TrainFromBuffer(samples, capacity);
            return dict ?? Array.Empty<byte>();
        }
        catch
        {
            return Array.Empty<byte>();
        }
    }

    public static byte[] AeadEncrypt(byte[] key, byte[] nonce, byte[] plaintext, byte[] aad)
    {
        var cipher = new byte[plaintext.Length];
        var tag = new byte[Format.AeadTagSize];
        using var gcm = new AesGcm(key, Format.AeadTagSize);
        gcm.Encrypt(nonce, plaintext, cipher, tag, aad);
        var result = new byte[cipher.Length + tag.Length];
        Buffer.BlockCopy(cipher, 0, result, 0, cipher.Length);
        Buffer.BlockCopy(tag, 0, result, cipher.Length, tag.Length);
        return result;
    }

    public static byte[] AeadDecrypt(byte[] key, byte[] nonce, byte[] cipherWithTag, byte[] aad)
    {
        var plaintext = new byte[Math.Max(0, cipherWithTag.Length - Format.AeadTagSize)];
        using var gcm = new AesGcm(key, Format.AeadTagSize);
        AeadDecrypt(gcm, nonce, cipherWithTag, plaintext, aad);
        return plaintext;
    }

    // Decrypts cipherWithTag (ciphertext || 16-byte tag) into plaintext, which must be exactly the
    // ciphertext's length. Lets a caller reuse one AesGcm and its own buffers across many entries.
    // A tag that does not authenticate throws InvalidDataException whose InnerException is the
    // AuthenticationTagMismatchException (Archive.VerifyKey tells it apart from a malformed blob by that).
    internal static void AeadDecrypt(AesGcm gcm, ReadOnlySpan<byte> nonce, ReadOnlySpan<byte> cipherWithTag,
        Span<byte> plaintext, ReadOnlySpan<byte> aad)
    {
        if (cipherWithTag.Length < Format.AeadTagSize)
        {
            throw new InvalidDataException("hba crypto: ciphertext too short for a tag");
        }
        int cipherLen = cipherWithTag.Length - Format.AeadTagSize;
        try
        {
            gcm.Decrypt(nonce, cipherWithTag.Slice(0, cipherLen), cipherWithTag.Slice(cipherLen, Format.AeadTagSize),
                plaintext, aad);
        }
        catch (AuthenticationTagMismatchException ex)
        {
            throw new InvalidDataException("hba crypto: decrypt/authentication failed (wrong key or tampered)", ex);
        }
    }

    public static byte[] RandomBytes(int count)
    {
        var bytes = new byte[count];
        RandomNumberGenerator.Fill(bytes);
        return bytes;
    }
}
