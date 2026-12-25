// gpucopy.h: the copy engine, for decoders whose pictures stay in video memory (Pascal through NVRMLegacy). NVDEC fetches
// every reference picture again and again; over PCIe that took 25 ms per 4K B picture on a Tesla P100. The finished picture is
// turned from the engine's tiles into rows by the copy engine, in system memory the CPU can read quickly.
#pragma once
#include "rm.h"
#include "channel.h"

enum { GPUCOPY_TARGETS = 12 };
typedef struct {
    Rm *rm; Chan chan; RmMem stage, sem; NvU32 val;
    struct { const void *owner; uint8_t *base; size_t size; RmMem mem; NvU32 used; NvU64 src; } t[GPUCOPY_TARGETS];   // buffers the GPU writes itself
    int cur;                                                     // the one the next picture goes to, -1 = none
    NvU32 clock; bool refused;
    int cardMiss; bool wrote;                                    // surfaces in a row without video memory; the last picture went to its target
} GpuCopy;
typedef struct { const RmMem *src; size_t pitch, rows; size_t x, y, width, height; uint8_t *dst; size_t stride; } GpuPlane;   // sizes in bytes and rows

// stageBytes: the largest picture, both planes; ce: the copy engine by its number; 0 = ok
int  gpucopy_open(GpuCopy *g, Rm *rm, size_t stageBytes, NvU32 ce);
void gpucopy_close(GpuCopy *g);
int  gpucopy_clear(GpuCopy *g, const RmMem *m);                  // fill with zeroes
int  gpucopy_planes(GpuCopy *g, const GpuPlane *p, int n);       // NVDEC's tiles (gob_height 0) to rows; 0 = ok
// The other way: rows in video memory to the encoder's tiles. 0 = ok
typedef struct { NvU64 src; size_t stride, width, height; NvU64 dst; size_t pitch, rows; } GpuTile;   // GPU addresses, sizes in bytes and rows
int  gpucopy_tile(GpuCopy *g, const GpuTile *p, int n);
// The next picture's planes lie in this buffer (owner: the CoreFoundation object that keeps it, an IOSurface; it is retained while
// the GPU knows its pages). gpucopy_planes then has the GPU write there instead of copying with the CPU.
void gpucopy_target(GpuCopy *g, const void *owner, void *base, size_t size);
// The same with the video memory of an IOSurface, where the Metal plugin draws from: no picture crosses the bus. src != 0 marks
// such a target. False: not possible now, use gpucopy_target. After the copy the caller checks `wrote` and marks the surface.
struct __IOSurface;
bool gpucopy_surface(GpuCopy *g, struct __IOSurface *s);
// Wait until *p == want: a short spin, then sleeps, so that a waiting decoder does not keep a CPU core busy. False after 1 s.
bool gpu_wait32(volatile NvU32 *p, NvU32 want);
bool gpu_wait32_for(volatile NvU32 *p, NvU32 want, double ms);
