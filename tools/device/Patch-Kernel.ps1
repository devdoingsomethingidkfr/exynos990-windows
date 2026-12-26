<#
.SYNOPSIS
  8 cores: make a patched copy of Windows' kernel that doesn't stop (0x3E) on the Mongoose M5 cores.
  On this PC, from your own copy; nothing of Microsoft's is published by r8s-woa.

.DESCRIPTION
  Windows 11 22621.1's ntoskrnl.exe stops with MULTIPROCESSOR_CONFIGURATION_NOT_SUPPORTED when a
  starting core's features differ from the boot core's. Three places raise it:
    1. the pointer-authentication summary (ID_AA64ISAR1 APA/API/GPA/GPI): the M5 has pointer
       authentication, the A55 boot core doesn't. Patched: a different value is accepted (the boot
       core's, no pointer authentication, stays the system's).
    2. per-core feature words and AArch32-at-EL0 compared with core 0's. Patched: not compared.
    3. the cache line sizes from CTR_EL0. Patched: not compared.
  The copy is <work folder>\k8\ntkrnl8.exe, signed with the same local test certificate as the
  patched Wi-Fi driver. Windows boots it only when told to (S:\k8on.cmd sets the BCD's "kernel"
  option; S:\k8off.cmd or K8Off.ps1 from TWRP goes back to ntoskrnl.exe).

  Input: <work folder>\k8\ntoskrnl.exe (from S:\kcopy.cmd + Pull-Logs; copied there by this script
  from the newest log folder if missing).
#>
param([string]$WorkDir = "$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })")
$ErrorActionPreference = "Stop"

$dir = Join-Path $WorkDir "k8"
New-Item -ItemType Directory -Force $dir | Out-Null
$src = Join-Path $dir "ntoskrnl.exe"
if (-not (Test-Path $src)) {
    $found = Get-ChildItem (Join-Path $WorkDir "logs") -Recurse -Filter ntoskrnl.exe -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime | Select-Object -Last 1
    if (-not $found) { throw "No ntoskrnl.exe: run S:\kcopy.cmd in Windows, then Pull-Logs.ps1." }
    Copy-Item $found.FullName $src
}
$hash = (Get-FileHash $src -Algorithm SHA256).Hash
if ($hash -ne "7BCFE0A8E3147FAFA357EB7F19C9B7D45B4EDB6A75B905BE1E639EEA382B551F") {
    throw "This ntoskrnl.exe isn't the 22621.1 build the patch was made for (SHA256 $hash)."
}

# file offset, original bytes, new bytes
$patches = @(
    @(0x90558C, "40ffff54", "faffff17"),   # 1. pointer auth summary: b.eq -> b (accept)
    @(0x865BA8, "a10a0054", "1f2003d5"),   # 2. feature word 1: b.ne -> nop
    @(0x865BB8, "210a0054", "1f2003d5"),   #    feature word 2
    @(0x865BCC, "81090054", "1f2003d5"),   #    AArch32 at EL0
    @(0x864728, "a0000054", "05000014")    # 3. cache line sizes: b.eq -> b
)
[byte[]]$b = [IO.File]::ReadAllBytes($src)
function Hex([byte[]]$a, [int]$o) { -join ($a[$o..($o + 3)] | ForEach-Object { $_.ToString("x2") }) }
foreach ($p in $patches) {
    if ((Hex $b $p[0]) -ne $p[1]) { throw ("unexpected bytes at 0x{0:X}" -f $p[0]) }
    for ($i = 0; $i -lt 4; $i++) { $b[$p[0] + $i] = [Convert]::ToByte($p[2].Substring($i * 2, 2), 16) }
}
# Microsoft's signature (security directory, at the end) no longer matches: drop it.
$peOff = [BitConverter]::ToInt32($b, 0x3C)
$opt = $peOff + 24
$secDir = $opt + 112 + 4 * 8
$secOff = [BitConverter]::ToUInt32($b, $secDir)
if ($secOff -ne 0) {
    if (($secOff + [BitConverter]::ToUInt32($b, $secDir + 4)) -ne $b.Length) { throw "unexpected file layout" }
    [Array]::Resize([ref]$b, $secOff)
    [BitConverter]::GetBytes([UInt64]0).CopyTo($b, $secDir)
}
$out = Join-Path $dir "ntkrnl8.exe"
[IO.File]::WriteAllBytes($out, $b)

$cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object Subject -eq "CN=r8s-woa Wi-Fi patch (test)" | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=r8s-woa Wi-Fi patch (test)" `
        -CertStoreLocation Cert:\CurrentUser\My -KeyUsage DigitalSignature -NotAfter (Get-Date).AddYears(10)
}
$sig = Set-AuthenticodeSignature -FilePath $out -Certificate $cert -HashAlgorithm SHA256
if (-not $sig.SignerCertificate) { throw "signing failed: $($sig.StatusMessage)" }
Export-Certificate -Cert $cert -FilePath (Join-Path $dir "r8s-wifi-test.cer") | Out-Null

# PE checksum (over the signed file; the field itself and the signature aren't in Authenticode's hash)
[byte[]]$b = [IO.File]::ReadAllBytes($out)
$ck = $opt + 64
[BitConverter]::GetBytes([UInt32]0).CopyTo($b, $ck)
[UInt64]$sum = 0
for ($i = 0; $i -lt $b.Length; $i += 2) {
    $w = [UInt64]$b[$i]
    if ($i + 1 -lt $b.Length) { $w = $w -bor ([UInt64]$b[$i + 1] -shl 8) }
    $sum += $w
    $sum = ($sum -band 0xFFFF) + ($sum -shr 16)
}
$sum = ($sum -band 0xFFFF) + ($sum -shr 16)
[BitConverter]::GetBytes([UInt32]($sum + $b.Length)).CopyTo($b, $ck)
[IO.File]::WriteAllBytes($out, $b)
Write-Host "Patched kernel: $out" -ForegroundColor Green
Write-Host "Next: phone in TWRP, .\Push-Drivers.ps1; in Windows S:\k8on.cmd; then TWRP, .\Update-Phone.ps1 -EightCores -NoDrivers -Reboot"
