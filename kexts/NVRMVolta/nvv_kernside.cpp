/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvv_kernside.cpp: what NVAccel gets from the display side on other cards and a Tesla V100 has to give it without one: video memory
 * mapped for the kernel, and copies of a finished picture into a surface's system pages. On cards with a display engine NVKMS hands the
 * memory out and the open core's own copy channel does the page-off (nvrm_pageoff.c); here it is one RM client of the kext's own, with one
 * address space and one copy-engine channel, opened through the core's in-kernel interface the first time NVAccel asks for memory.
 */
#include "nv-xnu.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>

extern "C" {
#include "nvtypes.h"
#include "nvos.h"
#include "nvmisc.h"
#include "nv-kernel-rmapi-ops.h"
#include "alloc/alloc_channel.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/clb0b5sw.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "ctrl/ctrl2080/ctrl2080ce.h"
#include "ctrl/ctrl2080/ctrl2080gpu.h"
#include "ctrl/ctrla06f/ctrla06fgpfifo.h"
#include "ctrl/ctrlc36f.h"
void NV_API_CALL (rm_kernel_rmapi_op)(nvidia_stack_t *sp, void *ops_cmd);
extern struct pmap *kernel_pmap;
ppnum_t pmap_find_phys(struct pmap *map, addr64_t va);
}
#define NVRM_SS_KERNEL_ABI 1
#include "nvrm_surfshare_abi.h"
#include "nvrm_vram_abi.h"
#include "../NVRMLegacy/nvrml_ce.h"
#include "../NVRMLegacy/nvrml_vram.h"

#define KLOG(fmt, ...) kprintf("NVRM-volta: " fmt "\n", ##__VA_ARGS__)

enum : NvU32 { kClsMemSystem = 0x003e, kClsMemLocal = 0x0040, kClsMemVirtual = 0x50a0, kClsVaSpace = 0x90f1,
               kClsChannel = 0xc36f, kClsCopy = 0xc3b5, kClsUsermode = 0xc361, kDoorbell = 0x90, kUserdGpPut = 0x8c };

struct Grant { Grant *next; NvU32 hMemory, hVirt; void *kva; NvU64 len, phys, ceVa; unsigned busy; };

// gLock guards the client, the list of grants and what is handed out. gCeLock is held for one whole copy; it is taken alone or inside gLock,
// and gLock is never taken with gCeLock held.
static struct Side {
    IOLock *lock, *ceLock, *nap;
    NvU32 client, device, sub, space;
    NvU64 budget, granted;
    Grant *grants;
    bool ceUp;
    NvU32 put, seq, token;
    uint8_t *ctl, *stage;
    volatile NvU32 *userd, *bell;
    NvU64 ctlVa, stageVa;
} gS;
static NvU32 gGpuId; static NvU64 gBar1;

extern "C" void nvv_side_init(NvU32 gpuId, NvU64 bar1)
{
    gGpuId = gpuId; gBar1 = bar1;
    if (!gS.nap) { gS.lock = IOLockAlloc(); gS.ceLock = IOLockAlloc(); gS.nap = IOLockAlloc(); }
}

