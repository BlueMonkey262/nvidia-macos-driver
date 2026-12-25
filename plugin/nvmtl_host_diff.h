/* nvmtl_host_diff.h - a caller's pages and the GPU's copy of them, kept the same by moving only the bytes that changed.
   A buffer over the caller's memory that the GPU cannot reach has two copies. They were made equal by copying all of it in
   before a submission and all of it out after it, and both undo work of others: Metal lets an app write one part of a
   buffer while the GPU still uses another part, so
   - the copy out put old bytes over what the app had written in the meantime, and
   - the copy in, with a submission still running, put old bytes over what the GPU had just written.
   Here a third copy, `last`, holds what both sides agreed on. A byte of the caller that differs from it was written by the
   app and goes in; a byte of the GPU's copy that differs from it was written by the GPU and goes out. Bytes, not words: the
   neighbours may be in use by the other side at that moment. Both sides changing one byte is the app's own race.
   Pure C, proved by tools/test_host_diff.c. A zeroed struct is ready to use. */
#ifndef NVMTL_HOST_DIFF_H
#define NVMTL_HOST_DIFF_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#ifdef __APPLE__
#include <os/lock.h>
typedef os_unfair_lock nvmtl_hd_lock;
#define nvmtl_hd_take os_unfair_lock_lock
#define nvmtl_hd_give os_unfair_lock_unlock
#else
#include <pthread.h>
typedef pthread_mutex_t nvmtl_hd_lock;   /* all zero is a ready mutex on Linux */
#define nvmtl_hd_take pthread_mutex_lock
#define nvmtl_hd_give pthread_mutex_unlock
#endif

typedef struct { uint8_t *last; size_t size; int filled; nvmtl_hd_lock lock; } nvmtl_host_diff;
#define NVMTL_HD_PAGE 4096u

/* 1 when the third copy exists (made here the first time), so submissions may overlap; 0 without the memory for it: the
   copies below are then whole ones and the caller has to keep submissions apart. */
static inline int nvmtl_host_diff_ready(nvmtl_host_diff *d, size_t n)
{
    nvmtl_hd_take(&d->lock);
    if (!d->last && n) {
        void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p != MAP_FAILED) { d->last = p; d->size = n; d->filled = 0; }
    }
    const int ok = d->last && d->size == n;
    nvmtl_hd_give(&d->lock);
    return ok;
}
static inline void nvmtl_host_diff_drop(nvmtl_host_diff *d)
{
    if (d->last) munmap(d->last, d->size);
    d->last = NULL; d->size = 0; d->filled = 0;
}
/* Every byte of `from` that differs from `last` goes to `to` and into `last`. Each byte of `from` is read once: it may
   change meanwhile, and what is stored has to be what `last` remembers. Returns the number of bytes moved. */
static inline size_t nvmtl_hd_merge(uint8_t *to, const uint8_t *from, uint8_t *last, size_t n)
{
    size_t moved = 0, i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t now, was; memcpy(&now, from + i, 8); memcpy(&was, last + i, 8);
        const uint64_t x = now ^ was;
        if (!x) continue;
        memcpy(last + i, &now, 8);
        /* a zero byte in x is a byte that stayed the same: only without one may the whole word be stored */
        if (!((x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull)) { memcpy(to + i, &now, 8); moved += 8; continue; }
        uint8_t b[8], c[8]; memcpy(b, &now, 8); memcpy(c, &x, 8);
        for (int k = 0; k < 8; k++) if (c[k]) { ((volatile uint8_t *)to)[i + k] = b[k]; moved++; }
    }
    for (; i < n; i++) { const uint8_t v = ((const volatile uint8_t *)from)[i]; if (v != last[i]) { ((volatile uint8_t *)to)[i] = v; last[i] = v; moved++; } }
    return moved;
}
/* Before a submission: what the app wrote goes to the GPU's copy. */
static inline size_t nvmtl_host_diff_in(nvmtl_host_diff *d, void *gpu, const void *host, size_t n)
{
    size_t moved = 0;
    if (!nvmtl_host_diff_ready(d, n)) { memcpy(gpu, host, n); return n; }
    nvmtl_hd_take(&d->lock);
    if (!d->filled) { memcpy(d->last, host, n); memcpy(gpu, d->last, n); d->filled = 1; moved = n; }
    else for (size_t at = 0; at < n; at += NVMTL_HD_PAGE) {
        const size_t c = n - at < NVMTL_HD_PAGE ? n - at : NVMTL_HD_PAGE;
        if (memcmp((const uint8_t *)host + at, d->last + at, c)) moved += nvmtl_hd_merge((uint8_t *)gpu + at, (const uint8_t *)host + at, d->last + at, c);
    }
    nvmtl_hd_give(&d->lock);
    return moved;
}
/* After a submission: what the GPU wrote goes to the app. The GPU's copy may be memory that is slow to read, so each page is
   read once, into a buffer. */
static inline size_t nvmtl_host_diff_out(nvmtl_host_diff *d, const void *gpu, void *host, size_t n)
{
    size_t moved = 0;
    nvmtl_hd_take(&d->lock);
    if (!d->last || d->size != n || !d->filled) { nvmtl_hd_give(&d->lock); memcpy(host, gpu, n); return n; }
    uint8_t page[NVMTL_HD_PAGE];
    for (size_t at = 0; at < n; at += NVMTL_HD_PAGE) {
        const size_t c = n - at < NVMTL_HD_PAGE ? n - at : NVMTL_HD_PAGE;
        memcpy(page, (const uint8_t *)gpu + at, c);
        if (memcmp(page, d->last + at, c)) moved += nvmtl_hd_merge((uint8_t *)host + at, page, d->last + at, c);
    }
    nvmtl_hd_give(&d->lock);
    return moved;
}
#endif
