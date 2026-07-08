using System.Buffers.Binary;

namespace Hba.Core;

// Reads the 1999-era Helbreath sprite .pak container (see docs/analysis + shared/game/pak.h)
// so item / entity art can be imported into .hba. Layout (little-endian):
//   [file header]  20 bytes
//   [sprite count] u32
//   [entry table]  count x { u32 offset; u32 size }
//   per sprite @ offset:
//     [sprite header] 100 bytes
//     [frame count]   u32
//     [frames]        count x { u16 x,y,w,h; i16 pivot_x, pivot_y }
//     [padding]       4 bytes
//     [image data]    the rest = an embedded image FILE (PNG in the remake's rebuilt sets)
// This reader returns the frame table and the raw embedded image bytes; PNG decoding to RGBA
// happens in the tool layer (keeps Hba.Core free of an image-codec dependency).
public static class PakReader
{
    private const int FileHeaderSize = 20;
    private const int SpriteHeaderSize = 100;
    private const int PostFramePadding = 4;
    private const int FrameRecordSize = 12;

    public sealed class PakSprite
    {
        public List<Frame> Frames = new();
        public byte[] Image = System.Array.Empty<byte>(); // embedded PNG/BMP bytes (empty = blank slot)
    }

    public static List<PakSprite> Read(byte[] bytes)
    {
        if (bytes.Length < FileHeaderSize + 4)
        {
            throw new InvalidDataException("pak too small");
        }
        var span = bytes.AsSpan();
        int p = FileHeaderSize;
        uint count = BinaryPrimitives.ReadUInt32LittleEndian(span.Slice(p)); p += 4;

        var offsets = new uint[count];
        var sizes = new uint[count];
        for (int i = 0; i < count; i++)
        {
            offsets[i] = BinaryPrimitives.ReadUInt32LittleEndian(span.Slice(p)); p += 4;
            sizes[i] = BinaryPrimitives.ReadUInt32LittleEndian(span.Slice(p)); p += 4;
        }

        var sprites = new List<PakSprite>((int)count);
        for (int i = 0; i < count; i++)
        {
            var sprite = new PakSprite();
            if (sizes[i] == 0)
            {
                sprites.Add(sprite); // legitimately empty slot
                continue;
            }
            int q = (int)offsets[i] + SpriteHeaderSize;
            int frameCount = (int)BinaryPrimitives.ReadUInt32LittleEndian(span.Slice(q)); q += 4;
            for (int f = 0; f < frameCount; f++)
            {
                sprite.Frames.Add(new Frame
                {
                    X = BinaryPrimitives.ReadUInt16LittleEndian(span.Slice(q + 0)),
                    Y = BinaryPrimitives.ReadUInt16LittleEndian(span.Slice(q + 2)),
                    W = BinaryPrimitives.ReadUInt16LittleEndian(span.Slice(q + 4)),
                    H = BinaryPrimitives.ReadUInt16LittleEndian(span.Slice(q + 6)),
                    PivotX = BinaryPrimitives.ReadInt16LittleEndian(span.Slice(q + 8)),
                    PivotY = BinaryPrimitives.ReadInt16LittleEndian(span.Slice(q + 10)),
                });
                q += FrameRecordSize;
            }
            q += PostFramePadding;
            int imageLength = (int)sizes[i] - SpriteHeaderSize - 4 - frameCount * FrameRecordSize - PostFramePadding;
            if (imageLength > 0)
            {
                sprite.Image = span.Slice(q, imageLength).ToArray();
            }
            sprites.Add(sprite);
        }
        return sprites;
    }
}
