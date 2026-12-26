#!/usr/bin/env python3
"""Build the single-file distribution bundle for Visor (x86_64).

Usage: python3 tools/make_bundle.py <visor_x64.efi> <out.zip>

The zip mirrors the ESP layout so extracting it at the root of an EFI System
Partition installs everything (binary, config, logo, all backgrounds, icons,
EfiFs filesystem drivers). The EFI binary itself already embeds defaults for
all of these, so copying only visor_x64.efi also works.
"""
import glob
import os
import sys
import zipfile

FIXED_TIME = (2024, 1, 1, 0, 0, 0)

README = """Visor boot manager - complete x86_64 bundle
==============================================

Extract the EFI/ folder to the root of your EFI System Partition (ESP):

    EFI/visor/visor_x64.efi            Visor itself
    EFI/visor/boot.conf                configuration (edit your entries here)
    EFI/visor/boot.conf.schema.json    editor schema for boot.conf
    EFI/visor/logo.png                 menu logo
    EFI/visor/backgrounds/*.png        wallpapers (default.png is the fallback)
    EFI/visor/icons/*.png              OS / power icons
    EFI/visor/drivers/*.efi            EfiFs filesystem drivers
    EFI/BOOT/BOOTX64.EFI               removable-path copy of Visor

Notes:
- visor_x64.efi already embeds boot.conf, logo, the default background, the
  icons and all EfiFs x64 drivers. Files in EFI/visor/ override the embedded
  copies, so you can copy just EFI/visor/visor_x64.efi and still get the full
  menu look and filesystem support.
- EFI/BOOT/BOOTX64.EFI is only needed to boot from a USB stick or when no
  firmware boot entry exists. Register EFI/visor/visor_x64.efi with efibootmgr
  or `visor install` otherwise.
- VHDX / VHD boot: add a `vdisk` entry in boot.conf (see docs/vhdx.md).
"""


def add_file(zf, arcname, disk_path, compress=True):
    zi = zipfile.ZipInfo(arcname.replace("\\", "/"), FIXED_TIME)
    zi.external_attr = 0o644 << 16
    zi.compress_type = zipfile.ZIP_DEFLATED if compress else zipfile.ZIP_STORED
    with open(disk_path, "rb") as f:
        zf.writestr(zi, f.read())


def main():
    if len(sys.argv) != 3:
        sys.stderr.write(__doc__)
        return 2
    efi, out_zip = sys.argv[1], sys.argv[2]
    if not os.path.isfile(efi):
        sys.stderr.write("bundle: EFI binary not found: %s\n" % efi)
        return 1
    os.makedirs(os.path.dirname(os.path.abspath(out_zip)), exist_ok=True)

    files = [
        ("EFI/visor/visor_x64.efi", efi),
        ("EFI/BOOT/BOOTX64.EFI", efi),
        ("EFI/visor/boot.conf", "boot.conf.example"),
        ("EFI/visor/boot.conf.schema.json", "docs/boot.conf.schema.json"),
        ("EFI/visor/logo.png", "assets/logo.png"),
    ]
    for p in sorted(glob.glob("assets/backgrounds/*.png")):
        files.append(("EFI/visor/backgrounds/" + os.path.basename(p), p))
    for p in sorted(glob.glob("assets/icons/*.png")):
        files.append(("EFI/visor/icons/" + os.path.basename(p), p))
    for p in sorted(glob.glob("drivers/efifs/*.efi")):
        files.append(("EFI/visor/drivers/" + os.path.basename(p), p))

    with zipfile.ZipFile(out_zip, "w") as zf:
        zi = zipfile.ZipInfo("README.txt", FIXED_TIME)
        zi.external_attr = 0o644 << 16
        zi.compress_type = zipfile.ZIP_DEFLATED
        zf.writestr(zi, README)
        for arc, disk in files:
            if not os.path.isfile(disk):
                sys.stderr.write("bundle: missing %s (skipped)\n" % disk)
                continue
            add_file(zf, arc, disk, compress=not arc.lower().endswith((".png", ".efi")))
    print("bundle: %s (%d bytes, %d entries)" %
          (out_zip, os.path.getsize(out_zip), len(zipfile.ZipFile(out_zip).namelist())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