// ---- the core's in-kernel interface -----------------------------------------------------------------------------------------------------
static NV_STATUS rmAlloc(NvU32 parent, NvU32 cls, void *params, NvU32 size, NvU32 *out)
{
    nvidia_kernel_rmapi_ops_t o; bzero(&o, sizeof o);
    o.op = NV04_ALLOC;
    o.params.alloc.hRoot = gS.client; o.params.alloc.hObjectParent = parent; o.params.alloc.hClass = (NvV32)cls;
    o.params.alloc.pAllocParms = NV_PTR_TO_NvP64(params); o.params.alloc.paramsSize = size;
    rm_kernel_rmapi_op(NULL, &o);
    if (o.params.alloc.status == NV_OK) *out = o.params.alloc.hObjectNew;
    return o.params.alloc.status;
}
static void rmFree(NvU32 parent, NvU32 h)
{
    nvidia_kernel_rmapi_ops_t o; bzero(&o, sizeof o);
    o.op = NV01_FREE; o.params.free.hRoot = gS.client; o.params.free.hObjectParent = parent; o.params.free.hObjectOld = h;
    rm_kernel_rmapi_op(NULL, &o);
}
static NV_STATUS rmControl(NvU32 object, NvU32 cmd, void *params, NvU32 size)
{
    nvidia_kernel_rmapi_ops_t o; bzero(&o, sizeof o);
    o.op = NV04_CONTROL;
    o.params.control.hClient = gS.client; o.params.control.hObject = object; o.params.control.cmd = (NvV32)cmd;
    o.params.control.params = NV_PTR_TO_NvP64(params); o.params.control.paramsSize = size;
    rm_kernel_rmapi_op(NULL, &o);
    return o.params.control.status;
}
static NV_STATUS rmMap(NvU32 device, NvU32 h, NvU64 len, void **kva)
{
    nvidia_kernel_rmapi_ops_t o; bzero(&o, sizeof o);
    o.op = NV04_MAP_MEMORY;
    o.params.mapMemory.hClient = gS.client; o.params.mapMemory.hDevice = device; o.params.mapMemory.hMemory = h; o.params.mapMemory.length = len;
    rm_kernel_rmapi_op(NULL, &o);
    *kva = NvP64_VALUE(o.params.mapMemory.pLinearAddress);
    return o.params.mapMemory.status == NV_OK && !*kva ? NV_ERR_NO_MEMORY : o.params.mapMemory.status;
}
static void rmUnmap(NvU32 device, NvU32 h, void *kva)
{
    nvidia_kernel_rmapi_ops_t o; bzero(&o, sizeof o);
    o.op = NV04_UNMAP_MEMORY;
    o.params.unmapMemory.hClient = gS.client; o.params.unmapMemory.hDevice = device; o.params.unmapMemory.hMemory = h;
    o.params.unmapMemory.pLinearAddress = NV_PTR_TO_NvP64(kva);
    rm_kernel_rmapi_op(NULL, &o);
}

// An address in the copy channel's space for `hMemory`.
static NV_STATUS ceMap(NvU32 hMemory, NvU64 len, bool system, NvU32 *hVirt, NvU64 *va)
{
    NV_MEMORY_ALLOCATION_PARAMS m; bzero(&m, sizeof m);
    m.owner = gS.client; m.type = NVOS32_TYPE_IMAGE; m.flags = NVOS32_ALLOC_FLAGS_VIRTUAL; m.size = len; m.hVASpace = gS.space;
    NV_STATUS st = rmAlloc(gS.device, kClsMemVirtual, &m, sizeof m, hVirt);
    if (st != NV_OK) return st;
    nvidia_kernel_rmapi_ops_t o; bzero(&o, sizeof o);
    o.op = NV04_MAP_MEMORY_DMA;
    o.params.mapMemoryDma.hClient = gS.client; o.params.mapMemoryDma.hDevice = gS.device; o.params.mapMemoryDma.hDma = *hVirt;
    o.params.mapMemoryDma.hMemory = hMemory; o.params.mapMemoryDma.length = len;
    o.params.mapMemoryDma.flags = DRF_DEF(OS46, _FLAGS, _PAGE_KIND, _VIRTUAL)
                                | (system ? DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE) : DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _DISABLE));
    rm_kernel_rmapi_op(NULL, &o);
    if ((st = o.params.mapMemoryDma.status) != NV_OK) { rmFree(gS.device, *hVirt); *hVirt = 0; return st; }
    *va = o.params.mapMemoryDma.dmaOffset;
    return NV_OK;
}
// The mapping goes with its address range.
static void ceUnmap(NvU32 hVirt) { if (hVirt) rmFree(gS.device, hVirt); }

