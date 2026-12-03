using System.IO;
using System.IO.Compression;
using System.Text.Json;

namespace S20Installer.Core;

/// <summary>The project's files for one phone, from the newest GitHub release, checked against SHA256SUMS.</summary>
public static class Release
{
    public sealed record Files(string Uefi, string Esp, string DriversDir, string Tag);

    public static async Task<Files> FetchAsync(string repo, string device, string workRoot, Log log, IProgress<double>? progress, CancellationToken ct)
    {
        using var http = Net.Client();
        http.Timeout = TimeSpan.FromSeconds(60);
        http.DefaultRequestHeaders.Accept.ParseAdd("application/vnd.github+json");
        var json = await http.GetStringAsync($"https://api.github.com/repos/{repo}/releases?per_page=20", ct);
        using var doc = JsonDocument.Parse(json);

        string uefiName = $"Mu-{device}.img", espName = $"esp-{device}.img.gz", drvName = "r8s-drivers-arm64.zip";
        JsonElement? rel = null;
        foreach (var r in doc.RootElement.EnumerateArray())       // newest first
        {
            if (r.GetProperty("draft").GetBoolean()) continue;
            var names = r.GetProperty("assets").EnumerateArray().Select(a => a.GetProperty("name").GetString()).ToHashSet();
            if (names.Contains(uefiName) && names.Contains(espName) && names.Contains(drvName) && names.Contains("SHA256SUMS")) { rel = r; break; }
        }
        if (rel == null) throw new InvalidOperationException($"No release of {repo} has the files for {device} yet ({uefiName}, {espName}, {drvName}).");
        var tag = rel.Value.GetProperty("tag_name").GetString()!;
        log.Info($"Project release: {tag}");
        string Url(string n) => rel.Value.GetProperty("assets").EnumerateArray()
            .First(a => a.GetProperty("name").GetString() == n).GetProperty("browser_download_url").GetString()!;

        var dir = Path.Combine(workRoot, $"Mu-{device}-RELEASE");
        var sums = Path.Combine(dir, "SHA256SUMS");
        File.Delete(sums);
        await Net.DownloadAsync(Url("SHA256SUMS"), sums, log, null, ct);
        var table = File.ReadAllLines(sums).Select(l => l.Split(' ', 2, StringSplitOptions.RemoveEmptyEntries))
            .Where(p => p.Length == 2).ToDictionary(p => p[1].Trim().TrimStart('*'), p => p[0].Trim().ToLowerInvariant());
        string? Sum(string n) => table.TryGetValue(n, out var h) ? h : null;

        var uefi = Path.Combine(dir, uefiName);
        var esp = Path.Combine(dir, espName);
        var drvZip = Path.Combine(workRoot, "downloads", $"{tag}-{drvName}");
        await Net.DownloadAsync(Url(uefiName), uefi, log, progress, ct, Sum(uefiName) ?? throw Missing(uefiName));
        await Net.DownloadAsync(Url(espName), esp, log, progress, ct, Sum(espName) ?? throw Missing(espName));
        await Net.DownloadAsync(Url(drvName), drvZip, log, progress, ct, Sum(drvName));
        if (Sum("R8sProbe.efi") != null)          // the Wi-Fi probe (newer releases)
            await Net.DownloadAsync(Url("R8sProbe.efi"), Path.Combine(dir, "R8sProbe.efi"), log, null, ct, Sum("R8sProbe.efi"));

        var drivers = Path.Combine(workRoot, "drivers");
        if (Directory.Exists(drivers)) Directory.Delete(drivers, true);
        ZipFile.ExtractToDirectory(drvZip, drivers);
        // The zip may hold a top folder; the scripts want drivers\r8sufs\r8sufs.inf.
        if (!File.Exists(Path.Combine(drivers, "r8sufs", "r8sufs.inf")))
        {
            var inner = Directory.GetFiles(drivers, "r8sufs.inf", SearchOption.AllDirectories).FirstOrDefault();
            if (inner == null) throw new InvalidOperationException("The drivers zip has no r8sufs driver.");
            var top = Path.GetDirectoryName(Path.GetDirectoryName(inner)!)!;
            foreach (var d in Directory.GetDirectories(top)) Directory.Move(d, Path.Combine(drivers, Path.GetFileName(d)));
            foreach (var f in Directory.GetFiles(top)) File.Move(f, Path.Combine(drivers, Path.GetFileName(f)), true);
        }
        return new Files(uefi, esp, drivers, tag);
    }

    static Exception Missing(string n) => new InvalidOperationException($"{n} is not in the release's SHA256SUMS; not using it.");
}
