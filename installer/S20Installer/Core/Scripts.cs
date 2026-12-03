using System.IO;

namespace S20Installer.Core;

/// <summary>Runs the project's PowerShell scripts (scripts\device, scripts\windows next to the exe) unattended.</summary>
public sealed class Scripts
{
    readonly Log _log;
    readonly string _workRoot;
    readonly Adb _adb;

    public static string Root => Path.Combine(AppContext.BaseDirectory, "scripts");

    public Scripts(Log log, string workRoot, Adb adb) { _log = log; _workRoot = workRoot; _adb = adb; }

    /// <summary>Runs scripts\{folder}\{name}.ps1; returns the exit code (throws on others than those allowed).</summary>
    public async Task<int> RunAsync(string folder, string name, IEnumerable<string> args, CancellationToken ct, params int[] okCodes)
    {
        var path = Path.Combine(Root, folder, name + ".ps1");
        if (!File.Exists(path)) throw new FileNotFoundException($"The app's scripts folder is incomplete: {path}");
        var argList = new List<string> { "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", path };
        argList.AddRange(args);
        var env = new Dictionary<string, string>
        {
            ["WOA_ROOT"] = _workRoot,
            ["WOA_YES"] = "1",
            ["PATH"] = _adb.Dir + ";" + Environment.GetEnvironmentVariable("PATH"),
        };
        _log.Info($"Running {name}.ps1 {string.Join(' ', args)}");
        var ps = Path.Combine(Environment.SystemDirectory, "WindowsPowerShell", "v1.0", "powershell.exe");
        var r = await Proc.RunAsync(ps, argList, _log, ct, workDir: Path.GetDirectoryName(path), env: env);
        var allowed = okCodes.Length == 0 ? new[] { 0 } : okCodes;
        if (!allowed.Contains(r.Code))
        {
            var lastErr = (r.Err.Length > 0 ? r.Err : r.Out).Split('\n').Select(l => l.Trim()).Where(l => l.Length > 0).TakeLast(6);
            throw new InvalidOperationException($"{name}.ps1 failed (exit {r.Code}):\n{string.Join("\n", lastErr)}");
        }
        return r.Code;
    }
}
