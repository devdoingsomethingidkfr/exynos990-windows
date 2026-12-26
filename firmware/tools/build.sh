#!/usr/bin/env bash
# Build Mu-Silicium UEFI for one Exynos 990 phone (firmware/devices.toml) with
# the overlay. Works on Linux, WSL and GitHub Actions (ubuntu-latest).
#
#   ./firmware/tools/build.sh [-d DEVICE] [-w WORKDIR] [-r MU_REF] [-t RELEASE|DEBUG] [--no-deps]
#
# DEVICE: r8s (default), x1slte, x1s, y2slte, y2s, z3s.
# Output: out/Mu-DEVICE.img (Android boot image, flash to BOOT), out/Mu-DEVICE-odin.tar.md5,
#         out/esp-DEVICE.img.gz
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORKDIR="${WORKDIR:-$ROOT/work}"
MU_REPO="${MU_REPO:-https://github.com/Project-Silicium/Mu-Silicium.git}"
MU_REF="${MU_REF:-main}"
TARGET="RELEASE"
DEVICE="r8s"
INSTALL_DEPS=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    -d) DEVICE="$2"; shift 2 ;;
    -w) WORKDIR="$2"; shift 2 ;;
    -r) MU_REF="$2"; shift 2 ;;
    -t) TARGET="$2"; shift 2 ;;
    --no-deps) INSTALL_DEPS=0; shift ;;
    -h|--help) sed -n '2,10p' "$0"; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; exit 1 ;;
  esac
done

MU="$WORKDIR/Mu-Silicium"
mkdir -p "$WORKDIR" "$ROOT/out"

if [[ ! -d "$MU/.git" ]]; then
  echo "==> Cloning Mu-Silicium ($MU_REF, ~5 GB with submodules)"
  git clone --recursive "$MU_REPO" "$MU"
fi

echo "==> Checking out $MU_REF"
git -C "$MU" fetch --all --tags --quiet
git -C "$MU" checkout --quiet "$MU_REF"
# A clone made with core.autocrlf=true (common on WSL/Windows) leaves CRLF files that look
# modified (gost-engine), and the update refuses. Reset every submodule to what it has
# committed, then check out (not rebase) the recorded commits.
git -C "$MU" submodule foreach --recursive --quiet 'git reset -q --hard; git clean -qfd' || true
git -C "$MU" submodule update --init --recursive --force --checkout

# R8S_NO_NASM_EXTDEP=1 (Build-Uefi.ps1 on WSL): NuGet can't fetch mu_nasm there (mono on
# newer Ubuntu), and an AArch64 build doesn't use nasm anyway; drop the dependency.
if [[ "${R8S_NO_NASM_EXTDEP:-0}" == 1 ]]; then
  rm -f "$MU/Mu_Basecore/BaseTools/Bin/nasm_ext_dep.yaml"
fi

echo "==> Resetting Samsung platforms, configs and ACPI to upstream before applying the overlay"
git -C "$MU" checkout -- Platforms/Samsung Resources/Configs
git -C "$MU" clean -fdq -- Platforms/Samsung Resources/Configs
git -C "$MU/Silicium-ACPI" checkout -- .
git -C "$MU/Silicium-ACPI" clean -fdq

echo "==> Applying the overlay"
cp -r "$ROOT/firmware/overlay/." "$MU/"

# Boot logo: R8S_LOGO (a BMP, e.g. the Project Pentagon logo from <work folder>\logo, passed by
# Build-Uefi.ps1) replaces Mu-Silicium's; without it the upstream logo is put back.
LOGO_DST="$MU/Silicon/Silicium/SiliciumPkg/Include/Resources/BootLogo.bmp"
if [[ -n "${R8S_LOGO:-}" && -f "$R8S_LOGO" ]]; then
  echo "==> Boot logo: $R8S_LOGO"
  cp -f "$R8S_LOGO" "$LOGO_DST"
else
  git -C "$MU" checkout -- Silicon/Silicium/SiliciumPkg/Include/Resources/BootLogo.bmp 2>/dev/null || true
fi

echo "==> Generating $DEVICE from r8s"
python3 "$ROOT/firmware/tools/gen-device.py" "$MU" "$DEVICE"

echo "==> Compiling ACPI sources (iasl)"
command -v iasl >/dev/null || { sudo apt-get update -qq && sudo apt-get install -y acpica-tools; }
while IFS= read -r asl; do
  iasl -p "${asl%.asl}" "$asl"
done < <(find "$MU/Silicium-ACPI/Silicon/Samsung/R8sAcpi" -name '*.asl')
find "$MU/Silicium-ACPI/Silicon/Samsung/R8sAcpi" -name '*.aml' -exec ls -l {} +

