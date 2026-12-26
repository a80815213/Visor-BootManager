/* vhdx_test.c - host unit tests for the read-only VHDX/VHD core.
 *
 * Build (host):
 *   cc -DVHDX_HOST_TEST -I src/include tests/vhdx/vhdx_test.c \
 *      src/vhdx/vhdx_core.c src/vhdx/vhdx_part.c -o vhdx_test
 * Run:
 *   python3 tests/vhdx/make_fixtures.py build/fixtures
 *   ./vhdx_test build/fixtures
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vhdx_core.h"

void *vhdx_host_alloc(UINTN size) { return malloc(size); }
void vhdx_host_free(void *ptr) { free(ptr); }

typedef struct {
    UINT8 *data;
    UINTN  size;
} membuf_t;

static int g_pass, g_fail;

#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static UINT8 *slurp(const char *path, UINTN *size_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    UINT8 *buf = (UINT8 *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(buf); return NULL; }
    *size_out = (UINTN)n;
    return buf;
}

static int mem_read(void *ctx, UINT64 off, void *out, UINTN len) {
    membuf_t *m = (membuf_t *)ctx;
    if (off > m->size || len > m->size - off) return -1;
    memcpy(out, m->data + off, len);
    return 0;
}

static void join_path(char *out, size_t cap, const char *dir, const char *name) {
    snprintf(out, cap, "%s/%s", dir, name);
}

/* Parent resolver: locator is UTF-16; fixtures use ASCII names in `dir`. */
typedef struct {
    const char *dir;
    int depth;
} parent_ctx_t;

static vhdx_disk_t *open_path(const char *path, parent_ctx_t *pctx, int *err);

static vhdx_disk_t *open_parent(void *ctx, const CHAR16 *locator) {
    parent_ctx_t *pc = (parent_ctx_t *)ctx;
    char name[260];
    size_t i = 0;
    while (locator[i] && i < sizeof(name) - 1) {
        name[i] = (char)(locator[i] & 0x7F);
        i++;
    }
    name[i] = 0;
    /* Only the basename is used in the test fixture directory. */
    char *base = strrchr(name, '\\');
    if (!base) base = strrchr(name, '/');
    base = base ? base + 1 : name;
    char path[512];
    join_path(path, sizeof(path), pc->dir, base);
    parent_ctx_t next = { pc->dir, pc->depth + 1 };
    if (next.depth > 8) return NULL;
    int err = 0;
    return open_path(path, &next, &err);
}

static vhdx_disk_t *open_path(const char *path, parent_ctx_t *pctx, int *err) {
    UINTN size = 0;
    UINT8 *data = slurp(path, &size);
    if (!data) { if (err) *err = VHDX_ERR_NOT_FOUND; return NULL; }
    /* Leak the buffer with the disk: fine for a short-lived test process. */
    membuf_t *m = (membuf_t *)malloc(sizeof(*m));
    m->data = data;
    m->size = size;
    vhdx_backend_t be = { m, mem_read, size };
    vhdx_disk_t *d = vhdx_open(&be, pctx ? open_parent : NULL, pctx, err);
    if (!d) free(data);
    return d;
}

static void test_image(const char *dir, const char *name, int expect_diff) {
    char path[512], rawpath[512];
    join_path(path, sizeof(path), dir, name);
    snprintf(rawpath, sizeof(rawpath), "%s.raw", path);

    UINTN raw_size = 0;
    UINT8 *raw = slurp(rawpath, &raw_size);
    CHECK(raw != NULL, "cannot read %s", rawpath);
    if (!raw) return;

    parent_ctx_t pctx = { dir, 0 };
    int err = 0;
    vhdx_disk_t *d = open_path(path, &pctx, &err);
    CHECK(d != NULL, "open %s failed err=%d", name, err);
    if (!d) { free(raw); return; }

    CHECK(vhdx_virtual_size(d) == raw_size, "%s size %llu != %llu", name,
          (unsigned long long)vhdx_virtual_size(d), (unsigned long long)raw_size);
    CHECK(vhdx_is_differencing(d) == expect_diff, "%s differencing flag", name);

    /* Full read. */
    UINT8 *out = (UINT8 *)malloc(raw_size + 1);
    int rc = vhdx_read(d, 0, out, raw_size);
    CHECK(rc == VHDX_OK, "%s full read rc=%d", name, rc);
    CHECK(memcmp(out, raw, raw_size) == 0, "%s full content mismatch", name);

    /* Unaligned chunked reads crossing block and sector boundaries. */
    memset(out, 0, raw_size);
    int ok = 1;
    UINT64 off = 0;
    UINTN step = 1000;
    while (off < raw_size) {
        UINTN n = (raw_size - off) < step ? (UINTN)(raw_size - off) : step;
        if (vhdx_read(d, off, out + off, n) != VHDX_OK) { ok = 0; break; }
        off += n;
        step = (step * 7 + 13) % 65537 + 1;
    }
    CHECK(ok, "%s chunked read failed", name);
    CHECK(ok && memcmp(out, raw, raw_size) == 0, "%s chunked content mismatch", name);

    /* A read starting inside a sector, one byte at a time, around the middle. */
    ok = 1;
    UINT64 mid = raw_size / 2 - 3;
    for (UINT64 i = 0; i < 64 && ok; i++) {
        UINT8 b = 0;
        if (vhdx_read(d, mid + i, &b, 1) != VHDX_OK || b != raw[mid + i]) ok = 0;
    }
    CHECK(ok, "%s byte-wise read mismatch", name);

    /* Out-of-range reads must fail. */
    UINT8 tmp[16];
    CHECK(vhdx_read(d, raw_size, tmp, 1) != VHDX_OK, "%s read at EOF accepted", name);
    CHECK(vhdx_read(d, raw_size - 4, tmp, 8) != VHDX_OK, "%s overrun accepted", name);

    vhdx_close(d);
    free(out);
    free(raw);
}

