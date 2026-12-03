<#
.SYNOPSIS
  Dual boot: make the phone start Windows or Android next. Phone in TWRP.

.DESCRIPTION
  Only two partitions differ between the two: boot (Android's kernel, or the Windows UEFI)
  and uh (Samsung's hypervisor: Android needs it, Windows needs it erased). Both are written
  from the copies Setup-DualBoot.ps1 saved (<work folder>\dualboot) and read back.
#>
param(
    [Parameter(Mandatory)][ValidateSet("windows", "android")][string]$To,
    [switch]$NoReboot
)
. "$PSScriptRoot\Common.ps1"

$dual = Join-Path $script:DefaultDataDir "dualboot"
$null = Assert-R8sInRecovery
$names = (Invoke-PhoneShell "ls /dev/block/by-name/") -split "\s+"
if (-not ($names -contains "win")) { throw "This phone isn't set up for dual boot (no 'win' partition)." }

function Write-Part([string]$Part, [string]$Image) {
    if (-not (Test-Path $Image)) { throw "Missing $Image (Setup-DualBoot.ps1 saves it)." }
    $size = (Get-Item $Image).Length
    $psize = [int64](Invoke-PhoneShell "blockdev --getsize64 /dev/block/by-name/$Part")
    if ($size -gt $psize) { throw "$Image is bigger than the $Part partition." }
    Invoke-Adb push $Image "/tmp/r8s_$Part.img" | Out-Null
    Invoke-PhoneShell "dd if=/tmp/r8s_$Part.img of=/dev/block/by-name/$Part bs=1M 2>/dev/null; sync; rm -f /tmp/r8s_$Part.img" | Out-Null
    $want = (Get-FileHash $Image -Algorithm SHA256).Hash.ToLower()
    $got = Invoke-PhoneShell "head -c $size /dev/block/by-name/$Part | sha256sum | cut -d' ' -f1"
    if ($got -ne $want) { throw "$($Part): read back $got, expected $want." }
    Write-Host "  $Part <- $(Split-Path $Image -Leaf), verified"
}

if ($To -eq "windows") {
    $mu = Join-Path $dual "Mu.img"
    if (-not (Test-Path $mu)) { $mu = "$script:DefaultDataDir\Mu-$($script:Device)-RELEASE\Mu-$($script:Device).img" }
    Write-Part "boot" $mu
    $uh = [int64](Invoke-PhoneShell "blockdev --getsize64 /dev/block/by-name/uh")
    Invoke-PhoneShell "dd if=/dev/zero of=/dev/block/by-name/uh bs=$uh count=1 2>/dev/null; sync" | Out-Null
    Write-Host "  uh erased"
} else {
    Write-Part "boot" (Join-Path $dual "android-boot.img")
    Write-Part "uh" (Join-Path $dual "android-uh.img")
}
Write-Host "Next start: $To" -ForegroundColor Green
if (-not $NoReboot) { Invoke-Adb reboot | Out-Null }
