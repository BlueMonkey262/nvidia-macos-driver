// SPDX-License-Identifier: GPL-3.0-only
/* gpu-status for a card on the closed 580 core (kexts/NVRMVolta): what the card is doing, as JSON, for the control app.
 *   gpu-status             one object
 *   gpu-status --stream    one object a line, once a second, until its input closes
 * The app's docs/STATUS.md describes the keys. A value that cannot be read is left out, never guessed.
 * These two change the card, until it starts again, and need root (volta_settings.sh keeps the choice):
 *   gpu-status --power-limit WATTS|default
 *   gpu-status --boost on|off
 * build: against NVK's nvRmApi.c and nvrm_xnu.c and the 580 headers, as tools/nvmtl-smi/build.sh does */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "nvRmApi.h"
#include "class/cl0080.h"
#include "class/cl00de.h"
#include "class/cl2080.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "ctrl/ctrl0000/ctrl0000system.h"
#include "ctrl/ctrl2080/ctrl2080bus.h"
#include "ctrl/ctrl2080/ctrl2080fb.h"
#include "ctrl/ctrl2080/ctrl2080gpu.h"
#include "ctrl/ctrl2080/ctrl2080perf.h"

static struct NvRmApi rm;
static NvHandle client, device, sub, shared;
static struct NvRmApiMapping map;

static bool first;
static void key(const char *k) { printf("%s\"%s\":", first ? "" : ",", k); first = false; }
static void open_part(const char *k) { key(k); putchar('{'); first = true; }
static void close_part(void) { putchar('}'); first = false; }
static void number(const char *k, long v) { if (v >= 0) { key(k); printf("%ld", v); } }
static void text(const char *s)
{
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { putchar('\\'); putchar(*s); }
        else if ((unsigned char)*s < 0x20) printf("\\u%04x", *s);
        else putchar(*s);
    }
    putchar('"');
}

static bool good(NvU64 t) { return t != RUSD_TIMESTAMP_INVALID && t != RUSD_TIMESTAMP_WRITE_IN_PROGRESS; }
static bool ask(NvHandle h, NvU32 cmd, void *p, NvU32 n) { return nvRmApiControl(&rm, h, cmd, p, n) == NV_OK; }

static bool open_card(void)
{
    rm.fd = NVRM_OPEN(NVRM_CTL_NODE_NAME);
    if (rm.fd < 0 || nvRmApiAlloc(&rm, 0, &client, NV01_ROOT_CLIENT, NULL) != NV_OK) return false;
    rm.hClient = client;
    NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids; memset(&ids, 0xff, sizeof ids);
    if (!ask(client, NV0000_CTRL_CMD_GPU_GET_ATTACHED_IDS, &ids, sizeof ids) || ids.gpuIds[0] == NV0000_CTRL_GPU_INVALID_ID) return false;
    NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS info = { .gpuId = ids.gpuIds[0] };
    if (!ask(client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, &info, sizeof info)) return false;
    NV0080_ALLOC_PARAMETERS d = { .deviceId = info.deviceInstance, .hClientShare = client };
    NV2080_ALLOC_PARAMETERS s = { .subDeviceId = info.subDeviceInstance };
    if (nvRmApiAlloc(&rm, client, &device, NV01_DEVICE_0, &d) != NV_OK || nvRmApiAlloc(&rm, device, &sub, NV20_SUBDEVICE_0, &s) != NV_OK) return false;
    /* clocks, power and temperature come from a block that the resource manager keeps up to date while someone has it open */
    NV00DE_ALLOC_PARAMETERS b = { .polledDataMask = NV00DE_RUSD_POLL_CLOCK | NV00DE_RUSD_POLL_PERF | NV00DE_RUSD_POLL_POWER | NV00DE_RUSD_POLL_THERMAL };
    if (nvRmApiAlloc(&rm, sub, &shared, RM_USER_SHARED_DATA, &b) != NV_OK ||
        nvRmApiMapMemory(&rm, device, shared, 0, sizeof(NV00DE_SHARED_DATA), true, DRF_DEF(OS33, _FLAGS, _ACCESS, _READ_ONLY), &map) != NV_OK) map.address = NULL;
    const volatile NV00DE_SHARED_DATA *live = map.address;
    for (int i = 0; live && i < 30 && !(good(live->clkPublicDomainInfos.lastModifiedTimestamp) && good(live->instPowerUsage.lastModifiedTimestamp) &&
                                        good(live->temperatures[RUSD_TEMPERATURE_TYPE_GPU].lastModifiedTimestamp)); i++) usleep(50 * 1000);
    return true;
}

