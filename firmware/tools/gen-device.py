#!/usr/bin/env python3
"""
Prepare a Mu-Silicium tree (with the r8s-woa overlay already copied in) to build
one Exynos 990 phone from firmware/devices.toml.

  gen-device.py <Mu-Silicium dir> <codename>

What it does:
  1. Builds r8sPkg/Library/RamManagerLib from Mu's SamsungPkg RamManagerLib plus
     one change: the top 64 MiB of DRAM stay out of the memory map. Samsung's
     bootloader keeps EL2 (H-Arx) early memory there ("el2_earlymem": 20 MiB at
     the top of an 8 GB r8s, 24 MiB at the top of a 12 GB x1s). Its place depends
     on how much RAM the phone has, and Mu reads the RAM size at run time, so the
     hole is computed at run time too instead of being a fixed memory-map entry.
  2. For any codename other than r8s: copies the overlaid r8sPkg to <codename>Pkg
     and its ACPI table INF, and changes what differs (names, frame buffer and its
     reserved memory, which touch controller the DSDT announces).
  3. Writes Resources/Configs/<codename>.toml (same boot image layout as r8s; the
     r8s DTB is the generic Exynos 990 one, as x1s's is).

The script fails loudly if Mu's sources no longer look the way it expects.
"""
import re
import shutil
import sys
import tomllib
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOP_RESERVE_MIB = 64


def die(msg):
    sys.exit(f"gen-device: {msg}")


def sub_once(text, pattern, repl, what, flags=0):
    new, n = re.subn(pattern, repl, text, count=1, flags=flags)
    if n != 1:
        die(f"could not patch {what} (pattern {pattern!r} not found)")
    return new


def ram_manager_lib(mu: Path):
    src = mu / "Silicon/Samsung/SamsungPkg/Library/RamManagerLib"
    dst = mu / "Platforms/Samsung/r8sPkg/Library/RamManagerLib"
    if not (src / "RamManager.c").is_file():
        die(f"{src} not found")
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst)

    c = (dst / "RamManager.c").read_text()
    c = sub_once(c, r"STATIC EFI_MEMORY_RANGE\s+HoleRange\[5\];",
                 "STATIC EFI_MEMORY_RANGE     HoleRange[6];   // r8s-woa: +1 for the EL2 early memory",
                 "HoleRange size")
    hook = f"""
  // r8s-woa: keep the top {TOP_RESERVE_MIB} MiB of DRAM out of the memory map. The bootloader
  // puts EL2 (H-Arx) early memory there (20 MiB on 8 GB, 24 MiB on 12 GB phones).
  if (MemoryEnd - MemoryStart > (UINT64)SIZE_1MB * {TOP_RESERVE_MIB}) {{
    HoleRange[5].Address = MemoryEnd - (UINT64)SIZE_1MB * {TOP_RESERVE_MIB};
    HoleRange[5].Length  = (UINT64)SIZE_1MB * {TOP_RESERVE_MIB};
  }}
  R8sSortAndMergeHoles ();
"""
    c = sub_once(c, r"(\n  // Add DRAM2 Carve-out\n  if \(MemoryStart == BASE_2GB\) \{\n.*?\n  \}\n)",
                 lambda m: m.group(1) + hook, "DRAM2 carve-out block", flags=re.S)
    helper = """
//
// r8s-woa: GetUsableMemoryRanges () walks the holes in array order and expects
// them sorted and disjoint. Sort by address (empty slots last) and merge overlaps.
//
STATIC
VOID
R8sSortAndMergeHoles (VOID)
{
  // A hole past the end of RAM would make the walk below add memory that isn't there.
  for (UINTN i = 0; i < ARRAY_SIZE (HoleRange); i++) {
    if (HoleRange[i].Address >= MemoryEnd || HoleRange[i].Length == 0) {
      HoleRange[i].Address = 0;
      HoleRange[i].Length  = 0;
    }
  }

  for (UINTN i = 0; i < ARRAY_SIZE (HoleRange); i++) {
    for (UINTN j = i + 1; j < ARRAY_SIZE (HoleRange); j++) {
      BOOLEAN Swap = (HoleRange[i].Address == 0 && HoleRange[j].Address != 0) ||
                     (HoleRange[j].Address != 0 && HoleRange[j].Address < HoleRange[i].Address);
      if (Swap) {
        EFI_MEMORY_RANGE Tmp = HoleRange[i];
        HoleRange[i] = HoleRange[j];
        HoleRange[j] = Tmp;
      }
    }
  }

  for (UINTN i = 0; i + 1 < ARRAY_SIZE (HoleRange); i++) {
    UINTN j = i + 1;
    while (j < ARRAY_SIZE (HoleRange) && HoleRange[j].Address != 0 && HoleRange[i].Address != 0 &&
           HoleRange[j].Address <= HoleRange[i].Address + HoleRange[i].Length) {
      UINT64 End = MAX (HoleRange[i].Address + HoleRange[i].Length, HoleRange[j].Address + HoleRange[j].Length);
      HoleRange[i].Length = End - HoleRange[i].Address;
      HoleRange[j].Address = 0;
      HoleRange[j].Length  = 0;
      j++;
    }
  }
}
"""
    c = sub_once(c, r"(\nEFI_STATUS\nGetMemoryHoles \(\)\n)", lambda m: helper + m.group(1),
                 "GetMemoryHoles definition")
    (dst / "RamManager.c").write_text(c)

    inf = (dst / "RamManagerLib.inf").read_text()
    inf = sub_once(inf, r"FILE_GUID\s*=\s*[0-9A-Fa-f-]+", "FILE_GUID                      = 6F7B5C2A-3E1D-4C8B-9A60-52E1D0B4A9C1",
                   "RamManagerLib FILE_GUID")
    if "MemoryMapHelperLib" not in inf:
        die("RamManagerLib.inf changed upstream")
    (dst / "RamManagerLib.inf").write_text(inf)


