<#
.SYNOPSIS
  Make the phone dual boot: Android keeps -AndroidGB of the data partition, Windows gets
  the rest. Phone in TWRP. Run it again after each step it asks for; it remembers where it
  is (<work folder>\dualboot\setup.json).

.DESCRIPTION
  Android's data partition is f2fs, which can't be shrunk, so Android's data moves out and
  back in:

  1. save    Android's boot and uh images to the PC; TWRP's own backup of /data (apps,
             settings; keeps permissions and SELinux labels) and a copy of internal
             storage (/data/media: photos, downloads, and that TWRP backup) to the PC.
             Nothing on the phone is changed except the TWRP backup it writes.
  2. split   userdata shrinks to -AndroidGB, esp + win get the rest (Partition-Phone.ps1
             -KeepAndroidGB), TWRP restarts.
  3. back    TWRP formats Android's new, smaller data partition, internal storage goes back,
             TWRP restores its /data backup. Then: boot Android once and check it.
  4. windows (run it again from TWRP) builds and copies Windows to 'win', and switches the
             phone to Windows.

  Afterwards switching takes seconds: "Restart to Android" on the Windows desktop, the
  to-windows.sh script in Android (root), or Switch-Os.ps1 from TWRP. Only the boot and uh
  partitions change (Windows needs Samsung's hypervisor 'uh' erased; Android needs it).

  Keep the full Android backup (Backup-Android.ps1) until Android has been checked after
  step 3: Restore-Android.ps1 puts the phone back as it was, partition table included.
#>
param(
    [int]$AndroidGB = 60,
    [string]$Iso = "",
    [switch]$AcceptEncryptedData
)
. "$PSScriptRoot\Common.ps1"
. "$PSScriptRoot\AdbStream.ps1"

$root = $script:DefaultDataDir
$dual = Join-Path $root "dualboot"
New-Item -ItemType Directory -Force -Path $dual | Out-Null
$stateFile = Join-Path $dual "setup.json"
$state = if (Test-Path $stateFile) { Get-Content $stateFile -Raw | ConvertFrom-Json } else { [pscustomobject]@{ Done = @(); AndroidGB = $AndroidGB } }
function Save-State { $state | ConvertTo-Json -Depth 4 | Set-Content $stateFile }
function Mark([string]$Step) { $state.Done = @($state.Done) + $Step; Save-State }
function Has([string]$Step) { return @($state.Done) -contains $Step }
if ((Has "split") -and $AndroidGB -ne [int]$state.AndroidGB) { $AndroidGB = [int]$state.AndroidGB }
$state.AndroidGB = $AndroidGB; Save-State

$bl = Assert-R8sInRecovery
$names = (Invoke-PhoneShell "ls /dev/block/by-name/") -split "\s+"
$split = ($names -contains "win") -and ($names -contains "esp")

function Mount-Data {
    Invoke-PhoneShell "grep -q ' /data ' /proc/mounts || mount /data 2>/dev/null; true" | Out-Null
    if ((Invoke-PhoneShell "grep -q ' /data ' /proc/mounts && echo yes || echo no") -ne "yes") {
        throw "TWRP can't mount /data. If it asks for your PIN/password on the phone, enter it, then run this again."
    }
}
function Tree-Stats([string]$Path) {
    $o = Invoke-PhoneShell "find $Path -type f 2>/dev/null | wc -l; du -sk $Path 2>/dev/null | cut -f1"
    $f = $o -split "\s+"
    [pscustomobject]@{ Files = [int64]$f[0]; KB = [int64]$f[1] }
}

# ---------------------------------------------------------------- 1. save
if (-not (Has "save")) {
    if ($split) { throw "The phone already has esp/win partitions but this PC has no saved Android data for dual boot ($dual). Restore Android first (Restore-Android.ps1)." }
    Write-Host "==> Step 1 of 4: saving Android's data to the PC (nothing on the phone changes)" -ForegroundColor Cyan
    Mount-Data
    $fs = (Invoke-PhoneShell "grep ' /data ' /proc/mounts | cut -d' ' -f3")
    Write-Host "/data: $fs"
    if ((Invoke-PhoneShell "[ -d /data/unencrypted ] || [ -d /data/misc/vold/user_keys ] && echo yes || echo no") -eq "yes" -and -not $AcceptEncryptedData) {
        throw ("Android's data is encrypted (file-based encryption). TWRP's backup of it may not come back cleanly into a freshly " +
               "formatted partition: Android could ask for a reset. Your full backup can always undo this. To go ahead anyway, run " +
               ".\Setup-DualBoot.ps1 -AcceptEncryptedData.")
    }
    $used = [int64](((Invoke-PhoneShell "df -k /data | tail -n 1") -split "\s+")[2])
    if ($used * 1KB * 2 + 4GB -gt [int64]$AndroidGB * 1GB) {
        throw ("Android uses {0}; {1} GB isn't enough room to put it back (with TWRP's backup copy in between). Use -AndroidGB {2} or more." -f `
               (Format-Size ($used * 1KB)), $AndroidGB, [math]::Ceiling(($used * 1KB * 2 + 4GB) / 1GB))
    }
    $drive = Get-PSDrive -Name $dual.Substring(0, 1)
    if ($drive.Free -lt $used * 1KB * 2 + 5GB) { throw "Not enough free space on $($drive.Name): for Android's data ($(Format-Size ($used * 1KB * 2)))." }

    Write-Host "Saving Android's boot and uh images"
    foreach ($p in "boot", "uh") {
        Invoke-PhoneShell "dd if=/dev/block/by-name/$p of=/tmp/r8s_$p.img bs=1M 2>/dev/null" | Out-Null
        Invoke-Adb pull "/tmp/r8s_$p.img" (Join-Path $dual "android-$p.img") | Out-Null
        $want = ((Invoke-PhoneShell "sha256sum /tmp/r8s_$p.img; rm -f /tmp/r8s_$p.img") -split "\s+")[0]
        if ((Get-FileHash (Join-Path $dual "android-$p.img") -Algorithm SHA256).Hash.ToLower() -ne $want) { throw "android-$p.img: copy doesn't match the phone." }
    }
    $magic = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes((Join-Path $dual "android-boot.img")), 0, 8)
    if ($magic -ne "ANDROID!") {
        Write-Warning "android-boot.img doesn't start with ANDROID! - is the Windows UEFI in the boot partition right now? Flash Android's boot back first."
        throw "boot partition doesn't hold Android's kernel."
    }

    Write-Host "TWRP backup of /data (apps and settings; internal storage is copied separately) ..."
    Invoke-PhoneShell "rm -rf /data/media/0/TWRP/BACKUPS/*/r8s-dualboot" | Out-Null
    $r = Invoke-AdbRaw @("shell", "twrp backup D r8s-dualboot")
    Write-Host ($r.Out -split "`n" | Select-Object -Last 5 | Out-String)
    $tw = Invoke-PhoneShell "ls -d /data/media/0/TWRP/BACKUPS/*/r8s-dualboot 2>/dev/null | head -n 1"
    if (-not $tw -or (Invoke-PhoneShell "ls $tw | grep -c '^data\.'") -eq "0") { throw "TWRP's backup of /data didn't appear (twrp said: $($r.Out) $($r.Err))." }
    $state | Add-Member -Force NoteProperty TwrpBackup $tw
    Write-Host "TWRP backup: $tw ($(Invoke-PhoneShell "du -sh $tw | cut -f1"))"

    Write-Host "Copying internal storage (/data/media) to $dual\media - the long part (about $(Format-Size ($used * 1KB)) at USB speed) ..."
    $before = Tree-Stats "/data/media"
    if (Test-Path (Join-Path $dual "media")) { Remove-Item (Join-Path $dual "media") -Recurse -Force }
    $r = Invoke-AdbRaw @("pull", "-a", "/data/media", $dual)
    Write-Host ($r.Out -split "`n" | Select-Object -Last 2 | Out-String)
    if ($r.Code -ne 0) { throw "adb pull failed: $($r.Err)" }
    $pcFiles = (Get-ChildItem (Join-Path $dual "media") -Recurse -File -Force | Measure-Object).Count
    Write-Host "Phone: $($before.Files) files; PC: $pcFiles files"
    if ($pcFiles -lt $before.Files) { throw "Only $pcFiles of $($before.Files) files arrived. Run this again." }
    $state | Add-Member -Force NoteProperty MediaFiles $before.Files
    Mark "save"
}

# ---------------------------------------------------------------- 2. split
if (-not (Has "split")) {
    Write-Host "`n==> Step 2 of 4: partitions: Android $AndroidGB GB, the rest for Windows" -ForegroundColor Cyan
    if (-not $split) {
        & "$PSScriptRoot\Partition-Phone.ps1" -KeepAndroidGB $AndroidGB
    }
    Mark "split"
    Write-Host "Restarting TWRP so it sees the new partitions ..."
    Invoke-Adb reboot recovery | Out-Null
    Start-Sleep 5
    for ($i = 0; $i -lt 60 -and (Invoke-AdbRaw @("get-state")).Out -ne "recovery"; $i++) { Start-Sleep 3 }
    if ((Invoke-AdbRaw @("get-state")).Out -ne "recovery") {
        Write-Host "Boot the phone into TWRP (Volume Up + Power) and run .\Setup-DualBoot.ps1 again." -ForegroundColor Yellow
        return
    }
    Start-Sleep 5
}

# ---------------------------------------------------------------- 3. back
if (-not (Has "back")) {
    Write-Host "`n==> Step 3 of 4: Android's data back into its new partition" -ForegroundColor Cyan
    $udSize = [int64](Invoke-PhoneShell "blockdev --getsize64 /dev/block/by-name/userdata")
    if ($udSize -gt ([int64]$AndroidGB + 1) * 1GB) { throw "userdata is still $(Format-Size $udSize): restart TWRP and run this again." }
    Invoke-PhoneShell "umount /data 2>/dev/null; umount /sdcard 2>/dev/null; true" | Out-Null
    if (-not (Has "formatted")) {
        Write-Host "Formatting Android's data partition ($(Format-Size $udSize)) with TWRP ..."
        $r = Invoke-AdbRaw @("shell", "twrp format data")
        Write-Host ($r.Out -split "`n" | Select-Object -Last 3 | Out-String)
        Invoke-PhoneShell "mount /data 2>/dev/null; true" | Out-Null
        $size = [int64](((Invoke-PhoneShell "df -k /data | tail -n 1") -split "\s+")[1]) * 1KB
        if ($size -le 0 -or $size -gt $udSize) {
            throw ("TWRP didn't format the data partition by itself. On the phone: Wipe > Format Data, type 'yes', then run " +
                   ".\Setup-DualBoot.ps1 again.")
        }
        Mark "formatted"
    }
    Mount-Data
    Write-Host "Copying internal storage back ..."
    $r = Invoke-AdbRaw @("push", (Join-Path $dual "media"), "/data/")
    Write-Host ($r.Out -split "`n" | Select-Object -Last 2 | Out-String)
    if ($r.Code -ne 0) { throw "adb push failed: $($r.Err)" }
    Invoke-PhoneShell "chown -R 1023:1023 /data/media; restorecon -R /data/media 2>/dev/null; true" | Out-Null
    $after = Tree-Stats "/data/media"
    if ($after.Files -lt [int64]$state.MediaFiles) { throw "Only $($after.Files) of $($state.MediaFiles) files are back on the phone. Run this again." }

    Write-Host "TWRP restore of /data (apps and settings) ..."
    $tw = Invoke-PhoneShell "ls -d /data/media/0/TWRP/BACKUPS/*/r8s-dualboot 2>/dev/null | head -n 1"
    if (-not $tw) { throw "TWRP's backup isn't on the phone after the copy." }
    $r = Invoke-AdbRaw @("shell", "twrp restore $tw D")
    Write-Host ($r.Out -split "`n" | Select-Object -Last 5 | Out-String)
    if ($r.Out -match "(?i)fail|error") { throw "TWRP's restore reported a problem (above). The copy on the PC is still in $dual." }
    Invoke-PhoneShell "rm -rf $tw; sync" | Out-Null
    Mark "back"

    Write-Host "`nAndroid's data is back. Now check Android before Windows goes on:" -ForegroundColor Green
    Write-Host "  1. The phone restarts into Android now. Check your apps, photos and settings."
    Write-Host "  2. Then boot TWRP (Volume Up + Power while plugged in) and run .\Setup-DualBoot.ps1 again for Windows."
    Write-Host "If Android doesn't start properly, your full backup restores everything: .\Restore-Android.ps1"
    Invoke-Adb reboot | Out-Null
    return
}

# ---------------------------------------------------------------- 4. windows
if (-not (Has "windows")) {
    Write-Host "`n==> Step 4 of 4: Windows" -ForegroundColor Cyan
    $uefi = "$root\Mu-$($script:Device)-RELEASE\Mu-$($script:Device).img"
    if (-not (Test-Path $uefi)) { throw "No $uefi (it comes with the release or the GitHub Actions UEFI build)." }
    Copy-Item $uefi (Join-Path $dual "Mu.img") -Force

    # The switch tools Windows and Android get.
    $kit = Join-Path $dual "windows"
    New-Item -ItemType Directory -Force -Path $kit | Out-Null
    Copy-Item "$PSScriptRoot\dualboot\Restart-To-Android.ps1", "$PSScriptRoot\dualboot\Restart to Android.cmd" $kit -Force
    Copy-Item (Join-Path $dual "android-boot.img"), (Join-Path $dual "android-uh.img") $kit -Force
    Mount-Data
    Invoke-PhoneShell "mkdir -p /data/media/0/r8s-dualboot" | Out-Null
    Invoke-Adb push (Join-Path $dual "Mu.img") /data/media/0/r8s-dualboot/Mu.img | Out-Null
    Invoke-Adb push "$PSScriptRoot\dualboot\to-windows.sh" /data/media/0/r8s-dualboot/to-windows.sh | Out-Null
    Invoke-PhoneShell "chown -R 1023:1023 /data/media/0/r8s-dualboot; restorecon -R /data/media/0/r8s-dualboot 2>/dev/null; true" | Out-Null

    $env:WOA_YES = "1"
    $winArgs = @{}
    if ($Iso) { $winArgs.Iso = $Iso }
    & "$PSScriptRoot\..\windows\Build-WindowsImage.ps1" @winArgs
    & "$PSScriptRoot\Flash-Windows.ps1"
    & "$PSScriptRoot\Switch-Os.ps1" -To windows
    Mark "windows"
    Write-Host "`nDual boot ready. The phone starts Windows now (first start: 20-40 min)." -ForegroundColor Green
    Write-Host "Back to Android: 'Restart to Android' on the Windows desktop."
    Write-Host "Back to Windows: in Android (root) 'su -c sh /sdcard/r8s-dualboot/to-windows.sh', or from TWRP .\Switch-Os.ps1 -To windows."
    Invoke-Adb reboot | Out-Null
    return
}

Write-Host "Dual boot is already set up. Switch with .\Switch-Os.ps1 -To windows|android."
