// SPDX-License-Identifier: GPL-3.0-or-later
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Yaiv.App.Settings;

// Loaded exclusively by the settings window. Never put profiles or history in the startup file.
internal sealed class PreferenceLibrary
{
    private const int MaxBytes = 256 * 1024;
    private const string Format = "Yaiv.Preferences/1";
    private static string LibraryPath => Path.Combine(AppSettings.DataDirectory, "preferences.json");
    private static string LayoutPath => Path.Combine(AppSettings.DataDirectory, "settings-window.json");
    private readonly string? _original;
    internal JsonObject Profiles { get; } = new();
    internal JsonArray History { get; } = new();
    internal HashSet<string> Favorites { get; } = new(StringComparer.Ordinal);
    internal JsonObject Layout { get; } = new();
    internal string? Warning { get; }
    internal bool Edited { get; set; }
    private static JsonNode? Parse(string text) => JsonNode.Parse(text, documentOptions: new JsonDocumentOptions
        { MaxDepth = 16, AllowDuplicateProperties = false });

    internal PreferenceLibrary()
    {
        try
        {
            if (File.Exists(LayoutPath) && new FileInfo(LayoutPath).Length < 16384)
                Layout = Parse(File.ReadAllText(LayoutPath)) as JsonObject ?? new();
        }
        catch (Exception) { Layout = new(); }
        if (!File.Exists(LibraryPath)) return;
        try
        {
            if (new FileInfo(LibraryPath).Length > 4194304) throw new InvalidDataException();
            _original = File.ReadAllText(LibraryPath);
            if (Parse(_original) is not JsonObject root || root["format"]?.GetValue<string>() != Format ||
                root["profiles"] is not JsonObject profiles || root["history"] is not JsonArray history ||
                root["favorites"] is not JsonArray favorites) throw new InvalidDataException();
            foreach (var entry in favorites) Favorites.Add(entry!.GetValue<string>());
            foreach (var entry in history) _ = entry!.GetValue<string>();
            Profiles = profiles;
            History = history;
        }
        catch (Exception)
        {
            Warning = "配置库无法读取，已保留原文件。本次仅能保存应用设置。";
        }
    }

    internal int LayoutNumber(string name, int fallback, int min, int max) =>
        Layout[name] is JsonValue value && value.TryGetValue<int>(out int n) ? Math.Clamp(n, min, max) : fallback;

    private static void Write(string path, string text)
    {
        Directory.CreateDirectory(AppSettings.DataDirectory);
        string temp = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        File.WriteAllText(temp, text);
        File.Move(temp, path, true);
    }

    internal void SaveLayout()
    {
        try { Write(LayoutPath, Layout.ToJsonString()); }
        catch (Exception ex) { System.Diagnostics.Debug.WriteLine(ex); }
    }

    internal string? Commit(string[] changes)
    {
        if (Warning != null) return Warning;
        if (!Edited && changes.Length == 0) return null;
        try
        {
            using var mutex = new Mutex(false, "Local\\Yaiv.Preferences");
            try { if (!mutex.WaitOne(500)) return "配置库忙，请稍后重试"; }
            catch (AbandonedMutexException) { }
            try
            {
                var disk = File.Exists(LibraryPath) ? File.ReadAllText(LibraryPath) : null;
                if (disk != _original) return "其他窗口已更新配置库，未覆盖其收藏和方案。";
                if (changes.Length > 0)
                {
                    History.Insert(0, $"{DateTime.Now:yyyy-MM-dd HH:mm}　{string.Join("、", changes)}");
                    while (History.Count > 20) History.RemoveAt(History.Count - 1);
                }
                var favorites = new JsonArray();
                foreach (var f in Favorites) favorites.Add(f);
                var json = new JsonObject { ["format"] = Format, ["profiles"] = Profiles.DeepClone(),
                    ["history"] = History.DeepClone(), ["favorites"] = favorites };
                Write(LibraryPath, json.ToJsonString());
                return null;
            }
            finally { mutex.ReleaseMutex(); }
        }
        catch (Exception ex) { return "配置库保存失败，" + ex.Message; }
    }

