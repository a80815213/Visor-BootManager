/* vhdx_boot.c - boot Windows / Linux systems stored inside a VHDX / VHD.
 *
 * Flow:
 *   1. open the VHDX (parent chains resolved on the same volume)
 *   2. parse its GPT / MBR, locate the EFI System Partition
 *   3. install the VHDX as a read-only BlockIo disk and connect it, so the
 *      firmware mounts the ESP (and any filesystem with a driver) natively
 *   4. either
 *        - EFI-stub kernel: read kernel + initrd from the virtual ESP, pass
 *          root=PARTUUID=... (and vhdxroot=... for the initramfs hook) and
 *          StartImage the kernel, or
 *        - chainload the ESP's boot loader (bootmgfw.efi, shim/grub,
 *          systemd-boot, BOOTX64.EFI) through a real device path.
 */
#include "vhdx_internal.h"
#include "linux_internal.h"
#include "vhdx.h"

/* ------------------------------------------------------------ helpers */

static int vhdx_ends_with_ci(const CHAR16 *s, const CHAR16 *suffix) {
    UINTN n = efi_strlen16((CHAR16 *)s);
    UINTN m = efi_strlen16((CHAR16 *)suffix);
    if (n < m) return 0;
    for (UINTN i = 0; i < m; i++) {
        CHAR16 a = s[n - m + i], b = suffix[i];
        if (a >= L'A' && a <= L'Z') a = (CHAR16)(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = (CHAR16)(b - L'A' + L'a');
        if (a != b) return 0;
    }
    return 1;
}

static int vhdx_contains_ci(const CHAR16 *s, const CHAR16 *needle) {
    UINTN m = efi_strlen16((CHAR16 *)needle);
    if (!m) return 1;
    for (UINTN i = 0; s[i]; i++) {
        UINTN k = 0;
        while (k < m && s[i + k]) {
            CHAR16 a = s[i + k], b = needle[k];
            if (a >= L'A' && a <= L'Z') a = (CHAR16)(a - L'A' + L'a');
            if (b >= L'A' && b <= L'Z') b = (CHAR16)(b - L'A' + L'a');
            if (a != b) break;
            k++;
        }
        if (k == m) return 1;
    }
    return 0;
}

/* On-disk GUID bytes (mixed-endian) -> "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx". */
static void vhdx_guid_str(const UINT8 raw[16], CHAR16 out[37]) {
    static const CHAR16 hex[] = L"0123456789abcdef";
    static const UINT8 order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    UINTN o = 0;
    for (UINTN i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = L'-';
        UINT8 b = raw[order[i]];
        out[o++] = hex[b >> 4];
        out[o++] = hex[b & 0xF];
    }
    out[o] = 0;
}

/* True when `cmdline` already has a whitespace-separated token starting with
 * `prefix` (case-insensitive). */
static int cmdline_has_param(const CHAR16 *cmdline, const CHAR16 *prefix) {
    if (!cmdline) return 0;
    UINTN pl = efi_strlen16((CHAR16 *)prefix);
    UINTN i = 0;
    while (cmdline[i]) {
        while (cmdline[i] == L' ' || cmdline[i] == L'\t') i++;
        UINTN start = i;
        while (cmdline[i] && cmdline[i] != L' ' && cmdline[i] != L'\t') i++;
        if (i - start >= pl) {
            UINTN k = 0;
            while (k < pl) {
                CHAR16 a = cmdline[start + k], b = prefix[k];
                if (a >= L'A' && a <= L'Z') a = (CHAR16)(a - L'A' + L'a');
                if (b >= L'A' && b <= L'Z') b = (CHAR16)(b - L'A' + L'a');
                if (a != b) break;
                k++;
            }
            if (k == pl) return 1;
        }
    }
    return 0;
}

/* Append " token" to *cmdline (which may be NULL). *owned says whether the
 * current buffer is ours to release; the old buffer is only freed when it is.
 * Returns 1 on success. */
static int cmdline_add_param(CHAR16 **cmdline, int *owned, const CHAR16 *token) {
    UINTN old_len = *cmdline ? efi_strlen16(*cmdline) : 0;
    UINTN add_len = efi_strlen16((CHAR16 *)token);
    UINTN total = old_len + (old_len ? 1 : 0) + add_len;
    CHAR16 *buf = (CHAR16 *)efi_allocate_pool((total + 1) * sizeof(CHAR16));
    if (!buf) return 0;
    UINTN o = 0;
    if (*cmdline) {
        for (UINTN i = 0; i < old_len; i++) buf[o++] = (*cmdline)[i];
        buf[o++] = L' ';
    }
    for (UINTN i = 0; i < add_len; i++) buf[o++] = token[i];
    buf[o] = 0;
    if (*cmdline && owned && *owned) efi_free_pool(*cmdline);
    *cmdline = buf;
    if (owned) *owned = 1;
    return 1;
}

static int loader_rank(const CHAR16 *name) {
    if (!vhdx_ends_with_ci(name, L".efi")) return 0;
    if (vhdx_ends_with_ci(name, L"bootmgfw.efi")) return 100;
    if (vhdx_contains_ci(name, L"shim")) return 90;
    if (vhdx_contains_ci(name, L"grub")) return 80;
    if (vhdx_contains_ci(name, L"systemd-boot")) return 70;
    if (vhdx_ends_with_ci(name, L"bootx64.efi") ||
        vhdx_ends_with_ci(name, L"bootaa64.efi") ||
        vhdx_ends_with_ci(name, L"bootriscv64.efi")) return 60;
    if (vhdx_contains_ci(name, L"refind")) return 50;
    return 0;
}

#if defined(__aarch64__)
#define VHDX_ARCH_BOOT_EFI L"\\EFI\\BOOT\\BOOTAA64.EFI"
#define VHDX_ARCH_GRUB     L"grubaa64.efi"
#elif defined(__riscv) && __riscv_xlen == 64
#define VHDX_ARCH_BOOT_EFI L"\\EFI\\BOOT\\BOOTRISCV64.EFI"
#define VHDX_ARCH_GRUB     L"grubriscv64.efi"
#else
#define VHDX_ARCH_BOOT_EFI L"\\EFI\\BOOT\\BOOTX64.EFI"
#define VHDX_ARCH_GRUB     L"grubx64.efi"
#endif

static int entry_is_windows_vdisk(const boot_entry_t *entry) {
    if (entry->vhdx_ostype == 1) return 1;
    if (entry->vhdx_ostype == 2) return 0;
    if (entry->type == 1) return 1;
    if (entry->vdisk_path && (vhdx_contains_ci(entry->vdisk_path, L"win")))
        return 1;
    if (entry->name && (vhdx_contains_ci(entry->name, L"windows") ||
                        vhdx_contains_ci(entry->name, L"win ")))
        return 1;
    return 0;
}

/* ----------------------------------------------------- loading helpers */

/* Load an EFI image with a device path pinned to the virtual volume, with
 * buffer-only fallbacks. */
static EFI_STATUS vhdx_load_image(EFI_HANDLE vol, CHAR16 *path, UINT8 *buf,
                                  UINTN size, EFI_HANDLE *out) {
    EFI_STATUS s = EFI_NOT_FOUND;
    EFI_DEVICE_PATH *dp = efi_make_file_path(vol, path);
    if (dp) {
        if (buf && size)
            s = BS->LoadImage(FALSE, IH, dp, buf, size, out);
        if (EFI_ERROR(s))
            s = BS->LoadImage(FALSE, IH, dp, NULL, 0, out);
        efi_free_pool(dp);
    }
    if (EFI_ERROR(s) && buf && size)
        s = BS->LoadImage(FALSE, IH, NULL, buf, size, out);
    return s;
}

/* Read a file from any of the virtual volumes. */
static efi_file_buffer_t *load_from_virtual(vhdx_vdisk_t *vd, CHAR16 *path,
                                            EFI_HANDLE *vol_out) {
    for (UINTN i = 0; i < vd->volume_count; i++) {
        efi_file_buffer_t *b = efi_load_file_on_handle(vd->volumes[i], path);
        if (b) {
            if (vol_out) *vol_out = vd->volumes[i];
            return b;
        }
    }
    return NULL;
}

static int file_on_virtual(vhdx_vdisk_t *vd, CHAR16 *path, EFI_HANDLE *vol_out) {
    for (UINTN i = 0; i < vd->volume_count; i++) {
        EFI_FILE_PROTOCOL *root = efi_open_volume_root(vd->volumes[i]);
        if (!root) continue;
        int found = efi_file_exists_root(root, path);
        root->Close(root);
        if (found) {
            if (vol_out) *vol_out = vd->volumes[i];
            return 1;
        }
    }
    return 0;
}

/* Pick a loader from the virtual ESP when no explicit path was configured.
 * Returns an allocated path (pool) or NULL. */
static CHAR16 *find_chainload_path(vhdx_vdisk_t *vd, int windows, EFI_HANDLE *vol_out) {
    static const CHAR16 *win_first[] = {
        L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",
        VHDX_ARCH_BOOT_EFI,
        L"\\EFI\\BOOT\\bootx64.efi",
        NULL
    };
    static const CHAR16 *linux_first[] = {
        VHDX_ARCH_BOOT_EFI,
        L"\\EFI\\BOOT\\bootx64.efi",
        L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",
        NULL
    };
    static const CHAR16 *vendors[] = {
        L"\\EFI\\fedora\\", L"\\EFI\\ubuntu\\", L"\\EFI\\debian\\", L"\\EFI\\arch\\",
        L"\\EFI\\cachyos\\", L"\\EFI\\manjaro\\", L"\\EFI\\opensuse\\", L"\\EFI\\kali\\",
        L"\\EFI\\gentoo\\", L"\\EFI\\void\\", L"\\EFI\\centos\\", L"\\EFI\\rocky\\",
        L"\\EFI\\almalinux\\", L"\\EFI\\redhat\\", L"\\EFI\\systemd\\", L"\\EFI\\grub\\",
        L"\\EFI\\grub2\\", L"\\EFI\\refind\\", L"\\EFI\\Microsoft\\Boot\\", NULL
    };
    static const CHAR16 *names[] = {
        L"bootmgfw.efi", L"shimx64.efi", L"shimaa64.efi", L"shimriscv64.efi",
        L"grubx64.efi", L"grubaa64.efi", L"grubriscv64.efi",
        L"systemd-bootx64.efi", L"systemd-bootaa64.efi", L"systemd-bootriscv64.efi",
        L"refind_x64.efi", L"refind_aa64.efi", L"bootx64.efi", L"bootaa64.efi",
        L"bootriscv64.efi", NULL
    };

    const CHAR16 **first = windows ? win_first : linux_first;
    for (int i = 0; first[i]; i++) {
        if (file_on_virtual(vd, (CHAR16 *)first[i], vol_out))
            return efi_strdup((CHAR16 *)first[i]);
    }
    for (int v = 0; vendors[v]; v++) {
        for (int n = 0; names[n]; n++) {
            CHAR16 path[VHDX_PATH_MAX];
            SPrint(path, sizeof(path), L"%s%s", vendors[v], names[n]);
            if (file_on_virtual(vd, path, vol_out))
                return efi_strdup(path);
        }
    }

    /* Last resort: scan \EFI\<vendor>\ for the best-ranked loader. */
    for (UINTN i = 0; i < vd->volume_count; i++) {
        EFI_FILE_PROTOCOL *root = efi_open_volume_root(vd->volumes[i]);
        if (!root) continue;
        EFI_FILE_PROTOCOL *efi = efi_open_dir(root, L"\\EFI");
        if (!efi) { root->Close(root); continue; }
        CHAR16 sub[128];
        int is_dir = 0;
        CHAR16 best[VHDX_PATH_MAX];
        int best_rank = 0;
        while (efi_read_dirent(efi, sub, 128, &is_dir)) {
            if (!is_dir) continue;
            CHAR16 dirpath[160];
            SPrint(dirpath, sizeof(dirpath), L"\\EFI\\%s", sub);
            EFI_FILE_PROTOCOL *d = efi_open_dir(root, dirpath);
            if (!d) continue;
            CHAR16 name[128];
            int fdir = 0;
            while (efi_read_dirent(d, name, 128, &fdir)) {
                if (fdir) continue;
                int rank = loader_rank(name);
                if (rank > best_rank) {
                    best_rank = rank;
                    SPrint(best, sizeof(best), L"\\EFI\\%s\\%s", sub, name);
                }
            }
            d->Close(d);
        }
        efi->Close(efi);
        root->Close(root);
        if (best_rank > 0) {
            if (vol_out) *vol_out = vd->volumes[i];
            return efi_strdup(best);
        }
    }
    return NULL;
}

/* --------------------------------------------------------- boot modes */

static EFI_STATUS vhdx_chainload(boot_entry_t *entry, vhdx_vdisk_t *vd, int windows) {
    EFI_HANDLE vol = NULL;
    CHAR16 *path = NULL;

    if (entry->kernel_path) {
        /* Explicit loader path inside the VHDX ESP. */
        if (file_on_virtual(vd, entry->kernel_path, &vol))
            path = efi_strdup(entry->kernel_path);
    }
    if (!path) path = find_chainload_path(vd, windows, &vol);
    if (!path || !vol) {
        efi_log(L"ERROR: vhdx: no EFI boot loader found on the virtual ESP");
        efi_print(L"No boot loader inside the VHDX ESP\r\n");
        if (path) efi_free_pool(path);
        return EFI_NOT_FOUND;
    }

    { CHAR16 m[VHDX_PATH_MAX + 48];
      SPrint(m, sizeof(m), L"vhdx: chainloading %s", path); efi_log(m); }

    efi_file_buffer_t *buf = efi_load_file_on_handle(vol, path);
    EFI_HANDLE image = NULL;
    EFI_STATUS s = vhdx_load_image(vol, path, buf ? (UINT8 *)buf->data : NULL,
                                   buf ? buf->size : 0, &image);
    if (buf) {
        if (buf->data) efi_free_pool(buf->data);
        efi_free_pool(buf);
    }
    if (EFI_ERROR(s) || !image) {
        CHAR16 m[96];
        SPrint(m, sizeof(m), L"ERROR: vhdx: LoadImage failed (status=0x%lx)", (long)s);
        efi_log(m);
        if (s == EFI_SECURITY_VIOLATION || s == EFI_ACCESS_DENIED) {
            efi_log(L"ERROR: Secure Boot rejected the image inside the VHDX");
            efi_print(L"Secure Boot rejected the VHDX boot loader\r\n");
        } else {
            efi_print(L"LoadImage failed\r\n");
        }
        efi_free_pool(path);
        return s;
    }
    efi_free_pool(path);

    efi_log(L"vhdx: StartImage() - handing control to the VHDX boot loader");
    efi_log_close();
    return BS->StartImage(image, NULL, NULL);
}

static EFI_STATUS vhdx_boot_kernel(boot_entry_t *entry, vhdx_efi_file_t *vf,
                                   vhdx_part_table_t *pt, vhdx_vdisk_t *vd) {
    EFI_STATUS status;
    EFI_HANDLE vol = NULL;

    efi_file_buffer_t *kernel = load_from_virtual(vd, entry->kernel_path, &vol);
    if (!kernel || !kernel->data || kernel->size < 0x40) {
        efi_log(L"ERROR: vhdx: kernel not found inside the virtual ESP");
        efi_log(entry->kernel_path);
        efi_print(L"Kernel not found inside the VHDX\r\n");
        if (kernel) {
            if (kernel->data) efi_free_pool(kernel->data);
            efi_free_pool(kernel);
        }
        return EFI_NOT_FOUND;
    }
    UINT8 *kdata = (UINT8 *)kernel->data;
    UINTN ksize = kernel->size;
    int is_pe = kdata[0] == 'M' && kdata[1] == 'Z';

    int sb = efi_secure_boot_enabled();
    int shim = efi_shim_verify(kdata, ksize);
    if (shim == 0) {
        efi_log(L"ERROR: vhdx: SHIM_LOCK verification failed - refusing to boot");
        efi_print(L"Secure Boot: image verification failed\r\n");
        efi_free_pool(kernel->data);
        efi_free_pool(kernel);
        return EFI_SECURITY_VIOLATION;
    }
    if (shim == 1) efi_log(L"secure: image verified via SHIM_LOCK");

    CHAR16 *cmdline = NULL;
    int cmdline_owned = 0;
    status = luks_effective_cmdline(entry, &cmdline, &cmdline_owned);
    if (EFI_ERROR(status)) {
        efi_free_pool(kernel->data);
        efi_free_pool(kernel);
        return status;
    }

    /* root=PARTUUID=... of the Linux root partition inside the VHDX. */
    vhdx_part_t *root = vhdx_part_find_linux_root(pt);
    if (root && !cmdline_has_param(cmdline, L"root=")) {
        CHAR16 guid[37], token[64];
        vhdx_guid_str(root->unique_guid, guid);
        SPrint(token, sizeof(token), L"root=PARTUUID=%s", guid);
        if (cmdline_add_param(&cmdline, &cmdline_owned, token)) {
            efi_log(L"vhdx: appended root=PARTUUID= for the VHDX root partition");
        }
    }

    /* vhdxroot=... so the initramfs hook (vhdx-nbd) can remap the VHDX after
     * ExitBootServices. Uses the host partition UUID and the VHDX path. */
    if (!cmdline_has_param(cmdline, L"vhdxroot=")) {
        CHAR16 *host_uuid = vf->file->volume ? efi_handle_partition_uuid(vf->file->volume) : NULL;
        if (host_uuid) {
            CHAR16 path_unix[VHDX_PATH_MAX];
            UINTN n = 0;
            if (vf->path[0] != L'\\' && n + 1 < VHDX_PATH_MAX) path_unix[n++] = L'/';
            for (UINTN i = 0; vf->path[i] && n + 1 < VHDX_PATH_MAX; i++)
                path_unix[n++] = vf->path[i] == L'\\' ? L'/' : vf->path[i];
            path_unix[n] = 0;
            CHAR16 token[VHDX_PATH_MAX + 96];
            SPrint(token, sizeof(token), L"vhdxroot=PARTUUID=%s:%s", host_uuid, path_unix);
            if (cmdline_add_param(&cmdline, &cmdline_owned, token))
                efi_log(L"vhdx: appended vhdxroot= for the initramfs hook");
            efi_free_pool(host_uuid);
        } else {
            efi_log(L"vhdx: host partition has no GPT UUID - add vhdxroot= to cmdline manually");
        }
    }

    /* initrd from the virtual ESP. */
    efi_file_buffer_t *initrd = NULL;
    EFI_HANDLE initrd_handle = NULL;
    if (entry->initrd_path) {
        initrd = load_from_virtual(vd, entry->initrd_path, NULL);
        if (initrd && initrd->data && initrd->size) {
            initrd_handle = initrd_register(initrd->data, initrd->size);
            if (!initrd_handle) {
                efi_log(L"ERROR: vhdx: initrd LoadFile2 registration failed");
                status = EFI_DEVICE_ERROR;
                goto cleanup;
            }
        } else {
            efi_log(L"WARN: vhdx: initrd not found inside the VHDX - continuing without it");
            efi_log(entry->initrd_path);
            if (initrd) {
                if (initrd->data) efi_free_pool(initrd->data);
                efi_free_pool(initrd);
                initrd = NULL;
            }
        }
    }

    if (!is_pe) {
        efi_log(L"ERROR: vhdx: kernel is not an EFI stub image (PE) - cannot start it");
        efi_print(L"Not an EFI-stub kernel\r\n");
        status = EFI_UNSUPPORTED;
        goto cleanup;
    }

#if defined(__x86_64__)
    if (sb && shim != 1) {
        efi_log(L"ERROR: vhdx: Secure Boot on but kernel inside VHDX is unverifiable - refusing");
        efi_print(L"Secure Boot: refusing unverified kernel\r\n");
        status = EFI_SECURITY_VIOLATION;
        goto cleanup;
    }
#endif

    { CHAR16 d[192]; SPrint(d, sizeof(d), L"vhdx: cmdline=[%s]",
                            cmdline ? cmdline : L""); efi_log(d); }

    EFI_HANDLE kh = NULL;
    status = vhdx_load_image(vol, entry->kernel_path, kdata, ksize, &kh);
    if (EFI_ERROR(status) || !kh) {
        CHAR16 m[96];
        SPrint(m, sizeof(m), L"ERROR: vhdx: kernel LoadImage failed (status=0x%lx)", (long)status);
        efi_log(m);
        efi_print(L"LoadImage failed\r\n");
        goto cleanup;
    }

    if (cmdline) {
        EFI_LOADED_IMAGE *li = NULL;
        if (!EFI_ERROR(BS->HandleProtocol(kh, &gEfiLoadedImageProtocolGuid, (void **)&li)) && li) {
            li->LoadOptions = cmdline;
            li->LoadOptionsSize = (UINT32)((efi_strlen16(cmdline) + 1) * sizeof(CHAR16));
        }
    }

    /* The kernel was read into memory; release the source copy. */
    efi_free_pool(kernel->data);
    efi_free_pool(kernel);
    kernel = NULL;

    efi_log(L"vhdx: StartImage() - handing control to the kernel inside the VHDX");
    efi_log_close();
    status = BS->StartImage(kh, NULL, NULL);
    { CHAR16 m[80]; SPrint(m, sizeof(m), L"vhdx: kernel StartImage returned 0x%lx", (long)status);
      efi_log(m); }
    BS->UnloadImage(kh);

cleanup:
    if (initrd_handle) initrd_unregister(initrd_handle);
    if (initrd) {
        if (initrd->data) efi_free_pool(initrd->data);
        efi_free_pool(initrd);
    }
    if (kernel) {
        if (kernel->data) efi_free_pool(kernel->data);
        efi_free_pool(kernel);
    }
    if (cmdline && cmdline_owned) efi_free_pool(cmdline);
    return status;
}

/* ------------------------------------------------------------- entry */

int vhdx_entry_uses_vdisk(const boot_entry_t *entry) {
    return entry && entry->vdisk_path && entry->vdisk_path[0];
}

EFI_STATUS vhdx_boot_entry(boot_entry_t *entry, EFI_SYSTEM_TABLE *st) {
    (void)st;
    if (!vhdx_entry_uses_vdisk(entry)) return EFI_INVALID_PARAMETER;

    efi_log(L"vhdx: booting from virtual disk");
    efi_log(entry->vdisk_path);

    vhdx_efi_file_t *vf = vhdx_efi_open(entry->vdisk_path, entry->hp_volume,
                                        entry->uuid, 0);
    if (!vf) {
        efi_log(L"ERROR: vhdx: cannot open the VHDX file");
        efi_log(entry->vdisk_path);
        efi_print(L"VHDX file not found\r\n");
        return EFI_NOT_FOUND;
    }

    int err = 0;
    vhdx_disk_t *disk = vhdx_efi_open_disk(vf, &err);
    if (!disk) {
        CHAR16 m[96];
        SPrint(m, sizeof(m), L"ERROR: vhdx: open failed (err=%d)", err);
        efi_log(m);
        efi_print(L"Cannot open the VHDX image\r\n");
        return EFI_DEVICE_ERROR;
    }

    { CHAR16 m[128];
      SPrint(m, sizeof(m), L"vhdx: %d MiB, sector %d, block %d KiB%s",
             (int)(vhdx_virtual_size(disk) >> 20), (int)vhdx_sector_size(disk),
             (int)(vhdx_block_size(disk) >> 10),
             vhdx_is_differencing(disk) ? L", differencing" : L"");
      efi_log(m); }

    vhdx_part_table_t pt;
    int prc = vhdx_part_parse(disk, &pt);
    if (prc != VHDX_OK) {
        efi_log(L"ERROR: vhdx: no GPT / MBR partition table found");
        efi_print(L"No partition table in the VHDX\r\n");
        return EFI_NOT_FOUND;
    }
    vhdx_part_t *esp = vhdx_part_find_esp(&pt);
    if (!esp) {
        efi_log(L"ERROR: vhdx: no EFI System Partition inside the VHDX");
        efi_print(L"No EFI System Partition in the VHDX\r\n");
        return EFI_NOT_FOUND;
    }
    { CHAR16 m[128];
      SPrint(m, sizeof(m), L"vhdx: ESP at LBA %d-%d (%d MiB)",
             (int)esp->first_lba, (int)esp->last_lba,
             (int)(((esp->last_lba - esp->first_lba + 1) * pt.sector_size) >> 20));
      efi_log(m); }

    vhdx_vdisk_t *vd = vhdx_vdisk_attach(disk);
    if (!vd) {
        efi_log(L"ERROR: vhdx: could not install the virtual disk");
        efi_print(L"Virtual disk setup failed\r\n");
        return EFI_DEVICE_ERROR;
    }
    vhdx_vdisk_connect(vd);
    if (vd->volume_count == 0) {
        efi_log(L"ERROR: vhdx: firmware did not mount any volume of the virtual disk");
        efi_print(L"The firmware could not mount the VHDX\r\n");
        return EFI_DEVICE_ERROR;
    }

    if (entry->kernel_path)
        return vhdx_boot_kernel(entry, vf, &pt, vd);
    return vhdx_chainload(entry, vd, entry_is_windows_vdisk(entry));
}
