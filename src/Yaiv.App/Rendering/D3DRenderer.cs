// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Yaiv.App.Interop;

namespace Yaiv.App.Rendering;

/// <summary>
/// Owning wrapper of the native Direct3D 11 FP16 scRGB renderer (<c>yaiv_renderer</c>, ABI v3).
/// <see cref="TryCreate"/> and <see cref="CreateTexture"/> may run on any thread; every
/// other member belongs to the UI thread that owns the SwapChainPanel.
/// </summary>
internal sealed unsafe class D3DRenderer : IDisposable
{
    private nint _handle;

    private D3DRenderer(nint handle) => _handle = handle;

    public bool IsDisposed => _handle == nint.Zero;

    /// <summary>Hardware device, or WARP when no usable GPU exists. Null + message on failure.</summary>
    public static D3DRenderer? TryCreate(bool forceWarp, out string? error)
    {
        error = null;
        var config = new NativeRendererConfig
        {
            StructSize = (uint)sizeof(NativeRendererConfig),
            ForceWarp = forceWarp ? 1 : 0,
        };
        int status = NativeMethods.RendererCreate(in config, out nint handle);
        if (status != NativeStatus.Ok || handle == nint.Zero)
        {
            error = NativeMethods.StatusMessage(status);
            return null;
        }
        return new D3DRenderer(handle);
    }

    private nint Handle => _handle != nint.Zero ? _handle : throw new ObjectDisposedException(nameof(D3DRenderer));

    public NativeRendererInfo Info
    {
        get
        {
            var info = new NativeRendererInfo { StructSize = (uint)sizeof(NativeRendererInfo) };
            NativeMethods.RendererGetInfo(Handle, ref info);
            return info;
        }
    }

    public string LastError
    {
        get
        {
            nint h = Handle;
            return NativeMethods.GetUtf8String((byte* b, int s, out int r) => NativeMethods.RendererGetLastError(h, b, s, out r))
                   ?? string.Empty;
        }
    }

    /// <summary>Binds the swap chain to a WinUI 3 SwapChainPanel (its IUnknown / IInspectable pointer).</summary>
    public int AttachPanel(nint swapChainPanel) => NativeMethods.RendererAttachPanel(Handle, swapChainPanel);

    public void DetachPanel() => NativeMethods.RendererDetachPanel(Handle);

    public int Resize(uint width, uint height, float compositionScaleX, float compositionScaleY) =>
        NativeMethods.RendererResize(Handle, width, height, compositionScaleX, compositionScaleY);

    /// <summary>Uploads a decoded image (any thread). The texture keeps the pixels alive.</summary>
    public RendererTexture? CreateTexture(NativeImage image, out int status)
    {
        status = NativeMethods.RendererCreateTexture(Handle, image.RawHandle, out nint texture);
        if (status != NativeStatus.Ok || texture == nint.Zero)
        {
            return null;
        }
        NativeImageInfo info = image.Info;
        return new RendererTexture(texture, info.Width, info.Height);
    }

    /// <summary>texture null clears the layer; rect null = the whole picture.</summary>
    public int SetLayer(int layer, RendererTexture? texture, NativeRectF? imageRect, bool isVector)
    {
        nint tex = texture?.DangerousHandle ?? nint.Zero;
        if (imageRect is NativeRectF rect)
        {
            return NativeMethods.RendererSetLayer(Handle, layer, tex, &rect, isVector ? 1 : 0);
        }
        return NativeMethods.RendererSetLayer(Handle, layer, tex, null, isVector ? 1 : 0);
    }

    public void SetLayerVisible(int layer, bool visible) =>
        NativeMethods.RendererSetLayerVisible(Handle, layer, visible ? 1 : 0);

    public int Render(in NativeRenderParams parameters) => NativeMethods.RendererRender(Handle, in parameters);

    public bool HoldFrame(in NativeRenderParams parameters, nint hwnd, int turns) =>
        NativeMethods.RendererHoldFrame(Handle, in parameters, hwnd, turns) == NativeStatus.Ok;

    public void ReleaseFrame() => NativeMethods.RendererReleaseFrame(Handle);

    /// <summary>Re-reads the HDR state of the monitor showing <paramref name="hwnd"/>.</summary>
    public bool TryUpdateDisplay(nint hwnd, out NativeDisplayInfo info, out bool changed)
    {
        info = new NativeDisplayInfo { StructSize = (uint)sizeof(NativeDisplayInfo) };
        var status = NativeMethods.RendererUpdateDisplay(Handle, hwnd, ref info, out int value);
        changed = value != 0;
        return status == NativeStatus.Ok;
    }

    public void SetFrostedCircles(ReadOnlySpan<NativeFrostedCircle> circles)
    {
        if (circles.IsEmpty)
        {
            NativeMethods.RendererSetFrostedCircles(Handle, null, 0);
            return;
        }
        fixed (NativeFrostedCircle* ptr = circles)
        {
            NativeMethods.RendererSetFrostedCircles(Handle, ptr, circles.Length);
        }
    }

    public void SetFrostedPanels(ReadOnlySpan<NativeFrostedPanel> panels)
    {
        if (panels.IsEmpty)
        {
            NativeMethods.RendererSetFrostedPanels(Handle, null, 0);
            return;
        }
        fixed (NativeFrostedPanel* ptr = panels)
        {
            NativeMethods.RendererSetFrostedPanels(Handle, ptr, panels.Length);
        }
    }

    public void SetFrostedStyle(NativeFrostedStyle style) => NativeMethods.RendererSetFrostedStyle(Handle, ref style);

    public void Trim() => NativeMethods.RendererTrim(Handle);

    public void Dispose()
    {
        nint h = _handle;
        _handle = nint.Zero;
        if (h != nint.Zero)
        {
            NativeMethods.RendererDestroy(h);
        }
    }
}

/// <summary>GPU texture of one decoded image (<c>yaiv_texture</c>).</summary>
internal sealed class RendererTexture : SafeHandle
{
    internal RendererTexture(nint handle, uint width, uint height) : base(nint.Zero, ownsHandle: true)
    {
        SetHandle(handle);
        Width = width;
        Height = height;
    }

    public override bool IsInvalid => handle == nint.Zero;

    /// <summary>Texture size in pixels.</summary>
    public uint Width { get; }

    public uint Height { get; }

    internal nint DangerousHandle => handle;

    protected override bool ReleaseHandle()
    {
        NativeMethods.TextureRelease(handle);
        return true;
    }
}
