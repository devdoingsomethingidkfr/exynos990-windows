<#
.SYNOPSIS
  Point the r8s drivers' registry entries (ControlSet001\Services\<name>\ImagePath) at DriverStore folders that were
  installed completely, after a driver install that crashed half-way left them naming folders it never finished
  (2026-12-27: the boot manager refused r8sufs.sys in the crashed install's folder). Phone in TWRP; PowerShell as
  Administrator (reg load). The SYSTEM hive is copied off, kept in D:\woa\backup\, edited with reg.exe, written back.
  -DryRun: copy and show the entries, change nothing.
#>
param(
    [hashtable]$Target = @{
        r8sufs   = "r8sufs.inf_arm64_cf9082e002db4287"
        r8saudio = "r8saudio.inf_arm64_5012d6c3a2630a1e"
        r8sbatt  = "r8sbatt.inf_arm64_470506b9c9f159ca"
        r8scam   = "r8scam.inf_arm64_7bcacb10adf18607"
        r8sgpu   = "r8sgpu.inf_arm64_7031cbd6e46f181e"
        r8skeys  = "r8skeys.inf_arm64_83c467724dff7dd9"
        r8stouch = "r8stouch.inf_arm64_57f421e67fd21681"
    },
    [switch]$DryRun
)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw "reg load needs PowerShell run as Administrator" }

$root = $(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })
$work = Join-Path $root "scratch\hive"
$back = Join-Path $root ("backup\hive-" + (Get-Date -Format "yyyyMMdd-HHmmss"))
New-Item -ItemType Directory -Force -Path $work, $back | Out-Null
Get-ChildItem $work -ErrorAction SilentlyContinue | Remove-Item -Force -Recurse
$cfg = "/tmp/w/Windows/System32/config"
$repo = "/tmp/w/Windows/System32/DriverStore/FileRepository"

# ntfsfix (as Fix-Ufs.ps1) so ntfs-3g can write; then the hive and its logs off the phone
if (-not $DryRun) {
    Invoke-Adb push (Join-Path $PSScriptRoot "bin\ntfsfix") /tmp/r8s-ntfsfix | Out-Null
    $fix = Invoke-PhoneShell "umount /tmp/w 2>/dev/null; chmod 755 /tmp/r8s-ntfsfix; /tmp/r8s-ntfsfix /dev/block/by-name/win 2>&1; echo exit=`$?"
    if ($fix -notmatch 'exit=0') { throw "ntfsfix failed: nothing done`n$fix" }
}
$opt = $(if ($DryRun) { "ro" } else { "rw" })
$m = Invoke-PhoneShell ("umount /tmp/w 2>/dev/null; mkdir -p /tmp/w; /system/bin/mount.ntfs -o $opt /dev/block/by-name/win /tmp/w 2>&1; grep ' /tmp/w ' /proc/mounts")
if ($m -notmatch '/tmp/w') { throw "could not mount the Windows partition: $m" }
if (-not $DryRun -and $m -match ' ro,') { throw "opened read-only: nothing changed`n$m" }

$loaded = $false
try {
    # every target folder must be there with its .sys
    foreach ($k in $Target.Keys) {
        $ok = Invoke-PhoneShell "[ -s '$repo/$($Target[$k])/$k.sys' ] && echo yes || echo no"
        if ($ok.Trim() -ne "yes") { throw "$($Target[$k])\$k.sys is not on the phone: nothing changed" }
    }
    foreach ($f in @("SYSTEM", "SYSTEM.LOG1", "SYSTEM.LOG2")) {
        $r = Invoke-AdbRaw @("pull", "$cfg/$f", (Join-Path $work $f))
        if ($r.Code -ne 0) { throw "could not copy $f off the phone: $($r.Err)" }
        Copy-Item (Join-Path $work $f) $back
    }
    Write-Host "SYSTEM hive copied (backup: $back)"

    # reg load replays the hive's logs into it on the PC
    & reg load HKLM\R8SOFF (Join-Path $work "SYSTEM") | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg load failed" }
    $loaded = $true
    foreach ($k in $Target.Keys) {
        $key = "HKLM\R8SOFF\ControlSet001\Services\$k"
        $old = (& reg query $key /v ImagePath 2>$null | Select-String "ImagePath") -replace '^\s*ImagePath\s+REG_\w+\s+', ''
        $new = $(if ($k -eq "r8sufs") { "System32\DriverStore\FileRepository\$($Target[$k])\$k.sys" }
                 else { "\SystemRoot\System32\DriverStore\FileRepository\$($Target[$k])\$k.sys" })
        Write-Host ("   {0,-9} {1}`n             -> {2}" -f $k, $old, $new)
        if (-not $DryRun) {
            & reg add $key /v ImagePath /t REG_EXPAND_SZ /d $new /f | Out-Null
            if ($LASTEXITCODE -ne 0) { throw "reg add failed for $k" }
        }
    }
} finally {
    if ($loaded) {
        [gc]::Collect(); Start-Sleep -Milliseconds 500
        & reg unload HKLM\R8SOFF | Out-Null
        if ($LASTEXITCODE -ne 0) { Write-Warning "reg unload failed: do not push; tell Claude" }
    }
    if ($DryRun) { Invoke-PhoneShell "umount /tmp/w 2>/dev/null; true" | Out-Null }
}
if ($DryRun) { Write-Host "`n(dry run: nothing changed)"; return }

try {
    # the edited hive back; its logs replaced by the PC's (the hive is clean now, they are not replayed)
    foreach ($f in @("SYSTEM", "SYSTEM.LOG1", "SYSTEM.LOG2")) {
        $p = Join-Path $work $f
        if (-not (Test-Path $p)) { continue }
        $r = Invoke-AdbRaw @("push", $p, "$cfg/$f")
        if ($r.Code -ne 0) { throw "could not write $f back: $($r.Err) (the backup is in $back)" }
    }
    Invoke-PhoneShell "sync" | Out-Null
    $local = (Get-FileHash (Join-Path $work "SYSTEM") -Algorithm MD5).Hash.ToLower()
    $remote = ((Invoke-PhoneShell "md5sum '$cfg/SYSTEM'") -split '\s+')[0]
    if ($local -ne $remote) { throw "the hive on the phone does not match: tell Claude (backup in $back)" }
} finally {
    Invoke-PhoneShell "sync; umount /tmp/w 2>/dev/null; true" | Out-Null
}
Write-Host "`nDone: the drivers point at complete folders again." -ForegroundColor Green
