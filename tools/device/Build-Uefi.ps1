<#
.SYNOPSIS
  Build the r8s UEFI on this PC (in WSL) instead of on GitHub. Images land straight in
  <work folder>\Mu-r8s-RELEASE.

.DESCRIPTION
  Needs WSL with Ubuntu (one time, admin PowerShell:  wsl --install -d Ubuntu-24.04 , then
  restart and pick a Linux user name and password).

  The first run takes 30-60 minutes: it clones the project and Mu-Silicium (~5 GB) inside
  WSL and installs the build tools (asks for your Linux password once). After that a build
  takes about 1-2 minutes: it pulls the newest code from GitHub (branch exynos990-s20) and
  compiles only what changed.

  Output: Mu-r8s.img, Mu-r8s-8cores.img, Mu-r8s-odin.tar.md5, esp-r8s.img.gz, R8sProbe.efi
  and SHA256SUMS in <work folder>\Mu-r8s-RELEASE (D:\woa\Mu-r8s-RELEASE by default), the
  same files the GitHub build gives.

.EXAMPLE
  .\Build-Uefi.ps1
#>
param(
    [string]$Device = "r8s",
    [string]$Upstream,          # e.g. -Upstream x1s: plain Mu-Silicium image of that device (no r8s-woa changes), to <work folder>\Mu-<device>

    [ValidateSet("RELEASE", "DEBUG")][string]$Target = "RELEASE",
    [string]$Branch = "exynos990-s20"
)
$ErrorActionPreference = "Stop"
$root = if ($env:WOA_ROOT) { $env:WOA_ROOT } else { "D:\woa" }
$outWin = if ($Upstream) { Join-Path $root "Mu-$Upstream" } else { Join-Path $root "Mu-$Device-$Target" }

if (-not (Get-Command wsl.exe -ErrorAction SilentlyContinue)) {
    throw "WSL isn't installed. In an Administrator PowerShell run:  wsl --install -d Ubuntu-24.04  then restart and run this again."
}
# wsl -l -q prints UTF-16; strip the NULs.
$distros = (& wsl.exe -l -q 2>$null | Out-String) -replace "`0", "" -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ }
$distro = $distros | Where-Object { $_ -like "Ubuntu*" } | Select-Object -First 1
if (-not $distro) {
    throw "No Ubuntu in WSL. In an Administrator PowerShell run:  wsl --install -d Ubuntu-24.04  then restart, open Ubuntu once to pick a user name, and run this again."
}

New-Item -ItemType Directory -Force $outWin | Out-Null
$outWsl = (& wsl.exe -d $distro -- wslpath -a ($outWin -replace '\\', '/')).Trim()

# Our boot logo, if there is one (<work folder>\logo\BootLogo.bmp, 8-bit BMP).
$logoWin = Join-Path $root "logo\BootLogo.bmp"
$logoWsl = if (Test-Path $logoWin) { (& wsl.exe -d $distro -- wslpath -a ($logoWin -replace '\\', '/')).Trim() } else { "" }

$script = @"
set -euo pipefail
REPO=`$HOME/exynos990-windows
git config --global core.autocrlf false
if ! command -v git >/dev/null || ! command -v python3 >/dev/null; then
  echo '==> Installing git and python (asks for your Linux password)'
  sudo apt-get update -qq && sudo apt-get install -y git python3 python3-pip python3-venv
fi
if [ ! -d `$REPO/.git ]; then
  echo '==> Cloning exynos990-windows'
  git clone -b $Branch https://github.com/devdoingsomethingidkfr/exynos990-windows `$REPO
fi
cd `$REPO
echo '==> Getting the newest code ($Branch)'
git fetch -q origin $Branch
git reset -q --hard origin/$Branch
git log -1 --format='    %h %s'
DEPS=
[ -f `$HOME/.r8s-uefi-deps-done ] && DEPS=--no-deps
# Mu fetches tools (mu_nasm, ...) with NuGet under mono; mono has its own certificate store,
# empty on a fresh Ubuntu, so every download fails. Fill it once.
if [ ! -f `$HOME/.r8s-mono-certs ]; then
  echo '==> Certificates for mono (NuGet downloads)'
  sudo apt-get install -y -qq ca-certificates-mono mono-complete >/dev/null || true
  sudo cert-sync /etc/ssl/certs/ca-certificates.crt >/dev/null 2>&1 || cert-sync --user /etc/ssl/certs/ca-certificates.crt >/dev/null 2>&1 || true
  touch `$HOME/.r8s-mono-certs
fi
export PATH=`$HOME/.local/bin:`$PATH
export R8S_LOGO='$logoWsl'       # boot logo (empty = Mu-Silicium's)
export R8S_NO_NASM_EXTDEP=1      # build.sh drops the mu_nasm NuGet dependency (unused on AArch64)
chmod +x firmware/tools/build.sh
if [ -n "$Upstream" ]; then
  [ -d `$HOME/r8s-work/Mu-Silicium/Platforms/Samsung/${Upstream}Pkg ] || { echo 'Run a normal build once first (it sets up Mu-Silicium)'; exit 1; }
  echo '==> Building upstream $Upstream ($Target), unchanged Mu-Silicium'
  cd `$HOME/r8s-work/Mu-Silicium
  git checkout -q -- Platforms/Samsung/${Upstream}Pkg Silicium-ACPI/Platforms/Samsung/$Upstream Silicon/Silicium/SiliciumPkg/Include/Resources/BootLogo.bmp 2>/dev/null || true
  python3 build_uefi.py -d $Upstream -r $Target
  cp -f Mu-$Upstream.img '$outWsl'/
  ls -la '$outWsl'
else
./firmware/tools/build.sh -d $Device -t $Target -w `$HOME/r8s-work `$DEPS
touch `$HOME/.r8s-uefi-deps-done
echo '==> Copying to $outWin'
cp -f out/* '$outWsl'/
ls -la '$outWsl'
fi
"@ -replace "`r", ""

# Run it from a file (LF endings): long multi-line arguments don't pass through wsl.exe well.
$shWin = Join-Path $root "scratch\build-uefi.sh"
New-Item -ItemType Directory -Force (Split-Path $shWin) | Out-Null
[IO.File]::WriteAllText($shWin, $script, (New-Object Text.UTF8Encoding $false))
$shWsl = (& wsl.exe -d $distro -- wslpath -a ($shWin -replace '\\', '/')).Trim()

$start = Get-Date
& wsl.exe -d $distro -- bash -l $shWsl
if ($LASTEXITCODE -ne 0) { throw "The build failed (see above)." }
Write-Host ("`nDone in {0:mm\:ss}. Images in {1}" -f ((Get-Date) - $start), $outWin) -ForegroundColor Green
