// NVRMLegacy: runs the NullMoth Vulkan/Metal stack on GeForce cards that the open NVIDIA kernel driver does not
// support (Kepler, Maxwell, Pascal), on top of NVIDIA's own Resource Manager from the 387.10.10.10.40.140 web driver.
//
// NVDAResmanWeb.kext exports the RM API to other kexts (NvRmAlloc, NvRmControl, NvRmMapMemory, ...). Each export is a
// thin wrapper that fills the classic NVOS parameter block and calls the RM dispatcher with the same function numbers
// the Linux escapes use, so the requests our userland driver already sends map onto them one to one.
//
// This kext gives userland the same connection contract as NVRM.kext (selectors 0-3 and 6, escape payloads,
// clientMemoryForType for mappings), so the userland driver needs no second transport.
//
// Security: the RM trusts every pointer a kernel caller hands it. Userland pointers therefore never reach it:
//   - controls and object classes are allow-listed, and only pointer-free parameter blocks pass through;
//   - the few requests that carry pointers (V1 list controls, host memory import) are rebuilt here with kernel buffers;
//   - each connection may only use RM clients it created itself;
//   - CPU mappings are made into the caller's task here and torn down here (redirected, then unmapped) before the
//     RM mapping or the memory object behind them is released, so no user mapping outlives its pages.

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <pexpert/pexpert.h>
#include "nvrml_policy.h"
#include "nvrml_abi387.h"
#include "nvrml_vram.h"
#include "nvrml_status.h"
static void *nvrml_objs_alloc(size_t n) { return IOMallocZero(n); }
static void nvrml_objs_free(void *p, size_t n) { IOFree(p, n); }
#include "nvrml_objs.h"
#include "nvrml_ce.h"
#include "nvrm_vram_abi.h"
#include "nvrm_gpuva_abi.h"
#define NVRM_SS_KERNEL_ABI 1
#include "nvrm_surfshare_abi.h"
#include "nvrm_surf_delta.h"

extern "C" {
#include "nvtypes.h"
#include "nvos.h"
#include "nvstatus.h"
#include "nv_escape.h"
#include "nv-ioctl.h"
#include "nv-unix-nvos-params-wrappers.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl0071.h"
#include "class/clb0b5sw.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "ctrl/ctrl0080/ctrl0080gpu.h"
#include "ctrl/ctrl0080/ctrl0080gr.h"
#include "ctrl/ctrl2080/ctrl2080fb.h"
#include "ctrl/ctrl2080/ctrl2080gpu.h"
#include "ctrl/ctrl2080/ctrl2080gr.h"
#include "ctrl/ctrl2080/ctrl2080mc.h"
#include "ctrl/ctrl2080/ctrl2080perf.h"
#include "ctrl/ctrl2080/ctrl2080tmr.h"
#include "ctrl/ctrl0080/ctrl0080fifo.h"
#include "ctrl/ctrl906f.h"
#include "ctrl/ctrla06f.h"

// The exports of com.nvidia.web.NVDAResmanWeb (387.10.10.10.40.140). Argument order read from each wrapper's
// prologue, where it stores its arguments into the NVOS block it passes to the dispatcher.
NvU32 NvRmAllocRoot(NvU32 *phClient);
NvU32 NvRmAlloc(NvU32 hClient, NvU32 hParent, NvU32 hObject, NvU32 hClass, void *pAllocParms);
NvU32 NvRmAllocContextDma2(NvU32 hClient, NvU32 hDma, NvU32 hClass, NvU32 flags, NvU32 hMemory, NvU64 offset, NvU64 limit);
NvU32 NvRmAllocMemory64(NvU32 hClient, NvU32 hParent, NvU32 hMemory, NvU32 hClass, NvU32 flags,
                        void **ppAddress, NvU64 *pLimit);
NvU32 NvRmFree(NvU32 hClient, NvU32 hParent, NvU32 hObject);
NvU32 NvRmControl(NvU32 hClient, NvU32 hObject, NvU32 cmd, void *pParams, NvU32 paramsSize);
NvU32 NvRmMapMemory(NvU32 hClient, NvU32 hDevice, NvU32 hMemory, NvU64 offset, NvU64 length,
                    void **ppLinearAddress, NvU32 flags);
NvU32 NvRmUnmapMemory(NvU32 hClient, NvU32 hDevice, NvU32 hMemory, void *pLinearAddress, NvU32 flags);
NvU32 NvRmMapMemoryDma(NvU32 hClient, NvU32 hDevice, NvU32 hDma, NvU32 hMemory, NvU64 offset, NvU64 length,
                       NvU32 flags, NvU64 *pDmaOffset);
NvU32 NvRmUnmapMemoryDma(NvU32 hClient, NvU32 hDevice, NvU32 hDma, NvU32 hMemory, NvU32 flags, NvU64 dmaOffset);
NvU32 NvRmDupObject(NvU32 hClient, NvU32 hParent, NvU32 hObjectDest, NvU32 hClientSrc, NvU32 hObjectSrc,
                    NvU32 flags);
NvU32 NvRmIsInitialized(void);

extern struct pmap *kernel_pmap;
ppnum_t pmap_find_phys(struct pmap *map, addr64_t va);
}

#define LOG(fmt, ...) IOLog("NVRMLegacy: " fmt "\n", ##__VA_ARGS__)

