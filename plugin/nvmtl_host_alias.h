/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
/* A second mapping of memory an app lent to a buffer (newBufferWithBytesNoCopy), for the cards and ranges whose pages the
 * GPU cannot use directly: the plugin then copies them in before a submission and back out after it. Metal lets the app
 * release the buffer and unmap the memory while the GPU still works on it, because a driver holds the pages themselves.
 * A copy to the app's address after that hits unmapped memory (WindowServer crashed so on a Tesla P100), or memory that
 * already belongs to something else. The alias keeps the same pages mapped until the buffer is gone. */
#pragma once
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { mach_vm_address_t base; mach_vm_size_t len; uint8_t *at; int writable; } nvmtl_host_alias;

/* 0 = made. The pages are shared, not copied: a write through either mapping is seen through the other. */
static inline int nvmtl_host_alias_make(nvmtl_host_alias *k, void *ptr, size_t len)
{
    k->base = 0; k->len = 0; k->at = NULL; k->writable = 0;
    if (!ptr || !len || (uintptr_t)ptr + len < (uintptr_t)ptr) return -1;
    const mach_vm_address_t lo = mach_vm_trunc_page((mach_vm_address_t)(uintptr_t)ptr);
    const mach_vm_size_t n = mach_vm_round_page((mach_vm_address_t)(uintptr_t)ptr + len) - lo;
    mach_vm_address_t to = 0; vm_prot_t cur = 0, max = 0;
    if (mach_vm_remap(mach_task_self(), &to, n, 0, VM_FLAGS_ANYWHERE, mach_task_self(), lo, FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) return -1;
    if (!(cur & VM_PROT_READ)) { mach_vm_deallocate(mach_task_self(), to, n); return -1; }
    k->base = to; k->len = n; k->at = (uint8_t *)(uintptr_t)(to + ((mach_vm_address_t)(uintptr_t)ptr - lo));
    k->writable = (cur & VM_PROT_WRITE) != 0;
    return 0;
}
static inline void nvmtl_host_alias_drop(nvmtl_host_alias *k)
{
    if (k->len) mach_vm_deallocate(mach_task_self(), k->base, k->len);
    k->base = 0; k->len = 0; k->at = NULL; k->writable = 0;
}
/* where a submission reads the app's bytes, and where it writes them back (NULL: the app's own mapping is read-only, so
 * the GPU had nothing to write there). Without an alias both are the app's address, as before. */
static inline const uint8_t *nvmtl_host_alias_src(const nvmtl_host_alias *k, const void *ptr) { return k->at ? k->at : (const uint8_t *)ptr; }
static inline uint8_t *nvmtl_host_alias_dst(const nvmtl_host_alias *k, void *ptr) { return !k->at ? (uint8_t *)ptr : k->writable ? k->at : NULL; }
