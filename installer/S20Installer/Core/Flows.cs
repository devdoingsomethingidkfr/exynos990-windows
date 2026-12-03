using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.CompilerServices;

namespace S20Installer.Core;

public enum StepStatus { Waiting, Running, Done, Skipped, Failed, NeedsYou }

public sealed class StepItem : INotifyPropertyChanged
{
    StepStatus _status;
    string _detail = "";
    public string Key { get; }
    public string Title { get; }
    public StepItem(string key, string title) { Key = key; Title = title; }

    public StepStatus Status { get => _status; set { _status = value; On(); On(nameof(Icon)); } }
    public string Detail { get => _detail; set { _detail = value; On(); } }
    public string Icon => _status switch
    {
        StepStatus.Done => "✔", StepStatus.Skipped => "✔", StepStatus.Running => "▶",
        StepStatus.Failed => "✖", StepStatus.NeedsYou => "✋", _ => "○",
    };

    public event PropertyChangedEventHandler? PropertyChanged;
    void On([CallerMemberName] string? n = null) => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(n));
}

/// <summary>What the flows need from the window.</summary>
public interface IUi
{
    /// <summary>Show instructions. Returns when the user presses the button, or as soon as 'until' is true.</summary>
    Task PromptAsync(string title, string body, string? button, Func<CancellationToken, Task<bool>>? until, CancellationToken ct);
    void Progress(double? fraction);
}

public sealed class Options
{
    public string WorkRoot { get; set; } = "";
    public string? Iso { get; set; }
    public string? TwrpFile { get; set; }
    public bool TwrpInstalled { get; set; }
    public string? BackupDir { get; set; }
}

public abstract class FlowBase
{
    protected readonly Log Log;
    protected readonly IUi Ui;
    protected readonly Options Opt;
    protected readonly Manifest Man;
    protected readonly Adb Adb;
    protected State St = new();

    public List<StepItem> Steps { get; } = new();

    protected FlowBase(Log log, IUi ui, Options opt, Manifest man)
    {
        Log = log; Ui = ui; Opt = opt; Man = man; Adb = new Adb(log);
    }

    protected Scripts Scripts => new(Log, Opt.WorkRoot, Adb);
    protected DeviceInfo? Device => Man.Devices.FirstOrDefault(d => d.Code == St.Device);

    protected StepItem Add(string key, string title) { var s = new StepItem(key, title); Steps.Add(s); return s; }

    /// <summary>Runs each step; 'resumable' steps already done in an earlier run are skipped.</summary>
    protected async Task RunStepsAsync(IEnumerable<(StepItem step, bool resumable, Func<StepItem, CancellationToken, Task> body)> plan, CancellationToken ct)
    {
        foreach (var (step, resumable, body) in plan)
        {
            if (resumable && St.Has(step.Key)) { step.Status = StepStatus.Skipped; step.Detail = "done earlier"; continue; }
            step.Status = StepStatus.Running;
            Log.Step(step.Title);
            Ui.Progress(null);
            try
            {
                await body(step, ct);
                step.Status = StepStatus.Done;
                if (resumable) St.Mark(step.Key, Opt.WorkRoot);
            }
            catch (OperationCanceledException) { step.Status = StepStatus.Failed; step.Detail = "stopped"; throw; }
            catch (Exception e)
            {
                step.Status = StepStatus.Failed;
                step.Detail = e.Message.Split('\n')[0];
                Log.Error(e.Message);
                throw;
            }
            finally { Ui.Progress(0); }
        }
    }

    protected async Task NeedsYou(StepItem step, string title, string body, string? button, Func<CancellationToken, Task<bool>>? until, CancellationToken ct)
    {
        var prev = step.Status;
        step.Status = StepStatus.NeedsYou;
        Log.Info($"Waiting for you: {title}");
        await Ui.PromptAsync(title, body, button, until, ct);
        step.Status = prev;
    }

    protected async Task<bool> InState(CancellationToken ct, params string[] s)
    {
        try { var st = await Adb.StateAsync(ct); return Array.IndexOf(s, st) >= 0; } catch { return false; }
    }