def display_bytes(w, h):
    size = w * h * 4
    return (size + 0xFFF) & ~0xFFF


def device_package(mu: Path, code: str, dev: dict):
    plat = mu / "Platforms/Samsung"
    src, dst = plat / "r8sPkg", plat / f"{code}Pkg"
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst)

    for f in list(dst.glob("r8s.*")):
        f.rename(dst / f.name.replace("r8s.", f"{code}.", 1))

    w, h = dev["framebuffer"]
    name, model = dev["name"], dev["model"]
    sku = f"{name.replace(' ', '_')}_{code}"
    guid = str(uuid.uuid5(uuid.NAMESPACE_URL, f"exynos990-windows/{code}")).upper()

    for f in dst.rglob("*"):
        if not f.is_file() or f.suffix.lower() not in (".dsc", ".fdf", ".inc", ".inf", ".py", ".dec", ".c", ".h"):
            continue
        t = f.read_text()
        t = t.replace("r8sPkg", f"{code}Pkg").replace("r8sPkg/r8s.fdf", f"{code}Pkg/{code}.fdf")
        if f.suffix == ".py":
            t = re.sub(r"\br8s\b", code, t)
        f.write_text(t)

    dsc = dst / f"{code}.dsc"
    t = dsc.read_text()
    t = sub_once(t, r"PLATFORM_NAME\s*=\s*r8s\b", f"PLATFORM_NAME                  = {code}", "PLATFORM_NAME")
    t = sub_once(t, r"PLATFORM_GUID\s*=\s*[0-9A-Fa-f-]+", f"PLATFORM_GUID                  = {guid}", "PLATFORM_GUID")
    t = sub_once(t, rf"FLASH_DEFINITION\s*=\s*{code}Pkg/r8s\.fdf", f"FLASH_DEFINITION               = {code}Pkg/{code}.fdf", "FLASH_DEFINITION")
    t = sub_once(t, r'PcdSmbiosSystemModel\|"[^"]*"', f'PcdSmbiosSystemModel|"{name}"', "SMBIOS model")
    t = sub_once(t, r'PcdSmbiosSystemRetailModel\|"[^"]*"', f'PcdSmbiosSystemRetailModel|"{model}"', "SMBIOS retail model")
    t = sub_once(t, r'PcdSmbiosSystemRetailSku\|"[^"]*"', f'PcdSmbiosSystemRetailSku|"{sku}"', "SMBIOS SKU")
    t = sub_once(t, r'PcdSmbiosSystemBoardModel\|"[^"]*"', f'PcdSmbiosSystemBoardModel|"{name}"', "SMBIOS board")
    t = sub_once(t, r"PcdFrameBufferWidth\|\d+", f"PcdFrameBufferWidth|{w}", "frame buffer width")
    t = sub_once(t, r"PcdFrameBufferHeight\|\d+", f"PcdFrameBufferHeight|{h}", "frame buffer height")
    t = sub_once(t, r"\n  r8s/AcpiTables\.inf", f"\n  {code}/AcpiTables.inf", "ACPI tables component")
    t = t.replace("Galaxy S20 FE", name)
    dsc.write_text(t)

    fdf = dst / f"{code}.fdf"
    t = fdf.read_text()
    t = sub_once(t, r"ACPITABLE r8s/AcpiTables\.inf", f"ACPITABLE {code}/AcpiTables.inf", "ACPI tables in FDF")
    fdf.write_text(t)

    mm = dst / "Library/MemoryMapLib/MemoryMapLib.c"
    t = mm.read_text()
    size = display_bytes(w, h)
    t = sub_once(t, r'\{"Display Reserved",\s*0xF1000000,\s*0x[0-9A-Fa-f]+,',
                 f'{{"Display Reserved",   0xF1000000, 0x{size:08X},', "Display Reserved")
    t = sub_once(t, r'\{"RAM Partition",\s*0x[0-9A-Fa-f]+,',
                 f'{{"RAM Partition",      0x{0xF1000000 + size:08X},', "RAM Partition")
    t = re.sub(r"// Panel 1080x2400[^\n]*\n", f"// Panel {w}x{h}, 4 bytes a pixel, rounded up to a page.\n", t)
    t = t.replace("Galaxy S20 FE (r8s, SM-G780F, S5E9830)", f"{name} ({code}, {model}, S5E9830)")
    mm.write_text(t)

    db = dst / "DeviceBuild.py"
    if not db.is_file() or f'"{code}Pkg/{code}.dsc"' not in db.read_text():
        die(f"{db} does not name {code}Pkg/{code}.dsc after renaming")


