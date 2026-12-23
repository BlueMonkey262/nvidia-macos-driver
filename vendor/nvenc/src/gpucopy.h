// gpucopy.h: the copy engine, for decoders whose pictures stay in video memory (Pascal through NVRMLegacy). NVDEC fetches
// every reference picture again and again; over PCIe that took 25 ms per 4K B picture on a Tesla P100. The finished picture is
// turned from the engine's tiles into rows by the copy engine, in system memory the CPU can read quickly.
#pragma once
#include "rm.h"
#include "channel.h"

enum { GPUCOPY_TARGETS = 12 };
typedef struct {
    Rm *rm; Chan chan; RmMem stage, sem; NvU32 val;
    struct { const void *owner; uint8_t *base; size_t size; RmMem mem; NvU32 used; } t[GPUCOPY_TARGETS];   // buffers the GPU writes itself
    int cur;                                                     // the one the next picture goes to, -1 = none
    NvU32 clock; bool refused;
} GpuCopy;
typedef struct { const RmMem *src; size_t pitch, rows; size_t x, y, width, height; uint8_t *dst; size_t stride; } GpuPlane;   // sizes in bytes and rows

int  gpucopy_open(GpuCopy *g, Rm *rm, size_t stageBytes);        // stageBytes: the largest picture, both planes; 0 = ok
void gpucopy_close(GpuCopy *g);
int  gpucopy_clear(GpuCopy *g, const RmMem *m);                  // fill with zeroes
int  gpucopy_planes(GpuCopy *g, const GpuPlane *p, int n);       // NVDEC's tiles (gob_height 0) to rows; 0 = ok
// The next picture's planes lie in this buffer (owner: the CoreFoundation object that keeps it, an IOSurface; it is retained while
// the GPU knows its pages). gpucopy_planes then has the GPU write there instead of copying with the CPU.
void gpucopy_target(GpuCopy *g, const void *owner, void *base, size_t size);
// Wait until *p == want: a short spin, then sleeps, so that a waiting decoder does not keep a CPU core busy. False after 1 s.
bool gpu_wait32(volatile NvU32 *p, NvU32 want);