/* percent busy over the last second; the resource manager keeps ten seconds of samples, in hundredths of a percent */
static void load(void)
{
    static NV2080_CTRL_PERF_GET_GPUMON_PERFMON_UTIL_SAMPLES_V2_PARAMS q; memset(&q, 0, sizeof q);
    q.type = NV2080_CTRL_GPUMON_SAMPLE_TYPE_PERFMON_UTIL; q.bufSize = sizeof q.samples;
    if (!ask(sub, NV2080_CTRL_CMD_PERF_GET_GPUMON_PERFMON_UTIL_SAMPLES_V2, &q, sizeof q)) return;
    const unsigned all = sizeof q.samples / sizeof q.samples[0];
    NvU64 newest = 0; unsigned long gr = 0, fb = 0, enc = 0, dec = 0, n = 0;
    for (unsigned i = 0; i < all; i++) if (q.samples[i].base.timeStamp > newest) newest = q.samples[i].base.timeStamp;
    for (unsigned i = 0; newest && i < all; i++) {
        const NV2080_CTRL_PERF_GPUMON_PERFMON_UTIL_SAMPLE *s = &q.samples[i];
        if (!s->base.timeStamp || s->base.timeStamp + 1000000 < newest) continue;
        gr += s->gr.util; fb += s->fb.util; enc += s->nvenc.util; dec += s->nvdec.util; n++;
    }
    if (!n) return;
    number("load", (long)((gr / n + 50) / 100)); number("memory_load", (long)((fb / n + 50) / 100));
    number("encode", (long)((enc / n + 50) / 100)); number("decode", (long)((dec / n + 50) / 100));
}

/* The power policies are not in the public headers. The layout is the one that the 580.196.11 libnvidia-ml.so uses for
 * nvmlDeviceSetPowerManagementLimit. Limits are in mW. The board's policy may have a linked one, which gets the limit at the same
 * place of its own range. */
enum { POLICY_INFO = 0x2080a618, POLICY_GET = 0x2080a61a, POLICY_SET = 0x2080e61b, POLICIES = 32, NO_POLICY = 0xff };
typedef union { NvU32 w[0x21ac / 4]; NvU8 b[0x21ac]; } PolicyInfo;      /* 0x4 mask, 0x28 board, 0x29 the one to set if there are two */
typedef struct { NvU32 head[4], mask, pad; struct { NvU32 limit, more[30]; } p[POLICIES]; NvU32 others[(0x1150 - 0xf98) / 4]; } PolicyControl;
_Static_assert(sizeof(PolicyInfo) == 0x21ac && sizeof(PolicyControl) == 0x1150, "power policies");
typedef struct { unsigned policy, linked; NvU32 min, def, max, now; } PowerLimit;
static NvU32 range(const PolicyInfo *i, unsigned policy, unsigned which) { return i->w[(0x60 + policy * 0xe4) / 4 + which]; }   /* min, default, max */

