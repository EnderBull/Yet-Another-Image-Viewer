// SPDX-License-Identifier: GPL-3.0-or-later
using System.Net.Http;
using System.Reflection;
using System.Text;
using System.Text.Json;

namespace Yaiv.App.Settings;

internal sealed record PublishedRelease(Version Version, string Tag, bool HasInstaller)
{
    private const string Releases = "https://github.com/EnderBull/Yet-Another-Image-Viewer/releases";
    internal Uri Page => new($"{Releases}/tag/{Tag}");
    internal Uri Download => HasInstaller ? new Uri($"{Releases}/download/{Tag}/{FileName}") : Page;
    internal string FileName => $"Yaiv-Setup-{Tag.TrimStart('v', 'V')}-x64.exe";

    internal static PublishedRelease Parse(JsonElement data)
    {
        if (data.GetProperty("draft").ValueKind != JsonValueKind.False ||
            data.GetProperty("prerelease").ValueKind != JsonValueKind.False)
            throw new InvalidDataException();
        var release = FromTag(data.GetProperty("tag_name").GetString() ?? "");
        if (data.TryGetProperty("assets", out var assets) && assets.ValueKind == JsonValueKind.Array)
        {
            foreach (var asset in assets.EnumerateArray())
            {
                if (asset.TryGetProperty("name", out var name) && name.GetString() == release.FileName &&
                    asset.TryGetProperty("state", out var state) && state.GetString() == "uploaded")
                    return release with { HasInstaller = true };
            }
        }
        return release;
    }

    internal static PublishedRelease FromTag(string tag)
    {
        string number = tag.StartsWith('v') || tag.StartsWith('V') ? tag[1..] : tag;
        if (number.Length is 0 or > 43 || number.Any(ch => !(char.IsAsciiDigit(ch) || ch == '.')) ||
            !Version.TryParse(number, out var version) || version.Build < 0 || version.ToString() != number)
            throw new InvalidDataException();
        return new PublishedRelease(version, tag, false);
    }

    internal bool IsNewerThan(Version local) => Normalize(Version) > Normalize(local);
    internal bool IsUpdate => IsNewerThan(ReleaseUpdates.Local) ||
        (ReleaseUpdates.LocalLabel.Contains('-') && Normalize(Version) == Normalize(ReleaseUpdates.Local));

    internal bool ShouldNotify(string ignored) => IsUpdate && Version.ToString() != ignored;
    private static Version Normalize(Version v) =>
        new(v.Major, v.Minor, Math.Max(0, v.Build), Math.Max(0, v.Revision));
}

internal static class ReleaseUpdates
{
    private const string Endpoint = "https://api.github.com/repos/EnderBull/Yet-Another-Image-Viewer/releases/latest";
    internal static Version Local => typeof(ReleaseUpdates).Assembly.GetName().Version!;
    internal static string LocalLabel => typeof(ReleaseUpdates).Assembly
        .GetCustomAttribute<AssemblyInformationalVersionAttribute>()?.InformationalVersion.Split('+')[0] ?? Local.ToString(3);
    private static readonly HttpClient Client = new(new HttpClientHandler { AllowAutoRedirect = false, UseCookies = false })
    {
        Timeout = TimeSpan.FromSeconds(12),
        MaxResponseContentBufferSize = 1024 * 1024,
    };

    internal static async Task<PublishedRelease> FetchAsync(CancellationToken token) =>
        (await FetchPackageAsync(token).ConfigureAwait(false)).Release;

    internal static async Task<UpdatePackage> FetchPackageAsync(CancellationToken token)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, Endpoint);
        request.Headers.UserAgent.ParseAdd("Yaiv");
        request.Headers.Accept.ParseAdd("application/vnd.github+json");
        using var response = await Client.SendAsync(request, token).ConfigureAwait(false);
        response.EnsureSuccessStatusCode();
        using var data = JsonDocument.Parse(await response.Content.ReadAsByteArrayAsync(token).ConfigureAwait(false));
        return UpdatePackage.Parse(data.RootElement);
    }

    private static string CachePath => Path.Combine(AppSettings.DataDirectory, "latest-release.txt");
    internal static readonly TimeSpan FirstRetry = TimeSpan.FromMinutes(1);
    internal static readonly TimeSpan RetryDelay = TimeSpan.FromMinutes(5);
    internal readonly record struct Check(PublishedRelease? Notification, TimeSpan Delay);

    internal static (PublishedRelease? Release, DateTime Time) LastSuccess()
    {
        try
        {
            using var file = new FileStream(CachePath, FileMode.Open, FileAccess.Read, FileShare.Read);
            if (file.Length is < 1 or > 64) return default;
            var bytes = new byte[(int)file.Length];
            file.ReadExactly(bytes);
            return (PublishedRelease.FromTag(Encoding.ASCII.GetString(bytes)), File.GetLastWriteTimeUtc(CachePath));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException)
        {
            return default;
        }
    }

    internal static async Task<PublishedRelease> CheckNowAsync(CancellationToken token)
        => (await CheckPackageNowAsync(token).ConfigureAwait(false)).Release;

    internal static async Task<UpdatePackage> CheckPackageNowAsync(CancellationToken token)
    {
        var package = await FetchPackageAsync(token).ConfigureAwait(false);
        var latest = package.Release;
        token.ThrowIfCancellationRequested();
        try
        {
            Directory.CreateDirectory(AppSettings.DataDirectory);
            File.WriteAllText(CachePath, latest.Tag, Encoding.ASCII);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            // The GitHub result is usable even if the local profile is read-only.
        }
        return package;
    }

    internal static Check Schedule(PublishedRelease latest, DateTime checkedUtc, BrowseSettings settings)
    {
        var remaining = checkedUtc.AddDays(1) - DateTime.UtcNow;
        return new(settings.CheckForUpdates && latest.ShouldNotify(settings.IgnoredRelease) ? latest : null,
            remaining > TimeSpan.Zero ? remaining : TimeSpan.FromSeconds(1));
    }

    internal static async Task<Check> AutomaticAsync(CancellationToken token)
    {
        var settings = AppSettings.Load().Browse;
        if (!settings.CheckForUpdates) return new(null, Timeout.InfiniteTimeSpan);
        Directory.CreateDirectory(AppSettings.DataDirectory);
        // Coordinate viewer processes without overwriting the last successful result on failure.
        string path = Path.Combine(AppSettings.DataDirectory, "update-attempt.lock");
        using var gate = new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        var (cached, time) = LastSuccess();
        var now = DateTime.UtcNow;
        if (cached is not null && now >= time && now - time < TimeSpan.FromDays(1))
            return Schedule(cached, time, settings);

        var age = now - File.GetLastWriteTimeUtc(path);
        bool first = gate.Length == 0 || age < TimeSpan.Zero || age >= TimeSpan.FromHours(1);
        var wait = gate.ReadByte() == 1 ? FirstRetry : RetryDelay;
        if (!first && age < wait)
            return new(null, wait - age);

        gate.Position = 0;
        gate.WriteByte(first ? (byte)1 : (byte)2);
        gate.Flush();
        PublishedRelease latest;
        try
        {
            latest = await CheckNowAsync(token).ConfigureAwait(false);
        }
        catch (Exception) when (!token.IsCancellationRequested)
        {
            return new(null, first ? FirstRetry : RetryDelay);
        }
        gate.SetLength(0);
        return Schedule(latest, DateTime.UtcNow, AppSettings.Load().Browse);
    }
}
