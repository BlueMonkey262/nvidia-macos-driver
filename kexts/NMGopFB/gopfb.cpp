// NMGopFB: panel provider for laptops whose built-in screen is wired to an integrated AMD GPU macOS has no driver for
// (Rembrandt, Phoenix, Hawk Point, Strix and the like), so that the NVIDIA card can draw the desktop and show it there.
//
// It writes nothing to the display engine, except the mode registers of a virtual machine's display (setMode). The firmware (GOP) lit the panel and left the GPU scanning out a plain 32-bit
// framebuffer; this driver publishes that framebuffer as head 4 of the NVIDIA accelerator (the same slot NMIntelFB uses),
// maps it write-combined, and NVAccel copies each composited frame into it (nm_hybrid.h: only the pixels that changed).
// If anything about the framebuffer is not what it expects, start() fails with the reason logged and the firmware
// framebuffer keeps the device exactly as before.
//
// Level 1 (copy) only. Import (level 2) needs the display engine's translation table, which this driver does not touch;
// the accelerator is told so and copies.
//
// The idea, and the way the firmware framebuffer is found, checked against the GPU's BAR and mapped write-combined, come
// from PrimeBridge (https://github.com/myvoow/PrimeBridge, BootFramebuffer.cpp), MIT License, Copyright (c) 2026 myvoow.
// Permission is hereby granted, free of charge, to any person obtaining a copy of that software and associated
// documentation files, to deal in it without restriction, subject to the following condition: the above copyright
// notice and this permission notice shall be included in all copies or substantial portions of the Software. THE SOFTWARE
// IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND; the full MIT text is in NOTICE.
//
// One switch, default off: boot-arg nmhybrid=1 (nm_hybrid.h). With it absent, 0 or any other value this driver does not
// start, so a machine without the switch behaves exactly as before. -nmgopfboff turns it off even with the switch on.

#include <IOKit/IOLib.h>
// IOPCIDevice (with its setBusMasterEnable) is marked deprecated in favour of PCIDriverKit, which runs in user space and
// cannot replace a kernel extension's PCI access; that deprecation is ignored from here on in this kext's sources.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <libkern/version.h>
#include <sys/sysctl.h>
#include "nvrm_vram_abi.h"
#include "nm_hybrid.h"
#include "nm_hybrid_abi.h"
#include "nm_gopfb.h"
#include "nm_cursor.h"

#include <architecture/i386/pio.h>
#define GFBLOG(fmt, ...) IOLog("NMGopFB: " fmt "\n", ##__VA_ARGS__)

// 1: a virtual machine's screen goes to sleep the way IOGraphicsFamily does it, which tells WindowServer. With 0 the change
// is only acknowledged: the screen is off and WindowServer goes on drawing for it (a locked desktop's video wallpaper too).
static int gScreenSleep = 1;
SYSCTL_INT(_debug, OID_AUTO, nmgop_screen_sleep, CTLFLAG_RW | CTLFLAG_LOCKED, &gScreenSleep, 0, "screen sleep reaches WindowServer");

#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NMGopFB, "0.1", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }

namespace {
struct IntelId { uint16_t id; uint8_t ver; };
const IntelId kIntelIds[] = {
#include "../NMIntelFB/display_ids.inc"
};
unsigned intelDisplayVersion(uint16_t dev)
{
    for (const IntelId &e : kIntelIds) if (e.id == dev) return e.ver;
    return 0;
}
IOPMPowerState kPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
}

class NMGopFB : public IOFramebuffer {
    OSDeclareDefaultStructors(NMGopFB)
    IOMemoryMap *fSurfMap = nullptr;   // write-combined CPU view of the firmware framebuffer (NVIDIA frames land here)
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl, fConnect;
    thread_call_t fVblTimer = nullptr;
    uint64_t fVblNext = 0;
    volatile bool fStopping = false;
    bool fVmScreen = false;
    uint64_t fPhys = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0;
    int fHyLevel = 0;
    uint32_t fTiming[13] = {};   // nmgop_vm_timing, a virtual machine's display only; [0] is 0 when there is none
    // The firmware does not tell the panel's refresh rate and this driver does not read the display engine, so the
    // pacing timer runs at 60 Hz, as NVRMFB's fallback does. A virtual machine's display has the rate of its made-up timing.
    uint32_t fHz = NMGOP_VM_HZ;  // of the mode in use; the first one has the boot-arg nmgophz
    static uint32_t startHz() { uint32_t asked = 0; PE_parse_boot_argn("nmgophz", &asked, sizeof asked); return nmgop_vm_hz(asked); }
    uint32_t refreshHz() const { return fTiming[0] ? fHz : 60u; }
    uint64_t frameNs() const { return (1000000000ull + refreshHz() / 2) / refreshHz(); }

