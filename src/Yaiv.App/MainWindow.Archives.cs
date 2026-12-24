// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Imaging;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private ArchiveBook? _book;
    private CancellationTokenSource? _openingBook;

    private bool BlockBookChanges()
    {
        if (_book == null) return false;
        ShowHint("压缩包为只读。请打开图片后按 Ctrl+S 另存到其他文件夹");
        return true;
    }

    private void SetBook(ArchiveBook? next)
    {
        var old = _book;
        if (old == next) return;
        _book = next;
        if (old != null) _ = Task.Run(old.Dispose);
        if (next == null) return;
        // The native folder cache expects real files. Archive requests use the
        // cancellable viewer lane and a short page read-ahead queue instead.
        UnhookPump();
        _cache?.Dispose();
        _cache = null;
    }

    private async Task<ArchiveBook?> OpenBookAsync(string path, int generation)
    {
        using var cancel = new CancellationTokenSource();
        _openingBook = cancel;
        string? password = null;
        try
        {
            ShowHint("正在读取压缩包目录…");
            while (true)
            {
                try
                {
                    var book = await Task.Run(() => ArchiveBook.Open(path,password,cancel.Token));
                    if (generation == _openGeneration && !_closing) return book;
                    _ = Task.Run(book.Dispose);
                    return null;
                }
                catch (Exception ex) when (password == null && (ex is ArchiveBook.PasswordRequired ||
                    ex.GetType().Name.Contains("Password") || ex.Message.Contains("password",StringComparison.OrdinalIgnoreCase)))
                {
                    if (cancel.IsCancellationRequested || RootGrid.XamlRoot == null) return null;
                    var box = new PasswordBox { PlaceholderText = "输入密码，仅本次使用" };
                    var dialog = new ContentDialog { Title = "打开加密压缩包", Content = box,
                        XamlRoot = RootGrid.XamlRoot, PrimaryButtonText = "打开", CloseButtonText = "取消",
                        DefaultButton = ContentDialogButton.Primary };
                    _galleryDialogOpen = true;
                    try { if (await dialog.ShowAsync() != ContentDialogResult.Primary) return null; }
                    finally { _galleryDialogOpen = false; }
                    password = box.Password;
                }
            }
        }
        catch (Exception ex)
        {
            if (!cancel.IsCancellationRequested) ShowOpenError(ex is InvalidDataException ? ex.Message :
                "无法读取压缩包，请检查密码、文件完整性或压缩方式");
            return null;
        }
        finally { if (_openingBook == cancel) _openingBook = null; }
    }
}
