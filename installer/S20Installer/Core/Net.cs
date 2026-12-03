using System.IO;
using System.Net.Http;
using System.Security.Cryptography;

namespace S20Installer.Core;

public static class Net
{
    public static HttpClient Client()
    {
        var h = new HttpClient(new HttpClientHandler { AllowAutoRedirect = true });
        h.DefaultRequestHeaders.UserAgent.ParseAdd("exynos990-windows-installer/0.1");
        h.Timeout = Timeout.InfiniteTimeSpan;
        return h;
    }

    /// <summary>Download to a .part file, then rename. Skips when the file is already there (and matches sha256 if given).</summary>
    public static async Task DownloadAsync(string url, string dest, Log log, IProgress<double>? progress, CancellationToken ct,
                                           string? sha256 = null, HttpContent? post = null)
    {
        if (File.Exists(dest) && (sha256 == null || Sha256(dest) == sha256.ToLowerInvariant()))
        {
            log.Info($"Already downloaded: {Path.GetFileName(dest)}");
            return;
        }
        Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
        var part = dest + ".part";
        log.Info($"Downloading {Path.GetFileName(dest)} from {new Uri(url).Host} ...");
        using var http = Client();
        using var req = new HttpRequestMessage(post == null ? HttpMethod.Get : HttpMethod.Post, url) { Content = post };
        using var resp = await http.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, ct);
        resp.EnsureSuccessStatusCode();
        var total = resp.Content.Headers.ContentLength ?? -1;
        await using (var src = await resp.Content.ReadAsStreamAsync(ct))
        await using (var dst = File.Create(part))
        {
            var buf = new byte[1 << 20];
            long done = 0, lastReport = 0;
            int n;
            while ((n = await src.ReadAsync(buf, ct)) > 0)
            {
                await dst.WriteAsync(buf.AsMemory(0, n), ct);
                done += n;
                if (total > 0) progress?.Report((double)done / total);
                if (done - lastReport > 200L << 20) { log.Info($"  {done >> 20} MiB{(total > 0 ? $" of {total >> 20} MiB" : "")}"); lastReport = done; }
            }
        }
        if (sha256 != null)
        {
            var got = Sha256(part);
            if (got != sha256.ToLowerInvariant())
            {
                File.Delete(part);
                throw new InvalidOperationException($"{Path.GetFileName(dest)}: SHA-256 is {got}, expected {sha256}. The download is damaged or was changed; not using it.");
            }
        }
        File.Move(part, dest, true);
        log.Info($"Saved {dest} ({new FileInfo(dest).Length >> 20} MiB)");
    }

    public static string Sha256(string path)
    {
        using var s = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(s)).ToLowerInvariant();
    }
}
