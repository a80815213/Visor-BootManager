/* vhdx_discover.c - add boot entries for *.vhdx / *.vhd images on the volumes. */
#include "vhdx_internal.h"
#include "config_internal.h"
#include "vhdx.h"

static int vd_ends_with_ci(const CHAR16 *s, const CHAR16 *suf) {
    UINTN n = efi_strlen16((CHAR16 *)s);
    UINTN m = efi_strlen16((CHAR16 *)suf);
    if (n < m) return 0;
    for (UINTN i = 0; i < m; i++) {
        CHAR16 a = s[n - m + i], b = suf[i];
        if (a >= L'A' && a <= L'Z') a = (CHAR16)(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = (CHAR16)(b - L'A' + L'a');
        if (a != b) return 0;
    }
    return 1;
}

static int vd_is_disk_name(const CHAR16 *name) {
    if (name[0] == L'.' || name[0] == L'~') return 0;
    return vd_ends_with_ci(name, L".vhdx") || vd_ends_with_ci(name, L".vhd");
}

static int vd_name_is_windows(const CHAR16 *name) {
    for (UINTN i = 0; name[i]; i++) {
        CHAR16 a = name[i];
        if (a >= L'A' && a <= L'Z') a = (CHAR16)(a - L'A' + L'a');
        if (a == L'w' && (name[i + 1] == L'i' || name[i + 1] == L'I') &&
            (name[i + 2] == L'n' || name[i + 2] == L'N')) return 1;
    }
    return 0;
}

static int vd_skip_dir(const CHAR16 *name) {
    static const CHAR16 *skip[] = {
        L"EFI", L"System Volume Information", L"$RECYCLE.BIN", L"Windows",
        L"Program Files", L"Program Files (x86)", L"ProgramData", L"Users",
        L"PerfLogs", L"Recovery", L"$WinREAgent", L"$Windows.~BT", L"$Windows.~WS",
        NULL
    };
    for (int i = 0; skip[i]; i++)
        if (text_eq_ci((CHAR16 *)name, skip[i])) return 1;
    return 0;
}

static void vd_strip_ext(CHAR16 *out, UINTN cap, const CHAR16 *name) {
    UINTN n = efi_strlen16((CHAR16 *)name);
    if (n >= 5 && vd_ends_with_ci(name, L".vhdx")) n -= 5;
    else if (n >= 4 && vd_ends_with_ci(name, L".vhd")) n -= 4;
    if (n >= cap) n = cap - 1;
    for (UINTN i = 0; i < n; i++) out[i] = name[i];
    out[n] = 0;
}

static void add_vdisk_entry(config_t *config, const CHAR16 *full, const CHAR16 *file,
                            EFI_HANDLE volume) {
    for (boot_entry_t *e = config->entries; e; e = e->next) {
        if (e->vdisk_path && text_eq_ci(e->vdisk_path, full)) return;
    }

    CHAR16 disp[128];
    vd_strip_ext(disp, 128, file);
    int win = vd_name_is_windows(disp) ? 1 : 0;

    CHAR16 *ename = efi_strdup(disp);
    CHAR16 *epath = efi_strdup((CHAR16 *)full);
    if (!ename || !epath) {
        if (ename) efi_free_pool(ename);
        if (epath) efi_free_pool(epath);
        return;
    }
    boot_entry_t *e = config_add_entry(config, ename, NULL, NULL, NULL, NULL, NULL,
                                       win, 0, 0);
    if (!e) {
        efi_free_pool(ename);
        efi_free_pool(epath);
        return;
    }
    e->vdisk_path = epath;
    e->hp_volume = volume;
    e->vhdx_ostype = 0;
    efi_log(L"vhdx: found virtual disk entry");
    efi_log(epath);
}

static void scan_dir_handle(config_t *config, EFI_FILE_PROTOCOL *root, EFI_HANDLE vol,
                            EFI_FILE_PROTOCOL *d, const CHAR16 *prefix, int depth,
                            int *found) {
    CHAR16 name[128];
    int is_dir = 0;
    while (efi_read_dirent(d, name, 128, &is_dir)) {
        CHAR16 full[VHDX_PATH_MAX];
        if (is_dir) {
            if (depth <= 0 || vd_skip_dir(name)) continue;
            if (prefix[0])
                SPrint(full, sizeof(full), L"%s\\%s", prefix, name);
            else
                SPrint(full, sizeof(full), L"\\%s", name);
            EFI_FILE_PROTOCOL *sub = efi_open_dir(root, full);
            if (!sub) continue;
            scan_dir_handle(config, root, vol, sub, full, depth - 1, found);
            sub->Close(sub);
            continue;
        }
        if (!vd_is_disk_name(name)) continue;
        if (prefix[0])
            SPrint(full, sizeof(full), L"%s\\%s", prefix, name);
        else
            SPrint(full, sizeof(full), L"\\%s", name);
        add_vdisk_entry(config, full, name, vol);
        (*found)++;
    }
}

static void scan_vhdx_dir(config_t *config, EFI_FILE_PROTOCOL *root, EFI_HANDLE vol,
                          const CHAR16 *dir, int depth, int *found) {
    EFI_FILE_PROTOCOL *d = efi_open_dir(root, (CHAR16 *)dir);
    if (!d) return;
    scan_dir_handle(config, root, vol, d, dir, depth, found);
    d->Close(d);
}

void vhdx_scan_entries(config_t *config, int quick) {
    static const CHAR16 *dirs[] = {
        L"\\vhdx", L"\\VHDX", L"\\V-SYSTEM", L"\\v-system", L"\\images",
        L"\\IMAGES", L"\\vhd", L"\\VHD", L"\\VMs", NULL
    };
    UINTN nvol = 0;
    EFI_HANDLE *vols = efi_locate_handle_buffer(&gEfiSimpleFileSystemProtocolGuid, &nvol);
    if (!vols || nvol == 0) {
        if (vols) efi_free_pool(vols);
        return;
    }

    int found = 0;
    for (UINTN v = 0; v < nvol; v++) {
        if (!scope_wants_volume(quick, vols[v])) continue;
        EFI_FILE_PROTOCOL *root = efi_open_volume_root(vols[v]);
        if (!root) continue;
        scan_dir_handle(config, root, vols[v], root, L"", 0, &found);
        for (int i = 0; dirs[i]; i++)
            scan_vhdx_dir(config, root, vols[v], dirs[i], 2, &found);
        root->Close(root);
    }
    efi_free_pool(vols);

    { CHAR16 m[64]; SPrint(m, sizeof(m), L"vhdx: scan found %d virtual disk(s)", found);
      efi_log(m); }
}
