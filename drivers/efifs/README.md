# EfiFs filesystem drivers (x86_64)

These drivers are embedded into `visor_x64.efi` (and shipped in the full
bundle under `EFI/visor/drivers/`) so Visor can read kernels, initrds and VHDX
images from non-FAT filesystems such as ext4, btrfs, XFS or NTFS.

- Source: `IO-ZetZor/EfiFs` release `diskcache-2`
  (`https://github.com/IO-ZetZor/EfiFs/releases/download/diskcache-2/<name>_x64.efi`)
- SHA-256 values match the pinned table in `install.sh` (`efifs_sha256_for`).

| Driver | SHA-256 |
| --- | --- |
| btrfs_x64.efi | b7a3c8bbd8a4119509d542d99458c373bb168153f28b43789e9f0d08e31905b1 |
| exfat_x64.efi | cbf1a24c06477a499a971ab20347e83950a4225108ef7358a81745a68a40d119 |
| ext2_x64.efi | fd15b631b6f3a5aaed58a342afc508531a2eb89c0ce62ea788f9635ed23e9d82 |
| f2fs_x64.efi | b93b16389ecec7effa9e1a108399cd81fbb27c461d4ea4ec7a0d748b9a72cc44 |
| hfsplus_x64.efi | 2eb25767bc83353b4db78ba85bf98264e13086017ca6c69bbc588619b215f422 |
| jfs_x64.efi | f662593a3dcb5a89df9887a9e23a9ad6a296f15e5a18faed61aced11b6770186 |
| nilfs2_x64.efi | 19ffb1ae97a6ba18b79cce1b6d805b0ada9b5e5c6b4e05329d405f00fd79b354 |
| ntfs_x64.efi | a4e7bb1dda242788cfd1e99d5c35c43662ee7cec9b548a78114b33eb2f95c3cf |
| reiserfs_x64.efi | d81592f1cbee4276c5e49329e73fecff3e21eec08c52e06c32a2a54f2233c7b6 |
| ufs2_x64.efi | a7a960c0e86261eb675f39c791f25c120aa97d8dd3cd3308d68c31e0ef48a9b5 |
| xfs_x64.efi | 5cf2a3cbdd09f7aa7ef61d222cb6f7d017a3b392b8bbd778f72a24c7dacf6b90 |
| zfs_x64.efi | ec1abd7fd8d9686a92ba0fdbe9a170f8a44d76b5a59a6bcf1e9aed793f69465f |

Drivers on the ESP (`\EFI\visor\drivers\*.efi`) always take precedence; an
embedded copy of a driver is only loaded when no same-named file exists on
the ESP.