static void test_gpt(const char *dir) {
    char path[512];
    join_path(path, sizeof(path), dir, "gpt.vhdx");
    parent_ctx_t pctx = { dir, 0 };
    int err = 0;
    vhdx_disk_t *d = open_path(path, &pctx, &err);
    CHECK(d != NULL, "open gpt.vhdx err=%d", err);
    if (!d) return;

    vhdx_part_table_t pt;
    int rc = vhdx_part_parse(d, &pt);
    CHECK(rc == VHDX_OK, "part parse rc=%d", rc);
    CHECK(pt.is_gpt == 1, "not GPT");
    CHECK(pt.count == 2, "part count %d", (int)pt.count);
    if (pt.count == 2) {
        CHECK(pt.parts[0].is_esp == 1, "part 0 not ESP");
        CHECK(pt.parts[1].is_linux_root == 1, "part 1 not linux root");
        CHECK(pt.parts[1].is_esp == 0, "part 1 wrongly ESP");
        CHECK(strcmp((const char *)pt.parts[0].name, "EFI system") == 0 ||
              pt.parts[0].name[0] == 'E', "part 0 name");
        CHECK(pt.parts[0].first_lba == 2048 && pt.parts[0].last_lba == 4095,
              "part 0 range");
        CHECK(pt.parts[1].first_lba == 4096 && pt.parts[1].last_lba == 8191,
              "part 1 range");
        CHECK(pt.parts[1].unique_guid[0] == 0xB2 && pt.parts[1].unique_guid[15] == 0xB2,
              "part 1 unique guid");
        CHECK(vhdx_part_find_esp(&pt) == &pt.parts[0], "find_esp");
        CHECK(vhdx_part_find_linux_root(&pt) == &pt.parts[1], "find_linux_root");
    }
    vhdx_close(d);
}

static void test_failures(const char *dir) {
    /* Differencing disk with no parent resolver. */
    char path[512];
    join_path(path, sizeof(path), dir, "child.vhdx");
    int err = 0;
    vhdx_disk_t *d = open_path(path, NULL, &err);
    CHECK(d == NULL && err == VHDX_ERR_PARENT, "child without resolver err=%d", err);
    if (d) vhdx_close(d);

    /* Corrupted header copies -> checksum error. */
    UINTN size = 0;
    UINT8 *img = slurp(path, &size);
    CHECK(img != NULL, "slurp child for corruption test");
    if (img) {
        img[0x10000 + 100] ^= 0xFF;
        img[0x20000 + 100] ^= 0xFF;
        membuf_t m = { img, size };
        vhdx_backend_t be = { &m, mem_read, size };
        int e2 = 0;
        vhdx_disk_t *bad = vhdx_open(&be, open_parent, NULL, &e2);
        CHECK(bad == NULL && e2 == VHDX_ERR_CHECKSUM, "corrupt header err=%d", e2);
        if (bad) vhdx_close(bad);
        free(img);
    }

    /* Not a VHDX/VHD at all. */
    UINT8 junk[1024];
    memset(junk, 0x5A, sizeof(junk));
    membuf_t mj = { junk, sizeof(junk) };
    vhdx_backend_t bej = { &mj, mem_read, sizeof(junk) };
    int e3 = 0;
    vhdx_disk_t *j = vhdx_open(&bej, NULL, NULL, &e3);
    CHECK(j == NULL && e3 != VHDX_OK, "junk accepted (err=%d)", e3);
    if (j) vhdx_close(j);
    CHECK(vhdx_is_vhdx(&bej) == 0, "junk detected as vhdx");
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "fixtures";
    char listpath[512];
    join_path(listpath, sizeof(listpath), dir, "fixtures.txt");
    FILE *f = fopen(listpath, "r");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", listpath);
        return 2;
    }
    char name[256], kind[32];
    while (fscanf(f, "%255s %31s", name, kind) == 2) {
        if (strcmp(kind, "gpt") == 0) {
            test_gpt(dir);
        } else {
            test_image(dir, name, strcmp(kind, "diff") == 0);
        }
    }
    fclose(f);
    test_failures(dir);

    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
