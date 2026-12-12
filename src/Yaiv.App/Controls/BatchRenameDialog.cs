// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Text;
using Microsoft.UI;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.Media;
using Windows.System;
using Yaiv.App.Interop;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Yaiv.App.Controls;

/// <summary>Capsule kinds; the template syntax mirrors Yaiv.Core batch_rename.h.</summary>
internal enum CapsuleKind
{
    Literal,
    OriginalName,
    Sequence,
    Date,
    Time,
    Camera,
    Resolution,
    Folder,
    Format,
}

/// <summary>One capsule (or literal text run) of the rename template.</summary>
internal sealed class RenameCapsule
{
    public static readonly string[] DateFormats = { "YYYY-MM-DD", "YYYYMMDD", "YYMMDD", "YYYY_MM_DD" };
    public static readonly string[] TimeFormats = { "HH-mm-ss", "HHmmss" };
    public static readonly string[] Separators = { "x", "×", "_" };

    public CapsuleKind Kind { get; init; }
    public string Text { get; set; } = string.Empty;        // literal text / camera fallback
    public int Digits { get; set; } = 3;
    public long Start { get; set; } = 1;
    public long Step { get; set; } = 1;
    public int DateFormat { get; set; }
    public int TimeFormat { get; set; }
    public bool ModifiedOnly { get; set; }
    public int Separator { get; set; }

    public bool IsLiteral => Kind == CapsuleKind.Literal;

    /// <summary>Concise variable syntax shown with bold high contrast in capsules, e.g. "{seq: 3}".</summary>
    public string DisplaySyntax => Kind switch
    {
        CapsuleKind.OriginalName => "{name}",
        CapsuleKind.Sequence => Start == 1 && Step == 1
            ? string.Create(CultureInfo.InvariantCulture, $"{{seq: {Math.Clamp(Digits, 1, 6)}}}")
            : string.Create(CultureInfo.InvariantCulture, $"{{seq: {Math.Clamp(Digits, 1, 6)}, start={Start}, step={Step}}}"),
        CapsuleKind.Date => DateFormat == 0 && !ModifiedOnly
            ? "{date}"
            : $"{{date: {DateFormats[Math.Clamp(DateFormat, 0, 3)]}{(ModifiedOnly ? ", modified" : string.Empty)}}}",
        CapsuleKind.Time => TimeFormat == 0 && !ModifiedOnly
            ? "{time}"
            : $"{{time: {TimeFormats[Math.Clamp(TimeFormat, 0, 1)]}{(ModifiedOnly ? ", modified" : string.Empty)}}}",
        CapsuleKind.Camera => string.IsNullOrEmpty(Text) ? "{camera}" : $"{{camera: {Text}}}",
        CapsuleKind.Resolution => Separator == 0 ? "{res}" : $"{{res: {Separators[Math.Clamp(Separator, 0, 2)]}}}",
        CapsuleKind.Folder => "{folder}",
        CapsuleKind.Format => "{format}",
        _ => Text,
    };

    /// <summary>Short Chinese meaning shown with lighter weight and lower contrast.</summary>
    public string Meaning => Kind switch
    {
        CapsuleKind.OriginalName => "原文件名",
        CapsuleKind.Sequence => "补零序号",
        CapsuleKind.Date => "拍摄日期",
        CapsuleKind.Time => "拍摄时间",
        CapsuleKind.Camera => "相机型号",
        CapsuleKind.Resolution => "分辨率",
        CapsuleKind.Folder => "文件夹名",
        CapsuleKind.Format => "原格式名",
        _ => string.Empty,
    };

    public string Serialize() => Kind switch
    {
        CapsuleKind.Literal => Text.Replace("{", "{{", StringComparison.Ordinal).Replace("}", "}}", StringComparison.Ordinal),
        CapsuleKind.OriginalName => "{name}",
        CapsuleKind.Folder => "{folder}",
        CapsuleKind.Format => "{format}",
        CapsuleKind.Sequence => string.Create(CultureInfo.InvariantCulture,
            $"{{seq:digits={Math.Clamp(Digits, 1, 6)},start={Start},step={Step}}}"),
        CapsuleKind.Date => $"{{date:{DateFormats[Math.Clamp(DateFormat, 0, 3)]},{(ModifiedOnly ? "modified" : "exif")}}}",
        CapsuleKind.Time => $"{{time:{TimeFormats[Math.Clamp(TimeFormat, 0, 1)]},{(ModifiedOnly ? "modified" : "exif")}}}",
        CapsuleKind.Camera => SafeParam(Text) is { Length: > 0 } f ? $"{{camera:fallback={f}}}" : "{camera}",
        CapsuleKind.Resolution => $"{{res:sep={Separators[Math.Clamp(Separator, 0, 2)]}}}",
        _ => string.Empty,
    };

    public static string Serialize(IEnumerable<RenameCapsule> capsules)
    {
        var sb = new StringBuilder();
        foreach (RenameCapsule c in capsules)
        {
            sb.Append(c.Serialize());
        }
        return sb.ToString();
    }

    /// <summary>Parses a single user-edited capsule expression such as "{seq: 4}" or "seq: 4".</summary>
    public static RenameCapsule? ParseSingle(string raw)
    {
        string trimmed = raw.Trim();
        if (trimmed.Length == 0)
        {
            return null;
        }
        if (trimmed.StartsWith('{') && trimmed.EndsWith('}') && trimmed.Length >= 3)
        {
            return ParseCapsule(trimmed[1..^1]);
        }
        return ParseCapsule(trimmed);
    }

