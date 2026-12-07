// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 6 (decision Q18): thin vertical drag handle between the docked folder tree and the
/// gallery (west-east resize cursor, hairline that lights up on hover / drag). Reports the
/// horizontal drag delta in DIPs; the owner clamps and persists the width.
/// </summary>
public sealed partial class ColumnSplitter : Grid
{
    private readonly Rectangle _line;
    private bool _dragging;
    private double _startX;

    public ColumnSplitter()
    {
        Width = 8;
        Background = new SolidColorBrush(Colors.Transparent);
        ProtectedCursor = InputSystemCursor.Create(InputSystemCursorShape.SizeWestEast);
        _line = new Rectangle
        {
            Width = 2,
            HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Stretch,
            IsHitTestVisible = false,
            Opacity = 0.0,
        };
        if (Application.Current.Resources.TryGetValue("AccentFillColorDefaultBrush", out object? accent) && accent is Brush ab)
        {
            _line.Fill = ab;
        }
        else if (Application.Current.Resources.TryGetValue("DividerStrokeColorDefaultBrush", out object? brush) && brush is Brush b)
        {
            _line.Fill = b;
        }
        Children.Add(_line);
        PointerEntered += (_, _) => _line.Opacity = 0.65;
        PointerExited += (_, _) =>
        {
            if (!_dragging)
            {
                _line.Opacity = 0.0;
            }
        };
        PointerPressed += OnPressed;
        PointerMoved += OnMoved;
        PointerReleased += OnReleased;
        PointerCaptureLost += (_, _) => EndDrag();
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(this, "拖动调整目录树宽度");
    }

    /// <summary>Horizontal movement since the press (DIPs, positive = to the right).</summary>
    internal event EventHandler<double>? DragDelta;

    internal event EventHandler? DragCompleted;

    private void OnPressed(object sender, PointerRoutedEventArgs e)
    {
        PointerPoint p = e.GetCurrentPoint(null);
        if (!p.Properties.IsLeftButtonPressed)
        {
            return;
        }
        _dragging = true;
        _startX = p.Position.X;
        _line.Opacity = 0.9;
        CapturePointer(e.Pointer);
        e.Handled = true;
    }

    private void OnMoved(object sender, PointerRoutedEventArgs e)
    {
        if (!_dragging)
        {
            return;
        }
        DragDelta?.Invoke(this, e.GetCurrentPoint(null).Position.X - _startX);
        e.Handled = true;
    }

    private void OnReleased(object sender, PointerRoutedEventArgs e)
    {
        ReleasePointerCapture(e.Pointer);
        EndDrag();
        e.Handled = true;
    }

    private void EndDrag()
    {
        if (!_dragging)
        {
            return;
        }
        _dragging = false;
        _line.Opacity = 0.0;
        DragCompleted?.Invoke(this, EventArgs.Empty);
    }
}
