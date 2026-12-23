/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvv_port580.cpp: the operating system functions branch 580 of the driver core calls and branch 620 no longer has, and the parts of
 * NVRM that need the open source core or a display engine. A Tesla V100 has no display engine at all, so there is no NVKMS here.
 */
#include "nv-xnu.h"
#include "nvrm_surfshare_abi.h"
#include <IOKit/IOService.h>

extern "C" nv_file_private_t *nv_xnu_lookup_fd(NvS32 fd, void **priv, NvBool *isCtl);
extern "C" void nv_xnu_put_client(void *priv);
extern "C" void nv_xnu_note_map_len(NvU64 bytes);

extern "C" {

extern const NvBool nv_is_rm_firmware_supported_os;
const NvBool nv_is_rm_firmware_supported_os = NV_TRUE;

NvBool    NV_API_CALL os_pat_supported(void) { return NV_TRUE; }              // macOS programs the PAT on every x86_64 processor it runs on
NvBool    NV_API_CALL nv_is_rm_firmware_active(nv_state_t *) { return NV_FALSE; }
NV_STATUS NV_API_CALL nv_set_primary_vga_status(nv_state_t *) { return NV_ERR_NOT_SUPPORTED; }    // the core then looks for itself
NV_STATUS NV_API_CALL nv_acpi_method(NvU32, NvU32, NvU32, void *, NvU16, NvU32 *, void *, NvU16 *) { return NV_ERR_NOT_SUPPORTED; }

NV_STATUS NV_API_CALL os_allocate_temporary_file(void **ppFile, NvU64 size);
NV_STATUS NV_API_CALL os_open_temporary_file(void **ppFile) { return os_allocate_temporary_file(ppFile, 0); }

// 580's caller states whether it wants the control file or the card's; 620's callers check that themselves.
nv_file_private_t *NV_API_CALL nv_get_file_private(NvS32 fd, NvBool ctl, void **os_private)
{
    NvBool isCtl = NV_FALSE; void *priv = NULL;
    nv_file_private_t *fp = nv_xnu_lookup_fd(fd, &priv, &isCtl);
    if (!fp) { kprintf("NVRM-xnu: nv_get_file_private(fd %d) -> none\n", fd); return NULL; }
    if (!isCtl != !ctl) { nv_xnu_put_client(priv); return NULL; }
    if (os_private) *os_private = priv; else nv_xnu_put_client(priv);
    return fp;
}

// As kernel-open/nvidia/nv-usermap.c of 580.196.11 does it on Linux.
NV_STATUS NV_API_CALL nv_check_usermap_access_params(nv_state_t *nv, const nv_usermap_access_params_t *u)
{
    const NvU64 page = os_page_size;
    if (rm_gpu_need_4k_page_isolation(nv) && page > 4096 && ((u->addr | u->size) & (page - 1))) return NV_ERR_OPERATING_SYSTEM;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_add_mapping_context_to_file(nv_state_t *nv, nv_usermap_access_params_t *u, NvU32 prot, void *pAllocPriv,
                                                     NvU64 pageIndex, NvU32 fd)
{
    void *priv = NULL;
    const NvBool ctl = (nv->flags & NV_FLAG_CONTROL) ? NV_TRUE : NV_FALSE;
    nv_file_private_t *fp = nv_get_file_private((NvS32)fd, ctl, &priv);
    if (!fp) return NV_ERR_INVALID_ARGUMENT;
    NV_STATUS st = NV_OK;
    nv_alloc_mapping_list_node_t *n = NULL;
    do {
        if (!ctl && nv_get_state_ptr_from_nvfp(fp) != nv) { st = NV_ERR_INVALID_ARGUMENT; break; }
        if ((st = os_alloc_mem((void **)&n, sizeof *n)) != NV_OK) { n = NULL; break; }
        os_mem_set(n, 0, sizeof *n);
        if (ctl) {
            n->context.alloc = pAllocPriv;
            n->context.page_index = pageIndex;
        } else {
            const NvU64 count = u->memArea.numRanges;
            if (!count || count > 4096 || !u->memArea.pRanges) { st = NV_ERR_INVALID_ARGUMENT; break; }
            if ((st = os_alloc_mem((void **)&n->context.memArea.pRanges, sizeof(MemoryRange) * count)) != NV_OK) { n->context.memArea.pRanges = NULL; break; }
            os_mem_copy(n->context.memArea.pRanges, u->memArea.pRanges, sizeof(MemoryRange) * count);
            n->context.memArea.numRanges = count;
            n->context.access_start = u->access_start;
            n->context.access_size = u->access_size;
        }
        n->context.prot = prot;
        n->context.caching = u->caching;
        n->context.valid = NV_TRUE;
        nv_alloc_mapping_list_node_t **list = nv_acquire_file_va(fp, NV_TRUE);
        if (*list) st = NV_ERR_STATE_IN_USE;
        else { *list = n; n = NULL; }
        nv_release_file_va(fp, NV_TRUE);
        // The core has checked this size against the allocation and rounded it to whole pages from page_index on; the map path never
        // maps more than that.
        if (st == NV_OK) nv_xnu_note_map_len(ctl ? u->size : 0);
    } while (0);
    if (n) { if (n->context.memArea.pRanges) os_free_mem(n->context.memArea.pRanges); os_free_mem(n); }
    nv_xnu_put_client(priv);
    return st;
}

// NVSwitch: there is none, and the core only asks when it finds one.
long nvswitch_os_memcmp(void) { NV_XNU_STUB_HIT("nvswitch_os_memcmp"); return 0; }
long nvswitch_os_strncat(void) { NV_XNU_STUB_HIT("nvswitch_os_strncat"); return 0; }

// No display engine: what NVRM.cpp asks of NVKMS answers "not here".
NvBool nvkms_xnu_load(void) { return NV_FALSE; }
void  *nvkms_xnu_kapi_table(void) { return NULL; }
void   nvkms_xnu_suspend(NvU32) {}
void   nvkms_xnu_resume(NvU32, NvBool) {}
NvBool nvkms_xnu_backlight(NvBool, NvU32 *) { return NV_FALSE; }
unsigned int nvrm_kapi_mem_handle(const void *) { return 0; }
int    nvrm_kapi_dev_handles(const void *, unsigned int *, unsigned int *, unsigned int *) { return 0; }

// These two reach into the core's own objects, which only its open source has.
NV_STATUS nvrm_pmgr_configure_tgp(nv_state_t *, NvU8) { return NV_ERR_NOT_SUPPORTED; }
volatile unsigned long long nvrm_pageoff_last_runs, nvrm_pageoff_last_pages, nvrm_pageoff_coalesced, nvrm_pageoff_perpage;
NV_STATUS nvrm_ce_copy_to_pages(void *, NvU32, NvU32, const NvU64 *, NvU64, NvU64, NvU64 *) { return NV_ERR_NOT_SUPPORTED; }

}
