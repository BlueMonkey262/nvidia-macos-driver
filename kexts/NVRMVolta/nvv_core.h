/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvv_core.h: what the Volta build of NVRM (NVV_CORE580) has that the open one has not. The resource manager is NVIDIA's own
 * closed core of Linux branch 580 (mkimage.py, nvv_loader.cpp) instead of the open source of branch 620. nv-xnu.h includes this last.
 */
#pragma once

// 0 when the core is in place and connected, otherwise an IOReturn. Call it from a thread that may sleep; repeated calls are cheap.
extern "C" int nvv_core_load(void);

// The closed core keeps its large local variables on a second stack: every rm_ function that takes a nvidia_stack_t reads its top
// at once, so the NULL the open core accepts would end in a panic. This hands each call one of its own (nvv_loader.cpp).
extern "C" nvidia_stack_t *nvv_stack_get(void);
extern "C" void nvv_stack_put(nvidia_stack_t *);
template <typename F> static inline auto nvv_on_stack(F f) -> decltype(f((nvidia_stack_t *)nullptr))
{
    struct Use { nvidia_stack_t *s; Use() : s(nvv_stack_get()) {} ~Use() { nvv_stack_put(s); } } u;
    return f(u.s);
}
#define NVV_ON_STACK(fn, ...) nvv_on_stack([&](nvidia_stack_t *_nvv_sp) { return (fn)(_nvv_sp, ##__VA_ARGS__); })
#define rm_cleanup_file_private(sp, ...)     NVV_ON_STACK(rm_cleanup_file_private, __VA_ARGS__)
#define rm_execute_work_item(sp, ...)        NVV_ON_STACK(rm_execute_work_item, __VA_ARGS__)
#define rm_free_private_state(sp, ...)       NVV_ON_STACK(rm_free_private_state, __VA_ARGS__)
#define rm_i2c_transfer(sp, ...)             NVV_ON_STACK(rm_i2c_transfer, __VA_ARGS__)
#define rm_init_adapter(sp, ...)             NVV_ON_STACK(rm_init_adapter, __VA_ARGS__)
#define rm_init_event_locks(sp, ...)         NVV_ON_STACK(rm_init_event_locks, __VA_ARGS__)
#define rm_init_private_state(sp, ...)       NVV_ON_STACK(rm_init_private_state, __VA_ARGS__)
#define rm_init_rm(sp)                       NVV_ON_STACK(rm_init_rm)
#define rm_ioctl(sp, ...)                    NVV_ON_STACK(rm_ioctl, __VA_ARGS__)
#define rm_isr(sp, ...)                      NVV_ON_STACK(rm_isr, __VA_ARGS__)
#define rm_isr_bh(sp, ...)                   NVV_ON_STACK(rm_isr_bh, __VA_ARGS__)
#define rm_is_supported_device(sp, ...)      NVV_ON_STACK(rm_is_supported_device, __VA_ARGS__)
#define rm_kernel_rmapi_op(sp, ...)          NVV_ON_STACK(rm_kernel_rmapi_op, __VA_ARGS__)
#define rm_parse_option_string(sp, ...)      NVV_ON_STACK(rm_parse_option_string, __VA_ARGS__)
#define rm_perform_version_check(sp, ...)    NVV_ON_STACK(rm_perform_version_check, __VA_ARGS__)
#define rm_power_management(sp, ...)         NVV_ON_STACK(rm_power_management, __VA_ARGS__)
#define rm_restart_user_channels(sp, ...)    NVV_ON_STACK(rm_restart_user_channels, __VA_ARGS__)
#define rm_run_nano_timer_callback(sp, ...)  NVV_ON_STACK(rm_run_nano_timer_callback, __VA_ARGS__)
#define rm_run_rc_callback(sp, ...)          NVV_ON_STACK(rm_run_rc_callback, __VA_ARGS__)
#define rm_shutdown_adapter(sp, ...)         NVV_ON_STACK(rm_shutdown_adapter, __VA_ARGS__)
#define rm_stop_user_channels(sp, ...)       NVV_ON_STACK(rm_stop_user_channels, __VA_ARGS__)
#define rm_write_registry_dword(sp, ...)     NVV_ON_STACK(rm_write_registry_dword, __VA_ARGS__)
#define rm_write_registry_string(sp, ...)    NVV_ON_STACK(rm_write_registry_string, __VA_ARGS__)
#define rm_set_rm_firmware_requested(sp, nv) ((void)0)   // Volta has no GSP: the core runs the card itself

// Firmware kinds only branch 620 knows. Volta loads none; these keep the shared table compiling and match nothing.
#define NV_FIRMWARE_TYPE_UCODES      ((nv_firmware_type_t)-1)
#define NV_FIRMWARE_CHIP_FAMILY_GR10X ((nv_firmware_chip_family_t)-1)

// Branch 620 keeps a file's pending mapping in a list NVRM.cpp owns; branch 580 hands the parts over in one call
// (nv_add_mapping_context_to_file). nvv_port580.cpp turns that call into a node, so NVRM.cpp's checks stay the same.
typedef struct nv_alloc_mapping_list_node_s {
    nv_alloc_mapping_context_t context;
    struct nv_alloc_mapping_list_node_s *pNext;
} nv_alloc_mapping_list_node_t;
extern "C" nv_alloc_mapping_list_node_t **nv_acquire_file_va(nv_file_private_t *, NvBool);
extern "C" void nv_release_file_va(nv_file_private_t *, NvBool);
extern "C" nv_state_t *nv_get_state_ptr_from_nvfp(nv_file_private_t *);

#define NVV_CORE_PATH "/Library/NullMoth/volta/core.img"
// How many starts in a row did not end with a working login window. volta_settings.sh counts them; from two on the card
// does not take the desktop, and macOS draws it itself. "Repair" in the control app clears it.
#define NVV_TRIES_PATH "/Library/NullMoth/volta/desktop-tries"
extern "C" bool nvv_desktop_failed(void);
