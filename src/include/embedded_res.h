/* embedded_res.h - resources compiled into the Visor EFI binary.
 *
 * The build embeds a default set of files (boot.conf, logo, default
 * background, icons, filesystem drivers) so a single visor_x64.efi works on a
 * bare ESP without copying \EFI\visor\* alongside it. Files present on the ESP
 * always win; embedded copies are only a fallback.
 */
#ifndef EMBEDDED_RES_H
#define EMBEDDED_RES_H

#include <efi.h>

typedef struct {
    const char  *path;      /* virtual ESP path, ASCII, e.g. "\\EFI\\visor\\logo.png" */
    const UINT8 *data;
    UINTN        size;
    int          is_driver; /* 1 for embedded filesystem drivers */
} embedded_res_t;

extern const embedded_res_t g_embedded_resources[];
extern const int g_embedded_res_count;

/* Find an embedded resource by ESP path (case-insensitive, '/' or '\\'). */
const embedded_res_t *embedded_res_find(const CHAR16 *path);

/* Pool-allocated copy of an embedded resource's bytes, or NULL. Caller frees
 * the result with efi_free_pool(). */
void *embedded_res_copy(const CHAR16 *path, UINTN *size_out);

#endif /* EMBEDDED_RES_H */