static NV_STATUS sysmem(NvU64 len, uint8_t **kva, NvU64 *va, NvU32 *h)
{
    NV_MEMORY_ALLOCATION_PARAMS m; bzero(&m, sizeof m);
    m.owner = gS.client; m.type = NVOS32_TYPE_IMAGE; m.size = len;
    m.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) | DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_BACK)
           | (len <= PAGE_SIZE ? DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) : DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS));
    m.attr2 = DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO);
    NV_STATUS st = rmAlloc(gS.device, kClsMemSystem, &m, sizeof m, h);
    if (st == NV_OK) st = rmMap(gS.device, *h, len, (void **)kva);
    if (st == NV_OK) bzero(*kva, len);
    if (st == NV_OK && va) { NvU32 v = 0; st = ceMap(*h, len, true, &v, va); }
    return st;
}

// ---- copy engine ------------------------------------------------------------------------------------------------------------------------
// Queues one copy (src 0: a clear) and returns its number. At most kCePieces are in flight, far fewer than the ring holds.
static NvU32 ceSend(NvU64 src, NvU64 dst, NvU32 bytes)
{
    const NvU32 slot = gS.put, seq = ++gS.seq, at = kCePush + slot % (0x1000 / (kCeWords * 4)) * kCeWords * 4;
    const unsigned n = nvrml_ce_copy((uint32_t *)(gS.ctl + at), kClsCopy, src, dst, bytes, gS.ctlVa + kCeSem, seq);
    nvrml_ce_entry((uint32_t *)(gS.ctl + slot * 8), gS.ctlVa + at, n);
    gS.put = (slot + 1) % kCeRing;
    __sync_synchronize();
    gS.userd[kUserdGpPut / 4] = gS.put;
    __sync_synchronize();
    gS.bell[kDoorbell / 4] = gS.token;          // Volta and later: the channel looks at GP_PUT only when this is written
    return seq;
}
// A short look first, then naps, so that waiting for a whole picture does not keep a processor busy.
static bool ceWait(NvU32 seq)
{
    volatile NvU32 *sem = (volatile NvU32 *)(gS.ctl + kCeSem);
    for (unsigned i = 0; i < 20; i++) { if (nvrml_ce_reached(*sem, seq)) return true; IODelay(2); }
    for (unsigned i = 0; i < 40; i++) {
        uint64_t until = 0; clock_interval_to_deadline(100, kMicrosecondScale, &until);
        IOLockLock(gS.nap); IOLockSleepDeadline(gS.nap, gS.nap, until, THREAD_UNINT); IOLockUnlock(gS.nap);
        if (nvrml_ce_reached(*sem, seq)) return true;
    }
    for (unsigned i = 0; i < 250; i++) { if (nvrml_ce_reached(*sem, seq)) return true; IOSleep(1); }
    gS.ceUp = false;                            // its memory stays: the channel may still write to it
    KLOG("copy engine: a copy did not finish (at %u, wanted %u); the processor copies from now on", *sem, seq);
    return false;
}
static bool ceClear(NvU64 va, NvU64 len)
{
    IOLockLock(gS.ceLock);
    bool ok = gS.ceUp; NvU32 last = gS.seq; const NvU32 first = last;
    for (NvU64 o = 0; ok && o < len; ) {
        const NvU32 n = (NvU32)(len - o < (64u << 20) ? len - o : 64u << 20);
        if (last - first >= kCePieces) ok = ceWait(last - kCePieces + 1);
        if (ok) { last = ceSend(0, va + o, n); o += n; }
    }
    if (ok) ok = ceWait(last);
    IOLockUnlock(gS.ceLock);
    return ok;
}