if [[ $INSTALL_DEPS -eq 1 ]]; then
  echo "==> Installing build dependencies"
  (cd "$MU" && ./setup_env.sh -p apt)
fi

# Two images: Mu-$DEVICE.img = 6 cores (the normal one), Mu-$DEVICE-8cores.img = the
# experimental 8-core attempt (R8S_PARK_MASK 0xFE). Same everything else.
PARK_C="$(find "$MU/Platforms/Samsung/${DEVICE}Pkg" -name R8sParkDxe.c | head -n1)"
set_mask() { sed -i "s/^#define R8S_PARK_MASK  0x[0-9A-F]*$/#define R8S_PARK_MASK  $1/" "$PARK_C"; grep -q "^#define R8S_PARK_MASK  $1$" "$PARK_C"; }

echo "==> Building $DEVICE ($TARGET), 8-core experiment"
set_mask 0xFE
(cd "$MU" && python3 build_uefi.py -d "$DEVICE" -r "$TARGET")
cp -v "$MU/Mu-$DEVICE.img" "$ROOT/out/Mu-$DEVICE-8cores.img"

echo "==> Building $DEVICE ($TARGET), 6 cores"
set_mask 0x3E
touch "$PARK_C"
(cd "$MU" && python3 build_uefi.py -d "$DEVICE" -r "$TARGET")
cp -v "$MU/Mu-$DEVICE.img" "$ROOT/out/Mu-$DEVICE.img"
cmp -s "$ROOT/out/Mu-$DEVICE.img" "$ROOT/out/Mu-$DEVICE-8cores.img" && { echo "The two images are identical: the mask switch didn't take"; exit 1; }

echo "==> Packing Odin tar (AP slot, writes BOOT)"
ODIN_DIR="$(mktemp -d)"
cp "$MU/Mu-$DEVICE.img" "$ODIN_DIR/boot.img"
tar --format=ustar -C "$ODIN_DIR" -cf "$ROOT/out/Mu-$DEVICE-odin.tar" boot.img
(cd "$ROOT/out" && md5sum "Mu-$DEVICE-odin.tar" >> "Mu-$DEVICE-odin.tar" && mv "Mu-$DEVICE-odin.tar" "Mu-$DEVICE-odin.tar.md5")
rm -rf "$ODIN_DIR"

echo "==> Building the ESP test image (UEFI Shell on FAT32)"
if ! command -v mkfs.fat >/dev/null || ! command -v mcopy >/dev/null; then
  sudo apt-get install -y dosfstools mtools
fi
SHELL_EFI="$(find "$MU/Build/${DEVICE}Pkg/${TARGET}_CLANGPDB/AARCH64" -maxdepth 1 -name Shell.efi | head -n1)"
DIAG_EFI="$(find "$MU/Build/${DEVICE}Pkg/${TARGET}_CLANGPDB/AARCH64" -maxdepth 1 -name R8sDiag.efi | head -n1)"
TRACE_EFI="$(find "$MU/Build/${DEVICE}Pkg/${TARGET}_CLANGPDB/AARCH64" -maxdepth 1 -name R8sTrace.efi | head -n1)"
PROBE_EFI="$(find "$MU/Build/${DEVICE}Pkg/${TARGET}_CLANGPDB/AARCH64" -maxdepth 1 -name R8sProbe.efi | head -n1)"
ESP_NAME="esp-$DEVICE" "$ROOT/firmware/tools/make-esp.sh" "$SHELL_EFI" "$DIAG_EFI" "$TRACE_EFI" "$PROBE_EFI"

# The Wi-Fi probe on its own too: Probe-Wifi.ps1 copies it to an ESP that predates it.
[[ -f "$PROBE_EFI" ]] && cp "$PROBE_EFI" "$ROOT/out/R8sProbe.efi"
[[ -f "$SHELL_EFI" ]] && cp "$SHELL_EFI" "$ROOT/out/Shell.efi"     # Probe-Wifi.ps1 -Mode boot updates the esp's Shell
SUMS=("Mu-$DEVICE.img" "Mu-$DEVICE-8cores.img" "Mu-$DEVICE-odin.tar.md5" "esp-$DEVICE.img.gz")
[[ -f "$ROOT/out/R8sProbe.efi" ]] && SUMS+=(R8sProbe.efi)
(cd "$ROOT/out" && sha256sum "${SUMS[@]}" | tee SHA256SUMS)
echo "==> Done: $ROOT/out/Mu-$DEVICE.img, $ROOT/out/Mu-$DEVICE-odin.tar.md5"
