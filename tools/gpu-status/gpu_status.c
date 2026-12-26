// SPDX-License-Identifier: GPL-3.0-only
/* gpu-status: what the card is doing, as JSON, for the control app. It only reads, and needs no special rights.
 *   gpu-status             one object
 *   gpu-status --stream    one object a line, once a second, until its input closes
 * The format belongs to the app, not to one driver: another driver ships its own gpu-status that prints the same keys. A value
 * the driver does not have is left out, and the app then does not show it. Keys are only ever added; "schema" changes otherwise.
 *   schema   1
 *   driver   name, version
 *   card     pci "vendor:device", name, memory_mb
 *   now      load, memory_load, encode, decode (percent), temperature_c, power_w, core_mhz, memory_mhz, memory_used_mb,
 *            fan_percent, fan_rpm, performance_level (0 is the fastest), frames (pictures shown since the start; only grows)
 *   limits   power_min_w, power_default_w, power_max_w
 *   link     generation, lanes, max_generation, max_lanes (PCI Express)
 *   apps     [pid, name]: programs that have the card open
 *   ecc      on, corrected, uncorrected: error correction of the memories, and the errors since the card started
 *   settings the switches that legacyrm_desktop.sh set changes, true or false
 * This one is for NVRMLegacy (Kepler to Pascal, sysctl debug.nvrml_status) with NVAccel.
 * build: clang -O2 -Wall -framework IOKit -framework CoreFoundation -o gpu-status gpu_status.c */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void put_text(const char *s)
{
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { putchar('\\'); putchar(*s); }
        else if ((unsigned char)*s < 0x20) printf("\\u%04x", *s);
        else putchar(*s);
    }
    putchar('"');
}

static bool first;
static void key(const char *k) { printf("%s\"%s\":", first ? "" : ",", k); first = false; }
static void number(const char *k, long v) { if (v >= 0) { key(k); printf("%ld", v); } }

// the value of one key of the driver's status line, or -1
static long field(const char *line, const char *k)
{
    const size_t n = strlen(k);
    for (const char *p = strchr(line, ' '); p; p = strchr(p + 1, ' '))
        if (!strncmp(p + 1, k, n) && p[1 + n] == '=') return strtol(p + 2 + n, NULL, 10);
    return -1;
}

static long cf_number(CFTypeRef v)
{
    long long n = -1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberLongLongType, &n);
    else if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength(v) >= 4) { UInt32 w; memcpy(&w, CFDataGetBytePtr(v), 4); n = w; }
    return (long)n;
}