// NULL when the channel is open and has copied a test pattern, else the step that failed. What a failed step leaves goes with the client.
static const char *ceOpen(NV_STATUS *st)
{
    int on = 1; if (PE_parse_boot_argn("nvrmlce", &on, sizeof on) && !on) { *st = NV_OK; return "switched off (boot-arg nvrmlce=0)"; }
    NV_VASPACE_ALLOCATION_PARAMETERS v; bzero(&v, sizeof v); v.flags = NV_VASPACE_ALLOCATION_FLAGS_RETRY_PTE_ALLOC_IN_SYS;
    if ((*st = rmAlloc(gS.device, kClsVaSpace, &v, sizeof v, &gS.space)) != NV_OK) return "address space";
    NvU32 h = 0, hUserd = 0;
    if ((*st = sysmem(kCeControl, &gS.ctl, &gS.ctlVa, &h)) != NV_OK) return "control memory";
    if ((*st = sysmem((NvU64)kCePiece * kCePieces, &gS.stage, &gS.stageVa, &h)) != NV_OK) return "staging memory";
    uint8_t *userd = nullptr;
    if ((*st = sysmem(PAGE_SIZE, &userd, nullptr, &hUserd)) != NV_OK) return "channel registers";
    void *bell = nullptr; NvU32 hUser = 0;
    if ((*st = rmAlloc(gS.sub, kClsUsermode, nullptr, 0, &hUser)) != NV_OK || (*st = rmMap(gS.sub, hUser, 0x10000, &bell)) != NV_OK) return "doorbell";

    // A copy engine of its own, not the one the graphics engine uses, so a copy never waits behind drawing.
    static NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS el; bzero(&el, sizeof el);         // too large for a kernel stack; under gLock
    if ((*st = rmControl(gS.sub, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, &el, sizeof el)) != NV_OK) return "engine list";
    const char *step = "no free-standing copy engine";
    static NV_CHANNEL_ALLOC_PARAMS c;
    for (NvU32 i = el.engineCount; i-- > 0; ) {
        const NvU32 type = i < NV2080_GPU_MAX_ENGINES_LIST_SIZE ? el.engineList[i] : 0;
        if (!NV2080_ENGINE_TYPE_IS_COPY(type)) continue;
        NV2080_CTRL_CE_GET_CAPS_V2_PARAMS cap; bzero(&cap, sizeof cap); cap.ceEngineType = type;
        if (rmControl(gS.sub, NV2080_CTRL_CMD_CE_GET_CAPS_V2, &cap, sizeof cap) != NV_OK ||
            NV2080_CTRL_CE_GET_CAP(cap.capsTbl, NV2080_CTRL_CE_CAPS_CE_GRCE)) continue;
        bzero(&c, sizeof c);
        c.gpFifoOffset = gS.ctlVa; c.gpFifoEntries = kCeRing; c.hVASpace = gS.space; c.hUserdMemory[0] = hUserd; c.engineType = type;
        NvU32 chan = 0, obj = 0;
        if ((*st = rmAlloc(gS.device, kClsChannel, &c, sizeof c, &chan)) != NV_OK) { step = "channel"; continue; }
        NVB0B5_ALLOCATION_PARAMETERS ce; bzero(&ce, sizeof ce); ce.version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1; ce.engineType = type;
        NVA06F_CTRL_BIND_PARAMS bind = { type };
        NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS go; bzero(&go, sizeof go); go.bEnable = NV_TRUE;
        NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS tok = { 0 };
        if ((*st = rmControl(chan, NVA06F_CTRL_CMD_BIND, &bind, sizeof bind)) != NV_OK) step = "bind";
        else if ((*st = rmAlloc(chan, kClsCopy, &ce, sizeof ce, &obj)) != NV_OK) step = "copy object";
        else if ((*st = rmControl(chan, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &go, sizeof go)) != NV_OK) step = "schedule";
        else if ((*st = rmControl(chan, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &tok, sizeof tok)) != NV_OK) step = "doorbell number";
        else { gS.token = tok.workSubmitToken; gS.userd = (volatile NvU32 *)userd; gS.bell = (volatile NvU32 *)bell; step = nullptr;
               KLOG("copy engine: engine 0x%x, doorbell number 0x%x", type, gS.token); break; }
        rmFree(gS.device, chan);
    }
    if (step) return step;
    // Proof before anything relies on it: a pattern, then a clear.
    volatile NvU32 *a = (volatile NvU32 *)gS.stage, *b = (volatile NvU32 *)(gS.stage + kCePiece);
    for (NvU32 i = 0; i < 1024; i++) { a[i] = 0x9e3779b9u * (i + 1); b[i] = ~0u; }
    if (!ceWait(ceSend(gS.stageVa, gS.stageVa + kCePiece, 4096))) return "the test copy did not finish";
    for (NvU32 i = 0; i < 1024; i++) if (b[i] != 0x9e3779b9u * (i + 1)) return "the test copy is wrong";
    if (!ceWait(ceSend(0, gS.stageVa + kCePiece, 4096))) return "the test clear did not finish";
    for (NvU32 i = 0; i < 1024; i++) if (b[i]) return "the test clear is wrong";
    return nullptr;
}