    /// <summary>Phone connected over adb (Android or TWRP), authorized; identifies it.</summary>
    protected async Task FindPhoneAsync(StepItem step, CancellationToken ct)
    {
        var state = await Adb.StateAsync(ct);
        if (state is "" or "offline")
        {
            await NeedsYou(step, "Connect your phone",
                "Plug the phone into this PC with a USB cable that carries data.\n\n" +
                "• In Android: USB debugging must be on (see the Guide page, step 2).\n" +
                "• Or boot it into TWRP (Volume Up + Power while plugged in).\n\n" +
                "This continues by itself when the phone shows up.",
                null, c => InState(c, "device", "recovery", "unauthorized"), ct);
            state = await Adb.StateAsync(ct);
        }
        if (state == "unauthorized")
        {
            await NeedsYou(step, "Allow USB debugging on the phone",
                "The phone shows \"Allow USB debugging?\". Tick \"Always allow from this computer\" and tap Allow.\n\n" +
                "No prompt? Unplug and plug the cable back in, or in Developer options tap \"Revoke USB debugging authorizations\" and replug.",
                null, c => InState(c, "device", "recovery"), ct);
            state = await Adb.StateAsync(ct);
        }

        var dev = await Adb.PropAsync("ro.product.device", ct);
        var model = await Adb.PropAsync("ro.product.model", ct);
        var bl = await Adb.PropAsync("ro.boot.bootloader", ct);
        var d = Man.Find(dev, model, bl)
                ?? throw new InvalidOperationException($"This phone ({model} '{dev}', bootloader '{bl}') is not an Exynos 990 Galaxy S20. " +
                                                       "Supported: " + string.Join(", ", Man.Devices.Select(x => $"SM-{x.Model}")) + ". Snapdragon models can't be unlocked.");
        if (St.Device != null && St.Device != d.Code)
            throw new InvalidOperationException($"The work folder belongs to a {St.Device}, but this phone is a {d.Code}. Pick another work folder.");
        St.Device = d.Code;
        St.Save(Opt.WorkRoot);
        step.Detail = $"{d.Name}, bootloader {bl}, {(state == "recovery" ? "in recovery" : "in Android")}";
        Log.Info($"Phone: {d.Display}, bootloader {bl}");
        if (!d.Tested) Log.Warn($"{d.Name} is untested: the UEFI and drivers are built for it, but nobody has booted Windows on one yet.");

        if (state == "device")
        {
            var locked = await Adb.PropAsync("ro.boot.flash.locked", ct);
            var vbs = await Adb.PropAsync("ro.boot.verifiedbootstate", ct);
            if (locked == "1" || vbs == "green")
                throw new InvalidOperationException("The bootloader is still locked. Unlock it first (Guide page, step 1), then start again.");
        }
    }

    /// <summary>Gets the phone into TWRP: already there, reboot into an installed one, or flash it in Download mode.</summary>
    protected async Task EnsureTwrpAsync(StepItem step, bool allowFlash, CancellationToken ct)
    {
        var state = await Adb.StateAsync(ct);
        if (state == "recovery")
        {
            if (await Adb.IsTwrpAsync(ct)) { step.Detail = "TWRP is running"; return; }
            throw new InvalidOperationException("The phone is in a recovery that isn't TWRP. Reboot it to Android and start again.");
        }
        if (state == "device" && (Opt.TwrpInstalled || !allowFlash))
        {
            await Adb.RebootAsync("recovery", ct);
            await WaitTwrpAsync(step, "The phone is restarting into TWRP.", ct);
            return;
        }
        if (state != "device")
        {
            await NeedsYou(step, "Start TWRP on the phone", TwrpKeys, null, c => InState(c, "recovery", "device"), ct);
            await EnsureTwrpAsync(step, allowFlash, ct);
            return;
        }
        await FlashTwrpAsync(step, ct);
    }

    public const string TwrpKeys =
        "With the USB cable plugged in:\n" +
        "1. Turn the phone off (or restart it). From Download mode: hold Volume Down + Power about 7 seconds until the screen goes black.\n" +
        "2. The moment the screen goes black, hold Volume Up + Power (keep the cable plugged in).\n" +
        "3. Let go when the TWRP logo shows.\n\n" +
        "If TWRP asks for a password or PIN to decrypt, press Cancel. If it asks about keeping the system read-only, you can leave it.\n" +
        "This continues by itself when TWRP is up.";

