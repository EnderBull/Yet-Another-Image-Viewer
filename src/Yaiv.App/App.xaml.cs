// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App;

public partial class App : Application
{
    private MainWindow? _window;

    public App()
    {
        InitializeComponent();
    }

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        // Unpackaged app: the shell passes the double-clicked file on the command line.
        string? initialPath = Environment.GetCommandLineArgs()
            .Skip(1)
            .FirstOrDefault(a => !string.IsNullOrWhiteSpace(a) && !a.StartsWith("--", StringComparison.Ordinal));

        AppSettings settings = AppSettings.Load();
        SingleInstanceHost? host = null;
        if (settings.Browse.SingleInstance)
        {
            if (SingleInstanceHost.TryForwardToExistingInstance(initialPath, connectTimeoutMs: 0))
            {
                Environment.Exit(0);
            }

            // Claim the listener before creating a window. A concurrent launch may have won
            // after the first probe or may still be handling another request.
            var dispatcher = Microsoft.UI.Dispatching.DispatcherQueue.GetForCurrentThread();
            host = SingleInstanceHost.TryStart(path => dispatcher.TryEnqueue(() => _window?.OpenForwardedPath(path)));
            if (host is null && SingleInstanceHost.TryForwardToExistingInstance(initialPath))
            {
                Environment.Exit(0);
            }
        }

        // Resolve the target and load the native library while the window is built.
        Task<MainWindow.OpenTarget>? target = string.IsNullOrWhiteSpace(initialPath)
            ? null
            : Task.Run(() => MainWindow.InspectOpenTarget(initialPath, checkNative: true));
        _window = new MainWindow(initialPath, settings, host);
        _window.Activate();
        settings.CaptureLoadedSnapshot();
        if (target is not null)
        {
            _window.OpenInitialPath(initialPath!, target);
        }
    }
}