static_assert(DRF_SHIFTMASK(NVOS04_FLAGS_PRIVILEGED_CHANNEL) == kNvrmlChanPrivileged, "nvrml_policy.h flag bit");
static_assert(DRF_SHIFTMASK(NVOS04_FLAGS_CHANNEL_DENY_PHYSICAL_MODE_CE) == kNvrmlChanDenyPhysCE, "nvrml_policy.h flag bit");
// The SDK sizes in nvrml_abi387.h, checked against the headers this is built with.
static constexpr bool abiNow(NvU32 cmd, size_t size)
{
    for (const NvrmlCtrl &c : kNvrmlCtrls) if (c.cmd == cmd) return c.now == size;
    return false;
}
static_assert(abiNow(NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES, sizeof(NV0080_CTRL_FIFO_GET_ENGINE_CONTEXT_PROPERTIES_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_GPU_GET_NAME_STRING, sizeof(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_GPU_GET_SHORT_NAME_STRING, sizeof(NV2080_CTRL_GPU_GET_SHORT_NAME_STRING_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_GPU_GET_ENGINE_PARTNERLIST, sizeof(NV2080_CTRL_GPU_GET_ENGINE_PARTNERLIST_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_TIMER_GET_TIME, sizeof(NV2080_CTRL_TIMER_GET_TIME_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_GR_CTXSW_ZCULL_BIND, sizeof(NV2080_CTRL_GR_CTXSW_ZCULL_BIND_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_GR_SET_CTXSW_PREEMPTION_MODE, sizeof(NV2080_CTRL_GR_SET_CTXSW_PREEMPTION_MODE_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_GR_CTXSW_PREEMPTION_BIND, sizeof(NV2080_CTRL_GR_CTXSW_PREEMPTION_BIND_PARAMS)), "abi387");
static_assert(__builtin_offsetof(NV2080_CTRL_GR_CTXSW_PREEMPTION_BIND_PARAMS, gfxpPreemptMode) == 88, "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_MC_GET_ARCH_INFO, sizeof(NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS)), "abi387");
static_assert(abiNow(NV2080_CTRL_CMD_PERF_BOOST, sizeof(NV2080_CTRL_PERF_BOOST_PARAMS)), "abi387");
static_assert(abiNow(NV906F_CTRL_CMD_GET_MMU_FAULT_INFO, sizeof(NV906F_CTRL_GET_MMU_FAULT_INFO_PARAMS)), "abi387");
static_assert(abiNow(NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, sizeof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS)), "abi387");
static_assert(abiNow(NVA06F_CTRL_CMD_BIND, sizeof(NVA06F_CTRL_BIND_PARAMS)), "abi387");
// boot-arg nvrmlchan: channels for accounts other than root and the window server (nvrml_channel_admit). Read once at start.
static uint32_t gChanValve = 0;

// Connection types, as the userland driver opens them: 0 = control node, 1 = device node.
enum { kTypeCtl = 0, kTypeDev = 1 };
enum { kMaxClients = 16, kMaxMaps = 8192, kMaxHostMem = 2048 };
// The connection, mapping and import tables are shared by every process. Without a reserve one ordinary process could
// fill each of them and leave the window server unable to open a connection or map anything. Callers with uid >= 500
// may use at most three quarters of each table, and one such process at most kConnsPerPid connections; system
// accounts (root, _windowserver) may use all of it. The same split NVRM.kext's client table uses.
// A process that uses Metal holds four connections, and a macOS 26 desktop has a dozen such processes before any app.
enum { kConnSlots = 1024, kConnsPerPid = 32 };
static inline bool userShareFull(unsigned used, unsigned total) { return used >= total - total / 4; }

class NVRMLegacy;

// Allocates video memory or an address range, with the block in this RM's layout during the call.
static NV_STATUS allocMem(NvU32 hClient, NvU32 hParent, NvU32 h, NvU32 cls, NV_MEMORY_ALLOCATION_PARAMS *m)
{
    static_assert(__builtin_offsetof(NV_MEMORY_ALLOCATION_PARAMS, attr) == 24 &&
                  __builtin_offsetof(NV_MEMORY_ALLOCATION_PARAMS, rangeLo) == 48, "abi387");
    nvrml_memparams_to_old((uint32_t *)m);
    const NV_STATUS st = NvRmAlloc(hClient, hParent, h, cls, m);
    nvrml_memparams_from_old((uint32_t *)m);
    return st;
}

// One host-memory import: user pages wired and mapped into the kernel for the RM, released on free or close.
struct HostMem { NvU32 hClient, hMemory; IOMemoryDescriptor *md; };
// One CPU mapping the RM made: the user sees only `cookie`.
struct MapRec { NvU64 cookie; NvU32 hClient, hDevice, hMemory; void *kva; NvU64 len;
                IOMemoryDescriptor *md; IOMemoryMap *umap;
                bool wired;              // md describes the kernel's own mapping (prepared), not a list of pages
    void letGo() {
        if (umap) umap->unmap();
        if (md && !wired) md->redirect(nullptr, true);
        if (umap) umap->release();
        if (md) { if (wired) md->complete(); md->release(); }
    }
};

// Video memory granted to NVAccel: allocated by the bridge's own RM client, mapped through BAR1. NVAccel holds the
// address of this record as an opaque handle; every use looks it up in the list first.
struct Grant { Grant *next; NvU32 hMemory; void *kva; NvU64 len, phys;
               NvU64 ceVa; NvU32 hCeVirt; unsigned busy;   // its address on the copy channel, and the copies running from it
               NvU32 sharedWith[8]; unsigned nextShare; };   // RM clients that may duplicate it

class NVRMLegacyClient : public IOUserClient {
    OSDeclareDefaultStructors(NVRMLegacyClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose(void) override;
    void free(void) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

    static IOReturn sGo(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sEsc(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sGetFd(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sBindFd(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sUnsupported(OSObject *, void *, IOExternalMethodArguments *);
    // NVAccel (the Metal accelerator) creates connections through nvNewAccelClient and attaches them to one of its own
    // carrier services, so the owner is set by the creator rather than taken from the provider.
    void setOwner(NVRMLegacy *o) { fOwner = o; }

    task_t fTask = nullptr;
    int fPid = 0;
    bool fSystem = false;        // uid < 500 when the connection was opened (root, _windowserver)
    uint32_t fUid = ~0u;         // the opener's uid, for the channel policy (nvrml_policy.h)
    int fBound = -1;
    UInt32 fType = kTypeCtl;
    NVRMLegacy *fOwner = nullptr;
    IOLock *fLock = nullptr;
    volatile UInt32 fClosed = 0;

    // RM clients this connection created; nothing else may be named in its requests.
    NvU32 fClients[kMaxClients] = {};
    // Class of every object this connection allocated successfully. A free stays narrow (only that object's own
    // mappings) when the handle is positively known to be a leaf class; anything else - client, device, subdevice,
    // or a handle not in this table - tears down all of the client's mappings first (fail safe).
    NvrmlObjs fObjs;                       // nvrml_objs.h
    // Narrow only when the record is known and is not a device or subdevice.
    bool isLeaf(NvU32 c, NvU32 h) const { const NvrmlObj *o = fObjs.find(c, h); return o && o->cls != 0x0080 && o->cls != 0x2080; }

    bool ownsClient(NvU32 h) const { if (!h) return false; for (NvU32 c : fClients) if (c == h) return true; return false; }
    bool addClient(NvU32 h) { for (NvU32 &c : fClients) if (!c) { c = h; return true; } return false; }
    void dropClient(NvU32 h) { for (NvU32 &c : fClients) if (c == h) c = 0; }
    // A handle for an object whose caller passed 0 (nvrml_abi387.h). 0 = none free, which fObjs.room() rules out.
    NvU32 fNextHandle = 1;
    NvU32 newHandle(NvU32 c) {
        for (unsigned tries = 0; tries <= 1024; tries++) {
            const NvU32 h = nvrml_handle(fNextHandle++);
            if (!fObjs.find(c, h)) return h;
        }
        return 0;
    }
    IOReturn esc(uint32_t cmd, void *data, uint32_t size);
    static IOService *copyAccel();
    static const OSSymbol *gSurfFn;        // set once copyAccel() has returned an accelerator
    IOReturn surface(uint32_t cmd, struct NVRMSurfShareEsc *p);
    NV_STATUS control(NVOS54_PARAMETERS *p, void *userParams);
    NV_STATUS alloc(NVOS21_PARAMETERS *p);
    NV_STATUS allocMemory(nv_ioctl_nvos02_parameters_with_fd *p);
    NV_STATUS mapMemory(nv_ioctl_nvos33_parameters_with_fd *p);
    NV_STATUS unmapMemory(NVOS34_PARAMETERS *p);
    void releaseHostMem(NvU32 hClient, NvU32 hMemory);
    void releaseMaps(NvU32 hClient, NvU32 hMemory);
    void unstick(NvU32 hClient);
};

class NVRMLegacy : public IOService {
    OSDeclareDefaultStructors(NVRMLegacy)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void wakeRm();
    void publishCard(const char *name, NvU32 ramKb);
    bool fNamed = false;         // the card's name is published
    void letDesktopStart();
    // debug.nvrml_status: a client of its own, so a reader never holds what the desktop waits for. Under fStLock.
    IOLock *fStLock = nullptr;
    NvU32 fStClient = 0;
    uint64_t fStAt = 0;
    NvrmlStatus fSt = {};
    bool statusOpenLocked();
    void statusReadLocked();
    unsigned status(char *b, unsigned cap);
    int powerLimit(NvU32 want, NvU32 *is);
    int powerLimitLocked(NvU32 want, NvU32 *is);
    int boost(int set, int *is);
    int boostLocked(int set, int *is);
    void eccReadLocked(NvrmlStatus *s);
    bool powerRangeLocked(NvU32 *lo, NvU32 *def, NvU32 *hi);
    int fPolicy = -2;                                        // the board's power policy; -2: not looked for yet
    void sysctlsGone();
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    bool askRm(bool say);
    static void waitThread(void *self, wait_result_t);
    void waitForRm();
    bool fHolding = false, fSysctl = false;
    bool fWaiting = false, fStopping = false;   // the thread start() leaves behind; under fLock
    NvU32 fGpuId = 0;            // the RM's id for fPci, once it has the GPU attached
    IOPCIDevice *fPci = nullptr;
    IOMemoryMap *fRegs = nullptr;   // the card's registers, for channelBusy
    bool channelBusy(NvU32 hClient, NvU32 hDevice, NvU32 hChannel, NvU32 *seen);
    IOLock *fLock = nullptr;
    struct Tables {              // too large to be part of the object; under fLock; kept until free()
        NVRMLegacyClient *fConns[kConnSlots];
        MapRec fMaps[kMaxMaps];
        unsigned mapsTop, hostTop;         // one past the highest slot ever in use since the table was last empty there
        HostMem fHost[kMaxHostMem];
    } *fT = nullptr;
    void free(void) override {
        if (fT) { IOFree(fT, sizeof *fT); fT = nullptr; }
        IOService::free();
    }

    // The accelerator's side: one RM client, device and address space of the bridge's own. fKLock may be taken with
    // fLock held (NV_ESC_RM_DUP_OBJECT), never the other way round.
    IOLock *fKLock = nullptr;
    NvU32 fKClient = 0, fKSpace = 0;
    volatile SInt32 fKNext = 0;
    NvU32 nextObj() { return 0x4e4c1000u /* kKObjects */ + (NvU32)OSIncrementAtomic(&fKNext) % 0x100000u; }
    Grant *fGrants = nullptr;
    NvU64 fGranted = 0, fBudget = 0;
    bool kernelSideLocked();
    NV_STATUS grInfo(NVXXXX_CTRL_XXX_INFO *list, NvU32 n);
    bool decodes(NvU32 engine);
    NvU32 decoder();
    NvU32 fDecoder = 0;
    volatile SInt32 fDecoderResets[2] = {};   // begun, finished
    Grant *grantLocked(const void *handle) const;
    bool sharedWith(NvU32 hSrcClient, NvU32 hSrcObject, NvU32 hClient);
    IOReturn vramAlloc(struct NVRMVramRequest *r);
    IOReturn vramFree(struct NVRMVramRequest *r);
    // Blocks made ahead (fReady) and blocks to free (fDead), both the work of one thread. Only new memory is made ready:
    // a program may still hold a duplicate of a freed block. Under fKLock.
    Grant *fReady = nullptr, *fDead = nullptr;
    struct nvrml_stock fStock = {};
    uint64_t fAsked = 0;               // when a block was last asked for, in ms
    unsigned fTaken = 0, fMissed = 0, fMade = 0, fDeadCount = 0;
    enum { kDeadMost = 64 };           // more than this are freed without waiting for a quiet moment
    bool fKeeper = false, fKeeperStop = false;
    Grant *grantMake(NvU64 len, NV_STATUS *st, const char **why);
    void grantUnmake(Grant *g);
    bool grantDropLocked();
    bool keepOnceLocked(uint64_t now);
    unsigned stock(char *b, unsigned cap);
    static void keeperThread(void *self, wait_result_t);
    IOReturn gpuVa(const OSSymbol *fn, struct NVRMGpuVaRequest *g);
    IOReturn surfShare(struct NVRMSurfShareRm *r);
    IOReturn surfPageoff(struct NVRMSurfPageoff *p);
    IOReturn surfPageon(struct NVRMSurfPageon *p);

    // The bridge's own copy-engine channel, opened with the kernel side. fCeLock is held for one whole copy and is taken
    // without fKLock, or inside it (while the channel opens); fKLock is never taken with fCeLock held.
    IOLock *fCeLock = nullptr;
    IOLock *fCeNap = nullptr;          // only for the short sleeps of ceWait
    bool fCeUp = false;
    NvU32 fCeClass = 0, fCePut = 0, fCeSeq = 0;
    uint8_t *fCeCtl = nullptr, *fCeStage = nullptr;
    volatile NvU32 *fCeUserd = nullptr;
    NvU64 fCeCtlVa = 0, fCeStageVa = 0;
    const char *ceOpenLocked(NV_STATUS *st);
    NV_STATUS ceMap(NvU32 hMemory, NvU64 len, bool system, NvU32 *hVirt, NvU64 *va);
    NV_STATUS ceSysmem(NvU64 len, uint8_t **kva, NvU64 *va, NvU32 *h);
    NvU32 ceSend(NvU64 src, NvU64 dst, NvU32 bytes);
    bool ceWait(NvU32 seq, unsigned looks = 20);
    bool ceClear(NvU64 va, NvU64 len);
};

OSDefineMetaClassAndStructors(NVRMLegacy, IOService)
OSDefineMetaClassAndStructors(NVRMLegacyClient, IOUserClient)

// ---------------------------------------------------------------------------------------------------------------
// Service

// Asks the RM about this card the way the userland driver will: finds it among the attached GPUs (fGpuId), then opens
// device and subdevice and reads the chip, its name and its memory size. True when the chip is reported. With `say` the
// answers go to the log: "status 0 but all zero" and "GPU not attached" look the same from userland.
bool NVRMLegacy::askRm(bool say)
{
    enum { kDev = 0x4e4c0001, kSub = 0x4e4c0002 };
    NvU32 c = 0;
    NV_STATUS st = NvRmAllocRoot(&c);
    if (st != NV_OK || !c) { if (say) LOG("RM check: no client (status 0x%x, handle 0x%x)", st, c); return false; }

    NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids;
    memset(&ids, 0xff, sizeof ids);
    st = NvRmControl(c, c, NV0000_CTRL_CMD_GPU_GET_ATTACHED_IDS, &ids, sizeof ids);
    NvU32 found = 0, only = 0; unsigned attached = 0;
    for (unsigned i = 0; st == NV_OK && i < NV0000_CTRL_GPU_MAX_ATTACHED_GPUS; i++) {
        if (ids.gpuIds[i] == NV0000_CTRL_GPU_INVALID_ID) break;
        attached++;
        NV0000_CTRL_GPU_GET_PCI_INFO_PARAMS pi = {};
        pi.gpuId = ids.gpuIds[i];
        only = pi.gpuId;
        const NV_STATUS sPci = NvRmControl(c, c, NV0000_CTRL_CMD_GPU_GET_PCI_INFO, &pi, sizeof pi);
        if (sPci == NV_OK && pi.bus == fPci->getBusNumber() && pi.slot == fPci->getDeviceNumber()) found = pi.gpuId;
        if (say) LOG("RM check: attached gpu id 0x%x at %x:%02x (status 0x%x); this card is at %x:%02x", pi.gpuId, pi.bus,
                     pi.slot, sPci, fPci->getBusNumber(), fPci->getDeviceNumber());
    }
    // The RM's address can differ from the one macOS gives. With one GPU attached there is nothing to tell apart.
    if (!found && attached == 1) found = only;
    if (!found) {
        if (say) LOG("RM check: this GPU is not attached (status 0x%x, %u attached); NVIDIA's display driver has not "
                     "started it, or could not", st, attached);
        NvRmFree(c, c, c);
        return false;
    }
    fGpuId = found;

    NV0000_CTRL_GPU_GET_ID_INFO_PARAMS info = {};
    info.gpuId = found;
    NV0080_ALLOC_PARAMETERS dev = {};
    NV2080_ALLOC_PARAMETERS sub = {};
    NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS arch = {};
    const NV_STATUS sInfo = NvRmControl(c, c, NV0000_CTRL_CMD_GPU_GET_ID_INFO, &info, sizeof info);
    dev.deviceId = info.deviceInstance;
    sub.subDeviceId = info.subDeviceInstance;
    const NV_STATUS sDev = sInfo == NV_OK ? NvRmAlloc(c, c, kDev, NV01_DEVICE_0, &dev) : sInfo;
    const NV_STATUS sSub = sDev == NV_OK ? NvRmAlloc(c, kDev, kSub, NV20_SUBDEVICE_0, &sub) : sDev;
    const NV_STATUS sArch = sSub == NV_OK ? NvRmControl(c, kSub, NV2080_CTRL_CMD_MC_GET_ARCH_INFO, &arch, sizeof arch) : sSub;
    const bool ok = sArch == NV_OK && arch.architecture != 0;
    if (say) {
        LOG("RM check: gpu id 0x%x device %u.%u; status info 0x%x device 0x%x subdevice 0x%x arch 0x%x; chip 0x%x+0x%x rev 0x%x",
            found, info.deviceInstance, info.subDeviceInstance, sInfo, sDev, sSub, sArch,
            arch.architecture, arch.implementation, arch.revision);
    }
    if (sSub == NV_OK && (say || !fNamed)) {
        const NvrmlCtrl *nc = nvrml_ctrl_find(NV2080_CTRL_CMD_GPU_GET_NAME_STRING);
        char name[132] = {};
        const NV_STATUS sName = NvRmControl(c, kSub, nc->cmd, name, nc->old);
        name[4 + 63] = 0;
        NV2080_CTRL_FB_INFO ram = {};
        ram.index = NV2080_CTRL_FB_INFO_INDEX_RAM_SIZE;
        NV2080_CTRL_FB_GET_INFO_PARAMS fb = {};
        fb.fbInfoListSize = 1; fb.fbInfoList = NV_PTR_TO_NvP64(&ram);
        const NV_STATUS sFb = NvRmControl(c, kSub, NV2080_CTRL_CMD_FB_GET_INFO, &fb, sizeof fb);
        if (say) {
            NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS cl = {};
            const NV_STATUS sCl = NvRmControl(c, kDev, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &cl, sizeof cl);
            LOG("RM check: name '%s' (0x%x), memory %u KB (0x%x), %u classes (0x%x)",
                name + 4, sName, ram.data, sFb, cl.numClasses, sCl);
        }
        publishCard(sName == NV_OK ? name + 4 : "", sFb == NV_OK ? ram.data : 0);
    }
    NvRmFree(c, c, c);
    return ok;
}

// What About This Mac and System Information show. NVIDIA's own driver leaves "NVIDIA Chip Model" for every card it was not
// sold with on the Mac, and a memory size that stops at 4 GB. The name is the card's, as its RM gives it.
void NVRMLegacy::publishCard(const char *name, NvU32 ramKb)
{
    if (name[0] && strcmp(name, "Graphics Device") && strcmp(name, "NVIDIA Chip Model")) {
        char model[80];
        snprintf(model, sizeof model, "%s%s", strncmp(name, "NVIDIA", 6) ? "NVIDIA " : "", name);
        fPci->setProperty("model", (void *)model, (unsigned)strlen(model) + 1);
        fNamed = true;
    }
    if (ramKb) {
        fPci->setProperty("VRAM,totalsize", (UInt64)ramKb * 1024, 64);
        fPci->setProperty("VRAM,totalMB", (UInt64)ramKb >> 10, 32);
    }
}

// 1 while the window server is held back for the card. The boot helper (legacyrm_desktop.sh) switches the display path on
// in that time and then writes 0. The bridge lets go by itself when nobody does.
static volatile UInt32 gHold = 0;
enum { kHoldSeconds = 25 };
static int holdSysctl SYSCTL_HANDLER_ARGS
{
    int v = (int)gHold;
    const int e = sysctl_handle_int(oidp, &v, 0, req);
    if (e || !req->newptr) return e;
    if (!v) OSCompareAndSwap(1, 0, &gHold);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nvrml_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, holdSysctl, "I",
            "1 while the window server waits for the card; write 0 to let it start");

// What the RM calls cost: kind, count, average and longest time in us since the last write to debug.nvrml_calls.
struct CallStat { NvU32 kind; volatile SInt32 n; volatile SInt64 ns; volatile SInt64 max; };
static CallStat gCalls[24];
static void countCall(NvU32 kind, uint64_t t0)
{
    uint64_t t1 = 0, ns = 0;
    clock_get_uptime(&t1);
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    for (CallStat &c : gCalls) {
        if (c.kind != kind && (c.kind || !OSCompareAndSwap(0, kind, &c.kind)) && c.kind != kind) continue;
        OSIncrementAtomic(&c.n);
        OSAddAtomic64((SInt64)ns, &c.ns);
        if ((SInt64)ns > c.max) c.max = (SInt64)ns;
        return;
    }
}
static int callsSysctl SYSCTL_HANDLER_ARGS
{
    if (req->newptr) { for (CallStat &c : gCalls) { c.n = 0; c.ns = 0; c.max = 0; } return 0; }
    char b[1024]; size_t at = 0; b[0] = 0;
    for (const CallStat &c : gCalls)
        if (c.n && at < sizeof b - 48) at += (size_t)snprintf(b + at, sizeof b - at, "%x:%d/%lld/%lld ", c.kind, (int)c.n, c.ns / c.n / 1000, c.max / 1000);
    return SYSCTL_OUT(req, b, at + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, nvrml_calls, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, callsSysctl, "A",
            "RM calls by kind (escape number, or the class for an allocation): count/average us/longest us; write to clear");

// All drivers for a card are probed before the first one starts, so NVAccel knows not to wait for NVRM.kext.
IOService *NVRMLegacy::probe(IOService *provider, SInt32 *score)
{
    provider->setProperty("nvrm-legacy", kOSBooleanTrue);
    return IOService::probe(provider, score);
}

// Opens one of NVIDIA's framebuffers the way the window server would, which is what starts the old RM. On a card with no
// outputs the open itself is refused, after the RM is up.
void NVRMLegacy::wakeRm()
{
    OSDictionary *m = serviceMatching("NVDA");
    if (!m) return;
    IOService *fb = waitForMatchingService(m, 5ull * 1000 * 1000 * 1000);
    if (fb) fb->release();
    OSIterator *it = fb ? getMatchingServices(m) : nullptr;
    m->release();
    if (!it) { LOG("no framebuffer of NVIDIA's to open; the window server starts the RM"); return; }
    while (IOService *f = OSDynamicCast(IOService, it->getNextObject())) {
        const IORegistryEntry *up = f;
        while (up && up != fPci) up = up->getParentEntry(gIOServicePlane);
        if (!up) continue;
        IOUserClient *c = nullptr;
        const IOReturn rc = f->newUserClient(kernel_task, kernel_task, 0, nullptr, &c);
        LOG("opened %s for the RM: 0x%x, RM %s", f->getName(), rc, NvRmIsInitialized() ? "up" : "not up");
        if (rc == kIOReturnSuccess && c) { c->clientClose(); c->release(); }
        if (NvRmIsInitialized()) break;
    }
    it->release();
}

void NVRMLegacy::letDesktopStart()
{
    for (unsigned i = 0; gHold && i < kHoldSeconds * 20; i++) {
        IOLockLock(fLock);
        const bool stop = fStopping;
        IOLockUnlock(fLock);
        if (stop) break;
        IOSleep(50);
    }
    LOG("the window server may start (%s)", gHold ? "nobody switched the display path on" : "display path done");
    gHold = 0;
    getResourceService()->adjustBusy(-1);
}

// ---------------------------------------------------------------------------------------------------------------
// Status for the control app

enum { kStDevice = 0x4e4c0021, kStSubdevice = 0x4e4c0022, kStatusAgeMs = 200 };

bool NVRMLegacy::statusOpenLocked()
{
    if (fStClient) return true;
    if (!fGpuId) return false;                               // waitForRm() has not had its answer yet
    NvU32 c = 0;
    if (NvRmAllocRoot(&c) != NV_OK || !c) return false;
    NV0000_CTRL_GPU_GET_ID_INFO_PARAMS info = {};
    info.gpuId = fGpuId;
    NV0080_ALLOC_PARAMETERS dev = {};
    NV2080_ALLOC_PARAMETERS sub = {};
    NV_STATUS st = NvRmControl(c, c, NV0000_CTRL_CMD_GPU_GET_ID_INFO, &info, sizeof info);
    dev.deviceId = info.deviceInstance;
    sub.subDeviceId = info.subDeviceInstance;
    if (st == NV_OK) st = NvRmAlloc(c, c, kStDevice, NV01_DEVICE_0, &dev);
    if (st == NV_OK) st = NvRmAlloc(c, kStDevice, kStSubdevice, NV20_SUBDEVICE_0, &sub);
    if (st != NV_OK) { NvRmFree(c, c, c); return false; }
    fStClient = c;
    return true;
}

// The 387 RM's own layouts, found by asking a P100: none of these is in the headers this kext is built with.
void NVRMLegacy::statusReadLocked()
{
    NvrmlStatus s = {};
    const NvU32 c = fStClient;
    struct Busy { NvU32 domain, percent, target, hysteresis; };
    for (int i = 0; i < 2; i++) {                            // one domain a call: a card without one refuses the whole list
        Busy b = { i ? 0x10u : 1u, 0, 0, 0 };
        struct { NvU32 n, pad; NvP64 list; NvU32 flags, pad2; NvU64 other; NvU32 us, pad3; } q = { 1, 0, NV_PTR_TO_NvP64(&b), 0, 0, 0, 0, 0 };
        static_assert(sizeof q == 0x28, "load");
        if (NvRmControl(c, kStSubdevice, 0x20802094 /* PERF_GET_PERFMON_SAMPLE */, &q, sizeof q) == NV_OK && q.us)
            nvrml_st_percent(&s, i ? NVRML_ST_MEMLOAD : NVRML_ST_LOAD, b.percent);
    }
    for (NvU32 e = 1; e <= 2; e++) {
        NV2080_CTRL_PERF_GET_VID_ENG_PERFMON_SAMPLE_PARAMS q = {};
        q.engineType = (NV2080_CTRL_CMD_PERF_VID_ENG)e;
        if (NvRmControl(c, kStSubdevice, NV2080_CTRL_CMD_PERF_GET_VID_ENG_PERFMON_SAMPLE, &q, sizeof q) == NV_OK && q.samplingPeriodUs)
            nvrml_st_percent(&s, e == 1 ? NVRML_ST_ENC : NVRML_ST_DEC, q.clkPercentBusy);
    }
    union { NvU32 w[0x38c / 4]; struct { NvU32 mask, pad, mw, mw2, ma, uv; } a; struct { NvU32 on, now, lo, def, hi; } l; } q;
    bzero(&q, sizeof q);
    q.a.mask = 1;                                            // the first channel is the whole board
    if (NvRmControl(c, kStSubdevice, 0x20802613 /* PMGR_PWR_MONITOR_GET_STATUS */, &q, 0x38c) == NV_OK && q.a.uv)
        nvrml_st_set(&s, NVRML_ST_MW, q.a.mw);
    bzero(&q, sizeof q);                                     // "now" in this one never changes; only the limits are used
    if (NvRmControl(c, kStSubdevice, 0x20802630 /* PMGR power limit range */, &q, 0x284) == NV_OK && q.l.on && q.l.hi && q.l.hi != ~0u) {
        nvrml_st_set(&s, NVRML_ST_MWMIN, q.l.lo); nvrml_st_set(&s, NVRML_ST_MWDEF, q.l.def); nvrml_st_set(&s, NVRML_ST_MWMAX, q.l.hi);
    }
    NvU32 limit = 0;
    if (powerLimitLocked(0, &limit) == 0 && limit) nvrml_st_set(&s, NVRML_ST_MWLIM, limit);
    int may = 0;
    if (boostLocked(-1, &may) == 0) nvrml_st_set(&s, NVRML_ST_BOOST, (NvU32)may);
    eccReadLocked(&s);
    for (int i = 0; i < 2; i++) {                            // 0x1000: twice the shader clock; 0x10: memory; kHz
        struct { NvU32 flags, domain, actual, target, source; } k = { 0, i ? 0x10u : 0x1000u, 0, 0, 0 };
        struct { NvU32 flags, n; NvP64 list; } g = { 0, 1, NV_PTR_TO_NvP64(&k) };
        if (NvRmControl(c, kStSubdevice, 0x20801002 /* CLK_GET_INFO */, &g, sizeof g) == NV_OK && k.actual)
            nvrml_st_set(&s, i ? NVRML_ST_MEM : NVRML_ST_GFX, k.actual / (i ? 1000 : 2000));
    }
    NvU32 ps = 0;
    if (NvRmControl(c, kStSubdevice, NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE, &ps, sizeof ps) == NV_OK) nvrml_st_pstate(&s, ps);
    NV2080_CTRL_FB_INFO ram[2] = {};
    ram[0].index = NV2080_CTRL_FB_INFO_INDEX_RAM_SIZE;
    ram[1].index = NV2080_CTRL_FB_INFO_INDEX_HEAP_FREE;
    NV2080_CTRL_FB_GET_INFO_PARAMS fb = {};
    fb.fbInfoListSize = 2; fb.fbInfoList = NV_PTR_TO_NvP64(ram);
    if (NvRmControl(c, kStSubdevice, NV2080_CTRL_CMD_FB_GET_INFO, &fb, sizeof fb) == NV_OK && ram[0].data && ram[1].data <= ram[0].data) {
        nvrml_st_set(&s, NVRML_ST_VRAM, ram[0].data >> 10); nvrml_st_set(&s, NVRML_ST_VRAMFREE, ram[1].data >> 10);
    }
    UInt8 cap = 0;
    if (fPci->findPCICapability(kIOPCIPCIExpressCapability, &cap) && cap)
        nvrml_st_link(&s, fPci->configRead32(cap + 0x0c), fPci->configRead16(cap + 0x12));
    fSt = s;
}

unsigned NVRMLegacy::status(char *b, unsigned cap)
{
    IOLockLock(fStLock);
    uint64_t now = 0, ns = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now - fStAt, &ns);
    if ((!fStAt || ns > kStatusAgeMs * 1000000ull) && statusOpenLocked()) { statusReadLocked(); clock_get_uptime(&fStAt); }
    const unsigned n = nvrml_st_print(&fSt, b, cap);
    IOLockUnlock(fStLock);
    return n;
}

// The 387 RM's power policies: the limits in mW that its power control holds the card to (0x2080261a reads them, 0x2080261b sets
// them). None of this is in the headers. The board's own is known by its value: at the start it is the default of the board.
struct PolicyControls {
    NvU32 mask; struct { NvU32 type, limit, extra; } p[32];
    NvU32 others[(0x33c - 0x184) / 4];
};
static_assert(sizeof(PolicyControls) == 0x33c, "power policies");
enum { kPolicyUnknown = -2, kPolicyNone = -1 };

bool NVRMLegacy::powerRangeLocked(NvU32 *lo, NvU32 *def, NvU32 *hi)
{
    union { NvU32 w[0x284 / 4]; struct { NvU32 on, now, lo, def, hi; } l; } q;
    bzero(&q, sizeof q);
    if (!statusOpenLocked() || NvRmControl(fStClient, kStSubdevice, 0x20802630, &q, sizeof q) != NV_OK || !q.l.on) return false;
    *lo = q.l.lo; *def = q.l.def; *hi = q.l.hi;
    return q.l.lo && q.l.lo <= q.l.def && q.l.def <= q.l.hi;
}

// Reads the board's limit; with `want` it is set first. 0 = this card has none that can be set.
int NVRMLegacy::powerLimitLocked(NvU32 want, NvU32 *is)
{
    *is = 0;
    PolicyControls *c = (PolicyControls *)IOMalloc(sizeof *c);
    if (!c) return ENOMEM;
    int rc = ENOTSUP;
    NvU32 lo = 0, def = 0, hi = 0;
    if (powerRangeLocked(&lo, &def, &hi)) {
        auto get = [&](int i) { bzero(c, sizeof *c); c->mask = 1u << i; return NvRmControl(fStClient, kStSubdevice, 0x2080261a, c, sizeof *c) == NV_OK; };
        if (fPolicy == kPolicyUnknown) {
            fPolicy = kPolicyNone;
            unsigned found = 0;
            for (int i = 0; i < 32; i++) if (get(i) && c->p[i].limit == def) { fPolicy = i; found++; }
            if (found != 1) { LOG("%u power policies have the board's default of %u mW: the limit cannot be set", found, def); fPolicy = kPolicyNone; }
        }
        if (fPolicy >= 0 && get(fPolicy)) {
            rc = 0;
            if (want && (want < lo || want > hi)) rc = EINVAL;
            else if (want && want != c->p[fPolicy].limit) {
                c->p[fPolicy].limit = want;
                const NV_STATUS st = NvRmControl(fStClient, kStSubdevice, 0x2080261b, c, sizeof *c);
                LOG("power limit %u mW: 0x%x", want, st);
                if (st != NV_OK || !get(fPolicy) || c->p[fPolicy].limit != want) rc = EIO;
            }
            if (get(fPolicy)) *is = c->p[fPolicy].limit;
        }
    }
    IOFree(c, sizeof *c);
    return rc;
}

int NVRMLegacy::powerLimit(NvU32 want, NvU32 *is)
{
    IOLockLock(fStLock);
    const int rc = powerLimitLocked(want, is);
    IOLockUnlock(fStLock);
    return rc;
}

// Clocks above the rated ones. The RM asks several clients in turn; the global one (2) is what a tool of the user's sets:
// 0 leaves the card alone, 2 keeps it at the rated clock. `set` < 0 only reads. 1 = the card may boost.
int NVRMLegacy::boostLocked(int set, int *is)
{
    struct { NvU32 client, action; } q = { 2, 0 };
    if (!statusOpenLocked()) return ENXIO;
    if (set >= 0) {
        q.action = set ? 0 : 2;
        const NV_STATUS st = NvRmControl(fStClient, kStSubdevice, 0x2080206f /* PERF_RATED_TDP_SET_CONTROL */, &q, sizeof q);
        LOG("boost clocks %s: 0x%x", set ? "on" : "off", st);
        if (st != NV_OK) return st == NV_ERR_NOT_SUPPORTED ? ENOTSUP : EIO;
        q = { 2, 0 };
    }
    if (NvRmControl(fStClient, kStSubdevice, 0x2080206e /* PERF_RATED_TDP_GET_CONTROL */, &q, sizeof q) != NV_OK) return ENOTSUP;
    *is = q.action != 2;
    return set >= 0 && *is != (set != 0) ? EIO : 0;
}

int NVRMLegacy::boost(int set, int *is)
{
    IOLockLock(fStLock);
    const int rc = boostLocked(set, is);
    IOLockUnlock(fStLock);
    return rc;
}

// Error correction of the card's memories: on now, the setting for the next start of the card, errors since then.
void NVRMLegacy::eccReadLocked(NvrmlStatus *s)
{
    struct Unit { NvU8 enabled, supported, pad[6]; NvU64 dbe, dbeKept, sbe, sbeKept; };
    struct Ecc { Unit unit[9]; NvU32 flags, pad; };
    static_assert(sizeof(Ecc) == 0x170, "the 387 RM's ECC status");
    struct { NvU32 now, factory; } c = { ~0u, ~0u };
    if (NvRmControl(fStClient, kStSubdevice, 0x20800133 /* GPU_QUERY_ECC_CONFIGURATION */, &c, sizeof c) == NV_OK && c.now <= 1) nvrml_st_set(s, NVRML_ST_ECCNEXT, c.now);
    Ecc *e = (Ecc *)IOMalloc(sizeof *e);
    if (!e) return;
    bzero(e, sizeof *e);
    if (NvRmControl(fStClient, kStSubdevice, 0x2080012f /* GPU_QUERY_ECC_STATUS */, e, sizeof *e) == NV_OK) {
        bool any = false, on = false; NvU64 bad = 0, fixed = 0;
        for (const Unit &u : e->unit) if (u.supported) { any = true; if (u.enabled) { on = true; bad += u.dbe; fixed += u.sbe; } }
        if (any) nvrml_st_set(s, NVRML_ST_ECC, on);
        if (on) { nvrml_st_set(s, NVRML_ST_ECCBAD, bad > 0xffffffffu ? 0xffffffffu : (NvU32)bad); nvrml_st_set(s, NVRML_ST_ECCFIXED, fixed > 0xffffffffu ? 0xffffffffu : (NvU32)fixed); }
    }
    IOFree(e, sizeof *e);
}

static NVRMLegacy *gStatusOf;                                // set before the sysctl is registered, cleared after it is gone
static int statusSysctl SYSCTL_HANDLER_ARGS
{
    char b[512];
    if (req->newptr) return EPERM;
    if (!gStatusOf) return ENXIO;
    return SYSCTL_OUT(req, b, gStatusOf->status(b, sizeof b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, nvrml_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, statusSysctl, "A",
            "load, power, clocks, memory and link of the card; see nvrml_status.h");
static int stockSysctl SYSCTL_HANDLER_ARGS
{
    char b[192];
    if (req->newptr) return EPERM;
    if (!gStatusOf) return ENXIO;
    return SYSCTL_OUT(req, b, gStatusOf->stock(b, sizeof b) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, nvrml_stock, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, stockSysctl, "A",
            "video memory kept ready for new surfaces");

// In mW, as in debug.nvrml_status (mwmin, mwdef, mwmax). Only root can set it; the card forgets it when it starts again.
static int powerSysctl SYSCTL_HANDLER_ARGS
{
    if (!gStatusOf) return ENXIO;
    NvU32 is = 0;
    int rc = gStatusOf->powerLimit(0, &is), v = (int)is;
    if (rc) return rc;
    rc = sysctl_handle_int(oidp, &v, 0, req);
    if (rc || !req->newptr) return rc;
    return v > 0 ? gStatusOf->powerLimit((NvU32)v, &is) : EINVAL;
}
SYSCTL_PROC(_debug, OID_AUTO, nvrml_power_limit, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, powerSysctl, "I", "power limit of the card in mW");

static int boostSysctl SYSCTL_HANDLER_ARGS
{
    if (!gStatusOf) return ENXIO;
    int v = 0, rc = gStatusOf->boost(-1, &v), is = 0;
    if (rc) return rc;
    rc = sysctl_handle_int(oidp, &v, 0, req);
    if (rc || !req->newptr) return rc;
    return v == 0 || v == 1 ? gStatusOf->boost(v, &is) : EINVAL;
}
SYSCTL_PROC(_debug, OID_AUTO, nvrml_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, boostSysctl, "I", "1: clocks above the rated one are allowed");

void NVRMLegacy::sysctlsGone()
{
    if (!fSysctl) return;
    sysctl_unregister_oid(&sysctl__debug_nvrml_hold);
    sysctl_unregister_oid(&sysctl__debug_nvrml_calls);
    if (gStatusOf == this) { sysctl_unregister_oid(&sysctl__debug_nvrml_status); sysctl_unregister_oid(&sysctl__debug_nvrml_stock); sysctl_unregister_oid(&sysctl__debug_nvrml_power_limit); sysctl_unregister_oid(&sysctl__debug_nvrml_boost); gStatusOf = nullptr; }
    fSysctl = false;
}

bool NVRMLegacy::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fLock = IOLockAlloc();
    fKLock = IOLockAlloc();
    fCeLock = IOLockAlloc();
    fCeNap = IOLockAlloc();
    fStLock = IOLockAlloc();
    fT = (Tables *)IOMalloc(sizeof *fT);
    if (!fLock || !fKLock || !fCeLock || !fCeNap || !fStLock || !fT) return false;
    bzero(fT, sizeof *fT);
    if (!PE_parse_boot_argn("nvrmlchan", &gChanValve, sizeof gChanValve)) gChanValve = 0;
    if (gChanValve) LOG("nvrmlchan=%u: GPU channels for every account (%s)", gChanValve,
                        gChanValve == 1 ? "physical-mode copies denied" : "the RM's own channel privilege");
    setName("NVRMLegacy");
    setProperty("RMAnswers", kOSBooleanFalse);
    // The RM starts, and then attaches the GPU, when the window server opens NVIDIA's framebuffer
    // (NVDA::enableController). The window server waits for every driver's start() to return first, so waiting for the
    // RM here would only delay it by as long as this waits. A thread waits instead.
    // With the desktop on a virtual machine's display (nmhybrid) the thread starts the RM itself, and the registry counts
    // as busy meanwhile, so the very first login window is already drawn by the card.
    // The hold is on IOResources: the family refuses to open a framebuffer while anything below the card is busy.
    uint32_t hybrid = 0, accel = 0, early = 1;
    PE_parse_boot_argn("nmhybrid", &hybrid, sizeof hybrid);
    PE_parse_boot_argn("nvaccel", &accel, sizeof accel);
    PE_parse_boot_argn("nvrmlearly", &early, sizeof early);
    sysctl_register_oid(&sysctl__debug_nvrml_hold);
    sysctl_register_oid(&sysctl__debug_nvrml_calls);
    if (!gStatusOf) { gStatusOf = this; sysctl_register_oid(&sysctl__debug_nvrml_status); sysctl_register_oid(&sysctl__debug_nvrml_stock); sysctl_register_oid(&sysctl__debug_nvrml_power_limit); sysctl_register_oid(&sysctl__debug_nvrml_boost); }
    fSysctl = true;
    if (hybrid && accel && early && OSCompareAndSwap(0, 1, &gHold)) { fHolding = true; getResourceService()->adjustBusy(1); }
    thread_t t;
    fWaiting = true;
    retain();
    if (kernel_thread_start(waitThread, this, &t) != KERN_SUCCESS) {
        if (fHolding) { gHold = 0; getResourceService()->adjustBusy(-1); }
        sysctlsGone();
        fWaiting = false; release(); return false;
    }
    thread_deallocate(t);
    return true;
}

void NVRMLegacy::waitThread(void *self, wait_result_t)
{
    NVRMLegacy *me = (NVRMLegacy *)self;
    if (me->fHolding) me->wakeRm();
    // The attach finishes on a thread of the RM's own, shortly after the open.
    for (unsigned i = 0; me->fHolding && i < 50 && !NvRmIsInitialized(); i++) IOSleep(100);
    if (me->fHolding && !NvRmIsInitialized()) { LOG("the RM did not start early; the window server starts it"); gHold = 0; }
    if (me->fHolding && !gHold) { me->letDesktopStart(); me->fHolding = false; }
    me->waitForRm();
    if (me->fHolding) me->letDesktopStart();
    IOLockLock(me->fLock);
    me->fWaiting = false;
    IOLockWakeup(me->fLock, &me->fWaiting, false);
    IOLockUnlock(me->fLock);
    me->release();
    thread_terminate(current_thread());
}

// NvRmIsInitialized turns true before the attach and stays true if that fails, so wait for an answer about the card too.
void NVRMLegacy::waitForRm()
{
    for (unsigned i = 0; !(NvRmIsInitialized() && askRm(false)); i++) {
        if (i == 240) {   // two minutes: say why once, and keep waiting
            LOG("no answer about this GPU yet; Vulkan and Metal will find nothing until there is one");
            if (NvRmIsInitialized()) askRm(true); else LOG("NVIDIA's RM has not started: no screen of this card was opened");
        }
        IOLockLock(fLock);
        AbsoluteTime until;
        clock_interval_to_deadline(500, kMillisecondScale, &until);
        if (!fStopping) IOLockSleepDeadline(fLock, &fStopping, until, THREAD_UNINT);
        const bool stop = fStopping;
        IOLockUnlock(fLock);
        if (stop) return;
    }
    askRm(true);
    setProperty("RMAnswers", kOSBooleanTrue);
    registerService();
    // NVAccel waits for this before it starts on the card (the same handshake NVRM.kext gives it).
    fPci->setProperty("nvrm-claimed", kOSBooleanTrue);
    // NVAccel stops waiting after 30 s; offer it the card again now that it is claimed.
    fPci->registerService();
    LOG("ready on %04x:%04x", fPci->configRead16(kIOPCIConfigVendorID), fPci->configRead16(kIOPCIConfigDeviceID));
}

void NVRMLegacy::stop(IOService *provider)
{
    if (fLock) {
        IOLockLock(fLock);
        fStopping = true;
        IOLockWakeup(fLock, &fStopping, false);
        while (fWaiting) IOLockSleep(fLock, &fWaiting, THREAD_UNINT);
        IOLockUnlock(fLock);
        sysctlsGone();
    }
    if (fKLock) {
        IOLockLock(fKLock);
        fKeeperStop = true;
        IOLockWakeup(fKLock, &fKeeper, false);
        while (fKeeper) IOLockSleep(fKLock, &fKeeperStop, THREAD_UNINT);
        IOLockUnlock(fKLock);
    }
    fCeUp = false;
    if (fStClient) NvRmFree(fStClient, fStClient, fStClient);
    fStClient = 0;
    if (fStLock) { IOLockFree(fStLock); fStLock = nullptr; }
    if (fKClient) NvRmFree(fKClient, fKClient, fKClient);   // everything under it goes with it
    fKClient = fKSpace = 0;
    Grant **const lists[] = { &fGrants, &fReady, &fDead };
    for (Grant **l : lists) while (Grant *g = *l) { *l = g->next; IOFree(g, sizeof *g); }
    if (fKLock) { IOLockFree(fKLock); fKLock = nullptr; }
    if (fCeLock) { IOLockFree(fCeLock); fCeLock = nullptr; }
    if (fCeNap) { IOLockFree(fCeNap); fCeNap = nullptr; }
    OSSafeReleaseNULL(fRegs);
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOService::stop(provider);
}

IOReturn NVRMLegacy::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler)
{
    if (type != kTypeCtl && type != kTypeDev) return kIOReturnBadArgument;
    // nvrml_policy.h: no connection for ordinary accounts (mapping, allocation and control requests are passed to the
    // RM with kernel privilege and are not filtered per request yet)
    const uint32_t uid = kauth_getuid();
    if (!nvrml_client_admit(uid, gChanValve)) {
        static int logged; if (logged < 4) { logged++; LOG("connection refused for uid %u (boot-arg nvrmlchan not set)", uid); }
        return kIOReturnNotPermitted;
    }
    NVRMLegacyClient *c = OSTypeAlloc(NVRMLegacyClient);
    if (!c) return kIOReturnNoMemory;
    if (!c->initWithTask(owningTask, securityID, type, properties) || !c->attach(this) || !c->start(this)) {
        c->detach(this); c->release(); return kIOReturnError;
    }
    *handler = c;
    return kIOReturnSuccess;
}

// NVAccel's requests. nvNewAccelClient vends the same connection newUserClient does; NVAccel attaches it to a carrier.
// The memory requests are the ones NVRMFB and NVRM.kext answer on newer cards (nvrm_vram_abi.h, nvrm_gpuva_abi.h,
// nvrm_surfshare_abi.h). There is no display here, so nothing answers the scanout and flip requests.
IOReturn NVRMLegacy::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo("nvNewAccelClient")) {
        IOUserClient **out = (IOUserClient **)p3;
        const UInt32 type = (UInt32)(uintptr_t)p2;
        if (!out || !p1 || (type != kTypeCtl && type != kTypeDev)) return kIOReturnBadArgument;
        *out = nullptr;
        NVRMLegacyClient *c = OSTypeAlloc(NVRMLegacyClient);
        if (!c) return kIOReturnNoMemory;
        c->setOwner(this);
        if (!c->initWithTask((task_t)p1, nullptr, type, nullptr)) { c->release(); return kIOReturnNoResources; }
        *out = c;
        return kIOReturnSuccess;
    }
    if (fn && p1) {
        if (fn->isEqualTo(NVRM_VRAM_FN_ALLOC)) return vramAlloc((struct NVRMVramRequest *)p1);
        if (fn->isEqualTo(NVRM_VRAM_FN_FREE)) return vramFree((struct NVRMVramRequest *)p1);
        if (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES)) {
            struct NVRMRmHandles *h = (struct NVRMRmHandles *)p1;
            if (h->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
            IOLockLock(fKLock);
            const bool up = kernelSideLocked();
            IOLockUnlock(fKLock);
            if (!up) return kIOReturnNotReady;
            h->kapiDevice = this;                         // opaque to NVAccel; checked when it comes back
            h->hClient = h->hDevice = h->hSubDevice = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_ALLOC) || fn->isEqualTo(NVRM_GPUVA_FN_MAP) || fn->isEqualTo(NVRM_GPUVA_FN_FREE))
            return gpuVa(fn, (struct NVRMGpuVaRequest *)p1);
        if (fn->isEqualTo(NVRM_SS_FN_RM)) return surfShare((struct NVRMSurfShareRm *)p1);
        if (fn->isEqualTo(NVRM_SS_FN_PAGEOFF)) return surfPageoff((struct NVRMSurfPageoff *)p1);
        if (fn->isEqualTo(NVRM_SS_FN_PAGEON)) return surfPageon((struct NVRMSurfPageon *)p1);
    }
    // Anything else (nvScanoutInfo, nvFlipToSurface, ...) gets IOService's answer: unsupported.
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

// ---------------------------------------------------------------------------------------------------------------
// Video memory for NVAccel

enum { kKDevice = 0x4e4c0011, kKSubdevice = 0x4e4c0012, kKSpace = 0x4e4c0013, kKObjects = 0x4e4c1000 };

// Opens the bridge's own client, device and subdevice the first time NVAccel asks for memory.
bool NVRMLegacy::kernelSideLocked()
{
    if (fKClient) return true;
    if (!fGpuId && !askRm(false)) return false;
    NvU32 c = 0;
    NV_STATUS st = NvRmAllocRoot(&c);
    if (st != NV_OK || !c) return false;
    NV0000_CTRL_GPU_GET_ID_INFO_PARAMS info = {};
    info.gpuId = fGpuId;
    st = NvRmControl(c, c, NV0000_CTRL_CMD_GPU_GET_ID_INFO, &info, sizeof info);
    NV0080_ALLOC_PARAMETERS dev = {};
    NV2080_ALLOC_PARAMETERS sub = {};
    dev.deviceId = info.deviceInstance;
    sub.subDeviceId = info.subDeviceInstance;
    if (st == NV_OK) st = NvRmAlloc(c, c, kKDevice, NV01_DEVICE_0, &dev);
    if (st == NV_OK) st = NvRmAlloc(c, kKDevice, kKSubdevice, NV20_SUBDEVICE_0, &sub);
    if (st != NV_OK) {
        static int said; if (said < 4) { said++; LOG("accelerator memory: no RM device (status 0x%x)", st); }
        NvRmFree(c, c, c);
        return false;
    }
    NvU64 bar1 = 0;
    if (IODeviceMemory *m = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1)) bar1 = m->getLength();
    fBudget = nvrml_vram_budget(bar1);
    fKClient = c;
    LOG("accelerator memory: ready, BAR1 %llu MB, at most %llu MB of grants", bar1 >> 20, fBudget >> 20);
    const char *why = ceOpenLocked(&st);
    fCeUp = !why;
    if (why) LOG("copy engine: not available, the CPU copies instead: %s (status 0x%x)", why, st);
    else LOG("copy engine: ready (class 0x%x)", fCeClass);
    int stock = 1;
    PE_parse_boot_argn("nvrmlstock", &stock, sizeof stock);
    fStock.most = fBudget / 32;
    thread_t t = THREAD_NULL;
    if (stock && !fKeeper && !fKeeperStop) {
        fKeeper = true;
        if (kernel_thread_start(keeperThread, this, &t) == KERN_SUCCESS) thread_deallocate(t); else fKeeper = false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Copy engine. Set up the way the Vulkan driver opens a channel on this RM (nvk-legacy-rm.patch): the device's default
// address space, a context DMA over all of it, USERD mapped from the channel object, and no doorbell.

// An address of its own in the device's default space, then the memory at it.
NV_STATUS NVRMLegacy::ceMap(NvU32 hMemory, NvU64 len, bool system, NvU32 *hVirt, NvU64 *va)
{
    NV_MEMORY_ALLOCATION_PARAMS m = {};
    m.owner = fKClient;
    m.type = NVOS32_TYPE_IMAGE;
    m.flags = NVOS32_ALLOC_FLAGS_VIRTUAL;
    m.size = len;
    const NvU32 h = nextObj();
    NV_STATUS st = allocMem(fKClient, kKDevice, h, 0x50a0 /* NV50_MEMORY_VIRTUAL */, &m);
    if (st != NV_OK) return st;
    NvU64 at = 0;
    st = NvRmMapMemoryDma(fKClient, kKDevice, h, hMemory, 0, len, DRF_DEF(OS46, _FLAGS, _PAGE_KIND, _VIRTUAL)
                          | (system ? DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE) : DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _DISABLE)), &at);
    if (st != NV_OK) { NvRmFree(fKClient, kKDevice, h); return st; }
    *hVirt = h; *va = at;
    return NV_OK;
}

NV_STATUS NVRMLegacy::ceSysmem(NvU64 len, uint8_t **kva, NvU64 *va, NvU32 *h)
{
    *h = nextObj();
    void *p = nullptr;
    NvU64 limit = len - 1;
    NvU32 virt = 0;
    NV_STATUS st = NvRmAllocMemory64(fKClient, kKDevice, *h, 0x003e /* NV01_MEMORY_SYSTEM */, 1u << 30 | 0x1010 /* cached */, &p, &limit);
    if (st != NV_OK) return st;
    p = nullptr;
    st = NvRmMapMemory(fKClient, kKDevice, *h, 0, len, &p, 0);
    if (st != NV_OK || !p) return st != NV_OK ? st : NV_ERR_NO_MEMORY;
    *kva = (uint8_t *)p;
    return ceMap(*h, len, true, &virt, va);
}

// nullptr when the channel is open and has copied a test pattern, else the step that failed. What a failed step leaves
// behind goes with the client.
const char *NVRMLegacy::ceOpenLocked(NV_STATUS *st)
{
    int off = 0;
    *st = NV_OK;
    if (PE_parse_boot_argn("nvrmlce", &off, sizeof off) && !off) return "switched off (boot-arg nvrmlce=0)";
    NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS arch = {};
    if ((*st = NvRmControl(fKClient, kKSubdevice, NV2080_CTRL_CMD_MC_GET_ARCH_INFO, &arch, sizeof arch)) != NV_OK) return "chip";
    const NvU32 chan = nvrml_channel_class(arch.architecture);
    fCeClass = nvrml_ce_class(arch.architecture, arch.implementation);
    if (!chan || !fCeClass) return "no copy class for this chip";
    void *none = nullptr;
    NvU64 limit = 0;
    const NvU32 whole = nextObj(), wholeDma = nextObj();
    if ((*st = NvRmAllocMemory64(fKClient, kKDevice, whole, 0x0070, 0x11010, &none, &limit)) != NV_OK) return "address space";
    if ((*st = NvRmAllocContextDma2(fKClient, wholeDma, 0x0002, DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE), whole, 0, limit)) != NV_OK)
        return "address space object";
    NvU32 hCtl = 0, hStage = 0;
    if ((*st = ceSysmem(kCeControl, &fCeCtl, &fCeCtlVa, &hCtl)) != NV_OK) return "control memory";
    if ((*st = ceSysmem((NvU64)kCePiece * kCePieces, &fCeStage, &fCeStageVa, &hStage)) != NV_OK) return "staging memory";
    bzero(fCeCtl, kCeControl);
    const NvU32 err = nextObj();
    if ((*st = NvRmAllocContextDma2(fKClient, err, 0x0002, DRF_DEF(OS03, _FLAGS, _MAPPING, _KERNEL) | DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
                                    hCtl, kCeNotify, 0xfff)) != NV_OK) return "error notifier";
    // A copy engine of its own, so a copy never waits behind drawing. This RM numbers its engines differently from the
    // SDK (a P100's copy engine is type 4 here), so the engine is the one whose class list has the copy class.
    NvU32 types[32] = {};
    NV2080_CTRL_GPU_GET_ENGINES_PARAMS el = {};
    if ((*st = NvRmControl(fKClient, kKSubdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES, &el, sizeof el)) != NV_OK) return "engine count";
    if (el.engineCount > 32) el.engineCount = 32;
    el.engineList = NV_PTR_TO_NvP64(types);
    if ((*st = NvRmControl(fKClient, kKSubdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES, &el, sizeof el)) != NV_OK) return "engine list";
    const char *step = "no engine has the copy class";
    for (NvU32 i = el.engineCount; i-- > 0 && !fCeUserd; ) {
        NvU32 cls[32] = {};
        NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS cp = {};
        cp.engineType = types[i];
        if (NvRmControl(fKClient, kKSubdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST, &cp, sizeof cp) != NV_OK || cp.numClasses > 32) continue;
        cp.classList = NV_PTR_TO_NvP64(cls);
        if (NvRmControl(fKClient, kKSubdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST, &cp, sizeof cp) != NV_OK) continue;
        bool copy = false;
        for (NvU32 k = 0; k < cp.numClasses; k++) copy |= cls[k] == fCeClass;
        if (!copy) continue;
        NV_CHANNEL_ALLOC_PARAMS c = {};
        c.hObjectError = err; c.hObjectBuffer = wholeDma; c.gpFifoOffset = fCeCtlVa; c.gpFifoEntries = kCeRing;
        const NvU32 hChan = nextObj();
        if ((*st = NvRmAlloc(fKClient, kKDevice, hChan, chan, &c)) != NV_OK) { step = "channel"; continue; }
        NVB0B5_ALLOCATION_PARAMETERS ce = {};
        ce.version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1; ce.engineType = types[i];
        NVA06F_CTRL_BIND_PARAMS bind = {};
        bind.engineType = types[i];
        NvU8 on = 1;   // GPFIFO_SCHEDULE is one byte here (nvrml_abi387.h)
        void *regs = nullptr;
        if ((*st = NvRmAlloc(fKClient, hChan, nextObj(), fCeClass, &ce)) != NV_OK) step = "copy object";
        else if ((*st = NvRmControl(fKClient, hChan, NVA06F_CTRL_CMD_BIND, &bind, sizeof bind)) != NV_OK) step = "bind";
        else if ((*st = NvRmControl(fKClient, hChan, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &on, sizeof on)) != NV_OK) step = "schedule";
        else if ((*st = NvRmMapMemory(fKClient, kKDevice, hChan, 0, 0x200, &regs, 0)) != NV_OK || !regs) step = "channel registers";
        else { fCeUserd = (volatile NvU32 *)regs; break; }
        NvRmFree(fKClient, kKDevice, hChan);
    }
    if (!fCeUserd) return step;
    // Proof before anything relies on it: a pattern, then a clear.
    volatile NvU32 *a = (volatile NvU32 *)fCeStage, *b = (volatile NvU32 *)(fCeStage + kCePiece);
    for (NvU32 i = 0; i < 1024; i++) { a[i] = 0x9e3779b9u * (i + 1); b[i] = ~0u; }
    if (!ceWait(ceSend(fCeStageVa, fCeStageVa + kCePiece, 4096))) return "the test copy did not finish";
    for (NvU32 i = 0; i < 1024; i++) if (b[i] != 0x9e3779b9u * (i + 1)) return "the test copy is wrong";
    if (!ceWait(ceSend(0, fCeStageVa + kCePiece, 4096))) return "the test clear did not finish";
    for (NvU32 i = 0; i < 1024; i++) if (b[i]) return "the test clear is wrong";
    return nullptr;
}

// Queues one copy (src 0: a clear) and returns its number. At most kCePieces are ever in flight, far fewer than the
// ring and the command area hold.
NvU32 NVRMLegacy::ceSend(NvU64 src, NvU64 dst, NvU32 bytes)
{
    const NvU32 slot = fCePut, seq = ++fCeSeq, at = kCePush + slot % (0x1000 / (kCeWords * 4)) * kCeWords * 4;
    const unsigned n = nvrml_ce_copy((uint32_t *)(fCeCtl + at), fCeClass, src, dst, bytes, fCeCtlVa + kCeSem, seq);
    nvrml_ce_entry((uint32_t *)(fCeCtl + slot * 8), fCeCtlVa + at, n);
    fCePut = (slot + 1) % kCeRing;
    OSSynchronizeIO();
    __sync_synchronize();
    fCeUserd[0x8c / 4] = fCePut;       // GP_PUT: the channel fetches it from here
    (void)fCeUserd[0x8c / 4];
    return seq;
}

// A piece takes about 0.1 ms on 16 lanes and 0.3 ms on 4: a short look first, then naps, so that waiting for a whole
// picture does not keep a processor busy. looks: how often to look, 2 us apart, before the first nap.
bool NVRMLegacy::ceWait(NvU32 seq, unsigned looks)
{
    volatile NvU32 *sem = (volatile NvU32 *)(fCeCtl + kCeSem);
    for (unsigned i = 0; i < looks; i++) { if (nvrml_ce_reached(*sem, seq)) return true; IODelay(2); }
    for (unsigned i = 0; i < 40; i++) {
        uint64_t until = 0;
        clock_interval_to_deadline(100, kMicrosecondScale, &until);
        IOLockLock(fCeNap);
        IOLockSleepDeadline(fCeNap, fCeNap, until, THREAD_UNINT);     // nobody wakes it: this is a short sleep
        IOLockUnlock(fCeNap);
        if (nvrml_ce_reached(*sem, seq)) return true;
    }
    for (unsigned i = 0; i < 250; i++) { if (nvrml_ce_reached(*sem, seq)) return true; IOSleep(1); }
    fCeUp = false;                     // its memory stays: the channel may still write to it
    LOG("copy engine: a copy did not finish (at %u, wanted %u); the CPU copies from now on", *sem, seq);
    return false;
}

bool NVRMLegacy::ceClear(NvU64 va, NvU64 len)
{
    IOLockLock(fCeLock);
    bool ok = fCeUp;
    NvU32 last = fCeSeq, first = last;
    for (NvU64 o = 0; ok && o < len; ) {
        const NvU64 left = len - o;
        const NvU32 n = (NvU32)(left < (64u << 20) ? left : 64u << 20);
        if (last - first >= kCePieces) ok = ceWait(last - kCePieces + 1);
        if (ok) { last = ceSend(0, va + o, n); o += n; }
    }
    // WindowServer's main thread waits here for each new surface, and macOS stretches a 0.1 ms nap to as much as 1 ms
    if (ok) ok = ceWait(last, 150);
    IOLockUnlock(fCeLock);
    return ok;
}

// Graphics engine facts: this RM's subdevice has them, under its own numbers (nvrml_gr_index). Asked through the bridge's
// own client, since the request names the device. The RM refuses a list with a number it does not know, and so does this.
NV_STATUS NVRMLegacy::grInfo(NVXXXX_CTRL_XXX_INFO *list, NvU32 n)
{
    IOLockLock(fKLock);
    const bool up = kernelSideLocked();
    const NvU32 c = fKClient;
    IOLockUnlock(fKLock);
    if (!up) return NV_ERR_NOT_READY;
    for (NvU32 i = 0; i < n; i++) if (nvrml_gr_index(list[i].index) < 0) return NV_ERR_INVALID_ARGUMENT;
    NV_STATUS st = NV_OK;
    for (NvU32 i = 0; i < n && st == NV_OK; i++) {
        NVXXXX_CTRL_XXX_INFO one = {};
        one.index = (NvU32)nvrml_gr_index(list[i].index);
        NV0080_CTRL_GR_GET_INFO_PARAMS v1 = {};   // the subdevice form has the same layout here, without route info
        v1.grInfoListSize = 1;
        v1.grInfoList = NV_PTR_TO_NvP64(&one);
        st = NvRmControl(c, kKSubdevice, NV2080_CTRL_CMD_GR_GET_INFO, &v1, sizeof v1);
        if (st == NV_OK) list[i].data = one.data;
    }
    return st;
}

// Is this one of the RM's engine numbers for a video decoder (its class list has a class ending in b0)?
bool NVRMLegacy::decodes(NvU32 engine)
{
    IOLockLock(fKLock);
    const bool up = kernelSideLocked();
    const NvU32 c = fKClient;
    IOLockUnlock(fKLock);
    NvU32 cls[64] = {};
    NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS p = {};
    p.engineType = engine; p.numClasses = 64; p.classList = NV_PTR_TO_NvP64(cls);
    if (!up || NvRmControl(c, kKSubdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST, &p, sizeof p) != NV_OK) return false;
    for (NvU32 i = 0; i < NV_MIN(p.numClasses, (NvU32)64); i++) if ((cls[i] & 0xff) == 0xb0) return true;
    return false;
}

// The RM's number of the first video decoder, 0 = none.
NvU32 NVRMLegacy::decoder()
{
    for (NvU32 e = 1; !fDecoder && e < 64; e++) if (decodes(e)) fDecoder = e;
    return fDecoder;
}

Grant *NVRMLegacy::grantLocked(const void *handle) const
{
    for (Grant *g = fGrants; g; g = g->next) if (g == handle) return g;
    return nullptr;
}

static uint64_t nowMs() { uint64_t t = 0, ns = 0; clock_get_uptime(&t); absolutetime_to_nanoseconds(t, &ns); return ns / 1000000; }

// Allocates, maps and clears one block. Needs no lock; the caller has counted it in fGranted.
Grant *NVRMLegacy::grantMake(NvU64 len, NV_STATUS *st, const char **why)
{
    Grant *g = (Grant *)IOMallocZero(sizeof *g);
    if (!g) { *why = "no kernel memory"; return nullptr; }
    NV_MEMORY_ALLOCATION_PARAMS m = {};
    m.owner = fKClient;
    m.type = NVOS32_TYPE_IMAGE;
    m.size = len;
    m.alignment = NVRML_VRAM_GRAIN;
    m.flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
    // One physical run: NVAccel gives the family a single base address for the block.
    m.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS)
           | DRF_DEF(OS32, _ATTR, _FORMAT, _PITCH) | DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG);
    const NvU32 h = nextObj();
    *why = "NvRmAlloc";
    *st = allocMem(fKClient, kKDevice, h, 0x0040 /* NV01_MEMORY_LOCAL_USER */, &m);
    if (*st != NV_OK) { IOFree(g, sizeof *g); return nullptr; }
    g->hMemory = h; g->len = len;
    *why = "NvRmMapMemory";
    *st = NvRmMapMemory(fKClient, kKDevice, h, 0, len, &g->kva, 0);
    if (*st != NV_OK) g->kva = nullptr;
    if (g->kva) {
        *why = "the mapping is not one physical run";
        const ppnum_t first = pmap_find_phys(kernel_pmap, (addr64_t)(uintptr_t)g->kva);
        bool run = first != 0;
        for (NvU64 o = PAGE_SIZE; run && o < len; o += PAGE_SIZE)
            run = pmap_find_phys(kernel_pmap, (addr64_t)(uintptr_t)g->kva + o) == first + (ppnum_t)(o / PAGE_SIZE);
        if (run) {
            // Old contents belong to someone else, and a dead aperture must not be handed out.
            volatile NvU64 *q = (volatile NvU64 *)g->kva;
            if (fCeUp) ceMap(h, len, false, &g->hCeVirt, &g->ceVa);
            if (!g->ceVa || !ceClear(g->ceVa, len)) for (NvU64 i = 0; i < len / 8; i++) q[i] = 0;
            q[0] = 0x5A5AA5A5C0FFEE01ull;
            *why = "a written value did not read back";
            run = q[0] == 0x5A5AA5A5C0FFEE01ull;
            q[0] = 0;
        }
        if (run) { g->phys = ptoa_64(first) + ((uintptr_t)g->kva & PAGE_MASK); return g; }
    }
    grantUnmake(g);
    return nullptr;
}

void NVRMLegacy::grantUnmake(Grant *g)
{
    if (g->ceVa) { NvRmUnmapMemoryDma(fKClient, kKDevice, g->hCeVirt, g->hMemory, 0, g->ceVa); NvRmFree(fKClient, kKDevice, g->hCeVirt); }
    if (g->kva) NvRmUnmapMemory(fKClient, kKDevice, g->hMemory, g->kva, 0);
    NvRmFree(fKClient, kKDevice, g->hMemory);          // a duplicate keeps the memory itself alive
    IOFree(g, sizeof *g);
}

// Frees one block that nobody uses, for a request that does not fit. False when there is none.
bool NVRMLegacy::grantDropLocked()
{
    Grant *d = fDead;
    if (d) { fDead = d->next; fDeadCount--; }
    else if ((d = fReady)) {
        fReady = d->next;
        for (auto &e : fStock.s) if (e.len == d->len && e.have) { e.have--; e.keep = 0; fStock.bytes -= d->len; break; }
    } else return false;
    fGranted -= d->len;
    grantUnmake(d);
    return true;
}

unsigned NVRMLegacy::stock(char *b, unsigned cap)
{
    IOLockLock(fKLock);
    const int n = snprintf(b, cap, "taken %u missed %u made %u ready %llu KB of %llu MB waiting %u granted %llu MB", fTaken, fMissed, fMade,
                           fStock.bytes >> 10, fStock.most >> 20, fDeadCount, fGranted >> 20);
    IOLockUnlock(fKLock);
    return n < 0 ? 0 : (unsigned)n < cap ? (unsigned)n : cap - 1;
}

// One piece of the thread's work, with fKLock dropped while the RM is busy. False when there is nothing to do.
bool NVRMLegacy::keepOnceLocked(uint64_t now)
{
    // What is missing comes before what is to be freed, unless that piles up.
    NvU64 len = fDeadCount > kDeadMost ? 0 : nvrml_stock_make(&fStock);
    if (len && nvrml_vram_admit(len, fGranted, fBudget / 2) != len) len = 0;
    Grant *g = len ? nullptr : fDead;
    if (g) { fDead = g->next; fDeadCount--; }
    else if (len) {}
    else if (const NvU64 old = nvrml_stock_drop(&fStock, now, 300000)) {
        for (Grant **p = &fReady; *p; p = &(*p)->next) if ((*p)->len == old) { g = *p; *p = g->next; break; }
    }
    if (g) {
        const NvU64 freed = g->len;
        IOLockUnlock(fKLock);
        grantUnmake(g);
        IOLockLock(fKLock);
        fGranted -= freed;
        return true;
    }
    if (!len) return false;
    fGranted += len;
    IOLockUnlock(fKLock);
    NV_STATUS st = NV_OK;
    const char *why = "";
    g = grantMake(len, &st, &why);
    IOLockLock(fKLock);
    if (!g) { fGranted -= len; fStock.most = 0; LOG("accelerator memory: nothing is kept ready any more: %s (status 0x%x)", why, st); return false; }
    fMade++;
    if (nvrml_stock_made(&fStock, len)) { g->next = fReady; fReady = g; }
    else { g->next = fDead; fDead = g; fDeadCount++; }
    return true;
}

// Works only after 3 ms without a request: the RM does one thing at a time, and a program that waits goes first.
void NVRMLegacy::keeperThread(void *self, wait_result_t)
{
    NVRMLegacy *me = (NVRMLegacy *)self;
    IOLockLock(me->fKLock);
    while (!me->fKeeperStop) {
        const uint64_t now = nowMs();
        unsigned nap = 2;
        if (now >= me->fAsked + 3 || me->fDeadCount > kDeadMost) {
            nvrml_stock_quiet(&me->fStock);
            if (me->keepOnceLocked(now)) continue;
            nap = 60000;
        }
        uint64_t until = 0;
        clock_interval_to_deadline(nap, kMillisecondScale, &until);
        IOLockSleepDeadline(me->fKLock, &me->fKeeper, until, THREAD_UNINT);
    }
    me->fKeeper = false;
    IOLockWakeup(me->fKLock, &me->fKeeperStop, false);
    IOLockUnlock(me->fKLock);
    thread_terminate(current_thread());
}

IOReturn NVRMLegacy::vramAlloc(struct NVRMVramRequest *r)
{
    if (r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnUnsupported;
    r->phys = r->actualSize = r->mappedTotal = r->allocationCookie = 0;
    r->kva = r->handle = nullptr;
    Grant *g = nullptr;
    const char *why = "the RM is not ready";
    NV_STATUS st = NV_OK;
    IOLockLock(fKLock);
    if (kernelSideLocked()) {
        fAsked = nowMs();
        why = "the BAR1 budget is spent";
        NvU64 len = nvrml_vram_admit(r->size, 0, fBudget);
        if (len && fKeeper && nvrml_stock_len(len) <= fStock.most) len = nvrml_stock_len(len);
        if (const NvU64 ready = len && fKeeper ? nvrml_stock_take(&fStock, len, fAsked) : 0) {
            for (Grant **p = &fReady; *p; p = &(*p)->next) if ((*p)->len == ready) { g = *p; *p = g->next; fTaken++; break; }
        }
        // What waits to be freed or used counts as granted, so it goes first when the rest does not fit.
        if (!g) fMissed++;
        while (!g && len) {
            if (!nvrml_vram_admit(len, fGranted, fBudget)) { if (grantDropLocked()) continue; break; }
            fGranted += len;
            IOLockUnlock(fKLock);
            g = grantMake(len, &st, &why);
            IOLockLock(fKLock);
            if (g) break;
            fGranted -= len;
            if (!grantDropLocked()) break;
        }
        if (g) {
            g->next = fGrants; fGrants = g;
            r->handle = g; r->kva = g->kva; r->phys = g->phys; r->actualSize = g->len; r->mappedTotal = fGranted;
            // NVAccel tells "the plugin drew into this memory" by this number: 0 means nobody ever did, and
            // the display then shows the surface's empty system-memory copy (a black screen).
            static unsigned long long cookies;     // under fKLock
            r->allocationCookie = ++cookies;
        }
        IOLockWakeup(fKLock, &fKeeper, false);
    }
    IOLockUnlock(fKLock);
    if (g) return kIOReturnSuccess;
    static unsigned refused;
    if (refused++ < 8 || (refused & 255) == 0)
        LOG("accelerator memory: %llu bytes refused: %s (status 0x%x, #%u)", r->size, why, st, refused);
    return kIOReturnNoMemory;
}

IOReturn NVRMLegacy::vramFree(struct NVRMVramRequest *r)
{
    if (r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnUnsupported;
    IOLockLock(fKLock);
    Grant *g = grantLocked(r->handle);
    if (g) {
        for (Grant **p = &fGrants; *p; p = &(*p)->next) if (*p == g) { *p = g->next; break; }
        while (g->busy) IOLockSleep(fKLock, &g->busy, THREAD_UNINT);
        if (fKeeper) {
            g->next = fDead; fDead = g; fDeadCount++;
            IOLockWakeup(fKLock, &fKeeper, false);
        } else { fGranted -= g->len; grantUnmake(g); }
    }
    IOLockUnlock(fKLock);
    if (!g) return kIOReturnBadArgument;
    r->handle = r->kva = nullptr; r->phys = r->actualSize = 0;
    return kIOReturnSuccess;
}

IOReturn NVRMLegacy::gpuVa(const OSSymbol *fn, struct NVRMGpuVaRequest *g)
{
    if (g->version != NVRM_GPUVA_ABI_VERSION || g->kapiDevice != this) return kIOReturnBadArgument;
    NV_STATUS st = NV_ERR_INVALID_ARGUMENT;
    IOLockLock(fKLock);
    if (!kernelSideLocked()) st = NV_ERR_INVALID_STATE;
    else if (fn->isEqualTo(NVRM_GPUVA_FN_ALLOC)) {
        g->gpuva = 0; g->hVirt = 0;
        st = NV_OK;
        if (!fKSpace) {
            NV_VASPACE_ALLOCATION_PARAMETERS v = {};
            st = NvRmAlloc(fKClient, kKDevice, kKSpace, 0x90f1 /* FERMI_VASPACE_A */, &v);
            if (st == NV_OK) fKSpace = kKSpace;
        }
        if (st == NV_OK && !g->size) st = NV_ERR_INVALID_ARGUMENT;
        if (st == NV_OK) {
            NV_MEMORY_ALLOCATION_PARAMS m = {};
            m.owner = fKClient;
            m.type = NVOS32_TYPE_IMAGE;
            m.flags = NVOS32_ALLOC_FLAGS_VIRTUAL;
            m.size = g->size;
            m.hVASpace = fKSpace;
            if (g->align && !(g->align & (g->align - 1)) && g->align <= (1ull << 30)) {
                m.alignment = g->align;
                m.flags |= NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
            }
            const NvU32 h = nextObj();
            st = allocMem(fKClient, kKDevice, h, 0x50a0 /* NV50_MEMORY_VIRTUAL */, &m);
            if (st == NV_OK) { g->hVirt = h; g->gpuva = m.offset; }
        }
    } else if (fn->isEqualTo(NVRM_GPUVA_FN_MAP)) {
        Grant *mem = grantLocked(g->kapiMemory);
        if (mem && g->hVirt && g->size && g->size <= mem->len) {
            NvU64 at = 0;
            st = NvRmMapMemoryDma(fKClient, kKDevice, g->hVirt, mem->hMemory, 0, g->size,
                                  DRF_DEF(OS46, _FLAGS, _PAGE_KIND, _VIRTUAL) | DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _DISABLE), &at);
            if (st == NV_OK) { g->hMemory = mem->hMemory; g->gpuva = at; }
        }
    } else if (g->hVirt) {
        st = NV_OK;
        // Freed memory has already lost its mappings, so a failure here is not an error.
        if (g->hMemory) NvRmUnmapMemoryDma(fKClient, kKDevice, g->hVirt, g->hMemory, 0, g->gpuva);
        if (!(g->flags & NVRM_GPUVA_FLAG_UNMAP_ONLY)) st = NvRmFree(fKClient, kKDevice, g->hVirt);
    }
    IOLockUnlock(fKLock);
    g->status = (int)st;
    return st == NV_OK ? kIOReturnSuccess : kIOReturnIOError;
}

// The Metal plugin draws into a surface's memory through a duplicate in its own RM client. The 387 RM has no
// per-object share policy, so the permission is kept here and checked by NV_ESC_RM_DUP_OBJECT.
IOReturn NVRMLegacy::surfShare(struct NVRMSurfShareRm *r)
{
    if (r->version != NVRM_SS_RM_VERSION || r->op != NVRM_SS_RM_SHARE_KAPI) { r->status = NVRM_SS_BAD_VERSION; return kIOReturnSuccess; }
    if (r->kapiDevice != this || !r->target) { r->status = NVRM_SS_OFF; return kIOReturnSuccess; }
    IOLockLock(fKLock);
    Grant *g = grantLocked(r->kapiMemory);
    if (!g) r->status = NVRM_SS_NO_VRAM;
    else {
        bool have = false;
        for (NvU32 c : g->sharedWith) have |= c == r->target;
        if (!have) g->sharedWith[g->nextShare++ % 8] = r->target;
        r->hClient = fKClient; r->hObject = g->hMemory; r->status = 0;
    }
    IOLockUnlock(fKLock);
    return kIOReturnSuccess;
}

bool NVRMLegacy::sharedWith(NvU32 hSrcClient, NvU32 hSrcObject, NvU32 hClient)
{
    bool ok = false;
    IOLockLock(fKLock);
    if (fKClient && hSrcClient == fKClient && hClient)
        for (Grant *g = fGrants; g && !ok; g = g->next)
            if (g->hMemory == hSrcObject) for (NvU32 c : g->sharedWith) ok |= c == hClient;
    IOLockUnlock(fKLock);
    return ok;
}

static bool writePages(const unsigned long long *pages, NvU64 count, NvU64 off, const uint8_t *from, NvU64 len)
{
    while (len) {
        const NvU64 i = off / 4096, in = off % 4096;
        NvU64 bytes = nvrml_page_run(pages, count, i) * 4096 - in;
        if (bytes > len) bytes = len;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(pages[i] + in, bytes, kIODirectionInOut | kIOMemoryMapperNone, nullptr);
        const bool ok = md && md->writeBytes(0, from, bytes) == bytes;
        if (md) md->release();
        if (!ok) return false;
        off += bytes; from += bytes; len -= bytes;
    }
    return true;
}

// Copies a surface's video memory into its system pages, after the GPU is done with it (the caller waits). The copy
// engine brings it over in pieces while the CPU puts the pieces before them in place. Without one the CPU reads through
// BAR1, which is slow (uncached reads).
IOReturn NVRMLegacy::surfPageoff(struct NVRMSurfPageoff *p)
{
    if (p->version != NVRM_SS_RM_VERSION) { p->status = NVRM_SS_BAD_VERSION; return kIOReturnSuccess; }
    p->status = NVRM_SS_OFF; p->usec = 0;
    if (p->kapiDevice != this || !p->pages || !p->length || p->pageCount < (p->length + 4095) / 4096) return kIOReturnSuccess;
    uint64_t t0 = 0, t1 = 0; clock_get_uptime(&t0);
    IOLockLock(fKLock);
    Grant *g = grantLocked(p->kapiMemory);
    if (!g) p->status = NVRM_SS_NO_VRAM;
    else if (p->length > g->len) { p->status = NVRM_SS_TOO_SMALL; g = nullptr; }
    else g->busy++;                    // vramFree waits, so the copy needs no lock that allocations need
    IOLockUnlock(fKLock);
    if (g) {
        bool done = false;
        if (g->ceVa) {
            IOLockLock(fCeLock);
            bool ok = fCeUp;
            const NvU64 pieces = (p->length + kCePiece - 1) / kCePiece;
            const NvU32 base = fCeSeq;
            NvU64 sent = 0;
            for (NvU64 i = 0; ok && i < pieces; i++) {
                for (; sent < pieces && sent < i + kCePieces; sent++) {
                    const NvU64 o = sent * kCePiece, n = p->length - o;
                    ceSend(g->ceVa + o, fCeStageVa + sent % kCePieces * kCePiece, (NvU32)(n < kCePiece ? n : kCePiece));
                }
                const NvU64 o = i * kCePiece, n = p->length - o;
                ok = ceWait(base + (NvU32)i + 1)
                  && writePages(p->pages, p->pageCount, o, fCeStage + i % kCePieces * kCePiece, n < kCePiece ? n : kCePiece);
            }
            if (sent && fCeUp) ceWait(base + (NvU32)sent);      // nothing may still write to the staging memory
            IOLockUnlock(fCeLock);
            done = ok;
        }
        if (!done) done = writePages(p->pages, p->pageCount, 0, (const uint8_t *)g->kva, p->length);
        p->status = done ? 0 : NVRM_SS_OFF;
        IOLockLock(fKLock);
        if (!--g->busy) IOLockWakeup(fKLock, &g->busy, false);
        IOLockUnlock(fKLock);
    }
    clock_get_uptime(&t1);
    uint64_t ns = 0; absolutetime_to_nanoseconds(t1 - t0, &ns);
    p->usec = ns / 1000;
    return kIOReturnSuccess;
}

// The other way for a few pieces: what a program changed in a picture it had locked. At most NVSD_MAX_BYTES, which fits the
// staging memory at once.
IOReturn NVRMLegacy::surfPageon(struct NVRMSurfPageon *p)
{
    if (p->version != NVRM_SS_RM_VERSION) { p->status = NVRM_SS_BAD_VERSION; return kIOReturnSuccess; }
    p->status = NVRM_SS_OFF;
    if (p->kapiDevice != this || !p->from || !p->runs || p->runCount > NVSD_RUNS) return kIOReturnSuccess;
    NvU64 total = 0;
    for (NvU64 i = 0; i < p->runCount; i++) {
        if (!p->runs[i].len || (NvU64)p->runs[i].off + p->runs[i].len > p->length) return kIOReturnSuccess;
        total += p->runs[i].len;
    }
    if (total > (NvU64)kCePiece * kCePieces) return kIOReturnSuccess;
    IOLockLock(fKLock);
    Grant *g = grantLocked(p->kapiMemory);
    if (!g) p->status = NVRM_SS_NO_VRAM;
    else if (p->length > g->len) { p->status = NVRM_SS_TOO_SMALL; g = nullptr; }
    else g->busy++;
    IOLockUnlock(fKLock);
    if (!g) return kIOReturnSuccess;
    if (g->ceVa) {
        IOLockLock(fCeLock);
        bool ok = fCeUp;
        NvU32 last = fCeSeq, unseen = 0;
        NvU64 at = 0;
        for (NvU64 i = 0; ok && i < p->runCount; i++)
            for (NvU32 done = 0; ok && done < p->runs[i].len; ) {
                const NvU32 left = p->runs[i].len - done, n = left < kCePiece ? left : (NvU32)kCePiece, off = p->runs[i].off + done;
                if (unseen == kCePieces) { ok = ceWait(last); unseen = 0; if (!ok) break; }
                memcpy(fCeStage + at, p->from + off, n);
                last = ceSend(fCeStageVa + at, g->ceVa + off, n);
                at += n; done += n; unseen++;
            }
        if (unseen && fCeUp) ok = ceWait(last, 150) && ok;
        IOLockUnlock(fCeLock);
        if (ok) p->status = 0;
    }
    IOLockLock(fKLock);
    if (!--g->busy) IOLockWakeup(fKLock, &g->busy, false);
    IOLockUnlock(fKLock);
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------------------------------------------
// Connection

bool NVRMLegacyClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    fTask = owningTask; fType = type;
    fPid = proc_selfpid();
    fUid = kauth_getuid();
    fSystem = fUid < 500;
    fLock = IOLockAlloc();
    return fLock != nullptr;
}

bool NVRMLegacyClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) return false;
    if (!fOwner) fOwner = OSDynamicCast(NVRMLegacy, provider);
    if (!fOwner) return false;
    IOLockLock(fOwner->fLock);
    bool placed = false;
    unsigned used = 0, mine = 0;
    for (NVRMLegacyClient *s : fOwner->fT->fConns) if (s) { used++; if (s->fPid == fPid) mine++; }
    const bool overUser = !fSystem && (userShareFull(used, kConnSlots) || mine >= kConnsPerPid);
    if (!overUser)
        for (NVRMLegacyClient *&s : fOwner->fT->fConns) if (!s) { s = this; placed = true; break; }
    IOLockUnlock(fOwner->fLock);
    if (overUser) LOG("connection refused for pid %d: %u of %u in use, %u held by it (rest kept for system accounts)",
                      fPid, used, (unsigned)kConnSlots, mine);
    else if (!placed) LOG("connection table full");
    return placed;
}

void NVRMLegacyClient::releaseHostMem(NvU32 hClient, NvU32 hMemory)
{
    unsigned &top = fOwner->fT->hostTop;
    for (unsigned i = 0; i < top; i++) {
        HostMem &h = fOwner->fT->fHost[i];
        if (!h.md || h.hClient != hClient || (hMemory && h.hMemory != hMemory)) continue;
        h.md->complete(); h.md->release();
        h = HostMem{};
    }
    while (top && !fOwner->fT->fHost[top - 1].md) top--;
}

// Tears down CPU mappings of one memory object (or of every object of a client when hMemory is 0): every user
// mapping of the pages is redirected away and unmapped first, then the RM's kernel mapping is released.
void NVRMLegacyClient::releaseMaps(NvU32 hClient, NvU32 hMemory)
{
    unsigned &top = fOwner->fT->mapsTop;
    for (unsigned i = 0; i < top; i++) {
        MapRec &m = fOwner->fT->fMaps[i];
        if (!m.cookie || m.hClient != hClient || (hMemory && m.hMemory != hMemory)) continue;
        m.letGo();
        NvRmUnmapMemory(m.hClient, m.hDevice, m.hMemory, m.kva, 0);
        m = MapRec{};
    }
    while (top && !fOwner->fT->fMaps[top - 1].cookie) top--;
}

// Before the RM frees a client. It waits 4 seconds for every channel whose work does not finish (a semaphore nobody will
// release any more, a shader without an end), one after another and with its lock held, and the desktop stands still.
// What is not done after 0.2 seconds in all is reset, as for a decoder above; the free then finds nothing to wait for.
// fLock held.
void NVRMLegacyClient::unstick(NvU32 hClient)
{
    uint32_t i = 0;
    const NvrmlObj *dev = fObjs.next(i, hClient, NV01_DEVICE_0, 0xffff), *o;
    if (!dev) return;
    int naps = 0;
    for (i = 0; (o = fObjs.next(i, hClient, 0x6f, 0xff));) {
        NvU32 was = 0, now = 0;
        bool busy;
        while ((busy = fOwner->channelBusy(hClient, dev->h, o->h, &was)) && naps < 20) { naps++; IOSleep(10); }
        if (!busy) continue;
        struct { NvU32 engine, subdevice; } r = { o->engine, 0 };
        const NV_STATUS st = r.engine ? NvRmControl(hClient, o->h, NV906F_CTRL_CMD_RESET_CHANNEL, &r, sizeof r) : NV_ERR_NOT_SUPPORTED;
        fOwner->channelBusy(hClient, dev->h, o->h, &now);
        LOG("pid %d went away with unfinished work on channel %#x (%#x): engine %u reset -> %#x, now %#x", fPid, o->h, was, r.engine, st, now);
    }
}

// The card's own word on a channel (NV_PCCSR_CHANNEL, busy is bit 28), at once. The RM's own idle query takes 2 seconds to say no.
bool NVRMLegacy::channelBusy(NvU32 hClient, NvU32 hDevice, NvU32 hChannel, NvU32 *seen)
{
    if (!fRegs) fRegs = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    NvU32 id = ~0u;
    NV0080_CTRL_FIFO_GET_CHANNELLIST_PARAMS l = {};
    l.numChannels = 1; l.pChannelHandleList = NV_PTR_TO_NvP64(&hChannel); l.pChannelList = NV_PTR_TO_NvP64(&id);
    const NV_STATUS st = NvRmControl(hClient, hDevice, NV0080_CTRL_CMD_FIFO_GET_CHANNELLIST, &l, sizeof l);
    if (st != NV_OK || id >= 4096 || !fRegs || fRegs->getLength() < 0x810000) { *seen = ~0u; return false; }
    *seen = *(volatile NvU32 *)(fRegs->getVirtualAddress() + 0x800004 + id * 8);
    return *seen != ~0u && (*seen >> 28 & 1);
}

IOReturn NVRMLegacyClient::clientClose(void)
{
    if (OSCompareAndSwap(0, 1, &fClosed) && fOwner) {
        IOLockLock(fOwner->fLock);
        // Freeing an RM client frees every object under it; drop its CPU mappings first. Imported
        // pages are let go last: until the RM has freed them the GPU can still write to them.
        for (NvU32 &h : fClients) {
            if (!h) continue;
            // A decoder channel still here belongs to a program that was killed or crashed, perhaps in the middle of a picture.
            // Freed like that, H.264 left the engine and then the encoder unusable until a restart. The picture is given the
            // time to finish (2 s beside a program that keeps the bus busy) and the engine reset only when it does not: a reset
            // cuts short what others decode, and on a busy bus the RM may never come back from it.
            NvU32 ch;
            uint32_t at = 0;
            const NvrmlObj *dev = fObjs.next(at, h, NV01_DEVICE_0, 0xffff);
            const NvU32 hDev = dev ? dev->h : 0;
            for (NvU32 n = 0; (ch = fObjs.above(h, 0xb0, n)); n++) {
                NvU32 was = ~0u;
                bool busy = false;
                int naps = 0;
                while (hDev && (busy = fOwner->channelBusy(h, hDev, ch, &was)) && naps < 300) {
                    naps++;
                    IOLockUnlock(fOwner->fLock);       // nobody else waits for this picture; fClosed keeps this client ours
                    IOSleep(10);
                    IOLockLock(fOwner->fLock);
                }
                if (!busy && was != ~0u) {
                    LOG("pid %d went away with a decoder: idle after %d ms", fPid, naps * 10);
                    continue;
                }
                struct { NvU32 engine, subdevice; } r = { fOwner->decoder(), 0 };
                OSIncrementAtomic(&fOwner->fDecoderResets[0]);
                const NV_STATUS st = r.engine ? NvRmControl(h, ch, NV906F_CTRL_CMD_RESET_CHANNEL, &r, sizeof r) : NV_ERR_NOT_SUPPORTED;
                OSIncrementAtomic(&fOwner->fDecoderResets[1]);
                LOG("pid %d went away with a decoder: engine %u reset -> %#x", fPid, r.engine, st);
            }
            unstick(h);
            releaseMaps(h, 0);
            NvRmFree(h, h, h);
            releaseHostMem(h, 0);
            fObjs.drop(h, 0);
            h = 0;
        }
        for (NVRMLegacyClient *&s : fOwner->fT->fConns) if (s == this) s = nullptr;
        IOLockUnlock(fOwner->fLock);
    }
    terminate();
    return kIOReturnSuccess;
}

void NVRMLegacyClient::free(void)
{
    fObjs.clear();
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOUserClient::free();
}

IOReturn NVRMLegacyClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    static const IOExternalMethodDispatch tbl[] = {
        { sGo, 1, 0, 0, 0 },
        { sEsc, 1, kIOUCVariableStructureSize, 0, kIOUCVariableStructureSize },
        { sGetFd, 0, 0, 1, 0 },
        { sBindFd, 1, 0, 0, 0 },
        { sUnsupported, 0, 0, 0, 0 },
        { sUnsupported, 0, 0, 0, 0 },
        // 6 = wait for an RM event. Not offered yet: the userland driver then polls its fences.
        { sUnsupported, 2, 0, 1, 0 },
    };
    if (selector >= sizeof tbl / sizeof tbl[0]) return kIOReturnBadArgument;
    IOExternalMethodDispatch d = tbl[selector];
    return IOUserClient::externalMethod(selector, args, &d, this, reference);
}

IOReturn NVRMLegacyClient::sUnsupported(OSObject *, void *, IOExternalMethodArguments *) { return kIOReturnUnsupported; }
// The GPU is brought up by NVIDIA's own kexts; there is nothing to start by hand.
IOReturn NVRMLegacyClient::sGo(OSObject *, void *, IOExternalMethodArguments *) { return kIOReturnSuccess; }

IOReturn NVRMLegacyClient::sGetFd(OSObject *target, void *, IOExternalMethodArguments *args)
{
    NVRMLegacyClient *me = OSDynamicCast(NVRMLegacyClient, target);
    if (!me) return kIOReturnNotAttached;
    args->scalarOutput[0] = (uint64_t)(int64_t)me->fBound;
    return kIOReturnSuccess;
}

IOReturn NVRMLegacyClient::sBindFd(OSObject *target, void *, IOExternalMethodArguments *args)
{
    NVRMLegacyClient *me = OSDynamicCast(NVRMLegacyClient, target);
    if (!me) return kIOReturnNotAttached;
    const int64_t v = (int64_t)args->scalarInput[0];
    if (v > 0x7FFFFFFFLL || v < -0x80000000LL) return kIOReturnBadArgument;
    IOLockLock(me->fOwner->fLock);
    me->fBound = (int)v;
    IOLockUnlock(me->fOwner->fLock);
    return kIOReturnSuccess;
}

IOReturn NVRMLegacyClient::sEsc(OSObject *target, void *, IOExternalMethodArguments *args)
{
    NVRMLegacyClient *me = OSDynamicCast(NVRMLegacyClient, target);
    if (!me || !me->fOwner) return kIOReturnNotAttached;
    uint32_t cmd = (uint32_t)args->scalarInput[0];
    uint32_t size = args->structureInputDescriptor ? (uint32_t)args->structureInputDescriptor->getLength()
                                                   : args->structureInputSize;
    if (size == 0 || size > 4096) return kIOReturnBadArgument;
    void *buf = IOMallocZero(size);
    if (!buf) return kIOReturnNoMemory;
    if (args->structureInputDescriptor) {
        if (args->structureInputDescriptor->prepare() != kIOReturnSuccess) { IOFree(buf, size); return kIOReturnVMError; }
        args->structureInputDescriptor->readBytes(0, buf, size);
        args->structureInputDescriptor->complete();
    } else bcopy(args->structureInput, buf, size);
    IOReturn r = me->esc(cmd, buf, size);
    if (args->structureOutputDescriptor) {
        if (args->structureOutputDescriptor->prepare() == kIOReturnSuccess) {
            args->structureOutputDescriptor->writeBytes(0, buf, size);
            args->structureOutputDescriptor->complete();
        }
    } else if (args->structureOutput && args->structureOutputSize >= size) {
        bcopy(buf, args->structureOutput, size);
        args->structureOutputSize = size;
    }
    IOFree(buf, size);
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// Controls

// Pointer-free controls pass through, in the old RM's layout (nvrml_abi387.h lists them). Every other control is
// answered NV_ERR_NOT_SUPPORTED, which the userland driver treats as "feature absent".

// Largest parameter block a pass-through control may carry (the V2 list controls are the biggest, ~1 KB).
enum { kMaxCtrlParams = 4096 };
enum : NvU32 { kCtrlDecoderResets = 0x4e4d0001 };   // vendor/nvenc/src/channel.c has the same number

NV_STATUS NVRMLegacyClient::control(NVOS54_PARAMETERS *p, void *kparams)
{
    switch (p->cmd) {
    // The V2 list controls carry their lists inline; this RM only has the V1 forms, whose lists are pointers.
    // Rebuilt here with kernel buffers.
    case NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2: {
        if (p->paramsSize != sizeof(NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *)kparams;
        NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS v1 = {};
        v1.numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE;
        v1.classList = NV_PTR_TO_NvP64(v2->classList);
        NV_STATUS st = NvRmControl(p->hClient, p->hObject, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &v1, sizeof v1);
        v2->numClasses = st == NV_OK ? NV_MIN(v1.numClasses, (NvU32)NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) : 0;
        return st;
    }
    case NV0080_CTRL_CMD_GR_GET_INFO_V2: {
        if (p->paramsSize != sizeof(NV0080_CTRL_GR_GET_INFO_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV0080_CTRL_GR_GET_INFO_V2_PARAMS *)kparams;
        return fOwner->grInfo(v2->grInfoList, NV_MIN(v2->grInfoListSize, (NvU32)NV0080_CTRL_GR_INFO_MAX_SIZE));
    }
    case NV2080_CTRL_CMD_FB_GET_INFO_V2: {
        if (p->paramsSize != sizeof(NV2080_CTRL_FB_GET_INFO_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV2080_CTRL_FB_GET_INFO_V2_PARAMS *)kparams;
        NV2080_CTRL_FB_GET_INFO_PARAMS v1 = {};
        v1.fbInfoListSize = NV_MIN(v2->fbInfoListSize, (NvU32)NV2080_CTRL_FB_INFO_MAX_LIST_SIZE);
        v1.fbInfoList = NV_PTR_TO_NvP64(v2->fbInfoList);
        return NvRmControl(p->hClient, p->hObject, NV2080_CTRL_CMD_FB_GET_INFO, &v1, sizeof v1);
    }
    case NV2080_CTRL_CMD_GPU_GET_ENGINES_V2: {
        if (p->paramsSize != sizeof(NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS *)kparams;
        NV2080_CTRL_GPU_GET_ENGINES_PARAMS v1 = {};
        NV_STATUS st = NvRmControl(p->hClient, p->hObject, NV2080_CTRL_CMD_GPU_GET_ENGINES, &v1, sizeof v1);
        if (st == NV_OK && v1.engineCount > sizeof v2->engineList / sizeof v2->engineList[0]) st = NV_ERR_BUFFER_TOO_SMALL;
        v1.engineList = NV_PTR_TO_NvP64(v2->engineList);
        if (st == NV_OK) st = NvRmControl(p->hClient, p->hObject, NV2080_CTRL_CMD_GPU_GET_ENGINES, &v1, sizeof v1);
        v2->engineCount = st == NV_OK ? v1.engineCount : 0;
        return st;
    }
    // The one list control without an inline form: the caller's list is filled from a kernel buffer.
    case NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST: {
        if (p->paramsSize != sizeof(NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *u = (NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS *)kparams;
        const user_addr_t list = (user_addr_t)NvP64_VALUE(u->classList);
        NvU32 cls[64] = {};
        const NvU32 room = u->numClasses;
        NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS v1 = {};
        v1.engineType = u->engineType;
        NV_STATUS st = NvRmControl(p->hClient, p->hObject, p->cmd, &v1, sizeof v1);
        if (st != NV_OK) return st;
        if (v1.numClasses > sizeof cls / sizeof cls[0]) return NV_ERR_BUFFER_TOO_SMALL;
        if (list) {
            if (room < v1.numClasses) return NV_ERR_BUFFER_TOO_SMALL;
            v1.classList = NV_PTR_TO_NvP64(cls);
            if ((st = NvRmControl(p->hClient, p->hObject, p->cmd, &v1, sizeof v1)) != NV_OK) return st;
            if (copyout(cls, list, v1.numClasses * sizeof cls[0])) return NV_ERR_INVALID_ADDRESS;
        }
        u->numClasses = v1.numClasses;
        return NV_OK;
    }
    // CLK_GET_INFO, gone from the 610 headers: what each clock runs at. Read only; five words per clock
    // (flags, clock, actual kHz, target kHz, source).
    case 0x20801002: {
        struct ClkList { NvU32 flags, n; NvP64 list NV_ALIGN_BYTES(8); };
        if (p->paramsSize != sizeof(ClkList)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *u = (ClkList *)kparams;
        const user_addr_t list = (user_addr_t)NvP64_VALUE(u->list);
        NvU32 clk[32][5] = {};
        if (!list || !u->n || u->n > 32) return NV_ERR_INVALID_ARGUMENT;
        const size_t bytes = u->n * sizeof clk[0];
        if (copyin(list, clk, bytes)) return NV_ERR_INVALID_ADDRESS;
        ClkList k = { u->flags, u->n, NV_PTR_TO_NvP64(clk) };
        const NV_STATUS st = NvRmControl(p->hClient, p->hObject, p->cmd, &k, sizeof k);
        if (st == NV_OK && copyout(clk, list, bytes)) return NV_ERR_INVALID_ADDRESS;
        return st;
    }
    case NV906F_CTRL_CMD_RESET_CHANNEL: {
        // The way out for a video decoder that stopped in the middle of a picture. Without it the RM waits for the engine
        // when the channel is freed, holding its lock, and the desktop stands still. Only for a decoder's own channel.
        struct { NvU32 engine, subdevice; } r;   // this RM's block; the reason came later
        if (p->paramsSize != sizeof r) return NV_ERR_INVALID_PARAM_STRUCT;
        if (!fObjs.below(p->hClient, p->hObject, 0xb0)) return NV_ERR_INSUFFICIENT_PERMISSIONS;
        memcpy(&r, kparams, sizeof r);
        if (r.subdevice || !fOwner->decodes(r.engine)) return NV_ERR_INVALID_ARGUMENT;
        OSIncrementAtomic(&fOwner->fDecoderResets[0]);
        const NV_STATUS st = NvRmControl(p->hClient, p->hObject, p->cmd, &r, sizeof r);
        OSIncrementAtomic(&fOwner->fDecoderResets[1]);
        LOG("pid %d: decoder engine %u reset -> %#x", fPid, r.engine, st);
        return st;
    }
    case kCtrlDecoderResets:
        // Not the RM's: how many resets of the decoder engine have begun and finished. A picture of another program that a
        // reset cut short is reported complete, every block of it, so its owner compares this from before and after.
        if (p->paramsSize != 2 * sizeof(NvU32)) return NV_ERR_INVALID_PARAM_STRUCT;
        ((NvU32 *)kparams)[1] = (NvU32)OSAddAtomic(0, &fOwner->fDecoderResets[1]);   // first: one under way then shows as a difference
        ((NvU32 *)kparams)[0] = (NvU32)OSAddAtomic(0, &fOwner->fDecoderResets[0]);
        return NV_OK;
    case NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2: {
        if (p->paramsSize != sizeof(NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS *)kparams;
        NV0000_CTRL_GPU_GET_ID_INFO_PARAMS v1 = {};
        v1.gpuId = v2->gpuId;
        v1.szName = NvP64_NULL;
        NV_STATUS st = NvRmControl(p->hClient, p->hObject, NV0000_CTRL_CMD_GPU_GET_ID_INFO, &v1, sizeof v1);
        if (st == NV_OK) {
            v2->gpuFlags = v1.gpuFlags; v2->deviceInstance = v1.deviceInstance;
            v2->subDeviceInstance = v1.subDeviceInstance; v2->sliStatus = v1.sliStatus;
            v2->boardId = v1.boardId; v2->gpuInstance = v1.gpuInstance; v2->numaId = v1.numaId;
        }
        return st;
    }
    }
    const NvrmlCtrl *c = nvrml_ctrl_find(p->cmd);
    if (!c) return NV_ERR_NOT_SUPPORTED;
    if (p->paramsSize != c->now) return NV_ERR_INVALID_PARAM_STRUCT;
    if (!nvrml_ctrl_to_old(c, (uint8_t *)kparams)) return NV_ERR_NOT_SUPPORTED;
    NV_STATUS st = NvRmControl(p->hClient, p->hObject, p->cmd, kparams, c->old);
    nvrml_ctrl_from_old(c, (uint8_t *)kparams);
    return st;
}

// ---------------------------------------------------------------------------------------------------------------
// Object allocation

// Classes a connection may allocate, with the largest parameter block it may pass (sizes from the 610 headers; this
// RM reads the leading fields, which keep their order across versions - checked for the channel block against
// NVIDIA's own GeForceWeb.kext). 0 = no parameters.
static int allocParamsSize(NvU32 cls)
{
    switch (cls) {
    case 0x0080: return 56;    // NV01_DEVICE_0
    case 0x2080: return 4;     // NV20_SUBDEVICE_0
    case 0x90f1: return 56;    // FERMI_VASPACE_A
    case 0x0002: return 32;    // NV01_CONTEXT_DMA
    case 0xa06c: return 20;    // KEPLER_CHANNEL_GROUP_A
    case 0xa06f: case 0xa16f: case 0xb06f: case 0xc06f: return 376;   // Kepler / Maxwell / Pascal GPFIFO channels
    case 0x0070: return 24;    // NV01_MEMORY_VIRTUAL: the device's whole GPU address space (NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS)
    case 0x0040: case 0x003e: case 0x50a0: return 128;  // local / system / virtual memory (NV_MEMORY_ALLOCATION_PARAMS)
    case 0xa0b5: case 0xb0b5: case 0xc0b5: case 0xc1b5: return 8;     // copy engines
    case 0xa0b7: case 0xc0b7: case 0xd0b7: case 0xc1b7: case 0xc2b7: return 12;   // video encoders (NV_NVENC_ALLOCATION_PARAMETERS)
    case 0xc1b0: case 0xc2b0: return 12;   // video decoders, Pascal (NV_NVDEC_ALLOCATION_PARAMETERS; this RM wants its size word to say 8)
    // engine objects with no parameters: 2D, M2MF, 3D and compute for Kepler..Pascal
    case 0x902d: case 0xa040: case 0xa140:
    case 0xa097: case 0xa197: case 0xb097: case 0xb197: case 0xc097: case 0xc197:
    case 0xa0c0: case 0xa1c0: case 0xb0c0: case 0xb1c0: case 0xc0c0: case 0xc1c0:
        return 0;
    }
    return -1;
}

NV_STATUS NVRMLegacyClient::alloc(NVOS21_PARAMETERS *p)
{
    if (p->hClass == NV01_ROOT_CLIENT || p->hClass == NV01_ROOT || p->hClass == NV01_ROOT_NON_PRIV) {
        NvU32 h = 0;
        NV_STATUS st = NvRmAllocRoot(&h);
        if (st != NV_OK) return st;
        if (!h) return NV_ERR_INVALID_CLIENT;   // 0 marks a free slot in fClients
        if (!addClient(h)) { NvRmFree(h, h, h); return NV_ERR_INSUFFICIENT_RESOURCES; }
        p->hObjectNew = h;
        return NV_OK;
    }
    if (!ownsClient(p->hRoot)) return NV_ERR_INVALID_CLIENT;
    int sz = allocParamsSize(p->hClass);
    if (sz < 0) return NV_ERR_NOT_SUPPORTED;
    // A channel of this kernel-API client may be privileged in the RM (nvrml_policy.h): accounts other than root and
    // the window server are refused unless nvrmlchan is set. A channel always needs its parameter block.
    const bool channel = nvrml_is_channel_class(p->hClass);
    if (channel) {
        uint32_t probe = 0;
        if (!nvrml_channel_admit(fUid, gChanValve, &probe)) {
            LOG("channel refused for pid %d uid %u (boot-arg nvrmlchan not set)", fPid, fUid);
            return NV_ERR_INSUFFICIENT_PERMISSIONS;
        }
        if (NvP64_VALUE(p->pAllocParms) == NULL) return NV_ERR_INVALID_ARGUMENT;
    }
    // Room is checked before the RM call and the record is written only after it succeeds, so a failed or
    // duplicate allocation never touches the table.
    if (!fObjs.room()) return NV_ERR_INSUFFICIENT_RESOURCES;
    const NvU32 hNew = p->hObjectNew ? p->hObjectNew : newHandle(p->hRoot);
    if (!hNew) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (sz == 0 || NvP64_VALUE(p->pAllocParms) == NULL) {
        NV_STATUS st0 = NvRmAlloc(p->hRoot, p->hObjectParent, hNew, p->hClass, NULL);
        if (st0 == NV_OK) { p->hObjectNew = hNew; fObjs.add(p->hRoot, hNew, p->hObjectParent, p->hClass); }
        return st0;
    }
    void *k = IOMallocZero(sz);
    if (!k) return NV_ERR_NO_MEMORY;
    if (copyin((user_addr_t)NvP64_VALUE(p->pAllocParms), k, sz)) { IOFree(k, sz); return NV_ERR_INVALID_ARGUMENT; }
    // Fields that are addresses or kernel-only in these blocks are cleared, so nothing user-chosen is used as one.
    if (sz == 376) {   // channel: the memory descriptors after the handles are physical placements for kernel use
        NV_CHANNEL_ALLOC_PARAMS *c = (NV_CHANNEL_ALLOC_PARAMS *)k;
        bzero(&c->instanceMem, sizeof c->instanceMem); bzero(&c->userdMem, sizeof c->userdMem);
        bzero(&c->ramfcMem, sizeof c->ramfcMem); bzero(&c->mthdbufMem, sizeof c->mthdbufMem);
        bzero(&c->errorNotifierMem, sizeof c->errorNotifierMem);
        bzero(&c->eccErrorNotifierMem, sizeof c->eccErrorNotifierMem);
        c->internalFlags = 0;
        NvU32 fl = c->flags;
        if (!nvrml_channel_admit(fUid, gChanValve, &fl)) { IOFree(k, sz); return NV_ERR_INSUFFICIENT_PERMISSIONS; }
        c->flags = fl;
    } else if (sz == 128) {
        NV_MEMORY_ALLOCATION_PARAMS *m = (NV_MEMORY_ALLOCATION_PARAMS *)k;
        m->address = NvP64_NULL;
    }
    NV_STATUS st;
    if (p->hClass == 0x003e) {   // system memory: see nvrml_sysmem_flags
        NV_MEMORY_ALLOCATION_PARAMS *m = (NV_MEMORY_ALLOCATION_PARAMS *)k;
        if (!m->size || m->size > (1ULL << 40)) { IOFree(k, sz); return NV_ERR_INVALID_ARGUMENT; }
        m->size = (m->size + PAGE_MASK) & ~(NvU64)PAGE_MASK;
        void *kva = nullptr;
        NvU64 limit = m->size - 1;
        st = NvRmAllocMemory64(p->hRoot, p->hObjectParent, hNew, p->hClass, nvrml_sysmem_flags(m->attr, m->attr2),
                               &kva, &limit);
        m->limit = limit;
    } else if (p->hClass == 0x0002) {   // context DMA: NvRmAlloc refuses the device as its parent, this call finds its own
        const NV_CONTEXT_DMA_ALLOCATION_PARAMS *m = (const NV_CONTEXT_DMA_ALLOCATION_PARAMS *)k;
        st = NvRmAllocContextDma2(p->hRoot, hNew, p->hClass, m->flags, m->hMemory, m->offset, m->limit);
    } else if (p->hClass == 0x0070) {   // flags as GeForceWeb passes them; the RM returns the space's limit
        struct { NvU64 offset, limit; NvU32 hVASpace, pad; } *m = (decltype(m))k;
        void *kva = nullptr;
        NvU64 limit = 0;
        st = m->offset || m->hVASpace ? NV_ERR_INVALID_ARGUMENT
           : NvRmAllocMemory64(p->hRoot, p->hObjectParent, hNew, p->hClass, 0x11010, &kva, &limit);
        m->limit = limit;
    } else if (sz == 128) st = allocMem(p->hRoot, p->hObjectParent, hNew, p->hClass, (NV_MEMORY_ALLOCATION_PARAMS *)k);
    else st = NvRmAlloc(p->hRoot, p->hObjectParent, hNew, p->hClass, k);
    if (st == NV_OK) { p->hObjectNew = hNew; fObjs.add(p->hRoot, hNew, p->hObjectParent, p->hClass); copyout(k, (user_addr_t)NvP64_VALUE(p->pAllocParms), sz); }
    IOFree(k, sz);
    return st;
}

// NVOS02: only host-memory import (OS descriptor) is offered. From a kernel client the RM takes the IOMemoryDescriptor
// itself, not an address: it asks it for its length and its physical pages (an address there is a panic). It keeps no
// reference, so the wired descriptor stays in fHost until the RM object is freed.
NV_STATUS NVRMLegacyClient::allocMemory(nv_ioctl_nvos02_parameters_with_fd *w)
{
    NVOS02_PARAMETERS *p = &w->params;
    // The import comes through the device node, the RM client was made through the control node: two connections of one
    // process. The other connection cannot go away here: clientClose takes the lock this call holds.
    NVRMLegacyClient *holder = ownsClient(p->hRoot) ? this : nullptr;
    for (NVRMLegacyClient *c : fOwner->fT->fConns) if (!holder && c && c->fTask == fTask && c->ownsClient(p->hRoot)) holder = c;
    if (!holder) return NV_ERR_INVALID_CLIENT;
    if (p->hClass != NV01_MEMORY_SYSTEM_OS_DESCRIPTOR) return NV_ERR_NOT_SUPPORTED;
    user_addr_t ua = (user_addr_t)NvP64_VALUE(p->pMemory);
    NvU64 len = p->limit + 1;
    if (!ua || !len || len > (1ULL << 32) || (ua & PAGE_MASK) || (len & PAGE_MASK)) return NV_ERR_INVALID_ARGUMENT;
    if (p->flags & 0x80000) return NV_ERR_NOT_SUPPORTED;   // the RM would map the pages into the kernel as well; never asked for
    HostMem *slot = nullptr;
    unsigned usedHost = 0;
    unsigned &hostTop = fOwner->fT->hostTop;
    for (unsigned i = 0; i < hostTop; i++) { HostMem &h = fOwner->fT->fHost[i]; if (h.md) usedHost++; else if (!slot) slot = &h; }
    if (!slot && hostTop < kMaxHostMem) slot = &fOwner->fT->fHost[hostTop];
    if (!fSystem && userShareFull(usedHost, kMaxHostMem)) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (!slot || !holder->fObjs.room()) return NV_ERR_INSUFFICIENT_RESOURCES;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(ua, len, kIODirectionInOut, fTask);
    if (!md) return NV_ERR_NO_MEMORY;
    if (md->prepare() != kIOReturnSuccess) { md->release(); return NV_ERR_INVALID_ADDRESS; }
    void *object = md;
    NvU64 limit = p->limit;
    NV_STATUS st = NvRmAllocMemory64(p->hRoot, p->hObjectParent, p->hObjectNew, p->hClass, p->flags, &object, &limit);
    if (st != NV_OK) { md->complete(); md->release(); return st; }
    if (slot == &fOwner->fT->fHost[hostTop]) hostTop++;
    *slot = HostMem{ p->hRoot, p->hObjectNew, md };
    holder->fObjs.add(p->hRoot, p->hObjectNew, p->hObjectParent, p->hClass);
    return NV_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// CPU mappings

static NvU32 cachingOf(NvU32 flags)
{
    switch (DRF_VAL(OS33, _FLAGS, _CACHING_TYPE, flags)) {
    case NVOS33_FLAGS_CACHING_TYPE_UNCACHED: return kIOMapInhibitCache;
    case NVOS33_FLAGS_CACHING_TYPE_WRITECOMBINED: return kIOMapWriteCombineCache;
    default: return kIOMapDefaultCache;
    }
}

// NvRmMapMemory maps the object into the kernel; its physical pages are mapped again into the caller's task here.
// The user receives that task address; the mapping is owned by its MapRec and torn down in releaseMaps.
NV_STATUS NVRMLegacyClient::mapMemory(nv_ioctl_nvos33_parameters_with_fd *w)
{
    NVOS33_PARAMETERS *p = &w->params;
    if (!ownsClient(p->hClient)) return NV_ERR_INVALID_CLIENT;
    if (!p->length || p->length > (1ULL << 32)) return NV_ERR_INVALID_ARGUMENT;
    MapRec *slot = nullptr;
    unsigned usedMaps = 0;
    unsigned &mapsTop = fOwner->fT->mapsTop;
    for (unsigned i = 0; i < mapsTop; i++) { MapRec &m = fOwner->fT->fMaps[i]; if (m.cookie) usedMaps++; else if (!slot) slot = &m; }
    if (!slot && mapsTop < kMaxMaps) slot = &fOwner->fT->fMaps[mapsTop];
    if (!fSystem && userShareFull(usedMaps, kMaxMaps)) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (!slot) return NV_ERR_INSUFFICIENT_RESOURCES;
    void *kva = nullptr;
    NV_STATUS st = NvRmMapMemory(p->hClient, p->hDevice, p->hMemory, p->offset, p->length, &kva, p->flags);
    if (st != NV_OK) return st;
    const uintptr_t base = (uintptr_t)kva & ~(uintptr_t)PAGE_MASK;
    const NvU64 off = (uintptr_t)kva & PAGE_MASK, len = round_page(p->length + off);
    // System memory is scattered: a megabyte can be 256 pieces. Counted first, so the list always fits.
    IOAddressRange *r = nullptr;
    UInt32 n = 0, room = 0;
    for (int pass = 0; pass < 2; pass++) {
        NvU64 next = 0;
        n = 0;
        for (NvU64 o = 0; o < len; o += PAGE_SIZE) {
            const ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)(base + o));
            if (!pn) { n = 0; break; }
            const NvU64 pa = ptoa_64(pn);
            if (!n || pa != next) {
                if (r && n == room) { n = 0; break; }
                if (r) r[n] = IOAddressRange{ pa, 0 };
                n++;
            }
            if (r) r[n - 1].length += PAGE_SIZE;
            next = pa + PAGE_SIZE;
        }
        if (!n || r) break;
        room = n;
        r = (IOAddressRange *)IOMallocZero(room * sizeof *r);
        if (!r) { n = 0; break; }
    }
    // IOKit walks the whole list again for every page it maps, so 32 MB in 2000 pieces took 0.2 s with every other app
    // waiting for fLock. Cached memory in many pieces is mapped from the kernel's own mapping of it instead, which
    // shares the pages in one step.
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *umap = nullptr;
    bool wired = false;
    if (n > 16 && cachingOf(p->flags) == kIOMapDefaultCache) {
        md = IOMemoryDescriptor::withAddressRange(base, len, kIODirectionInOut, kernel_task);
        wired = md && md->prepare() == kIOReturnSuccess;
        umap = wired ? md->createMappingInTask(fTask, 0, kIOMapAnywhere) : nullptr;
        if (!umap && md) { if (wired) md->complete(); md->release(); md = nullptr; wired = false; }
    }
    if (n && !md) {
        md = IOMemoryDescriptor::withAddressRanges(r, n, kIODirectionInOut | kIOMemoryMapperNone, nullptr);   // copies the list
        umap = md ? md->createMappingInTask(fTask, 0, kIOMapAnywhere | cachingOf(p->flags)) : nullptr;
    }
    if (r) IOFree(r, room * sizeof *r);
    if (!umap) {
        if (md) md->release();
        NvRmUnmapMemory(p->hClient, p->hDevice, p->hMemory, kva, 0);
        return n ? NV_ERR_NO_MEMORY : NV_ERR_INVALID_ADDRESS;
    }
    const NvU64 uva = umap->getVirtualAddress() + off;
    if (slot == &fOwner->fT->fMaps[mapsTop]) mapsTop++;
    *slot = MapRec{ uva, p->hClient, p->hDevice, p->hMemory, kva, p->length, md, umap, wired };
    p->pLinearAddress = (NvP64)uva;
    return NV_OK;
}

NV_STATUS NVRMLegacyClient::unmapMemory(NVOS34_PARAMETERS *p)
{
    if (!ownsClient(p->hClient)) return NV_ERR_INVALID_CLIENT;
    for (unsigned i = 0; i < fOwner->fT->mapsTop; i++) {
        MapRec &m = fOwner->fT->fMaps[i];
        if (!m.cookie || m.cookie != (NvU64)p->pLinearAddress || m.hClient != p->hClient) continue;
        m.letGo();
        NV_STATUS st = NvRmUnmapMemory(m.hClient, m.hDevice, m.hMemory, m.kva, p->flags);
        m = MapRec{};
        return st;
    }
    return NV_ERR_INVALID_ARGUMENT;
}

// Mappings are made in mapMemory; nothing is handed out through IOConnectMapMemory.
IOReturn NVRMLegacyClient::clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }

// ---------------------------------------------------------------------------------------------------------------
// Escape dispatch

// NVAccel, retained for the caller. The window server marks every surface it draws, so the search through the registry is
// made once, not for each mark; an accelerator that is going away is looked for again.
const OSSymbol *NVRMLegacyClient::gSurfFn;
IOService *NVRMLegacyClient::copyAccel()
{
    static IOLock *volatile lock;
    static IOService *kept;
    if (!lock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&lock)) IOLockFree(l);
        if (!lock) return nullptr;
    }
    IOLockLock(lock);
    if (kept && kept->isInactive()) { kept->release(); kept = nullptr; }
    if (!kept) if (OSDictionary *m = IOService::serviceMatching("NVAccel")) { kept = IOService::copyMatchingService(m); m->release(); }
    if (!gSurfFn) gSurfFn = OSSymbol::withCStringNoCopy(NVACCEL_SS_FN);
    IOService *accel = gSurfFn ? kept : nullptr;
    if (accel) accel->retain();
    IOLockUnlock(lock);
    return accel;
}

// A surface's video memory for the caller's RM client, or the mark that it was just drawn into: NVAccel answers both.
// Without fLock: NVAccel takes the accelerator family's lock, and its holders call back into this kext.
IOReturn NVRMLegacyClient::surface(uint32_t cmd, struct NVRMSurfShareEsc *p)
{
    p->status = NVRM_SS_OFF;
    if (cmd == NVRM_ESC_SURF_VRAM) {   // the grant goes to a client this connection made itself, never to another's
        IOLockLock(fOwner->fLock);
        const bool own = ownsClient(p->hClient);
        IOLockUnlock(fOwner->fLock);
        if (!own) { p->hSrcClient = p->hSrcMemory = 0; return kIOReturnSuccess; }
    } else if (!(p->plane & NVRM_SS_PLANE_GPU_MARK)) {
        // "newest in video memory" makes every CPU reader and the display wait for surfPageoff. Without the copy engine
        // that is slower than the plugin's own copy, so the mark is refused then.
        if (!fOwner->fCeUp) return kIOReturnSuccess;
    }
    if (IOService *accel = copyAccel()) {
        accel->callPlatformFunction(gSurfFn, false, p, (void *)fTask, (void *)(uintptr_t)cmd, nullptr);
        accel->release();
    }
    return kIOReturnSuccess;
}

IOReturn NVRMLegacyClient::esc(uint32_t cmd, void *data, uint32_t size)
{
    if (cmd == NVRM_ESC_SURF_VRAM || cmd == NVRM_ESC_SURF_DIRTY)
        return size == sizeof(struct NVRMSurfShareEsc) ? surface(cmd, (struct NVRMSurfShareEsc *)data) : kIOReturnBadArgument;
    uint64_t t0 = 0, t1 = 0;
    clock_get_uptime(&t0);
    IOLockLock(fOwner->fLock);
    clock_get_uptime(&t1);
    countCall(1 /* the wait for the others */, t0);
    const NvU32 kind = cmd == NV_ESC_RM_ALLOC && size == sizeof(NVOS21_PARAMETERS) ? ((NVOS21_PARAMETERS *)data)->hClass : cmd;
    IOReturn r = kIOReturnSuccess;
    switch (cmd) {
    case NV_ESC_CHECK_VERSION_STR: {
        // The userland driver was built against a newer RM; this bridge is the compatibility layer, so it agrees.
        if (size < sizeof(nv_ioctl_rm_api_version_t)) { r = kIOReturnBadArgument; break; }
        ((nv_ioctl_rm_api_version_t *)data)->reply = NV_RM_API_VERSION_REPLY_RECOGNIZED;
        break;
    }
    case NV_ESC_CARD_INFO: {
        if (size < sizeof(nv_ioctl_card_info_t)) { r = kIOReturnBadArgument; break; }
        bzero(data, size);
        nv_ioctl_card_info_t *ci = (nv_ioctl_card_info_t *)data;
        IOPCIDevice *d = fOwner->fPci;
        ci->valid = NV_TRUE;
        ci->pci_info.domain = 0; ci->pci_info.bus = d->getBusNumber();
        ci->pci_info.slot = d->getDeviceNumber(); ci->pci_info.function = d->getFunctionNumber();
        ci->pci_info.vendor_id = d->configRead16(kIOPCIConfigVendorID);
        ci->pci_info.device_id = d->configRead16(kIOPCIConfigDeviceID);
        // The RM's own id; it may have attached the GPU after start gave up waiting. Without one, the id it would use.
        if (!fOwner->fGpuId) fOwner->askRm(false);
        ci->gpu_id = fOwner->fGpuId ? fOwner->fGpuId : (NvU32)((ci->pci_info.bus << 8) | ci->pci_info.slot);
        break;
    }
    case NV_ESC_REGISTER_FD:
        break;
    case NV_ESC_ALLOC_OS_EVENT:
    case NV_ESC_FREE_OS_EVENT:
        r = kIOReturnUnsupported;
        break;
    case NV_ESC_RM_ALLOC: {
        if (size != sizeof(NVOS21_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS21_PARAMETERS *p = (NVOS21_PARAMETERS *)data;
        p->status = alloc(p);
        break;
    }
    case NV_ESC_RM_ALLOC_MEMORY: {
        if (size != sizeof(nv_ioctl_nvos02_parameters_with_fd)) { r = kIOReturnBadArgument; break; }
        auto *p = (nv_ioctl_nvos02_parameters_with_fd *)data;
        p->params.status = allocMemory(p);
        break;
    }
    case NV_ESC_RM_FREE: {
        if (size != sizeof(NVOS00_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS00_PARAMETERS *p = (NVOS00_PARAMETERS *)data;
        if (!ownsClient(p->hRoot)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        // Every user mapping that the free can destroy goes first; imported pages go after it, and only if it succeeded,
        // because until then the GPU can still reach them. Memory objects live under a
        // device or subdevice, so freeing the client or one of those tears down all of the client's mappings;
        // freeing anything else tears down the mappings of that object only. Done before the free, and kept done
        // if the free then fails: losing a mapping is safe, a mapping that outlives its pages is not.
        const bool wide = p->hObjectOld == p->hRoot || !isLeaf(p->hRoot, p->hObjectOld);
        if (p->hObjectOld == p->hRoot) unstick(p->hRoot);
        releaseMaps(p->hRoot, wide ? 0 : p->hObjectOld);
        p->status = NvRmFree(p->hRoot, p->hObjectParent, p->hObjectOld);
        if (p->status == NV_OK) {
            // Only the client's or device's own free takes every import with it; a subdevice's does not.
            const NvrmlObj *o = fObjs.find(p->hRoot, p->hObjectOld);
            const bool all = p->hObjectOld == p->hRoot || (o && o->cls == 0x0080);
            releaseHostMem(p->hRoot, all ? 0 : p->hObjectOld);
            if (p->hObjectOld == p->hRoot) { fObjs.drop(p->hRoot, 0); dropClient(p->hRoot); }
            else fObjs.drop(p->hRoot, p->hObjectOld);
        }
        break;
    }
    case NV_ESC_RM_CONTROL: {
        if (size != sizeof(NVOS54_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS54_PARAMETERS *p = (NVOS54_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        if (!p->paramsSize || p->paramsSize > kMaxCtrlParams || !NvP64_VALUE(p->params)) {
            p->status = NV_ERR_INVALID_ARGUMENT; break; }
        // Always a full, zeroed kMaxCtrlParams buffer: the RM writes its own struct size, which is never larger, so a
        // short paramsSize from the caller cannot make it write past the allocation.
        void *k = IOMallocZero(kMaxCtrlParams);
        if (!k) { p->status = NV_ERR_NO_MEMORY; break; }
        user_addr_t up = (user_addr_t)NvP64_VALUE(p->params);
        if (copyin(up, k, p->paramsSize)) { IOFree(k, kMaxCtrlParams); p->status = NV_ERR_INVALID_ARGUMENT; break; }
        p->status = control(p, k);
        if (p->status == NV_OK && p->cmd == NVA06F_CTRL_CMD_BIND)   // for unstick
            if (NvrmlObj *o = fObjs.find(p->hClient, p->hObject)) o->engine = ((NVA06F_CTRL_BIND_PARAMS *)k)->engineType;
        copyout(k, up, p->paramsSize);
        IOFree(k, kMaxCtrlParams);
        break;
    }
    case NV_ESC_RM_MAP_MEMORY: {
        if (size != sizeof(nv_ioctl_nvos33_parameters_with_fd)) { r = kIOReturnBadArgument; break; }
        auto *p = (nv_ioctl_nvos33_parameters_with_fd *)data;
        p->params.status = mapMemory(p);
        break;
    }
    case NV_ESC_RM_UNMAP_MEMORY: {
        if (size != sizeof(NVOS34_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS34_PARAMETERS *p = (NVOS34_PARAMETERS *)data;
        p->status = unmapMemory(p);
        break;
    }
    case NV_ESC_RM_MAP_MEMORY_DMA: {
        if (size != sizeof(NVOS46_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS46_PARAMETERS *p = (NVOS46_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        NvU64 dmaOffset = p->dmaOffset;
        p->status = NvRmMapMemoryDma(p->hClient, p->hDevice, p->hDma, p->hMemory, p->offset, p->length, p->flags,
                                     &dmaOffset);
        p->dmaOffset = dmaOffset;
        break;
    }
    case NV_ESC_RM_UNMAP_MEMORY_DMA: {
        if (size != sizeof(NVOS47_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS47_PARAMETERS *p = (NVOS47_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        p->status = NvRmUnmapMemoryDma(p->hClient, p->hDevice, p->hDma, p->hMemory, p->flags, p->dmaOffset);
        break;
    }
    case NV_ESC_RM_DUP_OBJECT: {
        if (size != sizeof(NVOS55_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS55_PARAMETERS *p = (NVOS55_PARAMETERS *)data;
        const bool granted = fOwner->sharedWith(p->hClientSrc, p->hObjectSrc, p->hClient);   // a surface's memory
        if (!ownsClient(p->hClient) || (!granted && !ownsClient(p->hClientSrc))) { p->status = NV_ERR_INVALID_CLIENT; break; }
        if (!fObjs.room()) { p->status = NV_ERR_INSUFFICIENT_RESOURCES; break; }
        if (!p->hObject && !(p->hObject = newHandle(p->hClient))) { p->status = NV_ERR_INSUFFICIENT_RESOURCES; break; }
        p->status = NvRmDupObject(p->hClient, p->hParent, p->hObject, p->hClientSrc, p->hObjectSrc, p->flags);
        // A duplicate carries its source's class; an unknown source is recorded as a device so its free stays wide.
        if (p->status == NV_OK) {
            NvU32 cls = granted ? 0x0040 : 0x0080;
            if (const NvrmlObj *o = fObjs.find(p->hClientSrc, p->hObjectSrc)) cls = o->cls;
            fObjs.add(p->hClient, p->hObject, p->hParent, cls);
        }
        break;
    }
    default:
        r = kIOReturnUnsupported;
    }
    IOLockUnlock(fOwner->fLock);
    if (kind) countCall(kind, t1);
    return r;
}
