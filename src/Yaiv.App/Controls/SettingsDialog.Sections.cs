// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;
using Windows.UI.ViewManagement;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    // Keep the WinUI expander header and accessibility behavior. The stock
    // template translates its content after reserving all of the layout space.
    // Here a single reveal drives both the content and the following rows.
    private static ControlTemplate CreateSectionTemplate() => (ControlTemplate)XamlReader.Load($$$"""
        <ControlTemplate xmlns="{{{XamlNamespace}}}" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
                         TargetType="Expander">
            <StackPanel>
                <!-- WinUI excludes this ID from the expander's accessible children to avoid a cycle. -->
                <ToggleButton x:Name="ExpanderHeader" AutomationProperties.AutomationId="ExpanderToggleButton"
                    Style="{StaticResource ExpanderHeaderDownStyle}"
                    Background="{ThemeResource ExpanderHeaderBackground}" BorderThickness="{ThemeResource ExpanderHeaderBorderThickness}"
                    MinHeight="{TemplateBinding MinHeight}" HorizontalAlignment="Stretch"
                    Content="{TemplateBinding Header}" CornerRadius="{TemplateBinding CornerRadius}"
                    IsChecked="{Binding IsExpanded, Mode=TwoWay, RelativeSource={RelativeSource TemplatedParent}}" />
                <Border x:Name="ExpanderContentClip">
                    <Border x:Name="ExpanderContent">
                        <ContentPresenter Content="{TemplateBinding Content}" HorizontalContentAlignment="Stretch" />
                    </Border>
                </Border>
            </StackPanel>
        </ControlTemplate>
        """);

    private static Expander CreateSection(ControlTemplate template, string title, UIElement content)
    {
        var frame = (Border)XamlReader.Load($$$"""
            <Border xmlns="{{{XamlNamespace}}}" Background="{ThemeResource ExpanderContentBackground}"
                    BorderBrush="{ThemeResource ExpanderContentBorderBrush}" BorderThickness="1,0,1,1"
                    Padding="16" CornerRadius="0,0,4,4" />
            """);
        frame.Child = content;
        var body = new SectionBody(frame);
        var section = new Expander
        {
            Header = title, Content = body, Template = template,
            HorizontalAlignment = HorizontalAlignment.Stretch
        };
        section.Expanding += (_, _) => body.SetOpen(true);
        section.Collapsed += (_, _) => body.SetOpen(false);
        return section;
    }

    private sealed class SectionBody : Panel
    {
        private readonly RectangleGeometry _clip = new();
        private readonly Stopwatch _clock = new();
        private double _progress, _start, _target;

        internal SectionBody(Border content)
        {
            Children.Add(content);
            Clip = _clip;
            Visibility = Visibility.Collapsed;
            Unloaded += (_, _) => Finish();
        }

        internal void SetOpen(bool open)
        {
            _target = open ? 1 : 0;
            if (open) Visibility = Visibility.Visible;
            IsHitTestVisible = open;
            if (_progress == _target || !new UISettings().AnimationsEnabled)
            {
                Finish();
                return;
            }
            _start = _progress;
            if (!_clock.IsRunning) CompositionTarget.Rendering += Tick;
            _clock.Restart();
        }

        private void Tick(object? sender, object args)
        {
            double duration = (_target == 1 ? 240 : 190) * Math.Sqrt(Math.Abs(_target - _start));
            double t = _clock.Elapsed.TotalMilliseconds / duration;
            if (t >= 1) { Finish(); return; }
            _progress = _target + (_start - _target) * Math.Pow(1 - t, 3);
            InvalidateMeasure();
        }

        private void Finish()
        {
            if (_clock.IsRunning) CompositionTarget.Rendering -= Tick;
            _clock.Stop();
            _progress = _target;
            Visibility = _target == 1 ? Visibility.Visible : Visibility.Collapsed;
            InvalidateMeasure();
        }

        protected override Size MeasureOverride(Size availableSize)
        {
            // Measure at full height so labels and buttons don't reflow during the slide.
            var child = Children[0];
            child.Measure(new Size(availableSize.Width, double.PositiveInfinity));
            return new Size(child.DesiredSize.Width, child.DesiredSize.Height * _progress);
        }

        protected override Size ArrangeOverride(Size finalSize)
        {
            var child = Children[0];
            double height = child.DesiredSize.Height;
            child.Arrange(new Rect(0, finalSize.Height - height, finalSize.Width, height));
            _clip.Rect = new Rect(0, 0, finalSize.Width, finalSize.Height);
            return finalSize;
        }
    }
}