    async Task WaitTwrpAsync(StepItem step, string note, CancellationToken ct)
    {
        Log.Info(note);
        var s = await Adb.WaitForAsync(new[] { "recovery" }, TimeSpan.FromSeconds(90), ct);
        if (s != "recovery")
            await NeedsYou(step, "Start TWRP on the phone", note + "\n\nIt didn't show up by itself.\n\n" + TwrpKeys, null, c => InState(c, "recovery"), ct);
        if (!await Adb.IsTwrpAsync(ct)) throw new InvalidOperationException("The phone booted a recovery that isn't TWRP.");
        step.Detail = "TWRP is running";
    }

    async Task FlashTwrpAsync(StepItem step, CancellationToken ct)
    {
        var dev = Device!;
        string tar;
        if (!string.IsNullOrEmpty(Opt.TwrpFile)) tar = Opt.TwrpFile!;
        else if (dev.Twrp != null)
        {
            tar = Path.Combine(Opt.WorkRoot, "downloads", dev.Twrp.Name);
            await Net.DownloadAsync(dev.Twrp.Url, tar, Log, new Progress<double>(p => Ui.Progress(p)), ct, dev.Twrp.Sha256);
        }
        else throw new InvalidOperationException(
            $"There's no TWRP download for the {dev.Name} in the app yet. On the Home page, pick a TWRP .tar for your phone, " +
            "or tick \"TWRP is already installed\" if it is.");

        Log.Info($"TWRP package: {tar}");
        var outDir = Path.Combine(Opt.WorkRoot, "scratch", "twrp");
        if (Directory.Exists(outDir)) Directory.Delete(outDir, true);
        var items = OdinTar.Extract(tar, outDir, Log);
        if (items.Count == 0) throw new InvalidOperationException($"{tar} has no images in it.");

        if (OdinDevice.FindPort() == null)
        {
            await Adb.RebootAsync("download", ct);
            await NeedsYou(step, "Confirm Download mode on the phone",
                "The phone restarts to a blue \"Warning\" screen.\n\nPress Volume Up once to continue to Download mode.\n\n" +
                "Samsung's USB driver must be installed for the PC to see the phone there. This continues by itself.",
                null, c => Task.FromResult(OdinDevice.FindPort() != null), ct);
        }

        Ui.Progress(0);
        await Task.Run(() =>
        {
            using var odin = OdinDevice.ConnectAsync(Log, ct).GetAwaiter().GetResult();
            var pit = odin.ReadPit();
            Log.Info($"Phone has {pit.Count} partitions.");
            var allowed = Man.TwrpPartitions.Select(x => x.ToUpperInvariant()).ToHashSet();
            var plan = new List<(OdinTar.Item item, PitEntry entry)>();
            foreach (var it in items)
            {
                var e = pit.FirstOrDefault(p => p.FlashFilename.Equals(it.Name, StringComparison.OrdinalIgnoreCase))
                        ?? pit.FirstOrDefault(p => p.PartitionName.Equals(Path.GetFileNameWithoutExtension(it.Name), StringComparison.OrdinalIgnoreCase));
                if (e == null) { Log.Warn($"  {it.Name}: no partition for it, skipped."); continue; }
                if (!allowed.Contains(e.PartitionName.ToUpperInvariant()))
                {
                    Log.Info($"  {it.Name} -> {e.PartitionName}: skipped (only recovery and vbmeta are written before the backup).");
                    continue;
                }
                plan.Add((it, e));
            }
            if (!plan.Any(p => p.entry.PartitionName.Equals("RECOVERY", StringComparison.OrdinalIgnoreCase)))
                throw new InvalidOperationException("The TWRP package has no recovery image.");
            odin.SendTotalBytes(plan.Sum(p => new FileInfo(p.item.Path).Length));
            foreach (var (item, entry) in plan)
            {
                ct.ThrowIfCancellationRequested();
                var len = new FileInfo(item.Path).Length;
                Log.Info($"Flashing {item.Name} to {entry.PartitionName} ({len >> 20} MiB)...");
                using var f = File.OpenRead(item.Path);
                odin.Flash(f, len, entry, new Progress<double>(p => Ui.Progress(p)));
            }
            odin.End(reboot: false);
            Log.Info("TWRP flashed.");
        }, ct);

        await NeedsYou(step, "Start TWRP now",
            "TWRP is on the phone. Start it straight away; if Android starts instead, it may put its own recovery back.\n\n" + TwrpKeys,
            null, c => InState(c, "recovery"), ct);
        if (!await Adb.IsTwrpAsync(ct)) throw new InvalidOperationException("The phone started a recovery that isn't TWRP.");
        step.Detail = "TWRP flashed and running";
    }