    /// <summary>Parses the canonical or user-typed template string into alternating literal/capsule tokens.</summary>
    public static List<RenameCapsule> Parse(string template)
    {
        var result = new List<RenameCapsule>();
        var literal = new StringBuilder();
        void Flush()
        {
            if (literal.Length > 0)
            {
                result.Add(new RenameCapsule { Kind = CapsuleKind.Literal, Text = literal.ToString() });
                literal.Clear();
            }
        }
        int i = 0;
        while (i < template.Length)
        {
            char c = template[i];
            if ((c == '{' || c == '}') && i + 1 < template.Length && template[i + 1] == c)
            {
                literal.Append(c);
                i += 2;
                continue;
            }
            if (c == '{')
            {
                int close = template.IndexOf('}', i + 1);
                if (close < 0)
                {
                    literal.Append(template, i, template.Length - i);
                    break;
                }
                RenameCapsule? capsule = ParseCapsule(template.Substring(i + 1, close - i - 1));
                if (capsule is null)
                {
                    literal.Append(template, i, close - i + 1);
                }
                else
                {
                    Flush();
                    result.Add(capsule);
                }
                i = close + 1;
                continue;
            }
            literal.Append(c);
            i++;
        }
        Flush();
        return result;
    }

    private static RenameCapsule? ParseCapsule(string body)
    {
        int colon = body.IndexOf(':');
        string name = (colon < 0 ? body : body[..colon]).Trim().ToLowerInvariant();
        string[] parameters = colon < 0
            ? Array.Empty<string>()
            : body[(colon + 1)..].Split(',', StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries);
        RenameCapsule? c = name switch
        {
            "name" => new RenameCapsule { Kind = CapsuleKind.OriginalName },
            "folder" => new RenameCapsule { Kind = CapsuleKind.Folder },
            "format" => new RenameCapsule { Kind = CapsuleKind.Format },
            "seq" => new RenameCapsule { Kind = CapsuleKind.Sequence },
            "date" => new RenameCapsule { Kind = CapsuleKind.Date },
            "time" => new RenameCapsule { Kind = CapsuleKind.Time },
            "camera" => new RenameCapsule { Kind = CapsuleKind.Camera },
            "res" => new RenameCapsule { Kind = CapsuleKind.Resolution },
            _ => null,
        };
        if (c is null)
        {
            return null;
        }
        foreach (string p in parameters)
        {
            int eq = p.IndexOf('=');
            string key = eq < 0 ? string.Empty : p[..eq].Trim().ToLowerInvariant();
            string value = eq < 0 ? p.Trim() : p[(eq + 1)..].Trim();
            switch (c.Kind)
            {
                case CapsuleKind.Sequence when key is "" or "digits" && int.TryParse(value, out int d):
                    c.Digits = Math.Clamp(d, 1, 6);
                    break;
                case CapsuleKind.Sequence when key == "start" && long.TryParse(value, out long s):
                    c.Start = s;
                    break;
                case CapsuleKind.Sequence when key == "step" && long.TryParse(value, out long st):
                    c.Step = st;
                    break;
                case CapsuleKind.Date or CapsuleKind.Time when value.Equals("exif", StringComparison.OrdinalIgnoreCase) ||
                                                               value.Equals("modified", StringComparison.OrdinalIgnoreCase):
                    c.ModifiedOnly = value.Equals("modified", StringComparison.OrdinalIgnoreCase);
                    break;
                case CapsuleKind.Date when Array.FindIndex(DateFormats, f => f.Equals(value, StringComparison.OrdinalIgnoreCase)) is int df and >= 0:
                    c.DateFormat = df;
                    break;
                case CapsuleKind.Time when Array.FindIndex(TimeFormats, f => f.Equals(value, StringComparison.OrdinalIgnoreCase)) is int tf and >= 0:
                    c.TimeFormat = tf;
                    break;
                case CapsuleKind.Resolution when Array.IndexOf(Separators, value) is int sep and >= 0:
                    c.Separator = sep;
                    break;
                case CapsuleKind.Camera:
                    c.Text = value;
                    break;
            }
        }
        return c;
    }

    private static string SafeParam(string text) =>
        new(text.Where(ch => ch is not ('{' or '}' or ',' or '=')).ToArray());
}

/// <summary>What the rename dialog did.</summary>
internal sealed record BatchRenameOutcome(int RenamedFiles, string Template);

