/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#define NVRM_ESC_SURF_VRAM     0xE2u
#define NVRM_ESC_SURF_DIRTY    0xE3u
#define NVRM_SURFSHARE_VERSION 2u
/* NVRM_ESC_SURF_DIRTY with this plane bit is a WindowServer completion mark (bit 0: 1 pending, 0 ready), not a dirty plane */
#define NVRM_SS_PLANE_GPU_MARK 0x80000000u
/* A "ready" mark (bit 0 clear) may say where the time went, in ms, 511 = that or more: bits 1-9 the GPU ran, 10-18 from the
 * commit to the GPU's start, 19-27 from the GPU's end to this mark. All 0 = not said; a kernel that does not know them ignores them. */
/* A "pending" mark (bit 0 set) carries the drawing's number in bits 1-27 (0 = not numbered). With NVRM_SS_MARK_OLDEST as well it
 * announces nothing new: some drawings of the surface have ended, and the number is that of the oldest one still going on. A
 * kernel that does not know it sees one more pending mark on a surface that is pending anyway. */
#define NVRM_SS_MARK_OLDEST 0x10000000u
#define NVRM_SS_MARK_NUMBER(plane) ((plane) >> 1 & 0x07ffffffu)
#define NVRM_SS_MARK_AFTER(a, b) ((((a) - (b)) & 0x07ffffffu) - 1u < 0x03ffffffu)   /* number a is later than b; they wrap */
#define NVRM_SS_MARK_TIMES(ran, queued, late) (((ran) & 511u) << 1 | ((queued) & 511u) << 10 | ((late) & 511u) << 19)
/* NVRM_ESC_SURF_DIRTY with this plane bit gives up with NVRM_SS_BUSY instead of waiting for the accelerator lock
 * (accelerators that publish NVAccelSurfaceWait) */
#define NVRM_SS_PLANE_TRYLOCK  0x40000000u
/* NVRM_ESC_SURF_DIRTY with this plane bit: the CPU wrote the surface after its video memory was copied out. What it changed
 * is sent back, and 0 means the video memory is now as new as the pages. Any other answer: nothing was promised, the caller
 * uploads the whole surface. Older kernels answer NVRM_SS_NO_CACHE. */
#define NVRM_SS_PLANE_CHANGED  0x20000000u
/* NVRM_ESC_SURF_VRAM with this in pad: a video encoder reads the picture. Pictures of a screen's size, many a second, mean that
 * the desktop is being streamed (NVAccel then copies the machine's own screen less often). Older kernels do not look at pad. */
#define NVRM_SS_PAD_ENCODER    1u
#define NVRM_SS_BAD_VERSION   0x80000001u
#define NVRM_SS_OFF           0x80000002u
#define NVRM_SS_NO_SURFACE    0x80000003u
#define NVRM_SS_NO_CACHE      0x80000004u
#define NVRM_SS_NO_VRAM       0x80000005u
#define NVRM_SS_TOO_SMALL     0x80000006u
#define NVRM_SS_BUSY          0x80000007u
struct NVRMSurfShareEsc {
    unsigned int version;
    unsigned int surfaceID;
    unsigned int plane;
    unsigned int hClient;
    unsigned int hSrcClient;
    unsigned int hSrcMemory;
    unsigned int status;
    unsigned int pad;
    unsigned long long size;
};

#ifdef NVRM_SS_KERNEL_ABI
#define NVACCEL_SS_FN   "nvSurfVram"
#define NVRM_SS_FN_PAGEOFF "nvSurfPageoff"
#define NVRM_SS_FN_PAGEON "nvSurfPageon"
#define NVRM_SS_FN_RM   "nvSurfShareRm"
#define NVRM_SS_RM_VERSION 2u
enum { NVRM_SS_RM_SHARE_KAPI = 5 };
struct NVRMSurfShareRm {
    unsigned int version, op;
    void *kapiDevice, *kapiMemory;
    unsigned int target;
    unsigned int hClient, hObject;
    unsigned int status;
};
struct NVRMSurfPageoff {
    unsigned int version;
    unsigned int status;
    void *kapiDevice, *kapiMemory;
    const unsigned long long *pages;
    unsigned long long pageCount;
    unsigned long long length;
    unsigned long long usec;
};
struct nvsd_run;
/* Pieces of `from` (a picture in kernel memory) into the same places of the video memory. */
struct NVRMSurfPageon {
    unsigned int version;
    unsigned int status;
    void *kapiDevice, *kapiMemory;
    const unsigned char *from;
    const struct nvsd_run *runs;
    unsigned long long runCount;
    unsigned long long length;
};
#endif
