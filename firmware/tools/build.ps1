<#
.SYNOPSIS
  Build Mu-Silicium UEFI for one Exynos 990 phone (firmware\devices.toml) natively on Windows.

.DESCRIPTION
  Needs Git, Python 3.11+, LLVM, VS Build Tools and GnuWin32 make on PATH
  (see Mu-Silicium's Building.md). The ~5 GB source tree and build output go
  to D:\woa by default to keep them off C:.

.EXAMPLE
  .\firmware\tools\build.ps1
  .\firmware\tools\build.ps1 -WorkDir E:\woa -Target DEBUG
  .\firmware\tools\build.ps1 -Device x1s
#>
param(
    [ValidateSet("r8s","x1slte","x1s","y2slte","y2s","z3s")][string]$Device = "r8s",
    [string]$WorkDir = "D:\woa",
    [string]$MuRef   = "main",
    [ValidateSet("RELEASE","DEBUG")][string]$Target = "RELEASE"
)
$ErrorActionPreference = "Stop"

if ($WorkDir.ToUpper().StartsWith("C:")) {
    Write-Warning "WorkDir is on C:. The source tree is ~5 GB; consider another drive."
}

$Root = Resolve-Path (Join-Path $PSScriptRoot "..\..")
$Mu   = Join-Path $WorkDir "Mu-Silicium"
$Out  = Join-Path $WorkDir "out"
New-Item -ItemType Directory -Force -Path $WorkDir, $Out | Out-Null

# Keep pip's cache off C: too
$env:PIP_CACHE_DIR = Join-Path $WorkDir "pip-cache"

if (-not (Test-Path (Join-Path $Mu ".git"))) {
    Write-Host "==> Cloning Mu-Silicium (~5 GB)"
    git clone --recursive https://github.com/Project-Silicium/Mu-Silicium.git $Mu
}

Push-Location $Mu
try {
    git fetch --all --tags --quiet
    git checkout --quiet $MuRef
    git submodule update --init --recursive

    Write-Host "==> Resetting Samsung platforms, configs and ACPI, applying the overlay"
    git checkout -- Platforms/Samsung Resources/Configs
    git clean -fdq -- Platforms/Samsung Resources/Configs
    git -C Silicium-ACPI checkout -- .
    git -C Silicium-ACPI clean -fdq
    Copy-Item -Recurse -Force (Join-Path $Root "firmware\overlay\*") $Mu

    python (Join-Path $Root "firmware\tools\gen-device.py") $Mu $Device
    if ($LASTEXITCODE -ne 0) { throw "gen-device.py failed ($LASTEXITCODE)" }

    # The DSDTs are ASL sources; build_uefi.py expects the compiled .aml next to them.
    $iasl = Get-Command iasl -ErrorAction SilentlyContinue
    if (-not $iasl) { throw "iasl (ACPICA) is not on PATH: https://www.intel.com/content/www/us/en/download/774881/acpi-component-architecture-downloads-windows-binary-tools.html" }
    Get-ChildItem -Recurse "Silicium-ACPI\Silicon\Samsung\R8sAcpi" -Filter *.asl | ForEach-Object {
        & $iasl.Source -p ($_.FullName -replace '\.asl$', '') $_.FullName
        if ($LASTEXITCODE -ne 0) { throw "iasl failed on $($_.FullName)" }
    }

    python -m pip install -r pip-requirements.txt
    python build_uefi.py -d $Device -r $Target
    if ($LASTEXITCODE -ne 0) { throw "build_uefi.py failed ($LASTEXITCODE)" }

    Copy-Item -Force "Mu-$Device.img" $Out
    $hash = (Get-FileHash (Join-Path $Out "Mu-$Device.img") -Algorithm SHA256).Hash
    Write-Host "==> Done: $Out\Mu-$Device.img  SHA256 $hash"
}
finally { Pop-Location }