/// <summary>
/// Phase 6 / 6.1 (decision Q21): variable-capsule batch rename panel.
/// Palette and template capsules show the variable name in bold high contrast and its Chinese
/// meaning in lighter low contrast; the template box uses native WinUI 3 TextBox styling;
/// double-clicking a capsule edits its variable expression directly inline without popups.
/// </summary>
internal static class BatchRenameDialog
{
    private const string RowTemplateXaml =
        "<DataTemplate xmlns=\"http://schemas.microsoft.com/winfx/2006/xaml/presentation\">" +
        "<Grid ColumnSpacing=\"8\" Padding=\"0,3\">" +
        "<Grid.ColumnDefinitions><ColumnDefinition Width=\"*\"/><ColumnDefinition Width=\"Auto\"/>" +
        "<ColumnDefinition Width=\"*\"/><ColumnDefinition Width=\"Auto\"/></Grid.ColumnDefinitions>" +
        "<TextBlock TextTrimming=\"CharacterEllipsis\" VerticalAlignment=\"Center\"/>" +
        "<FontIcon Grid.Column=\"1\" FontSize=\"11\" Glyph=\"&#xE72A;\" Opacity=\"0.6\"/>" +
        "<TextBlock Grid.Column=\"2\" TextTrimming=\"CharacterEllipsis\" VerticalAlignment=\"Center\"/>" +
        "<TextBlock Grid.Column=\"3\" FontSize=\"11\" VerticalAlignment=\"Center\" Opacity=\"0.8\"/>" +
        "</Grid></DataTemplate>";

    private sealed record CapsuleButtonSpec(CapsuleKind Kind, string VarName, string Meaning, string Tip);

    private static readonly CapsuleButtonSpec[] Buttons =
    {
        new(CapsuleKind.OriginalName, "{name}", "原文件名", "照片原来的名字（不含扩展名），例如 DSC0042"),
        new(CapsuleKind.Sequence, "{seq: 3}", "补零序号", "自动补零递增编号（双击模板中胶囊可直接修改位数，如 {seq: 4}）"),
        new(CapsuleKind.Date, "{date}", "拍摄日期", "默认 YYYY-MM-DD，优先取 EXIF 拍摄日期，无则取修改日期"),
        new(CapsuleKind.Time, "{time}", "拍摄时间", "默认 HH-mm-ss，优先取 EXIF 拍摄时间，无则取修改时间"),
        new(CapsuleKind.Camera, "{camera}", "相机型号", "EXIF 中的相机型号，例如 ILCE-7M4"),
        new(CapsuleKind.Resolution, "{res}", "分辨率", "照片宽高，例如 6000x4000（已加载缩略图的照片）"),
        new(CapsuleKind.Folder, "{folder}", "文件夹名", "照片所在文件夹的名称"),
        new(CapsuleKind.Format, "{format}", "原格式名", "大写格式名，例如 ARW、JPG"),
    };

    public static async Task<BatchRenameOutcome?> ShowAsync(XamlRoot xamlRoot, ElementTheme theme,
                                                            IReadOnlyList<RenameInput> inputs, string? initialTemplate,
                                                            Action<bool>? onDimChanged)
    {
        if (inputs.Count == 0)
        {
            return null;
        }
        var editor = new CapsuleEditor(initialTemplate);
        NativeBatchRename? session = null;
        DecodeCancellation? pendingRead = null;
        int okCount = 0;
        int conflictCount = 0;
        bool templateValid = true;
        string? readyTemplate = null;
        bool executing = false;
        BatchRenameOutcome? outcome = null;

        // ---- layout
        var root = new StackPanel { Spacing = 12, MinWidth = 640 };
        root.Children.Add(new TextBlock
        {
            Text = inputs.Count == 1
                ? "点击下方胶囊插入变量，也可直接输入文字；双击模板中的胶囊可直接修改变量名（如 {seq: 4}）。"
                : string.Create(CultureInfo.CurrentCulture, $"共 {inputs.Count} 项。点击下方胶囊插入变量，也可直接输入文字；双击模板中的胶囊可直接修改变量名（如 {{seq: 4}}）。"),
            TextWrapping = TextWrapping.Wrap,
            Opacity = 0.8,
        });

        Brush? primaryText = TryBrush("TextFillColorPrimaryBrush");
        Brush? secondaryText = TryBrush("TextFillColorSecondaryBrush");

        var buttonGrid = new Grid { ColumnSpacing = 8, RowSpacing = 8 };
        for (int c = 0; c < 4; c++)
        {
            buttonGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        }
        buttonGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        buttonGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        for (int i = 0; i < Buttons.Length; i++)
        {
            CapsuleButtonSpec spec = Buttons[i];
            var varLabel = new TextBlock
            {
                Text = spec.VarName,
                FontWeight = FontWeights.SemiBold,
                FontSize = 13,
                HorizontalAlignment = HorizontalAlignment.Center,
                TextTrimming = TextTrimming.CharacterEllipsis,
            };
            if (primaryText is not null)
            {
                varLabel.Foreground = primaryText;
            }
            var meaningLabel = new TextBlock
            {
                Text = spec.Meaning,
                FontWeight = FontWeights.Normal,
                FontSize = 11,
                Opacity = 0.72,
                HorizontalAlignment = HorizontalAlignment.Center,
                TextTrimming = TextTrimming.CharacterEllipsis,
            };
            if (secondaryText is not null)
            {
                meaningLabel.Foreground = secondaryText;
            }
            var content = new StackPanel
            {
                Spacing = 1,
                HorizontalAlignment = HorizontalAlignment.Center,
                Children = { varLabel, meaningLabel },
            };
            var b = new Button
            {
                HorizontalAlignment = HorizontalAlignment.Stretch,
                Content = content,
                CornerRadius = new CornerRadius(16),
                Padding = new Thickness(10, 6, 10, 6),
            };
            ToolTipService.SetToolTip(b, spec.Tip);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(b, $"插入 {spec.VarName} {spec.Meaning}");
            b.Click += (_, _) => editor.Insert(spec.Kind);
            Grid.SetColumn(b, i % 4);
            Grid.SetRow(b, i / 4);
            buttonGrid.Children.Add(b);
        }
        root.Children.Add(buttonGrid);

        root.Children.Add(new TextBlock { Text = "命名模板", Style = TryStyle("BodyStrongTextBlockStyle") });
        root.Children.Add(editor.Element);

        var summary = new TextBlock { Opacity = 0.85, TextWrapping = TextWrapping.Wrap, Text = "正在读取拍摄信息…" };
        root.Children.Add(summary);
        var recovery = new TextBox
        {
            IsReadOnly = true,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.Wrap,
            MaxHeight = 160,
            Visibility = Visibility.Collapsed,
        };
        ScrollViewer.SetVerticalScrollBarVisibility(recovery, ScrollBarVisibility.Auto);
        root.Children.Add(recovery);

        var preview = new ListView
        {
            Height = 250,
            SelectionMode = ListViewSelectionMode.None,
            IsItemClickEnabled = false,
            ItemTemplate = (DataTemplate)XamlReader.Load(RowTemplateXaml),
        };
        preview.Header = new Grid
        {
            ColumnSpacing = 8,
            Padding = new Thickness(12, 0, 12, 4),
            Children =
            {
                new TextBlock { Text = "原文件名 → 新文件名", Opacity = 0.7, FontSize = 12 },
            },
        };
        root.Children.Add(preview);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            RequestedTheme = theme,
            Title = inputs.Count == 1 ? "重命名" : "批量重命名",
            Content = new ScrollViewer
            {
                Content = root,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollMode = ScrollMode.Disabled,
            },
            PrimaryButtonText = "重命名",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary,
            IsPrimaryButtonEnabled = false,
        };
        dialog.Resources["ContentDialogMaxWidth"] = 900.0;
        dialog.Resources["ContentDialogMinWidth"] = 660.0;
        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        dialog.AddHandler(UIElement.PointerPressedEvent, new PointerEventHandler((_, e) =>
        {
            if (editor.IsEditingCapsule && !editor.IsPointerInsideInlineEdit(e.OriginalSource))
            {
                editor.CommitInlineEdit();
            }
        }), handledEventsToo: true);

