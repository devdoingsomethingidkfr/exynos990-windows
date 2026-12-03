<#
  r8s-woa dual boot, runs in Windows on the phone (as Administrator; "Restart to Android.cmd"
  asks for it). Writes Android's boot and uh images (next to this script) to the phone's
  'boot' and 'uh' partitions, reads them back, and restarts into Android.

  The partitions are found by name in the GPT of the phone's UFS disk; nothing else on the
  disk is touched, and Windows has no volume on either partition.
#>
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName PresentationFramework

function Fail([string]$Msg) {
    [void][System.Windows.MessageBox]::Show($Msg, "Restart to Android", "OK", "Error")
    exit 1
}

$boot = Join-Path $PSScriptRoot "android-boot.img"
$uh = Join-Path $PSScriptRoot "android-uh.img"
if (-not (Test-Path $boot) -or -not (Test-Path $uh)) { Fail "android-boot.img / android-uh.img are missing next to this script." }

Add-Type @"
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class R8sVol {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string n, uint a, uint s, IntPtr sa, uint c, uint f, IntPtr t);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle h, uint code, IntPtr i, uint il, IntPtr o, uint ol, out uint r, IntPtr ov);
    // Lock and dismount a volume so the disk can be written under it; keep the handle open while writing.
    public static SafeFileHandle Lock(string path) {
        SafeFileHandle h = CreateFileW(path, 0xC0000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
        if (h.IsInvalid) return null;
        uint r;
        DeviceIoControl(h, 0x00090018, IntPtr.Zero, 0, IntPtr.Zero, 0, out r, IntPtr.Zero);   // FSCTL_LOCK_VOLUME
        DeviceIoControl(h, 0x00090020, IntPtr.Zero, 0, IntPtr.Zero, 0, out r, IntPtr.Zero);   // FSCTL_DISMOUNT_VOLUME
        return h;
    }
    public static int Diff(byte[] a, byte[] b, int n) {
        for (int i = 0; i < n; i++) if (a[i] != b[i]) return i;
        return -1;
    }
}
"@

function Open-Disk([int]$N, [string]$Access) {
    return New-Object IO.FileStream("\\.\PhysicalDrive$N", [IO.FileMode]::Open, [IO.FileAccess]$Access, [IO.FileShare]::ReadWrite, 4096, [IO.FileOptions]::WriteThrough)
}
function Read-At($Fs, [int64]$Off, [int]$Len) {
    $b = New-Object byte[] $Len
    [void]$Fs.Seek($Off, "Begin")
    $n = 0
    while ($n -lt $Len) { $r = $Fs.Read($b, $n, $Len - $n); if ($r -le 0) { throw "short read" }; $n += $r }
    return ,$b
}

# Find the disk whose GPT has 'boot', 'uh' and 'win'.
$target = $null
foreach ($d in Get-Disk | Where-Object PartitionStyle -eq "GPT") {
    $ss = [int]$d.LogicalSectorSize
    try {
        $fs = Open-Disk $d.Number "Read"
        try {
            $hdr = Read-At $fs $ss $ss
            if ([Text.Encoding]::ASCII.GetString($hdr, 0, 8) -ne "EFI PART") { continue }
            $entLba = [BitConverter]::ToUInt64($hdr, 72); $count = [BitConverter]::ToUInt32($hdr, 80); $esz = [BitConverter]::ToUInt32($hdr, 84)
            $ents = Read-At $fs ([int64]$entLba * $ss) ([int]([math]::Ceiling($count * $esz / $ss) * $ss))
            $parts = @{}
            for ($i = 0; $i -lt $count; $i++) {
                $o = $i * $esz
                $first = [BitConverter]::ToUInt64($ents, $o + 32); $last = [BitConverter]::ToUInt64($ents, $o + 40)
                if ($first -eq 0 -and $last -eq 0) { continue }
                $name = [Text.Encoding]::Unicode.GetString($ents, $o + 56, 72).TrimEnd([char]0)
                $parts[$name] = [pscustomobject]@{ First = [int64]$first; Last = [int64]$last }
            }
            if ($parts.ContainsKey("boot") -and $parts.ContainsKey("uh") -and $parts.ContainsKey("win")) {
                $target = [pscustomobject]@{ Number = $d.Number; Ss = $ss; Parts = $parts }
                break
            }
        } finally { $fs.Dispose() }
    } catch { continue }
}
if (-not $target) { Fail "Couldn't find the phone's disk (a GPT with boot, uh and win partitions)." }

function Write-Part([string]$Name, [string]$Image) {
    $p = $target.Parts[$Name]
    $ss = $target.Ss
    $data = [IO.File]::ReadAllBytes($Image)
    $len = [int]([math]::Ceiling($data.Length / $ss) * $ss)
    if ($len -gt ($p.Last - $p.First + 1) * $ss) { throw "$Image is bigger than the $Name partition." }
    $buf = New-Object byte[] $len
    [Array]::Copy($data, $buf, $data.Length)
    if ($len -gt $data.Length) {
        # keep whatever follows the image in its last sector
        $fs = Open-Disk $target.Number "Read"
        try { $tail = Read-At $fs ($p.First * $ss + $len - $ss) $ss } finally { $fs.Dispose() }
        [Array]::Copy($tail, $data.Length % $ss, $buf, $data.Length, $len - $data.Length)
    }
    # Windows sees the partition as a (hidden, RAW) volume: lock and dismount it, or the write is refused.
    $locks = @()
    foreach ($q in Get-Partition -DiskNumber $target.Number -ErrorAction SilentlyContinue) {
        if ([int64]$q.Offset -ne $p.First * $ss) { continue }
        foreach ($ap in @($q.AccessPaths) | Where-Object { $_ -like "\\?\Volume*" }) {
            $h = [R8sVol]::Lock($ap.TrimEnd("\"))
            if ($h) { $locks += $h }
        }
    }
    $fs = Open-Disk $target.Number "ReadWrite"
    try {
        [void]$fs.Seek($p.First * $ss, "Begin")
        $fs.Write($buf, 0, $len)
        $fs.Flush($true)
        $back = Read-At $fs ($p.First * $ss) $len
    } catch {
        throw "$Name : $($_.Exception.Message)"
    } finally { $fs.Dispose(); foreach ($h in $locks) { $h.Dispose() } }
    $at = [R8sVol]::Diff($back, $data, $data.Length)
    if ($at -ge 0) { throw "$Name didn't verify at byte $at." }
}

$answer = [System.Windows.MessageBox]::Show("Restart the phone into Android now?`n`nSave your work first: Windows restarts right away.", "Restart to Android", "YesNo", "Question")
if ($answer -ne "Yes") { exit 0 }
try {
    Write-Part "uh" $uh
    Write-Part "boot" $boot
} catch {
    Fail ("Writing Android's partitions failed: $($_.Exception.Message)`n`nNothing is restarted. If boot was half written, " +
          "the phone may not start Windows either: then boot TWRP (Volume Up + Power) and run Switch-Os.ps1 on the PC.")
}
Restart-Computer -Force