static bool power_limit(PowerLimit *l, NvU32 want)
{
    static PolicyInfo info; static PolicyControl c;
    memset(&info, 0, sizeof info); memset(&c, 0, sizeof c);
    if (!ask(sub, POLICY_INFO, &info, sizeof info)) return false;
    l->policy = info.b[0x29] != NO_POLICY ? info.b[0x29] : info.b[0x28];
    l->linked = info.b[0x29] != NO_POLICY ? info.b[0x28] : NO_POLICY;
    if (l->policy >= POLICIES || !(info.w[1] >> l->policy & 1)) return false;
    if (l->linked != NO_POLICY && (l->linked >= POLICIES || l->linked == l->policy || !(info.w[1] >> l->linked & 1))) l->linked = NO_POLICY;
    l->min = range(&info, l->policy, 0); l->def = range(&info, l->policy, 1); l->max = range(&info, l->policy, 2);
    if (l->min && l->min < l->def / 2) l->min = l->def / 2;   /* the card would take less (a V100 100 W), but may get unstable there */
    if (!l->min || l->min > l->def || l->def > l->max || l->max > 2000000) return false;
    c.mask = info.w[1];
    if (!ask(sub, POLICY_GET, &c, sizeof c)) return false;
    if (want) {
        if (want < l->min || want > l->max) return false;
        c.mask = 1u << l->policy; c.p[l->policy].limit = want;
        if (l->linked != NO_POLICY) {
            const NvU64 lo = range(&info, l->linked, 0), def = range(&info, l->linked, 1), hi = range(&info, l->linked, 2);
            const NvS64 whole = (NvS64)l->max - l->def, part = (NvS64)want - l->def;
            NvS64 v = whole ? (NvS64)def + ((NvS64)hi - (NvS64)def) * part / whole : (NvS64)def * want / l->def;
            c.p[l->linked].limit = (NvU32)(v < (NvS64)lo ? (NvS64)lo : v > (NvS64)hi ? (NvS64)hi : v); c.mask |= 1u << l->linked;
        }
        if (!ask(sub, POLICY_SET, &c, sizeof c)) return false;
        memset(&c, 0, sizeof c); c.mask = info.w[1];
        if (!ask(sub, POLICY_GET, &c, sizeof c) || c.p[l->policy].limit != want) return false;
    }
    l->now = c.p[l->policy].limit;
    return true;
}

/* Clocks above the rated one. This core takes the request of the global client (the one for a tool of the user's) and follows it, but
 * always reads it back as "default", so the state is the one that volta_settings.sh keeps and sets again at every start. */
#define BOOST_OFF "/Library/NullMoth/volta/boost-off"

static int change(const char *what, const char *value)
{
    if (!strcmp(what, "--boost")) {
        const bool on = !strcmp(value, "on");
        if (!on && strcmp(value, "off")) { fprintf(stderr, "A setting is either on or off.\n"); return 2; }
        NV2080_CTRL_PERF_RATED_TDP_SET_CONTROL_PARAMS q = { .client = NV2080_CTRL_PERF_RATED_TDP_CLIENT_GLOBAL,
            .input = on ? NV2080_CTRL_PERF_RATED_TDP_ACTION_DEFAULT : NV2080_CTRL_PERF_RATED_TDP_ACTION_FORCE_LIMIT };
        if (ask(sub, NV2080_CTRL_CMD_PERF_RATED_TDP_SET_CONTROL, &q, sizeof q)) { printf("boost %s\n", value); return 0; }
        fprintf(stderr, "The card did not accept the change.\n"); return 1;
    }
    PowerLimit l; char *end = NULL;
    if (!power_limit(&l, 0)) { fprintf(stderr, "The power limit of this card cannot be changed.\n"); return 1; }
    const unsigned long w = !strcmp(value, "default") ? l.def / 1000 : strtoul(value, &end, 10);
    if ((end && (*end || end == value)) || *value == '-' || w < (l.min + 999) / 1000 || w > l.max / 1000) {
        fprintf(stderr, "The power limit must be from %u to %u watts.\n", (l.min + 999) / 1000, l.max / 1000); return 2; }
    if (!power_limit(&l, (NvU32)w * 1000)) { fprintf(stderr, "The card did not accept a power limit of %lu W.\n", w); return 1; }
    printf("%lu W%s\n", w, (NvU32)w * 1000 == l.def ? " (default)" : ""); return 0;
}

/* error correction of the card's memories, and the errors since it started */
static void ecc(void)
{
    static NV2080_CTRL_GPU_QUERY_ECC_STATUS_PARAMS e; memset(&e, 0, sizeof e);
    if (!ask(sub, NV2080_CTRL_CMD_GPU_QUERY_ECC_STATUS, &e, sizeof e)) return;
    bool any = false, on = false; NvU64 bad = 0, fixed = 0;
    for (unsigned i = 0; i < NV2080_CTRL_GPU_ECC_UNIT_COUNT; i++) if (e.units[i].supported) {
        any = true;
        if (e.units[i].enabled) { on = true; bad += e.units[i].dbe.count; fixed += e.units[i].sbe.count; }
    }
    if (!any) return;
    open_part("ecc"); key("on"); fputs(on ? "true" : "false", stdout);
    if (on) { number("corrected", (long)fixed); number("uncorrected", (long)bad); }
    close_part();
}