    // IOFramebuffer publishes the moment its handler ran as the time of the refresh, and WindowServer and the display links
    // compute the next one from it. This timer runs up to a few milliseconds late; a time that late made display links
    // fire at uneven moments (34 times a minute, now once). So the time published is the one the refresh was due, on an even grid.
    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        NMGopFB *me = (NMGopFB *)p0;
        if (me->fStopping) return;
        if (me->fVbl.proc) me->fVbl.proc(me->fVbl.target, me->fVbl.ref);
        uint64_t period; nanoseconds_to_absolutetime(me->frameNs(), &period);
        const uint64_t now = mach_absolute_time();
        uint64_t due = me->fVblNext;
        if (now > due) due += (now - due) / period * period;   // refreshes missed altogether: the latest one, on the same grid
        StdFBShmem_t *shared = me->priv;
        if (shared && due <= now) __atomic_store_n((uint64_t *)&shared->vblTime, due, __ATOMIC_RELEASE);
        me->fVblNext = due + period;
        thread_call_enter_delayed(me->fVblTimer, me->fVblNext);
    }
    void armVbl() {
        fVblTimer = thread_call_allocate(vblFire, this);
        if (fVblTimer) { uint64_t d; clock_interval_to_deadline((uint32_t)(frameNs() / 1000), kMicrosecondScale, &d); fVblNext = d; thread_call_enter_delayed(fVblTimer, d); }
        GFBLOG("vbl timer %s (%u Hz)", fVblTimer ? "armed" : "ALLOCATE FAILED", refreshHz());
    }
    // About This Mac names the device that the main screen belongs to, and for a virtual machine that was "Display 16 MB". The
    // pictures come from the accelerator's card, so the virtual device takes that card's name and memory. The accelerator
    // starts later than this driver, and its card may be named later still: asked once a second, for two minutes at most.
    thread_call_t fCardCall = nullptr;
    unsigned fCardTries = 0;
    bool takeCardName();
    static void cardFire(thread_call_param_t p0, thread_call_param_t) {
        NMGopFB *me = (NMGopFB *)p0;
        if (me->fStopping || me->takeCardName() || ++me->fCardTries >= 120) return;
        me->cardLater();
    }
    void cardLater() { uint64_t d; clock_interval_to_deadline(1, kSecondScale, &d); thread_call_enter_delayed(fCardCall, d); }
    // A virtual machine's screen has a pointer of its own (nm_cursor.h). macOS calls setCursorState with locks of its own held, so
    // that only notes the place; fCurCall draws. fCurLock covers the image, the drawn pointer and the screen while
    // NVAccel copies a picture (NMH_FN_POINTER). boot-arg nmgopcur=0 leaves the pointer to WindowServer.
    struct nmcur *fCur = nullptr;
    IOLock *fCurLock = nullptr;
    IOSimpleLock *fCurState = nullptr;
    thread_call_t fCurCall = nullptr;
    int32_t fCurX = 0, fCurY = 0; bool fCurVisible = false;
    void pointerInit();
    void pointerFree();
    void pointerErase() { if (fSurfMap) nmcur_erase(fCur, (volatile uint32_t *)fSurfMap->getVirtualAddress(), fRowBytes / 4); }
    void pointerDraw();
    static void pointerFire(thread_call_param_t p0, thread_call_param_t);
    bool adoptFirmwareFramebuffer(IOPCIDevice *pci);
    // A virtual machine's display can change its mode; everything else keeps the firmware's. Mode n is fModes[n - 1].
    nmgop_mode fModes[NMGOP_MAX_MODES] = {};
    unsigned fModeCount = 1, fMode = 1;
    uint64_t fVram = 0;                // bytes of the BAR from the framebuffer on, 0 when the mode cannot be changed
    static uint16_t vbeRead(uint16_t i) { outw(0x1CE, i); return inw(0x1CF); }
    static void vbeWrite(uint16_t i, uint16_t v) { outw(0x1CE, i); outw(0x1CF, v); }
    void findModes(IOPCIDevice *pci);
    bool setMode(unsigned mode);
    void publishTiming();
    // A virtual machine's firmware always starts small. macOS then opened the desktop in that size and went to the one the user had chosen
    // about 17 seconds later, with every program already there; on a busy start some never noticed and stayed laid out for the
    // small screen. So the last mode is kept in the NVRAM and named as the default, which macOS takes before any program starts.
    unsigned fDefault = 1;
    thread_call_t fKeepCall = nullptr;
    void recallMode();
    void startInLastMode();
    static void keepFire(thread_call_param_t p0, thread_call_param_t);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    IOReturn enableController() override { return kIOReturnSuccess; }
    bool isConsoleDevice() override { return true; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override { return fModeCount; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override { for (unsigned i = 0; i < fModeCount; i++) modes[i] = (IODisplayModeID)(i + 1); return kIOReturnSuccess; }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { *mode = (IODisplayModeID)fMode; *depth = 0; return kIOReturnSuccess; }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { *mode = (IODisplayModeID)fDefault; *depth = 0; return kIOReturnSuccess; }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        if (mode < 1 || (unsigned)mode > fModeCount || !info) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        uint32_t t[13] = {};
        if (fTiming[0] && nmgop_vm_timing(fModes[mode - 1].w, fModes[mode - 1].h, fModes[mode - 1].hz, t)) t[0] = 0;
        info->appleTimingID = kIOTimingIDInvalid;      // no timing is known: the firmware's, which this driver never reads
        if (t[0]) {   // a virtual machine's display: without a timing macOS treats the screen as one of 0 Hz
            info->flags = kIODetailedTimingValid;
            IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
            d.__reservedA[0] = (UInt32)mode;   // detailedTimingModeID
            d.signalConfig = kIODigitalSignal;
            d.pixelClock = d.minPixelClock = d.maxPixelClock = t[1];
            d.horizontalActive = t[2]; d.horizontalBlanking = t[5] - t[2];
            d.horizontalSyncOffset = t[3] - t[2]; d.horizontalSyncPulseWidth = t[4] - t[3];
            d.verticalActive = t[6]; d.verticalBlanking = t[9] - t[6];
            d.verticalSyncOffset = t[7] - t[6]; d.verticalSyncPulseWidth = t[8] - t[7];
            d.horizontalSyncConfig = t[11] ? kIOSyncPositivePolarity : 0;
            d.verticalSyncConfig = t[12] ? kIOSyncPositivePolarity : 0;
            d.numLinks = 1;
        }
        return kIOReturnSuccess;
    }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override { return depth == 0 && mode >= 1 && setMode((unsigned)mode) ? kIOReturnSuccess : kIOReturnUnsupported; }
    IOItemCount getConnectionCount() override { return 1; }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType) { fVbl = { proc, target, ref }; if (iref) *iref = &fVbl; return kIOReturnSuccess; }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *) override { return kIOReturnSuccess; }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    // Same power handling as NMIntelFB and NVRMFB, which share the controller (IOFBDependentID): acknowledge at once.
    IOReturn setPowerState(unsigned long ordinal, IOService *whom) override {
        if (gScreenSleep && fVmScreen) {   // a controller of its own: nothing else waits on it (setAttribute sends the events)
            const IOReturn r = IOFramebuffer::setPowerState(ordinal, whom);
            GFBLOG("screen power %lu, %d", ordinal, (int)r);
            return r;
        }
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        if (attribute == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
        if (attribute == kIOPowerAttribute) {
            if (value) { IOReturn r = IOFramebuffer::setAttribute(attribute, value); handleEvent(kIOFBNotifyDidPowerOn);
                         return r == kIOReturnUnsupported ? kIOReturnSuccess : r; }
            handleEvent(kIOFBNotifyWillPowerOff);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        switch (attribute) {
        case kConnectionPower: case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn connectFlags(IOIndex, IODisplayModeID mode, IOOptionBits *flags) override {
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | ((unsigned)mode == fDefault ? kDisplayModeDefaultFlag : 0);
        return kIOReturnSuccess;
    }
    IODeviceMemory *getVRAMRange() override { return fVram ? IODeviceMemory::withRange(fPhys, (IOPhysicalLength)fVram) : getApertureRange(kIOFBSystemAperture); }
    IOReturn setCursorImage(void *cursorImage) override;
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        if (attribute == kIOHardwareCursorAttribute && fCur) { if (value) *value = 1; return kIOReturnSuccess; }
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override;
    IOReturn getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override;
};

OSDefineMetaClassAndStructors(NMGopFB, IOFramebuffer)

// The same screen for a card that has no framebuffer of its own at all (Tesla V100). CoreDisplay learns the vendors of the
// system from the class names of the framebuffers ("NVDA", "AMD", "Intel"; GetSystemGPUVendors); with none known it leaves its
// display pipe off, and the window server draws with the CPU. A Pascal Tesla has NVIDIA's framebuffers there and does not need this.
class NMGopNVDAFB : public NMGopFB { OSDeclareDefaultStructors(NMGopNVDAFB) };
OSDefineMetaClassAndStructors(NMGopNVDAFB, NMGopFB)

IOService *NMGopFB::probe(IOService *provider, SInt32 *score)
{
    if (version_major != 24 && version_major != 25) return nullptr;   // macOS 15 (Darwin 24) and macOS 26 (Darwin 25) only
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (PE_parse_boot_argn("-nmgopfboff", nullptr, 0)) { GFBLOG("off by boot-arg"); return nullptr; }
    // One switch, default off, the same one NMIntelFB and the accelerator read.
    int lv = 0; const int present = PE_parse_boot_argn("nmhybrid", &lv, sizeof lv);
    fHyLevel = nmh_level_parse(present, lv);
    if (!fHyLevel) return nullptr;
    const uint16_t ven = pci->configRead16(kIOPCIConfigVendorID), dev = pci->configRead16(kIOPCIConfigDeviceID);
    // the AMD / Intel test driver (NMXGPU) drives the whole GPU, display included, when it is installed
    int nmx = 0;
    if (OSDictionary *m = IOService::serviceMatching("NMXGPU")) {
        if (OSIterator *it = IOService::getMatchingServices(m)) { nmx = it->getNextObject() != nullptr; it->release(); }
        m->release();
    }
    uint32_t ovr = 0;
    PE_parse_boot_argn("nmgopid", &ovr, sizeof ovr);
    const int sel = nmgop_select(ven, dev, ven == NMGOP_VENDOR_INTEL ? intelDisplayVersion(dev) : 0, nmx, ovr);
    if (sel != NMGOP_USE_GOPFB) {
        if (sel == NMGOP_USE_INTELFB) GFBLOG("%04x:%04x is an Intel panel NMIntelFB drives - leaving it to that driver", ven, dev);
        else if (nmx) GFBLOG("%04x:%04x is driven by NMXGPU - leaving it", ven, dev);
        return nullptr;
    }
    GFBLOG("%04x:%04x selected (hybrid level %d)", ven, dev, fHyLevel);
    return IOFramebuffer::probe(provider, score);
}

// Finds the firmware framebuffer, checks it against this GPU's BARs and maps it write-combined.
bool NMGopFB::adoptFirmwareFramebuffer(IOPCIDevice *pci)
{
    PE_Video v {};
    if (IOService::getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess) { GFBLOG("no console info - leaving the firmware screen"); return false; }
    GFBLOG("console base 0x%llx %lux%lu depth %lu rowBytes %lu", (unsigned long long)v.v_baseAddr, v.v_width, v.v_height, v.v_depth, v.v_rowBytes);
    nmgop_bar bars[6]; unsigned n = 0;
    static const int kRegs[6] = { kIOPCIConfigBaseAddress0, kIOPCIConfigBaseAddress1, kIOPCIConfigBaseAddress2,
                                  kIOPCIConfigBaseAddress3, kIOPCIConfigBaseAddress4, kIOPCIConfigBaseAddress5 };
    for (int r : kRegs) if (IODeviceMemory *m = pci->getDeviceMemoryWithRegister((UInt8)r)) { bars[n].phys = m->getPhysicalAddress(); bars[n].len = m->getLength(); n++; }
    nmgop_geom g;
    const int why = nmgop_geometry((uint64_t)v.v_baseAddr, v.v_width, v.v_height, v.v_rowBytes, v.v_depth, bars, n, &g);
    if (why != NMGOP_OK) { GFBLOG("%s - leaving the firmware screen", nmgop_why_name(why)); return false; }
    if (g.flags) GFBLOG("base address carries flag bits 0x%llx (removed)", (unsigned long long)g.flags);
    if (g.phys & 0xFFFull) GFBLOG("note: base 0x%llx is not 4 KiB aligned", (unsigned long long)g.phys);
    // XNU fixes a physical range's cache mode when its descriptor is created and defaults unmanaged memory to uncached;
    // asking for write-combining only at map time left such a mapping at a hundredth of the speed. kIOMemoryBufferCacheShift
    // is private to XNU (28).
    const IOOptionBits kCacheShift = 28;
    fPhys = g.phys; fWidth = g.width; fHeight = g.height; fRowBytes = g.pitch;
    fModes[0].w = (uint16_t)g.width; fModes[0].h = (uint16_t)g.height; fModes[0].hz = (uint16_t)startHz();
    if (nmgop_is_vm_display(pci->configRead16(kIOPCIConfigVendorID), pci->configRead16(kIOPCIConfigDeviceID)) && !g.bar_offset) {
        fVram = bars[g.bar].len; findModes(pci);
    }
    uint64_t bytes = g.bytes;          // the largest mode is mapped once, so a frame in flight during a change stays inside
    for (unsigned i = 0; i < fModeCount; i++) { const uint64_t b = (uint64_t)fModes[i].w * fModes[i].h * 4u; if (b > bytes) bytes = b; }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(g.phys, bytes,
        kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift), TASK_NULL);
    fSurfMap = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (md) md->release();
    if (!fSurfMap) { GFBLOG("the framebuffer would not map write-combined - leaving the firmware screen"); return false; }
    GFBLOG("firmware framebuffer %ux%u pitch %u at 0x%llx (BAR%u +0x%llx)", fWidth, fHeight, fRowBytes,
           (unsigned long long)fPhys, g.bar, (unsigned long long)g.bar_offset);
    return true;
}

// The mode registers are only trusted when they describe exactly the screen the firmware left.
void NMGopFB::findModes(IOPCIDevice *pci)
{
    const uint16_t id = vbeRead(0), w = vbeRead(1), h = vbeRead(2), bpp = vbeRead(3), en = vbeRead(4), virt = vbeRead(6);
    if ((id & 0xFFF0) != 0xB0C0 || !(en & 1) || w != fWidth || h != fHeight || bpp != 32 || virt * 4u != fRowBytes) {
        GFBLOG("the mode registers do not describe this screen (id %x %ux%u bpp %u enable %x line %u) - one mode only", id, w, h, bpp, en, virt);
        fVram = 0; return;
    }
    fModeCount = nmgop_vm_modes(fWidth, fHeight, fVram, startHz(), fModes);
    GFBLOG("%u display modes in %llu MB", fModeCount, (unsigned long long)(fVram >> 20));
    recallMode();
}

#define NMGOP_KEPT "nmgop-mode"        // in the NVRAM: struct nmgop_mode

void NMGopFB::recallMode()
{
    if (fModeCount > 1) fKeepCall = thread_call_allocate(keepFire, this);
    IORegistryEntry *nvram = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!nvram) return;
    if (OSObject *o = nvram->copyProperty(NMGOP_KEPT)) {
        OSData *d = OSDynamicCast(OSData, o); nmgop_mode was = {};
        if (d && d->getLength() == sizeof was) { memcpy(&was, d->getBytesNoCopy(), sizeof was); fDefault = nmgop_find_mode(fModes, fModeCount, was); }
        GFBLOG("last mode %ux%u at %u Hz: the default is mode %u", was.w, was.h, was.hz, fDefault);
        o->release();
    }
    nvram->release();
}

// macOS opens the desktop in the mode that it finds and goes to the user's own seconds later, when the first programs have already
// laid out their windows (and ignores the default flag). So the screen gets the last mode before macOS sees it. The kernel draws the
// start-up progress into the same memory and has to know the new line length.
void NMGopFB::startInLastMode()
{
    if (fDefault == fMode) return;
    IOPlatformExpert *pe = IOService::getPlatform();
    PE_Video v {};
    if (pe->getConsoleInfo(&v) != kIOReturnSuccess) return;
    pe->setConsoleInfo(nullptr, kPEDisableScreen);
    setMode(fDefault);                                       // refused: the old mode is back and the values below are the old ones
    v.v_baseAddr = (unsigned long)fPhys | 1;                 // bit 0: a physical address; without it the kernel writes to it as it is
    v.v_width = fWidth; v.v_height = fHeight; v.v_rowBytes = fRowBytes; v.v_offset = 0; v.v_length = 0;
    pe->setConsoleInfo(&v, kPEEnableScreen);
}

// Half a minute after the last change, outside of IOFramebuffer's lock: a mode that is only tried is not kept.
void NMGopFB::keepFire(thread_call_param_t p0, thread_call_param_t)
{
    NMGopFB *me = (NMGopFB *)p0;
    const unsigned mode = me->fMode;
    if (me->fStopping || mode < 1 || mode > me->fModeCount) return;
    const nmgop_mode m = me->fModes[mode - 1];
    IORegistryEntry *nvram = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!nvram) return;
    OSObject *o = nvram->copyProperty(NMGOP_KEPT); OSData *was = OSDynamicCast(OSData, o);
    if (!was || !was->isEqualTo(&m, sizeof m)) {
        OSData *d = OSData::withBytes(&m, sizeof m);
        const bool kept = d && nvram->setProperty(NMGOP_KEPT, d);
        GFBLOG("mode %ux%u at %u Hz %s for the next start", m.w, m.h, m.hz, kept ? "kept" : "could NOT be kept");
        if (d) d->release();
    }
    if (o) o->release();
    nvram->release();
}

