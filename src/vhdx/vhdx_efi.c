/* vhdx_efi.c - UEFI file backend and parent-chain resolution for vhdx_core. */
#include "vhdx_internal.h"

/* Read exactly len bytes at offset through the open EFI file handle. */
static int efi_read_at(void *ctx, UINT64 offset, void *buf, UINTN len) {
    vhdx_efi_file_t *vf = (vhdx_efi_file_t *)ctx;
    EFI_FILE_PROTOCOL *fh = vf->file->handle;
    UINT8 *p = (UINT8 *)buf;

    if (EFI_ERROR(fh->SetPosition(fh, offset))) return VHDX_ERR_IO;
    while (len) {
        UINTN chunk = len > 0x100000 ? 0x100000 : len;
        UINTN got = chunk;
        EFI_STATUS s = fh->Read(fh, &got, p);
        if (EFI_ERROR(s) || got == 0) return VHDX_ERR_IO;
        p += got;
        len -= got;
    }
    return VHDX_OK;
}

static void copy16(CHAR16 *dst, const CHAR16 *src, UINTN cap) {
    UINTN i = 0;
    if (!cap) return;
    while (src && src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

/* Collapse duplicate backslashes into dst; returns 0 when the path does not
 * fit. Forward slashes become backslashes. */
static int normalize_path(CHAR16 *dst, const CHAR16 *src, UINTN cap) {
    UINTN o = 0;
    if (!src || !src[0] || !cap) return 0;
    for (UINTN i = 0; src[i]; i++) {
        CHAR16 c = src[i] == L'/' ? L'\\' : src[i];
        if (c == L'\\' && o > 0 && dst[o - 1] == L'\\') continue;
        if (o + 1 >= cap) return 0;
        dst[o++] = c;
    }
    dst[o] = 0;
    return 1;
}

/* Directory part of a normalized path, including its trailing backslash.
 * "\vhdx\win.vhdx" -> "\vhdx\", "\win.vhdx" -> "\". */
static void path_dir(CHAR16 *dst, const CHAR16 *path, UINTN cap) {
    INTN last = -1;
    for (UINTN i = 0; path[i]; i++)
        if (path[i] == L'\\') last = (INTN)i;
    if (last < 0) { dst[0] = 0; return; }
    UINTN n = (UINTN)last + 1;
    if (n >= cap) n = cap - 1;
    for (UINTN i = 0; i < n; i++) dst[i] = path[i];
    dst[n] = 0;
}

static const CHAR16 *path_basename(const CHAR16 *path) {
    const CHAR16 *base = path;
    for (const CHAR16 *p = path; *p; p++)
        if (*p == L'\\') base = p + 1;
    return base;
}

static vhdx_efi_file_t *alloc_vf(void) {
    vhdx_efi_file_t *vf = (vhdx_efi_file_t *)efi_allocate_pool(sizeof(vhdx_efi_file_t));
    if (!vf) return NULL;
    ZeroMem(vf, sizeof(*vf));
    return vf;
}

static void init_vf(vhdx_efi_file_t *vf, efi_file_t *f, int owns_root,
                    const CHAR16 *path, const CHAR16 *uuid, int depth) {
    vf->file = f;
    vf->owns_root = owns_root;
    vf->size = efi_file_size(f->handle);
    copy16(vf->path, path, VHDX_PATH_MAX);
    path_dir(vf->dir, vf->path, VHDX_PATH_MAX);
    copy16(vf->uuid, uuid ? uuid : L"", 64);
    vf->depth = depth;
}

/* Open path on one volume handle; the returned efi_file_t owns the root. */
static efi_file_t *open_on_volume(EFI_HANDLE volume, CHAR16 *path) {
    EFI_FILE_PROTOCOL *root = efi_open_volume_root(volume);
    if (!root) return NULL;
    EFI_FILE_PROTOCOL *h = NULL;
    EFI_STATUS s = root->Open(root, &h, path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(s) || !h) {
        root->Close(root);
        return NULL;
    }
    efi_file_t *f = (efi_file_t *)efi_allocate_pool(sizeof(efi_file_t));
    if (!f) {
        h->Close(h);
        root->Close(root);
        return NULL;
    }
    f->root = root;
    f->handle = h;
    f->volume = volume;
    return f;
}

/* Open a file on an already-open root without taking another root reference. */
static efi_file_t *open_on_root(EFI_FILE_PROTOCOL *root, EFI_HANDLE volume, CHAR16 *path) {
    EFI_FILE_PROTOCOL *h = NULL;
    if (EFI_ERROR(root->Open(root, &h, path, EFI_FILE_MODE_READ, 0)) || !h)
        return NULL;
    efi_file_t *f = (efi_file_t *)efi_allocate_pool(sizeof(efi_file_t));
    if (!f) {
        h->Close(h);
        return NULL;
    }
    f->root = root;
    f->handle = h;
    f->volume = volume;
    return f;
}

/* Try one candidate path on the child's volume root (and then any volume). */
static vhdx_efi_file_t *open_related(vhdx_efi_file_t *child, const CHAR16 *cand) {
    CHAR16 norm[VHDX_PATH_MAX];
    if (!cand || !cand[0] || !normalize_path(norm, cand, VHDX_PATH_MAX)) return NULL;

    efi_file_t *f = open_on_root(child->file->root, child->file->volume, norm);
    int owns = 0;
    if (!f) {
        f = efi_fopen_uuid(norm, child->uuid[0] ? child->uuid : NULL);
        owns = 1;
    }
    if (!f) return NULL;

    vhdx_efi_file_t *vf = alloc_vf();
    if (!vf) {
        if (owns) efi_fclose(f);
        else f->handle->Close(f->handle);
        efi_free_pool(f);
        return NULL;
    }
    init_vf(vf, f, owns, norm, child->uuid, child->depth + 1);
    return vf;
}

static vhdx_disk_t *efi_open_parent(void *ctx, const CHAR16 *locator) {
    vhdx_efi_file_t *child = (vhdx_efi_file_t *)ctx;
    if (!locator || !locator[0] || child->depth >= VHDX_MAX_DEPTH) return NULL;

    CHAR16 loc[VHDX_PATH_MAX];
    if (!normalize_path(loc, locator, VHDX_PATH_MAX)) return NULL;
    const CHAR16 *base = path_basename(loc);

    CHAR16 cand[VHDX_PATH_MAX];
    const CHAR16 *tries[4];
    UINTN ntries = 0;
    if (loc[0] == L'\\') tries[ntries++] = loc;

    /* child->dir + locator (relative to the child's directory) */
    CHAR16 rel[VHDX_PATH_MAX];
    const CHAR16 *loc_rel = loc[0] == L'\\' ? loc + 1 : loc;
    if (child->dir[0]) {
        if (loc_rel[0]) {
            UINTN n = 0;
            while (child->dir[n] && n + 1 < VHDX_PATH_MAX) { rel[n] = child->dir[n]; n++; }
            UINTN k = 0;
            while (loc_rel[k] && n + 1 < VHDX_PATH_MAX) rel[n++] = loc_rel[k++];
            rel[n] = 0;
            tries[ntries++] = rel;
        }
        /* child->dir + basename(locator) */
        UINTN n = 0;
        while (child->dir[n] && n + 1 < VHDX_PATH_MAX) { cand[n] = child->dir[n]; n++; }
        UINTN k = 0;
        while (base[k] && n + 1 < VHDX_PATH_MAX) cand[n++] = base[k++];
        cand[n] = 0;
        tries[ntries++] = cand;
    }
    if (base[0] && base[0] != L'\\') tries[ntries++] = base;

    for (UINTN i = 0; i < ntries; i++) {
        vhdx_efi_file_t *pvf = open_related(child, tries[i]);
        if (!pvf) continue;
        int perr = 0;
        vhdx_disk_t *pd = vhdx_efi_open_disk(pvf, &perr);
        if (pd) return pd;
        /* keep the failed attempt's file closed */
        if (pvf->owns_root) efi_fclose(pvf->file);
        else {
            pvf->file->handle->Close(pvf->file->handle);
            efi_free_pool(pvf->file);
        }
        efi_free_pool(pvf);
    }
    return NULL;
}

vhdx_efi_file_t *vhdx_efi_open(CHAR16 *path, EFI_HANDLE volume_hint, CHAR16 *uuid,
                               int depth) {
    if (!path || !path[0]) return NULL;
    CHAR16 norm[VHDX_PATH_MAX];
    if (!normalize_path(norm, path, VHDX_PATH_MAX)) return NULL;

    efi_file_t *f = NULL;
    if (volume_hint) f = open_on_volume(volume_hint, norm);
    if (!f) f = efi_fopen_uuid(norm, uuid && uuid[0] ? uuid : NULL);
    if (!f) return NULL;

    vhdx_efi_file_t *vf = alloc_vf();
    if (!vf) {
        efi_fclose(f);
        return NULL;
    }
    init_vf(vf, f, 1, norm, uuid, depth);
    return vf;
}

vhdx_disk_t *vhdx_efi_open_disk(vhdx_efi_file_t *vf, int *err) {
    vhdx_backend_t be;
    be.ctx = vf;
    be.read_at = efi_read_at;
    be.size = vf->size;
    return vhdx_open(&be, efi_open_parent, vf, err);
}

void vhdx_efi_close(vhdx_efi_file_t *vf) {
    if (!vf) return;
    if (vf->file) {
        if (vf->file->handle) vf->file->handle->Close(vf->file->handle);
        if (vf->owns_root && vf->file->root) vf->file->root->Close(vf->file->root);
        efi_free_pool(vf->file);
    }
    efi_free_pool(vf);
}