// ---- the client -------------------------------------------------------------------------------------------------------------------------
static bool sideUpLocked(void)
{
    if (gS.client) return true;
    NvU32 c = 0;
    NV_STATUS st = rmAlloc(0, NV01_ROOT, &c, sizeof c, &c);
    if (st != NV_OK || !c) { KLOG("accelerator memory: no RM client (0x%x)", st); return false; }
    gS.client = c;
    NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS id; bzero(&id, sizeof id); id.gpuId = gGpuId;
    NV0080_ALLOC_PARAMETERS dev; bzero(&dev, sizeof dev); NV2080_ALLOC_PARAMETERS sub; bzero(&sub, sizeof sub);
    // A client of the kernel may have to attach the card for itself before it can name it.
    NV0000_CTRL_GPU_ATTACH_IDS_PARAMS att; bzero(&att, sizeof att); att.gpuIds[0] = gGpuId; att.gpuIds[1] = NV0000_CTRL_GPU_INVALID_ID;
    (void)rmControl(c, NV0000_CTRL_CMD_GPU_ATTACH_IDS, &att, sizeof att);
    st = rmControl(c, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, &id, sizeof id);
    dev.deviceId = id.deviceInstance; dev.hClientShare = c; sub.subDeviceId = id.subDeviceInstance;
    if (st == NV_OK) st = rmAlloc(c, NV01_DEVICE_0, &dev, sizeof dev, &gS.device);
    if (st == NV_OK) st = rmAlloc(gS.device, NV20_SUBDEVICE_0, &sub, sizeof sub, &gS.sub);
    if (st != NV_OK) {
        static int said; if (said++ < 4) KLOG("accelerator memory: no RM device (0x%x)", st);
        rmFree(c, c); gS.client = gS.device = gS.sub = 0;
        return false;
    }
    gS.budget = nvrml_vram_budget(gBar1);
    KLOG("accelerator memory: ready, BAR1 %llu MB, at most %llu MB of grants", gBar1 >> 20, gS.budget >> 20);
    const char *why = ceOpen(&st);
    gS.ceUp = !why;
    if (why) KLOG("copy engine: not available, the processor copies instead: %s (0x%x)", why, st);
    else KLOG("copy engine: ready");
    return true;
}

static Grant *grantOf(const void *handle) { for (Grant *g = gS.grants; g; g = g->next) if (g == handle) return g; return nullptr; }

