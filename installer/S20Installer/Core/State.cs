using System.IO;
using System.Text.Json;

namespace S20Installer.Core;

/// <summary>What the install has done so far (work folder\installer-state.json), so it can resume.</summary>
public sealed class State
{
    public string? Device { get; set; }
    public string? Iso { get; set; }
    public List<string> Done { get; set; } = new();

    static string PathFor(string root) => System.IO.Path.Combine(root, "installer-state.json");

    public static State Load(string root)
    {
        try { return JsonSerializer.Deserialize<State>(File.ReadAllText(PathFor(root))) ?? new State(); }
        catch { return new State(); }
    }

    public void Save(string root)
    {
        Directory.CreateDirectory(root);
        File.WriteAllText(PathFor(root), JsonSerializer.Serialize(this, new JsonSerializerOptions { WriteIndented = true }));
    }

    public bool Has(string step) => Done.Contains(step);
    public void Mark(string step, string root) { if (!Done.Contains(step)) Done.Add(step); Save(root); }
}