// IOFramebuffer calls this with its lock held. NVAccel asks for the size again with every frame it copies.
bool NMGopFB::setMode(unsigned mode)
{
    if (mode < 1 || mode > fModeCount) return false;
    if (mode == fMode) return true;
    const nmgop_mode m = fModes[mode - 1], old = fModes[fMode - 1];
    auto program = [](nmgop_mode x) {
        vbeWrite(4, 0); vbeWrite(1, x.w); vbeWrite(2, x.h); vbeWrite(3, 32); vbeWrite(4, 0x41);   // on, linear, cleared
        vbeWrite(6, x.w); vbeWrite(8, 0); vbeWrite(9, 0);
        return vbeRead(1) == x.w && vbeRead(2) == x.h && vbeRead(6) == x.w && (vbeRead(4) & 1);
    };
    struct Hold { IOLock *l; explicit Hold(IOLock *x) : l(x) { if (l) IOLockLock(l); } ~Hold() { if (l) IOLockUnlock(l); } } hold(fCurLock);
    const bool resized = m.w != old.w || m.h != old.h;      // another rate alone changes only the timer
    if (fCur && resized) fCur->dw = fCur->dh = 0;     // the mode change clears the screen, the pointer with it
    if (resized && !program(m)) { const bool back = program(old); GFBLOG("%ux%u was refused, %ux%u %s", m.w, m.h, old.w, old.h, back ? "is back" : "did NOT come back"); return false; }
    fMode = mode; fWidth = m.w; fHeight = m.h; fRowBytes = m.w * 4u;
    publishTiming();
    GFBLOG("mode %u: %ux%u at %u Hz", mode, fWidth, fHeight, fHz);
    if (fKeepCall && !fStopping) { uint64_t d; clock_interval_to_deadline(30, kSecondScale, &d); thread_call_enter_delayed(fKeepCall, d); }
    return true;
}

