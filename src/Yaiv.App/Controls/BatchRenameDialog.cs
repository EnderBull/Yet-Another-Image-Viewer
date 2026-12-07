// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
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

    public bool HasParameters => Kind is CapsuleKind.Sequence or CapsuleKind.Date or CapsuleKind.Time or
        CapsuleKind.Resolution or CapsuleKind.Camera;

    /// <summary>Chip caption, e.g. "补零序号: 3位" / "拍摄日期: YYYY-MM-DD".</summary>
    public string Label => Kind switch
    {
        CapsuleKind.OriginalName => "原文件名",
        CapsuleKind.Sequence => Start == 1 && Step == 1
            ? string.Create(CultureInfo.InvariantCulture, $"补零序号: {Digits}位")
            : string.Create(CultureInfo.InvariantCulture, $"补零序号: {Digits}位 从{Start} 步长{Step}"),
        CapsuleKind.Date => $"{(ModifiedOnly ? "修改日期" : "拍摄日期")}: {DateFormats[Math.Clamp(DateFormat, 0, 3)]}",
        CapsuleKind.Time => $"{(ModifiedOnly ? "修改时间" : "拍摄时间")}: {TimeFormats[Math.Clamp(TimeFormat, 0, 1)]}",
        CapsuleKind.Camera => string.IsNullOrEmpty(Text) ? "相机型号" : $"相机型号（无则 {Text}）",
        CapsuleKind.Resolution => $"分辨率: 宽{Separators[Math.Clamp(Separator, 0, 2)]}高",
        CapsuleKind.Folder => "文件夹名",
        CapsuleKind.Format => "原格式名",
        _ => Text,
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

    /// <summary>Parses the canonical template written by <see cref="Serialize(IEnumerable{RenameCapsule})"/>.</summary>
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
        string name = (colon < 0 ? body : body[..colon]).Trim();
        string[] parameters = colon < 0 ? Array.Empty<string>() : body[(colon + 1)..].Split(',', StringSplitOptions.TrimEntries);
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
            string key = eq < 0 ? string.Empty : p[..eq].Trim();
            string value = eq < 0 ? p : p[(eq + 1)..].Trim();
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
                case CapsuleKind.Date or CapsuleKind.Time when value is "exif" or "modified":
                    c.ModifiedOnly = value == "modified";
                    break;
                case CapsuleKind.Date when Array.IndexOf(DateFormats, value) is int df and >= 0:
                    c.DateFormat = df;
                    break;
                case CapsuleKind.Time when Array.IndexOf(TimeFormats, value) is int tf and >= 0:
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
/// Phase 6 (decision Q21): variable-capsule batch rename panel (single or multiple cards;
/// RAW+JPG pairs rename both files to the same new stem).
/// <list type="bullet">
/// <item>Capsule buttons with plain Chinese explanations insert a variable at the caret.</item>
/// <item>The template box mixes editable text runs and capsule chips; every chip has an "×"
/// (Backspace / Delete next to it work too) and the configurable ones open an inline flyout
/// (zero padding 1-6 / start / step of {seq}, date / time format and source, resolution
/// separator, camera fallback) — the chip text and the preview update live.</item>
/// <item>A virtualised before → after preview marks conflicts (red) and unchanged names
/// (grey); the rename button stays disabled while any conflict exists. Renaming is the native
/// two-phase collision-proof operation with rollback.</item>
/// </list>
/// Windows-only UI: statically written, to be compiled and verified on Windows 11.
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

    private sealed record CapsuleButtonSpec(CapsuleKind Kind, string Title, string Tip);

    private static readonly CapsuleButtonSpec[] Buttons =
    {
        new(CapsuleKind.OriginalName, "原文件名", "照片原来的名字（不含扩展名），例如 DSC0042"),
        new(CapsuleKind.Sequence, "补零序号", "按当前顺序编号，可设置补零位数（如 001）、起始值与步长"),
        new(CapsuleKind.Date, "拍摄日期", "优先使用 EXIF 拍摄日期，没有时用文件修改日期；格式可改"),
        new(CapsuleKind.Time, "拍摄时间", "优先使用 EXIF 拍摄时间，没有时用文件修改时间；格式可改"),
        new(CapsuleKind.Camera, "相机型号", "EXIF 中的相机型号，例如 ILCE-7M4；没有时可填替代文字"),
        new(CapsuleKind.Resolution, "分辨率", "照片宽高，例如 6000x4000（已加载缩略图的照片）"),
        new(CapsuleKind.Folder, "文件夹名", "照片所在文件夹的名字"),
        new(CapsuleKind.Format, "原格式名", "大写格式名，例如 ARW、JPG"),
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
        int okCount = 0;
        int conflictCount = 0;
        bool templateValid = true;
        string? executeError = null;
        BatchRenameOutcome? outcome = null;

        // ---- layout
        var root = new StackPanel { Spacing = 12, MinWidth = 640 };
        root.Children.Add(new TextBlock
        {
            Text = inputs.Count == 1
                ? "点击下方胶囊插入变量，也可以直接输入文字。点击胶囊可调整参数。"
                : string.Create(CultureInfo.CurrentCulture, $"共 {inputs.Count} 项。点击下方胶囊插入变量，也可以直接输入文字；点击胶囊可调整参数。"),
            TextWrapping = TextWrapping.Wrap,
            Opacity = 0.8,
        });

        var buttonGrid = new Grid { ColumnSpacing = 6, RowSpacing = 6 };
        for (int c = 0; c < 4; c++)
        {
            buttonGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        }
        buttonGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        buttonGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        for (int i = 0; i < Buttons.Length; i++)
        {
            CapsuleButtonSpec spec = Buttons[i];
            var b = new Button
            {
                HorizontalAlignment = HorizontalAlignment.Stretch,
                Content = new TextBlock { Text = "+ " + spec.Title, TextTrimming = TextTrimming.CharacterEllipsis },
                CornerRadius = new CornerRadius(14),
                Padding = new Thickness(10, 4, 10, 5),
            };
            ToolTipService.SetToolTip(b, spec.Tip);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(b, "插入" + spec.Title);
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

        var preview = new ListView
        {
            Height = 260,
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
        dialog.Resources["ContentDialogMinWidth"] = 640.0;
        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);

        Brush? critical = TryBrush("SystemFillColorCriticalBrush");
        Brush? tertiary = TryBrush("TextFillColorTertiaryBrush");

        // ---- preview (virtualised: rows are filled on demand from the native plan)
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
            if (session is null)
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
            dialog.IsPrimaryButtonEnabled = templateValid && conflictCount == 0 && okCount > 0;
            preview.ItemsSource = null;  // refill every realised row
            preview.ItemsSource = Enumerable.Range(0, inputs.Count).ToList();
        }

        debounce.Tick += (_, _) => Replan();
        editor.Changed += (_, _) =>
        {
            debounce.Stop();
            debounce.Start();
        };

        dialog.PrimaryButtonClick += async (_, args) =>
        {
            if (session is null)
            {
                args.Cancel = true;
                return;
            }
            ContentDialogButtonClickDeferral deferral = args.GetDeferral();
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
                    outcome = new BatchRenameOutcome(renamed, editor.Template);
                    return;
                }
                args.Cancel = true;
                executeError = status switch
                {
                    NativeStatus.FileExists => "文件夹内容已变化，出现了同名文件，未做任何修改。",
                    NativeStatus.IoError => "重命名中途失败（文件可能正被占用），已全部恢复原名。",
                    _ => "重命名失败，且部分文件未能恢复原名，请在资源管理器中检查。",
                };
                summary.Text = executeError;
                Replan();
            }
            finally
            {
                deferral.Complete();
            }
        };

        dialog.Opened += async (_, _) =>
        {
            using var cancel = new DecodeCancellation();
            (int status, NativeBatchRename? created) = await Task.Run(() =>
            {
                int st = NativeBatchRename.Create(inputs, cancel, out NativeBatchRename? made);
                return (st, made);
            });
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
            session?.Dispose();
        }
        return outcome;
    }

    private static Style? TryStyle(string key) =>
        Application.Current.Resources.TryGetValue(key, out object? value) ? value as Style : null;

    private static Brush? TryBrush(string key) =>
        Application.Current.Resources.TryGetValue(key, out object? value) ? value as Brush : null;

    /// <summary>
    /// Template box: alternating editable text runs and capsule chips (text, chip, text, …).
    /// Insertion happens at the caret of the last focused text run.
    /// </summary>
    private sealed class CapsuleEditor
    {
        private readonly List<RenameCapsule> _tokens;
        private readonly StackPanel _row = new() { Orientation = Orientation.Horizontal, Spacing = 2, VerticalAlignment = VerticalAlignment.Center };
        private readonly List<TextBox> _boxes = new();
        private int _caretToken;
        private int _caretOffset;

        public CapsuleEditor(string? template)
        {
            _tokens = RenameCapsule.Parse(string.IsNullOrWhiteSpace(template)
                ? "{date:YYYY-MM-DD,exif}_{seq:digits=3,start=1,step=1}"
                : template);
            Normalize();
            _caretToken = _tokens.Count - 1;
            _caretOffset = _tokens[^1].Text.Length;
            Element = new Border
            {
                MinHeight = 44,
                Padding = new Thickness(6, 4, 6, 4),
                CornerRadius = new CornerRadius(6),
                BorderThickness = new Thickness(1),
                BorderBrush = TryBrush("ControlStrongStrokeColorDefaultBrush"),
                Background = TryBrush("ControlFillColorDefaultBrush"),
                Child = new ScrollViewer
                {
                    Content = _row,
                    HorizontalScrollMode = ScrollMode.Auto,
                    HorizontalScrollBarVisibility = ScrollBarVisibility.Auto,
                    VerticalScrollMode = ScrollMode.Disabled,
                    VerticalScrollBarVisibility = ScrollBarVisibility.Disabled,
                },
            };
            Rebuild(focusToken: -1, focusOffset: 0);
        }

        public event EventHandler? Changed;

        public FrameworkElement Element { get; }

        public string Template => RenameCapsule.Serialize(_tokens);

        public void FocusEnd()
        {
            if (_boxes.Count > 0)
            {
                TextBox last = _boxes[^1];
                last.Focus(FocusState.Programmatic);
                last.SelectionStart = last.Text.Length;
            }
        }

        public void Insert(CapsuleKind kind)
        {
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

        /// <summary>Keeps the invariant literal, capsule, literal, …, literal.</summary>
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

        private void Rebuild(int focusToken, int focusOffset)
        {
            _row.Children.Clear();
            _boxes.Clear();
            for (int i = 0; i < _tokens.Count; i++)
            {
                RenameCapsule token = _tokens[i];
                int index = i;
                if (token.IsLiteral)
                {
                    var box = new TextBox
                    {
                        Text = token.Text,
                        MinWidth = 24,
                        Padding = new Thickness(4, 4, 4, 4),
                        BorderThickness = new Thickness(0),
                        Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent),
                        VerticalAlignment = VerticalAlignment.Center,
                        PlaceholderText = _tokens.Count == 1 ? "输入新名称或插入变量" : string.Empty,
                    };
                    Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(box, "模板文字");
                    box.TextChanged += (_, _) =>
                    {
                        token.Text = box.Text;
                        _caretToken = index;
                        _caretOffset = box.SelectionStart;
                        Changed?.Invoke(this, EventArgs.Empty);
                    };
                    box.GotFocus += (_, _) => _caretToken = index;
                    box.SelectionChanged += (_, _) =>
                    {
                        _caretToken = index;
                        _caretOffset = box.SelectionStart;
                    };
                    box.PreviewKeyDown += (_, e) => OnBoxKey(index, box, e);
                    _boxes.Add(box);
                    _row.Children.Add(box);
                }
                else
                {
                    _row.Children.Add(CreateChip(index, token));
                }
            }
            if (focusToken >= 0 && focusToken < _tokens.Count && _tokens[focusToken].IsLiteral)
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
                // Backspace at the start of a text run deletes the capsule before it.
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
            var label = new TextBlock { Text = token.Label, VerticalAlignment = VerticalAlignment.Center, FontSize = 13 };
            var chipButton = new Button
            {
                Content = label,
                Padding = new Thickness(10, 3, 4, 4),
                BorderThickness = new Thickness(0),
                Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent),
                VerticalAlignment = VerticalAlignment.Center,
            };
            ToolTipService.SetToolTip(chipButton, token.HasParameters ? "点击调整参数" : "变量胶囊");
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(chipButton, token.Label);
            if (token.HasParameters)
            {
                chipButton.Flyout = CreateParameterFlyout(token, () =>
                {
                    label.Text = token.Label;
                    Changed?.Invoke(this, EventArgs.Empty);
                });
            }
            var remove = new Button
            {
                Content = new FontIcon { Glyph = "\uE711", FontSize = 9 },
                Padding = new Thickness(5),
                BorderThickness = new Thickness(0),
                Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent),
                VerticalAlignment = VerticalAlignment.Center,
            };
            ToolTipService.SetToolTip(remove, "删除该变量");
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(remove, "删除变量 " + token.Label);
            remove.Click += (_, _) =>
            {
                int leftLength = index - 1 >= 0 ? _tokens[index - 1].Text.Length : 0;
                RemoveCapsule(index, focusToken: index - 1, focusOffset: leftLength);
            };
            var panel = new StackPanel { Orientation = Orientation.Horizontal };
            panel.Children.Add(chipButton);
            panel.Children.Add(remove);
            return new Border
            {
                Child = panel,
                CornerRadius = new CornerRadius(14),
                Margin = new Thickness(1, 2, 1, 2),
                Background = TryBrush("AccentFillColorSelectedTextBackgroundBrush") ?? TryBrush("SubtleFillColorSecondaryBrush"),
                BorderBrush = TryBrush("AccentFillColorDefaultBrush"),
                BorderThickness = new Thickness(1),
                VerticalAlignment = VerticalAlignment.Center,
            };
        }

        private static Flyout CreateParameterFlyout(RenameCapsule token, Action changed)
        {
            var panel = new StackPanel { Spacing = 10, MinWidth = 240 };
            switch (token.Kind)
            {
                case CapsuleKind.Sequence:
                {
                    var digits = new NumberBox
                    {
                        Header = "补零位数（1-6）",
                        Minimum = 1,
                        Maximum = 6,
                        Value = token.Digits,
                        SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
                        SmallChange = 1,
                    };
                    var start = new NumberBox
                    {
                        Header = "起始序号",
                        Value = token.Start,
                        SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
                        SmallChange = 1,
                    };
                    var step = new NumberBox
                    {
                        Header = "步长",
                        Value = token.Step,
                        SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline,
                        SmallChange = 1,
                    };
                    digits.ValueChanged += (_, _) =>
                    {
                        if (!double.IsNaN(digits.Value))
                        {
                            token.Digits = Math.Clamp((int)Math.Round(digits.Value), 1, 6);
                            changed();
                        }
                    };
                    start.ValueChanged += (_, _) =>
                    {
                        if (!double.IsNaN(start.Value))
                        {
                            token.Start = (long)Math.Round(start.Value);
                            changed();
                        }
                    };
                    step.ValueChanged += (_, _) =>
                    {
                        if (!double.IsNaN(step.Value))
                        {
                            token.Step = (long)Math.Round(step.Value);
                            changed();
                        }
                    };
                    panel.Children.Add(digits);
                    panel.Children.Add(start);
                    panel.Children.Add(step);
                    break;
                }
                case CapsuleKind.Date:
                case CapsuleKind.Time:
                {
                    bool isDate = token.Kind == CapsuleKind.Date;
                    var format = new ComboBox { Header = isDate ? "日期格式" : "时间格式", MinWidth = 220 };
                    foreach (string f in isDate ? RenameCapsule.DateFormats : RenameCapsule.TimeFormats)
                    {
                        format.Items.Add(f);
                    }
                    format.SelectedIndex = isDate ? token.DateFormat : token.TimeFormat;
                    format.SelectionChanged += (_, _) =>
                    {
                        if (isDate)
                        {
                            token.DateFormat = Math.Max(0, format.SelectedIndex);
                        }
                        else
                        {
                            token.TimeFormat = Math.Max(0, format.SelectedIndex);
                        }
                        changed();
                    };
                    var source = new ComboBox { Header = "来源", MinWidth = 220 };
                    source.Items.Add("拍摄时间优先（无则用修改时间）");
                    source.Items.Add("仅用文件修改时间");
                    source.SelectedIndex = token.ModifiedOnly ? 1 : 0;
                    source.SelectionChanged += (_, _) =>
                    {
                        token.ModifiedOnly = source.SelectedIndex == 1;
                        changed();
                    };
                    panel.Children.Add(format);
                    panel.Children.Add(source);
                    break;
                }
                case CapsuleKind.Resolution:
                {
                    var separator = new ComboBox { Header = "宽高分隔符", MinWidth = 220 };
                    separator.Items.Add("x（6000x4000）");
                    separator.Items.Add("×（6000×4000）");
                    separator.Items.Add("_（6000_4000）");
                    separator.SelectedIndex = token.Separator;
                    separator.SelectionChanged += (_, _) =>
                    {
                        token.Separator = Math.Max(0, separator.SelectedIndex);
                        changed();
                    };
                    panel.Children.Add(separator);
                    break;
                }
                case CapsuleKind.Camera:
                {
                    var fallback = new TextBox
                    {
                        Header = "没有 EXIF 相机型号时使用",
                        PlaceholderText = "留空则不填",
                        Text = token.Text,
                        MinWidth = 220,
                    };
                    fallback.TextChanged += (_, _) =>
                    {
                        token.Text = fallback.Text;
                        changed();
                    };
                    panel.Children.Add(fallback);
                    break;
                }
            }
            return new Flyout { Content = panel, Placement = FlyoutPlacementMode.Bottom };
        }
    }
}
