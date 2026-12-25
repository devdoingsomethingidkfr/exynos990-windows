<#
.SYNOPSIS
  Copy the S20 FE's own Wi-Fi firmware (Qualcomm QCA6390) from Android's vendor partition
  to the PC. Phone in TWRP.

.DESCRIPTION
  Finds amss.bin (chip firmware; its first 512 KB is the SBL the boot ROM loads), m3.bin,
  board data (bdwlan*) and regdb* under /vendor (and /vendor/firmware_mnt) and copies them
  to <work folder>\wifi-fw. Nothing on the phone is changed (vendor is mounted read-only).
#>
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$out = Join-Path $script:DefaultDataDir "wifi-fw"
New-Item -ItemType Directory -Force $out | Out-Null

Invoke-PhoneShell "mount -o ro /vendor 2>/dev/null; mount -o ro /vendor/firmware_mnt 2>/dev/null; true" | Out-Null
$list = Invoke-PhoneShell ("find /vendor /firmware /vendor/firmware_mnt -type f \( -iname 'amss*' -o -iname 'm3*.bin' -o -iname 'bdwlan*' " +
    "-o -iname 'regdb*' -o -iname 'qca6390*' -o -iname 'wlanmdsp*' \) 2>/dev/null | sort -u; true")
if (-not $list) {
    Write-Host "No Wi-Fi firmware found. Listing what /vendor/firmware has:" -ForegroundColor Yellow
    Write-Host (Invoke-PhoneShell "ls -la /vendor/firmware 2>&1 | head -60; mount | grep -i vendor; true")
    return
}
foreach ($f in ($list -split "`n" | Where-Object { $_ })) {
    $f = $f.Trim()
    $name = ($f.TrimStart('/') -replace '/', '_')
    Invoke-Adb pull $f (Join-Path $out $name) | Out-Null
    Write-Host "  $f"
}
Write-Host "`nCopied to $out" -ForegroundColor Green