void NMGopFB::publishTiming()
{
    fHz = fModes[fMode - 1].hz;
    OSData *d = nmgop_vm_timing(fWidth, fHeight, fHz, fTiming) == 0 ? OSData::withBytes(fTiming, sizeof fTiming) : nullptr;
    if (d) { setProperty("NVRMTiming", d); d->release(); }
    else GFBLOG("no timing published for %ux%u: macOS will find no display pipe", fWidth, fHeight);
}

bool NMGopFB::start(IOService *provider)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;
    pci->setMemoryEnable(true);
    if (!adoptFirmwareFramebuffer(pci)) return false;
    // Head 4 of the NVIDIA accelerator: WindowServer composites this panel on the NVIDIA card and the display pipe copies
    // each frame into the mapping. Set before IOFramebuffer::start: start() attaches the shared controller only when the
    // dependent ID already exists, and the power change registerPowerDriver() queues needs that controller.
    if (nmgop_is_vm_display(pci->configRead16(kIOPCIConfigVendorID), pci->configRead16(kIOPCIConfigDeviceID))) {
        // Beside a card with no screen there is no head 0, and IOGraphicsFamily uses the group's screen 0 without a check
        // when WindowServer marks the last one inactive (IOFramebuffer::extGetAttribute, 'wsup': a panic, seen on a Tesla P100). So a
        // virtual machine's display is screen 0 of its own group; NVAccel knows it by its class and keeps it as head 4.
        setProperty("IOFBDependentID", 0x4E56524D00000005ull, 64);
        setProperty("IOFBDependentIndex", 0ull, 32);
        fVmScreen = true;
        sysctl_register_oid(&sysctl__debug_nmgop_screen_sleep);
        publishTiming();
        pointerInit();
        startInLastMode();
    } else {
        setProperty("IOFBDependentID", 0x4E56524D00000001ull, 64);
        setProperty("IOFBDependentIndex", 4ull, 32);
    }
    if (!IOFramebuffer::start(provider)) { pointerFree(); OSSafeReleaseNULL(fSurfMap); return false; }
    GFBLOG("hybrid: provider NMGopFB %ux%u pitch %u level %d (CPU-mapped scanout, no VRAM)", fWidth, fHeight, fRowBytes, fHyLevel);
    setProperty("NMGopFBHybridLevel", (unsigned long long)fHyLevel, 32);
    setProperty("built-in", kOSBooleanTrue);
    armVbl();
    if (fTiming[0] && (fCardCall = thread_call_allocate(cardFire, this))) cardLater();
    registerPowerDriver(this, kPowerStates, 2);
    GFBLOG("built-in panel published (%ux%u)", fWidth, fHeight);
    return true;
}

