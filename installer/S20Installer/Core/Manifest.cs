using System.IO;
using System.Net.Http;
using System.Reflection;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace S20Installer.Core;

public sealed class TwrpSource
{
    public string Name { get; set; } = "";
    public string Url { get; set; } = "";
    public string? Sha256 { get; set; }
}

public sealed class DeviceInfo
{
    public string Code { get; set; } = "";
    public string Name { get; set; } = "";
    public string Model { get; set; } = "";
    public bool Tested { get; set; }
    public TwrpSource? Twrp { get; set; }

    [JsonIgnore] public string Display => $"{Name} (SM-{Model}, {Code})" + (Tested ? "" : " - untested");
}

public sealed class WindowsSource
{
    public string Search { get; set; } = "22631 arm64";
    public string TitlePrefix { get; set; } = "Windows 11, version 23H2";
    public string Lang { get; set; } = "en-us";
    public string Edition { get; set; } = "professional";
}

/// <summary>Devices, download sources. Built in; a newer copy on the repo's main branch wins.</summary>
public sealed class Manifest
{
    public string Repo { get; set; } = "devdoingsomethingidkfr/exynos990-windows";
    public WindowsSource Windows { get; set; } = new();
    public List<string> TwrpPartitions { get; set; } = new();
    public List<DeviceInfo> Devices { get; set; } = new();

    static readonly JsonSerializerOptions Opts = new() { PropertyNameCaseInsensitive = true };

    public static Manifest Embedded()
    {
        using var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("manifest.json")
                      ?? throw new InvalidOperationException("manifest.json missing from the app.");
        return JsonSerializer.Deserialize<Manifest>(s, Opts)!;
    }

    public static async Task<Manifest> LoadAsync(Log log)
    {
        var m = Embedded();
        try
        {
            using var http = Net.Client();
            http.Timeout = TimeSpan.FromSeconds(10);
            var json = await http.GetStringAsync($"https://raw.githubusercontent.com/{m.Repo}/main/installer/S20Installer/manifest.json");
            var remote = JsonSerializer.Deserialize<Manifest>(json, Opts);
            if (remote != null && remote.Devices.Count > 0)
            {
                log.Info("Using the device list from GitHub (newer download links).");
                return remote;
            }
        }
        catch (Exception e) { log.Info($"Using the built-in device list ({e.Message.Split('\n')[0]})."); }
        return m;
    }

    /// <summary>The phone from Android's or TWRP's properties: codename first, then the model.</summary>
    public DeviceInfo? Find(string productDevice, string model, string bootloader)
    {
        var d = productDevice.Trim().ToLowerInvariant();
        var byCode = Devices.FirstOrDefault(x => x.Code == d);
        if (byCode != null) return byCode;
        var mdl = model.Trim().ToUpperInvariant().Replace("SM-", "");
        var bl = bootloader.Trim().ToUpperInvariant();
        return Devices.FirstOrDefault(x => mdl.StartsWith(x.Model) || (bl.Length > 0 && bl.StartsWith(x.Model)));
    }
}
