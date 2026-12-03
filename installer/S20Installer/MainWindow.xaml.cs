using System.Diagnostics;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using Microsoft.Win32;
using S20Installer.Core;

namespace S20Installer;

public partial class MainWindow : Window, IUi
{
    readonly Log _log = new();
    Manifest _manifest = Manifest.Embedded();
    CancellationTokenSource? _cts;
    TaskCompletionSource? _promptTcs;
    ProgressBar? _activeProgress;

    public sealed record BackupChoice(string Path, string Label);

    public MainWindow()
    {
        InitializeComponent();
        _log.Line += AppendLog;
        VersionText.Text = $"v{typeof(MainWindow).Assembly.GetName().Version?.ToString(3)}  ·  github.com/{_manifest.Repo}";
        DeviceList.ItemsSource = _manifest.Devices;
        WorkRootBox.Text = DefaultWorkRoot();
        Nav.SelectedIndex = 0;
        InstallSteps.ItemsSource = new InstallFlow(_log, this, new Options(), _manifest).Steps;
        RestoreSteps.ItemsSource = new RestoreFlow(_log, this, new Options(), _manifest).Steps;
        Loaded += async (_, _) =>
        {
            _manifest = await Manifest.LoadAsync(_log);
            DeviceList.ItemsSource = _manifest.Devices;
            RefreshBackups();
            if (!Directory.Exists(Scripts.Root)) _log.Error($"The scripts folder is missing ({Scripts.Root}). Unzip the whole download, not just the .exe.");
        };
    }

    /// <summary>A "woa" folder on the fixed NTFS drive with the most free space (not C: if another will do).</summary>
    static string DefaultWorkRoot()
    {
        var drives = DriveInfo.GetDrives()
            .Where(d => d.IsReady && d.DriveType == DriveType.Fixed && d.DriveFormat == "NTFS")
            .OrderByDescending(d => d.AvailableFreeSpace).ToList();
        var pick = drives.FirstOrDefault(d => !d.Name.StartsWith("C", StringComparison.OrdinalIgnoreCase) && d.AvailableFreeSpace > (80L << 30))
                   ?? drives.FirstOrDefault();
        return Path.Combine(pick?.Name ?? "C:\\", "woa");
    }

    // ---------------------------------------------------------------- log, progress, prompts

    void AppendLog(string line) => Dispatcher.BeginInvoke(() =>
    {
        LogBox.AppendText(line + Environment.NewLine);
        if (LogBox.Text.Length > 400000) LogBox.Text = LogBox.Text[^200000..];
        LogBox.ScrollToEnd();
    });

    public void Progress(double? fraction) => Dispatcher.BeginInvoke(() =>
    {
        if (_activeProgress == null) return;
        _activeProgress.IsIndeterminate = fraction == null;
        if (fraction != null) _activeProgress.Value = Math.Clamp(fraction.Value, 0, 1) * 100;
    });

    public async Task PromptAsync(string title, string body, string? button, Func<CancellationToken, Task<bool>>? until, CancellationToken ct)
    {
        var tcs = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        await Dispatcher.InvokeAsync(() =>
        {
            _promptTcs = tcs;
            PromptTitle.Text = "✋  " + title;
            PromptBody.Text = body;
            PromptButton.Visibility = button == null ? Visibility.Collapsed : Visibility.Visible;
            PromptButton.Content = button ?? "";
            PromptWaiting.Visibility = until != null ? Visibility.Visible : Visibility.Collapsed;
            PromptPanel.Visibility = Visibility.Visible;
            Activate();
        });
        using var pollCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        if (until != null)
        {
            _ = Task.Run(async () =>
            {
                while (!pollCts.IsCancellationRequested)
                {
                    try { if (await until(pollCts.Token)) { tcs.TrySetResult(); return; } } catch { }
                    try { await Task.Delay(2000, pollCts.Token); } catch { return; }
                }
            });
        }
        using (ct.Register(() => tcs.TrySetCanceled()))
        {
            try { await tcs.Task; }
            finally
            {
                pollCts.Cancel();
                await Dispatcher.InvokeAsync(() => { PromptPanel.Visibility = Visibility.Collapsed; _promptTcs = null; });
            }
        }
    }

    void PromptButton_Click(object sender, RoutedEventArgs e) => _promptTcs?.TrySetResult();

    // ---------------------------------------------------------------- navigation

