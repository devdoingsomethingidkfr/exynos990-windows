using System.IO;

namespace S20Installer.Core;

/// <summary>Log lines to the window and to a file in the work folder.</summary>
public sealed class Log
{
    readonly object _lock = new();
    string? _file;

    public event Action<string>? Line;

    public void SetFile(string path)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        lock (_lock) _file = path;
        Info($"Log file: {path}");
    }

    public string? FilePath => _file;

    public void Info(string text) => Write(text);
    public void Warn(string text) => Write("WARNING: " + text);
    public void Error(string text) => Write("ERROR: " + text);
    public void Step(string text) => Write("\n==> " + text);

    void Write(string text)
    {
        var line = $"[{DateTime.Now:HH:mm:ss}] {text}";
        lock (_lock)
        {
            if (_file != null)
            {
                try { File.AppendAllText(_file, line + Environment.NewLine); } catch { /* log file busy: window still has it */ }
            }
        }
        Line?.Invoke(line);
    }
}
