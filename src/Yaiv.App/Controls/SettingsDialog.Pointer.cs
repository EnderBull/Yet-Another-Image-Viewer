// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Input;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    // WinUI can replay the disabled owner window's last mouse point while the
    // settings window is active. ListViewItem, ComboBox and ComboBoxItem all
    // cancel a pending selection in OnPointerExited, before routed handlers run.
    // Keep real exits (including drag-out), capture loss and cancellation native.
    private struct MousePress
    {
        private uint _id;
        private ulong _timestamp;

        internal void Remember(PointerRoutedEventArgs e)
        {
            var point = e.GetCurrentPoint(null);
            _id = point.PointerId;
            _timestamp = point.PointerDeviceType == PointerDeviceType.Mouse && point.Properties.IsLeftButtonPressed
                ? point.Timestamp : 0;
        }

        internal readonly bool IsHeld(PointerRoutedEventArgs e) =>
            e.Pointer.PointerDeviceType == PointerDeviceType.Mouse && e.Pointer.PointerId == _id &&
            e.GetCurrentPoint(null).Properties.IsLeftButtonPressed;

        internal readonly bool IsReplay(PointerRoutedEventArgs e)
        {
            if (_timestamp == 0 || e.Pointer.PointerDeviceType != PointerDeviceType.Mouse ||
                e.Pointer.PointerId != _id) return false;
            ulong timestamp = e.GetCurrentPoint(null).Timestamp;
            return timestamp != 0 && timestamp < _timestamp;
        }
    }

    private sealed class CategoryItem : ListViewItem
    {
        private MousePress _press;

        protected override void OnPointerPressed(PointerRoutedEventArgs e)
        {
            _press.Remember(e);
            base.OnPointerPressed(e);
        }

        protected override void OnPointerExited(PointerRoutedEventArgs e)
        {
            if (!_press.IsReplay(e)) base.OnPointerExited(e);
        }
    }

    private sealed class SettingsComboBox : ComboBox
    {
        private MousePress _press;
        private bool _ignoredExit;

        public SettingsComboBox(IEnumerable<string> labels)
        {
            foreach (string label in labels) Items.Add(new SettingsOption { Content = label });
        }

        protected override void OnPointerPressed(PointerRoutedEventArgs e)
        {
            _press.Remember(e);
            base.OnPointerPressed(e);
        }

        protected override void OnPointerExited(PointerRoutedEventArgs e)
        {
            _ignoredExit = _press.IsReplay(e);
            if (!_ignoredExit) base.OnPointerExited(e);
        }

        protected override void OnPointerEntered(PointerRoutedEventArgs e)
        {
            // ComboBox also drops its pressed state on re-entry. Ignore the
            // matching replay only while the same left button is still down.
            bool replay = _ignoredExit && _press.IsHeld(e);
            _ignoredExit = false;
            if (!replay) base.OnPointerEntered(e);
        }
    }

    private sealed class SettingsOption : ComboBoxItem
    {
        private MousePress _press;

        protected override void OnPointerPressed(PointerRoutedEventArgs e)
        {
            _press.Remember(e);
            base.OnPointerPressed(e);
        }

        protected override void OnPointerExited(PointerRoutedEventArgs e)
        {
            if (!_press.IsReplay(e)) base.OnPointerExited(e);
        }
    }
}