    void Nav_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        var tag = (Nav.SelectedItem as ListBoxItem)?.Tag as string ?? "Home";
        PageHome.Visibility = tag == "Home" ? Visibility.Visible : Visibility.Collapsed;
        PageGuide.Visibility = tag == "Guide" ? Visibility.Visible : Visibility.Collapsed;
        PageInstall.Visibility = tag == "Install" ? Visibility.Visible : Visibility.Collapsed;
        PageRestore.Visibility = tag == "Restore" ? Visibility.Visible : Visibility.Collapsed;
        PageTools.Visibility = tag == "Tools" ? Visibility.Visible : Visibility.Collapsed;
        if (tag == "Restore") RefreshBackups();
    }

    void GoGuide_Click(object s, RoutedEventArgs e) => Nav.SelectedIndex = 1;
    void GoInstall_Click(object s, RoutedEventArgs e) => Nav.SelectedIndex = 2;

    // ---------------------------------------------------------------- pickers

    void BrowseWork_Click(object s, RoutedEventArgs e)
    {
        var d = new OpenFolderDialog { Title = "Work folder (downloads, backups, the Windows image: ~80 GB)" };
        if (d.ShowDialog(this) == true) WorkRootBox.Text = d.FolderName;
    }

    void BrowseIso_Click(object s, RoutedEventArgs e)
    {
        var d = new OpenFileDialog { Filter = "Windows 11 ARM64 ISO (*.iso)|*.iso", Title = "Windows 11 22H2/23H2 ARM64 ISO (24H2 and newer don't boot)" };
        if (d.ShowDialog(this) == true) IsoBox.Text = d.FileName;
    }

    void BrowseTwrp_Click(object s, RoutedEventArgs e)
    {
        var d = new OpenFileDialog { Filter = "Odin package (*.tar;*.tar.md5)|*.tar;*.tar.md5|All files|*.*", Title = "TWRP for your phone (Odin .tar)" };
        if (d.ShowDialog(this) == true) TwrpBox.Text = d.FileName;
    }

    Options CurrentOptions() => new()
    {
        WorkRoot = WorkRootBox.Text.Trim(),
        Iso = string.IsNullOrWhiteSpace(IsoBox.Text) ? null : IsoBox.Text.Trim(),
        TwrpFile = string.IsNullOrWhiteSpace(TwrpBox.Text) ? null : TwrpBox.Text.Trim(),
        TwrpInstalled = TwrpInstalledBox.IsChecked == true,
        BackupDir = (BackupBox.SelectedItem as BackupChoice)?.Path,
    };

    // ---------------------------------------------------------------- running

    void SetRunning(bool running, ProgressBar? bar)
    {
        InstallStart.IsEnabled = RestoreStart.IsEnabled = !running;
        InstallStop.IsEnabled = RestoreStop.IsEnabled = running;
        WorkRootBox.IsEnabled = !running;
        _activeProgress = bar;
        if (bar != null) { bar.IsIndeterminate = false; bar.Value = 0; }
    }

    async Task RunFlow(Func<CancellationToken, Task> body, ProgressBar bar, string what)
    {
        if (string.IsNullOrWhiteSpace(WorkRootBox.Text)) { MessageBox.Show(this, "Choose a work folder first."); return; }
        _cts = new CancellationTokenSource();
        SetRunning(true, bar);
        try
        {
            await body(_cts.Token);
            _log.Info($"{what}: finished.");
        }
        catch (OperationCanceledException) { _log.Warn($"{what}: stopped."); }
        catch (Exception ex)
        {
            _log.Error($"{what} stopped: {ex.Message}");
            MessageBox.Show(this, ex.Message + "\n\nFix that and press Start again: the app continues where it stopped.\nThe log: " + (_log.FilePath ?? "(below)"),
                            what + " stopped", MessageBoxButton.OK, MessageBoxImage.Warning);
        }
        finally { SetRunning(false, null); _cts.Dispose(); _cts = null; }
    }

    async void InstallStart_Click(object s, RoutedEventArgs e)
    {
        if (!ConfirmWorkFolder()) return;
        var flow = new InstallFlow(_log, this, CurrentOptions(), _manifest);
        InstallSteps.ItemsSource = flow.Steps;
        await RunFlow(flow.RunAsync, InstallProgress, "Install");
    }

    async void RestoreStart_Click(object s, RoutedEventArgs e)
    {
        if (BackupBox.SelectedItem == null)
        {
            MessageBox.Show(this, "No Android backup found in the work folder's backups folder. Check the work folder on the Install page.");
            return;
        }
        var flow = new RestoreFlow(_log, this, CurrentOptions(), _manifest);
        RestoreSteps.ItemsSource = flow.Steps;
        await RunFlow(flow.RunAsync, RestoreProgress, "Restore");
    }

    /// <summary>Say which drive the ~80 GB go to before anything is written there.</summary>
    bool ConfirmWorkFolder()
    {
        var root = WorkRootBox.Text.Trim();
        if (root.Length == 0) return false;
        DriveInfo d;
        try { d = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(root))!); } catch { return true; }
        if (!d.IsReady) { MessageBox.Show(this, $"Drive {d.Name} isn't ready. Pick another work folder."); return false; }
        var label = string.IsNullOrEmpty(d.VolumeLabel) ? "no label" : d.VolumeLabel;
        return MessageBox.Show(this,
            $"The app will put its downloads, your phone's backup and the Windows image (about 80 GB) in:\n\n{root}\n\n" +
            $"Drive {d.Name} ({label}, {d.DriveFormat}), {d.AvailableFreeSpace >> 30} GB free of {d.TotalSize >> 30} GB.\n\n" +
            "It only creates files in that folder. Use a healthy internal drive: a failing or loosely connected disk can drop out " +
            "during the long writes. Continue with this folder?",
            "Work folder", MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes;
    }

    void Stop_Click(object s, RoutedEventArgs e)
    {
        if (MessageBox.Show(this, "Stop now? A step that is writing to the phone is cut off; press Start again to redo it.", "Stop",
                            MessageBoxButton.YesNo, MessageBoxImage.Question) == MessageBoxResult.Yes)
            _cts?.Cancel();
    }

    void RefreshBackups_Click(object s, RoutedEventArgs e) => RefreshBackups();

    void RefreshBackups()
    {
        var dir = Path.Combine(WorkRootBox.Text.Trim(), "backups");
        var list = new List<BackupChoice>();
        if (Directory.Exists(dir))
        {
            foreach (var d in Directory.GetDirectories(dir, "android-*").OrderByDescending(x => x))
            {
                var m = Path.Combine(d, "manifest.json");
                if (!File.Exists(m)) continue;
                string label = Path.GetFileName(d);
                try
                {
                    using var doc = JsonDocument.Parse(File.ReadAllText(m));
                    var r = doc.RootElement;
                    string P(string n) => r.TryGetProperty(n, out var v) ? v.ToString() : "?";
                    label = $"{Path.GetFileName(d)}  ·  made {P("Created")}  ·  bootloader {P("Bootloader")}";
                }
                catch { }
                list.Add(new BackupChoice(d, label));
            }
        }
        BackupBox.ItemsSource = list;
        if (list.Count > 0) BackupBox.SelectedIndex = 0;
    }

    // ---------------------------------------------------------------- tools

    async Task<Adb?> ToolAdb()
    {
        var adb = new Adb(_log);
        try { await adb.EnsureAsync(WorkRootBox.Text.Trim(), CancellationToken.None); return adb; }
        catch (Exception ex) { _log.Error(ex.Message); return null; }
    }

    async void RebootSystem_Click(object s, RoutedEventArgs e) { var a = await ToolAdb(); if (a != null) await a.RebootAsync(null, default); }
    async void RebootRecovery_Click(object s, RoutedEventArgs e) { var a = await ToolAdb(); if (a != null) await a.RebootAsync("recovery", default); }
    async void RebootDownload_Click(object s, RoutedEventArgs e) { var a = await ToolAdb(); if (a != null) await a.RebootAsync("download", default); }

    async void AdbDevices_Click(object s, RoutedEventArgs e)
    {
        var a = await ToolAdb();
        if (a == null) return;
        var r = await a.RunAsync(default, "devices", "-l");
        _log.Info(r.Out);
        _log.Info("Download mode: " + (OdinDevice.FindPort() ?? "not connected"));
    }

    async void PullLogs_Click(object s, RoutedEventArgs e) => await ToolScript("Pull-Logs");
    async void PushDrivers_Click(object s, RoutedEventArgs e) => await ToolScript("Push-Drivers");
    async void ProbeAcpm_Click(object s, RoutedEventArgs e) => await ToolScript("Probe-Wifi", "-Mode", "acpm", "-Reboot");
    async void ProbeWifi_Click(object s, RoutedEventArgs e) => await ToolScript("Probe-Wifi", "-Mode", "wifi", "-Reboot");

    async Task ToolScript(string name, params string[] args)
    {
        var a = await ToolAdb();
        if (a == null) return;
        try { await new Scripts(_log, WorkRootBox.Text.Trim(), a).RunAsync("device", name, args, default); }
        catch (Exception ex) { _log.Error(ex.Message); }
    }

    void OpenWork_Click(object s, RoutedEventArgs e) => OpenFolder(WorkRootBox.Text.Trim());
    void OpenLogs_Click(object s, RoutedEventArgs e) => OpenFolder(Path.Combine(WorkRootBox.Text.Trim(), "logs"));

    void OpenFolder(string p)
    {
        Directory.CreateDirectory(p);
        Process.Start(new ProcessStartInfo("explorer.exe", $"\"{p}\"") { UseShellExecute = true });
    }

    void ResetState_Click(object s, RoutedEventArgs e)
    {
        if (MessageBox.Show(this, "Forget which install steps are done? Backups and downloads stay.", "Start over",
                            MessageBoxButton.YesNo) != MessageBoxResult.Yes) return;
        var st = State.Load(WorkRootBox.Text.Trim());
        st.Done.Clear();
        st.Device = null;
        st.Save(WorkRootBox.Text.Trim());
        _log.Info("Progress forgotten.");
    }
}