bool NMGopFB::takeCardName()
{
    IOPCIDevice *screen = OSDynamicCast(IOPCIDevice, getProvider());
    OSDictionary *match = screen ? IOService::serviceMatching("NVAccel") : nullptr;
    if (!match) return false;
    OSIterator *found = IOService::getMatchingServices(match);
    match->release();
    if (!found) return false;
    bool done = false;
    while (OSObject *o = done ? nullptr : found->getNextObject()) {
        IOPCIDevice *card = nullptr;
        for (IOService *s = OSDynamicCast(IOService, o); s && !card; s = s->getProvider()) card = OSDynamicCast(IOPCIDevice, s);
        if (!card || card == screen) continue;
        OSObject *name = card->copyProperty("model");
        if (!name) continue;
        static const char *const memory[] = { "VRAM,totalsize", "VRAM,totalMB" };
        for (const char *key : memory) if (OSObject *v = card->copyProperty(key)) { screen->setProperty(key, v); v->release(); }
        screen->setProperty("model", name);
        name->release();
        done = true;
        GFBLOG("this screen goes by the name of the card that draws it");
    }
    found->release();
    return done;
}

void NMGopFB::stop(IOService *provider)
{
    if (fVmScreen) sysctl_unregister_oid(&sysctl__debug_nmgop_screen_sleep);
    fStopping = true;
    if (fCardCall) { thread_call_cancel(fCardCall); while (!thread_call_free(fCardCall)) { thread_call_cancel(fCardCall); IOSleep(5); } fCardCall = nullptr; }
    if (fKeepCall) { thread_call_cancel(fKeepCall); while (!thread_call_free(fKeepCall)) { thread_call_cancel(fKeepCall); IOSleep(5); } fKeepCall = nullptr; }
    if (fVblTimer) { thread_call_cancel(fVblTimer); while (!thread_call_free(fVblTimer)) { thread_call_cancel(fVblTimer); IOSleep(5); } fVblTimer = nullptr; }
    IOFramebuffer::stop(provider);
    pointerFree();
    OSSafeReleaseNULL(fSurfMap);
}

