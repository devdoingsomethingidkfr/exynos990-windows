using System.IO;
using System.IO.Compression;
using System.Net.Http;
using System.Text.Json;

namespace S20Installer.Core;

/// <summary>
/// Gets a Windows 11 ARM64 ISO through UUP dump: Microsoft's own update files, downloaded and
/// turned into an ISO on this PC by UUP dump's script (aria2 + the UUP converter).
/// </summary>
public static class Uup
{
    public static async Task<string> GetIsoAsync(WindowsSource src, string workRoot, Log log, CancellationToken ct)
    {
        var isoDir = Path.Combine(workRoot, "iso");
        Directory.CreateDirectory(isoDir);

        using var http = Net.Client();
        http.Timeout = TimeSpan.FromSeconds(60);
        var json = await http.GetStringAsync(
            $"https://api.uupdump.net/listid.php?search={Uri.EscapeDataString(src.Search)}&sortByDate=1", ct);
        using var doc = JsonDocument.Parse(json);
        var root = doc.RootElement.TryGetProperty("response", out var r) ? r : doc.RootElement;
        if (!root.TryGetProperty("builds", out var builds)) throw new InvalidOperationException("UUP dump: no build list in its answer.");

        IEnumerable<JsonElement> all = builds.ValueKind == JsonValueKind.Object
            ? builds.EnumerateObject().Select(p => p.Value)
            : builds.EnumerateArray();
        var pick = all
            .Where(b => S(b, "arch") == "arm64" && S(b, "title").StartsWith(src.TitlePrefix, StringComparison.OrdinalIgnoreCase))
            .OrderByDescending(b => b.TryGetProperty("created", out var c) && c.TryGetInt64(out var v) ? v : 0)
            .FirstOrDefault();
        if (pick.ValueKind == JsonValueKind.Undefined) throw new InvalidOperationException($"UUP dump has no '{src.TitlePrefix}' ARM64 build right now.");
        var uuid = S(pick, "uuid");
        log.Info($"Windows build: {S(pick, "title")} ({uuid})");

        var work = Path.Combine(workRoot, "uup", uuid);
        Directory.CreateDirectory(work);
        var zip = Path.Combine(work, "uup-package.zip");
        var form = new FormUrlEncodedContent(new Dictionary<string, string> { ["autodl"] = "2", ["updates"] = "1", ["cleanup"] = "1" });
        await Net.DownloadAsync($"https://uupdump.net/get.php?id={uuid}&pack={src.Lang}&edition={src.Edition}", zip, log, null, ct, post: form);
        ZipFile.ExtractToDirectory(zip, work, true);

        // No questions at the end of the conversion.
        var cfg = Path.Combine(work, "ConvertConfig.ini");
        if (File.Exists(cfg))
        {
            var lines = File.ReadAllLines(cfg).Select(l => l.StartsWith("AutoExit", StringComparison.OrdinalIgnoreCase) ? "AutoExit =1" : l).ToArray();
            File.WriteAllLines(cfg, lines);
        }
        var script = Path.Combine(work, "uup_download_windows.cmd");
        if (!File.Exists(script)) throw new InvalidOperationException("UUP dump's package has no uup_download_windows.cmd.");

        log.Info("Downloading Windows from Microsoft and building the ISO (30-90 minutes, ~10 GB of downloads)...");
        var res = await Proc.RunAsync("cmd.exe", new[] { "/c", script }, log, ct, workDir: work, stdin: new string('\n', 20) + "0\n");
        var iso = Directory.GetFiles(work, "*.iso", SearchOption.TopDirectoryOnly).OrderByDescending(f => new FileInfo(f).Length).FirstOrDefault();
        if (iso == null) throw new InvalidOperationException($"UUP dump's script ended (exit {res.Code}) without an ISO. Pick an ISO by hand on the Home page.");
        var dest = Path.Combine(isoDir, Path.GetFileName(iso));
        File.Move(iso, dest, true);
        log.Info($"ISO ready: {dest}");
        try { Directory.Delete(work, true); } catch { /* leave it */ }
        return dest;
    }

    static string S(JsonElement e, string name) => e.TryGetProperty(name, out var v) ? v.ToString() : "";

    /// <summary>An ARM64 ISO already in the work folder's iso folder.</summary>
    public static string? FindExisting(string workRoot)
    {
        var dir = Path.Combine(workRoot, "iso");
        if (!Directory.Exists(dir)) return null;
        return Directory.GetFiles(dir, "*.iso", SearchOption.AllDirectories)
            .Where(f => Path.GetFileName(f).Contains("A64", StringComparison.OrdinalIgnoreCase) || Path.GetFileName(f).Contains("ARM64", StringComparison.OrdinalIgnoreCase))
            .OrderByDescending(f => new FileInfo(f).Length).FirstOrDefault();
    }
}