    protected async Task RebootTwrpAsync(StepItem step, CancellationToken ct)
    {
        await Adb.RebootAsync("recovery", ct);
        await Task.Delay(5000, ct);
        await WaitTwrpAsync(step, "Restarting TWRP so it sees the new partition table.", ct);
    }
}

public sealed class InstallFlow : FlowBase
{
    public InstallFlow(Log log, IUi ui, Options opt, Manifest man) : base(log, ui, opt, man)
    {
        Add("pc", "Check this PC");
        Add("tools", "Get adb and check Samsung's USB driver");
        Add("phone", "Find the phone");
        Add("files", "Download the UEFI and drivers for this phone");
        Add("iso", "Get Windows 11 23H2 ARM64");
        Add("twrp", "Start TWRP (flash it if needed)");
        Add("backup", "Back up the phone (IMEI/EFS, every partition, Android)");
        Add("confirm", "Your go-ahead to erase Android's data");
        Add("uefi", "Flash the UEFI (Project Silicium)");
        Add("uh", "Erase Samsung's hypervisor (uh)");
        Add("partition", "Make room for Windows (esp + win)");
        Add("build", "Build Windows for the phone (15-30 min)");
        Add("flash", "Copy Windows to the phone (10-20 min)");
        Add("boot", "First start");
    }

    StepItem S(string k) => Steps.First(s => s.Key == k);

