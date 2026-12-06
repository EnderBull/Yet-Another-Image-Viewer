// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.Text;

namespace Yaiv.App.Imaging;

/// <summary>
/// Fast, allocation-light color profile / ICC description reader for the bottom status bar.
/// Parses embedded ICC profiles from JPEG (APP2 ICC_PROFILE), PNG (iCCP / sRGB / cICP),
/// WebP (RIFF ICCP), and TIFF (tag 34675) headers without decoding pixels.
/// Falls back cleanly to "sRGB" when no explicit profile is present.
/// </summary>
internal static class ColorProfileReader
{
    public static string ReadProfileName(string path)
    {
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            if (fs.Length < 12)
            {
                return "sRGB";
            }

            Span<byte> head = stackalloc byte[12];
            if (fs.Read(head) < 12)
            {
                return "sRGB";
            }
            fs.Position = 0;

            byte[]? icc = null;
            string? fallback = null;

            // JPEG: FF D8
            if (head[0] == 0xFF && head[1] == 0xD8)
            {
                icc = TryExtractJpegIcc(fs);
            }
            // PNG: 89 50 4E 47 0D 0A 1A 0A
            else if (head[0] == 0x89 && head[1] == 0x50 && head[2] == 0x4E && head[3] == 0x47)
            {
                (icc, fallback) = TryExtractPngColor(fs);
            }
            // WebP: RIFF .... WEBP
            else if (head[0] == (byte)'R' && head[1] == (byte)'I' && head[2] == (byte)'F' && head[3] == (byte)'F' &&
                     head[8] == (byte)'W' && head[9] == (byte)'E' && head[10] == (byte)'B' && head[11] == (byte)'P')
            {
                icc = TryExtractWebpIcc(fs);
            }
            // TIFF: II*\0 or MM\0*
            else if ((head[0] == (byte)'I' && head[1] == (byte)'I' && head[2] == 42 && head[3] == 0) ||
                     (head[0] == (byte)'M' && head[1] == (byte)'M' && head[2] == 0 && head[3] == 42))
            {
                icc = TryExtractTiffIcc(fs, littleEndian: head[0] == (byte)'I');
            }

            if (icc is not null)
            {
                string? desc = ParseIccDescription(icc);
                if (!string.IsNullOrWhiteSpace(desc))
                {
                    return NormalizeProfileLabel(desc);
                }
            }
            return fallback ?? "sRGB";
        }
        catch
        {
            return "sRGB";
        }
    }

    internal static string NormalizeProfileLabel(string raw)
    {
        string trimmed = raw.Trim();
        if (trimmed.Contains("Display P3", StringComparison.OrdinalIgnoreCase) ||
            trimmed.Contains("DisplayP3", StringComparison.OrdinalIgnoreCase))
        {
            return "Display P3";
        }
        if (trimmed.Contains("Adobe RGB", StringComparison.OrdinalIgnoreCase) ||
            trimmed.Contains("AdobeRGB", StringComparison.OrdinalIgnoreCase))
        {
            return "Adobe RGB";
        }
        if (trimmed.Contains("ProPhoto", StringComparison.OrdinalIgnoreCase))
        {
            return "ProPhoto RGB";
        }
        if (trimmed.Contains("Rec. 2020", StringComparison.OrdinalIgnoreCase) ||
            trimmed.Contains("BT.2020", StringComparison.OrdinalIgnoreCase) ||
            trimmed.Contains("ITU-R BT.2020", StringComparison.OrdinalIgnoreCase))
        {
            return "Rec. 2020";
        }
        if (trimmed.Contains("sRGB", StringComparison.OrdinalIgnoreCase))
        {
            return "sRGB";
        }
        return trimmed.Length > 28 ? trimmed[..28] + "…" : trimmed;
    }

    private static byte[]? TryExtractJpegIcc(Stream s)
    {
        s.Position = 2;
        byte[]? firstChunk = null;
        var chunks = new SortedDictionary<int, byte[]>();
        Span<byte> hdr = stackalloc byte[4];

        while (s.Position + 4 <= s.Length)
        {
            int b = s.ReadByte();
            if (b != 0xFF)
            {
                break;
            }
            int marker;
            do
            {
                marker = s.ReadByte();
            } while (marker == 0xFF);

            if (marker < 0 || marker == 0xDA || marker == 0xD9) // SOS or EOI
            {
                break;
            }
            if (marker is >= 0xD0 and <= 0xD7 or 0x01)
            {
                continue;
            }
            if (s.Read(hdr[..2]) < 2)
            {
                break;
            }
            int segLen = BinaryPrimitives.ReadUInt16BigEndian(hdr[..2]) - 2;
            if (segLen < 0 || s.Position + segLen > s.Length)
            {
                break;
            }

            if (marker == 0xE2 && segLen > 14) // APP2
            {
                byte[] buf = new byte[segLen];
                if (s.Read(buf, 0, segLen) == segLen &&
                    Encoding.ASCII.GetString(buf, 0, 12) == "ICC_PROFILE\0")
                {
                    int seq = buf[12];
                    int total = buf[13];
                    byte[] payload = buf[14..];
                    if (total <= 1)
                    {
                        firstChunk = payload;
                        break;
                    }
                    chunks[seq] = payload;
                    if (chunks.Count == total)
                    {
                        break;
                    }
                }
            }
            else
            {
                s.Seek(segLen, SeekOrigin.Current);
            }
        }

        if (firstChunk is not null)
        {
            return firstChunk;
        }
        if (chunks.Count == 0)
        {
            return null;
        }
        using var ms = new MemoryStream();
        foreach (byte[] part in chunks.Values)
        {
            ms.Write(part, 0, part.Length);
        }
        return ms.ToArray();
    }

    private static (byte[]? Icc, string? Fallback) TryExtractPngColor(Stream s)
    {
        s.Position = 8;
        Span<byte> hdr = stackalloc byte[8];
        Span<byte> cicp = stackalloc byte[4];
        string? fallback = null;

        while (s.Position + 12 <= s.Length)
        {
            if (s.Read(hdr) < 8)
            {
                break;
            }
            uint len = BinaryPrimitives.ReadUInt32BigEndian(hdr[..4]);
            string type = Encoding.ASCII.GetString(hdr[4..8]);
            if (type == "IDAT" || type == "IEND" || len > 4 * 1024 * 1024 || s.Position + len + 4 > s.Length)
            {
                break;
            }

            if (type == "iCCP" && len > 2)
            {
                byte[] data = new byte[len];
                if (s.Read(data, 0, (int)len) == (int)len)
                {
                    int nul = Array.IndexOf(data, (byte)0);
                    if (nul > 0)
                    {
                        string name = Encoding.Latin1.GetString(data, 0, nul);
                        if (!string.IsNullOrWhiteSpace(name))
                        {
                            fallback = NormalizeProfileLabel(name);
                        }
                    }
                }
                s.Seek(4, SeekOrigin.Current);
                if (fallback is not null)
                {
                    return (null, fallback);
                }
                continue;
            }
            if (type == "cICP" && len == 4)
            {
                if (s.Read(cicp) == 4)
                {
                    // primaries: 1=BT.709/sRGB, 9=BT.2020, 12=Display P3; transfer: 16=PQ, 18=HLG
                    string primaries = cicp[0] switch
                    {
                        12 => "Display P3",
                        9 => "Rec. 2020",
                        _ => "sRGB",
                    };
                    string tf = cicp[1] switch
                    {
                        16 => " PQ HDR",
                        18 => " HLG HDR",
                        _ => "",
                    };
                    fallback = primaries + tf;
                }
                s.Seek(4, SeekOrigin.Current);
                continue;
            }
            if (type == "sRGB")
            {
                fallback ??= "sRGB";
            }

            s.Seek(len + 4, SeekOrigin.Current);
        }
        return (null, fallback);
    }

    private static byte[]? TryExtractWebpIcc(Stream s)
    {
        s.Position = 12;
        Span<byte> hdr = stackalloc byte[8];
        while (s.Position + 8 <= s.Length)
        {
            if (s.Read(hdr) < 8)
            {
                break;
            }
            string fourcc = Encoding.ASCII.GetString(hdr[..4]);
            uint len = BinaryPrimitives.ReadUInt32LittleEndian(hdr[4..8]);
            long padded = len + (len & 1);
            if (len > 4 * 1024 * 1024 || s.Position + len > s.Length)
            {
                break;
            }
            if (fourcc == "ICCP" && len >= 128)
            {
                byte[] icc = new byte[len];
                if (s.Read(icc, 0, (int)len) == (int)len)
                {
                    return icc;
                }
                break;
            }
            s.Seek(padded, SeekOrigin.Current);
        }
        return null;
    }

    private static byte[]? TryExtractTiffIcc(Stream s, bool littleEndian)
    {
        Span<byte> buf = stackalloc byte[12];
        s.Position = 4;
        if (s.Read(buf[..4]) < 4)
        {
            return null;
        }
        uint ifdOffset = littleEndian
            ? BinaryPrimitives.ReadUInt32LittleEndian(buf[..4])
            : BinaryPrimitives.ReadUInt32BigEndian(buf[..4]);
        if (ifdOffset + 2 > s.Length)
        {
            return null;
        }
        s.Position = ifdOffset;
        if (s.Read(buf[..2]) < 2)
        {
            return null;
        }
        ushort count = littleEndian
            ? BinaryPrimitives.ReadUInt16LittleEndian(buf[..2])
            : BinaryPrimitives.ReadUInt16BigEndian(buf[..2]);
        for (int i = 0; i < count && s.Position + 12 <= s.Length; i++)
        {
            if (s.Read(buf) < 12)
            {
                break;
            }
            ushort tag = littleEndian
                ? BinaryPrimitives.ReadUInt16LittleEndian(buf[..2])
                : BinaryPrimitives.ReadUInt16BigEndian(buf[..2]);
            if (tag == 34675) // InterColorProfile
            {
                uint length = littleEndian
                    ? BinaryPrimitives.ReadUInt32LittleEndian(buf[4..8])
                    : BinaryPrimitives.ReadUInt32BigEndian(buf[4..8]);
                uint offset = littleEndian
                    ? BinaryPrimitives.ReadUInt32LittleEndian(buf[8..12])
                    : BinaryPrimitives.ReadUInt32BigEndian(buf[8..12]);
                if (length >= 128 && length <= 4 * 1024 * 1024 && (long)offset + length <= s.Length)
                {
                    s.Position = offset;
                    byte[] icc = new byte[length];
                    if (s.Read(icc, 0, (int)length) == (int)length)
                    {
                        return icc;
                    }
                }
                break;
            }
        }
        return null;
    }

    private static string? ParseIccDescription(byte[] icc)
    {
        if (icc.Length < 132)
        {
            return null;
        }
        uint tagCount = BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(128, 4));
        if (tagCount > 256)
        {
            return null;
        }
        for (int i = 0; i < tagCount; i++)
        {
            int entryPos = 132 + i * 12;
            if (entryPos + 12 > icc.Length)
            {
                break;
            }
            string sig = Encoding.ASCII.GetString(icc, entryPos, 4);
            if (sig != "desc")
            {
                continue;
            }
            int offset = (int)BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(entryPos + 4, 4));
            int size = (int)BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(entryPos + 8, 4));
            if (offset < 132 || size < 12 || offset + size > icc.Length)
            {
                return null;
            }
            string typeSig = Encoding.ASCII.GetString(icc, offset, 4);
            if (typeSig == "desc" && offset + 12 <= icc.Length)
            {
                int asciiLen = (int)BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(offset + 8, 4));
                if (asciiLen > 1 && offset + 12 + asciiLen <= icc.Length)
                {
                    return Encoding.ASCII.GetString(icc, offset + 12, asciiLen - 1).TrimEnd('\0');
                }
            }
            else if (typeSig == "mluc" && offset + 28 <= icc.Length)
            {
                uint recCount = BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(offset + 8, 4));
                if (recCount >= 1)
                {
                    int strLen = (int)BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(offset + 20, 4));
                    int strOff = (int)BinaryPrimitives.ReadUInt32BigEndian(icc.AsSpan(offset + 24, 4));
                    if (strLen > 0 && offset + strOff + strLen <= icc.Length)
                    {
                        return Encoding.BigEndianUnicode.GetString(icc, offset + strOff, strLen).TrimEnd('\0');
                    }
                }
            }
        }
        return null;
    }
}
