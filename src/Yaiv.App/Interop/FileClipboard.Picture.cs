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

        public bool TryPrepareRaw(NativeImage image, string? path)
        {
            _encoded = NativeMethods.ClipboardRaw(image, out _bitmap);
            if (_encoded == 0) return false;
            _format = RegisterClipboardFormat("JFIF");
            PrepareFile(path);
            return true;
        }

        public unsafe void PrepareBitmap(NativeImage pixels, string? path, out bool opaque)
        {
            var info = pixels.Info;
            int width = checked((int)info.Width), height = checked((int)info.Height);
            int row = checked(width * 4), size = checked(row * height);
            byte* src = pixels.Pixels;
            if (info.PixelFormat != NativePixelFormat.Bgra8Premultiplied || src == null ||
                info.Stride < row || width <= 0 || height <= 0) throw new InvalidDataException();
            int solid = 1;
            _bitmap = Allocate(checked(40 + size), ptr =>
            {
                // BITMAPINFOHEADER, 32-bit bottom-up BGRA. Copy only active pixels.
                Marshal.WriteInt32(ptr, 40);
                Marshal.WriteInt32(ptr, 4, width);
                Marshal.WriteInt32(ptr, 8, height);
                Marshal.WriteInt16(ptr, 12, 1);
                Marshal.WriteInt16(ptr, 14, 32);
                Marshal.WriteInt32(ptr, 20, size);
                // Fault in and fill disjoint bands in parallel on large images. Leave
                // cores for the viewer and keep small copies on the calling worker.
                int bands = Math.Clamp(size / (4 << 20), 1,
                    Math.Min(height, Math.Min(4, (Environment.ProcessorCount + 1) / 2)));
                void CopyBand(int band)
                {
                    int start = height * band / bands;
                    int end = height * (band + 1) / bands;
                    bool allOpaque = true;
                    for (int y = start; y < end; y++)
                    {
                        var input = new ReadOnlySpan<byte>(src + (long)y * info.Stride, row);
                        input.CopyTo(new Span<byte>((byte*)ptr + 40 + (height - 1 - y) * row, row));
                        // Test real alpha while this row is hot. Ignore source padding.
                        if (allOpaque && MemoryMarshal.Cast<byte, uint>(input).ContainsAnyExceptInRange(0xff000000u, uint.MaxValue))
                            allOpaque = false;
                    }
                    if (!allOpaque) Interlocked.Exchange(ref solid, 0);
                }
                if (bands == 1) CopyBand(0);
                else Parallel.For(0, bands, CopyBand);
            });
            GC.KeepAlive(pixels);
            opaque = solid != 0;
            PrepareFile(path);
        }

        private void PrepareFile(string? path)
        {
            if (path == null) return;
            _file = AllocateFileList([path]);
            _effect = Allocate(4, p => Marshal.WriteInt32(p, 1)); // copy, never move
        }

        // Never include original metadata in an explicit pixels-only copy.
        public unsafe bool TryUseSource(string path, long size, string kind, bool includeFile)
        {
            if (size is < 8 or > MaxEncoded || !includeFile) return false;
            var ext = Path.GetExtension(path).ToLowerInvariant();
            bool png = ext == ".png";
            bool gif = kind == "GIF";
            bool jpeg = kind == "JFIF" && ext is ".jpg" or ".jpeg" or ".jpe" or ".jfif" or ".jif" or ".jfi";
            if (gif ? ext != ".gif" : !png && !jpeg) return false;
            if (png) kind = "PNG";
            bool valid = false;
            try
            {
                using var file = File.OpenRead(path);
                if (file.Length != size) return false;
                _encoded = Allocate((int)size, p =>
                {
                    var bytes = new Span<byte>((void*)p, (int)size);
                    if (png)
                    {
                        valid = ReadStaticPng(file, bytes);
                        return;
                    }
                    file.ReadExactly(bytes);
                    valid = gif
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

        private static bool ReadStaticPng(Stream file, Span<byte> bytes)
        {
            // Profiles, orientation and animation are often signalled in the
            // first few chunks. Avoid reading a large IDAT that we will discard.
            int loaded = Math.Min(bytes.Length, 4096);
            file.ReadExactly(bytes[..loaded]);
            if (!bytes.StartsWith(new byte[] { 137, 80, 78, 71, 13, 10, 26, 10 })) return false;
            int offset = 8;
            while (offset <= bytes.Length - 12)
            {
                if (offset + 8 > loaded)
                {
                    file.ReadExactly(bytes[loaded..]);
                    loaded = bytes.Length;
                }
                uint length = BinaryPrimitives.ReadUInt32BigEndian(bytes[offset..]);
                if (length > bytes.Length - offset - 12) return false;
                var type = bytes.Slice(offset + 4, 4);
                if (type.SequenceEqual("acTL"u8) || type.SequenceEqual("cICP"u8) ||
                    type.SequenceEqual("eXIf"u8) || type.SequenceEqual("iCCP"u8)) return false;
                if (type.SequenceEqual("IDAT"u8))
                {
                    file.ReadExactly(bytes[loaded..]);
                    return true;
                }
                offset += 12 + (int)length;
            }
            return false;
        }

        public bool EncodeJpeg(NativeImage pixels)
        {
            _format = RegisterClipboardFormat("JFIF");
            _encoded = NativeMethods.ClipboardJpeg(pixels);
            return _encoded != 0;
        }

        public bool EncodePng(NativeImage pixels)
        {
            _format = RegisterClipboardFormat("PNG");
            _encoded = NativeMethods.ClipboardPng(pixels);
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
