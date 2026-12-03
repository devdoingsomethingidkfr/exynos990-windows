using System.IO;
using System.IO.Compression;

namespace S20Installer.Core;

/// <summary>adb from Google's platform-tools, kept in the work folder.</summary>
public sealed class Adb
{
    readonly Log _log;
    public string Exe { get; private set; } = "";
    public string Dir => Path.GetDirectoryName(Exe)!;

    public Adb(Log log) { _log = log; }

    public async Task EnsureAsync(string workRoot, CancellationToken ct)
    {
        var exe = Path.Combine(workRoot, "platform-tools", "adb.exe");
        if (!File.Exists(exe))
        {
            var zip = Path.Combine(workRoot, "downloads", "platform-tools-latest-windows.zip");
            await Net.DownloadAsync("https://dl.google.com/android/repository/platform-tools-latest-windows.zip", zip, _log, null, ct);
            ZipFile.ExtractToDirectory(zip, workRoot, true);       // makes <root>\platform-tools
        }
        if (!File.Exists(exe)) throw new FileNotFoundException("adb.exe missing after unpacking platform-tools.", exe);
        Exe = exe;
        await RunAsync(ct, "start-server");
        _log.Info($"adb: {exe}");
    }

    public Task<ProcResult> RunAsync(CancellationToken ct, params string[] args) =>
        Proc.RunAsync(Exe, args, _log, ct, echo: false);

    /// <summary>"device" (Android), "recovery" (TWRP), "unauthorized", "sideload", or "" (nothing).</summary>
    public async Task<string> StateAsync(CancellationToken ct)
    {
        var r = await RunAsync(ct, "devices");
        var lines = r.Out.Split('\n').Skip(1).Select(l => l.Trim()).Where(l => l.Length > 0).ToList();
        if (lines.Count == 0) return "";
        if (lines.Count > 1) throw new InvalidOperationException("More than one Android device is connected. Unplug the others.");
        var parts = lines[0].Split('\t', ' ', StringSplitOptions.RemoveEmptyEntries);
        return parts.Length > 1 ? parts[1] : "";
    }

    public async Task<string> ShellAsync(string cmd, CancellationToken ct)
    {
        var r = await RunAsync(ct, "shell", cmd);
        if (r.Code != 0) throw new InvalidOperationException($"adb shell '{cmd}' failed: {r.Out} {r.Err}");
        return r.Out.Trim();
    }

    public async Task<string> PropAsync(string name, CancellationToken ct)
    {
        try { return await ShellAsync($"getprop {name}", ct); } catch { return ""; }
    }

    public async Task RebootAsync(string? mode, CancellationToken ct)
    {
        _log.Info(mode == null ? "Restarting the phone." : $"Restarting the phone into {mode}.");
        if (mode == null) await RunAsync(ct, "reboot"); else await RunAsync(ct, "reboot", mode);
    }

    /// <summary>Polls until adb reports one of the states (or the timeout passes).</summary>
    public async Task<string> WaitForAsync(IEnumerable<string> states, TimeSpan timeout, CancellationToken ct)
    {
        var want = states.ToHashSet();
        var until = DateTime.UtcNow + timeout;
        while (DateTime.UtcNow < until)
        {
            ct.ThrowIfCancellationRequested();
            string s;
            try { s = await StateAsync(ct); } catch (InvalidOperationException) { throw; } catch { s = ""; }
            if (want.Contains(s)) return s;
            await Task.Delay(2000, ct);
        }
        return "";
    }

    /// <summary>True when the recovery that answers is TWRP (it has the twrp tool and ro.twrp.* props).</summary>
    public async Task<bool> IsTwrpAsync(CancellationToken ct)
    {
        var v = await PropAsync("ro.twrp.version", ct);
        if (v.Length > 0) return true;
        try { return (await ShellAsync("command -v twrp >/dev/null && echo yes", ct)).Contains("yes"); } catch { return false; }
    }
}