        Brush? critical = TryBrush("SystemFillColorCriticalBrush");
        Brush? tertiary = TryBrush("TextFillColorTertiaryBrush");

        preview.ContainerContentChanging += (_, args) =>
        {
            if (args.InRecycleQueue || session is null || args.ItemContainer.ContentTemplateRoot is not Grid row)
            {
                return;
            }
            int index = args.ItemIndex;
            RenameInput input = inputs[index];
            var oldText = (TextBlock)row.Children[0];
            var newText = (TextBlock)row.Children[2];
            var statusText = (TextBlock)row.Children[3];
            string oldName = Path.GetFileName(input.Path);
            string newName = templateValid ? session.NewName(index, companion: false) : oldName;
            if (input.CompanionPath is not null)
            {
                oldName += " + " + Path.GetExtension(input.CompanionPath).TrimStart('.').ToUpperInvariant();
                newName += " + " + Path.GetExtension(input.CompanionPath).TrimStart('.').ToUpperInvariant();
            }
            oldText.Text = oldName;
            newText.Text = newName;
            NativeRenameStatus status = templateValid ? session.StatusAt(index) : NativeRenameStatus.Unchanged;
            statusText.Text = status switch
            {
                NativeRenameStatus.Unchanged => "未变化",
                NativeRenameStatus.DuplicateInBatch => "重名冲突",
                NativeRenameStatus.ExistsOnDisk => "已存在同名文件",
                NativeRenameStatus.InvalidName => "名称无效",
                _ => input.CompanionPath is not null ? "RAW+JPG 同步" : string.Empty,
            };
            bool conflict = status is NativeRenameStatus.DuplicateInBatch or NativeRenameStatus.ExistsOnDisk or
                NativeRenameStatus.InvalidName;
            newText.ClearValue(TextBlock.ForegroundProperty);
            statusText.ClearValue(TextBlock.ForegroundProperty);
            if (conflict && critical is not null)
            {
                newText.Foreground = critical;
                statusText.Foreground = critical;
            }
            else if (status == NativeRenameStatus.Unchanged && tertiary is not null)
            {
                newText.Foreground = tertiary;
                statusText.Foreground = tertiary;
            }
        };

        DispatcherQueueTimer debounce = dialog.DispatcherQueue.CreateTimer();
        debounce.Interval = TimeSpan.FromMilliseconds(120);
        debounce.IsRepeating = false;

