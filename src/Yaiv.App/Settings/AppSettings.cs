// SPDX-License-Identifier: GPL-3.0-or-later
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.Json.Serialization;
using Yaiv.App.Interop;

namespace Yaiv.App.Settings;

/// <summary>
/// Persisted user settings: <c>%LOCALAPPDATA%\YetAnotherImageViewer\settings.json</c>
/// (the app may be installed under Program Files, which is not writable).
/// Loading never throws: a missing or broken file yields the defaults.
/// </summary>
internal sealed class AppSettings
{
    public CacheSettings Cache { get; set; } = new();

    /// <summary>Phase 3A viewer preferences (transparency background, HDR / SDR toggle).</summary>
    public ViewerSettings Viewer { get; set; } = new();

    /// <summary>Phase 4: theme, mouse wheel, RAW refinement, folder sort order, filmstrip.</summary>
    public BrowseSettings Browse { get; set; } = new();

    /// <summary>Phase 6 (decision Q23): on-disk thumbnail cache of the gallery.</summary>
    public ThumbnailCacheSettings ThumbnailCache { get; set; } = new();

    /// <summary>Phase 6 (decisions Q17-Q22): thumbnail gallery, pinned folders, card-copy targets.</summary>
    public GallerySettings Gallery { get; set; } = new();

    public SavedWindow? LastWindow { get; set; }

    internal static string DataDirectory { get; } = GetDataDirectory();

    public static string FilePath { get; } = Path.Combine(DataDirectory, "settings.json");