void NMGopFB::pointerInit()
{
    int on = 1; PE_parse_boot_argn("nmgopcur", &on, sizeof on);
    if (!on) return;
    fCurLock = IOLockAlloc(); fCurState = IOSimpleLockAlloc(); fCurCall = thread_call_allocate(pointerFire, this);
    fCur = (struct nmcur *)IOMalloc(sizeof *fCur);
    if (!fCurLock || !fCurState || !fCurCall || !fCur) { pointerFree(); GFBLOG("no memory for a pointer: macOS draws it"); return; }
    bzero(fCur, sizeof *fCur);
}

void NMGopFB::pointerFree()
{
    if (fCurCall) { thread_call_cancel(fCurCall); while (!thread_call_free(fCurCall)) { thread_call_cancel(fCurCall); IOSleep(5); } fCurCall = nullptr; }
    if (fCur) { IOFree(fCur, sizeof *fCur); fCur = nullptr; }
    if (fCurState) { IOSimpleLockFree(fCurState); fCurState = nullptr; }
    if (fCurLock) { IOLockFree(fCurLock); fCurLock = nullptr; }
}

// fCurLock is held and nothing is drawn
void NMGopFB::pointerDraw()
{
    IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCurState);
    const int32_t x = fCurX, y = fCurY; const bool visible = fCurVisible;
    IOSimpleLockUnlockEnableInterrupt(fCurState, st);
    if (visible && fSurfMap) nmcur_draw(fCur, (volatile uint32_t *)fSurfMap->getVirtualAddress(), fRowBytes / 4, fWidth, fHeight, x, y);
    __asm__ __volatile__("sfence" ::: "memory");
}