        void Replan()
        {
            if (session is null || executing || editor.IsEditingCapsule || recovery.Visibility == Visibility.Visible)
            {
                return;
            }
            string template = editor.Template;
            int status = session.Plan(template, out okCount, out conflictCount, out int errorOffset);
            templateValid = status == NativeStatus.Ok;
            if (!templateValid)
            {
                summary.Text = string.Create(CultureInfo.CurrentCulture, $"模板有误（第 {errorOffset + 1} 个字符附近）");
            }
            else if (conflictCount > 0)
            {
                summary.Text = string.Create(CultureInfo.CurrentCulture, $"有 {conflictCount} 项名称冲突，请调整模板（例如加入补零序号）");
            }
            else if (okCount == 0)
            {
                summary.Text = "新名称与原名称相同，没有需要重命名的项";
            }
            else
            {
                summary.Text = string.Create(CultureInfo.CurrentCulture, $"将重命名 {okCount} 项，扩展名自动保留");
            }
            readyTemplate = templateValid && conflictCount == 0 && okCount > 0 ? template : null;
            dialog.IsPrimaryButtonEnabled = readyTemplate is not null;
            preview.ItemsSource = null;
            preview.ItemsSource = Enumerable.Range(0, inputs.Count).ToList();
        }

        debounce.Tick += (_, _) => Replan();
        editor.Changed += (_, _) =>
        {
            debounce.Stop();
            readyTemplate = null;
            dialog.IsPrimaryButtonEnabled = false;
            if (editor.IsEditingCapsule)
            {
                summary.Text = "按 Enter 或点击输入框外部，更新变量和预览。";
            }
            else
            {
                debounce.Start();
            }
        };

        dialog.PrimaryButtonClick += async (_, args) =>
        {
            editor.CommitInlineEdit();
            debounce.Stop();
            if (session is null || executing || recovery.Visibility == Visibility.Visible)
            {
                args.Cancel = true;
                return;
            }
            // A click or Enter can arrive while the last edit is still being committed.
            // Let the user see the updated preview before accepting a different plan.
            string template = editor.Template;
            if (!string.Equals(template, readyTemplate, StringComparison.Ordinal))
            {
                args.Cancel = true;
                Replan();
                return;
            }
            ContentDialogButtonClickDeferral deferral = args.GetDeferral();
            var content = (ScrollViewer)dialog.Content;
            executing = true;
            content.IsEnabled = false;
            try
            {
                dialog.IsPrimaryButtonEnabled = false;
                summary.Text = "正在重命名…";
                NativeBatchRename s = session;
                (int status, int renamed) = await Task.Run(() =>
                {
                    int st = s.Execute(out int n);
                    return (st, n);
                });
                if (status == NativeStatus.Ok)
                {
                    outcome = new BatchRenameOutcome(renamed, template);
                    return;
                }
                args.Cancel = true;
                string mapping = status == NativeStatus.Failed ? s.GetRecoveryMapping() : string.Empty;
                if (mapping.Length != 0)
                {
                    summary.Text = "部分文件未能恢复原名。请按下列路径手动恢复（当前路径 → 原路径）。";
                    recovery.Text = mapping;
                    recovery.Visibility = Visibility.Visible;
                    return;
                }
                executing = false;
                Replan();
                summary.Text = status switch
                {
                    NativeStatus.FileExists => "文件夹内容已变化，出现了同名文件，未做任何修改。",
                    NativeStatus.IoError => "重命名中途失败（文件可能正被占用），已全部恢复原名。",
                    _ => "重命名失败，请检查文件夹后重试。",
                };
            }
            finally
            {
                executing = false;
                content.IsEnabled = true;
                deferral.Complete();
            }
        };

        dialog.Closing += (_, args) =>
        {
            // Keep the session alive until execution/rollback has finished.
            if (executing)
            {
                args.Cancel = true;
            }
        };
        dialog.Opened += async (_, _) =>
        {
            using var cancel = new DecodeCancellation();
            pendingRead = cancel;
            (int status, NativeBatchRename? created) = await Task.Run(() =>
            {
                int st = NativeBatchRename.Create(inputs, cancel, out NativeBatchRename? made);
                return (st, made);
            });
            pendingRead = null;
            if (cancel.IsCancelled)
            {
                created?.Dispose();
                return;
            }
            if (status != NativeStatus.Ok || created is null)
            {
                summary.Text = "无法读取所选文件（可能已被移动或删除）";
                return;
            }
            session = created;
            Replan();
            editor.FocusEnd();
        };

