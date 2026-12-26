// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private bool _astroGridEnabled;
    private int _replaceAstroRenditionSequence = -1;
    private bool AstroGridActive => _astroGridEnabled && Viewer.SupportsAstroGrid && ImageIsAstronomical && !_editing;
    private bool AstroGridUsesCache => AstroGridActive && _cache is not null && _currentIndex >= 0 &&
        _shownIndex == _currentIndex;

    private static bool IsAstroGridPath(string path) => Path.GetExtension(path).ToLowerInvariant() is
        ".fit" or ".fits" or ".fts" or ".fz" or ".xisf" ||
        path.EndsWith(".fit.gz", StringComparison.OrdinalIgnoreCase) ||
        path.EndsWith(".fits.gz", StringComparison.OrdinalIgnoreCase) ||
        path.EndsWith(".fts.gz", StringComparison.OrdinalIgnoreCase);

    private void AstroGridButton_Click(object sender, RoutedEventArgs e) => ToggleAstroGrid();

    private void ToggleAstroGrid()
    {
        if (!ImageIsAstronomical || _shownSequence != _sequence || !Viewer.SupportsAstroGrid)
        {
            return;
        }
        _astroGridEnabled = !_astroGridEnabled;
        Viewer.SetAstroGrid(AstroGridActive, animate: true);
        SyncAstroGridPrefetch();
        UpdateImageTools();
        if (AstroGridActive)
        {
            if (_fitsLinear && AstroGridUsesCache && _fitsRenditionSequence == _sequence)
            {
                RefreshAstroGridRendition();
            }
            else
            {
                RequestFullIfNeeded();
            }
        }
        else
        {
            // An outstanding cache lookup may target the old stretch variant.
            _awaitFullIndex = -1;
            _fullRequestedSequence = -1;
            if (_replaceAstroRenditionSequence == _sequence)
            {
                _replaceAstroRenditionSequence = -1;
                _awaitIndex = -1;
                if (_currentPath is not null)
                {
                    ApplyFitsRendition(_currentPath);
                }
            }
        }
        Viewer.Focus(FocusState.Programmatic);
    }

    private void SyncAstroGridPrefetch() => _cache?.SetAstroGrid(
        _astroGridEnabled && Viewer.SupportsAstroGrid && !_editing, _fitsLinear);

    private void UpdateAstroGridButton(bool astronomical)
    {
        AstroGridButton.Visibility = astronomical && Viewer.SupportsAstroGrid ? Visibility.Visible : Visibility.Collapsed;
        bool active = AstroGridActive;
        AstroGridText.Text = active ? Viewer.AstroGridIsSharp ? "九宫格 · 1:1" : "九宫格 · 预览" : "九宫格";
        string description = active ? "退出九宫格" : "九宫格检查星点像差";
        AutomationProperties.SetName(AstroGridButton, description);
        SetViewTip(AstroGridButton, description, Settings.ViewAction.AstroGrid);
    }

    private void RefreshAstroGridRendition()
    {
        _fitsCancel?.Cancel();
        _fitsRenditionSequence = -1;
        _fullRequestedSequence = -1;
        _awaitFullIndex = -1;
        _replaceAstroRenditionSequence = _sequence;
        _awaitIndex = _currentIndex;
        _cache!.Request(_currentIndex, QualityTier.Preview);
        HookPump();
    }

    private void WatchAstroGridDetail(bool playback)
    {
        if (!AstroGridActive || !Viewer.NeedsFullResolution)
        {
            return;
        }
        if (playback && AstroGridUsesCache)
        {
            // The native planner only decodes full images during burst when
            // the consecutive screen-sized frames are comfortably buffered.
            _awaitFullIndex = _currentIndex;
            _awaitFullSequence = _sequence;
        }
        else if (!playback)
        {
            RequestFullIfNeeded();
        }
    }
}