/* the switches of volta_settings.sh. The video codecs take the file only from root, so a file they ignore does not count here either */
static void settings(void)
{
    static const char *const names[3][2] = { { "h264_encoder", "NVENCVT_NO_H264=" }, { "hevc_encoder", "NVENCVT_NO_HEVC=" }, { "video_decoder", "NVENCVT_NO_DEC=" } };
    bool off[3] = { false, false, false };
    char row[256]; struct stat st;
    FILE *f = fopen("/usr/local/etc/nvencvt.conf", "r");
    if (f && fstat(fileno(f), &st) == 0 && st.st_uid == 0 && !(st.st_mode & 022))
        while (fgets(row, sizeof row, f)) for (int i = 0; i < 3; i++) if (!strncmp(row, names[i][1], strlen(names[i][1]))) off[i] = true;
    if (f) fclose(f);
    open_part("settings");
    for (int i = 0; i < 3; i++) { key(names[i][0]); fputs(off[i] ? "false" : "true", stdout); }
    bool limit = false;                                      /* the last line for a name counts, as in the plugin */
    if ((f = fopen("/Library/GPUBundles/nvmtl/nvrm610.conf", "r"))) {
        while (fgets(row, sizeof row, f)) if (!strncmp(row, "NVMTL_FPS_ADAPT=", 16)) limit = row[16] == '1';
        fclose(f);
    }
    key("frame_limit"); fputs(limit ? "true" : "false", stdout);
    key("boost"); fputs(access(BOOST_OFF, F_OK) ? "true" : "false", stdout);
    close_part();
}

