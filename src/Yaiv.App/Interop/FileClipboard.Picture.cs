// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

internal static partial class FileClipboard
{
    // The receiver can request any of these in any order, even after exit.
    // Do all file I/O, encoding and allocation before opening the clipboard.
    internal sealed class Picture : IDisposable
    {
        private const uint Dib = 8;
        private const long MaxEncoded = 256L << 20;
        private nint _bitmap, _encoded, _file, _effect;
        private uint _format;
        public bool IsGif { get; private set; }

        public unsafe void PrepareBitmap(NativeImage pixels, string? path, out bool opaque)
        {
            var info = pixels.Info;
            int width = checked((int)info.Width), height = checked((int)info.Height);
            int row = checked(width * 4), size = checked(row * height);
            byte* src = pixels.Pixels;
            if (info.PixelFormat != NativePixelFormat.Bgra8Premultiplied || src == null ||
                info.Stride < row || width <= 0 || height <= 0) throw new InvalidDataException();
            bool solid = true;
            _bitmap = Allocate(checked(40 + size), ptr =>
            {
                // BITMAPINFOHEADER, 32-bit bottom-up BGRA. Copy only active pixels.
                Marshal.WriteInt32(ptr, 40);
                Marshal.WriteInt32(ptr, 4, width);
                Marshal.WriteInt32(ptr, 8, height);
                Marshal.WriteInt16(ptr, 12, 1);
                Marshal.WriteInt16(ptr, 14, 32);
                Marshal.WriteInt32(ptr, 20, size);
                for (int y = 0; y < height; y++)
                {
                    var input = new ReadOnlySpan<byte>(src + (long)y * info.Stride, row);
                    input.CopyTo(new Span<byte>((byte*)ptr + 40 + (height - 1 - y) * row, row));
                    // Alpha may be present even when every pixel is opaque.
                    if (solid && MemoryMarshal.Cast<byte, uint>(input).ContainsAnyExceptInRange(0xff000000u, uint.MaxValue))
                        solid = false;
                }
            });
            GC.KeepAlive(pixels);
            opaque = solid;
            if (path == null) return;
            _file = AllocateFileList([path]);
            _effect = Allocate(4, p => Marshal.WriteInt32(p, 1)); // copy, never move
        }

        // Never include original metadata in an explicit pixels-only copy.
        public unsafe bool TryUseSource(string path, long size, string kind, bool includeFile)
        {
            if (size is < 8 or > MaxEncoded || !includeFile) return false;
            var ext = Path.GetExtension(path.AsSpan());
            bool png = ext.Equals(".png", StringComparison.OrdinalIgnoreCase);
            bool gif = kind == "GIF";
            if (gif ? !ext.Equals(".gif", StringComparison.OrdinalIgnoreCase)
                    : !png && (kind != "JFIF" || !(ext.Equals(".jpg", StringComparison.OrdinalIgnoreCase) ||
                                                  ext.Equals(".jpeg", StringComparison.OrdinalIgnoreCase)))) return false;
            if (png) kind = "PNG";
            bool valid = false;
            try
            {
                using var file = File.OpenRead(path);
                if (file.Length != size) return false;
                _encoded = Allocate((int)size, p =>
                {
                    var bytes = new Span<byte>((void*)p, (int)size);
                    file.ReadExactly(bytes);
                    valid = png ? StaticPng(bytes) : gif
                        ? bytes.StartsWith("GIF89a"u8) || bytes.StartsWith("GIF87a"u8)
                        : bytes[0] == 255 && bytes[1] == 216 && bytes[2] == 255;
                });
            }
            catch (IOException) { return false; }
            catch (UnauthorizedAccessException) { return false; }
            if (!valid)
            {
                GlobalFree(_encoded);
                _encoded = 0;
                return false;
            }
            _format = RegisterClipboardFormat(kind);
            IsGif = gif;
            return true;
        }

        private static bool StaticPng(ReadOnlySpan<byte> bytes)
        {
            if (!bytes.StartsWith(new byte[] { 137, 80, 78, 71, 13, 10, 26, 10 })) return false;
            bytes = bytes[8..];
            while (bytes.Length >= 12)
            {
                uint length = BinaryPrimitives.ReadUInt32BigEndian(bytes);
                if (length > bytes.Length - 12) return false;
                var type = bytes.Slice(4, 4);
                if (type.SequenceEqual("acTL"u8) || type.SequenceEqual("cICP"u8) ||
                    type.SequenceEqual("eXIf"u8) || type.SequenceEqual("iCCP"u8)) return false;
                if (type.SequenceEqual("IDAT"u8)) return true;
                bytes = bytes[(12 + (int)length)..];
            }
            return false;
        }

        public bool EncodeJpeg(NativeImage pixels)
        {
            _format = RegisterClipboardFormat("JFIF");
            _encoded = NativeMethods.ClipboardJpeg(pixels);
            return _encoded != 0;
        }

        public unsafe void EncodeGif(string path, int turns, DecodeCancellation cancel, NativeImage? snapshot)
        {
            _format = RegisterClipboardFormat("GIF");
            _encoded = NativeMethods.ClipboardGif(path, turns, cancel.FlagPointer, snapshot?.RawHandle ?? 0);
            GC.KeepAlive(snapshot);
            if (_encoded == 0) throw new InvalidDataException();
            IsGif = true;
        }

        public unsafe void SetPng(Stream png)
        {
            using (png)
            {
                _format = RegisterClipboardFormat("PNG");
                int size = checked((int)png.Length);
                _encoded = Allocate(size, p => png.ReadExactly(new Span<byte>((void*)p, size)));
            }
        }

        public bool TryPublish(nint owner, uint expected, DecodeCancellation cancel)
        {
            if (_bitmap == 0 || _encoded == 0 || _format == 0 || owner == 0 ||
                (_file != 0 && PreferredEffect == 0)) throw new IOException();
            if (!OpenClipboard(owner)) return false;
            try
            {
                if (cancel.IsCancelled || GetClipboardSequenceNumber() != expected) return false;
                if (!EmptyClipboard()) throw new IOException();
                try
                {
                    Give(_format, ref _encoded);
                    Give(Dib, ref _bitmap);
                    if (_file != 0)
                    {
                        Give(DropFiles, ref _file);
                        Give(PreferredEffect, ref _effect);
                    }
                }
                catch
                {
                    EmptyClipboard();
                    throw;
                }
                return true;
            }
            finally { CloseClipboard(); }
        }

        private static void Give(uint format, ref nint data)
        {
            if (SetClipboardData(format, data) == 0) throw new IOException();
            data = 0;
        }

        public void Dispose()
        {
            foreach (var handle in new[] { _bitmap, _encoded, _file, _effect })
                if (handle != 0) GlobalFree(handle);
            _bitmap = _encoded = _file = _effect = 0;
        }
    }
}
