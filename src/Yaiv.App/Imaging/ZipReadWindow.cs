// SPDX-License-Identifier: GPL-3.0-or-later
namespace Yaiv.App.Imaging;

/// <summary>Bounded read-ahead for a seekable network ZIP. The archive owns one
/// cursor, serialized by ArchiveBook. Keep the tail and the first page across
/// the signature / directory / local header seeks.</summary>
internal sealed class ZipReadWindow(Stream source) : Stream
{
    private const int BlockSize = 256 * 1024;
    private readonly byte[] _front = new byte[BlockSize], _tail = new byte[128 * 1024], _page = new byte[BlockSize];
    private int _frontSize, _tailSize, _pageSize;
    private long _pageStart;
    public override long Length { get; } = source.Length;
    public override long Position
    {
        get => _position;
        set => _position = value >= 0 ? value : throw new IOException("无效的压缩包偏移量");
    }
    private long _position;
    public override bool CanRead => true;
    public override bool CanSeek => true;
    public override bool CanWrite => false;
    public override long Seek(long offset, SeekOrigin origin)
    {
        long start = origin switch
        {
            SeekOrigin.Begin => 0, SeekOrigin.Current => Position, SeekOrigin.End => Length,
            _ => throw new ArgumentOutOfRangeException(nameof(origin))
        };
        return Position = checked(start + offset);
    }

    public override int Read(byte[] buffer, int offset, int count) => Read(buffer.AsSpan(offset, count));
    public override int Read(Span<byte> destination)
    {
        int copied = 0;
        while (!destination.IsEmpty && Position < Length)
        {
            int n;
            if (Position < _front.Length)
                n = Copy(_front, 0, ref _frontSize, destination);
            else if (Position >= Length - _tail.Length)
                n = Copy(_tail, Length - _tail.Length, ref _tailSize, destination);
            else
            {
                if (Position < _pageStart || Position - _pageStart >= _pageSize)
                {
                    _pageStart = Position;
                    _pageSize = 0;
                }
                n = Copy(_page, _pageStart, ref _pageSize, destination);
            }
            Position += n;
            copied += n;
            destination = destination[n..];
        }
        return copied;
    }

    private int Copy(byte[] block, long start, ref int size, Span<byte> destination)
    {
        if (size == 0)
        {
            source.Position = start;
            int count = (int)Math.Min(Length - start, block.Length);
            source.ReadExactly(block.AsSpan(0, count));
            size = count;
        }
        int index = (int)(Position - start);
        int n = Math.Min(size - index, destination.Length);
        block.AsSpan(index, n).CopyTo(destination);
        return n;
    }

    public override void Flush() { }
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    protected override void Dispose(bool disposing)
    {
        if (disposing) source.Dispose();
        base.Dispose(disposing);
    }
}
