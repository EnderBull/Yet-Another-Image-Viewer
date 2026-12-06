// SPDX-License-Identifier: GPL-3.0-or-later
using System.Text.Json;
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

    public static string FilePath { get; } = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "YetAnotherImageViewer",
        "settings.json");

    public static AppSettings Load()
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
    public bool TrySave(out string? error)
    {
        error = null;
        try
        {
            Cache.Normalize();
            Viewer ??= new ViewerSettings();
            Viewer.Normalize();
            string? directory = Path.GetDirectoryName(FilePath);
            if (!string.IsNullOrEmpty(directory))
            {
                Directory.CreateDirectory(directory);
            }
            string temp = FilePath + ".tmp";
            File.WriteAllText(temp, JsonSerializer.Serialize(this, SettingsJsonContext.Default.AppSettings));
            File.Move(temp, FilePath, overwrite: true);
            return true;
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

[JsonSourceGenerationOptions(WriteIndented = true, UseStringEnumConverter = true)]
[JsonSerializable(typeof(AppSettings))]
internal sealed partial class SettingsJsonContext : JsonSerializerContext
{
}