        try
        {
            await dialog.ShowAsync();
        }
        finally
        {
            debounce.Stop();
            pendingRead?.Cancel();
            session?.Dispose();
            session = null;
        }
        return outcome;
    }

    private static Style? TryStyle(string key) =>
        Application.Current.Resources.TryGetValue(key, out object? value) ? value as Style : null;

    private static Brush? TryBrush(string key) =>
        Application.Current.Resources.TryGetValue(key, out object? value) ? value as Brush : null;

    /// <summary>
    /// Native WinUI 3 TextBox-styled template input bar mixing seamless literal text runs and
    /// variable capsules. Double-clicking any capsule edits its variable expression inline.
    /// </summary>
    private sealed class CapsuleEditor
    {
        private readonly List<RenameCapsule> _tokens;
        private readonly StackPanel _row = new() { Orientation = Orientation.Horizontal, Spacing = 3, VerticalAlignment = VerticalAlignment.Center };
        private readonly List<TextBox> _boxes = new();
        private readonly Border _outerBorder;
        private readonly Border _focusBar;
        private int _caretToken;
        private int _caretOffset;
        private int _editingCapsuleIndex = -1;
        private TextBox? _inlineCapsuleBox;
        private bool _focused;
        private bool _pointerOver;

        public CapsuleEditor(string? template)
        {
            _tokens = RenameCapsule.Parse(string.IsNullOrWhiteSpace(template)
                ? "{date:YYYY-MM-DD,exif}_{seq:digits=3,start=1,step=1}"
                : template);
            Normalize();
            _caretToken = _tokens.Count - 1;
            _caretOffset = _tokens[^1].Text.Length;

            var scroller = new ScrollViewer
            {
                Content = _row,
                HorizontalScrollMode = ScrollMode.Auto,
                HorizontalScrollBarVisibility = ScrollBarVisibility.Auto,
                VerticalScrollMode = ScrollMode.Disabled,
                VerticalScrollBarVisibility = ScrollBarVisibility.Disabled,
                Padding = new Thickness(8, 5, 8, 6),
                MinHeight = 40,
            };

            _focusBar = new Border
            {
                Height = 1,
                VerticalAlignment = VerticalAlignment.Bottom,
                HorizontalAlignment = HorizontalAlignment.Stretch,
                IsHitTestVisible = false,
                Background = TryBrush("ControlStrongStrokeColorDefaultBrush"),
            };

            var hostGrid = new Grid();
            hostGrid.Children.Add(scroller);
            hostGrid.Children.Add(_focusBar);

            _outerBorder = new Border
            {
                CornerRadius = new CornerRadius(4),
                BorderThickness = new Thickness(1),
                BorderBrush = TryBrush("ControlStrokeColorDefaultBrush"),
                Background = TryBrush("TextControlBackground") ?? TryBrush("ControlFillColorDefaultBrush"),
                Child = hostGrid,
            };
            _outerBorder.PointerEntered += (_, _) =>
            {
                _pointerOver = true;
                UpdateChrome();
            };
            _outerBorder.PointerExited += (_, _) =>
            {
                _pointerOver = false;
                UpdateChrome();
            };
            _outerBorder.PointerPressed += (_, e) =>
            {
                if (ReferenceEquals(e.OriginalSource, _outerBorder) || ReferenceEquals(e.OriginalSource, scroller))
                {
                    FocusEnd();
                }
            };

            Element = _outerBorder;
            Rebuild(focusToken: -1, focusOffset: 0);
        }

        public event EventHandler? Changed;

        public FrameworkElement Element { get; }

        public string Template => RenameCapsule.Serialize(_tokens);

        public bool IsEditingCapsule => _editingCapsuleIndex >= 0 && _inlineCapsuleBox is not null;

        public bool IsPointerInsideInlineEdit(object? originalSource)
        {
            if (_inlineCapsuleBox is null || originalSource is not DependencyObject current)
            {
                return false;
            }
            while (current is not null)
            {
                if (ReferenceEquals(current, _inlineCapsuleBox))
                {
                    return true;
                }
                current = VisualTreeHelper.GetParent(current);
            }
            return false;
        }

        public void FocusEnd()
        {
            CommitInlineEdit();
            if (_boxes.Count > 0)
            {
                TextBox last = _boxes[^1];
                last.Focus(FocusState.Programmatic);
                last.SelectionStart = last.Text.Length;
            }
        }

        public void Insert(CapsuleKind kind)
        {
            CommitInlineEdit();
            int at = Math.Clamp(_caretToken, 0, _tokens.Count - 1);
            if (!_tokens[at].IsLiteral)
            {
                at = _tokens.Count - 1;
            }
            RenameCapsule literal = _tokens[at];
            int offset = Math.Clamp(_caretOffset, 0, literal.Text.Length);
            string left = literal.Text[..offset];
            string right = literal.Text[offset..];
            literal.Text = left;
            _tokens.Insert(at + 1, new RenameCapsule { Kind = kind });
            _tokens.Insert(at + 2, new RenameCapsule { Kind = CapsuleKind.Literal, Text = right });
            Normalize();
            Rebuild(focusToken: at + 2, focusOffset: 0);
            Changed?.Invoke(this, EventArgs.Empty);
        }

        public void CommitInlineEdit()
        {
            if (_editingCapsuleIndex < 0 || _inlineCapsuleBox is null)
            {
                return;
            }
            int idx = _editingCapsuleIndex;
            string edited = _inlineCapsuleBox.Text;
            _editingCapsuleIndex = -1;
            _inlineCapsuleBox = null;
            if (idx < 0 || idx >= _tokens.Count)
            {
                return;
            }
            RenameCapsule? parsed = RenameCapsule.ParseSingle(edited);
            if (parsed is not null)
            {
                _tokens[idx] = parsed;
            }
            else if (string.IsNullOrWhiteSpace(edited))
            {
                _tokens.RemoveAt(idx);
            }
            else
            {
                _tokens[idx] = new RenameCapsule { Kind = CapsuleKind.Literal, Text = edited };
            }
            Normalize();
            Rebuild(focusToken: Math.Min(idx + 1, _tokens.Count - 1), focusOffset: 0);
            Changed?.Invoke(this, EventArgs.Empty);
        }

        private void CancelInlineEdit()
        {
            if (_editingCapsuleIndex < 0)
            {
                return;
            }
            int idx = _editingCapsuleIndex;
            _editingCapsuleIndex = -1;
            _inlineCapsuleBox = null;
            Rebuild(focusToken: Math.Min(idx + 1, _tokens.Count - 1), focusOffset: 0);
            Changed?.Invoke(this, EventArgs.Empty);
        }

        private void UpdateChrome()
        {
            if (_focused)
            {
                _outerBorder.Background = TryBrush("TextControlBackgroundFocused") ?? TryBrush("ControlFillColorInputActiveBrush");
                _focusBar.Height = 2;
                _focusBar.Background = TryBrush("AccentFillColorDefaultBrush");
            }
            else if (_pointerOver)
            {
                _outerBorder.Background = TryBrush("TextControlBackgroundPointerOver") ?? TryBrush("ControlFillColorSecondaryBrush");
                _focusBar.Height = 1;
                _focusBar.Background = TryBrush("ControlStrongStrokeColorDefaultBrush");
            }
            else
            {
                _outerBorder.Background = TryBrush("TextControlBackground") ?? TryBrush("ControlFillColorDefaultBrush");
                _focusBar.Height = 1;
                _focusBar.Background = TryBrush("ControlStrongStrokeColorDefaultBrush");
            }
        }

        private void Normalize()
        {
            var result = new List<RenameCapsule>();
            foreach (RenameCapsule t in _tokens)
            {
                if (t.IsLiteral)
                {
                    if (result.Count > 0 && result[^1].IsLiteral)
                    {
                        result[^1].Text += t.Text;
                    }
                    else
                    {
                        result.Add(t);
                    }
                }
                else
                {
                    if (result.Count == 0 || !result[^1].IsLiteral)
                    {
                        result.Add(new RenameCapsule { Kind = CapsuleKind.Literal });
                    }
                    result.Add(t);
                }
            }
            if (result.Count == 0 || !result[^1].IsLiteral)
            {
                result.Add(new RenameCapsule { Kind = CapsuleKind.Literal });
            }
            _tokens.Clear();
            _tokens.AddRange(result);
        }

        private static void StripInnerTextBoxChrome(TextBox box)
        {
            var transparent = new SolidColorBrush(Colors.Transparent);
            box.BorderThickness = new Thickness(0);
            box.Background = transparent;
            box.Resources["TextControlBackground"] = transparent;
            box.Resources["TextControlBackgroundPointerOver"] = transparent;
            box.Resources["TextControlBackgroundFocused"] = transparent;
            box.Resources["TextControlBorderBrush"] = transparent;
            box.Resources["TextControlBorderBrushPointerOver"] = transparent;
            box.Resources["TextControlBorderBrushFocused"] = transparent;
            box.Resources["TextControlBorderThemeThicknessFocused"] = new Thickness(0);
        }

        private void Rebuild(int focusToken, int focusOffset)
        {
            _row.Children.Clear();
            _boxes.Clear();
            _inlineCapsuleBox = null;
            for (int i = 0; i < _tokens.Count; i++)
            {
                RenameCapsule token = _tokens[i];
                int index = i;
                if (token.IsLiteral)
                {
                    var box = new TextBox
                    {
                        Text = token.Text,
                        MinWidth = _tokens.Count == 1 ? 260 : 18,
                        MinHeight = 28,
                        Padding = new Thickness(3, 4, 3, 4),
                        VerticalAlignment = VerticalAlignment.Center,
                        PlaceholderText = _tokens.Count == 1 ? "输入新名称或点击上方变量胶囊" : string.Empty,
                    };
                    StripInnerTextBoxChrome(box);
                    Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(box, "模板文字");
                    box.TextChanging += (_, _) =>
                    {
                        token.Text = box.Text;
                        _caretToken = index;
                        _caretOffset = box.SelectionStart;
                        Changed?.Invoke(this, EventArgs.Empty);
                    };
                    box.GotFocus += (_, _) =>
                    {
                        _caretToken = index;
                        _focused = true;
                        UpdateChrome();
                    };
                    box.LostFocus += (_, _) =>
                    {
                        _focused = false;
                        UpdateChrome();
                    };
                    box.SelectionChanged += (_, _) =>
                    {
                        _caretToken = index;
                        _caretOffset = box.SelectionStart;
                    };
                    box.PreviewKeyDown += (_, e) => OnBoxKey(index, box, e);
                    _boxes.Add(box);
                    _row.Children.Add(box);
                }
                else if (index == _editingCapsuleIndex)
                {
                    _row.Children.Add(CreateInlineEditBox(token));
                }
                else
                {
                    _row.Children.Add(CreateChip(index, token));
                }
            }
            if (_inlineCapsuleBox is not null)
            {
                TextBox editBox = _inlineCapsuleBox;
                editBox.DispatcherQueue.TryEnqueue(() =>
                {
                    editBox.Focus(FocusState.Programmatic);
                    editBox.SelectAll();
                });
            }
            else if (focusToken >= 0 && focusToken < _tokens.Count && _tokens[focusToken].IsLiteral)
            {
                TextBox? target = _row.Children.OfType<TextBox>().Skip(LiteralOrdinal(focusToken)).FirstOrDefault();
                if (target is not null)
                {
                    target.DispatcherQueue.TryEnqueue(() =>
                    {
                        target.Focus(FocusState.Programmatic);
                        target.SelectionStart = Math.Clamp(focusOffset, 0, target.Text.Length);
                    });
                }
                _caretToken = focusToken;
                _caretOffset = focusOffset;
            }
        }

        private FrameworkElement CreateInlineEditBox(RenameCapsule token)
        {
            var box = new TextBox
            {
                Text = token.DisplaySyntax,
                MinWidth = 84,
                MinHeight = 28,
                FontSize = 13,
                FontWeight = FontWeights.SemiBold,
                Padding = new Thickness(8, 3, 8, 3),
                VerticalAlignment = VerticalAlignment.Center,
            };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(box, "编辑变量名");
            box.GotFocus += (_, _) =>
            {
                _focused = true;
                UpdateChrome();
            };
            box.LostFocus += (_, _) =>
            {
                _focused = false;
                UpdateChrome();
                CommitInlineEdit();
            };
            box.PreviewKeyDown += (_, e) =>
            {
                if (e.Key == VirtualKey.Enter)
                {
                    e.Handled = true;
                    CommitInlineEdit();
                }
                else if (e.Key == VirtualKey.Escape)
                {
                    e.Handled = true;
                    CancelInlineEdit();
                }
            };
            _inlineCapsuleBox = box;
            return box;
        }

        private int LiteralOrdinal(int tokenIndex)
        {
            int n = 0;
            for (int i = 0; i < tokenIndex; i++)
            {
                n += _tokens[i].IsLiteral ? 1 : 0;
            }
            return n;
        }

        private void OnBoxKey(int index, TextBox box, KeyRoutedEventArgs e)
        {
            if (box.SelectionLength != 0)
            {
                return;
            }
            if (e.Key == VirtualKey.Back && box.SelectionStart == 0 && index > 0)
            {
                int leftLength = _tokens[index - 2 >= 0 ? index - 2 : 0].Text.Length;
                RemoveCapsule(index - 1, focusToken: index - 2, focusOffset: leftLength);
                e.Handled = true;
            }
            else if (e.Key == VirtualKey.Delete && box.SelectionStart == box.Text.Length && index + 1 < _tokens.Count)
            {
                RemoveCapsule(index + 1, focusToken: index, focusOffset: box.Text.Length);
                e.Handled = true;
            }
        }

        private void RemoveCapsule(int capsuleIndex, int focusToken, int focusOffset)
        {
            if (capsuleIndex < 0 || capsuleIndex >= _tokens.Count || _tokens[capsuleIndex].IsLiteral)
            {
                return;
            }
            _tokens.RemoveAt(capsuleIndex);
            Normalize();
            Rebuild(Math.Clamp(focusToken, 0, _tokens.Count - 1), focusOffset);
            Changed?.Invoke(this, EventArgs.Empty);
        }

        private FrameworkElement CreateChip(int index, RenameCapsule token)
        {
            Brush? primary = TryBrush("TextFillColorPrimaryBrush");
            Brush? secondary = TryBrush("TextFillColorSecondaryBrush");

            var varText = new TextBlock
            {
                Text = token.DisplaySyntax,
                FontWeight = FontWeights.SemiBold,
                FontSize = 12.5,
                VerticalAlignment = VerticalAlignment.Center,
            };
            if (primary is not null)
            {
                varText.Foreground = primary;
            }
            var meaningText = new TextBlock
            {
                Text = token.Meaning,
                FontWeight = FontWeights.Normal,
                FontSize = 11,
                Opacity = 0.68,
                VerticalAlignment = VerticalAlignment.Center,
            };
            if (secondary is not null)
            {
                meaningText.Foreground = secondary;
            }

            var chipBody = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = 5,
                Padding = new Thickness(9, 4, 4, 4),
                Background = new SolidColorBrush(Colors.Transparent),
                VerticalAlignment = VerticalAlignment.Center,
            };
            chipBody.Children.Add(varText);
            if (!string.IsNullOrEmpty(token.Meaning))
            {
                chipBody.Children.Add(meaningText);
            }
            ToolTipService.SetToolTip(chipBody, "双击直接修改变量名");
            chipBody.DoubleTapped += (_, e) =>
            {
                e.Handled = true;
                _editingCapsuleIndex = index;
                Rebuild(focusToken: -1, focusOffset: 0);
                Changed?.Invoke(this, EventArgs.Empty);
            };

            var remove = new Button
            {
                Content = new FontIcon { Glyph = "\uE711", FontSize = 9 },
                Padding = new Thickness(5, 4, 7, 4),
                BorderThickness = new Thickness(0),
                Background = new SolidColorBrush(Colors.Transparent),
                VerticalAlignment = VerticalAlignment.Center,
            };
            ToolTipService.SetToolTip(remove, "删除该变量");
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(remove, "删除变量 " + token.DisplaySyntax);
            remove.Click += (_, _) =>
            {
                int leftLength = index - 1 >= 0 ? _tokens[index - 1].Text.Length : 0;
                RemoveCapsule(index, focusToken: index - 1, focusOffset: leftLength);
            };

            var panel = new StackPanel { Orientation = Orientation.Horizontal };
            panel.Children.Add(chipBody);
            panel.Children.Add(remove);
            return new Border
            {
                Child = panel,
                CornerRadius = new CornerRadius(13),
                Margin = new Thickness(1, 1, 1, 1),
                Background = TryBrush("SubtleFillColorSecondaryBrush") ?? TryBrush("ControlFillColorSecondaryBrush"),
                BorderBrush = TryBrush("ControlStrokeColorDefaultBrush"),
                BorderThickness = new Thickness(1),
                VerticalAlignment = VerticalAlignment.Center,
            };
        }
    }
}