void NMGopFB::pointerFire(thread_call_param_t p0, thread_call_param_t)
{
    NMGopFB *me = (NMGopFB *)p0;
    if (me->fStopping || !me->fCur) return;
    IOLockLock(me->fCurLock);
    me->pointerErase(); me->pointerDraw();
    IOLockUnlock(me->fCurLock);
}

IOReturn NMGopFB::setCursorImage(void *cursorImage)
{
    if (!fCur) return kIOReturnUnsupported;
    IOHardwareCursorDescriptor d; bzero(&d, sizeof d);
    d.majorVersion = kHardwareCursorDescriptorMajorVersion; d.minorVersion = kHardwareCursorDescriptorMinorVersion;
    d.width = NMCUR_DIM; d.height = NMCUR_DIM; d.bitDepth = 32; d.supportedSpecialEncodings = kTransparentEncodedPixel;
    IOHardwareCursorInfo ci; bzero(&ci, sizeof ci);
    ci.majorVersion = kHardwareCursorInfoMajorVersion; ci.minorVersion = kHardwareCursorInfoMinorVersion;
    IOLockLock(fCurLock);
    pointerErase();
    fCur->w = fCur->h = 0; bzero(fCur->img, sizeof fCur->img);
    ci.hardwareCursorData = (UInt8 *)fCur->img;
    const bool good = convertCursorImage(cursorImage, &d, &ci) && ci.cursorWidth && ci.cursorHeight && ci.cursorWidth <= NMCUR_DIM && ci.cursorHeight <= NMCUR_DIM;
    if (good) { fCur->w = ci.cursorWidth; fCur->h = ci.cursorHeight; }
    pointerDraw();
    IOLockUnlock(fCurLock);
    static unsigned said;
    if (said < 4) { said++; GFBLOG("pointer image %ux%u hot %u,%u %s", (unsigned)ci.cursorWidth, (unsigned)ci.cursorHeight, (unsigned)ci.cursorHotSpotX, (unsigned)ci.cursorHotSpotY, good ? "taken" : "refused: macOS draws it"); }
    return good ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn NMGopFB::setCursorState(SInt32 x, SInt32 y, bool visible)
{
    if (!fCur) return kIOReturnUnsupported;
    IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCurState);
    const bool same = x == fCurX && y == fCurY && visible == fCurVisible;
    fCurX = x; fCurY = y; fCurVisible = visible;
    IOSimpleLockUnlockEnableInterrupt(fCurState, st);
    if (!same && !fStopping) thread_call_enter(fCurCall);
    return kIOReturnSuccess;
}

