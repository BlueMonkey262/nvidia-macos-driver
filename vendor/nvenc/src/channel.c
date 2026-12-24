// channel.c: see channel.h.
#include "channel.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "class/cl0002.h"
#include "class/clc56f.h"
#include "class/clc361.h"
#include "class/clc561.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrla06f/ctrla06fgpfifo.h"
#include "ctrl/ctrl906f.h"
#include "ctrl/ctrl2080/ctrl2080gpu.h"
#include "class/cl2080_notification.h"
#include "ctrl/ctrlc36f.h"

#define CHK(x) do { NV_STATUS s_ = (x); if (s_) { fprintf(stderr, "chan: %s -> 0x%x\n", #x, s_); return s_; } } while (0)

// The 387 RM numbers its engines differently from the SDK, so the engine is the nth one whose class list has objClass.
static NvU32 legacy_engine(Rm *rm, NvU32 objClass, NvU32 nth)
{
    NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS l = { 0 };
    if (rm_ctrl(rm, rm->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, &l, sizeof l)) return 0;
    for (NvU32 i = 0; i < l.engineCount; i++) {
        NvU32 cls[64] = { 0 }; NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS p = { .engineType = l.engineList[i], .numClasses = 64, .classList = (NvP64)cls };
        if (rm_ctrl(rm, rm->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST, &p, sizeof p)) continue;
        for (NvU32 k = 0; k < p.numClasses; k++) if (cls[k] == objClass) { if (!nth--) return l.engineList[i]; break; }
    }
    return 0;
}

// Pascal: the channel's registers (GPPut, GPGet) are the channel object's own page and the host watches GPPut itself.
static NV_STATUS chan_create_legacy(Rm *rm, Chan *c, NvU32 nth, NvU32 objClass, void *objParams)
{
    c->entries = 512;
    CHK(rm_mem_alloc(rm, &c->notifier, 0x1000, 0x1000, true, true, true));
    CHK(rm_mem_alloc(rm, &c->gpfifo, 0x1000, 0x1000, true, true, true));
    CHK(rm_mem_alloc(rm, &c->push, 0x10000, 0x1000, true, true, true));
    memset(c->notifier.cpu, 0, c->notifier.size); memset(c->gpfifo.cpu, 0, c->gpfifo.size);
    c->cur = c->segStart = c->push.cpu; c->end = (NvU32 *)c->push.cpu + c->push.size / 4;
    const NvU32 engine = c->engine = legacy_engine(rm, objClass, nth);
    if (!engine) { fprintf(stderr, "chan: no engine %u with class 0x%x\n", nth, objClass); return NV_ERR_INVALID_CLASS; }
    NV_CONTEXT_DMA_ALLOCATION_PARAMS cd = { .flags = DRF_DEF(OS03, _FLAGS, _MAPPING, _KERNEL) | DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
                                           .hMemory = c->notifier.hPhys, .limit = c->notifier.size - 1 };
    c->hCtxDma = rm_handle(rm);
    CHK(rm_alloc(rm, rm->device, c->hCtxDma, NV01_CONTEXT_DMA, &cd));
    NV_CHANNEL_ALLOC_PARAMS cp = { .hObjectError = c->hCtxDma, .hObjectBuffer = rm->hWholeDma, .gpFifoOffset = c->gpfifo.gpu, .gpFifoEntries = c->entries };
    c->hChannel = rm_handle(rm);
    CHK(rm_alloc(rm, rm->device, c->hChannel, rm_class(rm, RM_CLS_CHANNEL), &cp));
    c->hObject = rm_handle(rm);
    // the 387 RM's decoder block is two words, without engineInstance, and it refuses any other size (0x1f)
    NvU32 dec[2] = { sizeof dec, 0 };
    CHK(rm_alloc(rm, c->hChannel, c->hObject, objClass, (objClass & 0xff) == 0xb0 ? dec : objParams));
    NVA06F_CTRL_BIND_PARAMS bp = { .engineType = engine };
    CHK(rm_ctrl(rm, c->hChannel, NVA06F_CTRL_CMD_BIND, &bp, sizeof bp));
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS sp = { .bEnable = NV_TRUE };
    CHK(rm_ctrl(rm, c->hChannel, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sp, sizeof sp));
    CHK(rm_map_cpu(rm, rm->device, c->hChannel, 0x200, true, &c->regsMap, &c->regs));
    return NV_OK;
}

static volatile AmpereAControlGPFifo *chan_regs(Chan *c) { return c->regs ? c->regs : c->userd.cpu; }