def acpi(mu: Path, code: str, dev: dict):
    acpi_root = mu / "Silicium-ACPI"
    src_inf = acpi_root / "Platforms/Samsung/r8s/AcpiTables.inf"
    sil = acpi_root / "Silicon/Samsung/R8sAcpi"
    if not src_inf.is_file() or not (sil / "DSDT.asl").is_file():
        die("r8s ACPI overlay missing")

    # One DSDT per touch controller. R8sAcpi/DSDT.asl is the Zinitix (r8s) one.
    sects = sil / "SecTs"
    sects.mkdir(exist_ok=True)
    t = (sil / "DSDT.asl").read_text()
    t = sub_once(t, r'(Device \(TSC0\)\s*\{\s*Name \(_HID, )"RWOA0003"', r'\1"RWOA0005"', "TSC0 _HID")
    t = t.replace("touch screen, Zinitix ZT7650 at I2C 0x20", "touch screen, Samsung LSI S6SY79A (sec_ts) at I2C 0x48")
    t = t.replace("Power: gpm21-0 (tsp_ldo_en).", "Power: S2DOS05 LDO2/3 (boot-on).")
    t = t.replace("Galaxy S20 FE (r8s)", "Galaxy S20 / S20+ / S20 Ultra (x1s, y2s, z3s)")
    (sects / "DSDT.asl").write_text(t)

    if code == "r8s":
        return
    dst_dir = acpi_root / "Platforms/Samsung" / code
    shutil.rmtree(dst_dir, ignore_errors=True)
    dst_dir.mkdir(parents=True)
    t = src_inf.read_text()
    if dev["touch"] == "sec_ts":
        t = sub_once(t, r"ASL\|R8sAcpi/DSDT\.aml", "ASL|R8sAcpi/SecTs/DSDT.aml", "DSDT binary")
    (dst_dir / "AcpiTables.inf").write_text(t)


def boot_config(mu: Path, code: str):
    cfg = mu / "Resources/Configs"
    src = cfg / "r8s.toml"
    if not src.is_file():
        die(f"{src} not found")
    if code != "r8s":
        t = src.read_text()
        t = sub_once(t, r'dtb\s*=\s*"Resources/DTBs/r8s\.dtb"', 'dtb            = "Resources/DTBs/r8s.dtb"', "boot image DTB")
        (cfg / f"{code}.toml").write_text(t)


def main():
    if len(sys.argv) != 3:
        die("usage: gen-device.py <Mu-Silicium dir> <codename>")
    mu, code = Path(sys.argv[1]).resolve(), sys.argv[2]
    devices = tomllib.loads((ROOT / "firmware/devices.toml").read_text())
    if code not in devices:
        die(f"unknown device {code!r}; known: {', '.join(devices)}")
    dev = devices[code]
    if dev["touch"] not in ("zinitix", "sec_ts"):
        die(f"{code}: unknown touch controller {dev['touch']!r}")

    ram_manager_lib(mu)
    acpi(mu, code, dev)
    if code != "r8s":
        device_package(mu, code, dev)
    boot_config(mu, code)
    print(f"gen-device: {code} ({dev['name']}, {dev['model']}) ready")


if __name__ == "__main__":
    main()
