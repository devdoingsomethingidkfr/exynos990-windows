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
    [ValidateSet("RELEASE", "DEBUG")][string]$Target = "RELEASE",
    [string]$Branch = "exynos990-s20"
)
$ErrorActionPreference = "Stop"
$root = if ($env:WOA_ROOT) { $env:WOA_ROOT } else { "D:\woa" }
$outWin = Join-Path $root "Mu-$Device-$Target"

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
# If NuGet still can't fetch mu_nasm (seen on Ubuntu 26.04), install the package by hand: a
# .nupkg is a zip; stuart only checks <name>_extdep/extdep_state.yaml for the version.
fetch_extdep() {
  python3 - "`$HOME/r8s-work/Mu-Silicium" <<'PY'
import glob, io, os, sys, urllib.request, zipfile, yaml
root = sys.argv[1]
for y in glob.glob(os.path.join(root, '**', '*ext_dep*.yaml'), recursive=True):
    try:
        d = yaml.safe_load(open(y)) or {}
    except Exception:
        continue
    if d.get('type') != 'nuget' or 'nasm' not in str(d.get('name', '')).lower():
        continue
    dest = os.path.join(os.path.dirname(y), d['name'] + '_extdep')
    state = os.path.join(dest, 'extdep_state.yaml')
    if os.path.exists(state) and yaml.safe_load(open(state) or '{}') == {'version': d['version']}:
        continue
    url = 'https://www.nuget.org/api/v2/package/%s/%s' % (d['name'], d['version'])
    print('==> Fetching %s %s by hand' % (d['name'], d['version']))
    data = urllib.request.urlopen(url, timeout=120).read()
    os.makedirs(dest, exist_ok=True)
    zipfile.ZipFile(io.BytesIO(data)).extractall(dest)
    for r, _, fs in os.walk(dest):
        for f in fs:
            os.chmod(os.path.join(r, f), 0o755)
    yaml.safe_dump({'version': d['version']}, open(state, 'w'))
PY
}
[ -d `$HOME/r8s-work/Mu-Silicium ] && fetch_extdep || true
chmod +x firmware/tools/build.sh
./firmware/tools/build.sh -d $Device -t $Target -w `$HOME/r8s-work `$DEPS
touch `$HOME/.r8s-uefi-deps-done
echo '==> Copying to $outWin'
cp -f out/* '$outWsl'/
ls -la '$outWsl'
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
