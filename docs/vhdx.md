# Booting from VHDX / VHD images

This fork of Visor adds native, read-only VHDX and VHD support to the boot
manager itself (no external Rust helper binary, no extra EFI driver to load).
A VHDX image can hold a full Windows installation or a Linux ESP/kernel, and
Visor exposes it as a temporary read-only virtual block device while booting.

Supported image formats:

- VHDX fixed, dynamic, and differencing disks (logical sector sizes 512 and 4K)
- Legacy VHD fixed and dynamic disks
- GPT and MBR partition tables inside the image

## Configuration

Add an entry to `boot.conf`:

```ini
entry "Windows 11 (VHDX)" {
    vdisk  /vhdx/windows11.vhdx
    # parent /vhdx/base.vhdx      # optional parent for differencing disks
    # ostype auto                 # auto | windows | linux
    # kernel /EFI/linux/vmlinuz   # optional, Linux EFI-stub path inside image
    # initrd /EFI/linux/initrd    # optional, with kernel
}
```

- `vdisk` (alias `vhdx`) is the image path on the volume that holds
  `boot.conf`. Relative paths are resolved against the directory of
  `boot.conf`.
- `parent` overrides parent-disk lookup for differencing disks. By default the
  parent is resolved from the image's own `parent_filename` metadata, looking
  in the same directory and relative to the child image.
- `ostype` chooses the chainload strategy: `windows` prefers
  `\EFI\Microsoft\Boot\bootmgfw.efi`, `linux` prefers `\EFI\BOOT\BOOTX64.EFI`
  and distribution loaders (`shimx64.efi`, `grubx64.efi`,
  `systemd-bootx64.efi`, ...). `auto` decides from the entry name and the
  detected partitions.
- `kernel` / `initrd` boot a Linux EFI-stub kernel stored inside the image.
  If `root=` is missing, Visor appends
  `root=PARTUUID=<unique GUID of the image's Linux root partition>`.
  If `vhdxroot=` is missing, Visor appends
  `vhdxroot=PARTUUID=<host partition UUID>:<image path>` so an initramfs hook
  can re-attach the image after `ExitBootServices`.

Images placed in the root of a scanned volume or in `\vhdx`, `\VHDX`,
`\v-system`, `\V-SYSTEM`, `\images`, `\IMAGES`, `\vhd`, `\VHD`, or `\VMs` are
detected automatically and appear as boot entries.

## How it works

1. Visor opens the VHDX/VHD file through the firmware's file system protocol
   and parses the VHDX headers, region table, metadata, and BAT in C
   (`src/vhdx/vhdx_core.c`).
2. The partition table inside the image is parsed (`src/vhdx/vhdx_part.c`) to
   locate the ESP (or a Linux root partition).
3. Visor installs a read-only `EFI_BLOCK_IO_PROTOCOL` instance backed by the
   image (`src/vhdx/vhdx_blockio.c`) and calls `ConnectController` so the
   firmware mounts the virtual disk's file systems.
4. Visor loads and starts the boot loader found on the virtual ESP
   (`src/vhdx/vhdx_boot.c`), or boots a Linux EFI-stub kernel directly.

Writes are rejected with `EFI_WRITE_PROTECTED`; the image is never modified.

## Linux guests: the `vhdxroot=` hand-off

UEFI block I/O disappears when the OS calls `ExitBootServices`. Windows keeps
using the image because its own storport/vhdx stack takes over, but a Linux
kernel cannot see the VHDX after that point unless its initramfs re-attaches
it. The `vhdxroot=PARTUUID=<host-partition>:<path>` parameter added by Visor
is intended for an initramfs hook (for example one based on `qemu-nbd` /
`vhdx-nbd`) that opens the image from the host partition and maps it to the
root device. Without such a hook, booting a Linux userspace stored inside a
VHDX will fail at mount-root time even though the kernel and initrd loaded
correctly.

## Limitations

- Read-only: Visor never writes to the image; guest writes are rejected.
- Differencing disks with a missing or unreadable parent fail with a clear
  error before any boot attempt.
- Images must live on a file system the firmware can read (FAT32, or another
  file system with an installed UEFI driver).
- Boot entries are discovered with a bounded scan depth; very large image
  files take longer to open because the BAT and metadata are validated first.
