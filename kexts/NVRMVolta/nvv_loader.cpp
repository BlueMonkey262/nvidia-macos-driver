/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvv_loader.cpp: puts the image of mkimage.py into the kernel and connects it with the macOS layer.
 *
 * The image is read into ordinary wired kernel memory and runs right there; mkimage.py made it independent of its address. IOKit
 * hands out memory without the right to execute, so the page table entries of the code are changed here (execute on, write off).
 */
#include "nv-xnu.h"
#include "nvv_image.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/vnode.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <kern/thread.h>

#define VLOG(fmt, ...) do { kprintf("NVRM-volta: " fmt "\n", ##__VA_ARGS__); IOLog("NVRM-volta: " fmt "\n", ##__VA_ARGS__); } while (0)

extern "C" {
extern const char  nvv_export_names[];
extern void       *nvv_export_slots[];
int  vn_rdwr(enum uio_rw, vnode_t, caddr_t, int, off_t, enum uio_seg, int, kauth_cred_t, int *, proc_t);
void mp_rendezvous_no_intrs(void (*)(void *), void *);
unsigned long long ml_phys_read_double_64(addr64_t);
void ml_phys_write_double_64(addr64_t, unsigned long long);
#define NVV_FUNC(n) void nvv_import_##n(void) __asm("_" #n);
#define NVV_DATA(n, room) extern const char nvv_datum_##n[] __asm("_" #n);
#include "nvv_imports.inc"
#undef NVV_FUNC
#undef NVV_DATA
}

#define NVV_FUNC(n) { #n, (void *)nvv_import_##n },
#define NVV_DATA(n, room)
static const nvv_import kImports[] = {
#include "nvv_imports.inc"
};
#undef NVV_FUNC
#undef NVV_DATA
// Sizes of the layer's variables as nv.h, os-interface.h and nv_xnu_stubs.cpp declare them; nv_parms ends at its NULL entry.
static size_t datumBytes(const char *n)
{
    if (!strcmp(n, "os_page_size") || !strcmp(n, "os_page_mask") || !strcmp(n, "os_max_page_size") || !strcmp(n, "nvidia_caps_root")) return 8;
    if (!strcmp(n, "nv_parms")) return 16;
    return 1;
}
#define NVV_FUNC(n)
#define NVV_DATA(n, room) { #n, nvv_datum_##n, 0, room },
static const nvv_datum kData[] = {
#include "nvv_imports.inc"
};
#undef NVV_FUNC
#undef NVV_DATA

// ---- the second stack ----
struct NvvStack { nvidia_stack_t s; NvvStack *next; };
static NvvStack *gFree;
static IOSimpleLock *gStackLock;
static const unsigned kStacks = 96;      // taken at load, so an interrupt or a timer never has to allocate
static bool stacksInit()
{
    gStackLock = IOSimpleLockAlloc();
    for (unsigned i = 0; gStackLock && i < kStacks; i++) {
        NvvStack *n = (NvvStack *)IOMallocAligned(sizeof *n, 16);
        if (!n) return false;
        bzero(n, sizeof *n); n->next = gFree; gFree = n;
    }
    return gStackLock != NULL;
}
extern "C" nvidia_stack_t *nvv_stack_get(void)
{
    IOInterruptState is = IOSimpleLockLockDisableInterrupt(gStackLock);
    NvvStack *n = gFree; if (n) gFree = n->next;
    IOSimpleLockUnlockEnableInterrupt(gStackLock, is);
    if (!n) {   // more callers at once than ever expected; only a thread that may sleep gets here
        n = (NvvStack *)IOMallocAligned(sizeof *n, 16);
        if (!n) panic("NVRM-volta: no memory for the driver core's stack");
        bzero(n, sizeof *n);
    }
    n->s.size = (NvU32)sizeof n->s.stack;
    n->s.top = n->s.stack + sizeof n->s.stack;
    return &n->s;
}
extern "C" void nvv_stack_put(nvidia_stack_t *s)
{
    NvvStack *n = (NvvStack *)s;
    IOInterruptState is = IOSimpleLockLockDisableInterrupt(gStackLock);
    n->next = gFree; gFree = n;
    IOSimpleLockUnlockEnableInterrupt(gStackLock, is);
}