    // Flatten bindings so a single shortcut can be tracked and undone independently.
    internal static JsonObject Snapshot(AppSettings settings)
    {
        var root = JsonSerializer.SerializeToNode(settings, SettingsJsonContext.Default.AppSettings)!.AsObject();
        var result = root["Browse"]!.DeepClone().AsObject();
        result.Remove("SortKey");
        result.Remove("SortDescending");
        var binding = result["Bindings"]!.AsObject();
        result.Remove("Bindings");
        foreach (var (key,value) in binding)
        {
            if (value is JsonArray array)
            {
                for (int i = 0; i < array.Count; i++) result[key + i] = array[i]?.DeepClone();
            }
            else result[key] = value?.DeepClone();
        }
        result["Cache"] = root["Cache"]!.DeepClone();
        result["ThumbnailCache"] = root["ThumbnailCache"]!.DeepClone();
        result["TransparencyBackground"] = root["Viewer"]!["TransparencyBackground"]!.DeepClone();
        return result;
    }

    internal static AppSettings Restore(AppSettings basis, JsonObject fields)
    {
        var root = JsonSerializer.SerializeToNode(basis, SettingsJsonContext.Default.AppSettings)!.AsObject();
        var browse = root["Browse"]!.AsObject();
        var bindings = browse["Bindings"]!.AsObject();
        foreach (var name in browse.Select(x => x.Key).Where(x => x != "Bindings").ToArray())
            if (fields.ContainsKey(name)) browse[name] = fields[name]?.DeepClone();
        foreach (var key in bindings.Select(x => x.Key).ToArray())
        {
            if (bindings[key] is JsonArray array)
            {
                for (int i = 0; i < array.Count; i++) array[i] = fields[key + i]?.DeepClone();
            }
            else bindings[key] = fields[key]?.DeepClone();
        }
        root["Viewer"]!["TransparencyBackground"] = fields["TransparencyBackground"]?.DeepClone();
        root["Cache"] = fields["Cache"]?.DeepClone();
        root["ThumbnailCache"] = fields["ThumbnailCache"]?.DeepClone();
        var result = root.Deserialize(SettingsJsonContext.Default.AppSettings)!;
        result.Browse.Normalize();
        result.Viewer.Normalize();
        result.Cache.Normalize();
        result.ThumbnailCache.Normalize();
        if (result.Browse.WindowDisplay is < 0 or > 2 || result.Browse.LivePhotoEffect is < 0 or > 4)
            throw new InvalidDataException("显示或播放模式无效");
        return result;
    }

    private static JsonObject Portable(AppSettings settings)
    {
        var fields = Snapshot(settings);
        foreach (var key in new[] { "QuickRecycle", "AllowSmbDelete", "QuickSmbDelete", "IgnoredRelease" }) fields.Remove(key);
        var thumb = fields["ThumbnailCache"]!.AsObject();
        thumb.Remove("CacheDirectory");
        thumb.Remove("EffectiveDirectory");
        return fields;
    }

    internal static JsonObject Export(AppSettings settings) =>
        new() { ["format"] = Format, ["settings"] = Portable(settings) };

    internal static AppSettings Import(AppSettings basis, string text)
    {
        if (text.Length > MaxBytes || Parse(text) is not JsonObject root || root.Count != 2 ||
            root["format"]?.GetValue<string>() != Format || root["settings"] is not JsonObject values)
            throw new InvalidDataException("不是支持的盯帧配置文件");
        var fields = Snapshot(basis);
        var schema = Portable(basis);
        if (schema.Count != values.Count) throw new InvalidDataException("配置项不完整");
        foreach (var (key,value) in values)
        {
            if (!schema.ContainsKey(key) || value == null) throw new InvalidDataException("配置项无效");
            if (key == "ThumbnailCache")
            {
                foreach (var (name,node) in value.AsObject())
                {
                    if (!schema[key]!.AsObject().ContainsKey(name)) throw new InvalidDataException("不能导入本机路径");
                    fields[key]![name] = node?.DeepClone();
                }
            }
            else fields[key] = value.DeepClone();
        }
        var result = Restore(basis, fields);
        if (!JsonNode.DeepEquals(values, Portable(result))) throw new InvalidDataException("配置值越界或快捷键冲突");
        return result;
    }
}