IODeviceMemory *NMGopFB::getApertureRange(IOPixelAperture aperture)
{
    if (aperture != kIOFBSystemAperture) return nullptr;
    return IODeviceMemory::withRange(fPhys, (IOPhysicalLength)fRowBytes * fHeight);
}

IOReturn NMGopFB::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
    if (mode < 1 || (unsigned)mode > fModeCount || !info) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->maxDepthIndex = 0; info->nominalWidth = fModes[mode - 1].w; info->nominalHeight = fModes[mode - 1].h;
    info->refreshRate = (fTiming[0] ? fModes[mode - 1].hz : 60u) << 16; info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | ((unsigned)mode == fDefault ? kDisplayModeDefaultFlag : 0);
    return kIOReturnSuccess;
}

IOReturn NMGopFB::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi)
{
    if (mode < 1 || (unsigned)mode > fModeCount || depth != 0 || aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
    bzero(pi, sizeof(*pi));
    pi->bytesPerRow = (unsigned)mode == fMode ? fRowBytes : fModes[mode - 1].w * 4u; pi->bytesPerPlane = 0; pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
    pi->componentCount = 3; pi->bitsPerComponent = 8;
    pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
    strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
    pi->activeWidth = fModes[mode - 1].w; pi->activeHeight = fModes[mode - 1].h;
    return kIOReturnSuccess;
}

// NVAccel's display pipe asks every head for its scan-out. This head answers with a CPU mapping and no VRAM address (phys 0
// keeps NVAccel from treating AMD memory as NVIDIA VRAM): frames reach the panel only through the copy into kva. Import is
// refused with a reason, so the accelerator copies.
IOReturn NMGopFB::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo(NMH_FN_IMPORT)) {
        NMHybridReq *q = (NMHybridReq *)p1;
        if (!q || q->version != NMH_ABI_VERSION) return kIOReturnBadArgument;
        if (q->op == NMH_OP_HOME) { q->result = NMH_OK; return kIOReturnSuccess; }   // the plane was never moved
        q->result = NMH_E_PROVIDER;
        return kIOReturnUnsupported;
    }
    // NVAccel, on one thread: p1 set before it copies a picture (the pointer goes, the screen is held), null after it.
    if (fn && fn->isEqualTo(NMH_FN_POINTER)) {
        if (!fCur) return kIOReturnUnsupported;
        if (p1) { IOLockLock(fCurLock); pointerErase(); }
        else { pointerDraw(); IOLockUnlock(fCurLock); }
        return kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
        NVRMVramRequest *r = (NVRMVramRequest *)p1;
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        if (!fSurfMap) return kIOReturnNotReady;
        r->kva = (void *)fSurfMap->getVirtualAddress();
        r->phys = 0; r->actualSize = 0;
        r->width = fWidth; r->height = fHeight; r->pitch = fRowBytes;
        return kIOReturnSuccess;
    }
    return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

// No backlight handler: the display engine is not touched, so the panel is a plain display without a brightness slider.
IOReturn NMGopFB::getAppleSense(IOIndex, UInt32 *, UInt32 *, UInt32 *, UInt32 *)
{
    return kIOReturnUnsupported;
}

IOReturn NMGopFB::getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value)
{
    if (idx != 0 || !value) return kIOReturnBadArgument;
    switch (attr) {
    case kConnectionEnable: *value = 1; return kIOReturnSuccess;
    case kConnectionCheckEnable: *value = 1; return kIOReturnSuccess;
    case kConnectionFlags: *value = kIOConnectionBuiltIn; return kIOReturnSuccess;
    case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
    case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
        *value = 0x00000002; return kIOReturnSuccess;
    default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
    }
}