// ---- page tables ----
static const uint64_t kPresent = 1, kWrite = 2, kLarge = 1ull << 7, kNX = 1ull << 63, kFrame = 0x000ffffffffff000ull;

static uint64_t gFlushAt, gFlushBytes;
static void flushHere(void *) { for (uint64_t a = gFlushAt; a < gFlushAt + gFlushBytes; a += 4096) __asm__ volatile("invlpg (%0)" :: "r"(a) : "memory"); }

// Makes every page of [at, at + bytes) code: execute on, write off. dry only looks. Returns how many 4 KiB pages were as expected.
static uint64_t makeCode(uint64_t at, uint64_t bytes, bool dry)
{
    uint64_t cr3, done = 0; __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    for (uint64_t a = at; a < at + bytes; a += 4096) {
        uint64_t table = cr3 & kFrame, e = 0; int shift = 39;
        for (; shift > 12; shift -= 9) {
            e = ml_phys_read_double_64(table + ((a >> shift) & 511) * 8);
            if (!(e & kPresent) || (shift < 39 && (e & kLarge)) || (e & kNX)) break;    // a missing, large or never-code level: not handled
            table = e & kFrame;
        }
        if (shift > 12) { VLOG("page table level %d for 0x%llx is 0x%llx", shift, a, e); break; }
        const uint64_t at4 = table + ((a >> 12) & 511) * 8; e = ml_phys_read_double_64(at4);
        if (!(e & kPresent)) { VLOG("page 0x%llx is not present", a); break; }
        if (!dry) ml_phys_write_double_64(at4, e & ~(kNX | kWrite));
        done++;
    }
    return done;
}

// ---- loading ----
static bool readAll(vnode_t vp, vfs_context_t ctx, void *to, uint64_t at, uint64_t bytes)
{
    while (bytes) {
        const int n = bytes > (8u << 20) ? (8 << 20) : (int)bytes; int resid = 0;
        if (vn_rdwr(UIO_READ, vp, (caddr_t)to, n, (off_t)at, UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) || resid) return false;
        to = (char *)to + n; at += (uint64_t)n; bytes -= (uint64_t)n;
    }
    return true;
}

struct FileImage {
    vfs_context_t ctx; vnode_t vp; uint64_t size;
    FileImage() : ctx(vfs_context_create(NULL)), vp(NULL), size(0) {}
    ~FileImage() { if (vp) vnode_close(vp, FREAD, ctx); if (ctx) vfs_context_rele(ctx); }
    int open(const char *path)
    {
        const int err = vnode_open(path, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx); if (err) { vp = NULL; return err; }
        struct vnode_attr va; VATTR_INIT(&va); VATTR_WANTED(&va, va_data_size); VATTR_WANTED(&va, va_uid); VATTR_WANTED(&va, va_mode);
        if (vnode_getattr(vp, &va, ctx)) return EIO;
        if (va.va_uid != 0 || (va.va_mode & 022)) { VLOG("%s must belong to root and be writable by root only", path); return EPERM; }
        size = va.va_data_size; return 0;
    }
};

extern "C" bool nvv_desktop_failed(void)
{
    FileImage f; char c[2] = {0};
    if (f.open(NVV_TRIES_PATH) || !f.size || !readAll(f.vp, f.ctx, c, 0, f.size > 1 ? 2 : 1)) return false;
    return c[0] >= '1' && c[0] <= '9' && (c[0] >= '2' || (c[1] >= '0' && c[1] <= '9'));
}

static IOLock *gLoadLock;
static int gState = -1;     // -1 not tried yet, otherwise the result

