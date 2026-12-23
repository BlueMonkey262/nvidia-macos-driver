// test_nvv_image.c core.img: loads the image the way NVRMVolta.kext does, but into an ordinary Linux process, far away from
// where it was linked, and asks the core which cards it knows. No card and no driver is touched.
//   cc -O1 -Wall -Ikexts/NVRMVolta -o /tmp/t tools/test_nvv_image.c && /tmp/t core.img
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "nvv_image.h"
static const char *names[4096];
static void missing(uint64_t i) { printf("FAIL: the core called %s\n", names[i]); exit(1); }
static int fails;
static int quiet(uint32_t level, const char *f, ...) { (void)level; (void)f; return 0; }
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
int main(int argc, char **argv)
{
    int fd = open(argv[1], O_RDONLY); struct stat st; if (argc < 2 || fd < 0 || fstat(fd, &st)) return 2;
    const uint8_t *f = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0); const struct nvv_header *h = (const void *)f;
    CHECK(nvv_header_ok(h, st.st_size), "header");
    CHECK(!nvv_header_ok(h, st.st_size / 2), "a cut-off file must be refused");
    struct nvv_header bad = *h; bad.fix64At = ~0ull - 8; CHECK(!nvv_header_ok(&bad, st.st_size), "a table outside the file must be refused");
    uint8_t *im = mmap((void *)0x7a0012340000, h->memSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (im == MAP_FAILED) { perror("mmap"); return 2; }
    memcpy(im, f + NVV_BODY_AT, h->bodySize);
    uint64_t r = nvv_move(h, im, (uint64_t)im, (const void *)(f + h->fix32At), (const void *)(f + h->fix64At));
    CHECK(r == 0, "moving stopped at place %llu", (unsigned long long)r);
    // every outside function becomes a small stub that names itself
    uint8_t *stub = mmap(0, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct nvv_import *have = calloc(h->nImports, sizeof *have); const char *n = (const char *)f + h->importsAt, *end = (const char *)f + st.st_size;
    for (uint64_t i = 0; i < h->nImports; i++, n = nvv_next(n, end)) {
        uint8_t *s = stub + 32 * i; names[i] = n; s[0] = 0x48; s[1] = 0xbf; memcpy(s + 2, &i, 8);          // mov rdi, i
        void *m = missing; s[10] = 0x48; s[11] = 0xb8; memcpy(s + 12, &m, 8); s[20] = 0xff; s[21] = 0xe0;  // jmp missing
        have[i] = (struct nvv_import){ n, strcmp(n, "nv_printf") ? (void *)s : (void *)quiet };
    }
    const char *miss; CHECK(!nvv_bind_imports(h, im, names[0], end, have, h->nImports - 1, &miss) && miss, "a missing function must stop the load");
    CHECK(nvv_bind_imports(h, im, names[0], end, have, h->nImports, &miss), "binding: %s", miss ? miss : "?");
    int64_t sup = nvv_find(f + h->exportsAt, end, h->nExports, "rm_is_supported_pci_device"), nam = nvv_find(f + h->exportsAt, end, h->nExports, "rm_get_device_name");
    CHECK(sup > 0 && nam > 0 && nvv_find(f + h->exportsAt, end, h->nExports, "rm_nonsense") < 0, "looking functions up");
    if (fails) return 1;
    uint8_t (*supported)(uint8_t, uint8_t, uint16_t, uint16_t, uint16_t, uint16_t, uint8_t) = (void *)(im + sup);
    const char *(*devname)(uint16_t, uint16_t, uint16_t) = (void *)(im + nam);
    static const struct { uint16_t dev, sub; int want; } t[] = { { 0x1db4, 0x1214, 1 }, { 0x1db1, 0x1212, 1 }, { 0x15f8, 0x118f, 1 }, { 0x2204, 0, 1 }, { 0x0100, 0, 0 } };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        int ok = supported(3, 2, 0x10de, t[i].dev, 0x10de, t[i].sub, 1); const char *s = devname(t[i].dev, 0x10de, t[i].sub);
        printf("10de:%04x supported=%d \"%s\"\n", t[i].dev, ok, s ? s : "-");
        CHECK(ok == t[i].want, "10de:%04x", t[i].dev);
    }
    printf("%d failed\n", fails); return fails != 0;
}