NV_STATUS chan_create(Rm *rm, Chan *c, NvU32 engineType, NvU32 objClass, void *objParams)
{
    memset(c, 0, sizeof *c); c->rm = rm; c->entries = 0x8000;
    c->usermodeMap.fd = -1;
    if (rm->legacy) return chan_create_legacy(rm, c, engineType > NV2080_ENGINE_TYPE_NVENC0 && engineType <= NV2080_ENGINE_TYPE_NVENC2 ? engineType - NV2080_ENGINE_TYPE_NVENC0
                                                         : (objClass & 0xff) == 0xb5 ? engineType - NV2080_ENGINE_TYPE_COPY0 : 0, objClass, objParams);
    // doorbell page (usermode class): writing a channel's work-submit token there makes the host fetch GPPut
    c->hUsermode = rm_handle(rm);
    CHK(rm_alloc(rm, rm->subdevice, c->hUsermode, rm_class(rm, RM_CLS_USERMODE), NULL));   // Turing / Ampere / Ada: same page layout
    void *um; CHK(rm_map_cpu(rm, rm->subdevice, c->hUsermode, 4096, false, &c->usermodeMap, &um));
    c->doorbell = (volatile NvU32 *)((NvU8 *)um + NVC361_NOTIFY_CHANNEL_PENDING);

    CHK(rm_mem_alloc(rm, &c->notifier, 0x1000, 0x1000, true, true, true));     // error + work-submit-token notifiers
    CHK(rm_mem_alloc(rm, &c->userd, 0x80000, 0x10000, false, true, true));     // channel control (GPPut/GPGet), as NVK
    CHK(rm_mem_alloc(rm, &c->gpfifo, c->entries * 8, 0x1000, true, true, true));
    CHK(rm_mem_alloc(rm, &c->push, 0x10000, 0x1000, true, true, true));
    c->cur = c->segStart = c->push.cpu;
    c->end = (NvU32 *)c->push.cpu + c->push.size / 4;

    NV_CONTEXT_DMA_ALLOCATION_PARAMS cd = { .flags = DRF_DEF(OS03, _FLAGS, _MAPPING, _KERNEL) | DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
                                           .hMemory = c->notifier.hPhys, .offset = 0, .limit = c->notifier.size - 1 };
    c->hCtxDma = rm_handle(rm);
    CHK(rm_alloc(rm, rm->device, c->hCtxDma, NV01_CONTEXT_DMA, &cd));

    NV_CHANNEL_ALLOC_PARAMS cp = { .hObjectError = c->hCtxDma, .gpFifoOffset = c->gpfifo.gpu, .gpFifoEntries = c->entries,
                                   .hVASpace = rm->vaspace, .hUserdMemory = { c->userd.hPhys }, .userdOffset = { 0 },
                                   .engineType = engineType };
    c->hChannel = rm_handle(rm);
    CHK(rm_alloc(rm, rm->device, c->hChannel, rm_class(rm, RM_CLS_CHANNEL), &cp));   // same GPFIFO / method format since Volta
    NVA06F_CTRL_BIND_PARAMS bp = { .engineType = engineType };
    CHK(rm_ctrl(rm, c->hChannel, NVA06F_CTRL_CMD_BIND, &bp, sizeof bp));
    c->hObject = rm_handle(rm);
    CHK(rm_alloc(rm, c->hChannel, c->hObject, objClass, objParams));
    NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS sp = { .bEnable = NV_TRUE };
    CHK(rm_ctrl(rm, c->hChannel, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sp, sizeof sp));
    NVC36F_CTRL_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX_PARAMS np = { .index = NV_CHANNELGPFIFO_NOTIFICATION_TYPE_WORK_SUBMIT_TOKEN };
    CHK(rm_ctrl(rm, c->hChannel, NVC36F_CTRL_CMD_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX, &np, sizeof np));
    NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS tp = { 0 };
    CHK(rm_ctrl(rm, c->hChannel, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &tp, sizeof tp));
    c->token = tp.workSubmitToken;
    return NV_OK;
}

void chan_destroy(Chan *c)
{
    Rm *rm = c->rm; if (!rm) return;
    if (c->regs) rm_unmap_cpu(rm, &c->regsMap);
    if (c->hChannel) rm_free(rm, rm->device, c->hChannel);
    if (c->hCtxDma) rm_free(rm, rm->device, c->hCtxDma);
    rm_mem_free(rm, &c->push); rm_mem_free(rm, &c->gpfifo); rm_mem_free(rm, &c->userd); rm_mem_free(rm, &c->notifier);
    if (c->usermodeMap.conn) rm_unmap_cpu(rm, &c->usermodeMap);
    if (c->hUsermode) rm_free(rm, rm->subdevice, c->hUsermode);
    memset(c, 0, sizeof *c);
}

