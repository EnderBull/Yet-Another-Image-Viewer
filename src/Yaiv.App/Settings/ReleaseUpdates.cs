// SPDX-License-Identifier: GPL-3.0-or-later
using System.Net.Http;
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
    private static Version Normalize(Version v) =>
        new(v.Major, v.Minor, Math.Max(0, v.Build), Math.Max(0, v.Revision));
}

internal static class ReleaseUpdates
{
    private const string Endpoint = "https://api.github.com/repos/EnderBull/Yet-Another-Image-Viewer/releases/latest";
    internal static Version Local => typeof(ReleaseUpdates).Assembly.GetName().Version!;
    private static readonly HttpClient Client = new(new HttpClientHandler { AllowAutoRedirect = false, UseCookies = false })
    {
        Timeout = TimeSpan.FromSeconds(12),
        MaxResponseContentBufferSize = 1024 * 1024,
    };

    internal static async Task<PublishedRelease> FetchAsync(CancellationToken token)
    {
        using var request = new HttpRequestMessage(HttpMethod.Get, Endpoint);
        request.Headers.UserAgent.ParseAdd("Yaiv");
        request.Headers.Accept.ParseAdd("application/vnd.github+json");
        using var response = await Client.SendAsync(request, token).ConfigureAwait(false);
        response.EnsureSuccessStatusCode();
        using var data = JsonDocument.Parse(await response.Content.ReadAsByteArrayAsync(token).ConfigureAwait(false));
        return PublishedRelease.Parse(data.RootElement);
    }

    // The user often opens several viewer processes at once. Only the process
    // holding this file may start an automatic check. Manual checks bypass it.
    internal static async Task<PublishedRelease?> AutomaticAsync(CancellationToken token)
    {
        if (!AppSettings.Load().Browse.CheckForUpdates) return null;
        Directory.CreateDirectory(AppSettings.DataDirectory);
        string path = Path.Combine(AppSettings.DataDirectory, "latest-release.txt");
        using var gate = new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        var now = DateTime.UtcNow;
        var age = now - File.GetLastWriteTimeUtc(path);
        if (gate.Length is > 0 and <= 64 && age >= TimeSpan.Zero && age < TimeSpan.FromHours(24))
        {
            var bytes = new byte[(int)gate.Length];
            gate.ReadExactly(bytes);
            string tag = Encoding.ASCII.GetString(bytes);
            if (tag == "-" && age < TimeSpan.FromHours(1)) return null;
            if (tag != "-")
            {
                try { return PublishedRelease.FromTag(tag); }
                catch (InvalidDataException) { }
            }
        }
        // Back off after network errors without showing an error during browsing.
        gate.SetLength(0);
        gate.WriteByte((byte)'-');
        gate.Flush();
        var latest = await FetchAsync(token).ConfigureAwait(false);
        gate.Position = 0;
        gate.SetLength(0);
        gate.Write(Encoding.ASCII.GetBytes(latest.Tag));
        return latest;
    }
}