    private static readonly string SaveMutexName = "Yaiv.Settings." +
        Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(FilePath.ToUpperInvariant())).AsSpan(0, 8));

    private JsonObject? _savedSnapshot;

    private JsonObject Snapshot() => JsonSerializer.SerializeToNode(this, SettingsJsonContext.Default.AppSettings)!.AsObject();

    private static void MergeChanges(JsonObject baseline, JsonObject changed, JsonObject latest)
    {
        foreach ((string key, JsonNode? value) in changed)
        {
            if (value is JsonObject section && baseline[key] is JsonObject before && latest[key] is JsonObject onDisk)
            {
                MergeChanges(before, section, onDisk);
            }
            else if (!JsonNode.DeepEquals(value, baseline[key]))
            {
                latest[key] = value?.DeepClone();
            }
        }
    }

    private static string GetDataDirectory()
    {
        string portable = Path.Combine(AppContext.BaseDirectory, "Yaiv.LocalState");
        if (Directory.Exists(portable)) return portable;
        string? localData = Environment.GetEnvironmentVariable("LOCALAPPDATA");
        if (localData is null || !Path.IsPathFullyQualified(localData))
        {
            localData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        }
        return Path.Combine(localData, "YetAnotherImageViewer");
    }

    public static AppSettings Load()
    {
        AppSettings settings = ReadSettings();
        settings._savedSnapshot = settings.Snapshot();
        return settings;
    }

    public bool RefreshWindowMode()
    {
        bool mode = ReadSettings().Browse.SingleInstance;
        Browse.SingleInstance = mode;
        if (_savedSnapshot?[nameof(Browse)] is JsonObject snapshot)
        {
            snapshot[nameof(BrowseSettings.SingleInstance)] = mode;
        }
        return mode;
    }

    private static AppSettings ReadSettings()
    {
        try
        {
            if (File.Exists(FilePath))
            {
                string json = File.ReadAllText(FilePath);
                AppSettings? loaded = JsonSerializer.Deserialize(json, SettingsJsonContext.Default.AppSettings);
                if (loaded is not null)
                {
                    loaded.Cache ??= new CacheSettings();
                    loaded.Cache.Normalize();
                    loaded.Viewer ??= new ViewerSettings();
                    loaded.Viewer.Normalize();
                    loaded.Browse ??= new BrowseSettings();
                    loaded.Browse.Normalize();
                    loaded.ThumbnailCache ??= new ThumbnailCacheSettings();
                    loaded.ThumbnailCache.Normalize();
                    loaded.Gallery ??= new GallerySettings();
                    loaded.Gallery.Normalize();
                    return loaded;
                }
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException or NotSupportedException)
        {
            // fall through to defaults
        }
        return new AppSettings();
    }

    /// <summary>Writes atomically (temp file + replace). Returns false with a message on failure.</summary>
    public bool TrySave(out string? error) => Save(out error, false);

    internal void SavePlacement(SavedWindow placement)
    {
        LastWindow = placement;
        Save(out _, true);
    }

    private bool Save(out string? error, bool closing)
    {
        error = null;
        try
        {
            Cache.Normalize();
            Viewer ??= new ViewerSettings();
            Viewer.Normalize();
            Browse ??= new BrowseSettings();
            Browse.Normalize();
            ThumbnailCache ??= new ThumbnailCacheSettings();
            ThumbnailCache.Normalize();
            Gallery ??= new GallerySettings();
            Gallery.Normalize();
            using var saveMutex = new Mutex(false, SaveMutexName);
            try
            {
                if (!saveMutex.WaitOne(TimeSpan.FromSeconds(2)))
                {
                    error = "另一个窗口正在保存设置，请重试。";
                    return false;
                }
            }
            catch (AbandonedMutexException)
            {
                // The previous writer exited before releasing the mutex. We own it now.
            }

            try
            {
                JsonObject current = Snapshot();
                AppSettings onDisk = ReadSettings();
                JsonObject latest = onDisk.Snapshot();
                MergeChanges(_savedSnapshot ?? new AppSettings().Snapshot(), current, latest);
                // The last window to close wins as one unit, never mix two monitors' coordinates.
                if (closing) latest[nameof(LastWindow)] = current[nameof(LastWindow)]?.DeepClone();
                List<string>? mergedBrowseFolders = null;
                if (Gallery.PendingBrowseFolders.Count > 0)
                {
                    // Replay only this window's opens, in order, onto the newest history under the mutex.
                    foreach (string folder in Gallery.PendingBrowseFolders.AsEnumerable().Reverse())
                    {
                        onDisk.Gallery.RememberBrowseFolder(folder);
                    }
                    mergedBrowseFolders = onDisk.Gallery.RecentBrowseFolders;
                    var recent = new JsonArray(mergedBrowseFolders.Select(folder => (JsonNode?)JsonValue.Create(folder)).ToArray());
                    latest[nameof(Gallery)]![nameof(GallerySettings.RecentBrowseFolders)] = recent;
                    current[nameof(Gallery)]![nameof(GallerySettings.RecentBrowseFolders)] = recent.DeepClone();
                }
                Directory.CreateDirectory(DataDirectory);
                string temp = FilePath + ".tmp";
                File.WriteAllText(temp, latest.ToJsonString(SettingsJsonContext.Default.Options));
                File.Move(temp, FilePath, overwrite: true);
                if (mergedBrowseFolders is not null)
                {
                    Gallery.RecentBrowseFolders = mergedBrowseFolders;
                    Gallery.PendingBrowseFolders.Clear();
                }
                _savedSnapshot = current;
                return true;
            }
            finally
            {
                saveMutex.ReleaseMutex();
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or NotSupportedException)
        {
            error = ex.Message;
            return false;
        }
    }
}

/// <summary>
/// Decode cache settings (decision Q8): normal browsing budget (default 1.5 GB) and
/// the burst policy used while an arrow key is held (default: Auto = 50 % of RAM,
/// no fixed 16 GB ceiling; Fixed = any user value; Unlimited = only the 85 %
/// available-memory safety red line).
/// </summary>
internal sealed class CacheSettings
{
    public const double DefaultNormalGiB = 1.5;
    public const double MinNormalGiB = 0.25;
    public const double MaxNormalGiB = 256;
    public const double DefaultBurstFixedGiB = 16;
    public const double MinBurstFixedGiB = 0.5;
    public const double MaxBurstFixedGiB = 4096;

    /// <summary>Delay between releasing the arrow key and returning the burst memory.</summary>
    public const int BurstReleaseDelayMs = 500;

    public double NormalCacheGiB { get; set; } = DefaultNormalGiB;

    public BurstPolicy BurstPolicy { get; set; } = BurstPolicy.Auto;

    public double BurstFixedGiB { get; set; } = DefaultBurstFixedGiB;

    public bool BurstFixedCustomized { get; set; }

    public CacheSettings Clone() => new()
    {
        NormalCacheGiB = NormalCacheGiB,
        BurstPolicy = BurstPolicy,
        BurstFixedGiB = BurstFixedGiB,
        BurstFixedCustomized = BurstFixedCustomized,
    };

    public void Normalize()
    {
        NormalCacheGiB = Sanitize(NormalCacheGiB, DefaultNormalGiB, MinNormalGiB, MaxNormalGiB);
        BurstFixedGiB = Sanitize(BurstFixedGiB, DefaultBurstFixedGiB, MinBurstFixedGiB, MaxBurstFixedGiB);
        if (!Enum.IsDefined(BurstPolicy))
        {
            BurstPolicy = BurstPolicy.Auto;
        }
    }

    public CacheSettingsSnapshot ToSnapshot()
    {
        Normalize();
        return new CacheSettingsSnapshot(GiBToBytes(NormalCacheGiB), BurstPolicy, GiBToBytes(BurstFixedGiB), BurstReleaseDelayMs);
    }

    public static ulong GiBToBytes(double gib) => (ulong)Math.Round(gib * 1024.0 * 1024.0 * 1024.0);

    private static double Sanitize(double value, double fallback, double min, double max) =>
        double.IsFinite(value) ? Math.Clamp(value, min, max) : fallback;
}

/// <summary>
/// Viewer preferences (decision Q15 / Q2): background behind transparent pixels
/// (soft checkerboard by default) and the HDR / SDR comparison toggle.
/// </summary>
internal sealed class ViewerSettings
{
    public BackgroundMode TransparencyBackground { get; set; } = BackgroundMode.Checkerboard;

    public bool HdrOutput { get; set; } = true;

    public void Normalize()
    {
        if (!Enum.IsDefined(TransparencyBackground))
        {
            TransparencyBackground = BackgroundMode.Checkerboard;
        }
    }
}

/// <summary>Interface theme (decision Q15): follow Windows by default.</summary>
internal enum AppTheme
{
    System = 0,
    Dark = 1,
    Light = 2,
}

internal enum FolderBrowseMode { Off, Siblings, Recursive }

/// <summary>Mouse wheel over the picture (decision Q10).</summary>
internal enum WheelAction
{
    /// <summary>Zoom around the pointer (default).</summary>
    Zoom = 0,
    /// <summary>Previous / next image; Ctrl + wheel still zooms.</summary>
    Navigate = 1,
    Scroll = 2,
}

/// <summary>
/// Phase 4 preferences: appearance (Q15), wheel behaviour and RAW stage-two refinement
/// (Q3 / Q10), folder sort order (Q11) and the bottom filmstrip's Dock magnification
/// (Q4 / Q11: on by default, 1.6x, adjustable 1.2x - 2.4x).
/// </summary>
internal sealed class BrowseSettings
{
    public bool RememberWindow { get; set; } = true;
    public bool EnlargeSmall { get; set; }
    public bool ShowZoomMap { get; set; } = true;
    public const double DefaultZoomMapOpacity = 1.0;
    public const double MinZoomMapOpacity = 0.10;
    public double ZoomMapOpacity { get; set; } = DefaultZoomMapOpacity;
    public FolderBrowseMode FolderBrowse { get; set; }
    public bool QuickRecycle { get; set; }
    public bool AllowSmbDelete { get; set; }
    public bool QuickSmbDelete { get; set; }
    public ViewerBindings Bindings { get; set; } = new();

    public const double DefaultDockScale = 1.6;
    public const double MinDockScale = 1.2;
    public const double MaxDockScale = 2.4;

    public const double DefaultButtonGlassOpacity = 0.10;
    public const double DefaultButtonGlassBlur = 1.30;
    public const double DefaultButtonGlassBrightness = 0.60;
    public const double DefaultPanelGlassOpacity = 0.30;
    public const double DefaultPanelGlassBlur = 1.30;
    public const double DefaultPanelGlassBrightness = 0.70;

    public AppTheme Theme { get; set; } = AppTheme.System;

    public bool SingleInstance { get; set; } = false;

    public bool CheckForUpdates { get; set; } = true;

    public string IgnoredRelease { get; set; } = string.Empty;

    public bool AutoWidth { get; set; } = true;
    public int WindowDisplay { get; set; }
    public bool FullScreenEdge { get; set; }
    public bool FullScreenInfo { get; set; }
    public bool DetectLivePhotos { get; set; } = true;
    public int LivePhotoEffect { get; set; }
    public bool LiveAutoPlay { get; set; } = true;
    public bool LiveAutoMuted { get; set; } = true;
    public bool LiveHold { get; set; } = true;
    public bool LivePhotoMuted { get; set; }
    public PhotoFields FullScreenFields { get; set; } = PhotoFields.All;
    public WheelAction Wheel { get; set; } = WheelAction.Zoom;

    /// <summary>Replace the embedded RAW preview with a full LibRaw decode after a short dwell / zoom.</summary>
    public bool RawAutoRefine { get; set; } = true;

    public SortKey SortKey { get; set; } = SortKey.NaturalName;

    public bool SortDescending { get; set; }

    public bool DockMagnify { get; set; } = true;

    public double DockScale { get; set; } = DefaultDockScale;

    /// <summary>Shared tint opacity (0..1), blur strength (0..2) and brightness (0..2) for the 4 circular floating buttons.</summary>
    public double ButtonGlassOpacity { get; set; } = DefaultButtonGlassOpacity;

    public double ButtonGlassBlur { get; set; } = DefaultButtonGlassBlur;

    public double ButtonGlassBrightness { get; set; } = DefaultButtonGlassBrightness;

    /// <summary>Shared tint opacity (0..1), blur strength (0..2) and brightness (0..2) for Dock + Left/Right panels.</summary>
    public double PanelGlassOpacity { get; set; } = DefaultPanelGlassOpacity;

    public double PanelGlassBlur { get; set; } = DefaultPanelGlassBlur;

    public double PanelGlassBrightness { get; set; } = DefaultPanelGlassBrightness;

    public BrowseSettings Clone()
    {
        var copy = (BrowseSettings)MemberwiseClone();
        copy.Bindings = Bindings.Clone();
        return copy;
    }

    public NativeFrostedStyle ToFrostedStyle() => new()
    {
        ButtonOpacity = (float)ButtonGlassOpacity,
        ButtonBlur = (float)ButtonGlassBlur,
        PanelOpacity = (float)PanelGlassOpacity,
        PanelBlur = (float)PanelGlassBlur,
        ButtonBrightness = (float)ButtonGlassBrightness,
        PanelBrightness = (float)PanelGlassBrightness,
    };

    public void Normalize()
    {
        (Bindings ??= new()).Normalize();
        ZoomMapOpacity = double.IsFinite(ZoomMapOpacity)
            ? Math.Clamp(ZoomMapOpacity, MinZoomMapOpacity, 1.0)
            : DefaultZoomMapOpacity;
        if (!AllowSmbDelete) QuickSmbDelete = false;
        FullScreenFields &= PhotoFields.All;
        if (FullScreenFields == 0) FullScreenFields = PhotoFields.All;
        if (!Enum.IsDefined(Theme))
        {
            Theme = AppTheme.System;
        }
        if (!Enum.IsDefined(FolderBrowse)) FolderBrowse = FolderBrowseMode.Off;
        if (!Enum.IsDefined(Wheel))
        {
            Wheel = WheelAction.Zoom;
        }
        if (!Enum.IsDefined(SortKey))
        {
            SortKey = SortKey.NaturalName;
        }
        DockScale = double.IsFinite(DockScale)
            ? Math.Round(Math.Clamp(DockScale, MinDockScale, MaxDockScale), 1)
            : DefaultDockScale;
        ButtonGlassOpacity = double.IsFinite(ButtonGlassOpacity)
            ? Math.Round(Math.Clamp(ButtonGlassOpacity, 0.0, 1.0), 2)
            : DefaultButtonGlassOpacity;
        ButtonGlassBlur = double.IsFinite(ButtonGlassBlur)
            ? Math.Round(Math.Clamp(ButtonGlassBlur, 0.0, 2.0), 2)
            : DefaultButtonGlassBlur;
        ButtonGlassBrightness = double.IsFinite(ButtonGlassBrightness)
            ? Math.Round(Math.Clamp(ButtonGlassBrightness, 0.0, 2.0), 2)
            : DefaultButtonGlassBrightness;
        PanelGlassOpacity = double.IsFinite(PanelGlassOpacity)
            ? Math.Round(Math.Clamp(PanelGlassOpacity, 0.0, 1.0), 2)
            : DefaultPanelGlassOpacity;
        PanelGlassBlur = double.IsFinite(PanelGlassBlur)
            ? Math.Round(Math.Clamp(PanelGlassBlur, 0.0, 2.0), 2)
            : DefaultPanelGlassBlur;
        PanelGlassBrightness = double.IsFinite(PanelGlassBrightness)
            ? Math.Round(Math.Clamp(PanelGlassBrightness, 0.0, 2.0), 2)
            : DefaultPanelGlassBrightness;
    }
}

/// <summary>
/// Phase 6 (decision Q23): on-disk thumbnail cache. Only pictures on fixed local disks use
/// it; SD cards / USB sticks / network drives are served from memory only, and nothing is
/// ever written next to the photos.
/// </summary>
internal sealed class ThumbnailCacheSettings
{
    public const int DefaultMaxSizeMB = 512;
    public const int MinMaxSizeMB = 32;
    public const int MaxMaxSizeMB = 65536;
    public const int DefaultMaxAgeDays = 30;
    public const int MaxMaxAgeDays = 3650;

    public bool DiskCacheEnabled { get; set; } = true;

    /// <summary>Empty = default <c>%LOCALAPPDATA%\YetAnotherImageViewer\ThumbCache</c>.</summary>
    public string CacheDirectory { get; set; } = string.Empty;

    public int MaxSizeMB { get; set; } = DefaultMaxSizeMB;

    /// <summary>Entries not used for this many days are evicted; 0 = no time limit.</summary>
    public int MaxAgeDays { get; set; } = DefaultMaxAgeDays;

    public ThumbnailCacheSettings Clone() => (ThumbnailCacheSettings)MemberwiseClone();

    public static string DefaultDirectory { get; } = Path.Combine(AppSettings.DataDirectory, "ThumbCache");

    public string EffectiveDirectory => string.IsNullOrWhiteSpace(CacheDirectory) ? DefaultDirectory : CacheDirectory;

    public void Normalize()
    {
        CacheDirectory = (CacheDirectory ?? string.Empty).Trim();
        MaxSizeMB = Math.Clamp(MaxSizeMB, MinMaxSizeMB, MaxMaxSizeMB);
        MaxAgeDays = Math.Clamp(MaxAgeDays, 0, MaxMaxAgeDays);
    }
}

/// <summary>Grid grouping (decision Q21).</summary>
internal enum GalleryGrouping
{
    None = 0,
    ByFormat = 1,
}

/// <summary>
/// Phase 6 gallery preferences: pinned folders of the tree (Q18), recent card-copy targets and
/// the folder picker's last directory (Q20), tile size (Q22), RAW+JPG combining / grouping and
/// collapsed groups (Q21), docked tree width / state (Q18).
/// </summary>
internal sealed class GallerySettings
{
    public const double DefaultTileSize = 160;
    public const double MinTileSize = 100;
    public const double MaxTileSize = 320;
    public const double DefaultTreeWidth = 240;
    public const double MinTreeWidth = 170;
    public const double MaxTreeWidth = 420;
    public const int MaxRecentFolders = 5;
    private const int MaxRecentBrowseFolders = 6;
    public const int MaxPinnedFolders = 64;

    public List<string> PinnedFolders { get; set; } = new();

    /// <summary>Most recent first, at most <see cref="MaxRecentFolders"/>.</summary>
    public List<string> RecentTransferFolders { get; set; } = new();

    public List<string> RecentBrowseFolders { get; set; } = new();

    internal List<string> PendingBrowseFolders { get; } = new();

    public string LastTransferDirectory { get; set; } = string.Empty;

    public double GalleryTileSize { get; set; } = DefaultTileSize;

    public bool CombineRawJpg { get; set; }

    public bool GroupByFormat { get; set; }

    public List<string> CollapsedGroups { get; set; } = new();

    public double DockedTreeWidth { get; set; } = DefaultTreeWidth;

    public bool DockedTreeCollapsed { get; set; }

    /// <summary>Last batch rename template (capsule syntax of Yaiv.Core batch_rename.h); empty = default.</summary>
    public string LastRenameTemplate { get; set; } = string.Empty;

    public void RememberTransferTarget(string folder)
    {
        RecentTransferFolders.RemoveAll(f => string.Equals(f, folder, StringComparison.OrdinalIgnoreCase));
        RecentTransferFolders.Insert(0, folder);
        if (RecentTransferFolders.Count > MaxRecentFolders)
        {
            RecentTransferFolders.RemoveRange(MaxRecentFolders, RecentTransferFolders.Count - MaxRecentFolders);
        }
        LastTransferDirectory = folder;
    }

    public void RememberBrowseFolder(string folder)
    {
        folder = Path.TrimEndingDirectorySeparator(folder.Trim());
        if (folder.Length == 0)
        {
            return;
        }
        MoveToFront(RecentBrowseFolders);
        MoveToFront(PendingBrowseFolders);

        void MoveToFront(List<string> folders)
        {
            folders.RemoveAll(f => string.Equals(f, folder, StringComparison.OrdinalIgnoreCase));
            folders.Insert(0, folder);
            if (folders.Count > MaxRecentBrowseFolders)
            {
                folders.RemoveAt(folders.Count - 1);
            }
        }
    }

    public void Normalize()
    {
        PinnedFolders = Distinct(PinnedFolders, MaxPinnedFolders);
        RecentTransferFolders = Distinct(RecentTransferFolders, MaxRecentFolders);
        RecentBrowseFolders = Distinct(RecentBrowseFolders, MaxRecentBrowseFolders);
        CollapsedGroups = Distinct(CollapsedGroups, 64);
        LastTransferDirectory = (LastTransferDirectory ?? string.Empty).Trim();
        LastRenameTemplate ??= string.Empty;
        if (LastRenameTemplate.Length > 512)
        {
            LastRenameTemplate = string.Empty;
        }
        GalleryTileSize = double.IsFinite(GalleryTileSize)
            ? Math.Round(Math.Clamp(GalleryTileSize, MinTileSize, MaxTileSize))
            : DefaultTileSize;
        DockedTreeWidth = double.IsFinite(DockedTreeWidth)
            ? Math.Round(Math.Clamp(DockedTreeWidth, MinTreeWidth, MaxTreeWidth))
            : DefaultTreeWidth;
    }

    private static List<string> Distinct(List<string>? source, int max)
    {
        var result = new List<string>();
        if (source is null)
        {
            return result;
        }
        foreach (string item in source)
        {
            string? trimmed = item?.Trim();
            if (string.IsNullOrEmpty(trimmed) ||
                result.Exists(r => string.Equals(r, trimmed, StringComparison.OrdinalIgnoreCase)))
            {
                continue;
            }
            result.Add(trimmed);
            if (result.Count >= max)
            {
                break;
            }
        }
        return result;
    }
}

[JsonSourceGenerationOptions(WriteIndented = true, UseStringEnumConverter = true)]
[JsonSerializable(typeof(AppSettings))]
internal sealed partial class SettingsJsonContext : JsonSerializerContext
{
}
