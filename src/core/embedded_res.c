/* embedded_res.c - lookup helpers for resources embedded in the EFI image */
#include "efi_helpers.h"
#include "embedded_res.h"

static int res_path_eq(const char *res, const CHAR16 *path) {
    if (!res || !path) return 0;
    const char *a = res;
    const CHAR16 *b = path;
    if (*a == '\\' || *a == '/') a++;
    while (*b == '\\' || *b == '/') b++;
    while (*a && *b) {
        char ca = *a++;
        CHAR16 cb = *b++;
        if (ca == '/') ca = '\\';
        if (cb == L'/') cb = L'\\';
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= L'A' && cb <= L'Z') cb = (CHAR16)(cb + 32);
        if ((CHAR16)(UINT8)ca != cb) return 0;
    }
    while (*a == '\\' || *a == '/') a++;
    return *a == 0 && *b == 0;
}

const embedded_res_t *embedded_res_find(const CHAR16 *path) {
    if (!path || !path[0]) return NULL;
    for (int i = 0; i < g_embedded_res_count; i++) {
        const embedded_res_t *r = &g_embedded_resources[i];
        if (r->path && r->data && r->size && res_path_eq(r->path, path))
            return r;
    }
    return NULL;
}

void *embedded_res_copy(const CHAR16 *path, UINTN *size_out) {
    const embedded_res_t *r = embedded_res_find(path);
    if (!r) return NULL;
    void *copy = efi_allocate_pool(r->size);
    if (!copy) return NULL;
    CopyMem(copy, (void *)r->data, r->size);
    if (size_out) *size_out = r->size;
    return copy;
}
