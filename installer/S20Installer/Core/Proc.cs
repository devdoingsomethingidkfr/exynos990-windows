using System.Diagnostics;
using System.Text;

namespace S20Installer.Core;

public sealed record ProcResult(int Code, string Out, string Err);

/// <summary>Runs programs, streams their output to the log, kills them on cancel.</summary>
public static class Proc
{
    public static async Task<ProcResult> RunAsync(string exe, IEnumerable<string> args, Log? log, CancellationToken ct,
                                                  string? workDir = null, IDictionary<string, string>? env = null,
                                                  bool echo = true, string? stdin = null)
    {
        var psi = new ProcessStartInfo(exe)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            RedirectStandardInput = true,
            CreateNoWindow = true,
            WorkingDirectory = workDir ?? Environment.CurrentDirectory,
        };
        foreach (var a in args) psi.ArgumentList.Add(a);
        if (env != null) foreach (var kv in env) psi.Environment[kv.Key] = kv.Value;

        var outSb = new StringBuilder();
        var errSb = new StringBuilder();
        using var p = new Process { StartInfo = psi, EnableRaisingEvents = true };
        p.OutputDataReceived += (_, e) => { if (e.Data == null) return; lock (outSb) outSb.AppendLine(e.Data); if (echo && e.Data.Length > 0) log?.Info("  " + e.Data); };
        p.ErrorDataReceived += (_, e) => { if (e.Data == null) return; lock (errSb) errSb.AppendLine(e.Data); if (echo && e.Data.Length > 0) log?.Info("  " + e.Data); };
        p.Start();
        p.BeginOutputReadLine();
        p.BeginErrorReadLine();
        if (stdin != null) await p.StandardInput.WriteAsync(stdin);
        p.StandardInput.Close();      // nothing ever waits on a key press

        using (ct.Register(() => { try { if (!p.HasExited) p.Kill(true); } catch { } }))
        {
            await p.WaitForExitAsync(ct).ConfigureAwait(false);
        }
        p.WaitForExit();              // flush the async readers
        return new ProcResult(p.ExitCode, outSb.ToString().Trim(), errSb.ToString().Trim());
    }
}