static NV_STATUS vramLocked(Grant *g, NvU64 len, const char **why)
{
    NV_MEMORY_ALLOCATION_PARAMS m; bzero(&m, sizeof m);
    m.owner = gS.client; m.type = NVOS32_TYPE_IMAGE; m.size = len; m.alignment = NVRML_VRAM_GRAIN; m.flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
    // One physical run: NVAccel gives the family a single base address for the block.
    m.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) | DRF_DEF(OS32, _ATTR, _FORMAT, _PITCH)
           | DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG);
    *why = "the RM has no such block";
    NV_STATUS st = rmAlloc(gS.device, kClsMemLocal, &m, sizeof m, &g->hMemory);
    if (st != NV_OK) return st;
    *why = "it could not be mapped";
    if ((st = rmMap(gS.device, g->hMemory, len, &g->kva)) == NV_OK) {
        *why = "the mapping is not one physical run"; st = NV_ERR_INVALID_ADDRESS;
        const ppnum_t first = pmap_find_phys(kernel_pmap, (addr64_t)(uintptr_t)g->kva);
        bool run = first != 0;
        for (NvU64 o = PAGE_SIZE; run && o < len; o += PAGE_SIZE) run = pmap_find_phys(kernel_pmap, (addr64_t)(uintptr_t)g->kva + o) == first + (ppnum_t)(o / PAGE_SIZE);
        if (run) {
            // Old contents belong to someone else, and a dead window must not be handed out.
            volatile NvU64 *q = (volatile NvU64 *)g->kva;
            if (gS.ceUp && ceMap(g->hMemory, len, false, &g->hVirt, &g->ceVa) != NV_OK) g->ceVa = 0;
            if (!g->ceVa || !ceClear(g->ceVa, len)) for (NvU64 i = 0; i < len / 8; i++) q[i] = 0;
            *why = "a written value did not read back";
            q[0] = 0x5A5AA5A5C0FFEE01ull; run = q[0] == 0x5A5AA5A5C0FFEE01ull; q[0] = 0;
        }
        if (run) { g->len = len; g->phys = ptoa_64(first) + ((uintptr_t)g->kva & PAGE_MASK); return NV_OK; }
        ceUnmap(g->hVirt); rmUnmap(gS.device, g->hMemory, g->kva);
    }
    rmFree(gS.device, g->hMemory);
    return st;
}

extern "C" int nvv_vram_alloc(struct NVRMVramRequest *r)
{
    if (!r || r->version != NVRM_VRAM_ABI_VERSION || !gS.nap) return -1;
    r->phys = r->actualSize = r->mappedTotal = r->allocationCookie = 0; r->kva = r->handle = nullptr;
    Grant *g = (Grant *)IOMallocZero(sizeof *g); if (!g) return -1;
    const char *why = "the RM is not ready"; NV_STATUS st = NV_ERR_NOT_READY;
    IOLockLock(gS.lock);
    if (sideUpLocked()) {
        const NvU64 len = nvrml_vram_admit(r->size, gS.granted, gS.budget);
        why = "the BAR1 budget is spent"; st = NV_ERR_NO_MEMORY;
        if (len && (st = vramLocked(g, len, &why)) == NV_OK) {
            g->next = gS.grants; gS.grants = g; gS.granted += len;
            r->handle = g; r->kva = g->kva; r->phys = g->phys; r->actualSize = len; r->mappedTotal = gS.granted;
            // NVAccel tells "the plugin drew into this memory" by this number; 0 means nobody ever did.
            static unsigned long long cookies; r->allocationCookie = ++cookies;
        }
    }
    IOLockUnlock(gS.lock);
    if (r->handle) return 0;
    static unsigned refused; if (refused++ < 8 || !(refused & 255)) KLOG("accelerator memory: %llu bytes refused: %s (0x%x, #%u)", r->size, why, st, refused);
    IOFree(g, sizeof *g);
    return -1;
}

extern "C" int nvv_vram_free(struct NVRMVramRequest *r)
{
    if (!r || r->version != NVRM_VRAM_ABI_VERSION || !gS.nap) return -1;
    IOLockLock(gS.lock);
    Grant *g = grantOf(r->handle);
    if (g) {
        for (Grant **p = &gS.grants; *p; p = &(*p)->next) if (*p == g) { *p = g->next; break; }
        while (g->busy) IOLockSleep(gS.lock, &g->busy, THREAD_UNINT);
        gS.granted -= g->len;
        ceUnmap(g->hVirt); rmUnmap(gS.device, g->hMemory, g->kva); rmFree(gS.device, g->hMemory);      // a duplicate keeps the memory itself alive
        IOFree(g, sizeof *g);
    }
    IOLockUnlock(gS.lock);
    if (!g) return -1;
    r->handle = r->kva = nullptr; r->phys = r->actualSize = 0;
    return 0;
}