/* everyone with a connection to the accelerator, once each. macOS writes "pid 201, WindowServer". */
static void apps(void)
{
    io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    io_iterator_t it = 0; int seen[256]; unsigned n = 0;
    if (!accel) return;
    key("apps"); putchar('[');
    if (IORegistryEntryCreateIterator(accel, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
        for (io_registry_entry_t e; (e = IOIteratorNext(it)); IOObjectRelease(e)) {
            char who[160] = ""; int pid = 0, at = 0; unsigned i = 0;
            CFTypeRef v = IORegistryEntryCreateCFProperty(e, CFSTR("IOUserClientCreator"), NULL, 0);
            if (v && CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString(v, who, sizeof who, kCFStringEncodingUTF8);
            if (v) CFRelease(v);
            if (sscanf(who, "pid %d, %n", &pid, &at) != 1 || !at || pid == getpid()) continue;
            while (i < n && seen[i] != pid) i++;
            if (i < n || n == 256) continue;
            seen[n++] = pid;
            printf("%s{\"pid\":%d,\"name\":", n > 1 ? "," : "", pid); text(who + at); putchar('}');
        }
        IOObjectRelease(it);
    }
    putchar(']'); IOObjectRelease(accel);
}

static bool report(void)
{
    first = true; putchar('{'); number("schema", 1);
    static NV0000_CTRL_SYSTEM_GET_BUILD_VERSION_V2_PARAMS ver; memset(&ver, 0, sizeof ver);
    open_part("driver"); key("name"); text("NVIDIA 580 with NVAccel");
    if (ask(client, NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION_V2, &ver, sizeof ver) && ver.driverVersionBuffer[0]) { key("version"); text(ver.driverVersionBuffer); }
    close_part();

    NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS name; memset(&name, 0, sizeof name); name.gpuNameStringFlags = NV2080_CTRL_GPU_GET_NAME_STRING_FLAGS_TYPE_ASCII;
    static NV2080_CTRL_BUS_GET_PCI_INFO_PARAMS pci; memset(&pci, 0, sizeof pci);
    static NV2080_CTRL_FB_GET_INFO_V2_PARAMS fb; memset(&fb, 0, sizeof fb);
    fb.fbInfoListSize = 2; fb.fbInfoList[0].index = NV2080_CTRL_FB_INFO_INDEX_TOTAL_RAM_SIZE; fb.fbInfoList[1].index = NV2080_CTRL_FB_INFO_INDEX_HEAP_FREE;
    const bool mem = ask(sub, NV2080_CTRL_CMD_FB_GET_INFO_V2, &fb, sizeof fb);
    const long total = mem ? (long)(fb.fbInfoList[0].data >> 10) : -1, left = mem ? (long)(fb.fbInfoList[1].data >> 10) : -1;
    open_part("card");
    if (ask(sub, NV2080_CTRL_CMD_BUS_GET_PCI_INFO, &pci, sizeof pci)) { key("pci"); printf("\"%04x:%04x\"", pci.pciDeviceId & 0xffff, pci.pciDeviceId >> 16); }
    if (ask(sub, NV2080_CTRL_CMD_GPU_GET_NAME_STRING, &name, sizeof name)) { char b[80]; snprintf(b, sizeof b, "NVIDIA %.64s", (const char *)name.gpuNameString.ascii); key("name"); text(b); }
    number("memory_mb", total); close_part();

    static NV00DE_SHARED_DATA s; memset(&s, 0, sizeof s);   /* all times 0 = invalid */
    if (map.address) memcpy(&s, map.address, sizeof s);
    const RUSD_TEMPERATURE *t = &s.temperatures[RUSD_TEMPERATURE_TYPE_GPU];
    int shown = 0; size_t n = sizeof shown;
    open_part("now"); load();
    if (good(t->lastModifiedTimestamp)) number("temperature_c", (t->temperature + 128) / 256);
    if (good(s.instPowerUsage.lastModifiedTimestamp)) { key("power_w"); printf("%.1f", s.instPowerUsage.info.instGpuPower / 1000.0); }
    if (good(s.clkPublicDomainInfos.lastModifiedTimestamp)) { number("core_mhz", s.clkPublicDomainInfos.info[0].targetClkMHz); number("memory_mhz", s.clkPublicDomainInfos.info[1].targetClkMHz); }
    if (mem && left <= total) number("memory_used_mb", total - left);
    if (good(s.perfCurrentPstate.lastModifiedTimestamp)) number("performance_level", s.perfCurrentPstate.currentPstate);
    if (!sysctlbyname("debug.nvaccel_iop_frames", &shown, &n, NULL, 0)) number("frames", shown);
    close_part();

    PowerLimit l;
    if (power_limit(&l, 0)) {
        open_part("limits"); number("power_min_w", (l.min + 999) / 1000); number("power_default_w", l.def / 1000); number("power_max_w", l.max / 1000);
        number("power_limit_w", l.now / 1000); close_part();
    } else if (good(s.powerLimitGpu.lastModifiedTimestamp)) { open_part("limits"); number("power_max_w", s.powerLimitGpu.info.enforcedmW / 1000); close_part(); }

    static NV2080_CTRL_BUS_GET_INFO_V2_PARAMS bus; memset(&bus, 0, sizeof bus);
    bus.busInfoListSize = 2; bus.busInfoList[0].index = NV2080_CTRL_BUS_INFO_INDEX_PCIE_GPU_LINK_CAPS; bus.busInfoList[1].index = NV2080_CTRL_BUS_INFO_INDEX_PCIE_GPU_LINK_CTRL_STATUS;
    if (ask(sub, NV2080_CTRL_CMD_BUS_GET_INFO_V2, &bus, sizeof bus)) {
        const NvU32 cap = bus.busInfoList[0].data, now = bus.busInfoList[1].data >> 16;   /* PCI Express: link capabilities; link status in the upper half */
        open_part("link"); number("generation", now & 0xf); number("lanes", now >> 4 & 0x3f); number("max_generation", cap & 0xf); number("max_lanes", cap >> 4 & 0x3f); close_part();
    }
    ecc(); settings(); apps(); puts("}");
    return !fflush(stdout) && !ferror(stdout);
}

int main(int argc, char **argv)
{
    const bool stream = argc == 2 && !strcmp(argv[1], "--stream");
    const bool set = argc == 3 && (!strcmp(argv[1], "--power-limit") || !strcmp(argv[1], "--boost"));
    if (argc > 1 && !stream && !set) { fprintf(stderr, "usage: gpu-status [--stream | --power-limit WATTS|default | --boost on|off]\n"); return 2; }
    if (!open_card()) { fprintf(stderr, "gpu-status: no running card\n"); return 1; }
    if (set) return change(argv[1], argv[2]);
    for (;;) {
        if (!report()) return 1;
        if (!stream) return 0;
        struct pollfd in = { .fd = STDIN_FILENO, .events = POLLIN };
        if (poll(&in, 1, 1000) > 0) { char b[64]; if (read(STDIN_FILENO, b, sizeof b) <= 0) return 0; }
    }
}