static int loadOnce()
{
    FileImage f; const int err = f.open(NVV_CORE_PATH);
    if (err) { VLOG("no driver core at %s (error %d)", NVV_CORE_PATH, err); return kIOReturnNotFound; }
    nvv_header h;
    if (f.size < NVV_BODY_AT || !readAll(f.vp, f.ctx, &h, 0, sizeof h) || !nvv_header_ok(&h, f.size)) { VLOG("the driver core file is damaged"); return kIOReturnUnsupported; }
    if (!stacksInit()) return kIOReturnNoMemory;

    // the image for good, and the tables behind it for the time of loading
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (vm_size_t)h.memSize, 4096);
    const uint64_t tabAt = h.fix32At, tabSize = f.size - tabAt;
    char *tab = tabSize < (64u << 20) ? (char *)IOMallocAligned((vm_size_t)tabSize + 1, 4096) : NULL;
    int ret = kIOReturnNoMemory; const char *step = "memory";
    do {
        if (!mem || !tab || mem->prepare() != kIOReturnSuccess) break;
        uint8_t *im = (uint8_t *)mem->getBytesNoCopy(); bzero(im, (size_t)h.memSize);
        step = "reading"; ret = kIOReturnIOError;
        if (!readAll(f.vp, f.ctx, im, NVV_BODY_AT, h.bodySize) || !readAll(f.vp, f.ctx, tab, tabAt, tabSize)) break;
        tab[tabSize] = 0;
        const char *end = tab + tabSize;
        #define AT(off) (tab + ((off) - tabAt))

        const uint64_t at = (uint64_t)(uintptr_t)im;
        VLOG("core at 0x%llx, %llu MiB", at, h.memSize >> 20);

        step = "moving"; ret = kIOReturnInternalError;
        const uint64_t bad = nvv_move(&h, im, at, (const uint32_t *)(const void *)AT(h.fix32At), (const uint32_t *)(const void *)AT(h.fix64At));
        if (bad) { VLOG("place %llu does not fit", bad); break; }

        step = "connecting"; const char *miss = NULL;
        if (!nvv_bind_imports(&h, im, AT(h.importsAt), end, kImports, sizeof kImports / sizeof *kImports, &miss)) { VLOG("the core wants %s", miss ? miss : "?"); break; }
        bool ok = true;
        for (const nvv_datum &d : kData) {
            const int64_t o = nvv_find((const uint8_t *)AT(h.dataAt), end, h.nData, d.name);
            if (o < 0 || !nvv_in((uint64_t)o, d.room, h.memSize)) { VLOG("the core has no variable %s", d.name); ok = false; break; }
            memcpy(im + o, d.src, datumBytes(d.name));
        }
        const char *n = nvv_export_names;
        for (unsigned i = 0; ok && *n; i++, n += strlen(n) + 1) {
            const int64_t o = nvv_find((const uint8_t *)AT(h.exportsAt), end, h.nExports, n);
            if (o <= 0) { VLOG("the core does not offer %s", n); ok = false; break; }
            nvv_export_slots[i] = (void *)(uintptr_t)(at + (uint64_t)o);
        }
        if (!ok) break;

        step = "page rights"; const uint64_t pages = h.rodataOff / 4096;
        if (makeCode(at, h.rodataOff, true) != pages) { VLOG("the page tables do not look as expected; nothing changed"); break; }
        if (makeCode(at, h.rodataOff, false) != pages) break;
        gFlushAt = at; gFlushBytes = h.rodataOff; mp_rendezvous_no_intrs(flushHere, NULL);
        ret = 0;
    } while (0);
    if (tab) IOFreeAligned(tab, (vm_size_t)tabSize + 1);
    if (ret) { VLOG("loading the driver core stopped at: %s (0x%x)", step, ret); return ret; }     // the memory is left alone: some of it may be code already
    VLOG("driver core ready");      // mem stays for good: the core is never unloaded
    return 0;
}

extern "C" int nvv_core_load(void)
{
    if (!gLoadLock) { IOLock *l = IOLockAlloc(); if (!OSCompareAndSwapPtr(NULL, l, (void *volatile *)&gLoadLock)) IOLockFree(l); }
    IOLockLock(gLoadLock);
    if (gState < 0) { const int r = loadOnce(); if (r != kIOReturnNotFound) gState = r; else { IOLockUnlock(gLoadLock); return r; } }
    const int r = gState;
    IOLockUnlock(gLoadLock);
    return r;
}
