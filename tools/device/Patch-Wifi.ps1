<#
.SYNOPSIS
  Make Qualcomm's QCA6390 Wi-Fi driver usable on the r8s (no MSI in Windows here), on this PC,
  from your own copy in <work folder>\wifi-driver. Nothing of Qualcomm's is published by r8s-woa:
  this script only holds our small additions.

  Why: the driver registers MSI interrupt handlers only (its slots for a plain interrupt line are
  empty), and Windows can only give it a plain line on the Exynos 990: the first interrupt jumped
  to address 0 (bugcheck 0xD1). The patch adds line handlers in the driver's unused code space
  that call its own MSI handlers, and makes it set the chip up for a fixed number of vectors.

  Variant A: 1 vector (all of the chip's interrupts on one), handlers 0-2 called per interrupt.
  Variant B: 16 vectors, all 16 handlers called per interrupt.

  Output: <work folder>\wifi-patched\A and \B: qcwlan6800sc81.sys, signed with a local test
  certificate (r8s-wifi-test.cer next to it). Then Push-Drivers.ps1 copies them to the phone,
  and in Windows S:\wifia.cmd or S:\wifib.cmd puts one in place (S:\wifiorig.cmd goes back).
#>
param([string]$WorkDir = "$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })")
$ErrorActionPreference = "Stop"

$src = Join-Path $WorkDir "wifi-driver\qcwlan6800sc81.sys"
if (-not (Test-Path $src)) { throw "$src not found (Qualcomm's driver, version 1.0.2160.0)." }
$hash = (Get-FileHash $src -Algorithm SHA256).Hash
if ($hash -ne "1FA13EA2019FA779746E1C8A75C26F2FC1DAA2A74D4A4A22F469CDFDE339712D") {
    throw "qcwlan6800sc81.sys is not the version this patch was made for (SHA256 $hash)."
}

$variants = @{
    A = @(
        @(2220112, "fd7bbca9fd030091f35301a9f55b02a9f30300aaf40301aaf50302aa16008052e00313aae103162ae20314aae30315aa6c50fd97d6060011df0e007123ffff5420008052f55b42a9f35341a9fd7bc4a8c0035fd6fd7bbca9fd030091f35301a9f55b02a9f71b00f9f30300aaf40301aaf50302aaf70303aa16008052e00313aae103162ae20314aae30315aae40317aab44ffd97d6060011df0e007103ffff54f71b40f9f55b42a9f35341a9fd7bc4a8c0035fd6fd7bbea9fd030091f35301a9f30300aa14008052e00313aae103142aa04ffd97940600119f0e007163ffff54f35341a9fd7bc2a8c0035fd6fd7bbea9fd030091f35301a9f30300aa14008052e00313aae103142a3250fd97940600119f0e007163ffff54f35341a9fd7bc2a8c0035fd6e9f6ff106bf9ff10e9af01a929fcff10cbfdff10e9af02a9402140a99250fd172800805288ba0ab9ba50fd17"),
        @(1516500, "68af0214"),
        @(1516584, "61eb5554")
    )
    B = @(
        @(2220112, "fd7bbca9fd030091f35301a9f55b02a9f30300aaf40301aaf50302aa16008052e00313aae103162ae20314aae30315aa6c50fd97d6060011df42007123ffff5420008052f55b42a9f35341a9fd7bc4a8c0035fd6fd7bbca9fd030091f35301a9f55b02a9f71b00f9f30300aaf40301aaf50302aaf70303aa16008052e00313aae103162ae20314aae30315aae40317aab44ffd97d6060011df42007103ffff54f71b40f9f55b42a9f35341a9fd7bc4a8c0035fd6fd7bbea9fd030091f35301a9f30300aa14008052e00313aae103142aa04ffd97940600119f42007163ffff54f35341a9fd7bc2a8c0035fd6fd7bbea9fd030091f35301a9f30300aa14008052e00313aae103142a3250fd97940600119f42007163ffff54f35341a9fd7bc2a8c0035fd6e9f6ff106bf9ff10e9af01a929fcff10cbfdff10e9af02a9402140a99250fd170802805288ba0ab9ba50fd17"),
        @(1516500, "68af0214"),
        @(1516584, "61eb5554")
    )
}

# A code-signing certificate of this PC, made once (Windows in test mode loads drivers signed with it).
$cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object Subject -eq "CN=r8s-woa Wi-Fi patch (test)" | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=r8s-woa Wi-Fi patch (test)" `
        -CertStoreLocation Cert:\CurrentUser\My -KeyUsage DigitalSignature -NotAfter (Get-Date).AddYears(10)
    Write-Host "Made a test signing certificate for the patched driver."
}

foreach ($v in "A", "B") {
    [byte[]]$b = [IO.File]::ReadAllBytes($src)
    # Qualcomm's signature is at the end (security directory): drop it, it no longer matches.
    $secOff = [BitConverter]::ToUInt32($b, 0x1A8); $secLen = [BitConverter]::ToUInt32($b, 0x1AC)
    if ($secOff -ne 0x2A7C00 -or ($secOff + $secLen) -ne $b.Length) { throw "unexpected file layout" }
    [Array]::Resize([ref]$b, $secOff)
    [BitConverter]::GetBytes([UInt64]0).CopyTo($b, 0x1A8)
    [BitConverter]::GetBytes([UInt32]0).CopyTo($b, 0x158)          # PE checksum: 0 = not checked
    [BitConverter]::GetBytes([UInt32]0x21DE00).CopyTo($b, 0x210)   # .text VirtualSize: include the added code
    foreach ($p in $variants[$v]) {
        $off = $p[0]; $hex = $p[1]
        for ($i = 0; $i -lt $hex.Length / 2; $i++) { $b[$off + $i] = [Convert]::ToByte($hex.Substring($i * 2, 2), 16) }
    }
    $dir = Join-Path $WorkDir "wifi-patched\$v"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $out = Join-Path $dir "qcwlan6800sc81.sys"
    [IO.File]::WriteAllBytes($out, $b)
    $sig = Set-AuthenticodeSignature -FilePath $out -Certificate $cert -HashAlgorithm SHA256
    if (-not $sig.SignerCertificate) { throw "signing $out failed: $($sig.StatusMessage)" }
    Export-Certificate -Cert $cert -FilePath (Join-Path $dir "r8s-wifi-test.cer") | Out-Null
    Write-Host "Variant $v -> $out"
}
Write-Host "`nNext: phone in TWRP, .\Push-Drivers.ps1, then in Windows S:\wifia.cmd (or wifib.cmd) and restart."