    public async Task RunAsync(CancellationToken ct)
    {
        Directory.CreateDirectory(Opt.WorkRoot);
        St = State.Load(Opt.WorkRoot);
        Log.SetFile(Path.Combine(Opt.WorkRoot, "logs", $"installer-{DateTime.Now:yyyyMMdd-HHmmss}.log"));
        Release.Files? files = null;

        await RunStepsAsync(new (StepItem, bool, Func<StepItem, CancellationToken, Task>)[]
        {
            (S("pc"), false, async (s, c) => { CheckPc(s); await Task.CompletedTask; }),
            (S("tools"), false, async (s, c) => { await Adb.EnsureAsync(Opt.WorkRoot, c); await CheckSamsungDriverAsync(s, c); }),
            (S("phone"), false, FindPhoneAsync),
            (S("files"), false, async (s, c) =>
            {
                files = await Release.FetchAsync(Man.Repo, St.Device!, Opt.WorkRoot, Log, new Progress<double>(p => Ui.Progress(p)), c);
                s.Detail = $"release {files.Tag}";
            }),
            (S("iso"), false, async (s, c) =>
            {
                if (St.Has("build")) { s.Detail = "not needed (Windows already built)"; return; }
                var iso = !string.IsNullOrEmpty(Opt.Iso) && File.Exists(Opt.Iso) ? Opt.Iso
                        : St.Iso != null && File.Exists(St.Iso) ? St.Iso
                        : Uup.FindExisting(Opt.WorkRoot);
                iso ??= await Uup.GetIsoAsync(Man.Windows, Opt.WorkRoot, Log, c);
                St.Iso = iso; St.Save(Opt.WorkRoot);
                s.Detail = Path.GetFileName(iso);
            }),
            (S("twrp"), false, (s, c) => EnsureTwrpAsync(s, allowFlash: !St.Has("backup"), c)),
            (S("backup"), true, async (s, c) =>
            {
                await Scripts.RunAsync("device", "Backup-Phone", Array.Empty<string>(), c);
                await Scripts.RunAsync("device", "Backup-Android", Array.Empty<string>(), c);
                s.Detail = $"in {Path.Combine(Opt.WorkRoot, "backups")}";
            }),
            (S("confirm"), true, async (s, c) =>
            {
                await NeedsYou(s, "Ready to install Windows",
                    "Your phone is backed up to " + Path.Combine(Opt.WorkRoot, "backups") + ".\n\n" +
                    "Next, the app replaces Android's data partition with Windows' partitions and erases Samsung's hypervisor. " +
                    "Android won't start again until you use \"Restore Android\" on this app (which puts everything back from that backup).\n\n" +
                    "Keep the backup folder safe: it holds your phone's IMEI data (EFS).",
                    "Erase and install Windows", null, c);
            }),
            (S("uefi"), true, async (s, c) => await Scripts.RunAsync("device", "Flash-Uefi", new[] { "-Image", files!.Uefi }, c)),
            (S("uh"), true, async (s, c) => await Scripts.RunAsync("device", "Erase-UH", Array.Empty<string>(), c)),
            (S("partition"), true, async (s, c) =>
            {
                await Scripts.RunAsync("device", "Partition-Phone", new[] { "-EspImage", files!.Esp }, c);
                await RebootTwrpAsync(s, c);
            }),
            (S("build"), true, async (s, c) =>
            {
                var args = new List<string> { "-Iso", St.Iso! };
                if (Directory.Exists(Path.Combine(Opt.WorkRoot, "scratch")) &&
                    Directory.GetFiles(Path.Combine(Opt.WorkRoot, "scratch"), "*.vhdx").Length > 0) args.Add("-Reuse");
                await Scripts.RunAsync("windows", "Build-WindowsImage", args, c);
            }),
            (S("flash"), true, async (s, c) => await Scripts.RunAsync("device", "Flash-Windows", new[] { "-EspImage", files!.Esp }, c)),
            (S("boot"), false, async (s, c) =>
            {
                await Adb.RebootAsync(null, c);
                await NeedsYou(s, "Windows is on your phone",
                    "The phone restarts into the Project Silicium UEFI.\n\n" +
                    "• If a menu appears, choose \"internal storage\" (volume keys to move, power to select).\n" +
                    "• Windows sets itself up the first time: 20-40+ minutes and a restart or two. Leave it alone.\n" +
                    "• If a restart stops at the Silicium menu, choose internal storage again.\n" +
                    "• It ends on the desktop, signed in as \"User\" (password r8s; change it in Settings).\n\n" +
                    "To go back to Android later: boot TWRP (Volume Up + Power while plugged in), open this app, \"Restore Android\".",
                    "Finish", null, c);
                s.Detail = "done";
            }),
        }, ct);
    }

    void CheckPc(StepItem s)
    {
        if (!Environment.Is64BitOperatingSystem) throw new InvalidOperationException("This needs 64-bit Windows.");
        var drive = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(Opt.WorkRoot))!);
        if (drive.DriveFormat != "NTFS") throw new InvalidOperationException($"{drive.Name} is {drive.DriveFormat}; the work folder must be on an NTFS drive.");
        long need = St.Has("build") ? 20L << 30 : 80L << 30;
        long free = drive.AvailableFreeSpace;
        s.Detail = $"{free >> 30} GB free on {drive.Name}";
        if (free < need) throw new InvalidOperationException($"{drive.Name} has {free >> 30} GB free; about {need >> 30} GB is needed (backup, Windows download, the Windows image). Pick a work folder on a bigger drive.");
        Log.Info($"Work folder: {Opt.WorkRoot} ({free >> 30} GB free)");
    }

    async Task CheckSamsungDriverAsync(StepItem s, CancellationToken ct)
    {
        static bool Installed()
        {
            var d = Path.Combine(Environment.SystemDirectory, "drivers");
            return File.Exists(Path.Combine(d, "ssudmdm.sys")) || File.Exists(Path.Combine(d, "ssudbus.sys")) || File.Exists(Path.Combine(d, "ssudbus2.sys"));
        }
        if (Installed()) { s.Detail = "adb ready, Samsung USB driver installed"; return; }
        try { Process.Start(new ProcessStartInfo("https://developer.samsung.com/android-usb-driver") { UseShellExecute = true }); } catch { }
        await NeedsYou(s, "Install Samsung's USB driver",
            "Windows needs Samsung's USB driver to talk to the phone (Android, TWRP and Download mode).\n\n" +
            "1. The download page just opened in your browser (developer.samsung.com/android-usb-driver).\n" +
            "2. Download \"Samsung Android USB Driver for Windows\", run it, click through the installer.\n" +
            "3. Unplug and replug the phone.\n\nThis continues by itself once the driver is installed.",
            "I installed it", c => Task.FromResult(Installed()), ct);
        if (!Installed()) Log.Warn("Samsung's driver files weren't found; continuing anyway.");
        s.Detail = "adb ready";
    }
}

