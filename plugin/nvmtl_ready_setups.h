/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Drawing setups made ready ahead of time. The first time an animation plays after a start, the window server asks for its
 * pipelines one after another in the middle of a frame, and that frame is late. The window server uses the same ones on
 * every start, so each one's inputs (two SPIR-V modules and the fixed state, plain bytes) are kept on disk, and some time
 * after login they are built again in the background. A request with the same inputs then takes the finished one.
 * Only the window server; NVMTL_READY_SETUPS=0 leaves it out. Included by nvmtl_vk.c.
 */
#define NVMTL_READY_MAX 300                 /* the ones used last are kept */
#define NVMTL_READY_DELAY_S 12              /* login itself needs the processor */
typedef struct { uint8_t build[16]; uint32_t rt_bytes, vin_bytes, samples, has_vin; uint64_t vn, fn; nvk_rt rt; nvk_vertex_input vin; } nvmtl_ready_head;
static NSMutableDictionary<NSData *, NSValue *> *gReady; static NSMutableSet<NSData *> *gReadyAsked;
static os_unfair_lock gReadyLock = OS_UNFAIR_LOCK_INIT;

static int nvmtl_ready_on(void) {
    static int on; static dispatch_once_t once;
    dispatch_once(&once, ^{ const char *e = getenv("NVMTL_READY_SETUPS"), *me = getprogname();
        on = !(e && e[0] == '0') && me && !strcmp(me, "WindowServer") && nvmtl_plugin_build() != NULL; });
    return on;
}
static NSData *nvmtl_ready_key(const nvmtl_ready_head *h, const void *vs, const void *fs) {
    CC_SHA256_CTX c; unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Init(&c); CC_SHA256_Update(&c, h, sizeof *h); CC_SHA256_Update(&c, vs, (CC_LONG)h->vn); CC_SHA256_Update(&c, fs, (CC_LONG)h->fn); CC_SHA256_Final(d, &c);
    return [NSData dataWithBytes:d length:sizeof d];
}
static int nvmtl_ready_later(const char *a, const char *b) {    /* 1 when file a was used after file b */
    struct stat x, y; if (stat(a, &x)) return 0; if (stat(b, &y)) return 1;
    return x.st_mtimespec.tv_sec != y.st_mtimespec.tv_sec ? x.st_mtimespec.tv_sec > y.st_mtimespec.tv_sec : x.st_mtimespec.tv_nsec > y.st_mtimespec.tv_nsec;
}
static void nvmtl_ready_build_all(void) {
    NSString *dir = nvmtl_spvcache_dir(); if (!dir) return;
    NSMutableArray<NSString *> *files = [NSMutableArray array];
    for (NSString *n in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:NULL])
        if ([n rangeOfString:@".setup."].location != NSNotFound && [n hasSuffix:@".c3.spv"]) [files addObject:[dir stringByAppendingPathComponent:n]];
    [files sortUsingComparator:^NSComparisonResult(NSString *a, NSString *b) { return nvmtl_ready_later(a.fileSystemRepresentation, b.fileSystemRepresentation) ? NSOrderedAscending
        : nvmtl_ready_later(b.fileSystemRepresentation, a.fileSystemRepresentation) ? NSOrderedDescending : NSOrderedSame; }];
    unsigned made = 0, n = 0;
    for (NSString *f in files) @autoreleasepool {
        if (++n > NVMTL_READY_MAX) { unlink(f.fileSystemRepresentation); continue; }
        NSData *d = nvmtl_cache_read(f); nvmtl_ready_head h;
        if (d.length < sizeof h) continue;
        memcpy(&h, d.bytes, sizeof h);
        if (memcmp(h.build, nvmtl_plugin_build(), 16) || h.rt_bytes != sizeof h.rt || h.vin_bytes != sizeof h.vin) { unlink(f.fileSystemRepresentation); continue; }   /* another driver's */
        if (h.vn > 1u << 26 || h.fn > 1u << 26 || d.length != sizeof h + h.vn + h.fn || h.rt.ncol > NVMTL_NCOL) continue;
        const uint8_t *vs = (const uint8_t *)d.bytes + sizeof h, *fs = vs + h.vn; NSData *key = nvmtl_ready_key(&h, vs, fs);
        os_unfair_lock_lock(&gReadyLock); const BOOL asked = [gReadyAsked containsObject:key]; os_unfair_lock_unlock(&gReadyLock);
        if (asked) continue;
        const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); nvk_pipeline p; memset(&p, 0, sizeof p);
        if (!nvmtl_vk_pipeline_create_rt_now(vs, h.vn, fs, h.fn, &h.rt, h.has_vin ? &h.vin : NULL, h.samples, NULL, &p)) {
            os_unfair_lock_lock(&gReadyLock); gReady[key] = [NSValue valueWithBytes:&p objCType:@encode(uint8_t[sizeof(nvk_pipeline)])]; os_unfair_lock_unlock(&gReadyLock); made++;
        }
        /* at a normal priority, so that nobody waits long for a lock it holds, but only a quarter of the time */
        uint64_t rest = 3 * (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t); if (rest > 100000000ull) rest = 100000000ull;
        struct timespec ts = { 0, (long)rest }; nanosleep(&ts, NULL);
    }
    nvlog("ready setups: %u built ahead of time from %lu kept", made, (unsigned long)files.count);
}
/* The plugin's one way to a render pipeline. */
int nvmtl_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin, uint32_t samples,
                                const nvk_tess_desc *td, void *out)
{
    if (td || !rt || !vs || !fs || !nvmtl_ready_on()) return nvmtl_vk_pipeline_create_rt_now(vs, vn, fs, fn, rt, vin, samples, td, out);
    static dispatch_once_t once;
    dispatch_once(&once, ^{ gReady = [NSMutableDictionary new]; gReadyAsked = [NSMutableSet new];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NVMTL_READY_DELAY_S * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ nvmtl_ready_build_all(); }); });
    nvmtl_ready_head h; memset(&h, 0, sizeof h);
    memcpy(h.build, nvmtl_plugin_build(), 16); h.rt_bytes = sizeof h.rt; h.vin_bytes = sizeof h.vin; h.samples = samples; h.vn = vn; h.fn = fn; h.rt = *rt;
    if (vin) { h.has_vin = 1; memcpy(&h.vin, vin, sizeof h.vin); }
    NSData *key = nvmtl_ready_key(&h, vs, fs);
    os_unfair_lock_lock(&gReadyLock);
    NSValue *v = gReady[key]; if (v) [gReady removeObjectForKey:key];
    const BOOL again = [gReadyAsked containsObject:key]; [gReadyAsked addObject:key];
    os_unfair_lock_unlock(&gReadyLock);
    int r = 0;
    if (v) [v getValue:out size:sizeof(nvk_pipeline)]; else r = nvmtl_vk_pipeline_create_rt_now(vs, vn, fs, fn, rt, vin, samples, td, out);
    if (r || again) return r;
    NSString *file = nvmtl_spvcache_path_digest(key.bytes, @"setup");
    if (!file) return r;
    if (v || !access(file.fileSystemRepresentation, F_OK)) { nvmtl_cache_touch(file); return r; }
    NSMutableData *d = [NSMutableData dataWithBytes:&h length:sizeof h]; [d appendBytes:vs length:vn]; [d appendBytes:fs length:fn];
    nvmtl_cache_io(^{ (void)nvmtl_cache_write(file, d); });
    return r;
}