static void cf_text(CFTypeRef v, char *b, size_t cap)
{
    b[0] = 0;
    if (!v) return;
    if (CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString(v, b, (CFIndex)cap, kCFStringEncodingUTF8);
    else if (CFGetTypeID(v) == CFDataGetTypeID()) {
        const size_t n = (size_t)CFDataGetLength(v) < cap - 1 ? (size_t)CFDataGetLength(v) : cap - 1;
        memcpy(b, CFDataGetBytePtr(v), n); b[n] = 0;
    }
}

static CFTypeRef property(io_registry_entry_t e, CFStringRef k) { return IORegistryEntryCreateCFProperty(e, k, NULL, 0); }
static long number_of(io_registry_entry_t e, CFStringRef k) { CFTypeRef v = property(e, k); const long n = cf_number(v); if (v) CFRelease(v); return n; }

// Everyone with a connection to the accelerator, once each. macOS writes "pid 201, WindowServer".
static void apps(io_service_t accel)
{
    io_iterator_t it = 0;
    int seen[256]; unsigned n = 0;
    key("apps"); putchar('[');
    if (IORegistryEntryCreateIterator(accel, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
        for (io_registry_entry_t e; (e = IOIteratorNext(it)); IOObjectRelease(e)) {
            char who[160];
            CFTypeRef v = property(e, CFSTR("IOUserClientCreator"));
            cf_text(v, who, sizeof who);
            if (v) CFRelease(v);
            int pid = 0, at = 0;
            if (sscanf(who, "pid %d, %n", &pid, &at) != 1 || !at || pid == getpid()) continue;
            unsigned i = 0;
            while (i < n && seen[i] != pid) i++;
            if (i < n || n == 256) continue;
            seen[n++] = pid;
            printf("%s{\"pid\":%d,\"name\":", n > 1 ? "," : "", pid); put_text(who + at); putchar('}');
        }
        IOObjectRelease(it);
    }
    putchar(']');
}

static void driver_version(char *b, size_t cap)
{
    b[0] = 0;
    CFURLRef u = CFURLCreateWithFileSystemPath(NULL, CFSTR("/Library/Extensions/NVDAResmanWeb.kext"), kCFURLPOSIXPathStyle, true);
    CFDictionaryRef d = u ? CFBundleCopyInfoDictionaryInDirectory(u) : NULL;
    if (d) {                                                 // "NVDAResmanWeb 10.33.0 387.10.10.10.40.140": the last word
        cf_text(CFDictionaryGetValue(d, CFSTR("CFBundleGetInfoString")), b, cap);
        CFRelease(d);
        const char *last = strrchr(b, ' ');
        if (last) memmove(b, last + 1, strlen(last));
    }
    if (u) CFRelease(u);
}

// The video codecs leave out what /usr/local/etc/nvencvt.conf names, whatever the value; they ignore a file that is not root's.
static void settings(const char *line)
{
    static const char *const names[3][2] = { { "h264_encoder", "NVENCVT_NO_H264=" }, { "hevc_encoder", "NVENCVT_NO_HEVC=" }, { "video_decoder", "NVENCVT_NO_DEC=" } };
    bool off[3] = { false, false, false };
    char row[256]; struct stat st;
    FILE *f = fopen("/usr/local/etc/nvencvt.conf", "r");
    if (f && fstat(fileno(f), &st) == 0 && st.st_uid == 0 && !(st.st_mode & 022))
        while (fgets(row, sizeof row, f)) for (int i = 0; i < 3; i++) if (!strncmp(row, names[i][1], strlen(names[i][1]))) off[i] = true;
    if (f) fclose(f);
    key("settings"); first = true; putchar('{');
    for (int i = 0; i < 3; i++) { key(names[i][0]); fputs(off[i] ? "false" : "true", stdout); }
    bool limit = false;                                      // the last line for a name counts, as in the plugin
    if ((f = fopen("/Library/GPUBundles/nvmtl/nvrm610.conf", "r"))) {
        while (fgets(row, sizeof row, f)) if (!strncmp(row, "NVMTL_FPS_ADAPT=", 16)) limit = row[16] == '1';
        fclose(f);
    }
    key("frame_limit"); fputs(limit ? "true" : "false", stdout);
    if (field(line, "boost") >= 0) { key("boost"); fputs(field(line, "boost") ? "true" : "false", stdout); }
    putchar('}'); first = false;
}

static int report(void)
{
    char line[512] = "", text[160];
    size_t n = sizeof line - 1;
    const bool have = sysctlbyname("debug.nvrml_status", line, &n, NULL, 0) == 0 && !strncmp(line, "v=1", 3);
    io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    io_registry_entry_t pci = 0;
    if (accel) IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci);
    first = true; putchar('{'); number("schema", 1);
    key("driver"); first = true; putchar('{'); key("name"); put_text("NVIDIA 387 with NVAccel");
    driver_version(text, sizeof text); if (text[0]) { key("version"); put_text(text); }
    putchar('}'); first = false;
    if (pci) {
        const long ven = number_of(pci, CFSTR("vendor-id")), dev = number_of(pci, CFSTR("device-id"));
        key("card"); first = true; putchar('{');
        if (ven >= 0 && dev >= 0) { key("pci"); printf("\"%04lx:%04lx\"", ven & 0xffff, dev & 0xffff); }
        CFTypeRef v = property(pci, CFSTR("model")); cf_text(v, text, sizeof text); if (v) CFRelease(v);
        if (text[0]) { key("name"); put_text(text); }
        number("memory_mb", field(line, "vram")); putchar('}'); first = false;
    }
    if (have || accel) {
        long total = field(line, "vram"), left = field(line, "vramfree"), mw = field(line, "mw"), hot = -1;
        CFTypeRef st = accel ? property(accel, CFSTR("PerformanceStatistics")) : NULL;
        if (st && CFGetTypeID(st) == CFDictionaryGetTypeID()) hot = cf_number(CFDictionaryGetValue(st, CFSTR("Temperature(C)")));
        if (st) CFRelease(st);
        int shown = 0; n = sizeof shown;
        key("now"); first = true; putchar('{');
        number("load", field(line, "load")); number("memory_load", field(line, "memload")); number("encode", field(line, "enc")); number("decode", field(line, "dec"));
        number("temperature_c", hot); if (mw >= 0) { key("power_w"); printf("%.1f", mw / 1000.0); }
        number("core_mhz", field(line, "gfx")); number("memory_mhz", field(line, "mem")); if (total >= 0 && left >= 0) number("memory_used_mb", total - left);
        number("performance_level", field(line, "pstate"));
        // every picture that the desktop finished; iop_ok has only those that were also copied to the screen of the VM
        if (sysctlbyname("debug.nvaccel_iop_frames", &shown, &n, NULL, 0) == 0) number("frames", shown);
        putchar('}'); first = false;
    }
    if (field(line, "mwmax") >= 0) {
        key("limits"); first = true; putchar('{'); number("power_min_w", field(line, "mwmin") / 1000); number("power_default_w", field(line, "mwdef") / 1000);
        number("power_max_w", field(line, "mwmax") / 1000);
        if (field(line, "mwlim") >= 0) number("power_limit_w", field(line, "mwlim") / 1000);
        putchar('}'); first = false;
    }
    if (field(line, "gen") >= 0) {
        key("link"); first = true; putchar('{'); number("generation", field(line, "gen")); number("lanes", field(line, "lanes"));
        number("max_generation", field(line, "maxgen")); number("max_lanes", field(line, "maxlanes")); putchar('}'); first = false;
    }
    if (field(line, "ecc") >= 0) {
        key("ecc"); first = true; putchar('{'); key("on"); fputs(field(line, "ecc") ? "true" : "false", stdout);
        number("corrected", field(line, "eccfixed")); number("uncorrected", field(line, "eccbad")); putchar('}'); first = false;
    }
    if (accel) { settings(line); apps(accel); }
    puts("}");
    if (pci) IOObjectRelease(pci);
    if (accel) IOObjectRelease(accel);
    return fflush(stdout) || ferror(stdout) ? 1 : 0;
}

int main(int argc, char **argv)
{
    const bool stream = argc == 2 && !strcmp(argv[1], "--stream");
    if (argc > 1 && !stream) { fprintf(stderr, "usage: gpu-status [--stream]\n"); return 2; }
    for (;;) {
        if (report()) return 1;
        if (!stream) return 0;
        struct pollfd in = { .fd = STDIN_FILENO, .events = POLLIN };
        if (poll(&in, 1, 1000) > 0) { char b[64]; if (read(STDIN_FILENO, b, sizeof b) <= 0) return 0; }
    }
}