public sealed class RestoreFlow : FlowBase
{
    public RestoreFlow(Log log, IUi ui, Options opt, Manifest man) : base(log, ui, opt, man)
    {
        Add("tools", "Get adb");
        Add("twrp", "Phone in TWRP");
        Add("phone", "Check the phone and the backup");
        Add("restore", "Put Android back (partition table, then every partition)");
        Add("boot", "Start Android");
    }

    StepItem S(string k) => Steps.First(s => s.Key == k);

    public async Task RunAsync(CancellationToken ct)
    {
        Directory.CreateDirectory(Opt.WorkRoot);
        St = State.Load(Opt.WorkRoot);
        Log.SetFile(Path.Combine(Opt.WorkRoot, "logs", $"restore-{DateTime.Now:yyyyMMdd-HHmmss}.log"));
        var backup = Opt.BackupDir;

        await RunStepsAsync(new (StepItem, bool, Func<StepItem, CancellationToken, Task>)[]
        {
            (S("tools"), false, async (s, c) => await Adb.EnsureAsync(Opt.WorkRoot, c)),
            (S("twrp"), false, async (s, c) =>
            {
                var st = await Adb.StateAsync(c);
                if (st == "recovery") { if (!await Adb.IsTwrpAsync(c)) throw new InvalidOperationException("That recovery isn't TWRP."); s.Detail = "TWRP is running"; return; }
                if (st == "device") { await EnsureTwrpAsync(s, allowFlash: false, c); return; }
                await NeedsYou(s, "Start TWRP on the phone",
                    "If Windows is running on the phone: Start > Power > Restart, and when the screen goes black " +
                    "hold Volume Up + Power with the USB cable plugged in.\n\n" + TwrpKeys, null, c2 => InState(c2, "recovery"), c);
                if (!await Adb.IsTwrpAsync(c)) throw new InvalidOperationException("That recovery isn't TWRP.");
                s.Detail = "TWRP is running";
            }),
            (S("phone"), false, async (s, c) =>
            {
                await FindPhoneAsync(s, c);
                if (string.IsNullOrEmpty(backup) || !File.Exists(Path.Combine(backup, "manifest.json")))
                    throw new InvalidOperationException("Pick the Android backup to restore (a folder named android-... in the work folder's backups).");
                s.Detail += $"; backup {Path.GetFileName(backup)}";
            }),
            (S("restore"), false, async (s, c) =>
            {
                await NeedsYou(s, "Restore Android?",
                    $"This writes the backup {Path.GetFileName(backup)} back to the phone: the partition table first (Windows and its partitions are deleted), " +
                    "then every Android partition, each one checked after writing.\n\nYour IMEI partitions (EFS) are left as they are.",
                    "Restore Android", null, c);
                var args = new[] { "-BackupDir", backup! };
                var code = await Scripts.RunAsync("device", "Restore-Android", args, c, 0, 3);
                if (code == 3)
                {
                    Log.Info("Partition table restored; restarting TWRP for the second pass.");
                    await RebootTwrpAsync(s, c);
                    await Scripts.RunAsync("device", "Restore-Android", args, c);
                }
                St.Done.Clear(); St.Save(Opt.WorkRoot);
            }),
            (S("boot"), false, async (s, c) =>
            {
                await Adb.RebootAsync(null, c);
                await NeedsYou(s, "Android is back",
                    "The phone restarts into Android, as it was when you backed it up. The first start can take a few minutes.",
                    "Finish", null, c);
            }),
        }, ct);
    }
}
