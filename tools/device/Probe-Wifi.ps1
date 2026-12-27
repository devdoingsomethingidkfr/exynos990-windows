<#
.SYNOPSIS
  Arm the Wi-Fi hardware probe (R8sProbe.efi) for the next boot. Phone in TWRP.

.DESCRIPTION
  Puts R8sProbe.efi on the phone's esp (if it isn't there yet) and writes \r8s-probe.cfg
  with the mode; the next time the phone starts the UEFI Shell from the esp, startup.nsh
  runs the probe before Windows. The probe deletes the cfg first, so it runs once.

    -Mode acpm   (default) read only: the ACPM co-processor's IPC channels and the Wi-Fi
                 supply's PMIC registers, read through ACPM. Nothing is switched on.
    -Mode gputest  once: the GPU's power domain on, its clock set through ACPM, the
                 Mali-G77's ID registers logged. Windows then boots with the GPU on.
    -Mode shubtest  once: the sensor hub (gyro, accelerometer...): power, SPI, its ROM, its patch (docs/sensors.md).
    -Mode camtest  once: power each camera, give it its clock, read its ID over I2C (logged).
                 -CamOpts 0..3 (one camera), nomclk, vset, slow, keep, scan, frame (frame: pictures from the main camera to \r8s-cam0.raw and the front to \r8s-cam1.raw; 0,frame / 1,frame: one of them) (docs/camera.md).
    -Mode boot -Gpu  the normal every-boot mode plus the GPU power-on (needed by r8sgpu.sys).
    -Mode boot -Mic  also the microphone path's power and clocks (VTS) for r8saudio's microphone.
    -Mode boot -Cam  also the cameras' power (domain, rails; sensors held in reset) for r8scam.sys.
    -Mode boot -Perf -PerfMax  the big cores faster still: A76 2106, M5 1898 MHz (watch the heat; S:\gpuv.cmd T)
    -Mode boot -Perf  faster clocks every boot: memory 2028 MHz, A55 1456, A76 1794, GPU 572 (-PerfM5: M5 cores 1586 too)
    -Mode boot -GpuMhz 702  ask the power controller (ACPM) for that GPU clock at every boot (572, 702, 800 ...)
    -Mode boot -NoGpu  rescue: the GPU switched off at boot, so Windows doesn't load r8sgpu
                 (the bootloader leaves the GPU on: without this Windows always finds it).
    -GpuOpts a,b     GPU power-on variants, e.g. -GpuOpts low,bus : low (156 MHz), mid (572 MHz),
                 nodvfs (no ACPM), noprep (PMU only), bus (bus muxes), gates (clock gates forced
                 on), s2mpu / s2mpuw (grant RAM to the GPU's S2MPUs). Works with -Mode gputest too.
    -Mode wifi   also switches the Wi-Fi chip's 0.95 V supply on (through ACPM), raises
                 WLAN_EN, brings up PCIe channel 0 and reads the chip's PCI IDs.

  Then: reboot (this script does it with -Reboot), let the phone go on into Windows (or
  hang: hold Volume Down + Power), boot TWRP again and run .\Pull-Logs.ps1: the result is
  r8s-probe.txt.

  The esp must have a startup.nsh that runs the probe (Flash-Windows.ps1 writes one since
  this was added; this script adds the lines to an older one).
#>
param(
    [ValidateSet("acpm", "wifi", "boot", "usbtest", "sndtest", "gputest", "camtest", "dputest", "shubtest")][string]$Mode = "acpm",
    [switch]$Gpu,       # with -Mode boot: also power the GPU on every boot (for r8sgpu.sys)
    [switch]$NoGpu,     # with -Mode boot: switch the GPU off so Windows doesn't load r8sgpu (rescue)
    [switch]$Perf,      # with -Mode boot: memory 2028 MHz, A55 1456, A76 1794, GPU 572 every boot (Jesvi-iOS's values, docs/gpu.md)
    [switch]$PerfM5,    # with -Perf: also the M5 big cores at 1586 MHz (asked last)
    [switch]$Mic,       # with -Mode boot: power the microphone path (VTS domain, clocks, pins) every boot (for r8saudio's mic)
    [switch]$Cam,       # with -Mode boot: power the cameras' domain and rails every boot (for r8scam.sys)
    [switch]$NoLog,     # with -Mode boot: hide the log device so r8slog.sys does not load (rescue when it stops Windows)
    [switch]$PerfMax,   # with -Perf: Jesvi-iOS's frame clocks for the big cores, A76 2106 and M5 1898 MHz
    [ValidateRange(0, 900)][int]$GpuMhz = 0,  # with -Mode boot: ask ACPM for this GPU clock every boot (0: leave the bootloader's 260 MHz)
    [ValidateSet("0", "1", "2", "3", "nomclk", "vset", "slow", "keep", "scan", "frame")][string[]]$CamOpts = @(),  # camtest variants (docs/camera.md)
    [ValidateSet("low", "mid", "nodvfs", "noprep", "bus", "gates", "s2mpu", "s2mpuw")][string[]]$GpuOpts = @(),  # GPU power-on variants (docs/gpu.md)
    [ValidateRange(1, 4)][int]$ShubStep = 4,  # with -Mode shubtest: 1 look, 2 + power and SPI, 3 + ROM sync and version, 4 + the patch
    [switch]$Off,       # remove the cfg (stops "boot" mode)
    [string]$Probe = "",
    [switch]$Reboot
)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$null = Get-PartitionNode "esp"

if (-not $Probe) {
    $dev = $script:Device
    foreach ($c in "$script:DefaultDataDir\Mu-$dev-RELEASE\R8sProbe.efi", "$script:DefaultDataDir\out\R8sProbe.efi") {
        if (Test-Path $c) { $Probe = $c; break }
    }
}

$hook = @'
for %m in fs0 fs1 fs2 fs3 fs4
  if exist %m:\r8s-probe.cfg then
    if exist %m:\EFI\r8s\R8sProbe.efi then
      echo "Wi-Fi probe (saved to %m:\r8s-probe.txt) ..."
      %m:\EFI\r8s\R8sProbe.efi
    endif
  endif
endfor
'@

Invoke-PhoneShell "mkdir -p /tmp/esp; umount /tmp/esp 2>/dev/null; mount -t vfat /dev/block/by-name/esp /tmp/esp" | Out-Null
if ($Off) {
    Invoke-PhoneShell "rm -f /tmp/esp/r8s-probe.cfg; sync; umount /tmp/esp" | Out-Null
    Write-Host "Probe off: it no longer runs at boot." -ForegroundColor Green
    if ($Reboot) { Invoke-Adb reboot | Out-Null }
    return
}
try {
    $has = Invoke-PhoneShell "[ -f /tmp/esp/EFI/r8s/R8sProbe.efi ] && echo yes || echo no"
    if ($Probe) {
        Write-Host "Copying $Probe to the esp"
        Invoke-PhoneShell "mkdir -p /tmp/esp/EFI/r8s" | Out-Null
        Invoke-Adb push $Probe /tmp/esp/EFI/r8s/R8sProbe.efi | Out-Null
    } elseif ($has -ne "yes") {
        throw "R8sProbe.efi is neither on the esp nor in $script:DefaultDataDir\Mu-$($script:Device)-RELEASE. It comes with the UEFI build (v0.3.0 and later); pass -Probe."
    }

    $nshLocal = Join-Path $env:TEMP "r8s-startup.nsh"
    $r = Invoke-AdbRaw @("pull", "/tmp/esp/startup.nsh", $nshLocal)
    if ($r.Code -ne 0) { throw "The esp has no startup.nsh (Flash-Windows.ps1 writes it)." }
    $nsh = [IO.File]::ReadAllText($nshLocal)
    if ($nsh -notmatch "R8sProbe") {
        Write-Host "Adding the probe to startup.nsh"
        $lines = $nsh -split "`r?`n"
        $at = [Array]::IndexOf($lines, ($lines | Where-Object { $_ -match '^echo "=== ' } | Select-Object -First 1))
        if ($at -lt 0) { $at = 0 }
        $new = @($lines[0..$at]) + ($hook -split "`r?`n") + @($lines[($at + 1)..($lines.Count - 1)])
        [IO.File]::WriteAllText($nshLocal, (($new -join "`r`n").TrimEnd() + "`r`n"), [Text.Encoding]::ASCII)
        Invoke-Adb push $nshLocal /tmp/esp/startup.nsh | Out-Null
    }
    if ($Mode -eq "boot") {
        # Faster boot: no 2 s pause after saving the Windows log, no probe banner.
        $nsh = [IO.File]::ReadAllText($nshLocal)
        $fast = (($nsh -split "`r?`n") | Where-Object { $_ -notmatch '^\s*stall 2000000' -and $_ -notmatch 'echo "Wi-Fi probe' }) -join "`r`n"
        if ($fast.TrimEnd() -ne $nsh.TrimEnd()) {
            [IO.File]::WriteAllText($nshLocal, ($fast.TrimEnd() + "`r`n"), [Text.Encoding]::ASCII)
            Invoke-Adb push $nshLocal /tmp/esp/startup.nsh | Out-Null
            Write-Host "startup.nsh: removed the 2 s pause"
        }
        # The UEFI Shell without its 5 s "press ESC" countdown (built with PcdShellDefaultDelay 0).
        $shell = "$script:DefaultDataDir\Mu-$($script:Device)-RELEASE\Shell.efi"
        if (Test-Path $shell) {
            Invoke-Adb push $shell /tmp/esp/EFI/Boot/bootaa64.efi | Out-Null
            Write-Host "UEFI Shell updated (no 5 s countdown)"
        }
    }
    Remove-Item $nshLocal -ErrorAction SilentlyContinue

    $cfgLocal = Join-Path $env:TEMP "r8s-probe.cfg"
    $text = if ($Mode -eq "boot") { if ($NoGpu) { "wifi boot nogpu" } elseif ($Gpu -or $GpuOpts) { "wifi boot gpu" } else { "wifi boot" } } else { $Mode }
    foreach ($o in $GpuOpts) { $text += " gpu$o" }
    if ($GpuMhz -gt 0 -and -not $NoGpu) { $text += " gpuclk=$GpuMhz" }
    if ($NoLog -and $Mode -eq "boot") { $text += " nolog" }
    if ($Cam -and $Mode -eq "boot") { $text += " campower" }
    if ($Mic -and $Mode -eq "boot") { $text += " micpower" }
    if ($Perf -and $Mode -eq "boot") { $text += $(if ($PerfMax) { " perfmax" } elseif ($PerfM5) { " perfm5" } else { " perf" }) }
    foreach ($o in $CamOpts) { $text += " cam$o" }
    if ($Mode -eq "shubtest" -and $ShubStep -lt 4) { $text += " shub$ShubStep" }
    [IO.File]::WriteAllText($cfgLocal, $text, [Text.Encoding]::ASCII)
    Invoke-Adb push $cfgLocal /tmp/esp/r8s-probe.cfg | Out-Null
    Remove-Item $cfgLocal
    # The chip's own firmware (Pull-WifiFw.ps1): the probe hands its first 512 KB (SBL) to the boot ROM.
    $fw = Get-ChildItem (Join-Path $script:DefaultDataDir "wifi-fw") -Filter "*amss*.bin" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($fw) {
        Write-Host "Copying $($fw.Name) to the esp (\EFI\r8s\amss.bin)"
        Invoke-PhoneShell "mkdir -p /tmp/esp/EFI/r8s" | Out-Null
        Invoke-Adb push $fw.FullName /tmp/esp/EFI/r8s/amss.bin | Out-Null
    } else {
        Write-Host "No <work folder>\wifi-fw\*amss*.bin (run Pull-WifiFw.ps1): the probe skips the firmware step." -ForegroundColor Yellow
    }
    $wfw = Join-Path $script:DefaultDataDir "wifi-driver\wlanfw20.mbn"     # Qualcomm's Windows build, for comparison
    if (Test-Path $wfw) {
        Write-Host "Copying wlanfw20.mbn to the esp (\EFI\r8s\wlanfw.bin)"
        Invoke-Adb push $wfw /tmp/esp/EFI/r8s/wlanfw.bin | Out-Null
    }
    if ($Mode -eq "shubtest") {
        # The sensor hub's RAM patch (Samsung's bbd_patch_file_r8.h as binary; Broadcom's, kept out of the repository)
        $shub = Join-Path $script:DefaultDataDir "fw-sensors\bcm_sensorhub_a1.bin"
        if (Test-Path $shub) {
            Write-Host "Copying the sensor hub's patch to the esp (\r8s-shub.bin)"
            Invoke-Adb push $shub /tmp/esp/r8s-shub.bin | Out-Null
        } else {
            Write-Host "No <work folder>\fw-sensors\bcm_sensorhub_a1.bin: the hub test stops before the patch." -ForegroundColor Yellow
        }
    }
    Invoke-PhoneShell "rm -f /tmp/esp/r8s-probe.txt" | Out-Null
    Write-Host (Invoke-PhoneShell "ls -l /tmp/esp/r8s-probe.cfg /tmp/esp/EFI/r8s/ 2>&1")
} finally {
    Invoke-PhoneShell "sync; umount /tmp/esp" | Out-Null
}

Write-Host "`nProbe armed (mode $Mode). It runs on the next start of the phone's UEFI Shell, before Windows." -ForegroundColor Green
if ($Mode -eq "wifi") {
    Write-Host "If the phone hangs at the probe: hold Volume Down + Power to restart; the probe won't run twice."
}
if ($Mode -eq "boot") {
    Write-Host "Boot mode: the Wi-Fi bring-up runs on EVERY boot until you run .\Probe-Wifi.ps1 -Off from TWRP."
}
Write-Host "Afterwards: boot TWRP, run .\Pull-Logs.ps1 and look at r8s-probe.txt."
if ($Reboot) { Invoke-Adb reboot | Out-Null }
