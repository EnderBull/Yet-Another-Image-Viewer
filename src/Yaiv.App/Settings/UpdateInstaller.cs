// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Yaiv.App.Settings;

internal sealed record UpdatePackage(PublishedRelease Release, string Notes, string Hash, long Size, bool Signed)
{
    internal static UpdatePackage Parse(JsonElement json)
    {
        var release = PublishedRelease.Parse(json);
        string hash = "", notes = json.TryGetProperty("body", out var body) ? body.GetString() ?? "" : "";
        long size = 0;
        bool signed = false;
        if (json.TryGetProperty("assets", out var assets))
            foreach (var asset in assets.EnumerateArray())
            {
                if (asset.GetProperty("state").GetString() != "uploaded") continue;
                string? name = asset.GetProperty("name").GetString();
                if (name == release.FileName + ".sig") signed = true;
                if (name != release.FileName) continue;
                size = asset.GetProperty("size").GetInt64();
                if (asset.TryGetProperty("digest",out var digest)) hash = digest.GetString() ?? "";
            }
        return new(release, notes.Length > 5000 ? notes[..5000] + "…" : notes, hash, size, signed);
    }
    internal bool Available => Signed && Release.HasInstaller && Size is > 0 and <= (512L << 20) &&
        Hash.StartsWith("sha256:", StringComparison.Ordinal) && Hash.Length == 71;

    internal const string PublicKey = "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAErtpMWrv+1+kqs5JaDOjX87DIBfd71SDBO/BeaoEtqd6w46hmp5C+bLST7zaspe22ZhV0++ANk1Mxix2Ies+vEw==";
    private static readonly HttpClient Downloader = new(new HttpClientHandler { AllowAutoRedirect = false, UseCookies = false })
        { Timeout = TimeSpan.FromSeconds(45) };

    private static async Task<HttpResponseMessage> GetAsync(Uri address, CancellationToken token)
    {
        for (int hop = 0; hop < 5; hop++)
        {
            if (address.Scheme != Uri.UriSchemeHttps || !address.IsDefaultPort ||
                address.Host is not ("github.com" or "release-assets.githubusercontent.com" or "objects.githubusercontent.com" or "github-releases.githubusercontent.com"))
                throw new InvalidDataException("下载地址不受信任");
            using var request = new HttpRequestMessage(HttpMethod.Get, address);
            request.Headers.UserAgent.ParseAdd("Yaiv");
            var response = await Downloader.SendAsync(request, HttpCompletionOption.ResponseHeadersRead, token).ConfigureAwait(false);
            if (response.StatusCode == HttpStatusCode.OK) return response;
            using (response)
            {
                if ((int)response.StatusCode is < 300 or >= 400 || response.Headers.Location == null)
                    throw new HttpRequestException("无法下载更新文件");
                address = new Uri(address, response.Headers.Location);
            }
        }
        throw new HttpRequestException("下载重定向次数过多");
    }

    internal bool Authentic(Stream data, byte[] signature)
    {
        if (data.Length != Size || !Available || signature.Length != 64) return false;
        data.Position = 0;
        string digest = Convert.ToHexStringLower(SHA256.HashData(data));
        if (!string.Equals(Hash, "sha256:" + digest, StringComparison.OrdinalIgnoreCase)) return false;
        using var key = ECDsa.Create();
        key.ImportSubjectPublicKeyInfo(Convert.FromBase64String(PublicKey), out _);
        return key.VerifyData(Encoding.UTF8.GetBytes(Release.FileName + "\n" + digest), signature, HashAlgorithmName.SHA256);
    }

    internal async Task<byte[]> DownloadAsync(string output, IProgress<(long Bytes,double Speed)> progress, CancellationToken token)
    {
        if (!Available || !Release.IsUpdate) throw new InvalidDataException("未找到可验证的新版安装包");
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(token);
        timeout.CancelAfter(TimeSpan.FromSeconds(60));
        using var sig = await GetAsync(new Uri(Release.Download.AbsoluteUri + ".sig"), timeout.Token).ConfigureAwait(false);
        await using var input = await sig.Content.ReadAsStreamAsync(timeout.Token).ConfigureAwait(false);
        byte[] signature = new byte[64];
        await input.ReadExactlyAsync(signature, timeout.Token).ConfigureAwait(false);
        if (await input.ReadAsync(new byte[1],timeout.Token).ConfigureAwait(false) != 0)
            throw new InvalidDataException("签名长度异常");
        using var response = await GetAsync(Release.Download, timeout.Token).ConfigureAwait(false);
        await using var source = await response.Content.ReadAsStreamAsync(timeout.Token).ConfigureAwait(false);
        await using var file = new FileStream(output,FileMode.CreateNew,FileAccess.ReadWrite,FileShare.None,65536,true);
        var buffer = new byte[131072];
        var timer = Stopwatch.StartNew();
        long last = 0;
        while (true)
        {
            timeout.CancelAfter(TimeSpan.FromSeconds(45));
            int read = await source.ReadAsync(buffer,timeout.Token).ConfigureAwait(false);
            if (read == 0) break;
            if (file.Length + read > Size) throw new InvalidDataException("文件大小不匹配");
            await file.WriteAsync(buffer.AsMemory(0,read),token).ConfigureAwait(false);
            if (timer.ElapsedMilliseconds - last >= 200 || file.Length == Size)
            {
                last = timer.ElapsedMilliseconds;
                progress.Report((file.Length, file.Length / Math.Max(0.01,timer.Elapsed.TotalSeconds)));
            }
        }
        if (!Authentic(file, signature)) throw new InvalidDataException("完整性或签名校验失败，已阻止安装");
        return signature;
    }
}
