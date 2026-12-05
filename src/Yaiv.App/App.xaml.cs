// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;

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
        // Each launch is an independent window/process (decision Q5, default multi-window).
        string? initialPath = Environment.GetCommandLineArgs()
            .Skip(1)
            .FirstOrDefault(a => !string.IsNullOrWhiteSpace(a) && !a.StartsWith("--", StringComparison.Ordinal));

        _window = new MainWindow(initialPath);
        _window.Activate();
    }
}