void chan_mthd(Chan *c, int subch, NvU32 mthd, int count, ...)
{
    // The push buffer is reused only once the host has fetched it. A channel that stops fetching (a fault, a lost
    // GPU) must not make the next pictures write past the mapping: drop the method and fail the submission.
    if (count < 0 || c->overflow || (size_t)(c->end - c->cur) < (size_t)count + 1) { c->overflow = true; return; }
    *c->cur++ = DRF_NUM(C56F, _DMA, _SEC_OP, NVC56F_DMA_SEC_OP_INC_METHOD) | DRF_NUM(C56F, _DMA, _METHOD_COUNT, count) |
                DRF_NUM(C56F, _DMA, _METHOD_SUBCHANNEL, subch) | DRF_NUM(C56F, _DMA, _METHOD_ADDRESS, mthd >> 2);
    va_list ap; va_start(ap, count);
    for (int i = 0; i < count; i++) *c->cur++ = va_arg(ap, NvU32);
    va_end(ap);
}

NV_STATUS chan_submit(Chan *c)
{
    NvU64 va = c->push.gpu + (NvU64)((NvU8 *)c->segStart - (NvU8 *)c->push.cpu);
    NvU32 dwords = (NvU32)(c->cur - c->segStart);
    if (c->overflow) { fprintf(stderr, "chan: push buffer full (the channel stopped fetching): not submitted\n"); return NV_ERR_INSUFFICIENT_RESOURCES; }
    if (!dwords) return NV_OK;
    c->settled = false;
    NvU32 *e = (NvU32 *)c->gpfifo.cpu + 2 * c->gpPut;
    e[0] = DRF_NUM(C56F, _GP_ENTRY0, _GET, (NvU32)va >> 2);
    e[1] = DRF_NUM(C56F, _GP_ENTRY1, _GET_HI, (NvU32)(va >> 32)) | DRF_NUM(C56F, _GP_ENTRY1, _LENGTH, dwords);
    c->gpPut = (c->gpPut + 1) % c->entries;
    c->segStart = c->cur;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    chan_regs(c)->GPPut = c->gpPut;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (c->doorbell) *c->doorbell = c->token;
    return NV_OK;
}

bool chan_rewind(Chan *c)
{
    // the push buffer is linear: start over once the channel has fetched everything (GPGet == GPPut)
    if (c->cur != c->segStart || (!c->settled && chan_gpget(c) != c->gpPut)) return false;
    c->cur = c->segStart = c->push.cpu;
    return true;
}

void chan_done(Chan *c) { c->settled = true; }

NV_STATUS chan_reset(Chan *c)
{
    struct { NvU32 engine, subdevice; } r = { c->engine, 0 };   // the 387 RM's block has no reason
    if (!c->regs || !c->engine) return NV_ERR_NOT_SUPPORTED;
    const NV_STATUS st = rm_ctrl(c->rm, c->hChannel, NV906F_CTRL_CMD_RESET_CHANNEL, &r, sizeof r);
    if (st) return st;
    c->gpPut = 0;                                                // the RM starts the ring over
    memset(c->notifier.cpu, 0, c->notifier.size);                // it notes the reset as an error
    return NV_OK;
}

NvU32 chan_resets(Chan *c, bool *busy)
{
    NvU32 n[2] = { 0, 0 };
    if (rm_ctrl(c->rm, c->hChannel, 0x4e4d0001, n, sizeof n)) n[0] = n[1] = 0;   // NVRMLegacy.cpp: kCtrlDecoderResets
    *busy = n[0] != n[1];
    return n[0];
}

NvU32 chan_gpget(Chan *c) { return chan_regs(c)->GPGet; }
NvU32 chan_error(Chan *c) { return ((volatile NvNotification *)c->notifier.cpu)[0].status; }

NV_STATUS chan_fault(Chan *c, NvU64 *addr, NvU32 *type, char str[32])
{
    NV906F_CTRL_GET_MMU_FAULT_INFO_PARAMS p = { 0 };
    NV_STATUS st = rm_ctrl(c->rm, c->hChannel, NV906F_CTRL_CMD_GET_MMU_FAULT_INFO, &p, sizeof p);
    *addr = ((NvU64)p.addrHi << 32) | p.addrLo; *type = p.faultType;
    memcpy(str, p.faultString, 32); str[31] = 0;
    return st;
}

size_t chan_push_used(Chan *c) { return (size_t)((NvU8 *)c->cur - (NvU8 *)c->push.cpu); }