// nvrm_gpuva.cpp and nvrm_surfshare.cpp know a device and a block of memory by what NVKMS calls them; here that is this file's own record.
extern "C" void *nvv_side_device(void)
{
    if (!gS.nap) return nullptr;
    IOLockLock(gS.lock); const bool up = sideUpLocked(); IOLockUnlock(gS.lock);
    return up ? &gS : nullptr;
}
extern "C" int nvrm_kapi_dev_handles(const void *dev, unsigned int *c, unsigned int *d, unsigned int *s)
{
    if (dev != &gS || !gS.sub) return 0;
    *c = gS.client; *d = gS.device; *s = gS.sub;
    return 1;
}
extern "C" unsigned int nvrm_kapi_mem_handle(const void *mem)
{
    if (!gS.nap) return 0;
    IOLockLock(gS.lock); const Grant *g = grantOf(mem); const NvU32 h = g ? g->hMemory : 0; IOLockUnlock(gS.lock);
    return h;
}

static bool writePages(const NvU64 *pages, NvU64 count, NvU64 off, const uint8_t *from, NvU64 len)
{
    while (len) {
        const NvU64 i = off / 4096, in = off % 4096;
        NvU64 bytes = nvrml_page_run((const unsigned long long *)pages, count, i) * 4096 - in;
        if (bytes > len) bytes = len;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(pages[i] + in, bytes, kIODirectionInOut | kIOMemoryMapperNone, nullptr);
        const bool ok = md && md->writeBytes(0, from, bytes) == bytes;
        if (md) md->release();
        if (!ok) return false;
        off += bytes; from += bytes; len -= bytes;
    }
    return true;
}

// Copies a surface's video memory into its system pages once the GPU is done with it (the caller waits). The copy engine brings it over in
// pieces while the processor puts the pieces before them in place; without one the processor reads through BAR1, which is slow.
extern "C" NV_STATUS nvrm_ce_copy_to_pages(void *, NvU32 hClient, NvU32 hMemory, const NvU64 *pages, NvU64 count, NvU64 length, NvU64 *usec)
{
    uint64_t t0 = 0, t1 = 0, ns = 0; clock_get_uptime(&t0);
    if (!gS.nap || !pages || !length || count < (length + 4095) / 4096) return NV_ERR_INVALID_ARGUMENT;
    IOLockLock(gS.lock);
    Grant *g = nullptr;
    if (hClient == gS.client) for (g = gS.grants; g && g->hMemory != hMemory; ) g = g->next;
    const NV_STATUS bad = !g ? NVRM_SS_NO_VRAM : length > g->len ? NVRM_SS_TOO_SMALL : NV_OK;
    if (bad == NV_OK) g->busy++;                // freeing waits, so the copy needs no lock that allocations need
    IOLockUnlock(gS.lock);
    if (bad != NV_OK) return bad;
    bool done = false;
    if (g->ceVa) {
        IOLockLock(gS.ceLock);
        bool ok = gS.ceUp;
        const NvU64 pieces = (length + kCePiece - 1) / kCePiece; const NvU32 base = gS.seq; NvU64 sent = 0;
        for (NvU64 i = 0; ok && i < pieces; i++) {
            for (; sent < pieces && sent < i + kCePieces; sent++) {
                const NvU64 o = sent * kCePiece, n = length - o;
                ceSend(g->ceVa + o, gS.stageVa + sent % kCePieces * kCePiece, (NvU32)(n < kCePiece ? n : kCePiece));
            }
            const NvU64 o = i * kCePiece, n = length - o;
            ok = ceWait(base + (NvU32)i + 1) && writePages(pages, count, o, gS.stage + i % kCePieces * kCePiece, n < kCePiece ? n : kCePiece);
        }
        if (sent && gS.ceUp) ceWait(base + (NvU32)sent);      // nothing may still write to the staging memory
        IOLockUnlock(gS.ceLock);
        done = ok;
    }
    if (!done) done = writePages(pages, count, 0, (const uint8_t *)g->kva, length);
    IOLockLock(gS.lock);
    if (!--g->busy) IOLockWakeup(gS.lock, &g->busy, false);
    IOLockUnlock(gS.lock);
    clock_get_uptime(&t1); absolutetime_to_nanoseconds(t1 - t0, &ns); if (usec) *usec = ns / 1000;
    return done ? NV_OK : (NV_STATUS)NVRM_SS_OFF;
}
