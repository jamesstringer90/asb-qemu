/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * AppSandbox GPU-PV host channel endpoints.
 * Packet layouts are based on Microsoft's public dxgkrnl/dxgvmbus.h.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/aio-wait.h"
#include "qemu/sockets.h"
#include "qemu/cutils.h"
#include "qemu/units.h"
#include "hw/hyperv/asb-gpupv.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "system/address-spaces.h"
#include "system/iothread.h"
#include "hw/core/boards.h"
#include "system/ramblock.h"
#include "trace.h"
#include "standard-surface.h"
#include "gpu-control.h"
#include <sys/mman.h>
#ifdef CONFIG_DARWIN
#define ASB_EXTERNAL_HEAPS
#include <libproc.h>
#include <sys/proc_info.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include "system/hvf.h"
#include "system/system.h"
#endif

#define TYPE_ASB_GPUPV "asb-gpupv"
#define TYPE_ASB_GPUPV_GLOBAL "asb-gpupv-global"
#define TYPE_ASB_GPUPV_ADAPTER "asb-gpupv-adapter"
#define TYPE_ASB_GPUPV_TEST_ADAPTER "asb-gpupv-test-adapter"
#define STATUS_NOT_SUPPORTED UINT32_C(0xc00000bb)
#define STATUS_INVALID_PARAMETER UINT32_C(0xc000000d)
#define STATUS_OBJECT_NAME_NOT_FOUND UINT32_C(0xc0000034)
#define STATUS_NO_MORE_FILES UINT32_C(0x80000006)
#define STATUS_NO_MEMORY UINT32_C(0xc0000017)
#define STATUS_PENDING UINT32_C(0x103)
#define STATUS_GRAPHICS_TRY_AGAIN_LATER UINT32_C(0xc01e0104)
#define DXG_MAX_MESSAGE (128 * 1024)
#define DXG_CREATE_DEVICE 0
#define DXG_DESTROY_DEVICE 1
#define DXG_QUERY_ADAPTER_INFO 2
#define DXG_DDI_QUERY_ADAPTER_INFO 3
#define DXG_ALLOCATION_RESTRICT_SHARED_ACCESS UINT32_C(0x10)
#define DXG_CREATE_CONTEXT 6
#define DXG_DESTROY_CONTEXT 7
#define DXG_CONTEXT_FLAG_DISABLE_GPU_TIMEOUT UINT32_C(4)
#define DXG_CONTEXT_FLAG_SYNCHRONIZATION_ONLY UINT32_C(8)
#define DXG_CONTEXT_SUPPORTED_FLAGS (DXG_CONTEXT_FLAG_DISABLE_GPU_TIMEOUT | DXG_CONTEXT_FLAG_SYNCHRONIZATION_ONLY)
#define DXG_CREATE_SYNC_OBJECT 8
#define DXG_CREATE_PAGING_QUEUE 9
#define DXG_DESTROY_PAGING_QUEUE 10
#define DXG_SIGNAL_SYNC_OBJECT 26
#define DXG_WAIT_SYNC_OBJECT_CPU 22
#define DXG_WAIT_SYNC_OBJECT_GPU 25
#define DXG_OPEN_ADAPTER 14
#define DXG_CLOSE_ADAPTER 15
#define DXG_STOP_ADAPTER 30
#define DXG_INTERNAL_ADAPTER_INFO 36
#define DXG_GET_STANDARD_ALLOCATION_DATA 39
#define DXG_GET_NODE_METADATA 44
#define DXG_IS_SYNC_OBJECT_SIGNALED 46
#define DXG_QUERY_STATISTICS 48
#define DXG_CHANGE_VIDEO_MEMORY_RESERVATION 49
#define DXG_GET_DRIVER_STORE_FILE 53
#define DXG_GET_NEXT_HARDLINK 55
#define DXG_QUERY_CLOCK_CALIBRATION 62
#define DXG_GET_REGISTRY_KEYS 63
#define DXG_CREATE_PROCESS 1000
#define DXG_PROCESS_DWM_FLAG (1u << 1)
#define DXG_PROCESS_FLAG_LINUX (1u << 3)
#define DXG_DESTROY_PROCESS 1001
#define DXG_DESTROY_SYNC_OBJECT 1003
#define DXG_SET_IO_SPACE 1010
#define DXG_INTERFACE_VERSION ASB_GPUPV_INTERFACE_VERSION
#define ASB_ADAPTER_HANDLE UINT32_C(0x40000041)
#define ASB_RESPONSE_MAX (16 * 1024)
#define ASB_HOST_LUID UINT64_C(0x0000004153420001)
#define ASB_HOST_DDI_VERSION 0xc004
#define ASB_KMT_DRIVER_VERSION 2700
#define ASB_DXGK_WDDM_VERSION 0x2700
#define KMT_PHYSICAL_ADAPTER_COUNT 30
#define KMT_PHYSICAL_ADAPTER_DEVICE_IDS 31
#define KMT_UMD_FILE_NAME 1
#define KMT_CURRENT_DISPLAY_MODE 9
#define KMT_QUERY_REGISTRY 48
#define ASB_DRIVER_DIR                                                                             \
    "C:\\Windows\\System32\\DriverStore\\FileRepository\\asbmetal.inf_arm64_development"
#define ASB_GUEST_DRIVER_DIR                                                                       \
    "C:\\Windows\\System32\\HostDriverStore\\FileRepository\\asbmetal.inf_arm64_development"
#define ASB_UMD_FILE "asb_umd12.dll"
#define ASB_LINUX_UMD_FILE "asb_umd12.so"
#define ASB_ADAPTER_NAME "App Sandbox Metal GPU"
#define ASB_TEST_DRIVER_DIR "C:\\Windows\\System32\\DriverStore\\FileRepository\\asbmetal-test.inf_arm64_development"
#define ASB_TEST_GUEST_DRIVER_DIR "C:\\Windows\\System32\\HostDriverStore\\FileRepository\\asbmetal-test.inf_arm64_development"
#define ASB_TEST_UMD_FILE "asb_umd12_candidate.dll"
#define ASB_TEST_ADAPTER_NAME "AppSandbox Metal GPU (D3D12 Test)"
#define ASB_FENCE_PAGE_SIZE 4096
#define ASB_FENCE_PAGES 4096
#define ASB_FENCE_RAM_SIZE ((uint64_t)ASB_FENCE_PAGES * ASB_FENCE_PAGE_SIZE)

OBJECT_DECLARE_TYPE(AsbGpuPv, AsbGpuPvClass, ASB_GPUPV)

static AsbGpuPvClockSource gpu_clock_source;

void asb_gpupv_set_clock_source(AsbGpuPvClockSource source)
{
    qatomic_store_release(&gpu_clock_source, source);
}

typedef struct AsbGpuClockMapping {
    uint64_t worker_epoch, counter_origin;
    uint64_t qpc, counter;
    uint32_t qpc_frequency, counter_frequency;
} AsbGpuClockMapping;

typedef struct AsbGpuFenceBacking {
    struct AsbGpuHost *host;
    unsigned refs, owners;
    uint32_t page, shared_handle;
    uint64_t value;
    uint64_t redirected_value;
    bool published, unwait_on_destroy, nt_security;
} AsbGpuFenceBacking;

typedef struct AsbGpuPendingShare {
    uint32_t handle;
    AsbGpuFenceBacking *backing;
    struct AsbGpuSurfaceBacking *surface;
} AsbGpuPendingShare;

typedef struct AsbGpuFence {
    uint32_t handle;
    uint32_t paging_queue;
    uint32_t process, device, page;
    bool monitored, no_signal, no_wait, global_legacy;
    uint64_t value;
    AsbGpuFenceBacking *backing;
} AsbGpuFence;

typedef struct AsbGpuProcess {
    struct AsbGpuHost *host;
    uint32_t handle;
    uint32_t slot;
    bool published;
    uint64_t guest_cookie;
    uint64_t process_id;
    uint8_t flags;
    AsbGpuClockMapping clock[2];
    uint64_t memory_reservation[2][2];
    uint64_t native_usage[2][2];
} AsbGpuProcess;

typedef struct AsbGpuDevice {
    unsigned adapter;
    uint32_t handle;
    uint32_t process;
    uint32_t flags;
    uint64_t error_token;
    bool cdd_device;
} AsbGpuDevice;

typedef struct AsbGpuContext {
    unsigned adapter;
    struct AsbGpuHost *host;
    uint32_t handle, process, device, client_hint, flags;
    int32_t in_process_priority;
    uint64_t native_epoch, native_client, native_queue, native_wait_ticket;
    bool native_failed;
} AsbGpuContext;

typedef struct AsbGpuPagingQueue {
    uint32_t handle, process, device, sync_object, page;
    int32_t priority;
} AsbGpuPagingQueue;

typedef struct AsbGpuBudget {
    AsbGpuBudgetPage *page;
    unsigned refs;
} AsbGpuBudget;

typedef struct AsbGpuBudgetCharge {
    AsbGpuBudget *budget;
    uint64_t bytes;
    unsigned refs;
    bool shared;
} AsbGpuBudgetCharge;

typedef struct AsbGpuSurfaceBacking {
    unsigned access_adapter;
    unsigned owner_adapter;
    uint32_t owner_process;
    struct AsbGpuHost *host;
    unsigned refs;
    bool published, storage_held;
    uint32_t slot, flags, shared_handle;
    uint64_t offset, native_client;
    AsbStandardSurface surface;
    AsbGpuBudgetCharge *charge;
    GBytes *runtime_data;
    GBytes *resource_data;
    uint64_t access_epoch, access_queue, access_value;
    VMBusGpadl *system_gpadl;
    uint32_t system_gpadl_id;
#ifdef ASB_EXTERNAL_HEAPS
    struct AsbGpuExternalRange *external;
    bool lease_initialized;
#endif
} AsbGpuSurfaceBacking;

typedef struct AsbGpuAllocation {
    uint32_t handle, resource, process, device, gpadl;
    uint32_t eviction_priority;
    uint64_t runtime_resource;
    bool released, opened;
    uint32_t reservation_device, reservation_resource;
    AsbGpuSurfaceBacking *backing;
    struct AsbGpuHost *host;
    GList *tombstone;
} AsbGpuAllocation;

typedef struct AsbGpuPresent {
    unsigned adapter;
    struct AsbGpuPresent *next;
    uint32_t process, device, context, flags;
    uint64_t queue, token, buffer;
    uint64_t native_queue, native_sequence, native_wait_ticket;
    AsbGpuFenceBacking *fence;
    uint64_t fence_value, signal_serial;
    bool discarded, native_ready, fence_value_ready;
} AsbGpuPresent;

typedef struct AsbGpuCpuResponse {
    struct AsbGpuCpuResponse *next;
    VMBusChanReq *request;
    uint32_t command, status;
    unsigned pending;
} AsbGpuCpuResponse;

typedef struct AsbGpuCpuWait {
    struct AsbGpuCpuWait *next;
    uint32_t process, device, count, flags;
    uint64_t event;
    bool dereference_event, ready;
    uint64_t notification_id;
    AsbGpuCpuResponse *response;
    uint32_t fences[32];
    uint64_t values[32];
    /* Non-owning: final backing destruction detaches and wakes these waits. */
    AsbGpuFenceBacking *backings[32];
} AsbGpuCpuWait;

typedef struct AsbGpuHost {
    IOThread *iothread;
    AioContext *ctx;
    bool stopping;
    bool linux_handle_layout;
    struct AsbGpuControl *controls[2];
    unsigned refs;
    uint32_t next_fence_handle;
    GHashTable *fences;
    GHashTable *shared_syncs, *nt_fence_shares;
    uint32_t next_shared_sync_handle, next_nt_fence_handle;
    uint32_t next_process_handle;
    GHashTable *processes;
    bool process_slots[ASB_PROCESS_POOL_SLOTS];
    uint32_t next_device_handle;
    GHashTable *devices;
    uint32_t next_context_handle;
    GHashTable *contexts;
    uint32_t next_paging_queue_handle;
    GHashTable *paging_queues;
    MemoryRegion *fence_memory;
    uint8_t *fence_ram;
    bool fence_mapped;
    bool fence_pages[ASB_FENCE_PAGES];
    VMBusChannel *global_channel;
    AsbGpuCpuWait *cpu_waits, *cpu_event_acks;
    AsbGpuCpuResponse *cpu_responses;
    unsigned cpu_wait_count;
    AsbGpuPresent *presents, *present_tail;
    unsigned present_count, fence_present_count;
    uint64_t next_event_id, next_signal_serial;
    bool budget_change_pending;
    GHashTable *allocations, *surface_reservations;
    GHashTable *native_resources;
    GHashTable *shared_surfaces, *nt_surface_shares;
    uint32_t next_allocation_handle, next_resource_handle;
    uint32_t next_nt_surface_handle;
    MemoryRegion *surface_memory;
    uint8_t *surface_ram;
    uint64_t surface_epoch;
    GHashTable *surface_backings, *retired_surfaces;
    GArray *free_surface_slots;
    GQueue surface_tombstones;
    uint32_t next_surface_slot, surface_slots, surface_data_offset, surface_process_offset;
    bool *surface_blocks;
    uint64_t surface_bytes;
    AsbGpuBudget *budget;
#ifdef ASB_EXTERNAL_HEAPS
    Object *external_owner;
#endif
} AsbGpuHost;

struct AsbGpuPv {
    VMBusDevice parent_obj;
    unsigned traced;
    uint64_t traced_commands[16];
    unsigned adapter_opens;
    uint64_t io_space_start;
    uint64_t io_space_length;
    uint32_t shared_page_gpadl;
    bool driver_package_enabled;
    uint32_t physical_vendor, physical_device, physical_subvendor,
             physical_subsystem, physical_revision, physical_bus;
    bool linux_guest;
    char *umd_path;
    char *secondary_umd_path;
    uint64_t umd_version;
    bool umd_version_valid;
    bool umd_d3d11;
    bool inline_dispatch;
    AsbGpuHost *host;
    /* The adapter keeps the global endpoint (the fence RAM owner) alive. */
    AsbGpuPv *global_peer;
    MemoryRegion fence_memory;
    MemoryRegion surface_memory;
    MemoryRegion surface_data;
    char *surface_path;
    uint64_t surface_bytes;
    uint64_t dedicated_bytes;
    uint32_t surface_slots;
    AsbGpuDisplayModeInfo display_mode;
};

struct AsbGpuPvClass {
    VMBusDeviceClass parent_class;
    bool global, secondary;
};

static bool gpu_handle_available(const AsbGpuHost *host, uint32_t sequence)
{
    if (!host->linux_handle_layout) {
        return sequence != UINT32_MAX;
    }
    return (sequence & UINT32_C(0x00ffffff)) <= UINT32_C(0x000fffff);
}

static uint32_t gpu_handle_value(const AsbGpuHost *host, uint32_t sequence)
{
    if (!host->linux_handle_layout) {
        return sequence;
    }
    assert(gpu_handle_available(host, sequence));
    uint32_t type = (sequence >> 24) & 0xf;
    uint32_t index = ((sequence & UINT32_C(0x00ffffff)) << 4) | type;
    return UINT32_C(0x40000000) | (index << 6);
}

static unsigned gpu_adapter_index(AsbGpuPv *s)
{
    return ASB_GPUPV_GET_CLASS(s)->secondary ? 1 : 0;
}

static const char *gpu_umd_path(AsbGpuPv *s, bool linux_process, bool guest_path)
{
    if (linux_process) {
        if (!s->linux_guest || gpu_adapter_index(s)) {
            return NULL;
        }
        return guest_path ? ASB_GUEST_DRIVER_DIR "\\" ASB_LINUX_UMD_FILE
                          : ASB_DRIVER_DIR "\\" ASB_LINUX_UMD_FILE;
    }
    if (gpu_adapter_index(s)) {
        return guest_path ? ASB_TEST_GUEST_DRIVER_DIR "\\" ASB_TEST_UMD_FILE
                          : ASB_TEST_DRIVER_DIR "\\" ASB_TEST_UMD_FILE;
    }
    return guest_path ? ASB_GUEST_DRIVER_DIR "\\" ASB_UMD_FILE
                      : ASB_DRIVER_DIR "\\" ASB_UMD_FILE;
}

static struct AsbGpuControl *gpu_adapter_control(AsbGpuPv *s)
{
    return s->host ? s->host->controls[gpu_adapter_index(s)] : NULL;
}

static uint32_t gpu_adapter_handle(AsbGpuPv *s)
{
    return ASB_ADAPTER_HANDLE + gpu_adapter_index(s);
}

static uint64_t gpu_adapter_luid(AsbGpuPv *s)
{
    return ASB_HOST_LUID + gpu_adapter_index(s);
}

static const char *gpu_adapter_name(AsbGpuPv *s)
{
    return gpu_adapter_index(s) ? ASB_TEST_ADAPTER_NAME : ASB_ADAPTER_NAME;
}

static void gpu_surface_backing_unref(gpointer opaque);
/* Shared monitored fences keep one real page/value behind independent local
 * handles and NT-object references. Included after the endpoint definitions. */
static uint64_t gpu_fence_value(const AsbGpuFence *fence)
{
    return fence->backing ? fence->backing->value : fence->value;
}

static bool gpu_fence_process_matches(AsbGpuHost *host,
                                     const AsbGpuFence *fence, uint32_t process,
                                     bool wait)
{
    if (!fence || (wait ? fence->no_wait : fence->no_signal)) {
        return false;
    }
    if (fence->process == process) {
        return true;
    }
    if (!fence->global_legacy || !process || !fence->backing ||
        !fence->backing->published || !fence->backing->shared_handle ||
        fence->backing->page != ASB_FENCE_PAGES) {
        return false;
    }
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, host->fences);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const AsbGpuFence *alias = value;
        if (alias->process == process && alias->backing == fence->backing &&
            !alias->monitored && !(wait ? alias->no_wait : alias->no_signal)) {
            return true;
        }
    }
    return false;
}

static bool gpu_fence_context_matches(AsbGpuHost *host,
                                     const AsbGpuFence *fence, uint32_t process,
                                     uint32_t device, bool legacy)
{
    return gpu_fence_process_matches(host, fence, process, true) &&
           (legacy ? !fence->monitored && fence->backing &&
                         fence->backing->page == ASB_FENCE_PAGES
                   : fence->monitored && fence->device == device);
}

static void gpu_fence_set_value(AsbGpuFence *fence, uint64_t value)
{
    if (fence->backing) {
        fence->backing->value = value;
    } else {
        fence->value = value;
    }
}

static void gpu_fence_backing_unref(AsbGpuFenceBacking *backing)
{
    if (!backing || --backing->refs) {
        return;
    }
    AsbGpuHost *host = backing->host;
    if (backing->published) {
        if (backing->page < ASB_FENCE_PAGES) {
            host->fence_pages[backing->page] = false;
        }
        if (backing->page < ASB_FENCE_PAGES && host->fence_mapped) {
            memset(host->fence_ram + backing->page * ASB_FENCE_PAGE_SIZE, 0, ASB_FENCE_PAGE_SIZE);
            memory_region_set_dirty(host->fence_memory, backing->page * ASB_FENCE_PAGE_SIZE,
                                    ASB_FENCE_PAGE_SIZE);
        }
    }
    g_free(backing);
}

static AsbGpuFenceBacking *gpu_fence_owner_ref(AsbGpuFenceBacking *backing)
{
    backing->owners++;
    backing->refs++;
    return backing;
}

static void gpu_fence_owner_unref(gpointer opaque)
{
    AsbGpuFenceBacking *backing = opaque;
    if (!backing) {
        return;
    }
    if (!--backing->owners && backing->published) {
        AsbGpuHost *host = backing->host;
        if (backing->shared_handle) {
            g_hash_table_remove(host->shared_syncs, GUINT_TO_POINTER(backing->shared_handle));
        }
        for (AsbGpuCpuWait *wait = host->cpu_waits; wait; wait = wait->next) {
            for (unsigned i = 0; i < wait->count; i++) {
                if (wait->backings[i] == backing) {
                    wait->backings[i] = NULL;
                    wait->ready = true;
                }
            }
        }
    }
    gpu_fence_backing_unref(backing);
}

static void gpu_fence_free(gpointer opaque)
{
    AsbGpuFence *fence = opaque;
    if (fence) {
        gpu_fence_owner_unref(fence->backing);
        g_free(fence);
    }
}

static AsbGpuFenceBacking *gpu_fence_backing_new(AsbGpuHost *host, unsigned page, uint64_t value,
                                                 uint32_t flags)
{
    bool shared = flags & 1;
    if (shared && !gpu_handle_available(host, host->next_shared_sync_handle)) {
        return NULL;
    }
    AsbGpuFenceBacking *backing = g_try_new0(AsbGpuFenceBacking, 1);
    if (backing) {
        backing->host = host;
        backing->refs = 1;
        backing->owners = 1;
        backing->page = page;
        backing->value = value;
        backing->shared_handle = shared ? gpu_handle_value(host, host->next_shared_sync_handle) : 0;
        backing->unwait_on_destroy = flags & 0x400;
        backing->nt_security = flags & 2;
    }
    return backing;
}

static void gpu_fence_publish(AsbGpuHost *host, AsbGpuFence *fence)
{
    AsbGpuFenceBacking *backing = fence->backing;
    if (!backing || backing->published) {
        return;
    }
    backing->published = true;
    if (backing->shared_handle) {
        g_hash_table_insert(host->shared_syncs, GUINT_TO_POINTER(backing->shared_handle), backing);
        host->next_shared_sync_handle++;
    }
}

static void gpu_pending_share_free(AsbGpuPendingShare *share)
{
    if (share) {
        gpu_fence_owner_unref(share->backing);
        gpu_surface_backing_unref(share->surface);
        g_free(share);
    }
}

static unsigned gpu_shared_fence_response(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                          unsigned length, uint32_t command, uint8_t *response,
                                          uint32_t *status, AsbGpuFence **pending_fence,
                                          AsbGpuPendingShare **pending_share)
{
    AsbGpuHost *host = s->host;
    unsigned result_size = command == 1002 ? 24 : 4;
    *status = STATUS_INVALID_PARAMETER;
    if (!ASB_GPUPV_GET_CLASS(s)->global || !host || !req->need_comp || length < 28) {
        goto done;
    }
    uint32_t process = ldl_le_p(data + 8);
    uint32_t object = ldl_le_p(data + 24);
    if (command == 1005) {
        if (length == 32 &&
            g_hash_table_contains(host->nt_fence_shares, GUINT_TO_POINTER(object))) {
            *status = 0;
        }
        goto done;
    }
    if (command == 1004) {
        AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(object));
        if (length != 32 || !fence || fence->process != process ||
            !fence->backing || !fence->backing->shared_handle ||
            !fence->backing->nt_security ||
            !gpu_handle_available(host, host->next_nt_fence_handle) ||
            g_hash_table_size(host->nt_fence_shares) >= 4096) {
            goto done;
        }
        AsbGpuPendingShare *share = g_try_new0(AsbGpuPendingShare, 1);
        if (!share) {
            *status = STATUS_NO_MEMORY;
            goto done;
        }
        share->handle = gpu_handle_value(host, host->next_nt_fence_handle);
        share->backing = gpu_fence_owner_ref(fence->backing);
        *pending_share = share;
        stl_le_p(response, share->handle);
        *status = 0;
        return 4; /* Handle only; zero denotes failure. */
    }
    if (length != 40 || !gpu_handle_available(host, host->next_fence_handle) ||
        g_hash_table_size(host->fences) >= 16384) {
        goto done;
    }
    AsbGpuDevice *device = g_hash_table_lookup(host->devices, GUINT_TO_POINTER(object));
    uint32_t shared = ldl_le_p(data + 28);
    AsbGpuFenceBacking *backing =
        g_hash_table_lookup(host->nt_fence_shares, GUINT_TO_POINTER(shared));
    if (!backing) {
        backing = g_hash_table_lookup(host->shared_syncs, GUINT_TO_POINTER(shared));
    }
    bool legacy = backing && backing->page == ASB_FENCE_PAGES;
    uint32_t flags = ldl_le_p(data + 36);
    if (!g_hash_table_contains(host->processes, GUINT_TO_POINTER(process)) || !backing ||
        (object ? !device || device->process != process : !legacy) ||
        (!legacy && !host->fence_mapped) || ldl_le_p(data + 32) > 1 ||
        (flags & ~(legacy ? 3u : 0x4b3u)) || (flags & 3) == 2 ||
        ((flags & 2) && !backing->nt_security) ||
        (flags & 0x30) == 0x30 ||
        ((flags & 0x400) && !backing->unwait_on_destroy)) {
        goto done;
    }
    AsbGpuFence *fence = g_try_new0(AsbGpuFence, 1);
    if (!fence) {
        *status = STATUS_NO_MEMORY;
        goto done;
    }
    fence->handle = gpu_handle_value(host, host->next_fence_handle);
    fence->process = process;
    fence->device = legacy ? 0 : device->handle;
    fence->monitored = !legacy;
    fence->global_legacy = legacy && !object;
    fence->no_signal = flags & 0x10;
    fence->no_wait = flags & 0x20;
    fence->page = backing->page;
    fence->backing = gpu_fence_owner_ref(backing);
    *pending_fence = fence;
    stl_le_p(response, fence->handle);
    if (!legacy) {
        stq_le_p(response + 16, ASB_GPUPV_MMIO_BASE + backing->page * ASB_FENCE_PAGE_SIZE);
    }
    *status = 0;
done:
    if (command == 1002) {
        stl_le_p(response + 4, *status);
    } else if (command == 1005) {
        stl_le_p(response, *status);
    }
    return result_size;
}

/* Kernel GPU-PV process objects are authoritative for worker client lifetime.
 * Only the key and PID cross into the pool; no guest kernel pointer is exposed. */
static AsbGpuProcessSlot *gpu_process_entry(AsbGpuHost *host, unsigned slot)
{
    return (void *)(host->surface_ram + host->surface_process_offset + slot * sizeof(AsbGpuProcessSlot));
}

static bool gpu_process_ready(AsbGpuPv *global, uint8_t flags)
{
    if (!global || !global->host) {
        return false;
    }
    if (g_hash_table_size(global->host->fences)) {
        return true;
    }
    return global->linux_guest && (flags & DXG_PROCESS_FLAG_LINUX) &&
           global->host->fence_mapped &&
           global->io_space_start == ASB_GPUPV_MMIO_BASE &&
           global->io_space_length >= ASB_FENCE_RAM_SIZE;
}

static void gpu_process_free(gpointer opaque)
{
    AsbGpuProcess *process = opaque;
    if (!process) {
        return;
    }
    AsbGpuHost *host = process->host;
    if (process->published) {
        for (unsigned adapter = 0; adapter < ARRAY_SIZE(process->memory_reservation); adapter++) {
            if (process->memory_reservation[adapter][0] || process->memory_reservation[adapter][1]) {
                host->budget_change_pending = host->global_channel != NULL;
            }
        }
        if (host->surface_ram) {
            AsbGpuProcessSlot *entry = gpu_process_entry(host, process->slot);
            qatomic_store_release(&entry->key, 0);
            smp_wmb();
            memset((uint8_t *)entry + sizeof(entry->key), 0, sizeof(*entry) - sizeof(entry->key));
        }
        host->process_slots[process->slot] = false;
        trace_asb_gpupv_process_lease(process->handle, process->process_id, process->slot, false);
    }
    g_free(process);
}

static void gpu_process_publish(AsbGpuHost *host, AsbGpuProcess *process)
{
    if (!host->surface_ram || process->slot >= ASB_PROCESS_POOL_SLOTS) {
        return;
    }
    AsbGpuProcessSlot *entry = gpu_process_entry(host, process->slot);
    entry->process_id = cpu_to_le64(process->process_id);
    entry->flags = cpu_to_le32(process->flags);
    smp_wmb();
    qatomic_store_release(&entry->key, cpu_to_le64(process->handle));
    host->process_slots[process->slot] = true;
    process->published = true;
    trace_asb_gpupv_process_lease(process->handle, process->process_id, process->slot, true);
}

static void gpu_cpu_event_complete(AsbGpuCpuWait *wait, uint32_t status)
{
    AsbGpuCpuResponse *response = wait->response;
    if (response) {
        assert(response->pending);
        response->pending--;
        if (status) {
            response->status = status;
        }
    }
    g_free(wait);
}

static void gpu_cancel_cpu_waits(AsbGpuHost *host, uint32_t process, uint32_t device,
                                 uint32_t fence)
{
    if (!host) {
        return;
    }
    AsbGpuCpuWait **link = &host->cpu_waits;
    while (*link) {
        AsbGpuCpuWait *wait = *link;
        bool match = (!process || wait->process == process) && (!device || wait->device == device);
        if (match && fence) {
            match = false;
            for (unsigned i = 0; i < wait->count; i++) {
                match |= wait->fences[i] == fence;
            }
        }
        if (match) {
            *link = wait->next;
            host->cpu_wait_count--;
            trace_asb_gpupv_cpu_wait_cancel(wait->process, wait->event);
            gpu_cpu_event_complete(wait, ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
        } else {
            link = &wait->next;
        }
    }
}

static void gpu_future_latch(AsbGpuHost *host);

static bool gpu_cpu_wait_ready(AsbGpuHost *host, AsbGpuCpuWait *wait)
{
    bool all = true, any = false;
    for (unsigned i = 0; i < wait->count; i++) {
        AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(wait->fences[i]));
        bool reached = wait->backings[i] ? wait->backings[i]->value >= wait->values[i]
                                         : fence && gpu_fence_value(fence) >= wait->values[i];
        all &= reached;
        any |= reached;
    }
    return wait->flags & 1 ? any : all;
}

static void gpu_latch_cpu_waits(AsbGpuHost *host)
{
    gpu_future_latch(host);
    for (AsbGpuCpuWait *wait = host->cpu_waits; wait; wait = wait->next) {
        wait->ready |= gpu_cpu_wait_ready(host, wait);
    }
}

static void gpu_unwait_cpu_fence(AsbGpuHost *host, uint32_t handle)
{
    for (AsbGpuCpuWait *wait = host->cpu_waits; wait; wait = wait->next) {
        for (unsigned i = 0; i < wait->count; i++) {
            if (wait->fences[i] == handle && !wait->backings[i]) {
                /* Default local sync-object destruction unblocks CPU waits.
                 * Retain the notification and its dereference obligation. */
                wait->ready = true;
                break;
            }
        }
    }
}

static void gpu_register_cpu_wait(AsbGpuHost *host, AsbGpuCpuWait *wait)
{
    wait->ready |= gpu_cpu_wait_ready(host, wait);
    wait->next = host->cpu_waits;
    host->cpu_waits = wait;
    host->cpu_wait_count++;
    trace_asb_gpupv_cpu_wait(wait->process, wait->device,
                             wait->count, wait->flags, wait->event);
}

static void gpu_flush_cpu_responses(AsbGpuHost *host)
{
    AsbGpuCpuResponse **link = &host->cpu_responses;
    while (*link) {
        AsbGpuCpuResponse *response = *link;
        if (response->pending) {
            link = &response->next;
            continue;
        }
        VMBusChanReq *req = response->request;
        if (vmbus_channel_is_open(req->chan)) {
            uint32_t status = cpu_to_le32(response->status);
            int result = vmbus_channel_reserve(req->chan, 0, sizeof(status));
            if (!result) {
                result = vmbus_channel_send_completion(req, &status, sizeof(status));
            }
            trace_asb_gpupv_response(false, response->command, response->status,
                                     sizeof(status), result);
            if (result < 0) {
                link = &response->next;
                continue;
            }
        }
        *link = response->next;
        vmbus_free_req(req);
        g_free(response);
    }
}

static bool gpu_ack_cpu_event(AsbGpuHost *host, VMBusChanReq *req)
{
    AsbGpuCpuWait **link = &host->cpu_event_acks;
    while (*link) {
        AsbGpuCpuWait *wait = *link;
        if (wait->notification_id != req->transaction_id) {
            link = &wait->next;
            continue;
        }
        *link = wait->next;
        trace_asb_gpupv_packet(true, req->pkt_type, req->msglen, req->transaction_id,
                               req->need_comp, 0, 0);
        gpu_cpu_event_complete(wait, 0);
        return true;
    }
    return false;
}

static bool gpu_defer_cpu_response(AsbGpuHost *host, VMBusChanReq *req,
                                   uint32_t command, AsbGpuCpuWait *registered)
{
    if (registered && !gpu_cpu_wait_ready(host, registered)) {
        return false;
    }
    AsbGpuCpuResponse *response = g_new0(AsbGpuCpuResponse, 1);
    response->request = req;
    response->command = command;
    if (registered) {
        registered->response = response;
        response->pending++;
        gpu_register_cpu_wait(host, registered);
    } else {
        for (AsbGpuCpuWait *wait = host->cpu_waits; wait; wait = wait->next) {
            if (wait->ready && !wait->response) {
                wait->response = response;
                response->pending++;
            }
        }
    }
    if (!response->pending) {
        g_free(response);
        return false;
    }
    response->next = host->cpu_responses;
    host->cpu_responses = response;
    return true;
}

static void gpu_cancel_cpu_responses(AsbGpuHost *host, VMBusChannel *channel, bool global)
{
    AsbGpuCpuResponse **link = &host->cpu_responses;
    while (*link) {
        AsbGpuCpuResponse *response = *link;
        if (!global && response->request->chan != channel) {
            link = &response->next;
            continue;
        }
        for (AsbGpuCpuWait *wait = host->cpu_waits; wait; wait = wait->next) {
            if (wait->response == response) {
                wait->response = NULL;
            }
        }
        AsbGpuCpuWait **ack = &host->cpu_event_acks;
        while (*ack) {
            AsbGpuCpuWait *wait = *ack;
            if (wait->response != response) {
                ack = &wait->next;
                continue;
            }
            *ack = wait->next;
            g_free(wait);
        }
        if (global && !qatomic_read(&host->stopping) &&
            vmbus_channel_is_open(response->request->chan)) {
            response->status = ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED;
            response->pending = 0;
            link = &response->next;
        } else {
            *link = response->next;
            vmbus_free_req(response->request);
            g_free(response);
        }
    }
    gpu_flush_cpu_responses(host);
}

static void gpu_flush_cpu_waits(AsbGpuHost *host)
{
    if (!host || !host->global_channel || !vmbus_channel_is_open(host->global_channel)) {
        return;
    }
    AsbGpuCpuWait **link = &host->cpu_waits;
    while (*link) {
        AsbGpuCpuWait *wait = *link;
        wait->ready |= gpu_cpu_wait_ready(host, wait);
        if (!wait->ready) {
            link = &wait->next;
            continue;
        }
        /* SIGNALGUESTEVENT takes the referenced kernel event pointer returned
         * by CPU-wait registration, with process_id zero. PASSIVE instead
         * resolves a user event handle in a PID and is not interchangeable.
         * Keep this token on backpressure; the guest dereferences it once. */
        uint8_t message[48] = {0};
        uint64_t id = host->next_event_id + 1;
        stq_le_p(message, id);
        stl_le_p(message + 8, wait->process);
        stl_le_p(message + 12, 2); /* DXGKVMB_HOST_TO_VM */
        stl_le_p(message + 16, 0); /* SIGNALGUESTEVENT */
        stq_le_p(message + 24, wait->event);
        /* process_id at +32 remains zero for a kernel event pointer. */
        message[40] = wait->dereference_event;
        int result = vmbus_channel_reserve(host->global_channel, 0, sizeof(message));
        if (!result) {
            result = vmbus_channel_send(host->global_channel, VMBUS_PACKET_DATA_INBAND, NULL, 0,
                                        message, sizeof(message), wait->response != NULL, id);
        }
        if (result < 0) {
            break;
        }
        host->next_event_id = id;
        trace_asb_gpupv_cpu_event(wait->process, wait->event, id);
        *link = wait->next;
        host->cpu_wait_count--;
        if (wait->response) {
            wait->notification_id = id;
            wait->next = host->cpu_event_acks;
            host->cpu_event_acks = wait;
        } else {
            g_free(wait);
        }
    }
}

static void gpu_flush_budget_change(AsbGpuHost *host)
{
    VMBusChannel *channel = host->global_channel;
    if (!host->budget_change_pending || !channel || !vmbus_channel_is_open(channel)) {
        return;
    }
    uint8_t message[48] = {0};
    uint64_t id = host->next_event_id + 1;
    stq_le_p(message, id);
    stl_le_p(message + 12, 2);
    stl_le_p(message + 16, 4);
    stq_le_p(message + 24, UINT64_C(0x41c61629a3bc3875));
    int result = vmbus_channel_reserve(channel, 0, sizeof(message));
    if (!result) {
        result = vmbus_channel_send(channel, VMBUS_PACKET_DATA_INBAND, NULL, 0,
                                    message, sizeof(message), false, id);
    }
    if (result >= 0) {
        host->next_event_id = id;
        host->budget_change_pending = false;
    }
}

static void gpu_flush_presents(AsbGpuHost *host);
static void gpu_present_native_progress(AsbGpuHost *host, unsigned adapter, uint64_t queue, uint64_t value);
static void gpu_present_cancel(AsbGpuHost *host, uint32_t process, uint32_t device,
                               uint32_t context);
static uint32_t gpu_surface_admit(AsbGpuHost *host, uint32_t process, uint32_t device, unsigned adapter,
                                  uint32_t type, AsbStandardSurface *surface);
/* Event-driven host worker connection. All callbacks run under BQL. Requests
 * own their copied VMBus completion until send-ring space is available; there
 * is no polling timer and no guest address is dereferenced by this transport. */
#include "gpu-rpc.h"

typedef struct AsbGpuRpcCompletion {
    struct AsbGpuRpcCompletion *next;
    VMBusChanReq *request;
    AsbGpuControlMessage message;
    AsbStandardSurface admission_surface;
    unsigned reply_bytes;
    bool ready;
    bool native_wait, dispatched, future_wait, rpc_call, memory_query, clock_query, blit,
        surface_wait, native_share_open;
    union {
        uint64_t memory_values[4];
        uint8_t clock_reply[32];
    };
    uint64_t clock_generation, clock_begin;
    uint32_t wait_status, dependency_count, context;
    AsbGpuSurfaceBacking *rpc_backing;
    AsbGpuSurfaceBacking *surfaces[2];
    uint8_t surface_reply[16];
    uint32_t rpc_pid, rpc_process;
#ifdef ASB_EXTERNAL_HEAPS
    bool external_heap, external_mapping;
    uint64_t external_device;
#endif
    struct {
        uint64_t queue, value, wait_ticket;
    } dependencies[64];
} AsbGpuRpcCompletion;
G_STATIC_ASSERT(offsetof(AsbGpuRpcCompletion, admission_surface) ==
                offsetof(AsbGpuRpcCompletion, message) + sizeof(AsbGpuControlMessage));

typedef struct AsbGpuNativeQueue {
    uint64_t id, client, submitted, completed;
    uint32_t process;
    bool proxy, created, drop_needed, drop_sent, failed, failure_notified;
} AsbGpuNativeQueue;
typedef struct AsbGpuDeferredSignal AsbGpuDeferredSignal;
typedef struct AsbGpuFutureWait {
    struct AsbGpuFutureWait *next;
    uint64_t ticket, queue, marker;
    uint32_t process, device, context, count;
    bool dispatched, accepted, failed, wake_sent;
    struct {
        AsbGpuFenceBacking *backing;
        uint64_t value;
        bool ready;
    } fences[32];
} AsbGpuFutureWait;
typedef struct AsbGpuQueueDependency {
    struct AsbGpuQueueDependency *next;
    uint64_t consumer, marker;
    unsigned count;
    uint64_t producers[64];
} AsbGpuQueueDependency;

typedef struct AsbGpuRpcClient {
    uint64_t client;
    uint32_t process, device;
} AsbGpuRpcClient;

typedef struct AsbGpuControlOutput {
    AsbGpuControlMessage message;
    GBytes *payload;
    int fd;
} AsbGpuControlOutput;

typedef struct AsbGpuSystemPreparation {
    GBytes *ranges;
    int fd;
} AsbGpuSystemPreparation;

typedef struct AsbGpuNativeAllocation {
    uint64_t object, client, bytes;
    uint32_t process, device;
} AsbGpuNativeAllocation;

typedef struct AsbGpuControl {
    unsigned adapter;
    AsbGpuHost *host;
    int listener, connection;
    char *path;
    uint64_t epoch, rpc_features;
    uint64_t local_memory_budget;
    uint8_t input[sizeof(AsbGpuControlMessage)];
    unsigned input_bytes, output_bytes, output_head, output_count, pending_count;
    AsbGpuControlOutput output[ASB_GPU_CONTROL_MAX_PENDING];
    AsbGpuRpcCompletion *pending, *pending_tail;
    GHashTable *queues;
    GHashTable *rpc_clients;
    GHashTable *native_allocations;
    GQueue native_share_events;
    uint64_t native_share_serial;
    bool rpc_retire_pending, process_exit_pending;
    AsbGpuDeferredSignal *signals, *signal_tail;
    uint64_t wait_ticket, release_serial, release_ack, memory_serial, blit_serial, clock_serial;
    AsbGpuFutureWait *future_waits;
    AsbGpuQueueDependency *wait_dependencies;
    unsigned future_count, wait_dependency_count;
    GHashTable *surface_closures;
#ifdef ASB_EXTERNAL_HEAPS
    bool external_peer_seen;
    audit_token_t external_peer;
#endif
} AsbGpuControl;

static gpointer gpu_surface_slot_key(uint32_t slot)
{
    return GUINT_TO_POINTER(slot + 1);
}

static void gpu_surface_collect_retired(AsbGpuHost *host, unsigned slot);
static void gpu_surface_backing_unref(gpointer opaque);

static uint64_t gpu_reservation_available(const AsbGpuControl *c,
                                          const AsbGpuProcess *process,
                                          unsigned segment, uint64_t capacity)
{
    GHashTableIter iter;
    gpointer opaque;
    g_hash_table_iter_init(&iter, c->host->processes);
    while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
        const AsbGpuProcess *owner = opaque;
        for (unsigned adapter = 0; adapter < ARRAY_SIZE(owner->memory_reservation); adapter++) {
            if (owner != process || adapter != c->adapter) {
                capacity -= MIN(capacity, owner->memory_reservation[adapter][segment]);
            }
        }
    }
    return capacity;
}

static uint64_t gpu_surface_process_usage(const AsbGpuHost *host,
                                          uint32_t process, unsigned adapter,
                                          bool system)
{
    uint64_t usage = 0;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, host->surface_backings);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const AsbGpuSurfaceBacking *backing = value;
        if (backing && backing->published && backing->owner_process == process &&
            backing->owner_adapter == adapter &&
            (backing->charge ? backing->charge->shared :
             !!(le32_to_cpu(backing->surface.flags) & ASB_SURFACE_SYSTEM_MEMORY)) == system) {
            usage += MIN(ROUND_UP(le64_to_cpu(backing->surface.bytes), 65536), UINT64_MAX - usage);
        }
    }
    return usage;
}

static uint64_t gpu_composition_available(const AsbGpuControl *c,
                                          const AsbGpuProcess *requester,
                                          unsigned segment, uint64_t available)
{
    GHashTableIter iter;
    gpointer opaque;
    if (requester && (requester->flags & DXG_PROCESS_DWM_FLAG)) {
        return available;
    }
    g_hash_table_iter_init(&iter, c->host->processes);
    while (available && g_hash_table_iter_next(&iter, NULL, &opaque)) {
        const AsbGpuProcess *owner = opaque;
        if (!owner->published || !(owner->flags & DXG_PROCESS_DWM_FLAG)) {
            continue;
        }
        for (unsigned adapter = 0; adapter < ARRAY_SIZE(owner->native_usage); adapter++) {
            available -= MIN(available, owner->native_usage[adapter][segment]);
            uint64_t shared = gpu_surface_process_usage(c->host, owner->handle, adapter, segment != 0);
            available -= MIN(available, shared);
        }
    }
    return available;
}

#ifdef ASB_EXTERNAL_HEAPS
static bool gpu_external_heap_result(AsbGpuControl *c, const AsbGpuControlMessage *m);
static bool gpu_external_capable(const AsbGpuHost *host);
static uint32_t gpu_external_heap_admit(AsbGpuControl *c, AsbGpuRpcCompletion *p,
                                        uint32_t process, uint32_t device,
                                        uint64_t native_device);
static void gpu_external_heap_cancel_pending(AsbGpuControl *c, AsbGpuRpcCompletion *p);
#endif

#define ASB_GPU_MAX_SIGNAL_CONTEXTS 64u
#define ASB_GPU_MAX_SIGNAL_FENCES 32u
typedef struct AsbGpuDeferredDependency {
    uint64_t queue, value, wait_ticket;
    bool ready;
} AsbGpuDeferredDependency;

typedef struct AsbGpuDeferredFence {
    AsbGpuFenceBacking *backing;
    uint64_t value;
    uint32_t handle;
} AsbGpuDeferredFence;

typedef struct AsbGpuDeferredSignal {
    AsbGpuControl *control;
    struct AsbGpuDeferredSignal *next;
    uint32_t process, count, dependencies;
    uint64_t serial;
    AsbGpuDeferredDependency *deps;
    AsbGpuDeferredFence *fences;
    AsbGpuCpuWait *event;
    bool event_counted;
} AsbGpuDeferredSignal;

static bool gpu_present_depends_on_signal(const AsbGpuPresent *present,
                                          const AsbGpuDeferredSignal *signal)
{
    if (!present->fence || !signal->serial || signal->serial > present->signal_serial) {
        return false;
    }
    for (unsigned i = 0; i < signal->count; i++) {
        if (signal->fences[i].backing == present->fence) {
            return true;
        }
    }
    return false;
}

static void gpu_present_signal_cancel(AsbGpuDeferredSignal *signal)
{
    AsbGpuHost *host = signal->control->host;
    if (!host->fence_present_count) {
        return;
    }
    for (AsbGpuPresent *p = host->presents; p; p = p->next) {
        if (gpu_present_depends_on_signal(p, signal)) {
            p->discarded = p->native_ready = true;
        }
    }
}

static void gpu_deferred_publish(AsbGpuFenceBacking *backing, uint32_t handle, uint64_t value)
{
    AsbGpuHost *host = backing->host;
    backing->value = value;
    if (backing->page < ASB_FENCE_PAGES && host->fence_mapped) {
        qatomic_store_release((uint64_t *)(host->fence_ram + backing->page * ASB_FENCE_PAGE_SIZE),
                              cpu_to_le64(value));
        memory_region_set_dirty(host->fence_memory, backing->page * ASB_FENCE_PAGE_SIZE, 8);
    }
    gpu_latch_cpu_waits(host);
    if (host->fence_present_count) {
        for (AsbGpuPresent *p = host->presents; p; p = p->next) {
            if (p->fence == backing && !p->native_ready) {
                if (value == UINT64_MAX) {
                    p->discarded = p->native_ready = true;
                } else {
                    p->fence_value_ready |= value >= p->fence_value;
                }
            }
        }
    }
    trace_asb_gpupv_fence_signal(handle, value);
}

static void gpu_deferred_complete_event(AsbGpuDeferredSignal *signal)
{
    if (signal->event) {
        AsbGpuHost *host = signal->control->host;
        assert(signal->event_counted && host->cpu_wait_count);
        host->cpu_wait_count--;
        signal->event_counted = false;
        gpu_register_cpu_wait(host, signal->event);
        signal->event = NULL;
    }
}

static void gpu_deferred_free(AsbGpuDeferredSignal *signal)
{
    if (signal) {
        if (signal->event_counted) {
            assert(signal->control->host->cpu_wait_count);
            signal->control->host->cpu_wait_count--;
        }
        g_free(signal->event);
        for (unsigned i = 0; i < signal->count; i++) {
            gpu_fence_backing_unref(signal->fences[i].backing);
        }
        g_free(signal);
    }
}

static void gpu_deferred_flush(AsbGpuControl *c)
{
    AsbGpuDeferredSignal **link = &c->signals;
    while (*link) {
        AsbGpuDeferredSignal *signal = *link;
        bool ready = true;
        for (unsigned i = 0; i < signal->dependencies; i++) {
            ready &= !signal->deps[i].wait_ticket && signal->deps[i].ready;
        }
        if (!ready) {
            link = &signal->next;
            continue;
        }
        for (unsigned i = 0; i < signal->count; i++) {
            gpu_deferred_publish(signal->fences[i].backing, signal->fences[i].handle,
                                 signal->fences[i].value);
        }
        gpu_deferred_complete_event(signal);
        *link = signal->next;
        trace_asb_gpupv_deferred_signal(signal->process, signal->count, false);
        gpu_deferred_free(signal);
    }
    c->signal_tail = c->signals;
    while (c->signal_tail && c->signal_tail->next) {
        c->signal_tail = c->signal_tail->next;
    }
    gpu_flush_cpu_waits(c->host);
}

static void gpu_deferred_progress(AsbGpuControl *c, uint64_t queue, uint64_t value)
{
    for (AsbGpuDeferredSignal *s = c->signals; s; s = s->next) {
        for (unsigned i = 0; i < s->dependencies; i++) {
            if (!s->deps[i].wait_ticket && s->deps[i].queue == queue && s->deps[i].value <= value) {
                s->deps[i].ready = true;
            }
        }
    }
    gpu_deferred_flush(c);
}

static void gpu_deferred_cancel(AsbGpuControl *c, uint32_t process, bool removed)
{
    AsbGpuDeferredSignal **link = &c->signals;
    while (*link) {
        AsbGpuDeferredSignal *s = *link;
        if (process && s->process != process) {
            link = &s->next;
            continue;
        }
        if (removed) {
            for (unsigned i = 0; i < s->count; i++) {
                /* D3D12 reserves UINT64_MAX for device removal, not success. */
                gpu_deferred_publish(s->fences[i].backing, s->fences[i].handle, UINT64_MAX);
            }
            gpu_deferred_complete_event(s);
        }
        *link = s->next;
        gpu_present_signal_cancel(s);
        trace_asb_gpupv_deferred_cancel(s->process, s->count, removed);
        gpu_deferred_free(s);
    }
    c->signal_tail = c->signals;
    while (c->signal_tail && c->signal_tail->next) {
        c->signal_tail = c->signal_tail->next;
    }
    gpu_flush_cpu_waits(c->host);
}

static uint32_t gpu_deferred_context(AsbGpuHost *host, AsbGpuDeferredSignal *candidate,
                                     AsbGpuContext *context)
{
    if (!context || context->native_failed || context->process != candidate->process ||
        (context->flags & ~DXG_CONTEXT_SUPPORTED_FLAGS)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!context->native_queue) {
        return 0;
    }
    AsbGpuControl *c = host->controls[context->adapter];
    if (candidate->control && candidate->control != c) {
        return STATUS_NOT_SUPPORTED;
    }
    candidate->control = c;
    AsbGpuNativeQueue *q = c ? g_hash_table_lookup(c->queues, &context->native_queue) : NULL;
    if (!c || !q || c->epoch != context->native_epoch || q->client != context->native_client) {
        return STATUS_INVALID_PARAMETER;
    }
    if (context->native_wait_ticket || q->completed != q->submitted) {
        if (candidate->dependencies == ASB_GPU_MAX_SIGNAL_CONTEXTS) {
            return STATUS_INVALID_PARAMETER;
        }
        unsigned n = candidate->dependencies++;
        candidate->deps[n].queue = q->id;
        candidate->deps[n].value = q->submitted;
        candidate->deps[n].wait_ticket = context->native_wait_ticket;
    }
    return 0;
}

static uint32_t gpu_deferred_reserve(const AsbGpuDeferredSignal *candidate,
                                     AsbGpuDeferredSignal **pending)
{
    if (!candidate->dependencies) {
        return 0;
    }
    if (candidate->count && candidate->control->host->next_signal_serial == UINT64_MAX) {
        return STATUS_NO_MEMORY;
    }
    size_t dependency_bytes = candidate->dependencies * sizeof(*candidate->deps);
    size_t fence_bytes = candidate->count * sizeof(*candidate->fences);
    AsbGpuDeferredSignal *signal = g_try_malloc(sizeof(*signal) + dependency_bytes + fence_bytes);
    if (!signal) {
        return STATUS_NO_MEMORY;
    }
    *signal = *candidate;
    signal->deps = (AsbGpuDeferredDependency *)(signal + 1);
    signal->fences = (AsbGpuDeferredFence *)(signal->deps + signal->dependencies);
    memcpy(signal->deps, candidate->deps, dependency_bytes);
    memcpy(signal->fences, candidate->fences, fence_bytes);
    for (unsigned i = 0; i < signal->count; i++) {
        signal->fences[i].backing->refs++;
    }
    *pending = signal;
    return 0;
}

static uint32_t gpu_deferred_prepare(AsbGpuHost *host, const uint8_t *data, uint32_t process,
                                     uint32_t count, uint32_t contexts, uint32_t base,
                                     bool legacy,
                                     AsbGpuDeferredSignal **pending)
{
    AsbGpuDeferredDependency deps[ASB_GPU_MAX_SIGNAL_CONTEXTS] = {0};
    AsbGpuDeferredFence fences[ASB_GPU_MAX_SIGNAL_FENCES] = {0};
    AsbGpuDeferredSignal candidate = {
        .process = process, .count = count, .deps = deps, .fences = fences,
    };
    uint32_t device = 0;
    for (unsigned i = 0; i < contexts; i++) {
        uint32_t handle = ldl_le_p(data + 56 + count * 4 + i * 4);
        AsbGpuContext *context = g_hash_table_lookup(host->contexts, GUINT_TO_POINTER(handle));
        if (legacy && context) {
            if (device && device != context->device) {
                return STATUS_INVALID_PARAMETER;
            }
            device = context->device;
        }
        uint32_t status = gpu_deferred_context(host, &candidate, context);
        if (status) {
            return status;
        }
    }
    if (!candidate.dependencies) {
        return 0;
    }
    for (unsigned i = 0; i < count; i++) {
        uint32_t handle = ldl_le_p(data + 56 + i * 4);
        AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(handle));
        if (!fence->backing) {
            return STATUS_NOT_SUPPORTED;
        }
        candidate.fences[i].backing = fence->backing;
        candidate.fences[i].value = ldq_le_p(data + (legacy ? 40 : base + i * 8));
        candidate.fences[i].handle = handle;
    }
    return gpu_deferred_reserve(&candidate, pending);
}

static void gpu_deferred_accept(AsbGpuControl *c, AsbGpuDeferredSignal *s)
{
    if (s->count) {
        s->serial = ++c->host->next_signal_serial;
    }
    if (s->event) {
        c->host->cpu_wait_count++;
        s->event_counted = true;
    }
    if (c->signal_tail) {
        c->signal_tail->next = s;
    } else {
        c->signals = s;
    }
    c->signal_tail = s;
    trace_asb_gpupv_deferred_signal(s->process, s->count, true);
}

static void gpu_future_flush(AsbGpuControl *c);
static void gpu_control_fail_queue(AsbGpuControl *c, uint64_t queue);

static bool gpu_control_queue_message(AsbGpuControl *c, const AsbGpuControlMessage *m)
{
    uint32_t type = le32_to_cpu(m->type);
    uint64_t id = le64_to_cpu(m->client), value = le64_to_cpu(m->sequence);
    if (type == ASB_GPU_CONTROL_QUEUE_CREATE) {
        uint32_t process = le32_to_cpu(m->status);
        /* The worker registered this kernel lease. Its process may
         * have exited while this frame was in transit; only binding below
         * requires it to remain live. That race must not kill other clients. */
        if (!id || !value || !process || m->object || m->value ||
            g_hash_table_size(c->queues) >= 16384 || g_hash_table_lookup(c->queues, &value)) {
            return false;
        }
        AsbGpuNativeQueue *q = g_new0(AsbGpuNativeQueue, 1);
        q->id = value;
        q->client = id;
        q->process = process;
        g_hash_table_insert(c->queues, &q->id, q);
        trace_asb_gpupv_native_queue(q->id, type, q->client);
        return true;
    }
    AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &id);
    if (type == ASB_GPU_CONTROL_QUEUE_FAILED) {
        if (!q || m->object || m->value ||
            le32_to_cpu(m->status) != ASB_GPU_CONTROL_DEVICE_REMOVED || value != q->completed) {
            return false;
        }
        q->failure_notified = true;
        gpu_control_fail_queue(c, id);
        trace_asb_gpupv_native_queue(id, type, value);
        gpu_future_flush(c);
        return true;
    }
    if (!q || m->status || m->value || (type != ASB_GPU_CONTROL_QUEUE_RELEASE && m->object)) {
        return false;
    }
    if (type == ASB_GPU_CONTROL_QUEUE_SUBMITTED && value && q->submitted != UINT64_MAX &&
        value == q->submitted + 1) {
        q->submitted = value;
    } else if (type == ASB_GPU_CONTROL_QUEUE_COMPLETED && value >= q->completed &&
               value <= q->submitted) {
        q->completed = value;
    } else if (type == ASB_GPU_CONTROL_QUEUE_RELEASE && value == q->submitted &&
               (q->completed == q->submitted ||
                q->failed) &&
               c->release_serial != UINT64_MAX &&
               le64_to_cpu(m->object) == c->release_serial + 1) {
        c->release_serial++;
        g_hash_table_remove(c->queues, &id);
    } else {
        return false;
    }
    trace_asb_gpupv_native_queue(id, type, value);
    if (type == ASB_GPU_CONTROL_QUEUE_COMPLETED) {
        gpu_deferred_progress(c, id, value);
        gpu_present_native_progress(c->host, c->adapter, id, value);
        gpu_future_flush(c);
    }
    return true;
}

static bool gpu_control_bind_context(AsbGpuHost *host, AsbGpuContext *context, uint8_t *data)
{
    AsbGpuControl *c = host->controls[context->adapter];
    AsbGpuProcess *process =
        g_hash_table_lookup(host->processes, GUINT_TO_POINTER(context->process));
    uint64_t queue = ldq_le_p(data + 24);
    AsbGpuNativeQueue *q = c ? g_hash_table_lookup(c->queues, &queue) : NULL;
    if (!c || !q || !process || context->process != q->process ||
        ldq_le_p(data) != ASB_GPU_QUEUE_BINDING_MAGIC || ldq_le_p(data + 8) != c->epoch ||
        ldq_le_p(data + 16) != q->client || ldl_le_p(data + 32) != ASB_GPU_QUEUE_BINDING_VERSION ||
        ldl_le_p(data + 36)) {
        return false;
    }
    context->native_epoch = c->epoch;
    context->native_client = q->client;
    context->native_queue = queue;
    stl_le_p(data + 36, ASB_GPU_QUEUE_BINDING_ACCEPTED);
    trace_asb_gpupv_native_binding(context->handle, queue, q->client);
    return true;
}

static void gpu_control_read(void *opaque);
static void gpu_control_write(void *opaque);
static bool gpu_control_send(AsbGpuControl *c, const AsbGpuControlMessage *message);
static bool gpu_control_send_payload(AsbGpuControl *c, const AsbGpuControlMessage *message,
                                     GBytes *payload, int fd);
static void gpu_system_heap_release_pin(AsbGpuSurfaceBacking *backing);
static bool gpu_surface_native(const AsbGpuSurfaceBacking *backing);
static void gpu_native_share_event(AsbGpuControl *c, uint32_t type, uint64_t client,
                                   uint64_t object, uint64_t value);
static bool gpu_native_allocation_description(const AsbStandardSurface *surface, const AsbGpuControl *c);
static bool gpu_surface_system_memory(const AsbGpuSurfaceBacking *backing);

#ifdef CONFIG_DARWIN
static bool gpu_system_memory_backing_valid(void)
{
    MemoryRegion *ram = current_machine ? current_machine->ram : NULL;
    if (!ram || !current_machine->memdev ||
        !object_dynamic_cast(OBJECT(current_machine->memdev), "memory-backend-shm") ||
        !memory_region_is_ram(ram) || memory_region_is_ram_device(ram) ||
        memory_region_is_rom(ram) || !ram->ram_block || !qemu_ram_is_shared(ram->ram_block) ||
        qemu_ram_get_fd_offset(ram->ram_block) != 0) {
        return false;
    }
    struct stat info;
    struct pshm_fdinfo shm;
    int fd = memory_region_get_fd(ram);
    return fd >= 0 && !fstat(fd, &info) &&
           proc_pidfdinfo(getpid(), fd, PROC_PIDFDPSHMINFO, &shm, sizeof(shm)) == sizeof(shm) &&
           info.st_size >= 0 && (uint64_t)info.st_size == memory_region_size(ram);
}
#endif

static bool gpu_system_memory_capable(void)
{
#ifdef CONFIG_DARWIN
    return geteuid() && getuid() == geteuid() && gpu_system_memory_backing_valid();
#else
    return false;
#endif
}
static uint64_t gpu_guest_system_memory_budget(void)
{
    if (!current_machine || !current_machine->ram) {
        return 0;
    }
    return asb_gpu_shared_memory_budget(memory_region_size(current_machine->ram));
}

static uint64_t gpu_system_memory_budget(const AsbGpuControl *c)
{
    if (!c || !c->epoch || !(c->rpc_features & ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY)) {
        return 0;
    }
    uint64_t budget = gpu_guest_system_memory_budget();
    if (c->host->budget && (c->rpc_features & ASB_GPU_CONTROL_FEATURE_SHARED_BUDGET)) {
        budget = MIN(budget, __atomic_load_n(&c->host->budget->page->shared_capacity, __ATOMIC_ACQUIRE));
    }
    return budget;
}

static bool gpu_memory_reservations_supported(const AsbGpuControl *c)
{
    return c && c->epoch && c->host->budget &&
           (c->rpc_features & ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY);
}

static uint64_t gpu_reservation_capacity(const AsbGpuControl *c, unsigned segment)
{
    return segment ? gpu_system_memory_budget(c) : c->local_memory_budget;
}

static bool gpu_clock_sample(uint64_t host_ns, AsbGpuPvClockSample *sample);
static void gpu_control_fail_queue(AsbGpuControl *c, uint64_t queue);
static void gpu_future_flush(AsbGpuControl *c);

static void gpu_control_wait_resolved(AsbGpuControl *c, uint64_t ticket, uint64_t queue,
                                      uint64_t marker)
{
    AsbGpuNativeQueue *native = g_hash_table_lookup(c->queues, &queue);
    for (AsbGpuDeferredSignal *s = c->signals; s; s = s->next) {
        for (unsigned i = 0; i < s->dependencies; i++) {
            if (s->deps[i].wait_ticket == ticket) {
                s->deps[i].value = MAX(s->deps[i].value, marker);
                s->deps[i].wait_ticket = 0;
                s->deps[i].ready = native && native->completed >= s->deps[i].value;
            }
        }
    }
    for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
        for (unsigned i = 0; i < p->dependency_count; i++) {
            if (p->dependencies[i].wait_ticket == ticket) {
                p->dependencies[i].value = MAX(p->dependencies[i].value, marker);
                p->dependencies[i].wait_ticket = 0;
            }
        }
    }
    for (AsbGpuPresent *p = c->host->presents; p; p = p->next) {
        if (p->adapter == c->adapter && p->native_wait_ticket == ticket) {
            p->native_sequence = MAX(p->native_sequence, marker);
            p->native_wait_ticket = 0;
            p->native_ready = native && native->completed >= p->native_sequence;
        }
    }
    GHashTableIter iter;
    gpointer opaque;
    g_hash_table_iter_init(&iter, c->host->contexts);
    while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
        AsbGpuContext *context = opaque;
        if (context->adapter == c->adapter && context->native_wait_ticket == ticket) {
            context->native_wait_ticket = 0;
        }
    }
    gpu_deferred_flush(c);
    gpu_flush_presents(c->host);
}

static void gpu_control_wait_failed(AsbGpuControl *c, uint64_t ticket)
{
    AsbGpuDeferredSignal **link = &c->signals;
    while (*link) {
        AsbGpuDeferredSignal *s = *link;
        bool failed = false;
        for (unsigned i = 0; i < s->dependencies; i++) {
            failed |= s->deps[i].wait_ticket == ticket;
        }
        if (!failed) {
            link = &s->next;
            continue;
        }
        for (unsigned i = 0; i < s->count; i++) {
            gpu_deferred_publish(s->fences[i].backing, s->fences[i].handle, UINT64_MAX);
        }
        gpu_deferred_complete_event(s);
        *link = s->next;
        gpu_deferred_free(s);
    }
    for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
        if (!p->native_wait || p->ready) {
            continue;
        }
        bool failed = false;
        for (unsigned i = 0; i < p->dependency_count; i++) {
            failed |= p->dependencies[i].wait_ticket == ticket;
        }
        if (failed) {
            p->ready = true;
            p->wait_status = cpu_to_le32(ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
            gpu_control_wait_failed(c, le64_to_cpu(p->message.sequence));
        }
    }
    for (AsbGpuPresent *p = c->host->presents; p; p = p->next) {
        if (p->adapter == c->adapter && p->native_wait_ticket == ticket) {
            p->discarded = p->native_ready = true;
        }
    }
    GHashTableIter iter;
    gpointer opaque;
    g_hash_table_iter_init(&iter, c->host->contexts);
    while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
        AsbGpuContext *context = opaque;
        if (context->adapter == c->adapter && context->native_wait_ticket == ticket) {
            context->native_wait_ticket = 0;
            context->native_failed = true;
        }
    }
    gpu_deferred_flush(c);
    gpu_flush_presents(c->host);
}

/* A future logical fence signal has no native producer sequence yet. Each
 * accepted wait owns one binary native gate. Logical threshold crossings wake
 * that gate; only the consumer's actual native completion retires the ticket.
 * All state here belongs to the VM's BQL, including fence rewinds and teardown. */
static AsbGpuFutureWait *gpu_future_find(AsbGpuControl *c, uint64_t ticket)
{
    for (AsbGpuFutureWait *w = c->future_waits; w; w = w->next) {
        if (w->ticket == ticket) {
            return w;
        }
    }
    return NULL;
}

static void gpu_future_latch_one(AsbGpuControl *c)
{
    for (AsbGpuFutureWait *w = c ? c->future_waits : NULL; w; w = w->next) {
        for (unsigned i = 0; i < w->count; i++) {
            uint64_t value = w->fences[i].backing->value;
            if (value == UINT64_MAX) {
                w->failed = true;
            }
            w->fences[i].ready |= value >= w->fences[i].value;
        }
    }
}

static void gpu_future_latch(AsbGpuHost *host)
{
    if (host) {
        gpu_future_latch_one(host->controls[0]);
        gpu_future_latch_one(host->controls[1]);
    }
}

static void gpu_future_free(AsbGpuFutureWait *w)
{
    for (unsigned i = 0; i < w->count; i++) {
        gpu_fence_backing_unref(w->fences[i].backing);
    }
    g_free(w);
}

static void gpu_future_clear(AsbGpuControl *c)
{
    while (c->future_waits) {
        AsbGpuFutureWait *w = c->future_waits;
        c->future_waits = w->next;
        gpu_future_free(w);
    }
    while (c->wait_dependencies) {
        AsbGpuQueueDependency *dep = c->wait_dependencies;
        c->wait_dependencies = dep->next;
        g_free(dep);
    }
    c->future_count = c->wait_dependency_count = 0;
}

static void gpu_control_fail_queue(AsbGpuControl *c, uint64_t queue)
{
    AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &queue);
    if (q) {
        q->failed = true;
    }
    bool changed;
    do {
        changed = false;
        for (AsbGpuQueueDependency *dep = c->wait_dependencies; dep; dep = dep->next) {
            AsbGpuNativeQueue *consumer = g_hash_table_lookup(c->queues, &dep->consumer);
            if (!consumer || consumer->failed || consumer->completed >= dep->marker) {
                continue;
            }
            for (unsigned i = 0; i < dep->count; i++) {
                AsbGpuNativeQueue *producer = g_hash_table_lookup(c->queues, &dep->producers[i]);
                if (producer && producer->failed) {
                    consumer->failed = changed = true;
                    break;
                }
            }
        }
    } while (changed);
    for (AsbGpuFutureWait *w = c->future_waits; w; w = w->next) {
        q = g_hash_table_lookup(c->queues, &w->queue);
        if (q && q->failed) {
            w->failed = true;
            if (!w->dispatched) {
                w->accepted = true;
            }
        }
    }
    AsbGpuDeferredSignal **link = &c->signals;
    while (*link) {
        AsbGpuDeferredSignal *signal = *link;
        bool failed = false;
        for (unsigned i = 0; i < signal->dependencies; i++) {
            q = g_hash_table_lookup(c->queues, &signal->deps[i].queue);
            failed |= q && q->failed;
        }
        if (!failed) {
            link = &signal->next;
            continue;
        }
        for (unsigned i = 0; i < signal->count; i++) {
            gpu_deferred_publish(signal->fences[i].backing, signal->fences[i].handle, UINT64_MAX);
        }
        gpu_deferred_complete_event(signal);
        *link = signal->next;
        gpu_deferred_free(signal);
    }
    c->signal_tail = c->signals;
    while (c->signal_tail && c->signal_tail->next) {
        c->signal_tail = c->signal_tail->next;
    }
    for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
        uint64_t id = le64_to_cpu(p->message.client);
        q = g_hash_table_lookup(c->queues, &id);
        if (p->native_wait && !p->ready && q && q->failed) {
            p->ready = true;
            p->wait_status = cpu_to_le32(ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
            gpu_control_wait_failed(c, le64_to_cpu(p->message.sequence));
        }
    }
    for (AsbGpuPresent *p = c->host->presents; p; p = p->next) {
        q = g_hash_table_lookup(c->queues, &p->native_queue);
        if (p->adapter == c->adapter && q && q->failed) {
            p->discarded = p->native_ready = true;
        }
    }
    GHashTableIter iter;
    gpointer opaque;
    g_hash_table_iter_init(&iter, c->host->contexts);
    while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
        AsbGpuContext *context = opaque;
        q = g_hash_table_lookup(c->queues, &context->native_queue);
        if (context->adapter == c->adapter && q && q->failed) {
            bool newly_failed = !context->native_failed;
            context->native_failed = true;
            if (newly_failed && c->epoch) {
                /* D3D12 device removal makes its existing monitored fences
                 * return UINT64_MAX. A signal may race after the native
                 * error, so only failing already-deferred signals leaves
                 * synchronous CPU waits stranded on the removed device. */
                GHashTableIter fence_iter;
                gpointer fence_opaque;
                g_hash_table_iter_init(&fence_iter, c->host->fences);
                while (g_hash_table_iter_next(&fence_iter, NULL, &fence_opaque)) {
                    AsbGpuFence *fence = fence_opaque;
                    if (fence->monitored && fence->backing && fence->process == context->process &&
                        fence->device == context->device && gpu_fence_value(fence) != UINT64_MAX) {
                        gpu_deferred_publish(fence->backing, fence->handle, UINT64_MAX);
                    }
                }
            }
        }
    }
    gpu_flush_cpu_waits(c->host);
    gpu_flush_presents(c->host);
}

static void gpu_future_cancel_context(AsbGpuControl *c, uint32_t context)
{
    for (AsbGpuFutureWait *w = c->future_waits; w; w = w->next) {
        if (w->context == context && !w->wake_sent) {
            w->failed = true;
            if (!w->dispatched) {
                w->accepted = true;
            }
            gpu_control_fail_queue(c, w->queue);
        }
    }
}

/* A successfully accepted queue wait owns its fence backing and native
 * marker independently of the CPU context handle. Normal context closure
 * must not turn accepted work into device removal. Process/device teardown
 * still revokes these detached waits through their explicit owner identity. */
static void gpu_future_detach_context(AsbGpuControl *c, uint32_t context)
{
    if (!c) {
        return;
    }
    for (AsbGpuFutureWait *w = c->future_waits; w; w = w->next) {
        if (w->context == context && w->accepted && !w->failed) {
            w->context = 0;
        }
    }
}

static void gpu_future_cancel_owner(AsbGpuControl *c, uint32_t process, uint32_t device)
{
    if (!c) {
        return;
    }
    for (AsbGpuFutureWait *w = c->future_waits; w; w = w->next) {
        if ((!process || w->process == process) && (!device || w->device == device) &&
            !w->wake_sent) {
            w->failed = true;
            if (!w->dispatched) {
                w->accepted = true;
            }
            gpu_control_fail_queue(c, w->queue);
        }
    }
}

static void gpu_future_flush(AsbGpuControl *c)
{
    /* A dependency failure can affect another native queue. Inform the
     * negotiated split worker so it drops unissued logical work without
     * advancing the actual native completion timeline. */
    if (c->epoch) {
        GHashTableIter failed_iter;
        gpointer opaque;
        g_hash_table_iter_init(&failed_iter, c->queues);
        while (g_hash_table_iter_next(&failed_iter, NULL, &opaque)) {
            AsbGpuNativeQueue *q = opaque;
            if (!q->failed || q->failure_notified) {
                continue;
            }
            AsbGpuControlMessage failed = {
                .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                .type = cpu_to_le32(ASB_GPU_CONTROL_QUEUE_FAILED),
                .epoch = cpu_to_le64(c->epoch),
                .client = cpu_to_le64(q->id),
                .sequence = cpu_to_le64(q->completed),
                .status = cpu_to_le32(ASB_GPU_CONTROL_DEVICE_REMOVED),
            };
            if (gpu_control_send(c, &failed)) {
                q->failure_notified = true;
            }
        }
    }
    AsbGpuQueueDependency **dep_link = &c->wait_dependencies;
    while (*dep_link) {
        AsbGpuQueueDependency *dep = *dep_link;
        AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &dep->consumer);
        if (!q || q->completed >= dep->marker ||
            q->failed) {
            *dep_link = dep->next;
            c->wait_dependency_count--;
            g_free(dep);
        } else {
            dep_link = &dep->next;
        }
    }
    AsbGpuFutureWait **link = &c->future_waits;
    while (*link) {
        AsbGpuFutureWait *w = *link;
        bool ready = true;
        for (unsigned i = 0; i < w->count; i++) {
            ready &= w->fences[i].ready || !w->fences[i].backing->owners;
        }
        if (!w->wake_sent && (ready || w->failed)) {
            if (w->failed) {
                gpu_control_fail_queue(c, w->queue);
            }
            AsbGpuControlMessage m = {
                .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                .type = cpu_to_le32(ASB_GPU_CONTROL_FENCE_WAKE),
                .epoch = cpu_to_le64(c->epoch),
                .sequence = cpu_to_le64(w->ticket),
                .status = cpu_to_le32(w->failed ? ASB_GPU_CONTROL_DEVICE_REMOVED : 0),
            };
            if (gpu_control_send(c, &m)) {
                w->wake_sent = true;
            }
        }
        AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &w->queue);
        bool complete = w->accepted && (!w->marker || (q && q->completed >= w->marker) ||
            (!q || q->failed));
        if (complete && w->wake_sent) {
            AsbGpuControlMessage m = {
                .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                .type = cpu_to_le32(ASB_GPU_CONTROL_DROP_FENCE_WAIT),
                .epoch = cpu_to_le64(c->epoch),
                .sequence = cpu_to_le64(w->ticket),
            };
            if (gpu_control_send(c, &m)) {
                *link = w->next;
                c->future_count--;
                gpu_future_free(w);
                continue;
            }
        }
        link = &w->next;
    }
}

static uint32_t gpu_surface_gpu_status(AsbGpuControl *c, AsbGpuSurfaceBacking *backing)
{
    if (!backing->access_queue) {
        return 0;
    }
    c = backing->host->controls[backing->access_adapter];
    if (!c || !c->epoch || backing->access_epoch != c->epoch) {
        return ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED;
    }
    AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &backing->access_queue);
    if (q && q->failed) {
        return ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED;
    }
    return q && q->completed < backing->access_value ? STATUS_PENDING : 0;
}

static bool gpu_surface_pending_before(AsbGpuControl *c, AsbGpuRpcCompletion *pending)
{
    for (AsbGpuRpcCompletion *p = c->pending; p && p != pending; p = p->next) {
        if (!p->blit || p->ready) {
            continue;
        }
        for (unsigned i = 0; i < 2; i++) {
            for (unsigned j = 0; j < 2; j++) {
                if (pending->surfaces[i] && pending->surfaces[i] == p->surfaces[j]) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void gpu_rpc_retire_stale_clients(AsbGpuControl *c)
{
    if (!c) {
        return;
    }
    c->rpc_retire_pending = false;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, c->rpc_clients);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuRpcClient *old = value;
        AsbGpuDevice *device = g_hash_table_lookup(c->host->devices, GUINT_TO_POINTER(old->device));
        if (device && device->process == old->process) {
            continue;
        }
        if (c->epoch) {
            for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
                bool client_request = p->rpc_call || p->native_share_open;
#ifdef ASB_EXTERNAL_HEAPS
                client_request |= p->external_heap;
#endif
                if (client_request && !p->dispatched && !p->ready &&
                    le64_to_cpu(p->message.client) == old->client) {
                    p->message.status = cpu_to_le32(ASB_GPU_CONTROL_DEVICE_REMOVED);
                    p->ready = true;
                }
            }
            AsbGpuControlMessage message = {
                .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                .type = cpu_to_le32(ASB_GPU_CONTROL_CLIENT_EXIT),
                .epoch = cpu_to_le64(c->epoch),
                .client = cpu_to_le64(old->client),
                .sequence = cpu_to_le64(old->process),
            };
            if (!gpu_control_send(c, &message)) {
                c->rpc_retire_pending = true;
                continue;
            }
        }
        GHashTableIter allocations;
        gpointer entry;
        g_hash_table_iter_init(&allocations, c->native_allocations);
        while (g_hash_table_iter_next(&allocations, NULL, &entry)) {
            AsbGpuNativeAllocation *allocation = entry;
            if (allocation->client == old->client) {
                gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED,
                    allocation->client, allocation->object, 0);
                g_hash_table_iter_remove(&allocations);
            }
        }
        g_hash_table_iter_remove(&iter);
    }
}

static void gpu_native_share_event(AsbGpuControl *c, uint32_t type, uint64_t client,
                                   uint64_t object, uint64_t value)
{
    if (!c || c->connection < 0 || !c->epoch ||
        !(c->rpc_features & ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION)) {
        return;
    }
    AsbGpuControlMessage *m = g_new0(AsbGpuControlMessage, 1);
    *m = (AsbGpuControlMessage){
        .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
        .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
        .type = cpu_to_le32(type),
        .epoch = cpu_to_le64(c->epoch),
        .client = cpu_to_le64(client),
        .object = cpu_to_le64(object),
        .value = cpu_to_le64(value),
    };
    g_queue_push_tail(&c->native_share_events, m);
    aio_set_fd_handler(c->host->ctx, c->connection, gpu_control_read, gpu_control_write,
                       NULL, NULL, c);
}

static void gpu_control_flush_one(AsbGpuControl *c)
{
    if (!c) {
        return;
    }
    AsbGpuHost *host = c->host;
    if (c->process_exit_pending) {
        AsbGpuControlMessage message = {
            .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
            .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
            .type = cpu_to_le32(ASB_GPU_CONTROL_PROCESS_EXIT),
            .epoch = cpu_to_le64(c->epoch),
        };
        if (!gpu_control_send(c, &message)) {
            return;
        }
        c->process_exit_pending = false;
    }
    while (!g_queue_is_empty(&c->native_share_events)) {
        if (!gpu_control_send(c, g_queue_peek_head(&c->native_share_events))) {
            return;
        }
        g_free(g_queue_pop_head(&c->native_share_events));
    }
    gpu_future_flush(c);
    if (c->rpc_retire_pending) {
        gpu_rpc_retire_stale_clients(c);
    }
    AsbGpuRpcCompletion **link = &c->pending;
    bool dispatch_blocked = false;
    while (*link) {
        AsbGpuRpcCompletion *p = *link;
        if (p->surface_wait && !p->ready && !gpu_surface_pending_before(c, p)) {
            uint32_t status = gpu_surface_gpu_status(c, p->surfaces[0]);
            if (status != STATUS_PENDING) {
                stl_le_p(p->surface_reply, status);
                p->reply_bytes = status ? 4 : 16;
                p->ready = true;
                if (!status) {
                    trace_asb_gpupv_allocation_lock(p->context, ldq_le_p(p->surface_reply + 8));
                }
            }
        }
        bool independent = p->memory_query || p->clock_query || p->native_share_open;
#ifdef ASB_EXTERNAL_HEAPS
        independent |= p->external_heap;
#endif
        if (!p->ready && !p->dispatched && (!dispatch_blocked || independent)) {
            if (p->blit && gpu_surface_pending_before(c, p)) {
                link = &p->next;
                continue;
            }
            for (unsigned i = 0; i < p->dependency_count; i++) {
                dispatch_blocked |= p->dependencies[i].wait_ticket != 0;
            }
            if (dispatch_blocked && !independent) {
                link = &p->next;
                continue;
            }
            if (p->native_wait) {
                uint64_t consumer = le64_to_cpu(p->message.client);
                AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &consumer);
                if (q && q->proxy && !q->created && c->output_count < ASB_GPU_CONTROL_MAX_PENDING) {
                    AsbGpuControlMessage create = p->message;
                    create.type = cpu_to_le32(ASB_GPU_CONTROL_CREATE_SYNC_QUEUE);
                    create.sequence = create.status = 0;
                    create.object = p->future_wait ? 0 : cpu_to_le64(p->dependencies[0].queue);
                    create.value = cpu_to_le64(q->process);
                    if (gpu_control_send(c, &create)) {
                        q->created = true;
                    }
                }
            }
            unsigned count = p->native_wait && !p->future_wait ? p->dependency_count : 1;
            if (p->blit) {
                AsbGpuBlit *blit = (void *)(host->surface_ram + p->rpc_backing->offset);
                uint32_t status = 0;
                for (unsigned i = 0; i < 2; i++) {
                    AsbGpuSurfaceBacking *backing = p->surfaces[i];
                    uint32_t state = gpu_surface_gpu_status(c, backing);
                    if (state && state != STATUS_PENDING) {
                        status = state;
                    }
                    if (state == STATUS_PENDING && backing->access_adapter != c->adapter) {
                        dispatch_blocked = true;
                        break;
                    }
                    blit->dependencies[i].queue = state == STATUS_PENDING
                                                     ? cpu_to_le64(backing->access_queue) : 0;
                    blit->dependencies[i].value = state == STATUS_PENDING
                                                     ? cpu_to_le64(backing->access_value) : 0;
                }
                if (dispatch_blocked && !status) {
                    link = &p->next;
                    continue;
                }
                if (status) {
                    stl_le_p(p->surface_reply, status);
                    p->ready = true;
                    continue;
                }
                smp_wmb();
            }
            if (c->connection >= 0 && c->epoch &&
                count <= ASB_GPU_CONTROL_MAX_PENDING - c->output_count) {
                for (unsigned i = 0; i < count; i++) {
                    AsbGpuControlMessage m = p->message;
                    uint32_t type = p->native_share_open ? ASB_GPU_CONTROL_NATIVE_SHARE_OPEN
                                    : p->blit ? ASB_GPU_CONTROL_BLIT
                                    : p->memory_query ? ASB_GPU_CONTROL_QUERY_MEMORY
                                    : p->clock_query ? ASB_GPU_CONTROL_QUERY_CLOCK
                                    : p->future_wait ? ASB_GPU_CONTROL_FUTURE_WAIT
                                    : p->native_wait ? ASB_GPU_CONTROL_NATIVE_WAIT
                                    : ASB_GPU_CONTROL_RPC_CALL;
                    m.type = cpu_to_le32(type);
                    m.status = cpu_to_le32(p->blit ? 0
                                          : p->rpc_backing ? p->rpc_pid
                                                           : p->native_wait && i + 1 == count);
#ifdef ASB_EXTERNAL_HEAPS
                    if (p->external_heap) {
                        m.type = cpu_to_le32(ASB_GPU_CONTROL_PREPARE_EXTERNAL_HEAP);
                        m.sequence = cpu_to_le64(
                            (le64_to_cpu(p->admission_surface.resource_key) << 32) |
                            le32_to_cpu(p->admission_surface.slot));
                        m.object = cpu_to_le64(p->external_device);
                        m.value = p->admission_surface.bytes;
                    }
#endif
                    if (le32_to_cpu(m.type) == ASB_GPU_CONTROL_RPC_CALL) {
                        m.reserved = cpu_to_le32(p->rpc_process);
                    }
                    if (p->native_wait && !p->future_wait) {
                        m.object = cpu_to_le64(p->dependencies[i].queue);
                        m.value = cpu_to_le64(p->dependencies[i].value);
                    }
                    if (!gpu_control_send(c, &m)) {
                        abort(); /* Reserved the entire bounded group above. */
                    }
                }
                p->dispatched = true;
                if (p->future_wait) {
                    AsbGpuFutureWait *wait = gpu_future_find(c, le64_to_cpu(p->message.sequence));
                    if (wait) {
                        wait->dispatched = true;
                    }
                }
            } else {
                dispatch_blocked = true;
            }
        }
        if (!p->ready) {
            link = &p->next;
            continue;
        }
        if (p->clock_query && !ldl_le_p(p->clock_reply)) {
            AsbGpuPvClockSample sample;
            if (!gpu_clock_sample(0, &sample) || sample.generation != p->clock_generation) {
                memset(p->clock_reply, 0, sizeof(p->clock_reply));
                stl_le_p(p->clock_reply, ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
            }
        }
        VMBusChannel *chan = p->request ? p->request->chan : NULL;
        if (p->rpc_call && p->message.status && !p->dispatched) {
            p->message.object = 0;
            p->message.value = cpu_to_le64(ASB_GPU_RPC_NOT_ACCEPTED);
        }
        void *payload = p->blit || p->surface_wait ? (void *)p->surface_reply
                        : p->memory_query ? (void *)p->memory_values
                        : p->clock_query ? (void *)p->clock_reply
                        : p->native_wait ? (void *)&p->wait_status
                                         : (void *)&p->message;
        unsigned bytes =
            p->memory_query
                ? (p->message.status ? 0 : sizeof(p->memory_values))
                : p->clock_query ? sizeof(p->clock_reply)
                : (p->native_wait ? sizeof(p->wait_status)
                                  : (p->reply_bytes ? p->reply_bytes : sizeof(p->message)));
        if (chan && vmbus_channel_is_open(chan)) {
            int result = vmbus_channel_reserve(chan, 0, bytes);
            if (!result) {
                result = vmbus_channel_send_completion(p->request, payload, bytes);
            }
            if (p->blit || p->surface_wait) {
                trace_asb_gpupv_response(false, p->blit ? 38 : 23,
                                         ldl_le_p(p->surface_reply), bytes, result);
            } else if (p->clock_query) {
                trace_asb_gpupv_response(false, DXG_QUERY_CLOCK_CALIBRATION,
                                         ldl_le_p(p->clock_reply), bytes, result);
            }
            if (result < 0) {
                link = &p->next;
                continue;
            }
        }
        *link = p->next;
        c->pending_count--;
#ifdef ASB_EXTERNAL_HEAPS
        if (p->external_heap && (p->message.status || !chan ||
                                 !vmbus_channel_is_open(chan))) {
            gpu_external_heap_cancel_pending(c, p);
        }
#endif
        if (p->native_wait && !p->dispatched) {
            gpu_control_wait_failed(c, le64_to_cpu(p->message.sequence));
        }
        if (p->native_share_open && !p->message.status &&
            (!chan || !vmbus_channel_is_open(chan))) {
            gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_DROP_VIEW,
                le64_to_cpu(p->message.client), le64_to_cpu(p->message.object), 0);
        }
        if (p->request) {
            vmbus_free_req(p->request);
        }
        gpu_surface_backing_unref(p->rpc_backing);
        gpu_surface_backing_unref(p->surfaces[0]);
        gpu_surface_backing_unref(p->surfaces[1]);
        g_free(p);
    }
    c->pending_tail = c->pending;
    while (c->pending_tail && c->pending_tail->next) {
        c->pending_tail = c->pending_tail->next;
    }
    if (!dispatch_blocked) {
        GHashTableIter iter;
        gpointer opaque;
        g_hash_table_iter_init(&iter, c->queues);
        while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
            AsbGpuNativeQueue *q = opaque;
            if (q->proxy && q->created && q->drop_needed && !q->drop_sent) {
                AsbGpuControlMessage drop = {
                    .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                    .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                    .type = cpu_to_le32(ASB_GPU_CONTROL_DROP_SYNC_QUEUE),
                    .epoch = cpu_to_le64(c->epoch),
                    .client = cpu_to_le64(q->id),
                };
                if (!gpu_control_send(c, &drop)) {
                    break;
                }
                q->drop_sent = true;
            }
        }
    }
    GHashTableIter closures;
    gpointer key;
    g_hash_table_iter_init(&closures, c->surface_closures);
    while (g_hash_table_iter_next(&closures, &key, NULL)) {
        AsbGpuSurfaceBacking *backing = g_hash_table_lookup(host->retired_surfaces, key);
        if (!backing) {
            backing = g_hash_table_lookup(host->surface_backings, key);
            if (backing && !gpu_surface_system_memory(backing)) {
                backing = NULL;
            }
        }
        if (backing) {
            AsbGpuControlMessage message = {
                .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                .type = cpu_to_le32(ASB_GPU_CONTROL_SURFACE_CLOSED),
                .epoch = cpu_to_le64(c->epoch),
                .client = cpu_to_le64(backing->slot + 1),
                .sequence = backing->surface.resource_key,
                .object = backing->surface.epoch,
            };
            if (!gpu_control_send(c, &message)) {
                break;
            }
        }
        g_hash_table_iter_remove(&closures);
    }
    gpu_flush_budget_change(host);
}

static void gpu_control_flush(AsbGpuHost *host)
{
    if (host) {
        gpu_control_flush_one(host->controls[0]);
        gpu_control_flush_one(host->controls[1]);
    }
}

static void gpu_control_cancel_channel_one(AsbGpuControl *c, VMBusChannel *chan)
{
    if (!c) {
        return;
    }
    AsbGpuRpcCompletion **link = &c->pending;
    while (*link) {
        AsbGpuRpcCompletion *p = *link;
        if (!p->request || p->request->chan != chan) {
            link = &p->next;
            continue;
        }
        if ((p->blit || p->native_share_open) && p->dispatched && !p->ready) {
            vmbus_free_req(p->request);
            p->request = NULL;
            link = &p->next;
            continue;
        }
        if (p->native_wait && !p->dispatched) {
            gpu_control_wait_failed(c, le64_to_cpu(p->message.sequence));
        }
        if (p->native_share_open && p->ready && !p->message.status) {
            gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_DROP_VIEW,
                le64_to_cpu(p->message.client), le64_to_cpu(p->message.object), 0);
        }
        *link = p->next;
        c->pending_count--;
#ifdef ASB_EXTERNAL_HEAPS
        if (p->external_heap) {
            gpu_external_heap_cancel_pending(c, p);
        }
#endif
        vmbus_free_req(p->request);
        gpu_surface_backing_unref(p->rpc_backing);
        gpu_surface_backing_unref(p->surfaces[0]);
        gpu_surface_backing_unref(p->surfaces[1]);
        g_free(p);
    }
    c->pending_tail = c->pending;
    while (c->pending_tail && c->pending_tail->next) {
        c->pending_tail = c->pending_tail->next;
    }
}

static void gpu_control_cancel_channel(AsbGpuHost *host, VMBusChannel *chan)
{
    gpu_control_cancel_channel_one(host->controls[0], chan);
    gpu_control_cancel_channel_one(host->controls[1], chan);
}

static void gpu_control_disconnect(AsbGpuControl *c)
{
    if (c->epoch && c->host->budget) {
        qatomic_and(&c->host->budget->page->ready_adapters, ~(1u << c->adapter));
    }
    if (c->connection >= 0) {
        aio_set_fd_handler(c->host->ctx, c->connection, NULL, NULL, NULL, NULL, NULL);
        close(c->connection);
    }
    c->connection = -1;
#ifdef ASB_EXTERNAL_HEAPS
    if (c->rpc_features & ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP) {
        asb_gpu_rendezvous_close_receive();
    }
#endif
    if (c->epoch) {
        GHashTableIter failed_queues;
        gpointer value;
        g_hash_table_iter_init(&failed_queues, c->queues);
        while (g_hash_table_iter_next(&failed_queues, NULL, &value)) {
            AsbGpuNativeQueue *q = value;
            gpu_control_fail_queue(c, q->id);
        }
    }
    c->epoch = c->rpc_features = 0;
    c->local_memory_budget = 0;
    GHashTableIter processes;
    gpointer process_value;
    g_hash_table_iter_init(&processes, c->host->processes);
    while (g_hash_table_iter_next(&processes, NULL, &process_value)) {
        AsbGpuProcess *process = process_value;
        memset(process->native_usage[c->adapter], 0, sizeof(process->native_usage[c->adapter]));
    }
    AsbGpuControl *other = c->host->controls[1 - c->adapter];
    if (!other || !other->epoch) {
        c->host->budget_change_pending = false;
    }
    g_hash_table_remove_all(c->rpc_clients);
    g_hash_table_remove_all(c->native_allocations);
    g_queue_clear_full(&c->native_share_events, g_free);
    c->native_share_serial = 0;
    c->rpc_retire_pending = false;
    c->process_exit_pending = false;
    /* No accepted old-epoch request can consume these tickets after worker
     * loss. Refund only unpublished admissions; live allocation lifetimes
     * continue to follow their ordinary KMT/NT-object references. */
    GHashTableIter reservations;
    gpointer opaque;
    g_hash_table_iter_init(&reservations, c->host->surface_reservations);
    while (g_hash_table_iter_next(&reservations, NULL, &opaque)) {
        AsbGpuAllocation *a = opaque;
        AsbGpuDevice *d = g_hash_table_lookup(c->host->devices,
                                               GUINT_TO_POINTER(a->reservation_device));
        if (d && d->adapter == c->adapter) {
            g_hash_table_iter_remove(&reservations);
        }
    }
    c->wait_ticket = c->release_serial = c->release_ack = 0;
    gpu_future_clear(c);
    gpu_deferred_cancel(c, 0, true);
    for (AsbGpuPresent *p = c->host->presents; p; p = p->next) {
        if (p->adapter == c->adapter) {
            p->discarded = p->native_ready = true;
        }
    }
    GHashTableIter contexts;
    g_hash_table_iter_init(&contexts, c->host->contexts);
    while (g_hash_table_iter_next(&contexts, NULL, &opaque)) {
        AsbGpuContext *context = opaque;
        if (context->adapter == c->adapter && context->native_queue) {
            context->native_failed = true;
        }
    }
    gpu_flush_presents(c->host);
    g_hash_table_remove_all(c->queues);
    while (c->output_count) {
        AsbGpuControlOutput *out = &c->output[c->output_head];
        g_clear_pointer(&out->payload, g_bytes_unref);
        if (out->fd >= 0) {
            close(out->fd);
            out->fd = -1;
        }
        c->output_head = (c->output_head + 1) % ASB_GPU_CONTROL_MAX_PENDING;
        c->output_count--;
    }
    c->input_bytes = c->output_bytes = c->output_head = c->output_count = 0;
    g_hash_table_remove_all(c->surface_closures);
    for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
        p->message.status = cpu_to_le32(ASB_GPU_CONTROL_DEVICE_REMOVED);
        p->wait_status = cpu_to_le32(ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
        stl_le_p(p->surface_reply, ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
        if (p->blit || p->surface_wait) {
            p->reply_bytes = 4;
        }
        if (p->clock_query) {
            memset(p->clock_reply, 0, sizeof(p->clock_reply));
            stl_le_p(p->clock_reply, ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
        }
        p->ready = true;
    }
    gpu_control_flush(c->host);
}

static bool gpu_control_send_payload(AsbGpuControl *c, const AsbGpuControlMessage *message,
                                     GBytes *payload, int fd)
{
    if (!c || c->connection < 0 || !c->epoch || c->output_count == ASB_GPU_CONTROL_MAX_PENDING) {
        return false;
    }
    AsbGpuControlOutput *out = &c->output[(c->output_head + c->output_count) %
                                         ASB_GPU_CONTROL_MAX_PENDING];
    *out = (AsbGpuControlOutput){ .message = *message, .payload = payload, .fd = fd };
    c->output_count++;
    aio_set_fd_handler(c->host->ctx, c->connection, gpu_control_read, gpu_control_write,
                       NULL, NULL, c);
    return true;
}

static bool gpu_control_send(AsbGpuControl *c, const AsbGpuControlMessage *message)
{
    return gpu_control_send_payload(c, message, NULL, -1);
}

static bool gpu_clock_sample(uint64_t host_ns, AsbGpuPvClockSample *sample)
{
    AsbGpuPvClockSource source = qatomic_load_acquire(&gpu_clock_source);
    return source && source(host_ns, sample);
}

static bool gpu_control_clock_sample(AsbGpuControl *c, AsbGpuRpcCompletion *p,
                                     const AsbGpuControlMessage *m)
{
    uint64_t gpu_frequency = le64_to_cpu(m->client);
    uint64_t gpu_counter = le64_to_cpu(m->object);
    uint64_t host_ns = le64_to_cpu(m->value);
    uint32_t status = le32_to_cpu(m->status);
    if ((status && (gpu_frequency || gpu_counter || host_ns)) ||
        (!status && (!gpu_frequency || !host_ns))) {
        return false;
    }
    status = status ? STATUS_NOT_SUPPORTED : ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED;
    if (gpu_frequency) {
        uint32_t process = le64_to_cpu(p->message.client);
        AsbGpuProcess *owner =
            g_hash_table_lookup(c->host->processes, GUINT_TO_POINTER(process));
        AsbGpuPvClockSample sample;
        if (owner && owner->clock[c->adapter].worker_epoch == c->epoch &&
            gpu_clock_sample(host_ns, &sample) && sample.generation == p->clock_generation &&
            owner->clock[c->adapter].counter_origin == sample.origin &&
            owner->clock[c->adapter].counter_frequency == sample.frequency && sample.counter >= p->clock_begin) {
            const AsbGpuClockMapping *anchor = &owner->clock[c->adapter];
            __int128 delta = (__int128)sample.counter - anchor->counter;
            __int128 qpc = anchor->qpc + delta * anchor->qpc_frequency / sample.frequency;
            if (qpc >= 0 && qpc <= INT64_MAX) {
                status = 0;
                stq_le_p(p->clock_reply + 4, gpu_frequency);
                stq_le_p(p->clock_reply + 12, gpu_counter);
                stq_le_p(p->clock_reply + 20, qpc);
            }
        }
    }
    stl_le_p(p->clock_reply, status);
    p->ready = true;
    return true;
}

static void gpu_control_release_ack(AsbGpuControl *c)
{
    if (c->release_ack == c->release_serial) {
        return;
    }
    /* Every previously accepted dependency must enter the stream before a
     * retirement watermark can allow its producer's native fence to die. */
    for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
        if (p->native_wait && !p->ready && !p->dispatched) {
            return;
        }
    }
    AsbGpuControlMessage m = {
        .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
        .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
        .type = cpu_to_le32(ASB_GPU_CONTROL_RELEASE_ACK),
        .epoch = cpu_to_le64(c->epoch),
        .sequence = cpu_to_le64(c->release_serial),
    };
    if (gpu_control_send(c, &m)) {
        c->release_ack = c->release_serial;
    }
}

static void gpu_control_write(void *opaque)
{
    AsbGpuControl *c = opaque;
    assert(in_aio_context_home_thread(c->host->ctx));
    for (unsigned processed = 0;
         c->output_count && processed < ASB_GPU_CONTROL_MAX_PENDING; processed++) {
        AsbGpuControlOutput *out = &c->output[c->output_head];
        AsbGpuControlMessage *m = &out->message;
        /* Track short writes rather than replaying an accepted prefix. */
        unsigned offset = c->output_bytes;
        gsize payload_bytes = 0;
        const uint8_t *payload = out->payload ? g_bytes_get_data(out->payload, &payload_bytes) : NULL;
        ssize_t n;
        if (out->fd >= 0) {
            struct iovec iov = {m, sizeof(*m)};
            union {
                struct cmsghdr align;
                uint8_t bytes[CMSG_SPACE(sizeof(int))];
            } ancillary = {0};
            struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
                .msg_control = ancillary.bytes, .msg_controllen = sizeof(ancillary.bytes) };
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &out->fd, sizeof(out->fd));
            assert(!offset);
            n = sendmsg(c->connection, &msg, 0);
            if (n > 0) {
                close(out->fd);
                out->fd = -1;
            }
        } else if (offset < sizeof(*m)) {
            n = send(c->connection, (uint8_t *)m + offset, sizeof(*m) - offset, 0);
        } else {
            gsize payload_offset = offset - sizeof(*m);
            n = send(c->connection, payload + payload_offset, payload_bytes - payload_offset, 0);
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            gpu_control_flush(c->host);
            gpu_control_release_ack(c);
            return;
        }
        if (n <= 0) {
            gpu_control_disconnect(c);
            return;
        }
        c->output_bytes += n;
        if (c->output_bytes != sizeof(*m) + payload_bytes) {
            continue;
        }
        g_clear_pointer(&out->payload, g_bytes_unref);
        c->output_bytes = 0;
        c->output_head = (c->output_head + 1) % ASB_GPU_CONTROL_MAX_PENDING;
        c->output_count--;
    }
    gpu_control_flush(c->host);
    gpu_control_release_ack(c);
    if (c->connection >= 0) {
        aio_set_fd_handler(c->host->ctx, c->connection, gpu_control_read,
                           (c->output_count || c->process_exit_pending ||
                            !g_queue_is_empty(&c->native_share_events)) ?
                               gpu_control_write : NULL, NULL, NULL, c);
    }
}

static void gpu_control_read(void *opaque)
{
    AsbGpuControl *c = opaque;
    assert(in_aio_context_home_thread(c->host->ctx));
    for (unsigned processed = 0; processed < ASB_GPU_CONTROL_MAX_PENDING; processed++) {
        ssize_t n =
            recv(c->connection, c->input + c->input_bytes, sizeof(c->input) - c->input_bytes, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            gpu_control_flush(c->host);
            gpu_control_release_ack(c);
            return;
        }
        if (n <= 0) {
            gpu_control_disconnect(c);
            return;
        }
        c->input_bytes += n;
        if (c->input_bytes != sizeof(c->input)) {
            continue;
        }
        AsbGpuControlMessage m;
        memcpy(&m, c->input, sizeof(m));
        c->input_bytes = 0;
        if (le64_to_cpu(m.magic) != ASB_GPU_CONTROL_MAGIC ||
            le32_to_cpu(m.version) != ASB_GPU_CONTROL_VERSION || m.reserved) {
            gpu_control_disconnect(c);
            return;
        }
        uint64_t allowed_features = ASB_GPU_CONTROL_REQUIRED_FEATURES;
#ifdef ASB_EXTERNAL_HEAPS
        socklen_t peer_size = sizeof(c->external_peer);
        if (le32_to_cpu(m.type) == ASB_GPU_CONTROL_HELLO && !c->epoch &&
            (le64_to_cpu(m.value) & ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP) &&
            c->adapter == (c->host->controls[1] ? 1u : 0u) &&
            !c->external_peer_seen &&
            asb_gpu_rendezvous_receive_port() && gpu_external_capable(c->host) &&
            getsockopt(c->connection, SOL_LOCAL, LOCAL_PEERTOKEN,
                       &c->external_peer, &peer_size) == 0 &&
            peer_size == sizeof(c->external_peer)) {
            allowed_features |= ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP;
        }
#endif
#ifdef CONFIG_DARWIN
        uid_t peer_uid;
        gid_t peer_gid;
        if (le32_to_cpu(m.type) == ASB_GPU_CONTROL_HELLO && !c->epoch && geteuid() &&
            !getpeereid(c->connection, &peer_uid, &peer_gid) && peer_uid == geteuid()) {
            allowed_features |= ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION;
            if (gpu_system_memory_capable()) {
                allowed_features |= ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY;
                if (c->host->budget) {
                    allowed_features |= ASB_GPU_CONTROL_FEATURE_SHARED_BUDGET;
                }
            }
        }
#endif
        if (qatomic_read(&gpu_clock_source))
            allowed_features |= ASB_GPU_CONTROL_FEATURE_CLOCK;
        const uint64_t features = le64_to_cpu(m.value);
        if (le32_to_cpu(m.type) == ASB_GPU_CONTROL_HELLO && !c->epoch && m.epoch && !m.client &&
            !m.sequence && !m.status && c->host->budget &&
            le64_to_cpu(m.epoch) == c->host->surface_epoch &&
            le64_to_cpu(m.object) == ASB_GPU_RPC_MAGIC &&
            (features & ASB_GPU_CONTROL_REQUIRED_FEATURES) == ASB_GPU_CONTROL_REQUIRED_FEATURES &&
            !(features & ~allowed_features)) {
            c->epoch = le64_to_cpu(m.epoch);
            c->rpc_features = features;
            c->local_memory_budget = c->host->budget->page->capacity;
            qatomic_or(&c->host->budget->page->ready_adapters, 1u << c->adapter);
#ifdef ASB_EXTERNAL_HEAPS
            c->external_peer_seen |=
                (c->rpc_features & ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP) != 0;
#endif
            continue;
        }
        if (!c->epoch || le64_to_cpu(m.epoch) != c->epoch) {
            gpu_control_disconnect(c);
            return;
        }
        uint32_t type = le32_to_cpu(m.type);
        if (type == ASB_GPU_CONTROL_NATIVE_SHARE_RESULT) {
            if (!(c->rpc_features & ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION) ||
                !m.client || !m.sequence || m.value || (!!m.status == !!m.object)) {
                gpu_control_disconnect(c);
                return;
            }
            AsbGpuRpcCompletion *p;
            for (p = c->pending; p; p = p->next) {
                if (p->native_share_open && p->dispatched && !p->ready &&
                    p->message.client == m.client && p->message.sequence == m.sequence) {
                    break;
                }
            }
            if (!p) {
                gpu_control_disconnect(c);
                return;
            }
            p->message.status = m.status;
            p->message.object = m.object;
            p->message.sequence = 0;
            p->ready = true;
            continue;
        }
#ifdef ASB_EXTERNAL_HEAPS
        if (type == ASB_GPU_CONTROL_EXTERNAL_HEAP_RESULT) {
            if (!gpu_external_heap_result(c, &m)) {
                gpu_control_disconnect(c);
                return;
            }
            continue;
        }
#endif
        if (type == ASB_GPU_CONTROL_SYSTEM_HEAP_RELEASED) {
            uint64_t slot = le64_to_cpu(m.client), key = le64_to_cpu(m.sequence);
            if (!(c->rpc_features & ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY) ||
                !slot || slot > c->host->surface_slots || !key || key > UINT32_MAX ||
                m.status || m.value || le64_to_cpu(m.object) != c->host->surface_epoch) {
                gpu_control_disconnect(c);
                return;
            }
            AsbGpuSurfaceBacking *backing = g_hash_table_lookup(c->host->surface_backings, gpu_surface_slot_key(slot - 1));
            if (backing && le64_to_cpu(backing->surface.resource_key) == key &&
                backing->owner_adapter == c->adapter && gpu_surface_system_memory(backing)) {
                gpu_system_heap_release_pin(backing);
            }
            continue;
        }
        if (type == ASB_GPU_CONTROL_SURFACE_RETIRED) {
            uint64_t slot = le64_to_cpu(m.client), key = le64_to_cpu(m.sequence);
            if (!slot || slot > c->host->surface_slots || !key || key > UINT32_MAX || m.status ||
                m.value || le64_to_cpu(m.object) != c->host->surface_epoch) {
                gpu_control_disconnect(c);
                return;
            }
            AsbGpuSurfaceBacking *backing = g_hash_table_lookup(c->host->retired_surfaces, gpu_surface_slot_key(slot - 1));
            /* A new allocation may already have collected this completed pin.
             * Match the immutable allocation key before touching a reused slot. */
            if (backing && le64_to_cpu(backing->surface.resource_key) == key) {
                gpu_surface_collect_retired(c->host, slot - 1);
            }
            continue;
        }
        if (type == ASB_GPU_CONTROL_NATIVE_WAIT_ACCEPTED) {
            uint64_t id = le64_to_cpu(m.client), ticket = le64_to_cpu(m.sequence);
            AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &id);
            if (!id || !ticket || ticket > c->wait_ticket || m.object ||
                (!m.status && (!q || !m.value || le64_to_cpu(m.value) > q->submitted))) {
                gpu_control_disconnect(c);
                return;
            }
            AsbGpuRpcCompletion *p;
            for (p = c->pending; p; p = p->next) {
                if (p->native_wait && !p->ready && p->message.client == m.client &&
                    p->message.sequence == m.sequence) {
                    break;
                }
            }
            AsbGpuFutureWait *future = gpu_future_find(c, ticket);
            if (future) {
                future->accepted = true;
                future->marker = le64_to_cpu(m.value);
                future->failed |= m.status != 0;
            }
            if (p && !p->future_wait && !m.status) {
                AsbGpuQueueDependency *dep = g_new0(AsbGpuQueueDependency, 1);
                dep->consumer = id;
                dep->marker = le64_to_cpu(m.value);
                dep->count = p->dependency_count;
                for (unsigned i = 0; i < dep->count; i++) {
                    dep->producers[i] = p->dependencies[i].queue;
                    AsbGpuNativeQueue *producer =
                        g_hash_table_lookup(c->queues, &dep->producers[i]);
                    if (producer && producer->failed) {
                        q->failed = true;
                    }
                }
                dep->next = c->wait_dependencies;
                c->wait_dependencies = dep;
                c->wait_dependency_count++;
            }
            if (m.status || (q && q->failed)) {
                gpu_control_fail_queue(c, id);
                gpu_control_wait_failed(c, ticket);
            } else {
                gpu_control_wait_resolved(c, ticket, id, le64_to_cpu(m.value));
            }
            uint32_t wait_status =
                m.status || (q && q->failed) ? ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED : 0;
            trace_asb_gpupv_native_wait_accept(id, ticket, le64_to_cpu(m.value), wait_status);
            if (p) {
                p->wait_status = cpu_to_le32(wait_status);
                p->ready = true;
            }
            gpu_control_flush(c->host);
            continue;
        }
        if ((type >= ASB_GPU_CONTROL_QUEUE_CREATE && type <= ASB_GPU_CONTROL_QUEUE_RELEASE) ||
            type == ASB_GPU_CONTROL_QUEUE_FAILED) {
            if (!gpu_control_queue_message(c, &m)) {
                gpu_control_disconnect(c);
                return;
            }
            continue;
        }
        if (type == ASB_GPU_CONTROL_MEMORY_INFO) {
            AsbGpuRpcCompletion *p;
            for (p = c->pending; p; p = p->next) {
                if (p->memory_query && !p->ready && p->message.epoch == m.epoch &&
                    p->message.client == m.client && p->message.sequence == m.sequence) {
                    uint64_t budget = le64_to_cpu(m.object), usage = le64_to_cpu(m.value);
                    uint64_t limit =
                        p->message.value ? 0 : c->host->surface_bytes - c->host->surface_data_offset;
                    bool shared_budget = c->host->budget && (c->rpc_features & ASB_GPU_CONTROL_FEATURE_SHARED_BUDGET);
                    if ((!m.status && (budget > limit ||
                         (p->message.value && usage > (shared_budget ? __atomic_load_n(&c->host->budget->page->shared_capacity, __ATOMIC_ACQUIRE) : 0)))) ||
                        (m.status && (m.object || m.value))) {
                        gpu_control_disconnect(c);
                        return;
                    }
                    const unsigned segment = le64_to_cpu(p->message.value);
                    if (!m.status) {
                        uint32_t handle = le64_to_cpu(p->message.client);
                        AsbGpuProcess *process = g_hash_table_lookup(c->host->processes,
                            GUINT_TO_POINTER(handle));
                        if (process && process->published) {
                            process->native_usage[c->adapter][segment] = usage;
                        }
                        if (segment) {
                            budget = gpu_system_memory_budget(c);
                            if (budget) {
                                uint64_t shared = gpu_surface_process_usage(c->host, handle, c->adapter, true);
                                usage += MIN(shared, UINT64_MAX - usage);
                            }
                        } else {
                            if (c->host->budget) {
                                budget = MIN(budget, c->host->budget->page->capacity);
                                c->local_memory_budget = budget;
                            }
                            uint64_t shared = gpu_surface_process_usage(c->host, handle, c->adapter, false);
                            usage += MIN(shared, UINT64_MAX - usage);
                        }
                        if (gpu_memory_reservations_supported(c) && process && process->published) {
                            p->memory_values[2] = cpu_to_le64(process->memory_reservation[c->adapter][segment]);
                            p->memory_values[3] = cpu_to_le64(gpu_reservation_available(c, process, segment, budget));
                        }
                        if (c->host->budget && (!segment || shared_budget)) {
                            AsbGpuBudgetPage *page = c->host->budget->page;
                            uint64_t committed = __atomic_load_n(segment ? &page->shared_committed : &page->committed,
                                                                 __ATOMIC_ACQUIRE);
                            uint64_t available = budget - MIN(budget, committed);
                            available = gpu_composition_available(c, process, segment, available);
                            budget = MIN(budget, usage + MIN(available, UINT64_MAX - usage));
                        }
                    }
                    p->memory_values[0] = cpu_to_le64(budget);
                    p->memory_values[1] = cpu_to_le64(usage);
                    p->message.status = m.status;
                    p->ready = true;
                    break;
                }
            }
            gpu_control_flush(c->host);
            continue;
        }
        if (type == ASB_GPU_CONTROL_CLOCK_SAMPLE &&
            (c->rpc_features & ASB_GPU_CONTROL_FEATURE_CLOCK)) {
            for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
                if (p->clock_query && p->dispatched && !p->ready &&
                    p->message.sequence == m.sequence) {
                    if (!gpu_control_clock_sample(c, p, &m)) {
                        gpu_control_disconnect(c);
                        return;
                    }
                    break;
                }
            }
            gpu_control_flush(c->host);
            continue;
        }
        if (type == ASB_GPU_CONTROL_BLIT_ACCEPTED) {
            AsbGpuRpcCompletion *p;
            for (p = c->pending; p; p = p->next) {
                if (p->blit && p->dispatched && !p->ready && p->message.epoch == m.epoch &&
                    p->message.client == m.client && p->message.sequence == m.sequence) {
                    break;
                }
            }
            uint64_t queue = le64_to_cpu(m.client), value = le64_to_cpu(m.object);
            AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &queue);
            uint32_t hr = le32_to_cpu(m.status);
            if (!p || m.value || (hr ? value != 0 : !q || !value || value > q->submitted)) {
                gpu_control_disconnect(c);
                return;
            }
            uint32_t status = !hr ? 0
                              : hr == 0x80070057 ? STATUS_INVALID_PARAMETER
                              : hr == 0x8007000e ? STATUS_NO_MEMORY
                              : hr == 0x80004001 ? STATUS_NOT_SUPPORTED
                                                : ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED;
            if (!status) {
                for (unsigned i = 0; i < 2; i++) {
                    p->surfaces[i]->access_adapter = c->adapter;
                    p->surfaces[i]->access_epoch = c->epoch;
                    p->surfaces[i]->access_queue = queue;
                    p->surfaces[i]->access_value = value;
                }
            }
            stl_le_p(p->surface_reply, status);
            p->ready = true;
            gpu_control_flush(c->host);
            continue;
        }
        bool native_receipt = m.object && !m.status &&
            (c->rpc_features & ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION);
        if (type != ASB_GPU_CONTROL_COMPLETE || (!native_receipt && m.object) ||
            (!native_receipt && m.value && (!m.status || le64_to_cpu(m.value) != ASB_GPU_RPC_NOT_ACCEPTED))) {
            gpu_control_disconnect(c);
            return;
        }
        AsbGpuRpcCompletion *p;
        for (p = c->pending; p; p = p->next) {
            if (!p->native_wait && !p->clock_query && p->message.epoch == m.epoch &&
                p->message.client == m.client &&
                p->message.sequence == m.sequence && !p->ready) {
                if (native_receipt) {
                    uint64_t client = le64_to_cpu(m.client);
                    uint64_t object = le64_to_cpu(m.object);
                    AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
                    if (!p->rpc_call) {
                        gpu_control_disconnect(c);
                        return;
                    }
                    AsbGpuNativeAllocation *allocation =
                        g_hash_table_lookup(c->native_allocations, &object);
                    if (!bound || bound->process != p->rpc_process) {
                        if (m.value) {
                            gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED, client, object, 0);
                        }
                        m.object = m.value = 0;
                    } else if (m.value) {
                        if (allocation) {
                            gpu_control_disconnect(c);
                            return;
                        }
                        allocation = g_try_new0(AsbGpuNativeAllocation, 1);
                        if (allocation) {
                            allocation->object = object;
                            allocation->client = client;
                            allocation->process = bound->process;
                            allocation->device = bound->device;
                            allocation->bytes = le64_to_cpu(m.value);
                            g_hash_table_insert(c->native_allocations, &allocation->object, allocation);
                        } else {
                            gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED, client, object, 0);
                        }
                    } else if (allocation) {
                        if (allocation->client != client || allocation->process != bound->process) {
                            gpu_control_disconnect(c);
                            return;
                        }
                        gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED, client, object, 0);
                        g_hash_table_remove(c->native_allocations, &object);
                    }
                    m.object = m.value = 0;
                }
                p->message = m;
                if (m.value && !p->rpc_call) {
                    gpu_control_disconnect(c);
                    return;
                }
                p->ready = true;
                break;
            }
        }
        if (!p) {
            /* A channel may close while its already-dispatched work finishes.
             * No request remains to complete in that case. */
            if (native_receipt && m.value) {
                gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED,
                    le64_to_cpu(m.client), le64_to_cpu(m.object), 0);
            }
            continue;
        }
        gpu_control_flush(c->host);
    }
    gpu_control_flush(c->host);
    gpu_control_release_ack(c);
}

static void gpu_control_accept(void *opaque)
{
    AsbGpuControl *c = opaque;
    assert(in_aio_context_home_thread(c->host->ctx));
    int fd = qemu_accept(c->listener, NULL, NULL);
    if (fd < 0) {
        return;
    }
    if (c->connection >= 0 || !qemu_set_blocking(fd, false, NULL)) {
        close(fd);
        return;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    c->connection = fd;
    aio_set_fd_handler(c->host->ctx, fd, gpu_control_read, NULL, NULL, NULL, c);
}

static bool gpu_control_realize(AsbGpuHost *host, const char *surface_path, unsigned adapter, Error **errp)
{
    g_autofree char *directory = g_path_get_dirname(surface_path);
    g_autofree char *path = g_build_filename(directory, adapter ? "gpu-control-test.sock" : "gpu-control.sock", NULL);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof(address.sun_path)) {
        error_setg(errp, "GPU control socket path is too long");
        return false;
    }
    pstrcpy(address.sun_path, sizeof(address.sun_path), path);
    struct stat existing;
    if (!lstat(path, &existing)) {
        if (!S_ISSOCK(existing.st_mode) || existing.st_uid != getuid()) {
            error_setg(errp, "GPU control socket path is occupied");
            return false;
        }
        int probe = qemu_socket(AF_UNIX, SOCK_STREAM, 0);
        int result = probe < 0 ? -1 : connect(probe, (struct sockaddr *)&address, sizeof(address));
        int saved = errno;
        if (probe >= 0) {
            close(probe);
        }
        if (result == 0 || saved != ECONNREFUSED || unlink(path)) {
            error_setg(errp, "GPU control socket is active or cannot be replaced");
            return false;
        }
    } else if (errno != ENOENT) {
        error_setg_errno(errp, errno, "Cannot inspect GPU control socket");
        return false;
    }
    AsbGpuControl *c = g_new0(AsbGpuControl, 1);
    c->host = host;
    c->adapter = adapter;
    c->connection = -1;
    c->listener = qemu_socket(AF_UNIX, SOCK_STREAM, 0);
    if (c->listener < 0 || bind(c->listener, (struct sockaddr *)&address, sizeof(address)) ||
        chmod(path, 0600) || listen(c->listener, 1) ||
        !qemu_set_blocking(c->listener, false, NULL)) {
        error_setg_errno(errp, errno, "Cannot create GPU control socket");
        if (c->listener >= 0) {
            close(c->listener);
        }
        unlink(path);
        g_free(c);
        return false;
    }
    c->path = g_steal_pointer(&path);
    c->queues = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    c->rpc_clients = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    c->native_allocations = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    c->surface_closures = g_hash_table_new(g_direct_hash, g_direct_equal);
    host->controls[adapter] = c;
    return true;
}

static void gpu_control_attach(void *opaque)
{
    AsbGpuHost *host = opaque;
    assert(in_aio_context_home_thread(host->ctx));
    for (unsigned i = 0; i < 2; i++) {
        AsbGpuControl *c = host->controls[i];
        if (c) {
            aio_set_fd_handler(host->ctx, c->listener, gpu_control_accept, NULL, NULL, NULL, c);
        }
    }
}

#ifdef CONFIG_DARWIN
static void gpu_control_start(void *opaque)
{
    AsbGpuPv *s = opaque;
    AsbSurfacePoolHeader *header = (void *)s->host->surface_ram;
    qatomic_or(&header->features, cpu_to_le32(ASB_SURFACE_POOL_FEATURE_SHARED_VIDEO));
#ifdef CONFIG_DARWIN
    if (geteuid()) {
        qatomic_or(&header->features, cpu_to_le32(ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION |
                                                  ASB_SURFACE_POOL_FEATURE_NATIVE_TEXTURE));
    }
#endif
    if (gpu_system_memory_capable()) {
        qatomic_or(&header->features, cpu_to_le32(ASB_SURFACE_POOL_FEATURE_SYSTEM_MEMORY));
        if (s->host->budget) {
            s->host->budget->page->shared_capacity = memory_region_size(current_machine->ram);
            qatomic_or(&header->features, cpu_to_le32(ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET));
        }
    }
    if (!gpu_control_realize(s->host, s->surface_path, 0, &error_fatal) ||
        (s->secondary_umd_path && !gpu_control_realize(s->host, s->surface_path, 1, &error_fatal))) {
        exit(EXIT_FAILURE);
    }
    aio_wait_bh_oneshot(s->host->ctx, gpu_control_attach, s->host);
    smp_wmb();
    header->magic = cpu_to_le64(ASB_SURFACE_POOL_MAGIC);
}
#endif

static void gpu_control_unrealize_one(AsbGpuHost *host, unsigned adapter)
{
    assert(in_aio_context_home_thread(host->ctx));
    AsbGpuControl *c = host->controls[adapter];
    if (!c) {
        return;
    }
    gpu_control_disconnect(c);
    while (c->pending) {
        AsbGpuRpcCompletion *p = c->pending;
        c->pending = p->next;
        if (p->request) {
            vmbus_free_req(p->request);
        }
        gpu_surface_backing_unref(p->rpc_backing);
        gpu_surface_backing_unref(p->surfaces[0]);
        gpu_surface_backing_unref(p->surfaces[1]);
        g_free(p);
    }
    aio_set_fd_handler(host->ctx, c->listener, NULL, NULL, NULL, NULL, NULL);
    close(c->listener);
    unlink(c->path);
    g_free(c->path);
    g_hash_table_unref(c->queues);
    g_hash_table_unref(c->rpc_clients);
    g_hash_table_unref(c->native_allocations);
    g_hash_table_unref(c->surface_closures);
    g_free(c);
    host->controls[adapter] = NULL;
}

static void gpu_control_unrealize(void *opaque)
{
    AsbGpuHost *host = opaque;
    gpu_control_unrealize_one(host, 1);
    gpu_control_unrealize_one(host, 0);
}

/* A random user-mode client name is admitted only against the kernel's
 * escape process/device. Stale devices are collected on admission, not by a
 * timer, and a live name cannot be transferred to another process. */
static bool gpu_rpc_bind_client(AsbGpuControl *c, uint64_t client, uint32_t process,
                                uint32_t device)
{
    gpu_rpc_retire_stale_clients(c);
    AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
    if (bound) {
        AsbGpuDevice *owner = g_hash_table_lookup(c->host->devices, GUINT_TO_POINTER(bound->device));
        return owner && owner->process == bound->process && bound->process == process;
    }
    if (g_hash_table_size(c->rpc_clients) >= ASB_GPU_RPC_MAX_CLIENTS) {
        return false;
    }
    bound = g_new0(AsbGpuRpcClient, 1);
    bound->client = client;
    bound->process = process;
    bound->device = device;
    g_hash_table_insert(c->rpc_clients, &bound->client, bound);
    return true;
}

static uint32_t gpu_register_clock_anchor(AsbGpuControl *c, uint32_t process,
                                          uint32_t device, const AsbGpuClockAnchor *anchor)
{
    uint64_t client = le64_to_cpu(anchor->control.client);
    AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
    AsbGpuProcess *owner = g_hash_table_lookup(c->host->processes, GUINT_TO_POINTER(process));
    if (!bound || bound->process != process || bound->device != device || !owner ||
        !owner->published || anchor->reserved || anchor->control.object || anchor->control.value) {
        return UINT32_C(0x80070057);
    }
    AsbGpuPvClockSample sample;
    if (!(c->rpc_features & ASB_GPU_CONTROL_FEATURE_CLOCK) ||
        !gpu_clock_sample(0, &sample)) {
        return UINT32_C(0x80004001);
    }
    uint64_t qpc = le64_to_cpu(anchor->qpc), counter = le64_to_cpu(anchor->counter);
    uint32_t qpc_frequency = le32_to_cpu(anchor->qpc_frequency);
    if (!qpc_frequency || qpc > INT64_MAX || !counter || counter > sample.counter ||
        sample.counter - counter > (uint64_t)sample.frequency * 5 ||
        sample.frequency != le32_to_cpu(anchor->counter_frequency) ||
        le32_to_cpu(anchor->bracket_ticks) > sample.frequency / 1000) {
        return UINT32_C(0x80070057);
    }
    owner->clock[c->adapter] = (AsbGpuClockMapping){c->epoch, sample.origin, qpc, counter,
                                       qpc_frequency, sample.frequency};
    return 0;
}

static bool gpu_display_mode_valid(const AsbGpuDisplayModeInfo *mode)
{
    if (!memcmp(mode, &(AsbGpuDisplayModeInfo){0}, sizeof(*mode))) {
        return true;
    }
    uint32_t format = le32_to_cpu(mode->format);
    uint32_t rotation = le32_to_cpu(mode->rotation);
    return !mode->source && mode->width && mode->height &&
           (format == 20 || format == 22 || format == 23 || format == 41) &&
           mode->integer_refresh && mode->refresh_numerator && mode->refresh_denominator &&
           le32_to_cpu(mode->scanline) <= 3 && rotation >= 1 && rotation <= 4 &&
           le32_to_cpu(mode->fixed_output) <= 2 && !mode->flags[0] && !mode->flags[1];
}

/* Consume only this driver's explicit escape. Ordinary/unknown escapes keep
 * their standard rejection behavior. The pending request is bounded and owns
 * its completion; consuming the receive ring does not fabricate completion. */
static int gpu_control_escape(AsbGpuPv *s, VMBusChanReq *req)
{
    const uint8_t *data = req->msg;
    unsigned offset = req->msglen >= 20 && ldl_le_p(data) == 16 && !ldl_le_p(data + 4) ? 16 : 0;
    /* The published escape ends with priv_drv_data[1]. Its sizeof includes
     * trailing alignment: Windows interface 40 transmits eight extra bytes
     * after this 48-byte private payload. Accept only those two wire sizes. */
    unsigned private_bytes = req->msglen >= offset + 48 ? ldl_le_p(data + offset + 40) : 0;
    bool admission = private_bytes == sizeof(AsbGpuSurfaceAdmission);
    bool clock_anchor = private_bytes == sizeof(AsbGpuClockAnchor);
    bool display_mode = private_bytes == sizeof(AsbGpuDisplayMode);
    unsigned compact = offset + 48 + private_bytes;
    if (!req->need_comp || req->msglen < offset + 48 || ldl_le_p(data + offset + 16) != 13 ||
        (clock_anchor && req->pkt_type != VMBUS_PACKET_DATA_INBAND) ||
        (private_bytes != sizeof(AsbGpuControlMessage) && !admission && !clock_anchor && !display_mode) ||
        (req->msglen != compact && req->msglen != compact + 8)) {
        return false;
    }
    data += offset;
    AsbGpuControlMessage m;
    memcpy(&m, data + 48, sizeof(m));
    if (le64_to_cpu(m.magic) != ASB_GPU_CONTROL_MAGIC ||
        le32_to_cpu(m.version) != ASB_GPU_CONTROL_VERSION ||
        clock_anchor != (le32_to_cpu(m.type) == ASB_GPU_CONTROL_CLOCK_ANCHOR) ||
        display_mode != (le32_to_cpu(m.type) == ASB_GPU_CONTROL_DISPLAY_MODE)) {
        return false;
    }
    AsbGpuControl *c = gpu_adapter_control(s);
    if (!c) {
        return false;
    }
    if (display_mode) {
        AsbGpuDisplayMode update;
        memcpy(&update, data + 48, sizeof(update));
        uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 28);
        AsbGpuDevice *d = g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(device));
        bool valid = !ASB_GPUPV_GET_CLASS(s)->global &&
            s->adapter_opens && qatomic_read(&s->driver_package_enabled) &&
            d && d->adapter == c->adapter && d->process == process &&
            !ldl_le_p(data + 32) && !ldl_le_p(data + 36) && !ldl_le_p(data + 44) &&
            !m.status && !m.reserved && !m.client && !m.epoch &&
            !m.sequence && !m.object && !m.value && gpu_display_mode_valid(&update.mode);
        update.control.type = cpu_to_le32(ASB_GPU_CONTROL_COMPLETE);
        update.control.status = cpu_to_le32(valid ? 0 : UINT32_C(0x80070057));
        if (vmbus_channel_reserve(req->chan, 0, sizeof(update)) < 0 ||
            vmbus_channel_send_completion(req, &update, sizeof(update)) < 0) {
            return -1;
        }
        if (valid) {
            s->display_mode = update.mode;
        }
        vmbus_free_req(req);
        return true;
    }
    if (c->pending_count >= ASB_GPU_CONTROL_MAX_PENDING) {
        /* Capacity refusal owns no storage and dispatches no work. Return
         * ordinary allocation pressure, never an unsupported-driver error.
         * A full completion ring defers this peek until the channel's normal
         * send-space notification, without allocating more pending records. */
        AsbGpuSurfaceAdmission rejected = {0};
        rejected.control = m;
        rejected.control.type = cpu_to_le32(ASB_GPU_CONTROL_COMPLETE);
        rejected.control.status = cpu_to_le32(UINT32_C(0x8007000e));
        rejected.control.object = 0;
        rejected.control.value = le32_to_cpu(m.type) == ASB_GPU_CONTROL_RPC_CALL
                                     ? cpu_to_le64(ASB_GPU_RPC_NOT_ACCEPTED)
                                     : 0;
        unsigned bytes = private_bytes;
        if (vmbus_channel_reserve(req->chan, 0, bytes) < 0 ||
            vmbus_channel_send_completion(req, &rejected, bytes) < 0)
            return -1;
        vmbus_free_req(req);
        return true;
    }
    AsbGpuRpcCompletion *p = g_new0(AsbGpuRpcCompletion, 1);
    p->request = req;
    p->rpc_call = le32_to_cpu(m.type) == ASB_GPU_CONTROL_RPC_CALL;
    p->message = m;
    p->message.type = cpu_to_le32(ASB_GPU_CONTROL_COMPLETE);
    p->message.status = cpu_to_le32(ASB_GPU_CONTROL_DEVICE_REMOVED);
    if (admission) {
        p->message.object = 0;
        p->message.value = 0;
        memcpy(&p->admission_surface, data + 48 + sizeof(m), sizeof(p->admission_surface));
        p->reply_bytes = sizeof(AsbGpuSurfaceAdmission);
    } else if (clock_anchor) {
        p->reply_bytes = sizeof(AsbGpuClockAnchor);
    }
    p->ready = true;
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 28);
    AsbGpuDevice *d = g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(device));
    if (!ASB_GPUPV_GET_CLASS(s)->global && s->adapter_opens && qatomic_read(&s->driver_package_enabled) &&
        req->need_comp && d && d->adapter == c->adapter && d->process == process && !ldl_le_p(data + 32) &&
        !ldl_le_p(data + 36) && !ldl_le_p(data + 44) && !m.status && !m.reserved && m.client) {
        uint32_t type = le32_to_cpu(m.type);
        uint64_t client = le64_to_cpu(m.client);
        bool current = le64_to_cpu(m.epoch) == c->epoch && c->epoch;
        if (clock_anchor && current && m.sequence) {
            AsbGpuClockAnchor anchor;
            memcpy(&anchor, data + 48, sizeof(anchor));
            p->message.status = cpu_to_le32(gpu_register_clock_anchor(c, process, device, &anchor));
        } else if (!admission && type == ASB_GPU_CONTROL_RPC_INFO && !m.epoch && !m.sequence &&
            !m.object && !m.value && c->epoch && (c->rpc_features & ASB_GPU_RPC_FEATURE)) {
            p->message.status = cpu_to_le32(
                gpu_rpc_bind_client(c, client, process, device) ? 0 : UINT32_C(0x8007000e));
            p->message.epoch = cpu_to_le64(c->epoch);
            p->message.object = cpu_to_le64(ASB_GPU_RPC_MAGIC);
            p->message.value = cpu_to_le64(c->rpc_features & UINT32_MAX);
        } else if (!admission && type == ASB_GPU_CONTROL_RPC_CALL && current && m.sequence &&
                   (c->rpc_features & ASB_GPU_RPC_FEATURE)) {
            uint64_t identity = le64_to_cpu(m.object);
            uint64_t range = le64_to_cpu(m.value);
            uint32_t key = identity >> 32, slot = identity;
            AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
            AsbGpuAllocation *a = g_hash_table_lookup(s->host->allocations, GUINT_TO_POINTER(key));
            AsbGpuProcess *owner =
                g_hash_table_lookup(s->host->processes, GUINT_TO_POINTER(process));
            AsbGpuDevice *bound_owner = bound ?
                g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(bound->device)) : NULL;
            if (bound_owner && bound_owner->process == bound->process && bound->process == process &&
                a && a->device == device &&
                a->process == process && a->backing && owner && owner->process_id &&
                owner->process_id <= UINT32_MAX && a->backing->published &&
                le32_to_cpu(a->backing->surface.kind) == ASB_SURFACE_KIND_BUFFER &&
                !(le32_to_cpu(a->backing->surface.flags) &
                  (ASB_SURFACE_EXTERNAL_HEAP | ASB_SURFACE_NATIVE_ALLOCATION)) &&
                le64_to_cpu(a->backing->surface.resource_key) == key && a->backing->slot == slot &&
                asb_gpu_rpc_range_valid(le64_to_cpu(a->backing->surface.bytes), range >> 32,
                                        (uint32_t)range)) {
                /* Hold storage until receipt/cancellation. The worker pins
                 * before reading; that native lease covers disconnect races. */
                p->rpc_backing = a->backing;
                p->rpc_backing->refs++;
                p->rpc_pid = owner->process_id;
                p->rpc_process = owner->handle;
                p->ready = false;
            }
        } else if (!m.object && !m.value && current && admission && !m.sequence &&
                   type == ASB_GPU_CONTROL_NATIVE_SHARE_OPEN &&
                   (c->rpc_features & ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION)) {
            p->message.status = cpu_to_le32(0x80070057);
            AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
            if (bound && bound->device == device && bound->process == process &&
                gpu_native_allocation_description(&p->admission_surface, c) &&
                c->native_share_serial != UINT64_MAX) {
                GHashTableIter iter;
                gpointer entry;
                g_hash_table_iter_init(&iter, s->host->native_resources);
                while (g_hash_table_iter_next(&iter, NULL, &entry)) {
                    AsbGpuAllocation *a = entry;
                    if (a->process != process || !a->opened || a->released || !a->backing ||
                        a->backing->owner_adapter != c->adapter || !a->backing->published ||
                        !a->backing->shared_handle || !gpu_surface_native(a->backing) ||
                        memcmp(&p->admission_surface, &a->backing->surface, sizeof(AsbStandardSurface))) {
                        continue;
                    }
                    AsbGpuDevice *runtime =
                        g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(a->device));
                    if (!runtime || runtime->process != process || runtime->adapter != c->adapter) {
                        continue;
                    }
                    p->native_share_open = true;
                    p->message.sequence = cpu_to_le64(++c->native_share_serial);
                    p->message.object = a->backing->surface.resource_key;
                    p->surfaces[0] = a->backing;
                    p->surfaces[0]->refs++;
                    p->ready = false;
                    break;
                }
            }
        } else if (!m.object && !m.value && current && admission && !m.sequence &&
                   (type == ASB_GPU_CONTROL_RESERVE_SURFACE ||
                    type == ASB_GPU_CONTROL_CANCEL_SURFACE)) {
            if (type == ASB_GPU_CONTROL_CANCEL_SURFACE ||
                !(le32_to_cpu(p->admission_surface.flags) & ASB_SURFACE_EXTERNAL_HEAP)) {
                p->message.status = cpu_to_le32(
                    gpu_surface_admit(s->host, process, device, c->adapter, type, &p->admission_surface));
            }
#ifdef ASB_EXTERNAL_HEAPS
        } else if (m.object && !m.value && current && admission && !m.sequence &&
                   type == ASB_GPU_CONTROL_RESERVE_SURFACE &&
                   (c->rpc_features & ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP)) {
            p->message.status = cpu_to_le32(gpu_external_heap_admit(c, p, process, device,
                                                                  le64_to_cpu(m.object)));
#endif
        }
    }
    if (c->pending_tail) {
        c->pending_tail->next = p;
    } else {
        c->pending = p;
    }
    c->pending_tail = p;
    c->pending_count++;
    return true;
}

static AsbGpuNativeQueue *gpu_control_context_queue(AsbGpuControl *c, AsbGpuContext *context)
{
    AsbGpuNativeQueue *consumer;
    if (context->native_failed) {
        return NULL;
    }
    if (context->native_queue) {
        consumer = g_hash_table_lookup(c->queues, &context->native_queue);
        if (!consumer || context->native_epoch != c->epoch ||
            context->native_client != consumer->client) {
            return NULL;
        }
    } else {
        if (g_hash_table_size(c->queues) == 16384) {
            return NULL;
        }
        consumer = g_new0(AsbGpuNativeQueue, 1);
        consumer->id = ASB_GPU_CONTROL_SYNC_QUEUE_TAG | context->handle;
        consumer->client = consumer->id;
        consumer->process = context->process;
        consumer->proxy = true;
        g_hash_table_insert(c->queues, &consumer->id, consumer);
        context->native_queue = consumer->id;
        context->native_client = consumer->client;
        context->native_epoch = c->epoch;
        trace_asb_gpupv_native_queue(consumer->id, ASB_GPU_CONTROL_QUEUE_CREATE, consumer->client);
        trace_asb_gpupv_native_binding(context->handle, consumer->id, consumer->client);
    }
    return consumer;
}

/* Known producers use native queue sequences directly. Future signals use a
 * binary native gate. The VMBus reply waits for insertion, not execution. */
static bool gpu_control_gpu_wait(AsbGpuPv *s, VMBusChanReq *req)
{
    const uint8_t *data = req->msg;
    unsigned offset = req->msglen >= 20 && ldl_le_p(data) == 16 && !ldl_le_p(data + 4) ? 16 : 0;
    if (req->msglen < offset + 40 || ldl_le_p(data + offset + 16) != DXG_WAIT_SYNC_OBJECT_GPU ||
        !req->need_comp || ASB_GPUPV_GET_CLASS(s)->global || !s->host || !s->adapter_opens ||
        !qatomic_read(&s->driver_package_enabled)) {
        return false;
    }
    data += offset;
    uint32_t process = ldl_le_p(data + 8), handle = ldl_le_p(data + 24);
    uint32_t count = ldl_le_p(data + 28), length = req->msglen - offset;
    AsbGpuHost *host = s->host;
    AsbGpuControl *c = gpu_adapter_control(s);
    AsbGpuContext *context = g_hash_table_lookup(host->contexts, GUINT_TO_POINTER(handle));
    if (!c || !c->epoch || c->connection < 0 || !context || context->native_failed || context->adapter != c->adapter ||
        context->process != process || (context->flags & ~DXG_CONTEXT_SUPPORTED_FLAGS) || !count ||
        count > 32 || data[32] > 1 || (data[32] && count != 1) ||
        (length != 40 + count * 12 && length != ROUND_UP(40 + count * 12, 8)) ||
        c->pending_count == ASB_GPU_CONTROL_MAX_PENDING || c->wait_ticket == UINT64_MAX ||
        c->wait_dependency_count >= 4096 || c->future_count >= 4096) {
        return false;
    }
    AsbGpuRpcCompletion candidate = {.native_wait = true, .context = handle};
    for (unsigned i = 0; i < count; i++) {
        uint64_t value = ldq_le_p(data + 40 + i * 8);
        uint32_t fence_handle = ldl_le_p(data + 40 + count * 8 + i * 4);
        AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(fence_handle));
        if (!gpu_fence_context_matches(host, fence, process, context->device, data[32])) {
            return false;
        }
        if (gpu_fence_value(fence) >= value) {
            continue;
        }
        AsbGpuDeferredSignal *producer = NULL;
        for (AsbGpuDeferredSignal *p = c->signals; p && !producer; p = p->next) {
            for (unsigned j = 0; j < p->count; j++) {
                if (p->fences[j].backing == fence->backing && p->fences[j].value == value) {
                    producer = p;
                    break;
                }
            }
        }
        if (!producer) {
            if (!fence->backing) {
                return false;
            }
            candidate.future_wait = true;
            continue;
        }
        for (unsigned j = 0; j < producer->dependencies; j++) {
            uint64_t queue = producer->deps[j].queue, sequence = producer->deps[j].value;
            if (producer->deps[j].ready) {
                continue;
            }
            unsigned k = 0;
            while (k < candidate.dependency_count && candidate.dependencies[k].queue != queue) {
                k++;
            }
            if (k == G_N_ELEMENTS(candidate.dependencies)) {
                return false;
            }
            if (k == candidate.dependency_count) {
                candidate.dependency_count++;
                candidate.dependencies[k].queue = queue;
            }
            candidate.dependencies[k].value = MAX(candidate.dependencies[k].value, sequence);
            candidate.dependencies[k].wait_ticket =
                MAX(candidate.dependencies[k].wait_ticket, producer->deps[j].wait_ticket);
        }
    }
    if (candidate.future_wait) {
        candidate.dependency_count = 0;
    }
    if (!candidate.dependency_count && !candidate.future_wait) {
        return false; /* The ordinary handler accepts already-ready waits. */
    }
    AsbGpuNativeQueue *consumer = gpu_control_context_queue(c, context);
    if (!consumer) {
        return false;
    }
    AsbGpuRpcCompletion *pending = g_new(AsbGpuRpcCompletion, 1);
    *pending = candidate;
    pending->request = req;
    pending->message = (AsbGpuControlMessage){
        .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
        .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
        .type = cpu_to_le32(ASB_GPU_CONTROL_NATIVE_WAIT),
        .epoch = cpu_to_le64(c->epoch),
        .client = cpu_to_le64(consumer->id),
        .sequence = cpu_to_le64(++c->wait_ticket),
    };
    pending->wait_status = cpu_to_le32(ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
    if (candidate.future_wait) {
        AsbGpuFutureWait *wait = g_new0(AsbGpuFutureWait, 1);
        wait->ticket = c->wait_ticket;
        wait->queue = consumer->id;
        wait->process = process;
        wait->device = context->device;
        wait->context = handle;
        for (unsigned i = 0; i < count; i++) {
            uint64_t value = ldq_le_p(data + 40 + i * 8);
            uint32_t fence_handle = ldl_le_p(data + 40 + count * 8 + i * 4);
            AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(fence_handle));
            if (gpu_fence_value(fence) >= value) {
                continue;
            }
            unsigned n = wait->count++;
            wait->fences[n].backing = fence->backing;
            wait->fences[n].value = value;
            fence->backing->refs++;
        }
        wait->next = c->future_waits;
        c->future_waits = wait;
        c->future_count++;
        gpu_future_latch(host);
    }
    context->native_wait_ticket = c->wait_ticket;
    if (c->pending_tail) {
        c->pending_tail->next = pending;
    } else {
        c->pending = pending;
    }
    c->pending_tail = pending;
    c->pending_count++;
    trace_asb_gpupv_native_wait(context->handle, consumer->id, c->wait_ticket,
                                candidate.dependency_count);
    return true;
}

static void gpu_context_free(gpointer opaque)
{
    AsbGpuContext *context = opaque;
    AsbGpuHost *host = context->host;
    AsbGpuControl *c = host ? host->controls[context->adapter] : NULL;
    if (c) {
        gpu_future_cancel_context(c, context->handle);
        for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
            if (p->native_wait && p->context == context->handle) {
                if (!p->dispatched) {
                    gpu_control_wait_failed(c, le64_to_cpu(p->message.sequence));
                }
                p->ready = true;
                p->wait_status = cpu_to_le32(ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED);
            }
        }
        AsbGpuNativeQueue *q = g_hash_table_lookup(c->queues, &context->native_queue);
        if (q && q->proxy) {
            if (q->created) {
                q->drop_needed = true;
            } else {
                trace_asb_gpupv_native_queue(q->id, ASB_GPU_CONTROL_QUEUE_RELEASE, 0);
                g_hash_table_remove(c->queues, &context->native_queue);
            }
        }
    }
    g_free(context);
}

static int gpu_control_memory_query(AsbGpuPv *s, VMBusChanReq *req)
{
    const uint8_t *data = req->msg;
    unsigned offset = req->msglen >= 20 && ldl_le_p(data) == 16 && !ldl_le_p(data + 4) ? 16 : 0;
    if (req->msglen < offset + 20 || ldl_le_p(data + offset + 16) != 21)
        return false;
    if (!req->need_comp) {
        vmbus_free_req(req);
        return true;
    }
    AsbGpuControl *c = gpu_adapter_control(s);
    AsbGpuProcess *process = NULL;
    if (c && req->msglen == offset + 40)
        process =
            g_hash_table_lookup(s->host->processes, GUINT_TO_POINTER(ldl_le_p(data + offset + 8)));
    bool valid =
        req->pkt_type == VMBUS_PACKET_DATA_INBAND && req->need_comp &&
        !ASB_GPUPV_GET_CLASS(s)->global && s->adapter_opens && qatomic_read(&s->driver_package_enabled) && c &&
        c->connection >= 0 && c->epoch &&
        process && process->published && process->process_id &&
        ldl_le_p(data + offset + 24) == gpu_adapter_handle(s) && ldl_le_p(data + offset + 28) <= 1 &&
        !ldl_le_p(data + offset + 32) && c->memory_serial != UINT64_MAX;
    if (!valid || c->pending_count >= ASB_GPU_CONTROL_MAX_PENDING) {
        if (vmbus_channel_reserve(req->chan, 0, 0) < 0 ||
            vmbus_channel_send_completion(req, NULL, 0) < 0)
            return -1;
        vmbus_free_req(req);
        return true;
    }
    trace_asb_gpupv_packet(false, req->pkt_type, req->msglen, req->transaction_id, req->need_comp,
                           21, offset);
    AsbGpuRpcCompletion *p = g_new0(AsbGpuRpcCompletion, 1);
    p->request = req;
    p->memory_query = true;
    p->message = (AsbGpuControlMessage){
        .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
        .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
        .type = cpu_to_le32(ASB_GPU_CONTROL_QUERY_MEMORY),
        .epoch = cpu_to_le64(c->epoch),
        .client = cpu_to_le64(process->handle),
        .sequence = cpu_to_le64(++c->memory_serial),
        .object = cpu_to_le64(process->process_id),
        .value = cpu_to_le64(ldl_le_p(data + offset + 28)),
    };
    if (c->pending_tail)
        c->pending_tail->next = p;
    else
        c->pending = p;
    c->pending_tail = p;
    c->pending_count++;
    return true;
}

static int gpu_control_clock_query(AsbGpuPv *s, VMBusChanReq *req)
{
    const uint8_t *data = req->msg;
    unsigned offset = req->msglen >= 20 && ldl_le_p(data) == 16 && !ldl_le_p(data + 4) ? 16 : 0;
    if (req->msglen < offset + 20 || ldl_le_p(data + offset + 16) != DXG_QUERY_CLOCK_CALIBRATION)
        return false;
    if (!req->need_comp) {
        vmbus_free_req(req);
        return true;
    }
    bool global = ASB_GPUPV_GET_CLASS(s)->global;
    AsbGpuControl *c = gpu_adapter_control(s);
    uint32_t status = STATUS_INVALID_PARAMETER;
    AsbGpuPvClockSample sample;
    if (req->pkt_type == VMBUS_PACKET_DATA_INBAND && req->msglen == offset + 64 &&
        !global && s->host && s->adapter_opens && qatomic_read(&s->driver_package_enabled) &&
        !ldl_le_p(data + offset + 28) && !ldl_le_p(data + offset + 32)) {
        uint32_t process = ldl_le_p(data + offset + 8);
        AsbGpuProcess *owner =
            g_hash_table_lookup(s->host->processes, GUINT_TO_POINTER(process));
        status = STATUS_NOT_SUPPORTED;
        if (c && c->epoch && (c->rpc_features & ASB_GPU_CONTROL_FEATURE_CLOCK) &&
            owner && owner->published && owner->clock[c->adapter].worker_epoch == c->epoch &&
            gpu_clock_sample(0, &sample) && owner->clock[c->adapter].counter_origin == sample.origin &&
            owner->clock[c->adapter].counter_frequency == sample.frequency) {
            if (c->pending_count >= ASB_GPU_CONTROL_MAX_PENDING || c->clock_serial == UINT64_MAX) {
                status = STATUS_NO_MEMORY;
            } else {
                AsbGpuRpcCompletion *p = g_new0(AsbGpuRpcCompletion, 1);
                p->request = req;
                p->clock_query = true;
                p->clock_generation = sample.generation;
                p->clock_begin = sample.counter;
                p->message = (AsbGpuControlMessage){
                    .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                    .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                    .type = cpu_to_le32(ASB_GPU_CONTROL_QUERY_CLOCK),
                    .epoch = cpu_to_le64(c->epoch),
                    .client = cpu_to_le64(process),
                    .sequence = cpu_to_le64(++c->clock_serial),
                };
                if (c->pending_tail)
                    c->pending_tail->next = p;
                else
                    c->pending = p;
                c->pending_tail = p;
                c->pending_count++;
                status = STATUS_PENDING;
            }
        }
    }
    trace_asb_gpupv_packet(global, req->pkt_type, req->msglen, req->transaction_id, req->need_comp,
                           DXG_QUERY_CLOCK_CALIBRATION, offset);
    if (status != STATUS_PENDING) {
        uint8_t reply[32] = {0};
        stl_le_p(reply, status);
        int result = vmbus_channel_reserve(req->chan, 0, sizeof(reply));
        if (!result)
            result = vmbus_channel_send_completion(req, reply, sizeof(reply));
        trace_asb_gpupv_response(global, DXG_QUERY_CLOCK_CALIBRATION, status, sizeof(reply), result);
        if (result < 0)
            return -1;
        vmbus_free_req(req);
    }
    return true;
}

static void gpu_dispose_paging_queue(AsbGpuHost *host, AsbGpuPagingQueue *queue)
{
    g_hash_table_remove(host->fences, GUINT_TO_POINTER(queue->sync_object));
    host->fence_pages[queue->page] = false;
    if (host->fence_mapped) {
        memset(host->fence_ram + queue->page * ASB_FENCE_PAGE_SIZE, 0, ASB_FENCE_PAGE_SIZE);
        memory_region_set_dirty(host->fence_memory, queue->page * ASB_FENCE_PAGE_SIZE,
                                ASB_FENCE_PAGE_SIZE);
    }
    trace_asb_gpupv_paging_destroy(queue->handle, queue->sync_object);
}

static void gpu_dispose_fence(AsbGpuHost *host, AsbGpuFence *fence)
{
    if (!fence || (!fence->monitored && !fence->backing)) {
        return;
    }
    gpu_unwait_cpu_fence(host, fence->handle);
    if (fence->backing) {
        return;
    }
    host->fence_pages[fence->page] = false;
    if (host->fence_mapped) {
        memset(host->fence_ram + fence->page * ASB_FENCE_PAGE_SIZE, 0, ASB_FENCE_PAGE_SIZE);
        memory_region_set_dirty(host->fence_memory, fence->page * ASB_FENCE_PAGE_SIZE,
                                ASB_FENCE_PAGE_SIZE);
    }
}

static void gpu_clear_owned_fences(AsbGpuHost *host, uint32_t process, uint32_t device)
{
    GHashTableIter iter;
    gpointer value;
    if (!host) {
        return;
    }
    g_hash_table_iter_init(&iter, host->fences);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuFence *fence = value;
        if ((fence->monitored || (fence->backing && !device)) &&
            (!process || fence->process == process) &&
            (!device || fence->device == device)) {
            gpu_dispose_fence(host, fence);
            g_hash_table_iter_remove(&iter);
        }
    }
}

static void gpu_clear_paging_queues(AsbGpuHost *host, uint32_t process, uint32_t device)
{
    GHashTableIter iter;
    gpointer value;
    if (!host) {
        return;
    }
    g_hash_table_iter_init(&iter, host->paging_queues);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuPagingQueue *queue = value;
        if ((!process || queue->process == process) && (!device || queue->device == device)) {
            gpu_dispose_paging_queue(host, queue);
            g_hash_table_iter_remove(&iter);
        }
    }
}

static void gpu_string(uint8_t *out, unsigned characters, const char *ascii)
{
    for (unsigned i = 0; i + 1 < characters && ascii[i]; i++) {
        stw_le_p(out + i * 2, (uint8_t)ascii[i]);
    }
}

static void gpu_node_metadata(uint8_t *out)
{
    /* Published packed DXGK_NODEMETADATA: engine, WCHAR[32], flags/MMU. */
    memset(out, 0, 74);
    stl_le_p(out, 1); /* DXGK_ENGINE_TYPE_3D. */
    gpu_string(out + 4, 32, "AppSandbox Metal Render");
}

static bool gpu_registry_name(const uint8_t *in, char name[261])
{
    for (unsigned i = 0; i < 260; i++) {
        uint16_t unit = lduw_le_p(in + i * 2);
        if (unit > 127) {
            return false;
        }
        name[i] = unit;
        if (!unit) {
            return true;
        }
    }
    name[260] = 0;
    return false;
}

static uint32_t gpu_registry(AsbGpuPv *s, const uint8_t *in, unsigned bytes,
                             uint8_t *out, bool linux_process)
{
    /* Published ARM64 SDK D3DDDI_QUERYREGISTRY_INFO: sizeof 552, value at 544. */
    uint32_t type, flags, value_type, required;
    bool multi = false;
    const char *value = NULL;
    char name[261] = "";

    if (bytes < 552) {
        return STATUS_INVALID_PARAMETER;
    }
    type = ldl_le_p(in);
    flags = ldl_le_p(in + 4);
    value_type = ldl_le_p(in + 528);
    stl_le_p(out + 540, 2); /* D3DDDI_QUERYREGISTRY_STATUS_FAIL. */
    if ((flags & ~3U) || ldl_le_p(in + 532) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (type == 2 || type == 3) {
        if (value_type) {
            return STATUS_INVALID_PARAMETER;
        }
        if (type == 2) {
            value = gpu_adapter_index(s) ? (flags & 1 ? ASB_TEST_GUEST_DRIVER_DIR : ASB_TEST_DRIVER_DIR)
                                         : (flags & 1 ? ASB_GUEST_DRIVER_DIR : ASB_DRIVER_DIR);
        } else {
            /* A staged copy of the inbox VirtualRender image is metadata;
             * its original service registration is not changed or replaced. */
            value = gpu_adapter_index(s) ? (flags & 1 ? ASB_TEST_GUEST_DRIVER_DIR "\\vrd.sys" : ASB_TEST_DRIVER_DIR "\\vrd.sys")
                                         : (flags & 1 ? ASB_GUEST_DRIVER_DIR "\\vrd.sys" : ASB_DRIVER_DIR "\\vrd.sys");
        }
    } else if (type == 1) {
        if (!gpu_registry_name(in + 8, name)) {
            return STATUS_INVALID_PARAMETER;
        }
        trace_asb_gpupv_registry_value(name);
        if (!g_ascii_strcasecmp(name, "UserModeDriverName")) {
            if (value_type != 1 && value_type != 7) {
                return STATUS_INVALID_PARAMETER;
            }
            multi = value_type == 7;
            value = gpu_umd_path(s, linux_process, flags & 1);
        }
    }
    if (!value) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    required = (strlen(value) + 1 + multi) * 2;
    stl_le_p(out + 536, required);
    if (required > bytes - 544) {
        stl_le_p(out + 540, 1); /* Query status BUFFER_OVERFLOW; NTSTATUS succeeds. */
        return 0;
    }
    memset(out + 544, 0, bytes - 544);
    gpu_string(out + 544, (bytes - 544) / 2, value);
    stl_le_p(out + 540, 0);
    return 0;
}

/* Native GPU-PV standard primary allocations. Included by asb-gpupv.c.
 * Storage is real, file-backed RAM in the already reserved GPU aperture.
 * Replies publish objects only after the VMBus completion is committed. */
static AsbSurfacePoolEntry *gpu_surface_entry(AsbGpuHost *host, unsigned slot)
{
    return (void *)(host->surface_ram + sizeof(AsbSurfacePoolHeader) +
                    slot * sizeof(AsbSurfacePoolEntry));
}

static void gpu_budget_unref(AsbGpuBudget *budget)
{
    if (budget && qatomic_fetch_dec(&budget->refs) == 1) {
        munmap(budget->page, ASB_GPU_BUDGET_PAGE_SIZE);
        g_free(budget);
    }
}

static AsbGpuBudgetCharge *gpu_budget_charge(AsbGpuBudget *budget, uint64_t bytes, bool shared, bool allow_shared)
{
    AsbGpuBudgetCharge *charge = g_try_new(AsbGpuBudgetCharge, 1);
    if (!charge) {
        return NULL;
    }
    if (!asb_gpu_budget_acquire(budget->page, bytes, shared)) {
        if (shared || !allow_shared || !asb_gpu_budget_acquire(budget->page, bytes, true)) {
            g_free(charge);
            return NULL;
        }
        shared = true;
    }
    qatomic_inc(&budget->refs);
    *charge = (AsbGpuBudgetCharge){ .budget = budget, .bytes = bytes, .refs = 1, .shared = shared };
    return charge;
}

static void gpu_budget_charge_unref(AsbGpuBudgetCharge *charge)
{
    if (charge && qatomic_fetch_dec(&charge->refs) == 1) {
        asb_gpu_budget_release(charge->budget->page, charge->bytes, charge->shared);
        gpu_budget_unref(charge->budget);
        g_free(charge);
    }
}

#ifdef ASB_EXTERNAL_HEAPS
#define TYPE_ASB_GPU_EXTERNAL_RANGE "asb-gpu-external-range"
typedef struct AsbGpuExternalRange {
    Object parent_obj;
    MemoryRegion memory;
    mach_vm_address_t address;
    uint64_t gpa, bytes;
    AsbGpuBudgetCharge *charge;
} AsbGpuExternalRange;

typedef struct AsbGpuExternalJob {
    AsbGpuHost *host;
    Object *owner;
    AsbGpuExternalRange *range;
    AsbGpuBudgetCharge *charge;
    mach_port_t right;
    uint64_t epoch, client, sequence, bytes, device;
    uint64_t first_gpa;
    uint32_t status;
    unsigned adapter;
} AsbGpuExternalJob;

static GMutex gpu_external_ranges_lock;
static GList *gpu_external_ranges;

static uint64_t gpu_external_start(const AsbGpuHost *host)
{
    return ASB_GPUPV_MMIO_BASE + ASB_FENCE_RAM_SIZE + host->surface_bytes;
}

static bool gpu_external_capable(const AsbGpuHost *host)
{
    return hvf_enabled() && host->surface_bytes &&
           host->surface_bytes <= ASB_GPUPV_MMIO_SIZE - ASB_FENCE_RAM_SIZE - 65536 &&
           !(host->surface_bytes & 65535);
}

static void gpu_external_range_finalize(Object *obj)
{
    AsbGpuExternalRange *range = (AsbGpuExternalRange *)obj;
    if (range->address) {
        mach_vm_deallocate(mach_task_self(), range->address, range->bytes);
    }
    gpu_budget_charge_unref(range->charge);
    g_mutex_lock(&gpu_external_ranges_lock);
    gpu_external_ranges = g_list_remove(gpu_external_ranges, range);
    g_mutex_unlock(&gpu_external_ranges_lock);
}

static bool gpu_external_range_reserve(AsbGpuExternalRange *range, uint64_t first)
{
    const uint64_t end = ASB_GPUPV_MMIO_BASE + ASB_GPUPV_MMIO_SIZE;
    g_mutex_lock(&gpu_external_ranges_lock);
    GList *position = gpu_external_ranges;
    while (position) {
        AsbGpuExternalRange *current = position->data;
        if (current->gpa >= first && current->gpa - first >= range->bytes) {
            break;
        }
        first = MAX(first, current->gpa + current->bytes);
        position = position->next;
    }
    bool fits = first < end && range->bytes <= end - first;
    if (fits) {
        range->gpa = first;
        gpu_external_ranges = g_list_insert_before(gpu_external_ranges, position, range);
    }
    g_mutex_unlock(&gpu_external_ranges_lock);
    return fits;
}

static void gpu_external_range_detach(void *opaque)
{
    AsbGpuExternalRange *range = opaque;
    Error *err = NULL;
    bool take_bql = !bql_locked();
    if (take_bql) {
        bql_lock();
    }
    if (hvf_external_ram_detach(&range->memory, &err)) {
        object_unref(OBJECT(range));
    } else {
        warn_report_err(err);
    }
    if (take_bql) {
        bql_unlock();
    }
}
#endif

static bool gpu_surface_external(const AsbGpuSurfaceBacking *backing)
{
    return (le32_to_cpu(backing->surface.flags) & ASB_SURFACE_EXTERNAL_HEAP) != 0;
}

static bool gpu_surface_system_memory(const AsbGpuSurfaceBacking *backing)
{
    return (le32_to_cpu(backing->surface.flags) & ASB_SURFACE_SYSTEM_MEMORY) != 0;
}

static void gpu_system_heap_release_pin(AsbGpuSurfaceBacking *backing)
{
    if (!backing->system_gpadl || !backing->host->surface_ram) {
        return;
    }
    AsbSurfacePoolEntry *entry = gpu_surface_entry(backing->host, backing->slot);
    uint64_t lease = __atomic_load_n(&entry->native_lease, __ATOMIC_ACQUIRE);
    if ((lease >> 32) == le64_to_cpu(backing->surface.resource_key) &&
        !(lease & ASB_SURFACE_LEASE_COUNT)) {
        vmbus_gpadl_unpin_ram(backing->system_gpadl);
        backing->system_gpadl = NULL;
    }
}

static bool gpu_surface_native(const AsbGpuSurfaceBacking *backing)
{
    return (le32_to_cpu(backing->surface.flags) & ASB_SURFACE_NATIVE_ALLOCATION) != 0;
}

static bool gpu_surface_gpa(const AsbGpuSurfaceBacking *backing, uint64_t *gpa)
{
    if (gpu_surface_system_memory(backing) || gpu_surface_native(backing)) {
        return false;
    }
    if (gpu_surface_external(backing)) {
#ifdef ASB_EXTERNAL_HEAPS
        if (backing->published && backing->external) {
            *gpa = backing->external->gpa;
            return true;
        }
#endif
        return false;
    }
    *gpa = ASB_GPUPV_MMIO_BASE + ASB_FENCE_RAM_SIZE + backing->offset;
    return true;
}

static void gpu_surface_backing_destroy(AsbGpuSurfaceBacking *backing)
{
    AsbGpuHost *host = backing->host;
    if (backing->storage_held) {
        unsigned first = backing->offset / 65536;
        unsigned blocks = ROUND_UP(le64_to_cpu(backing->surface.bytes), 65536) / 65536;
        bool had_entry = backing->published;
#ifdef ASB_EXTERNAL_HEAPS
        had_entry |= backing->lease_initialized;
#endif
        if (had_entry && host->surface_ram) {
            /* Invalidate the key before recycling the byte range. */
            memset(gpu_surface_entry(host, backing->slot), 0, sizeof(AsbSurfacePoolEntry));
            smp_wmb();
        }
        if (!gpu_surface_external(backing) && !gpu_surface_system_memory(backing)) {
            for (unsigned i = 0; i < blocks; i++) {
                host->surface_blocks[first + i] = false;
            }
        }
        gpointer key = gpu_surface_slot_key(backing->slot);
        g_hash_table_remove(host->surface_backings, key);
        for (unsigned i = 0; i < ARRAY_SIZE(host->controls); i++) {
            if (host->controls[i]) {
                g_hash_table_remove(host->controls[i]->surface_closures, key);
            }
        }
        g_array_append_val(host->free_surface_slots, backing->slot);
        if (backing->published && backing->shared_handle) {
            g_hash_table_remove(host->shared_surfaces, GUINT_TO_POINTER(backing->shared_handle));
        }
    }
#ifdef ASB_EXTERNAL_HEAPS
    if (backing->external) {
        aio_bh_schedule_oneshot(qemu_get_aio_context(),
                                gpu_external_range_detach, backing->external);
    }
#endif
    vmbus_gpadl_unpin_ram(backing->system_gpadl);
    gpu_budget_charge_unref(backing->charge);
    g_clear_pointer(&backing->runtime_data, g_bytes_unref);
    g_clear_pointer(&backing->resource_data, g_bytes_unref);
    g_free(backing);
}

/* Local allocation views and exported NT objects own ordinary references.
 * Native imports additionally pin the physical byte range across failed UMD
 * cleanup, device removal and process death. Closing and pinning contend on
 * one lock-free word; pages are never recycled between validation and import. */
static void gpu_surface_backing_unref(gpointer opaque)
{
    AsbGpuSurfaceBacking *backing = opaque;
    if (!backing || --backing->refs) {
        return;
    }
    AsbGpuHost *host = backing->host;
    if (gpu_surface_native(backing)) {
        if (backing->published) {
            if (backing->shared_handle) {
                g_hash_table_remove(host->shared_surfaces, GUINT_TO_POINTER(backing->shared_handle));
            }
            AsbGpuControl *c = host->controls[backing->owner_adapter];
            if (c && c->epoch == le64_to_cpu(backing->surface.epoch)) {
                gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED,
                    backing->native_client, le64_to_cpu(backing->surface.resource_key), 0);
            }
        }
        gpu_surface_backing_destroy(backing);
        return;
    }
    bool had_entry = backing->published;
#ifdef ASB_EXTERNAL_HEAPS
    had_entry |= backing->lease_initialized;
#endif
    if (had_entry && host->surface_ram) {
        if (backing->shared_handle) {
            /* Zero Windows references closes this identity to new opens,
             * even while native GPU pins retain its physical storage. */
            g_hash_table_remove(host->shared_surfaces, GUINT_TO_POINTER(backing->shared_handle));
        }
        AsbSurfacePoolEntry *entry = gpu_surface_entry(host, backing->slot);
        uint64_t lease =
            __atomic_fetch_or(&entry->native_lease, ASB_SURFACE_LEASE_CLOSED, __ATOMIC_ACQ_REL);
        if (lease & ASB_SURFACE_LEASE_COUNT) {
            gpointer key = gpu_surface_slot_key(backing->slot);
            g_assert(!g_hash_table_contains(host->retired_surfaces, key));
            g_hash_table_insert(host->retired_surfaces, key, backing);
            for (unsigned i = 0; i < 2; i++) {
                AsbGpuControl *c = host->controls[i];
                if (c && c->connection >= 0 && c->epoch) {
                    g_hash_table_add(c->surface_closures, key);
                    aio_set_fd_handler(c->host->ctx, c->connection, gpu_control_read,
                                       gpu_control_write, NULL, NULL, c);
                }
            }
            return;
        }
    }
    gpu_surface_backing_destroy(backing);
}

static void gpu_gpadl_revoke(VMBusChannel *chan, uint32_t gpadl_id)
{
    AsbGpuPv *s = ASB_GPUPV(vmbus_channel_device(chan));
    AsbGpuHost *host = s->host;
    if (!host || !host->surface_ram || !ASB_GPUPV_GET_CLASS(s)->global) {
        return;
    }
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, host->surface_backings);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        AsbGpuSurfaceBacking *backing = value;
        if (!backing || !backing->system_gpadl || backing->system_gpadl_id != gpadl_id) {
            continue;
        }
        AsbGpuControl *c = host->controls[backing->owner_adapter];
        AsbSurfacePoolEntry *entry = gpu_surface_entry(host, backing->slot);
        __atomic_fetch_or(&entry->native_lease, ASB_SURFACE_LEASE_CLOSED, __ATOMIC_ACQ_REL);
        gpu_system_heap_release_pin(backing);
        if (backing->system_gpadl && c && c->connection >= 0) {
            g_hash_table_add(c->surface_closures, key);
            aio_set_fd_handler(host->ctx, c->connection, gpu_control_read, gpu_control_write,
                               NULL, NULL, c);
        }
    }
}

static bool gpu_surface_retired_ready(AsbGpuHost *host, AsbGpuSurfaceBacking *backing)
{
    if (!backing || !host->surface_ram) {
        return false;
    }
    uint64_t lease =
        __atomic_load_n(&gpu_surface_entry(host, backing->slot)->native_lease, __ATOMIC_ACQUIRE);
    return (lease & (ASB_SURFACE_LEASE_CLOSED | ASB_SURFACE_LEASE_COUNT)) ==
           ASB_SURFACE_LEASE_CLOSED;
}

static void gpu_surface_collect_retired(AsbGpuHost *host, unsigned slot)
{
    gpointer key = gpu_surface_slot_key(slot);
    AsbGpuSurfaceBacking *backing = g_hash_table_lookup(host->retired_surfaces, key);
    if (gpu_surface_retired_ready(host, backing)) {
        g_hash_table_remove(host->retired_surfaces, key);
        gpu_surface_backing_destroy(backing);
    }
}

static void gpu_surface_allocation_free(gpointer opaque)
{
    AsbGpuAllocation *allocation = opaque;
    if (allocation) {
        if (allocation->tombstone) {
            g_queue_delete_link(&allocation->host->surface_tombstones, allocation->tombstone);
        }
        gpu_surface_backing_unref(allocation->backing);
        g_free(allocation);
    }
}

/* A send-ring retry must retain its admitted storage and original ticket.
 * The table owns this allocation until the completion is actually committed. */
static void gpu_surface_pending_abort(AsbGpuAllocation *a)
{
    if (a && a->reservation_device) {
        a->device = a->reservation_device;
        a->resource = a->reservation_resource;
        a->runtime_resource = 0;
        a->backing->flags = a->backing->shared_handle = 0;
        a->backing->surface.flags =
            cpu_to_le32(le32_to_cpu(a->backing->surface.flags) &
                        ~(ASB_SURFACE_EXISTING_SYSMEM | ASB_SURFACE_WRITE_WATCH));
        g_clear_pointer(&a->backing->runtime_data, g_bytes_unref);
        g_clear_pointer(&a->backing->resource_data, g_bytes_unref);
    } else {
        gpu_surface_allocation_free(a);
    }
}

static bool gpu_surface_valid(const AsbGpuHost *host, const AsbStandardSurface *v)
{
    if (le32_to_cpu(v->kind) == ASB_SURFACE_KIND_BUFFER) {
        uint64_t bytes = le64_to_cpu(v->bytes);
        uint32_t flags = le32_to_cpu(v->flags);
        bool system = flags == ASB_SURFACE_SYSTEM_MEMORY;
        uint64_t limit = system && gpu_system_memory_capable() ?
            memory_region_size(current_machine->ram) :
            host->surface_bytes >= host->surface_data_offset ? host->surface_bytes - host->surface_data_offset : 0;
        return (!system || gpu_system_memory_capable()) && le64_to_cpu(v->magic) == ASB_STANDARD_SURFACE_MAGIC &&
               le32_to_cpu(v->version) == ASB_STANDARD_SURFACE_VERSION && bytes &&
               host->surface_bytes >= host->surface_data_offset &&
               bytes <= limit && !(bytes % 65536) && !v->width &&
               !v->height && !v->format && !v->row_pitch &&
               (system || !(flags & ~ASB_SURFACE_CPU_WRITE_COMBINE)) && !v->resource_key &&
               !v->slot && !v->epoch;
    }
    uint32_t width = le32_to_cpu(v->width), height = le32_to_cpu(v->height);
    uint32_t format = le32_to_cpu(v->format);
    uint32_t kind = le32_to_cpu(v->kind);
    bool staging = kind == ASB_SURFACE_KIND_STAGING;
    bool video = asb_surface_video_format(format) && kind == 1 &&
                 !((width | height) & 1) &&
                 le32_to_cpu(v->flags) == ASB_SURFACE_SIMULTANEOUS_ACCESS;
    uint64_t pitch = ROUND_UP((uint64_t)width * asb_surface_format_bytes(format), 256);
    uint64_t bytes = ROUND_UP(pitch * asb_surface_rows(format, height),
                              kind == 2 || staging ? 4096 : 65536);
    return le64_to_cpu(v->magic) == ASB_STANDARD_SURFACE_MAGIC &&
           le32_to_cpu(v->version) == ASB_STANDARD_SURFACE_VERSION &&
           (kind == 1 || kind == 2 || staging) && width && width <= 16384 &&
           height && height <= 16384 &&
           (staging ? format == 88
                    : format == 87 || format == 28 || format == 88 || format == 10 || format == 24 ||
                          (kind == 1 && (format == 49 || format == 61 || format == 65)) ||
                          video) &&
           le32_to_cpu(v->row_pitch) == pitch && le64_to_cpu(v->bytes) == bytes &&
           bytes <= ASB_STANDARD_SURFACE_MAX_BYTES && !v->resource_key &&
           !(le32_to_cpu(v->flags) & ~ASB_SURFACE_SIMULTANEOUS_ACCESS) &&
           (le32_to_cpu(v->kind) == 1 || !v->flags) && !v->slot && !v->epoch;
}

/* All callers run under BQL. Reserving the run, slot, metadata record and
 * monotonically unique handles is one transaction, not a racy capacity query.
 * Reserved pages are not published to the worker or Windows until commit. */
static AsbGpuAllocation *gpu_surface_reserve_storage(AsbGpuHost *host,
                                                     const AsbStandardSurface *description,
                                                     uint32_t process, unsigned adapter)
{
    bool system = (le32_to_cpu(description->flags) & ASB_SURFACE_SYSTEM_MEMORY) != 0;
    bool external = (le32_to_cpu(description->flags) & ASB_SURFACE_EXTERNAL_HEAP) != 0;
    bool outside_pool = system || external;
    /* Event delivery can be lost during a worker disconnect after its last
     * completed import retires. The shared zero count remains authoritative.
     * Nonzero orphaned pins stay quarantined, never reset on socket loss. */
    GHashTableIter retired;
    gpointer value;
    g_hash_table_iter_init(&retired, host->retired_surfaces);
    while (g_hash_table_iter_next(&retired, NULL, &value)) {
        AsbGpuSurfaceBacking *backing = value;
        if (gpu_surface_retired_ready(host, backing)) {
            g_hash_table_iter_remove(&retired);
            gpu_surface_backing_destroy(backing);
        }
    }
    unsigned free_slots = host->free_surface_slots->len;
    unsigned slot = free_slots ? g_array_index(host->free_surface_slots, uint32_t, free_slots - 1)
                               : host->next_surface_slot;
    unsigned first = host->surface_data_offset / 65536;
    unsigned blocks = ROUND_UP(le64_to_cpu(description->bytes), 65536) / 65536, run = 0;
    if (!outside_pool) {
        for (unsigned i = first; i < host->surface_bytes / 65536; i++) {
            run = host->surface_blocks[i] ? 0 : run + 1;
            if (run == blocks) {
                first = i + 1 - blocks;
                break;
            }
        }
    }
    if (slot >= host->surface_slots || (!outside_pool && run != blocks) ||
        !gpu_handle_available(host, host->next_allocation_handle) ||
        !gpu_handle_available(host, host->next_resource_handle)) {
        return NULL;
    }
    AsbGpuAllocation *a = g_try_new0(AsbGpuAllocation, 1);
    AsbGpuSurfaceBacking *backing = g_try_new0(AsbGpuSurfaceBacking, 1);
    if (!a || !backing) {
        g_free(a);
        g_free(backing);
        return NULL;
    }
    bool allow_shared = host->controls[adapter] &&
                        (host->controls[adapter]->rpc_features & ASB_GPU_CONTROL_FEATURE_SHARED_BUDGET);
    if (host->budget && (!system || allow_shared)) {
        backing->charge = gpu_budget_charge(host->budget, (uint64_t)blocks * 65536, system, allow_shared);
        if (!backing->charge) {
            g_free(a);
            g_free(backing);
            return NULL;
        }
    }
    backing->host = host;
    backing->owner_process = process;
    backing->owner_adapter = adapter;
    backing->refs = 1;
    backing->slot = slot;
    backing->offset = outside_pool ? 0 : (uint64_t)first * 65536;
    backing->surface = *description;
    backing->surface.slot = cpu_to_le32(slot);
    backing->surface.epoch = cpu_to_le64(host->surface_epoch);
    a->handle = gpu_handle_value(host, host->next_allocation_handle++);
    backing->surface.resource_key = cpu_to_le64(a->handle);
    a->resource = gpu_handle_value(host, host->next_resource_handle++);
    a->backing = backing;
    if (!outside_pool) {
        for (unsigned i = 0; i < blocks; i++) {
            host->surface_blocks[first + i] = true;
        }
    }
    if (free_slots) {
        g_array_set_size(host->free_surface_slots, free_slots - 1);
    } else {
        host->next_surface_slot++;
    }
    g_hash_table_insert(host->surface_backings, gpu_surface_slot_key(slot), backing);
    backing->storage_held = true;
    return a;
}

static bool gpu_native_allocation_description(const AsbStandardSurface *surface, const AsbGpuControl *c)
{
    if (le32_to_cpu(surface->kind) == ASB_SURFACE_KIND_NATIVE_TEXTURE) {
        AsbNativeTextureDescription texture;
        memcpy(&texture, surface, sizeof(texture));
        return c && (c->rpc_features & ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION) &&
            le64_to_cpu(texture.magic) == ASB_STANDARD_SURFACE_MAGIC &&
            le32_to_cpu(texture.version) == ASB_STANDARD_SURFACE_VERSION &&
            le32_to_cpu(texture.flags) == ASB_SURFACE_NATIVE_ALLOCATION &&
            le64_to_cpu(texture.bytes) && le64_to_cpu(texture.resource_key) &&
            le64_to_cpu(texture.epoch) == c->epoch &&
            asb_native_texture_shape(le32_to_cpu(texture.width), le32_to_cpu(texture.height),
                le32_to_cpu(texture.format), le32_to_cpu(texture.subresources),
                le32_to_cpu(texture.resource_flags));
    }
    AsbNativeHeapDescription desc;
    memcpy(&desc, surface, sizeof(desc));
    uint64_t logical = le64_to_cpu(desc.logical_bytes);
    uint32_t alignment = le32_to_cpu(desc.alignment);
    return c && (c->rpc_features & ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION) &&
           le64_to_cpu(surface->magic) == ASB_STANDARD_SURFACE_MAGIC &&
           le32_to_cpu(surface->version) == ASB_STANDARD_SURFACE_VERSION &&
           le32_to_cpu(surface->kind) == ASB_SURFACE_KIND_NATIVE_HEAP &&
           le32_to_cpu(surface->flags) == ASB_SURFACE_NATIVE_ALLOCATION &&
           le64_to_cpu(surface->resource_key) && le64_to_cpu(surface->bytes) &&
           le64_to_cpu(surface->epoch) == c->epoch && !surface->slot &&
           logical <= le64_to_cpu(surface->bytes) && (logical || !desc.resource_flags) &&
           (!alignment || !(alignment & (alignment - 1)));
}

static uint32_t gpu_surface_admit(AsbGpuHost *host, uint32_t process, uint32_t device, unsigned adapter,
                                  uint32_t type, AsbStandardSurface *surface)
{
    if (le32_to_cpu(surface->flags) & ASB_SURFACE_NATIVE_ALLOCATION) {
        AsbGpuControl *c = host->controls[adapter];
        if (type != ASB_GPU_CONTROL_CANCEL_SURFACE || !gpu_native_allocation_description(surface, c)) {
            return 0x80070057;
        }
        uint64_t object = le64_to_cpu(surface->resource_key);
        AsbGpuNativeAllocation *allocation = g_hash_table_lookup(c->native_allocations, &object);
        if (allocation) {
            if (allocation->process != process || allocation->device != device ||
                allocation->bytes != le64_to_cpu(surface->bytes)) {
                return 0x80070057;
            }
            gpu_native_share_event(c, ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED,
                allocation->client, allocation->object, 0);
            g_hash_table_remove(c->native_allocations, &object);
        }
        return 0;
    }
    if (!host->surface_ram) {
        return 0x887a0005; /* DXGI_ERROR_DEVICE_REMOVED */
    }
    if (type == ASB_GPU_CONTROL_CANCEL_SURFACE) {
        uint64_t key = le64_to_cpu(surface->resource_key);
        if (!key || key > UINT32_MAX || le64_to_cpu(surface->epoch) != host->surface_epoch ||
            !(le32_to_cpu(surface->flags) & ASB_SURFACE_RESERVED)) {
            return 0x80070057; /* E_INVALIDARG */
        }
        AsbGpuAllocation *a =
            g_hash_table_lookup(host->surface_reservations, GUINT_TO_POINTER(key));
        if (!a) {
            return 0; /* Already consumed/canceled; never releases a published allocation. */
        }
        AsbStandardSurface expected = a->backing->surface;
        expected.flags = cpu_to_le32(le32_to_cpu(expected.flags) | ASB_SURFACE_RESERVED);
        if (a->process != process || a->reservation_device != device ||
            memcmp(surface, &expected, sizeof(expected))) {
            return 0x80070057;
        }
        g_hash_table_remove(host->surface_reservations, GUINT_TO_POINTER(key));
        return 0;
    }
    if (!gpu_surface_valid(host, surface) ||
        ((le32_to_cpu(surface->flags) & ASB_SURFACE_SYSTEM_MEMORY) &&
         (!host->controls[adapter] ||
          !(host->controls[adapter]->rpc_features & ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY)))) {
        return 0x80070057;
    }
    AsbGpuAllocation *a = gpu_surface_reserve_storage(host, surface, process, adapter);
    if (!a) {
        uint64_t free_blocks = 0, largest_run = 0, run = 0;
        unsigned used_slots = g_hash_table_size(host->surface_backings);
        for (unsigned i = host->surface_data_offset / 65536; i < host->surface_bytes / 65536; i++) {
            if (host->surface_blocks[i]) {
                run = 0;
            } else {
                free_blocks++;
                largest_run = MAX(largest_run, ++run);
            }
        }
        trace_asb_gpupv_surface_pool_exhausted(process, device, le64_to_cpu(surface->bytes),
                                               free_blocks * 65536, largest_run * 65536, used_slots,
                                               g_hash_table_size(host->allocations),
                                               g_hash_table_size(host->surface_reservations));
        return 0x8007000e; /* E_OUTOFMEMORY, transported in this escape's private reply. */
    }
    a->process = process;
    a->device = a->reservation_device = device;
    a->reservation_resource = a->resource;
    g_hash_table_insert(host->surface_reservations, GUINT_TO_POINTER(a->handle), a);
    *surface = a->backing->surface;
    surface->flags = cpu_to_le32(le32_to_cpu(surface->flags) | ASB_SURFACE_RESERVED);
    return 0;
}

#ifdef ASB_EXTERNAL_HEAPS
static uint64_t gpu_external_cookie(const AsbStandardSurface *surface)
{
    return (le64_to_cpu(surface->resource_key) << 32) | le32_to_cpu(surface->slot);
}

static uint32_t gpu_external_heap_admit(AsbGpuControl *c, AsbGpuRpcCompletion *p,
                                        uint32_t process, uint32_t device,
                                        uint64_t native_device)
{
    AsbGpuHost *host = c->host;
    AsbStandardSurface *surface = &p->admission_surface;
    uint64_t client = le64_to_cpu(p->message.client);
    uint64_t bytes = le64_to_cpu(surface->bytes);
    AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
    if (!gpu_external_capable(host) || !host->surface_ram || !bound ||
        bound->process != process || bound->device != device ||
        surface->magic != cpu_to_le64(ASB_STANDARD_SURFACE_MAGIC) ||
        surface->version != cpu_to_le32(ASB_STANDARD_SURFACE_VERSION) ||
        surface->kind != cpu_to_le32(ASB_SURFACE_KIND_BUFFER) ||
        (le32_to_cpu(surface->flags) & ~ASB_SURFACE_CPU_WRITE_COMBINE) != ASB_SURFACE_EXTERNAL_HEAP ||
        surface->width || surface->height || surface->format || surface->row_pitch ||
        surface->resource_key || surface->slot || surface->epoch ||
        !bytes || (bytes & 65535)) {
        return UINT32_C(0x80070057);
    }
    if (bytes > ASB_GPUPV_MMIO_BASE + ASB_GPUPV_MMIO_SIZE - gpu_external_start(host)) {
        return UINT32_C(0x8007000e);
    }
    AsbGpuAllocation *a = gpu_surface_reserve_storage(host, surface, process, c->adapter);
    if (!a) {
        return UINT32_C(0x8007000e);
    }
    a->process = process;
    a->device = a->reservation_device = device;
    a->reservation_resource = a->resource;
    a->backing->lease_initialized = true;
    a->backing->access_adapter = c->adapter;
    g_hash_table_insert(host->surface_reservations, GUINT_TO_POINTER(a->handle), a);
    *surface = a->backing->surface;
    surface->flags |= cpu_to_le32(ASB_SURFACE_RESERVED);
    AsbSurfacePoolEntry *entry = gpu_surface_entry(host, a->backing->slot);
    entry->surface = *surface;
    entry->offset = 0;
    __atomic_store_n(&entry->native_lease, le64_to_cpu(surface->resource_key) << 32,
                     __ATOMIC_RELEASE);
    p->external_heap = true;
    p->external_device = native_device;
    p->ready = false;
    return 0;
}

static AsbGpuAllocation *gpu_external_reservation(AsbGpuControl *c, AsbGpuRpcCompletion *p)
{
    uint64_t key = le64_to_cpu(p->admission_surface.resource_key);
    AsbGpuAllocation *a =
        g_hash_table_lookup(c->host->surface_reservations, GUINT_TO_POINTER(key));
    uint64_t client = le64_to_cpu(p->message.client);
    AsbGpuRpcClient *bound = g_hash_table_lookup(c->rpc_clients, &client);
    if (!a || !a->backing || !gpu_surface_external(a->backing) || !bound ||
        a->process != bound->process || a->reservation_device != bound->device ||
        a->backing->surface.resource_key != p->admission_surface.resource_key ||
        a->backing->surface.epoch != p->admission_surface.epoch ||
        a->backing->surface.slot != p->admission_surface.slot ||
        a->backing->surface.bytes != p->admission_surface.bytes) {
        return NULL;
    }
    return a;
}

static void gpu_external_heap_cancel_pending(AsbGpuControl *c, AsbGpuRpcCompletion *p)
{
    uint64_t key = le64_to_cpu(p->admission_surface.resource_key);
    AsbGpuAllocation *a =
        g_hash_table_lookup(c->host->surface_reservations, GUINT_TO_POINTER(key));
    if (a && a->backing && gpu_surface_external(a->backing) &&
        a->backing->surface.epoch == p->admission_surface.epoch) {
        g_hash_table_remove(c->host->surface_reservations, GUINT_TO_POINTER(key));
    }
}

static AsbGpuRpcCompletion *gpu_external_find_pending(AsbGpuControl *c, uint64_t epoch,
                                                       uint64_t client, uint64_t sequence,
                                                       uint64_t bytes, uint64_t device)
{
    for (AsbGpuRpcCompletion *p = c->pending; p; p = p->next) {
        if (p->external_heap && !p->ready && p->dispatched &&
            le64_to_cpu(p->message.epoch) == epoch && le64_to_cpu(p->message.client) == client &&
            gpu_external_cookie(&p->admission_surface) == sequence &&
            le64_to_cpu(p->admission_surface.bytes) == bytes && p->external_device == device) {
            return p;
        }
    }
    return NULL;
}

static void gpu_external_job_release(void *opaque)
{
    AsbGpuExternalJob *job = opaque;
    bool take_bql = !bql_locked();
    if (take_bql) {
        bql_lock();
    }
    if (job->range) {
        gpu_external_range_detach(job->range);
    }
    gpu_budget_charge_unref(job->charge);
    object_unref(job->owner);
    if (take_bql) {
        bql_unlock();
    }
    g_free(job);
}

static void gpu_external_job_complete(void *opaque)
{
    AsbGpuExternalJob *job = opaque;
    AsbGpuHost *host = job->host;
    AsbGpuControl *c = host->controls[job->adapter];
    if (!qatomic_read(&host->stopping) && c && c->epoch == job->epoch &&
        (c->rpc_features & ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP)) {
        AsbGpuRpcCompletion *p = gpu_external_find_pending(c, job->epoch, job->client,
                                                            job->sequence, job->bytes, job->device);
        if (p && p->external_mapping) {
            AsbGpuAllocation *a = gpu_external_reservation(c, p);
            uint32_t status = job->status;
            if (!a) {
                status = ASB_GPU_CONTROL_DEVICE_REMOVED;
            } else if (!status && !a->backing->external) {
                a->backing->external = g_steal_pointer(&job->range);
            } else if (!status) {
                status = UINT32_C(0x80070057);
            }
            p->message.status = cpu_to_le32(status);
            p->ready = true;
            gpu_control_flush(host);
        }
    }
    aio_bh_schedule_oneshot(qemu_get_aio_context(), gpu_external_job_release, job);
}

static void gpu_external_job_map(void *opaque)
{
    AsbGpuExternalJob *job = opaque;
    bool take_bql = !bql_locked();
    if (take_bql) {
        bql_lock();
    }
    job->status = ASB_GPU_CONTROL_DEVICE_REMOVED;
    if (!qatomic_read(&job->host->stopping)) {
        AsbGpuExternalRange *range =
            (AsbGpuExternalRange *)object_new(TYPE_ASB_GPU_EXTERNAL_RANGE);
        range->bytes = job->bytes;
        range->charge = g_steal_pointer(&job->charge);
        job->status = UINT32_C(0x8007000e);
        if (gpu_external_range_reserve(range, job->first_gpa)) {
            const vm_prot_t prot = VM_PROT_READ | VM_PROT_WRITE;
            kern_return_t rc = mach_vm_map(mach_task_self(), &range->address, range->bytes,
                65535, VM_FLAGS_ANYWHERE, job->right, 0, false, prot, prot, VM_INHERIT_NONE);
            if (rc == KERN_SUCCESS) {
                g_autofree char *name = g_strdup_printf("asb-gpu-external-%" PRIx64, range->gpa);
                memory_region_init_ram_ptr(&range->memory, OBJECT(range), name, range->bytes,
                                           (void *)(uintptr_t)range->address);
                Error *err = NULL;
                if (hvf_external_ram_attach(&range->memory, range->gpa, &err)) {
                    job->range = range;
                    job->status = 0;
                } else {
                    warn_report_err(err);
                }
            } else {
                warn_report("GPU-PV external heap memory entry could not map: 0x%x", rc);
            }
        }
        if (!job->range) {
            object_unref(OBJECT(range));
        }
    }
    mach_port_deallocate(mach_task_self(), job->right);
    if (take_bql) {
        bql_unlock();
    }
    aio_bh_schedule_oneshot(job->host->ctx, gpu_external_job_complete, job);
}

static bool gpu_external_heap_result(AsbGpuControl *c, const AsbGpuControlMessage *m)
{
    if (!(c->rpc_features & ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP) || !m->client ||
        !m->sequence || !m->object || !m->value ||
        (m->status && !(le32_to_cpu(m->status) & UINT32_C(0x80000000)))) {
        return false;
    }
    const uint64_t epoch = le64_to_cpu(m->epoch), client = le64_to_cpu(m->client);
    const uint64_t sequence = le64_to_cpu(m->sequence), bytes = le64_to_cpu(m->value);
    const uint64_t device = le64_to_cpu(m->object);
    mach_port_t right = MACH_PORT_NULL;
    if (!m->status) {
        right = asb_gpu_rendezvous_receive_external(epoch, client, sequence, bytes,
                                                     &c->external_peer, sizeof(c->external_peer));
        if (!MACH_PORT_VALID(right)) {
            return false;
        }
    }
    AsbGpuRpcCompletion *p = gpu_external_find_pending(c, epoch, client, sequence, bytes, device);
    if (!p || p->external_mapping) {
        if (MACH_PORT_VALID(right)) {
            mach_port_deallocate(mach_task_self(), right);
        }
        return !p;
    }
    AsbGpuAllocation *allocation = gpu_external_reservation(c, p);
    if (!allocation || m->status) {
        if (MACH_PORT_VALID(right)) {
            mach_port_deallocate(mach_task_self(), right);
        }
        p->message.status = m->status ? m->status :
            cpu_to_le32(ASB_GPU_CONTROL_DEVICE_REMOVED);
        p->ready = true;
        gpu_control_flush(c->host);
        return true;
    }
    AsbGpuExternalJob *job = g_try_new0(AsbGpuExternalJob, 1);
    if (!job) {
        mach_port_deallocate(mach_task_self(), right);
        p->message.status = cpu_to_le32(UINT32_C(0x8007000e));
        p->ready = true;
        gpu_control_flush(c->host);
        return true;
    }
    p->external_mapping = true;
    job->host = c->host;
    job->adapter = c->adapter;
    job->owner = object_ref(c->host->external_owner);
    job->charge = allocation->backing->charge;
    if (job->charge) {
        qatomic_inc(&job->charge->refs);
    }
    job->right = right;
    job->epoch = epoch;
    job->client = client;
    job->sequence = sequence;
    job->bytes = bytes;
    job->device = device;
    job->first_gpa = gpu_external_start(c->host);
    aio_bh_schedule_oneshot(qemu_get_aio_context(), gpu_external_job_map, job);
    return true;
}
#endif

static void gpu_surface_release(AsbGpuHost *host, AsbGpuAllocation *allocation)
{
    if (!allocation || allocation->released) {
        return;
    }
    gpu_surface_backing_unref(allocation->backing);
    allocation->backing = NULL;
    allocation->released = true;
    trace_asb_gpupv_allocation_destroy(allocation->handle, allocation->resource);
}

static void gpu_surface_clear(AsbGpuHost *host, uint32_t process, uint32_t device)
{
    if (!host) {
        return;
    }
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, host->allocations);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuAllocation *a = value;
        if ((!process || a->process == process) && (!device || a->device == device)) {
            g_hash_table_remove(host->native_resources, GUINT_TO_POINTER(a->resource));
            gpu_surface_release(host, a);
            g_hash_table_iter_remove(&iter);
        }
    }
    g_hash_table_iter_init(&iter, host->surface_reservations);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuAllocation *a = value;
        if ((!process || a->process == process) && (!device || a->reservation_device == device)) {
            g_hash_table_iter_remove(&iter);
        }
    }
}

static AsbGpuAllocation *gpu_surface_lookup(AsbGpuHost *host, uint32_t process, uint32_t device,
                                            uint32_t resource, uint32_t handle)
{
    AsbGpuAllocation *direct = resource
        ? g_hash_table_lookup(host->native_resources, GUINT_TO_POINTER(resource))
        : g_hash_table_lookup(host->allocations, GUINT_TO_POINTER(handle));
    if (direct || !resource) {
        return direct && direct->process == process && direct->device == device ? direct : NULL;
    }
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, host->allocations);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuAllocation *a = value;
        if (a->process == process && a->device == device &&
            (resource ? a->resource == resource : a->handle == handle)) {
            return a;
        }
    }
    return NULL;
}

static unsigned gpu_surface_create(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                   unsigned length, uint8_t *response, uint32_t *status,
                                   AsbGpuAllocation **pending)
{
    AsbGpuHost *host = s->host;
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !host || !host->surface_ram || !s->adapter_opens ||
        !qatomic_read(&s->driver_package_enabled) || !req->need_comp || length < 64) {
        return 0;
    }
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 24);
    AsbGpuDevice *owner = g_hash_table_lookup(host->devices, GUINT_TO_POINTER(device));
    uint32_t runtime_size = ldl_le_p(data + 32), resource_size = ldl_le_p(data + 36);
    uint32_t count = ldl_le_p(data + 40), flags = ldl_le_p(data + 44);
    const uint32_t allow_not_zeroed = 1u << 18;
    const uint32_t write_watch = 1u << 15;
    AsbGpuControl *control = gpu_adapter_control(s);
    bool system_capable = control && (control->rpc_features & ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY);
    /* This path deliberately admits only the standard single-allocation
     * primary description we generate, never opaque vendor data or sysmem. */
    if (!owner || owner->adapter != gpu_adapter_index(s) || owner->process != process || ldl_le_p(data + 28) || runtime_size > 4096 ||
        (resource_size && resource_size != sizeof(AsbStandardSurface)) || count != 1 ||
        (flags & ~(0x4767u | DXG_ALLOCATION_RESTRICT_SHARED_ACCESS | allow_not_zeroed |
                   (system_capable ? write_watch : 0))) ||
        ((flags & DXG_ALLOCATION_RESTRICT_SHARED_ACCESS) && (flags & 0x42u) != 0x42u) ||
        ((flags & 2) && !(flags & 1)) ||
        length !=
            ROUND_UP(64 + 12 + runtime_size + resource_size + sizeof(AsbStandardSurface), 8) ||
        (ldl_le_p(data + 64) & ~5u) || ldl_le_p(data + 68) != sizeof(AsbStandardSurface) ||
        ldl_le_p(data + 72)) {
        return 0;
    }
    AsbStandardSurface description;
    memcpy(&description, data + 76 + runtime_size + resource_size, sizeof(description));
    if (resource_size && memcmp(&description, data + 76 + runtime_size, sizeof(description))) {
        return 0;
    }
    bool system = (le32_to_cpu(description.flags) & ASB_SURFACE_SYSTEM_MEMORY) != 0;
    bool buffer = le32_to_cpu(description.kind) == ASB_SURFACE_KIND_BUFFER;
    if ((system && (!system_capable || !buffer || !(flags & 0x20) ||
                    !(flags & write_watch) || (flags & 2u))) ||
        ((flags & write_watch) && (!system_capable || !buffer)) ||
        ((flags & 0x20) && le32_to_cpu(description.kind) != 2 && !system)) {
        *status = STATUS_NOT_SUPPORTED;
        return 0;
    }
    bool native = (le32_to_cpu(description.flags) & ASB_SURFACE_NATIVE_ALLOCATION) != 0;
    bool native_texture = le32_to_cpu(description.kind) == ASB_SURFACE_KIND_NATIVE_TEXTURE;
    if (native_texture && (!native || (ldl_le_p(data + 64) & 1u))) {
        *status = STATUS_NOT_SUPPORTED;
        return 0;
    }
    AsbGpuAllocation *a;
    if (native) {
        if (!gpu_native_allocation_description(&description, control) ||
            !(flags & 1u) || (flags & (0x20u | write_watch)) ||
            ((flags & 0x40u) && !(flags & 2u)) ||
            !gpu_handle_available(host, host->next_allocation_handle) || !gpu_handle_available(host, host->next_resource_handle)) {
            *status = STATUS_NOT_SUPPORTED;
            return 0;
        }
        uint64_t object = le64_to_cpu(description.resource_key);
        AsbGpuNativeAllocation *registered =
            g_hash_table_lookup(control->native_allocations, &object);
        AsbGpuRpcClient *bound = registered ?
            g_hash_table_lookup(control->rpc_clients, &registered->client) : NULL;
        AsbGpuDevice *transport = registered ?
            g_hash_table_lookup(host->devices, GUINT_TO_POINTER(registered->device)) : NULL;
        if (!registered || registered->process != process || !bound ||
            bound->process != process || bound->device != registered->device || !transport ||
            transport->process != process || transport->adapter != owner->adapter ||
            registered->bytes != le64_to_cpu(description.bytes)) {
            return 0;
        }
        a = g_try_new0(AsbGpuAllocation, 1);
        AsbGpuSurfaceBacking *native_backing = g_try_new0(AsbGpuSurfaceBacking, 1);
        if (!a || !native_backing) {
            g_free(a);
            g_free(native_backing);
            *status = STATUS_NO_MEMORY;
            return 0;
        }
        native_backing->host = host;
        native_backing->owner_process = process;
        native_backing->owner_adapter = owner->adapter;
        native_backing->refs = 1;
        native_backing->surface = description;
        native_backing->native_client = registered->client;
        a->handle = gpu_handle_value(host, host->next_allocation_handle++);
        a->resource = gpu_handle_value(host, host->next_resource_handle++);
        a->backing = native_backing;
    } else if (le32_to_cpu(description.flags) & ASB_SURFACE_RESERVED) {
        uint64_t key = le64_to_cpu(description.resource_key);
        a = key <= UINT32_MAX
                ? g_hash_table_lookup(host->surface_reservations, GUINT_TO_POINTER(key))
                : NULL;
        if (!a || a->process != process) {
            return 0;
        }
        AsbStandardSurface expected = a->backing->surface;
        expected.flags = cpu_to_le32(le32_to_cpu(expected.flags) | ASB_SURFACE_RESERVED);
        if (memcmp(&description, &expected, sizeof(expected))) {
            return 0;
        }
        if (gpu_surface_system_memory(a->backing) && a->backing->owner_adapter != owner->adapter) {
            return 0;
        }
        if (gpu_surface_external(a->backing)) {
#ifdef ASB_EXTERNAL_HEAPS
            if (a->reservation_device != device || !a->backing->external ||
                (flags & (2u | 0x20u))) {
                return 0;
            }
#else
            return 0;
#endif
        }
    } else {
        if (!gpu_surface_valid(host, &description)) {
            return 0;
        }
        a = gpu_surface_reserve_storage(host, &description, process, owner->adapter);
        if (!a) {
            *status = STATUS_NO_MEMORY;
            return 0;
        }
    }
    AsbGpuSurfaceBacking *backing = a->backing;
    a->resource = flags & 1 ? a->resource : 0;
    a->process = process;
    a->device = device;
    a->eviction_priority = 0x78000000;
    backing->flags = flags;
    backing->shared_handle = flags & 2 ? a->resource : 0;
    a->runtime_resource = ldq_le_p(data + 48);
    backing->runtime_data = g_bytes_new(data + 76, runtime_size);
    AsbStandardSurface resource_description = description;
    resource_description.flags =
        cpu_to_le32(le32_to_cpu(description.flags) & ~ASB_SURFACE_RESERVED);
    resource_description.resource_key = 0;
    resource_description.slot = 0;
    resource_description.epoch = 0;
    backing->resource_data = resource_size
                                 ? g_bytes_new(&resource_description, sizeof(resource_description))
                                 : g_bytes_new(NULL, 0);
    backing->surface.flags = cpu_to_le32((le32_to_cpu(description.flags) & ~ASB_SURFACE_RESERVED) |
                                         (flags & 0x20 ? ASB_SURFACE_EXISTING_SYSMEM : 0) |
                                         (flags & write_watch ? ASB_SURFACE_WRITE_WATCH : 0));
    if (!gpu_surface_external(backing) && !gpu_surface_system_memory(backing) && !native) {
        bool measure_zero = trace_event_get_state(TRACE_ASB_GPUPV_ALLOCATION_ZERO);
        int64_t zero_start = measure_zero ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
        memset(host->surface_ram + backing->offset, 0, le64_to_cpu(description.bytes));
        memory_region_set_dirty(host->surface_memory, backing->offset,
                                le64_to_cpu(description.bytes));
        if (measure_zero) {
            trace_asb_gpupv_allocation_zero(a->handle, le64_to_cpu(description.bytes),
                                            qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - zero_start);
        }
    }
    /* dxgkvmb_command_createallocation_return, ARM64 natural alignment:
     * 16-byte header, 72-byte allocinfo, then the returned private data. */
    stl_le_p(response, flags);
    stl_le_p(response + 4, a->resource);
    stl_le_p(response + 8, (flags & 2) && !(flags & DXG_ALLOCATION_RESTRICT_SHARED_ACCESS) ? a->resource : 0);
    stl_le_p(response + 16, a->handle);
    stl_le_p(response + 20, sizeof(AsbStandardSurface));
    stl_le_p(response + 24,
             (ldl_le_p(data + 64) & 1u) |
                 ((le32_to_cpu(description.kind) == ASB_SURFACE_KIND_BUFFER ||
                          le32_to_cpu(description.kind) == ASB_SURFACE_KIND_STAGING) &&
                     !native && !(le32_to_cpu(description.flags) & ASB_SURFACE_CPU_WRITE_COMBINE)
                      ? (1u << 19)
                      : 0));
    stq_le_p(response + 32, le64_to_cpu(description.bytes));
    stq_le_p(response + 40, a->handle); /* opaque allocation cookie */
    stl_le_p(response + 48, native ? 0 : le32_to_cpu(description.width));
    stl_le_p(response + 52, native ? 0 : le32_to_cpu(description.height));
    stl_le_p(response + 56, native || le32_to_cpu(description.kind) == ASB_SURFACE_KIND_BUFFER ? 0
                            : le32_to_cpu(description.format) == 87                  ? 21
                            : le32_to_cpu(description.format) == 88                  ? 22
                            : le32_to_cpu(description.format) == 49                  ? 91
                            : le32_to_cpu(description.format) == 61                  ? 92
                            : le32_to_cpu(description.format) == 10                  ? 113
                            : le32_to_cpu(description.format) == 24                  ? 31
                                                                                     : 32);
    stl_le_p(response + 64, 60);
    stl_le_p(response + 68, 1);
    memcpy(response + 88, &backing->surface, sizeof(backing->surface));
    *pending = a;
    *status = 0;
    return 88 + sizeof(backing->surface);
}

static void gpu_surface_commit(AsbGpuHost *host, AsbGpuAllocation *a)
{
    AsbGpuSurfaceBacking *backing = a->backing;
    if (gpu_surface_native(backing)) {
        if (!backing->published) {
            AsbGpuControl *c = host->controls[backing->owner_adapter];
            uint64_t object = le64_to_cpu(backing->surface.resource_key);
            if (c) {
                g_hash_table_remove(c->native_allocations, &object);
            }
            backing->published = true;
            if (backing->shared_handle) {
                if (!(backing->flags & DXG_ALLOCATION_RESTRICT_SHARED_ACCESS)) {
                    g_hash_table_insert(host->shared_surfaces, GUINT_TO_POINTER(backing->shared_handle), backing);
                }
                gpu_native_share_event(host->controls[backing->owner_adapter],
                    ASB_GPU_CONTROL_NATIVE_SHARE_PUBLISHED, backing->native_client,
                    le64_to_cpu(backing->surface.resource_key), le64_to_cpu(backing->surface.bytes));
            }
        }
        g_hash_table_insert(host->native_resources, GUINT_TO_POINTER(a->resource), a);
    } else if (!backing->published) {
        AsbSurfacePoolEntry *entry = gpu_surface_entry(host, backing->slot);
        if (gpu_surface_external(backing)) {
            __atomic_store_n(&entry->surface.flags, backing->surface.flags, __ATOMIC_RELEASE);
        } else {
            entry->surface = backing->surface;
            entry->surface.resource_key = 0;
            entry->offset = cpu_to_le64(backing->offset);
            __atomic_store_n(&entry->native_lease, le64_to_cpu(backing->surface.resource_key) << 32,
                             __ATOMIC_RELEASE);
            smp_wmb();
            entry->surface.resource_key = backing->surface.resource_key;
        }
        smp_wmb();
        backing->published = true;
        if (backing->shared_handle && !(backing->flags & DXG_ALLOCATION_RESTRICT_SHARED_ACCESS)) {
            g_hash_table_insert(host->shared_surfaces, GUINT_TO_POINTER(backing->shared_handle),
                                backing);
        }
    }
    if (a->reservation_device) {
        g_hash_table_steal(host->surface_reservations, GUINT_TO_POINTER(a->handle));
        a->reservation_device = a->reservation_resource = 0;
    }
    g_hash_table_insert(host->allocations, GUINT_TO_POINTER(a->handle), a);
    trace_asb_gpupv_allocation_create(
        a->handle, a->resource, a->device, le32_to_cpu(backing->surface.width),
        le32_to_cpu(backing->surface.height), backing->offset, le64_to_cpu(backing->surface.bytes));
}

static unsigned gpu_surface_share_response(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                           unsigned length, uint32_t command, uint8_t *response,
                                           uint32_t *status, AsbGpuPendingShare **pending)
{
    AsbGpuHost *host = s->host;
    *status = STATUS_INVALID_PARAMETER;
    if (!ASB_GPUPV_GET_CLASS(s)->global || !host || !req->need_comp || length != 32) {
        goto done;
    }
    uint32_t object = ldl_le_p(data + 24);
    if (command == 1005) {
        if (g_hash_table_contains(host->nt_surface_shares, GUINT_TO_POINTER(object))) {
            *status = 0;
        }
        goto done;
    }
    AsbGpuAllocation *allocation = NULL;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, host->allocations);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AsbGpuAllocation *a = value;
        if (a->process == ldl_le_p(data + 8) && a->resource == object && !a->released &&
            a->backing && (a->backing->flags & 2)) {
            allocation = a;
            break;
        }
    }
    if (!allocation || !gpu_handle_available(host, host->next_nt_surface_handle) ||
        g_hash_table_size(host->nt_surface_shares) >= 4096) {
        goto done;
    }
    AsbGpuPendingShare *share = g_try_new0(AsbGpuPendingShare, 1);
    if (!share) {
        *status = STATUS_NO_MEMORY;
        goto done;
    }
    share->handle = gpu_handle_value(host, host->next_nt_surface_handle);
    share->surface = allocation->backing;
    share->surface->refs++;
    *pending = share;
    stl_le_p(response, share->handle);
    *status = 0;
    return 4;
done:
    if (command == 1005) {
        stl_le_p(response, *status);
    }
    return 4;
}

static unsigned gpu_surface_open(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                 unsigned length, uint8_t *response, uint32_t *status,
                                 AsbGpuAllocation **pending)
{
    AsbGpuHost *host = s->host;
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !host || !req->need_comp || !s->adapter_opens ||
        !qatomic_read(&s->driver_package_enabled) || length != 48) {
        goto done;
    }
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 24);
    AsbGpuDevice *owner = g_hash_table_lookup(host->devices, GUINT_TO_POINTER(device));
    uint32_t shared = ldl_le_p(data + 32);
    AsbGpuSurfaceBacking *backing = g_hash_table_lookup(
        data[28] ? host->nt_surface_shares : host->shared_surfaces, GUINT_TO_POINTER(shared));
    if (!owner || owner->process != process || data[28] > 1 || !backing ||
        ldl_le_p(data + 36) != 1 || ldl_le_p(data + 40) != sizeof(AsbStandardSurface) ||
        (backing->flags & 0x20) ||
        (gpu_surface_native(backing) && (owner->adapter != backing->owner_adapter ||
         !host->controls[owner->adapter] || host->controls[owner->adapter]->epoch !=
             le64_to_cpu(backing->surface.epoch)))) {
        goto done;
    }
    if (!gpu_handle_available(host, host->next_allocation_handle) ||
        !gpu_handle_available(host, host->next_resource_handle)) {
        *status = STATUS_NO_MEMORY;
        goto done;
    }
    AsbGpuAllocation *a = g_try_new0(AsbGpuAllocation, 1);
    if (!a) {
        *status = STATUS_NO_MEMORY;
        goto done;
    }
    a->handle = gpu_handle_value(host, host->next_allocation_handle++);
    a->resource = gpu_handle_value(host, host->next_resource_handle++);
    a->process = process;
    a->device = device;
    a->eviction_priority = 0x78000000;
    a->backing = backing;
    a->opened = true;
    backing->refs++;
    *pending = a;
    stl_le_p(response, a->resource);
    stl_le_p(response + 8, a->handle);
    *status = 0;
done:
    stl_le_p(response + 4, *status);
    return 12;
}

static bool gpu_blit_rect_valid(const uint8_t *data, uint32_t width, uint32_t height)
{
    int32_t left = ldl_le_p(data), top = ldl_le_p(data + 4);
    int32_t right = ldl_le_p(data + 8), bottom = ldl_le_p(data + 12);
    return left >= 0 && top >= 0 && right > left && bottom > top &&
           (uint32_t)right <= width && (uint32_t)bottom <= height;
}

static int gpu_control_surface(AsbGpuPv *s, VMBusChanReq *req)
{
    const uint8_t *data = req->msg;
    unsigned offset = req->msglen >= 20 && ldl_le_p(data) == 16 && !ldl_le_p(data + 4) ? 16 : 0;
    if (req->msglen < offset + 32 || !req->need_comp || ASB_GPUPV_GET_CLASS(s)->global ||
        !s->host || !s->adapter_opens || !qatomic_read(&s->driver_package_enabled)) {
        return 0;
    }
    data += offset;
    unsigned length = req->msglen - offset;
    uint32_t command = ldl_le_p(data + 16);
    AsbGpuControl *c = gpu_adapter_control(s);
    if (!c || (command != 38 && command != 23)) {
        return 0;
    }
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 24);
    AsbGpuRpcCompletion candidate = {0};
    candidate.request = req;
    candidate.reply_bytes = 4;
    candidate.ready = true;
    uint32_t status = STATUS_INVALID_PARAMETER;
    if (command == 23) {
        if (length < 64 || ldl_le_p(data + 32) & ~1u) {
            return 0;
        }
        AsbGpuAllocation *a = gpu_surface_lookup(s->host, process, device, 0, ldl_le_p(data + 28));
        uint64_t gpa;
        if (!a || a->released || !a->backing || a->backing->flags & 0x20 ||
            !gpu_surface_gpa(a->backing, &gpa)) {
            return 0;
        }
        candidate.surfaces[0] = a->backing;
        status = gpu_surface_gpu_status(c, a->backing);
        bool pending = gpu_surface_pending_before(c, &candidate);
        if (!status && !pending) {
            return 0;
        }
        candidate.surface_wait = true;
        candidate.context = a->handle;
        candidate.dispatched = true;
        candidate.ready = status && status != STATUS_PENDING;
        candidate.reply_bytes = candidate.ready ? 4 : 16;
        stq_le_p(candidate.surface_reply + 8, gpa);
        a->backing->refs++;
    } else {
        candidate.blit = true;
        if (!c->epoch ||
            c->connection < 0) {
            status = STATUS_NOT_SUPPORTED;
            goto complete;
        }
        if (length < 80 || ldl_le_p(data + 72) > ASB_GPU_BLIT_MAX_RECTS ||
            ldl_le_p(data + 76) || length != 80 + ldl_le_p(data + 72) * 16) {
            goto complete;
        }
        AsbGpuContext *context =
            g_hash_table_lookup(s->host->contexts, GUINT_TO_POINTER(ldl_le_p(data + 28)));
        AsbGpuAllocation *source =
            gpu_surface_lookup(s->host, process, device, 0, ldl_le_p(data + 32));
        AsbGpuAllocation *destination =
            gpu_surface_lookup(s->host, process, device, 0, ldl_le_p(data + 36));
        if (!context || context->device != device || context->process != process || !source ||
            !destination || source->released || destination->released || !source->backing ||
            !destination->backing || source->backing == destination->backing ||
            gpu_surface_external(source->backing) || gpu_surface_external(destination->backing) ||
            !gpu_blit_rect_valid(data + 40, le32_to_cpu(source->backing->surface.width),
                                 le32_to_cpu(source->backing->surface.height)) ||
            !gpu_blit_rect_valid(data + 56, le32_to_cpu(destination->backing->surface.width),
                                 le32_to_cpu(destination->backing->surface.height))) {
            goto complete;
        }
        uint32_t count = ldl_le_p(data + 72);
        for (unsigned i = 0; i < count; i++) {
            const uint8_t *rect = data + 80 + i * 16;
            if (!gpu_blit_rect_valid(rect, ldl_le_p(data + 64), ldl_le_p(data + 68)) ||
                ldl_le_p(rect) < ldl_le_p(data + 56) || ldl_le_p(rect + 4) < ldl_le_p(data + 60)) {
                goto complete;
            }
        }
        if ((source->backing->surface.flags | destination->backing->surface.flags) &
            cpu_to_le32(ASB_SURFACE_EXISTING_SYSMEM | ASB_SURFACE_NATIVE_ALLOCATION)) {
            status = STATUS_NOT_SUPPORTED;
            goto complete;
        }
        if (!context->native_queue) {
            status = STATUS_NOT_SUPPORTED;
            goto complete;
        }
        AsbGpuNativeQueue *queue = gpu_control_context_queue(c, context);
        if (!queue || c->blit_serial == UINT64_MAX) {
            status = ASB_GPU_CONTROL_STATUS_DEVICE_REMOVED;
            goto complete;
        }
        if (queue->proxy) {
            status = STATUS_NOT_SUPPORTED;
            goto complete;
        }
        uint32_t bytes = sizeof(AsbGpuBlit) + count * sizeof(AsbGpuRect);
        AsbStandardSurface description = {
            .magic = cpu_to_le64(ASB_STANDARD_SURFACE_MAGIC),
            .version = cpu_to_le32(ASB_STANDARD_SURFACE_VERSION),
            .kind = cpu_to_le32(ASB_SURFACE_KIND_BUFFER),
            .bytes = cpu_to_le64(ROUND_UP(bytes, 65536)),
        };
        AsbGpuAllocation *packet = gpu_surface_reserve_storage(s->host, &description, 0, c->adapter);
        if (!packet) {
            status = STATUS_NO_MEMORY;
            goto complete;
        }
        candidate.rpc_backing = packet->backing;
        AsbGpuBlit *blit = (void *)(s->host->surface_ram + packet->backing->offset);
        memset(blit, 0, sizeof(*blit));
        blit->source = source->backing->surface;
        blit->destination = destination->backing->surface;
        memcpy(&blit->source_rect, data + 40, 32);
        blit->rect_count = cpu_to_le32(count);
        memcpy(blit + 1, data + 80, count * sizeof(AsbGpuRect));
        gpu_surface_commit(s->host, packet);
        g_hash_table_steal(s->host->allocations, GUINT_TO_POINTER(packet->handle));
        g_free(packet);
        candidate.message = (AsbGpuControlMessage){
            .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
            .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
            .type = cpu_to_le32(ASB_GPU_CONTROL_BLIT),
            .epoch = cpu_to_le64(c->epoch),
            .client = cpu_to_le64(queue->id),
            .sequence = cpu_to_le64(++c->blit_serial),
            .object = cpu_to_le64((le64_to_cpu(candidate.rpc_backing->surface.resource_key) << 32) |
                                  candidate.rpc_backing->slot),
            .value = cpu_to_le64(bytes),
        };
        candidate.surfaces[0] = source->backing;
        candidate.surfaces[1] = destination->backing;
        source->backing->refs++;
        destination->backing->refs++;
        candidate.ready = false;
        status = 0;
    }
complete:
    trace_asb_gpupv_packet(false, req->pkt_type, req->msglen, req->transaction_id, req->need_comp,
                           command, offset);
    stl_le_p(candidate.surface_reply, status == STATUS_PENDING ? 0 : status);
    if (c->pending_count >= ASB_GPU_CONTROL_MAX_PENDING) {
        uint32_t failure = cpu_to_le32(STATUS_NO_MEMORY);
        gpu_surface_backing_unref(candidate.rpc_backing);
        gpu_surface_backing_unref(candidate.surfaces[0]);
        gpu_surface_backing_unref(candidate.surfaces[1]);
        if (vmbus_channel_reserve(req->chan, 0, sizeof(failure)) < 0 ||
            vmbus_channel_send_completion(req, &failure, sizeof(failure)) < 0) {
            return -1;
        }
        vmbus_free_req(req);
        return 1;
    }
    AsbGpuRpcCompletion *p = g_new(AsbGpuRpcCompletion, 1);
    *p = candidate;
    if (c->pending_tail) {
        c->pending_tail->next = p;
    } else {
        c->pending = p;
    }
    c->pending_tail = p;
    c->pending_count++;
    return 1;
}

static unsigned gpu_surface_priority(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                     unsigned length, uint8_t *response, bool set,
                                     uint32_t *status)
{
    g_autofree AsbGpuAllocation **batch = NULL;
    AsbGpuAllocation *single;
    unsigned result_size = 4;
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !s->adapter_opens ||
        !qatomic_read(&s->driver_package_enabled) || !req->need_comp || length < 40) {
        goto done;
    }
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 24);
    uint32_t resource = ldl_le_p(data + 28), count = ldl_le_p(data + 32);
    AsbGpuDevice *d = g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(device));
    if (!d || d->process != process || d->adapter != gpu_adapter_index(s) ||
        (resource ? count != 0 : count == 0) || count > (length - 40) / 4) {
        goto done;
    }
    unsigned entries = resource ? 1 : count;
    unsigned bytes = entries * 4;
    const uint8_t *priorities = data + 40 + count * 4;
    if ((set && bytes > length - 40 - count * 4) || (!set && bytes > ASB_RESPONSE_MAX - 4)) {
        goto done;
    }
    if (set && entries > 1) {
        batch = g_new(AsbGpuAllocation *, entries);
    }
    AsbGpuAllocation **targets = batch ? batch : &single;
    for (unsigned i = 0; i < entries; i++) {
        uint32_t handle = resource ? 0 : ldl_le_p(data + 40 + i * 4);
        AsbGpuAllocation *a = gpu_surface_lookup(s->host, process, device, resource, handle);
        if (!a || a->released) {
            goto done;
        }
        if (set) {
            targets[i] = a;
        } else {
            stl_le_p(response + 4 + i * 4, a->eviction_priority);
        }
    }
    if (set) {
        for (unsigned i = 0; i < entries; i++) {
            targets[i]->eviction_priority = ldl_le_p(priorities + i * 4);
        }
    } else {
        result_size += bytes;
    }
    *status = 0;
done:
    stl_le_p(response, *status);
    return result_size;
}

static unsigned gpu_surface_access(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                   unsigned length, uint8_t *response, uint32_t command,
                                   uint32_t *status)
{
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !req->need_comp || length < 32) {
        goto done;
    }
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 24);
    AsbGpuAllocation *a;
    if (command == 5) {
        if (length < 40 || ldl_le_p(data + 36) & ~0x80000003u) {
            goto done;
        }
        uint32_t resource = ldl_le_p(data + 28), count = ldl_le_p(data + 32);
        if ((resource && count) || (!resource && (count != 1 || length < 44))) {
            goto done;
        }
        a = gpu_surface_lookup(s->host, process, device, resource,
                               resource ? 0 : ldl_le_p(data + 40));
    } else {
        a = gpu_surface_lookup(s->host, process, device, 0, ldl_le_p(data + 28));
        if (command == 23 && (length < 64 || ldl_le_p(data + 32) & ~1u)) {
            goto done;
        }
    }
    if (!a || (command != 5 && a->released)) {
        goto done;
    }
    if ((command == 23 || command == 24) && (a->backing->flags & 0x20)) {
        /* Existing guest sysmem must not be replaced with an incoherent
         * aperture mirror. Its lock/copy contract is a separate path. */
        *status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    *status = 0;
    if (command == 23) {
        uint64_t gpa;
        if (!gpu_surface_gpa(a->backing, &gpa)) {
            *status = STATUS_NOT_SUPPORTED;
            goto done;
        }
        stq_le_p(response + 8, gpa);
        trace_asb_gpupv_allocation_lock(a->handle, gpa);
        return 16;
    }
done:
    stl_le_p(response, *status);
    return 4;
}

static void gpu_surface_destroy_commit(AsbGpuHost *host, const uint8_t *data)
{
    uint32_t resource = ldl_le_p(data + 28), process = ldl_le_p(data + 8);
    AsbGpuProcess *owner = g_hash_table_lookup(host->processes, GUINT_TO_POINTER(process));
    AsbGpuAllocation *a = gpu_surface_lookup(host, process, ldl_le_p(data + 24),
                                             resource, resource ? 0 : ldl_le_p(data + 40));
    gpu_surface_release(host, a);
    /* Native Windows may close the resource, then send a separate allocation
     * close while unwinding a CDD device. Retain a small owned tombstone until
     * that close or device teardown, without retaining pixel storage. */
    if (a && (!resource || (owner && (owner->flags & DXG_PROCESS_FLAG_LINUX)))) {
        g_hash_table_remove(host->native_resources, GUINT_TO_POINTER(a->resource));
        g_hash_table_remove(host->allocations, GUINT_TO_POINTER(a->handle));
    } else if (a && !a->tombstone &&
               g_hash_table_lookup(host->native_resources, GUINT_TO_POINTER(a->resource)) != a) {
        a->host = host;
        g_queue_push_tail(&host->surface_tombstones, a);
        a->tombstone = g_queue_peek_tail_link(&host->surface_tombstones);
        if (g_queue_get_length(&host->surface_tombstones) > 4096) {
            AsbGpuAllocation *old = g_queue_peek_head(&host->surface_tombstones);
            g_hash_table_remove(host->allocations, GUINT_TO_POINTER(old->handle));
        }
    }
}

static unsigned gpu_surface_residency(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                      unsigned length, uint8_t *response, uint32_t command,
                                      uint32_t *status)
{
    unsigned count_offset = command == 11 ? 36 : 32;
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !req->need_comp ||
        length < count_offset + 4) {
        goto done;
    }
    uint32_t process = ldl_le_p(data + 8), device = ldl_le_p(data + 24);
    uint32_t count = ldl_le_p(data + count_offset);
    uint32_t flags = ldl_le_p(data + count_offset - 4);
    if (!count || (flags & ~3u) ||
        length != ROUND_UP(count_offset + 4 + (uint64_t)count * 4, 8)) {
        goto done;
    }
    if (command == 11 && ldl_le_p(data + 28)) {
        AsbGpuPagingQueue *q =
            g_hash_table_lookup(s->host->paging_queues, GUINT_TO_POINTER(ldl_le_p(data + 28)));
        if (!q || q->process != process || q->device != device) {
            goto done;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        AsbGpuAllocation *a = gpu_surface_lookup(s->host, process, device, 0,
                                                 ldl_le_p(data + count_offset + 4 + i * 4));
        if (!a || a->released) {
            goto done;
        }
        if (command == 11 && (a->backing->flags & 0x20)) {
            VMBusGpadl *pages = a->gpadl ? vmbus_get_gpadl(req->chan, a->gpadl) : NULL;
            bool valid = pages && vmbus_gpadl_len(pages) >= le64_to_cpu(a->backing->surface.bytes);
            vmbus_put_gpadl(pages);
            if (!valid) {
                goto done;
            }
        }
    }
    /* Storage is committed CPU-visible host RAM, allocated and zeroed before
     * CREATEALLOCATION completes. Residency therefore completes synchronously;
     * there is no pending paging operation or fabricated paging fence. Evict
     * retains the shared backing, as the kernel allocation still owns it. */
    *status = 0;
done:
    if (command == 11) {
        stl_le_p(response + 16, *status);
        return 24;
    }
    return *status ? 0 : 8;
}

/* Existing-system-memory allocations bind the guest's actual pinned pages.
 * Keep a GPADL ID, not a retained reference that could outlive teardown. */
static void gpu_system_preparation_clear(AsbGpuSystemPreparation *system, VMBusGpadl *gpadl)
{
    if (system->ranges) {
        vmbus_gpadl_unpin_ram(gpadl);
        g_clear_pointer(&system->ranges, g_bytes_unref);
    }
    if (system->fd >= 0) {
        close(system->fd);
        system->fd = -1;
    }
}

static unsigned gpu_surface_set_sysmem(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                       unsigned length, uint8_t *response, uint32_t *status,
                                       VMBusGpadl **pending, AsbGpuSystemPreparation *system)
{
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !req->need_comp || length != 40) {
        goto done;
    }
    AsbGpuAllocation *a = gpu_surface_lookup(s->host, ldl_le_p(data + 8), ldl_le_p(data + 24), 0,
                                             ldl_le_p(data + 28));
    if (!a || a->released || !(a->backing->flags & 0x20) ||
        gpu_surface_external(a->backing) || a->gpadl || !ldl_le_p(data + 32)) {
        goto done;
    }
    *pending = vmbus_get_gpadl(req->chan, ldl_le_p(data + 32));
    uint64_t bytes = le64_to_cpu(a->backing->surface.bytes);
    if (!*pending) {
        goto done;
    }
    if (gpu_surface_system_memory(a->backing)) {
        AsbGpuControl *c = gpu_adapter_control(s);
        VMBusChannel *global = s->host->global_channel;
        if (!global || !vmbus_channel_is_open(global) ||
            !gpu_system_memory_capable() || !c || c->connection < 0 ||
            !(c->rpc_features & ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY) ||
            c->output_count >= ASB_GPU_CONTROL_MAX_PENDING || a->backing->owner_adapter != c->adapter ||
            a->backing->system_gpadl || a->backing->system_gpadl_id) {
            *status = STATUS_NOT_SUPPORTED;
            goto done;
        }
        GArray *ranges = vmbus_gpadl_pin_ram(global, *pending, current_machine->ram,
                                              bytes, qemu_real_host_page_size());
        if (!ranges) {
            *status = STATUS_NOT_SUPPORTED;
            goto done;
        }
        GArray *wire = g_array_sized_new(false, false, sizeof(AsbGpuSystemMemoryRange), ranges->len);
        for (guint i = 0; i < ranges->len; i++) {
            VMBusRamRange range = g_array_index(ranges, VMBusRamRange, i);
            AsbGpuSystemMemoryRange value = {cpu_to_le64(range.offset), cpu_to_le64(range.bytes)};
            g_array_append_val(wire, value);
        }
        g_array_unref(ranges);
        gsize range_bytes = (gsize)wire->len * sizeof(AsbGpuSystemMemoryRange);
        system->ranges = g_bytes_new_take(g_array_free(wire, false), range_bytes);
        system->fd = qemu_dup(memory_region_get_fd(current_machine->ram));
        if (system->fd < 0) {
            gpu_system_preparation_clear(system, *pending);
            *status = STATUS_NO_MEMORY;
            goto done;
        }
    } else {
        if (vmbus_gpadl_len(*pending) < bytes ||
            vmbus_gpadl_to_buf(req->chan, *pending, 0, s->host->surface_ram + a->backing->offset,
                              bytes) != bytes) {
            goto done;
        }
        memory_region_set_dirty(s->host->surface_memory, a->backing->offset, bytes);
    }
    *status = 0;
done:
    stl_le_p(response, *status);
    return 4;
}

/* Native redirected present history. Bound queues carry the actual native GPU
 * sequence; a submission receipt is not a ready frame. Pointers are guest-owned
 * opaque references; the host never dereferences them. A successful submission
 * retains a propagation obligation until the global send ring accepts it. */
static void gpu_present_free(AsbGpuPresent *present)
{
    if (present) {
        gpu_fence_owner_unref(present->fence);
        g_free(present);
    }
}

static bool gpu_present_fence_ready(AsbGpuHost *host, const AsbGpuPresent *present)
{
    if (!present->fence_value_ready) {
        return false;
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(host->controls); i++) {
        AsbGpuControl *c = host->controls[i];
        for (AsbGpuDeferredSignal *signal = c ? c->signals : NULL; signal; signal = signal->next) {
            if (gpu_present_depends_on_signal(present, signal)) {
                return false;
            }
        }
    }
    return true;
}

static void gpu_present_clear(AsbGpuHost *host)
{
    while (host->presents) {
        AsbGpuPresent *present = host->presents;
        host->presents = present->next;
        gpu_present_free(present);
    }
    host->present_tail = NULL;
    host->present_count = host->fence_present_count = 0;
}

static void gpu_present_cancel(AsbGpuHost *host, uint32_t process, uint32_t device,
                               uint32_t context)
{
    for (AsbGpuPresent *p = host->presents; p; p = p->next) {
        if ((!process || p->process == process) && (!device || p->device == device) &&
            (!context || p->context == context)) {
            p->discarded = true;
            p->native_ready = true;
        }
    }
}

static void gpu_flush_presents(AsbGpuHost *host)
{
    if (!host || !host->presents || !host->global_channel ||
        !vmbus_channel_is_open(host->global_channel)) {
        return;
    }
    g_autoptr(GHashTable) blocked_contexts = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_autoptr(GHashTable) blocked_queues = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_autoptr(GHashTable) blocked_history = NULL;
    AsbGpuPresent **link = &host->presents;
    while (*link) {
        AsbGpuPresent *p = *link;
        gpointer context_key = GUINT_TO_POINTER(p->context);
        gpointer queue_key = GSIZE_TO_POINTER(p->native_queue);
        gpointer history_key = GSIZE_TO_POINTER(p->queue);
        if (p->fence && !p->native_ready) {
            p->native_ready = gpu_present_fence_ready(host, p);
        }
        if (!p->native_ready ||
            (p->context && g_hash_table_contains(blocked_contexts, context_key)) ||
            (p->native_queue && g_hash_table_contains(blocked_queues, queue_key)) ||
            (p->fence && blocked_history && g_hash_table_contains(blocked_history, history_key))) {
            if (p->context) {
                g_hash_table_add(blocked_contexts, context_key);
            }
            if (p->native_queue) {
                g_hash_table_add(blocked_queues, queue_key);
            }
            if (p->fence) {
                if (!blocked_history) {
                    blocked_history = g_hash_table_new(g_direct_hash, g_direct_equal);
                }
                g_hash_table_add(blocked_history, history_key);
            }
            link = &p->next;
            continue;
        }
        if (!p->discarded) {
            trace_asb_gpupv_present_ready(p->context, p->native_queue, p->native_sequence,
                                          p->native_wait_ticket, p->token);
        }
        uint8_t message[56] = {0};
        uint64_t id = host->next_event_id + 1;
        stq_le_p(message, id);
        /* Global host-to-guest propagation uses process zero. */
        stl_le_p(message + 12, 2); /* DXGKVMB_HOST_TO_VM */
        stl_le_p(message + 16, 1); /* PROPAGATEPRESENTHISTORYTOKEN */
        stq_le_p(message + 24, p->queue);
        stq_le_p(message + 32, p->token);
        stq_le_p(message + 40, p->buffer);
        message[48] = p->discarded;
        int result = vmbus_channel_reserve(host->global_channel, 0, sizeof(message));
        if (!result) {
            result = vmbus_channel_send(host->global_channel, VMBUS_PACKET_DATA_INBAND, NULL, 0,
                                        message, sizeof(message), false, id);
        }
        if (result < 0) {
            break;
        }
        host->next_event_id = id;
        trace_asb_gpupv_present_propagate(p->context, p->queue, p->token, p->discarded, id);
        *link = p->next;
        host->present_count--;
        if (p->fence) {
            host->fence_present_count--;
        }
        gpu_present_free(p);
    }
    host->present_tail = host->presents;
    while (host->present_tail && host->present_tail->next) {
        host->present_tail = host->present_tail->next;
    }
}

static void gpu_present_native_progress(AsbGpuHost *host, unsigned adapter, uint64_t queue, uint64_t value)
{
    for (AsbGpuPresent *p = host->presents; p; p = p->next) {
        if (p->adapter == adapter && !p->native_wait_ticket && p->native_queue == queue && p->native_sequence <= value) {
            p->native_ready = true;
        }
    }
    gpu_flush_presents(host);
}

static unsigned gpu_present_response(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                     unsigned length, uint8_t *response, uint32_t *status,
                                     AsbGpuPresent **pending)
{
    AsbGpuHost *host = s->host;
    *status = STATUS_INVALID_PARAMETER;
    if (ASB_GPUPV_GET_CLASS(s)->global || !host || !req->need_comp || !s->adapter_opens ||
        !qatomic_read(&s->driver_package_enabled) || length != 72 || !host->global_channel ||
        !vmbus_channel_is_open(host->global_channel)) {
        goto done;
    }
    uint32_t process = ldl_le_p(data + 8), handle = ldl_le_p(data + 24);
    AsbGpuContext *context = g_hash_table_lookup(host->contexts, GUINT_TO_POINTER(handle));
    uint64_t queue = ldq_le_p(data + 32), token = ldq_le_p(data + 40);
    uint32_t sync = ldl_le_p(data + 64);
    AsbGpuFence *fence = NULL;
    AsbGpuDevice *device = NULL;
    if (!queue || !token) {
        goto done;
    }
    if (!handle && sync) {
        fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(sync));
        if (!fence || !fence->monitored || fence->no_wait || fence->process != process ||
            !fence->backing || ldl_le_p(data + 28) || ldl_le_p(data + 60) ||
            ldl_le_p(data + 68)) {
            goto done;
        }
        device = g_hash_table_lookup(host->devices, GUINT_TO_POINTER(fence->device));
        if (!device || device->process != process || device->adapter != gpu_adapter_index(s)) {
            goto done;
        }
    } else {
        if (!context || context->native_failed || context->adapter != gpu_adapter_index(s) ||
            context->process != process || (context->flags & DXG_CONTEXT_FLAG_SYNCHRONIZATION_ONLY)) {
            goto done;
        }
        if (sync) {
            *status = STATUS_NOT_SUPPORTED;
            goto done;
        }
    }
    for (AsbGpuPresent *p = host->presents; p; p = p->next) {
        if (p->queue == queue && p->token == token) {
            goto done;
        }
    }
    if (host->present_count >= 1024) {
        *status = STATUS_NO_MEMORY;
        goto done;
    }
    AsbGpuPresent *p = g_try_new0(AsbGpuPresent, 1);
    if (!p) {
        *status = STATUS_NO_MEMORY;
        goto done;
    }
    p->adapter = device ? device->adapter : context->adapter;
    p->process = process;
    p->context = handle;
    p->device = device ? device->handle : context->device;
    p->queue = queue;
    p->token = token;
    p->buffer = ldq_le_p(data + 48);
    p->flags = ldl_le_p(data + 56);
    p->native_ready = true;
    if (fence) {
        p->fence = gpu_fence_owner_ref(fence->backing);
        p->fence_value = fence->backing->redirected_value;
        p->signal_serial = host->next_signal_serial;
        p->fence_value_ready = gpu_fence_value(fence) >= p->fence_value;
        p->discarded = gpu_fence_value(fence) == UINT64_MAX;
        p->native_ready = p->discarded || gpu_present_fence_ready(host, p);
    } else if (context->native_queue) {
        AsbGpuControl *c = host->controls[context->adapter];
        AsbGpuNativeQueue *q = c ? g_hash_table_lookup(c->queues, &context->native_queue) : NULL;
        if (!q || c->epoch != context->native_epoch || q->client != context->native_client) {
            gpu_present_free(p);
            goto done;
        }
        p->native_queue = q->id;
        p->native_sequence = q->submitted;
        p->native_wait_ticket = context->native_wait_ticket;
        p->native_ready = !p->native_wait_ticket && q->completed >= q->submitted;
        trace_asb_gpupv_present_dependency(handle, q->id, q->submitted, p->native_ready);
    }
    *pending = p;
    *status = 0;
done:
    stl_le_p(response, *status);
    return 4;
}

static void gpu_present_commit(AsbGpuHost *host, AsbGpuPresent *p)
{
    if (host->present_tail) {
        host->present_tail->next = p;
    } else {
        host->presents = p;
    }
    host->present_tail = p;
    host->present_count++;
    if (p->fence) {
        host->fence_present_count++;
    }
    trace_asb_gpupv_present_queue(p->process, p->context, p->queue, p->token, p->flags);
}

/* Windows command 35 records a high-water mark for redirected presents. It
 * does not signal completion. Global command 1006 is the CPU signal path;
 * both resolve the same independently retained shared fence backing. */
static unsigned gpu_shared_fence_update(AsbGpuPv *s, VMBusChanReq *req, const uint8_t *data,
                                        unsigned length, uint32_t command, uint8_t *response,
                                        uint32_t *status)
{
    AsbGpuHost *host = s->host;
    bool global = ASB_GPUPV_GET_CLASS(s)->global;
    *status = STATUS_INVALID_PARAMETER;
    if (!host || !host->fence_mapped || !req->need_comp || length != 40 ||
        (command == 1006 ? !global : global || !s->adapter_opens || !qatomic_read(&s->driver_package_enabled))) {
        goto done;
    }
    uint32_t handle = ldl_le_p(data + 24), type = ldl_le_p(data + 28);
    AsbGpuFenceBacking *backing = NULL;
    if (!type) {
        backing = g_hash_table_lookup(host->nt_fence_shares, GUINT_TO_POINTER(handle));
    } else if (command == 1006 && type == 1) {
        AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(handle));
        if (fence && fence->backing && !fence->no_signal &&
            fence->process == ldl_le_p(data + 8)) {
            backing = fence->backing;
        }
    }
    if (!backing) {
        goto done;
    }
    uint64_t value = ldq_le_p(data + 32);
    /* These stores are idempotent on send-ring backpressure. Publish actual
     * CPU signals before a successful completion can wake a guest reader. */
    if (command == 35) {
        backing->redirected_value = MAX(backing->redirected_value, value);
        trace_asb_gpupv_redirected_fence(handle, backing->redirected_value);
    } else {
        gpu_deferred_publish(backing, handle, value);
    }
    *status = 0;
done:
    stl_le_p(response, *status);
    return 4;
}

static unsigned gpu_response(AsbGpuPv *s, VMBusChanReq *req, uint8_t response[ASB_RESPONSE_MAX],
                             uint32_t *command, uint32_t *offset, uint32_t *status,
                             VMBusGpadl **pending_page, AsbGpuSystemPreparation *pending_system,
                             AsbGpuFence **pending_fence,
                             AsbGpuProcess **pending_process, AsbGpuDevice **pending_device,
                             AsbGpuContext **pending_context,
                             AsbGpuPagingQueue **pending_paging_queue, AsbGpuCpuWait **pending_wait,
                             AsbGpuDeferredSignal **pending_signal,
                             AsbGpuAllocation **pending_allocation,
                             AsbGpuPendingShare **pending_share, AsbGpuPresent **pending_present)
{
    const uint8_t *data = req->msg;
    *command = UINT32_MAX;
    *offset = 0;
    *status = STATUS_INVALID_PARAMETER;
    *pending_page = NULL;
    *pending_system = (AsbGpuSystemPreparation){ .fd = -1 };
    *pending_fence = NULL;
    *pending_process = NULL;
    *pending_device = NULL;
    *pending_context = NULL;
    *pending_paging_queue = NULL;
    *pending_wait = NULL;
    *pending_signal = NULL;
    *pending_allocation = NULL;
    *pending_share = NULL;
    *pending_present = NULL;
    memset(response, 0, ASB_RESPONSE_MAX);
    if (req->pkt_type != VMBUS_PACKET_DATA_INBAND || req->msglen < 20 ||
        req->msglen > DXG_MAX_MESSAGE) {
        goto status_only;
    }
    /* Interface 40 prepends a 16-byte dxgvmb_ext_header. Older messages
     * begin directly with the command header. The traced bytes retain the
     * complete prefix so this interpretation can be checked in Windows. */
    if (ldl_le_p(data) == 16 && ldl_le_p(data + 4) == 0) {
        *offset = 16;
    }
    if (req->msglen - *offset < 20) {
        goto status_only;
    }
    *command = ldl_le_p(data + *offset + 16);
    *status = STATUS_NOT_SUPPORTED;
    if (*command == 34) {
        return gpu_present_response(s, req, data + *offset, req->msglen - *offset, response, status,
                                    pending_present);
    }
    if (*command == 35 || *command == 1006) {
        return gpu_shared_fence_update(s, req, data + *offset, req->msglen - *offset, *command,
                                       response, status);
    }
    if (*command == 27) {
        *status = STATUS_INVALID_PARAMETER;
        AsbGpuHost *host = s->host;
        if (ASB_GPUPV_GET_CLASS(s)->global || !host || !host->fence_mapped || !s->adapter_opens ||
            !qatomic_read(&s->driver_package_enabled) || req->msglen - *offset != 40) {
            goto status_only;
        }
        uint32_t process = ldl_le_p(data + *offset + 8);
        uint32_t handle = ldl_le_p(data + *offset + 24);
        uint32_t context_handle = ldl_le_p(data + *offset + 28);
        AsbGpuFenceBacking *backing =
            g_hash_table_lookup(host->nt_fence_shares, GUINT_TO_POINTER(handle));
        AsbGpuContext *context =
            g_hash_table_lookup(host->contexts, GUINT_TO_POINTER(context_handle));
        if (!backing) {
            goto status_only;
        }
        uint64_t value = ldq_le_p(data + *offset + 32);
        AsbGpuDeferredDependency deps[ASB_GPU_MAX_SIGNAL_CONTEXTS] = {0};
        AsbGpuDeferredFence fence = {0};
        AsbGpuDeferredSignal candidate = {
            .process = process, .count = 1, .deps = deps, .fences = &fence,
        };
        *status = gpu_deferred_context(host, &candidate, context);
        if (*status) {
            goto status_only;
        }
        candidate.fences[0].backing = backing;
        candidate.fences[0].value = value;
        candidate.fences[0].handle = handle;
        *status = gpu_deferred_reserve(&candidate, pending_signal);
        if (!*status && !*pending_signal) {
            gpu_deferred_publish(backing, handle, value);
        }
        goto status_only;
    }
    if (*command == 33 || *command == 61) {
        unsigned length = req->msglen - *offset;
        bool set = *command == 33;
        int32_t result_priority = 0;
        *status = STATUS_INVALID_PARAMETER;
        if (!ASB_GPUPV_GET_CLASS(s)->global && s->host && s->adapter_opens &&
            qatomic_read(&s->driver_package_enabled) && req->need_comp && length == (set ? 40 : 32)) {
            uint32_t process = ldl_le_p(data + *offset + 8);
            uint32_t handle = ldl_le_p(data + *offset + 24);
            int32_t priority = set ? (int32_t)ldl_le_p(data + *offset + 28) : 0;
            uint8_t in_process = data[*offset + (set ? 32 : 28)];
            AsbGpuContext *context =
                g_hash_table_lookup(s->host->contexts, GUINT_TO_POINTER(handle));
            if (context && context->process == process && context->adapter == gpu_adapter_index(s) &&
                in_process <= 1 && !(context->flags & ~DXG_CONTEXT_SUPPORTED_FLAGS)) {
                if (in_process) {
                    if (!set || priority == 0 || priority == 1) {
                        if (set) {
                            context->in_process_priority = priority;
                        }
                        result_priority = context->in_process_priority;
                        *status = 0;
                    }
                } else {
                    *status = priority == 0 ? 0 : STATUS_NOT_SUPPORTED;
                }
            }
            trace_asb_gpupv_context_priority(handle, process, set, in_process, priority, *status);
        }
        stl_le_p(response, *status);
        if (!set) {
            stl_le_p(response + 4, result_priority);
            return 8;
        }
        return 4;
    }
    if (*command == 37 || *command == 42) {
        /* All admitted heaps are permanently backed, and UMD RPC execution
         * completes before kernel queue signals. There are no deferred heap
         * migrations or accepted DMA submissions for this scheduler to drain. */
        *status = STATUS_INVALID_PARAMETER;
        if (!ASB_GPUPV_GET_CLASS(s)->global && s->host && s->adapter_opens &&
            qatomic_read(&s->driver_package_enabled) && req->need_comp) {
            if (*command == 37 && req->msglen - *offset == 24) {
                *status = 0;
            } else if (*command == 42 && req->msglen - *offset == 32) {
                AsbGpuDevice *device = g_hash_table_lookup(
                    s->host->devices, GUINT_TO_POINTER(ldl_le_p(data + *offset + 24)));
                if (device && device->process == ldl_le_p(data + *offset + 8) &&
                    ldl_le_p(data + *offset + 28) == 4) {
                    *status = 0;
                }
            }
        }
        goto status_only;
    }
    if ((*command == 1004 && s->host && req->msglen - *offset >= 28 &&
         !g_hash_table_contains(s->host->fences,
                                GUINT_TO_POINTER(ldl_le_p(data + *offset + 24)))) ||
        (*command == 1005 && s->host && req->msglen - *offset >= 28 &&
         g_hash_table_contains(s->host->nt_surface_shares,
                               GUINT_TO_POINTER(ldl_le_p(data + *offset + 24))))) {
        return gpu_surface_share_response(s, req, data + *offset, req->msglen - *offset, *command,
                                          response, status, pending_share);
    }
    if (*command == 1002 || *command == 1004 || *command == 1005) {
        return gpu_shared_fence_response(s, req, data + *offset, req->msglen - *offset, *command,
                                         response, status, pending_fence, pending_share);
    }
    if (*command == 32) {
        return gpu_surface_open(s, req, data + *offset, req->msglen - *offset, response, status,
                                pending_allocation);
    }
    if (*command == 4) {
        return gpu_surface_create(s, req, data + *offset, req->msglen - *offset, response, status,
                                  pending_allocation);
    }
    if (*command == 59 || *command == 60) {
        return gpu_surface_priority(s, req, data + *offset, req->msglen - *offset, response,
                                    *command == 59, status);
    }
    if (*command == 5 || *command == 23 || *command == 24) {
        return gpu_surface_access(s, req, data + *offset, req->msglen - *offset, response, *command,
                                  status);
    }
    if (*command == 45) {
        return gpu_surface_set_sysmem(s, req, data + *offset, req->msglen - *offset, response,
                                      status, pending_page, pending_system);
    }
    if (*command == 11 || *command == 12) {
        return gpu_surface_residency(s, req, data + *offset, req->msglen - *offset, response,
                                     *command, status);
    }
    if (*command == DXG_CREATE_PAGING_QUEUE) {
        /* Interface 40: handles followed by a real I/O fence page and offset.
         * No NTSTATUS prefix. Short replies reject malformed/failed requests
         * before a guest client can attempt to map a fabricated address. */
        AsbGpuHost *host = s->host;
        if (ASB_GPUPV_GET_CLASS(s)->global || !host || !req->need_comp || !s->adapter_opens ||
            !qatomic_read(&s->driver_package_enabled) || !host->fence_mapped || !s->global_peer ||
            s->global_peer->io_space_start != ASB_GPUPV_MMIO_BASE ||
            s->global_peer->io_space_length < ASB_FENCE_RAM_SIZE || req->msglen - *offset != 56) {
            *status = STATUS_INVALID_PARAMETER;
            return 0;
        }
        uint32_t process = ldl_le_p(data + *offset + 8);
        uint32_t device_handle = ldl_le_p(data + *offset + 24);
        int32_t priority = (int32_t)ldl_le_p(data + *offset + 28);
        AsbGpuDevice *device = g_hash_table_lookup(host->devices, GUINT_TO_POINTER(device_handle));
        if (!device || device->process != process || priority < -1 || priority > 1 ||
            ldl_le_p(data + *offset + 32) || ldl_le_p(data + *offset + 36) ||
            ldq_le_p(data + *offset + 40) || ldl_le_p(data + *offset + 48)) {
            *status = STATUS_INVALID_PARAMETER;
            return 0;
        }
        unsigned page = 0;
        while (page < ASB_FENCE_PAGES && host->fence_pages[page]) {
            page++;
        }
        if (page == ASB_FENCE_PAGES || !gpu_handle_available(host, host->next_fence_handle) ||
            !gpu_handle_available(host, host->next_paging_queue_handle)) {
            *status = STATUS_NO_MEMORY;
            return 0;
        }
        AsbGpuPagingQueue *queue = g_try_new0(AsbGpuPagingQueue, 1);
        AsbGpuFence *fence = g_try_new0(AsbGpuFence, 1);
        if (!queue || !fence) {
            g_free(queue);
            g_free(fence);
            *status = STATUS_NO_MEMORY;
            return 0;
        }
        queue->handle = gpu_handle_value(host, host->next_paging_queue_handle);
        queue->process = process;
        queue->device = device_handle;
        queue->sync_object = gpu_handle_value(host, host->next_fence_handle);
        queue->page = page;
        queue->priority = priority;
        fence->handle = queue->sync_object;
        fence->paging_queue = queue->handle;
        /* Initialize storage before publishing its physical address. Handles
         * and page ownership are committed only after completion is written. */
        memset(host->fence_ram + page * ASB_FENCE_PAGE_SIZE, 0, ASB_FENCE_PAGE_SIZE);
        memory_region_set_dirty(host->fence_memory, page * ASB_FENCE_PAGE_SIZE,
                                ASB_FENCE_PAGE_SIZE);
        stl_le_p(response, queue->handle);
        stl_le_p(response + 4, fence->handle);
        stq_le_p(response + 8, ASB_GPUPV_MMIO_BASE + page * ASB_FENCE_PAGE_SIZE);
        stq_le_p(response + 16, 0);
        *pending_paging_queue = queue;
        *pending_fence = fence;
        *status = 0;
        return 24;
    }
    if (*command == DXG_DESTROY_PAGING_QUEUE) {
        AsbGpuPagingQueue *queue = NULL;
        if (!ASB_GPUPV_GET_CLASS(s)->global && s->host && req->need_comp &&
            req->msglen - *offset >= 28) {
            queue = g_hash_table_lookup(s->host->paging_queues,
                                        GUINT_TO_POINTER(ldl_le_p(data + *offset + 24)));
        }
        *status =
            queue && queue->process == ldl_le_p(data + *offset + 8) ? 0 : STATUS_INVALID_PARAMETER;
        goto status_only;
    }
    if (*command == DXG_CREATE_CONTEXT) {
        /* Unlike CREATEDEVICE, this returns the whole command with its
         * context field filled. There is no NTSTATUS prefix. */
        unsigned length = req->msglen - *offset;
        if (length < 52 || length > ASB_RESPONSE_MAX) {
            *status = STATUS_INVALID_PARAMETER;
            return 0;
        }
        memcpy(response, data + *offset, length);
        stl_le_p(response + 24, 0);
        if (!ASB_GPUPV_GET_CLASS(s)->global && s->host && s->adapter_opens &&
            qatomic_read(&s->driver_package_enabled) && req->need_comp) {
            uint32_t process = ldl_le_p(data + *offset + 8);
            uint32_t handle = ldl_le_p(data + *offset + 28);
            AsbGpuDevice *device = g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(handle));
            if (!device || device->adapter != gpu_adapter_index(s) || device->process != process) {
                *status = STATUS_INVALID_PARAMETER;
            } else if (!ldl_le_p(data + *offset + 24) && !ldl_le_p(data + *offset + 32) &&
                       ldl_le_p(data + *offset + 36) <= 1 &&
                       !(ldl_le_p(data + *offset + 40) & ~DXG_CONTEXT_SUPPORTED_FLAGS) &&
                       (ldl_le_p(data + *offset + 48) == 0 ||
                        (ldl_le_p(data + *offset + 48) == sizeof(AsbGpuQueueBinding) &&
                         length >= 52 + sizeof(AsbGpuQueueBinding)))) {
                AsbGpuContext *context = NULL;
                if (gpu_handle_available(s->host, s->host->next_context_handle) &&
                    g_hash_table_size(s->host->contexts) < 4096) {
                    context = g_try_new0(AsbGpuContext, 1);
                }
                if (context) {
                    context->handle = gpu_handle_value(s->host, s->host->next_context_handle);
                    context->host = s->host;
                    context->process = process;
                    context->device = handle;
                    context->adapter = device->adapter;
                    context->client_hint = ldl_le_p(data + *offset + 44);
                    /* SynchronizationOnly is the runtime's control context,
                     * not a rendering or hardware-queue context. */
                    context->flags = ldl_le_p(data + *offset + 40);
                    if (ldl_le_p(data + *offset + 48) &&
                        !gpu_control_bind_context(s->host, context, response + 52)) {
                        g_free(context);
                        *status = STATUS_INVALID_PARAMETER;
                        return length;
                    }
                    *pending_context = context;
                    stl_le_p(response + 24, context->handle);
                    *status = 0;
                } else {
                    *status = STATUS_NO_MEMORY;
                }
            }
        }
        return length;
    }
    if (*command == DXG_DESTROY_CONTEXT) {
        AsbGpuContext *context = NULL;
        if (!ASB_GPUPV_GET_CLASS(s)->global && s->host && req->need_comp &&
            req->msglen - *offset >= 28) {
            context = g_hash_table_lookup(s->host->contexts,
                                          GUINT_TO_POINTER(ldl_le_p(data + *offset + 24)));
        }
        *status = context && context->process == ldl_le_p(data + *offset + 8)
                      ? 0
                      : STATUS_INVALID_PARAMETER;
        goto status_only;
    }
    if (*command == DXG_CREATE_DEVICE) {
        /* CREATEDEVICE is a handle-only response as well. Never return an
         * NTSTATUS in that field: any nonzero value is a purported device. */
        if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !req->need_comp ||
            req->msglen - *offset < 40) {
            *status = STATUS_INVALID_PARAMETER;
        } else if (s->adapter_opens && qatomic_read(&s->driver_package_enabled)) {
            uint32_t process = ldl_le_p(data + *offset + 8);
            AsbGpuProcess *owner = g_hash_table_lookup(s->host->processes, GUINT_TO_POINTER(process));
            if (!gpu_process_ready(s->global_peer, owner ? owner->flags : 0)) {
                *status = STATUS_NOT_SUPPORTED;
            } else if (!owner) {
                *status = STATUS_INVALID_PARAMETER;
            } else if (!(ldl_le_p(data + *offset + 24) & ~6u) && data[*offset + 28] <= 1) {
                AsbGpuDevice *device = NULL;
                if (gpu_handle_available(s->host, s->host->next_device_handle)) {
                    device = g_try_new0(AsbGpuDevice, 1);
                }
                if (!device) {
                    *status = STATUS_NO_MEMORY;
                } else {
                    device->handle = gpu_handle_value(s->host, s->host->next_device_handle);
                    device->adapter = gpu_adapter_index(s);
                    device->process = process;
                    /* RequestVSync (bit 1) and DisableGpuTimeout (bit 2) are
                     * valid device policy flags. DWM's token manager uses bit 2
                     * for its fence-only device. Preserve both; this executor
                     * has no per-device GPU watchdog to disable. Legacy mode
                     * and test devices remain unsupported. */
                    device->flags = ldl_le_p(data + *offset + 24);
                    device->cdd_device = data[*offset + 28] != 0;
                    /* Opaque guest error-reporting token, never dereferenced. */
                    device->error_token = ldq_le_p(data + *offset + 32);
                    *pending_device = device;
                    stl_le_p(response, device->handle);
                    *status = 0;
                }
            }
        }
        return 4;
    }
    if (*command == DXG_DESTROY_DEVICE) {
        AsbGpuDevice *device = NULL;
        if (!ASB_GPUPV_GET_CLASS(s)->global && s->host && req->need_comp &&
            req->msglen - *offset >= 28) {
            device = g_hash_table_lookup(s->host->devices,
                                         GUINT_TO_POINTER(ldl_le_p(data + *offset + 24)));
        }
        *status = device && device->process == ldl_le_p(data + *offset + 8)
                      ? 0
                      : STATUS_INVALID_PARAMETER;
        goto status_only;
    }
    if (*command == DXG_CREATE_PROCESS) {
        /* Native interface-40 layout: guest cookie, PID, WCHAR[261], flags.
         * The cookie is opaque guest data, never a host pointer to follow.
         * Return a process handle only; zero denotes failure. */
        if (!ASB_GPUPV_GET_CLASS(s)->global || !s->host || !req->need_comp ||
            req->msglen - *offset < 568) {
            *status = STATUS_INVALID_PARAMETER;
        } else if (gpu_process_ready(s, data[*offset + 562])) {
            uint64_t cookie = ldq_le_p(data + *offset + 24);
            uint64_t pid = ldq_le_p(data + *offset + 32);
            uint8_t flags = data[*offset + 562];
            bool terminated = false;
            for (unsigned i = 0; i < 261; i++) {
                if (!lduw_le_p(data + *offset + 40 + i * 2)) {
                    terminated = true;
                    break;
                }
            }
            if (!cookie || !pid || !terminated || (flags & ~0x1f)) {
                *status = STATUS_INVALID_PARAMETER;
            } else {
                AsbGpuProcess *process = NULL;
                unsigned slot = ASB_PROCESS_POOL_SLOTS;
                if (s->host->surface_ram) {
                    for (slot = 0; slot < ASB_PROCESS_POOL_SLOTS && s->host->process_slots[slot];
                         slot++) {
                    }
                }
                if (gpu_handle_available(s->host, s->host->next_process_handle) &&
                    (!s->host->surface_ram || slot < ASB_PROCESS_POOL_SLOTS)) {
                    process = g_try_new0(AsbGpuProcess, 1);
                }
                if (!process) {
                    *status = STATUS_NO_MEMORY;
                } else {
                    process->host = s->host;
                    process->slot = slot;
                    process->handle = gpu_handle_value(s->host, s->host->next_process_handle);
                    process->guest_cookie = cookie;
                    process->process_id = pid;
                    process->flags = flags;
                    *pending_process = process;
                    stl_le_p(response, process->handle);
                    *status = 0;
                }
            }
        }
        return 4;
    }
    if (*command == DXG_DESTROY_PROCESS) {
        if (!ASB_GPUPV_GET_CLASS(s)->global || !s->host || !req->need_comp ||
            !g_hash_table_contains(s->host->processes,
                                   GUINT_TO_POINTER(ldl_le_p(data + *offset + 8)))) {
            *status = STATUS_INVALID_PARAMETER;
        } else {
            *status = 0;
        }
        goto status_only;
    }
    if (*command == DXG_CREATE_SYNC_OBJECT) {
        uint32_t sync_flags = req->msglen - *offset >= 40 ? ldl_le_p(data + *offset + 36) : 0;
        uint32_t sync_type = req->msglen - *offset >= 36 ? ldl_le_p(data + *offset + 32) : 0;
        bool legacy = sync_type == 3;
        /* Interface-40 return: local/global handles, GPU VA, storage address,
         * offset and padding. No NTSTATUS field; zero handles mean failure.
         * CPU-only monitored fences have real mapped storage but no GPU VA.
         * Shared fences retain their backing across local handle closure;
         * GPU-VA mappings remain unsupported. */
        if (req->msglen - *offset < 128 || !req->need_comp) {
            *status = STATUS_INVALID_PARAMETER;
        } else if (!ASB_GPUPV_GET_CLASS(s)->global && s->adapter_opens &&
                   qatomic_read(&s->driver_package_enabled) && s->host && ldl_le_p(data + *offset + 8) == 0 &&
                   ldl_le_p(data + *offset + 24) == 0 && ldl_le_p(data + *offset + 32) == 3 &&
                   ldl_le_p(data + *offset + 36) == 1) {
            AsbGpuFence *fence = NULL;
            if (gpu_handle_available(s->host, s->host->next_fence_handle)) {
                fence = g_try_new0(AsbGpuFence, 1);
            }
            if (!fence) {
                *status = STATUS_NO_MEMORY;
            } else {
                fence->handle = gpu_handle_value(s->host, s->host->next_fence_handle);
                fence->value = ldq_le_p(data + *offset + 40);
                *pending_fence = fence;
                /* Device zero requests a global object, not a local handle. */
                stl_le_p(response + 4, fence->handle);
                *status = 0;
            }
        } else if (!ASB_GPUPV_GET_CLASS(s)->global && s->adapter_opens &&
                   qatomic_read(&s->driver_package_enabled) && s->host &&
                   ((legacy && (sync_flags == 1 || sync_flags == 3)) ||
                    (sync_type == 5 && s->host->fence_mapped && s->global_peer &&
                     s->global_peer->io_space_start == ASB_GPUPV_MMIO_BASE &&
                     s->global_peer->io_space_length >= ASB_FENCE_RAM_SIZE &&
                     (sync_flags == 0x80 || sync_flags == 0x83 || sync_flags == 0x483 ||
                      sync_flags == 0x80000083) &&
                     ldl_le_p(data + *offset + 64) <= 1))) {
            uint32_t process = ldl_le_p(data + *offset + 8);
            uint32_t handle = ldl_le_p(data + *offset + 24);
            AsbGpuDevice *device = g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(handle));
            unsigned page = legacy ? ASB_FENCE_PAGES : 0;
            while (!legacy && page < ASB_FENCE_PAGES && s->host->fence_pages[page]) {
                page++;
            }
            if (!process || !device || device->process != process) {
                *status = STATUS_INVALID_PARAMETER;
            } else if ((!legacy && page == ASB_FENCE_PAGES) ||
                       !gpu_handle_available(s->host, s->host->next_fence_handle) ||
                       g_hash_table_size(s->host->fences) >= 16384) {
                *status = STATUS_NO_MEMORY;
            } else {
                AsbGpuFence *fence = g_try_new0(AsbGpuFence, 1);
                if (!fence) {
                    *status = STATUS_NO_MEMORY;
                } else {
                    fence->handle = gpu_handle_value(s->host, s->host->next_fence_handle);
                    fence->process = process;
                    fence->device = legacy ? 0 : handle;
                    fence->page = page;
                    fence->monitored = !legacy;
                    fence->value = ldq_le_p(data + *offset + 40);
                    fence->backing = gpu_fence_backing_new(s->host, page, fence->value, sync_flags);
                    if (!fence->backing) {
                        g_free(fence);
                        *status = STATUS_NO_MEMORY;
                        return 32;
                    }
                    if (!legacy) {
                        memset(s->host->fence_ram + page * ASB_FENCE_PAGE_SIZE, 0,
                               ASB_FENCE_PAGE_SIZE);
                        stq_le_p(s->host->fence_ram + page * ASB_FENCE_PAGE_SIZE, fence->value);
                        memory_region_set_dirty(s->host->fence_memory, page * ASB_FENCE_PAGE_SIZE,
                                                ASB_FENCE_PAGE_SIZE);
                    }
                    stl_le_p(response, fence->handle);
                    stl_le_p(response + 4, fence->backing->shared_handle);
                    if (!legacy) {
                        stq_le_p(response + 16, ASB_GPUPV_MMIO_BASE + page * ASB_FENCE_PAGE_SIZE);
                    }
                    *pending_fence = fence;
                    *status = 0;
                }
            }
        }
        return 32;
    }
    if (*command == DXG_DESTROY_SYNC_OBJECT) {
        if (!ASB_GPUPV_GET_CLASS(s)->global || !s->host || req->msglen - *offset < 28 ||
            !req->need_comp) {
            *status = STATUS_INVALID_PARAMETER;
        } else {
            AsbGpuFence *fence = g_hash_table_lookup(
                s->host->fences, GUINT_TO_POINTER(ldl_le_p(data + *offset + 24)));
            uint32_t process = ldl_le_p(data + *offset + 8);
            AsbGpuPagingQueue *queue =
                fence && fence->paging_queue
                    ? g_hash_table_lookup(s->host->paging_queues,
                                          GUINT_TO_POINTER(fence->paging_queue))
                    : NULL;
            /* Windows releases the client sync handle before its queue.
             * The queue retains the backing page until queue destruction. */
            *status = fence && (queue              ? queue->process == process
                                : fence->monitored || fence->backing ? fence->process == process
                                                   : !fence->paging_queue && !process)
                          ? 0
                          : STATUS_INVALID_PARAMETER;
        }
        goto status_only;
    }
    if (*command == DXG_WAIT_SYNC_OBJECT_CPU) {
        *status = STATUS_INVALID_PARAMETER;
        if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !qatomic_read(&s->driver_package_enabled) ||
            !s->adapter_opens || !s->host->global_channel ||
            !vmbus_channel_is_open(s->host->global_channel) || !req->need_comp ||
            req->msglen - *offset < 56) {
            goto status_only;
        }
        uint32_t process_handle = ldl_le_p(data + *offset + 8);
        uint32_t device_handle = ldl_le_p(data + *offset + 24);
        uint32_t count = ldl_le_p(data + *offset + 28);
        uint32_t flags = ldl_le_p(data + *offset + 32);
        uint64_t event = ldq_le_p(data + *offset + 40);
        AsbGpuProcess *process =
            g_hash_table_lookup(s->host->processes, GUINT_TO_POINTER(process_handle));
        AsbGpuDevice *device =
            g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(device_handle));
        if (!process || !device || device->process != process_handle || !count || count > 32 ||
            (flags & ~1u) || !event || data[*offset + 48] > 1) {
            goto status_only;
        }
        uint32_t expected = 56 + count * 12;
        uint32_t length = req->msglen - *offset;
        if (length != expected && length != ROUND_UP(expected, 8)) {
            goto status_only;
        }
        for (unsigned i = 0; i < count; i++) {
            uint32_t handle = ldl_le_p(data + *offset + 56 + i * 4);
            AsbGpuFence *fence = g_hash_table_lookup(s->host->fences, GUINT_TO_POINTER(handle));
            if (!fence || !fence->monitored || fence->no_wait || fence->process != process_handle ||
                fence->device != device_handle) {
                goto status_only;
            }
        }
        if (s->host->cpu_wait_count >= 4096) {
            *status = STATUS_NO_MEMORY;
            goto status_only;
        }
        AsbGpuCpuWait *wait = g_try_new0(AsbGpuCpuWait, 1);
        if (!wait) {
            *status = STATUS_NO_MEMORY;
            goto status_only;
        }
        wait->process = process_handle;
        wait->device = device_handle;
        wait->count = count;
        wait->flags = flags;
        wait->event = event;
        wait->dereference_event = data[*offset + 48];
        for (unsigned i = 0; i < count; i++) {
            wait->fences[i] = ldl_le_p(data + *offset + 56 + i * 4);
            wait->values[i] = ldq_le_p(data + *offset + 56 + count * 4 + i * 8);
            AsbGpuFence *fence =
                g_hash_table_lookup(s->host->fences, GUINT_TO_POINTER(wait->fences[i]));
            if (fence->backing && fence->backing->unwait_on_destroy) {
                wait->backings[i] = fence->backing;
            }
        }
        *pending_wait = wait;
        *status = 0;
        goto status_only;
    }
    if (*command == DXG_IS_SYNC_OBJECT_SIGNALED) {
        *status = STATUS_INVALID_PARAMETER;
        if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !s->adapter_opens ||
            !qatomic_read(&s->driver_package_enabled) || !req->need_comp ||
            req->msglen - *offset != 32) {
            goto status_only;
        }
        AsbGpuHost *host = s->host;
        uint32_t process = ldl_le_p(data + *offset + 8);
        uint32_t handle = ldl_le_p(data + *offset + 24);
        AsbGpuFence *fence = g_hash_table_lookup(host->fences, GUINT_TO_POINTER(handle));
        if (!g_hash_table_contains(host->processes, GUINT_TO_POINTER(process)) ||
            !gpu_fence_process_matches(host, fence, process, true) ||
            !fence->backing || fence->monitored || fence->backing->page != ASB_FENCE_PAGES) {
            goto status_only;
        }
        uint64_t completed = gpu_fence_value(fence);
        for (unsigned i = 0; i < G_N_ELEMENTS(host->controls); i++) {
            AsbGpuControl *c = host->controls[i];
            for (AsbGpuDeferredSignal *signal = c ? c->signals : NULL; signal; signal = signal->next) {
                for (unsigned j = 0; j < signal->count; j++) {
                    if (signal->fences[j].backing == fence->backing &&
                        signal->fences[j].value > completed) {
                        *status = STATUS_GRAPHICS_TRY_AGAIN_LATER;
                        goto status_only;
                    }
                }
            }
        }
        *status = 0;
        goto status_only;
    }
    if (*command == DXG_WAIT_SYNC_OBJECT_GPU) {
        *status = STATUS_INVALID_PARAMETER;
        if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !qatomic_read(&s->driver_package_enabled) ||
            !s->adapter_opens || !req->need_comp || req->msglen - *offset < 40) {
            goto status_only;
        }
        uint32_t process = ldl_le_p(data + *offset + 8);
        uint32_t handle = ldl_le_p(data + *offset + 24);
        uint32_t count = ldl_le_p(data + *offset + 28);
        AsbGpuContext *context = g_hash_table_lookup(s->host->contexts, GUINT_TO_POINTER(handle));
        if (!context || context->native_failed || context->process != process || !count ||
            count > 32 || (context->flags & ~DXG_CONTEXT_SUPPORTED_FLAGS) || data[*offset + 32] > 1) {
            goto status_only;
        }
        if (data[*offset + 32] && count != 1) {
            goto status_only;
        }
        uint32_t expected = 40 + count * 12;
        uint32_t length = req->msglen - *offset;
        if (length != expected && length != ROUND_UP(expected, 8)) {
            goto status_only;
        }
        bool ready = true;
        for (unsigned i = 0; i < count; i++) {
            uint64_t value = ldq_le_p(data + *offset + 40 + i * 8);
            uint32_t fence_handle = ldl_le_p(data + *offset + 40 + count * 8 + i * 4);
            AsbGpuFence *fence =
                g_hash_table_lookup(s->host->fences, GUINT_TO_POINTER(fence_handle));
            if (!gpu_fence_context_matches(s->host, fence, process, context->device, data[*offset + 32])) {
                goto status_only;
            }
            ready &= gpu_fence_value(fence) >= value;
        }
        /* Non-ready native waits are accepted by the ordered control path.
         * Reject unsupported/unbound waits rather than fabricating progress. */
        trace_asb_gpupv_gpu_wait(handle, count, ready);
        *status = ready ? 0 : STATUS_NOT_SUPPORTED;
        goto status_only;
    }
    if (*command == DXG_SIGNAL_SYNC_OBJECT) {
        *status = STATUS_INVALID_PARAMETER;
        if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !qatomic_read(&s->driver_package_enabled) ||
            !s->adapter_opens || req->msglen - *offset < 56) {
            goto status_only;
        }
        uint32_t process = ldl_le_p(data + *offset + 8);
        uint32_t count = ldl_le_p(data + *offset + 24);
        uint32_t flags = ldl_le_p(data + *offset + 28);
        uint32_t contexts = ldl_le_p(data + *offset + 32);
        uint32_t base = 56 + count * 4 + contexts * 4;
        uint32_t length = req->msglen - *offset;
        if (flags == 2 && !count) {
            if (!contexts || contexts > ASB_GPU_MAX_SIGNAL_CONTEXTS || !req->need_comp ||
                ldl_le_p(data + *offset + 36) ||
                (length != base && length != ROUND_UP(base, 8)) ||
                !s->host->global_channel || !vmbus_channel_is_open(s->host->global_channel)) {
                goto status_only;
            }
            uint64_t event = ldq_le_p(data + *offset + 48);
            if (!event) {
                goto status_only;
            }
            if (s->host->cpu_wait_count >= 4096) {
                *status = STATUS_NO_MEMORY;
                goto status_only;
            }
            AsbGpuDeferredDependency deps[ASB_GPU_MAX_SIGNAL_CONTEXTS] = {0};
            AsbGpuDeferredFence fences[ASB_GPU_MAX_SIGNAL_FENCES] = {0};
            AsbGpuDeferredSignal candidate = {
                .process = process, .deps = deps, .fences = fences,
            };
            uint32_t device = 0;
            for (unsigned i = 0; i < contexts; i++) {
                uint32_t handle = ldl_le_p(data + *offset + 56 + i * 4);
                AsbGpuContext *context = g_hash_table_lookup(s->host->contexts,
                                                            GUINT_TO_POINTER(handle));
                if (!context || !context->native_queue || (device && device != context->device)) {
                    *status = STATUS_INVALID_PARAMETER;
                    goto status_only;
                }
                device = context->device;
                *status = gpu_deferred_context(s->host, &candidate, context);
                if (*status) {
                    goto status_only;
                }
            }
            AsbGpuCpuWait *wait = g_try_new0(AsbGpuCpuWait, 1);
            if (!wait) {
                *status = STATUS_NO_MEMORY;
                goto status_only;
            }
            wait->process = process;
            wait->device = device;
            wait->event = event;
            wait->dereference_event = true;
            candidate.event = wait;
            *status = gpu_deferred_reserve(&candidate, pending_signal);
            if (*status) {
                g_free(wait);
            } else if (!*pending_signal) {
                *pending_wait = wait;
            }
            goto status_only;
        }
        if (!count || count > ASB_GPU_MAX_SIGNAL_FENCES || contexts > ASB_GPU_MAX_SIGNAL_CONTEXTS ||
            (flags & ~5u) ||
            ldl_le_p(data + *offset + 36) || length < base) {
            goto status_only;
        }
        AsbGpuFence *first = g_hash_table_lookup(
            s->host->fences, GUINT_TO_POINTER(ldl_le_p(data + *offset + 56)));
        bool legacy = first && !first->monitored && first->backing;
        uint32_t expected = base + (legacy ? 0 : count * 8);
        if (legacy && count == 1 && length >= base + 8 && !ldq_le_p(data + *offset + base)) {
            expected += 8;
        }
        if ((legacy && count != 1) ||
            (length != expected && length != ROUND_UP(expected, 8))) {
            goto status_only;
        }
        if (legacy && (flags & 1)) {
            *status = STATUS_NOT_SUPPORTED;
            goto status_only;
        }
        if (!contexts) {
            uint32_t handle = ldl_le_p(data + *offset + 48);
            AsbGpuDevice *device = g_hash_table_lookup(s->host->devices, GUINT_TO_POINTER(handle));
            if (!device || device->process != process || ldl_le_p(data + *offset + 52)) {
                goto status_only;
            }
        }
        for (unsigned i = 0; i < count; i++) {
            uint32_t handle = ldl_le_p(data + *offset + 56 + i * 4);
            AsbGpuFence *fence = g_hash_table_lookup(s->host->fences, GUINT_TO_POINTER(handle));
            uint64_t value = ldq_le_p(data + *offset + (legacy ? 40 : base + i * 8));
            if (!gpu_fence_process_matches(s->host, fence, process, false) ||
                (legacy ? fence->monitored || !fence->backing : !fence->monitored) ||
                (!(flags & 4) && value < gpu_fence_value(fence))) {
                goto status_only;
            }
        }
        *status = gpu_deferred_prepare(s->host, data + *offset, process, count, contexts, base,
                                       legacy,
                                       pending_signal);
        if (*status || *pending_signal) {
            goto status_only;
        }
        /* An already-complete queue or CPU signal can publish immediately.
         * This store remains idempotent if the VMBus reply needs a retry. */
        for (unsigned i = 0; i < count; i++) {
            AsbGpuFence *fence = g_hash_table_lookup(
                s->host->fences, GUINT_TO_POINTER(ldl_le_p(data + *offset + 56 + i * 4)));
            uint64_t value = ldq_le_p(data + *offset + (legacy ? 40 : base + i * 8));
            if (fence->backing) {
                gpu_deferred_publish(fence->backing, fence->handle, value);
                continue;
            }
            gpu_fence_set_value(fence, value);
            qatomic_store_release(
                (uint64_t *)(s->host->fence_ram + fence->page * ASB_FENCE_PAGE_SIZE),
                cpu_to_le64(gpu_fence_value(fence)));
            memory_region_set_dirty(s->host->fence_memory, fence->page * ASB_FENCE_PAGE_SIZE, 8);
            /* A later signal in this packet/batch may rewind the same fence.
             * An already-satisfied aggregate wait must stay satisfied. */
            gpu_latch_cpu_waits(s->host);
            trace_asb_gpupv_fence_signal(fence->handle, gpu_fence_value(fence));
        }
        *status = 0;
        goto status_only;
    }
    if (*command == DXG_SET_IO_SPACE) {
        /* Register the reserved CPU-visible GPU aperture and optional guest
         * shared page. Individual allocation mappings are separate services. */
        *status = STATUS_INVALID_PARAMETER;
        if (!ASB_GPUPV_GET_CLASS(s)->global || !req->need_comp || req->msglen - *offset < 44 ||
            ldq_le_p(data + *offset + 24) != ASB_GPUPV_MMIO_BASE ||
            ldq_le_p(data + *offset + 32) != ASB_GPUPV_MMIO_SIZE) {
            goto status_only;
        }
        uint32_t gpadl = ldl_le_p(data + *offset + 40);
        if (gpadl) {
            *pending_page = vmbus_get_gpadl(req->chan, gpadl);
            /* Windows uses a 0x808-byte global shared-page payload. */
            if (!*pending_page || vmbus_gpadl_len(*pending_page) < 0x808) {
                vmbus_put_gpadl(*pending_page);
                *pending_page = NULL;
                goto status_only;
            }
        }
        *status = 0;
        goto status_only;
    }
    if (*command == DXG_OPEN_ADAPTER) {
        /* These fields follow the 24-byte, eight-byte-aligned command header.
         * Keep one logical host adapter; rendering resources are separate. */
        uint32_t maximum = 0, minimum = 0;
        if (req->msglen - *offset >= 40) {
            maximum = ldl_le_p(data + *offset + 24);
            minimum = ldl_le_p(data + *offset + 28);
            if (minimum <= DXG_INTERFACE_VERSION && maximum >= DXG_INTERFACE_VERSION &&
                s->adapter_opens != UINT_MAX) {
                *status = 0;
                stl_le_p(response, gpu_adapter_handle(s));
            }
        } else {
            *status = STATUS_INVALID_PARAMETER;
        }
        stl_le_p(response + 4, *status);
        stl_le_p(response + 8, DXG_INTERFACE_VERSION);
        stl_le_p(response + 12, DXG_INTERFACE_VERSION);
        trace_asb_gpupv_adapter(maximum, minimum, DXG_INTERFACE_VERSION, *status);
        return 16;
    }
    if (*command == DXG_CHANGE_VIDEO_MEMORY_RESERVATION) {
        AsbGpuControl *c = gpu_adapter_control(s);
        *status = STATUS_INVALID_PARAMETER;
        if (req->pkt_type != VMBUS_PACKET_DATA_INBAND ||
            ASB_GPUPV_GET_CLASS(s)->global || !s->host || !s->adapter_opens ||
            !qatomic_read(&s->driver_package_enabled) || !req->need_comp ||
            req->msglen - *offset != 56) {
            goto status_only;
        }
        const uint8_t *args = data + *offset;
        uint32_t handle = ldl_le_p(args + 8);
        uint64_t target = ldq_le_p(args + 24);
        uint32_t adapter = ldl_le_p(args + 32);
        unsigned segment = ldl_le_p(args + 36);
        uint64_t reservation = ldq_le_p(args + 40);
        AsbGpuProcess *process = g_hash_table_lookup(s->host->processes, GUINT_TO_POINTER(handle));
        if (!process || !process->published || (target && target != handle) ||
            (adapter && adapter != gpu_adapter_handle(s)) || segment > 1 || ldl_le_p(args + 48)) {
            goto status_only;
        }
        *status = STATUS_NOT_SUPPORTED;
        if (!gpu_memory_reservations_supported(c)) {
            goto status_only;
        }
        uint64_t capacity = gpu_reservation_capacity(c, segment);
        uint64_t available = gpu_reservation_available(c, process, segment, capacity);
        *status = reservation <= available ? 0 : STATUS_INVALID_PARAMETER;
        goto status_only;
    }
    if (*command == DXG_CLOSE_ADAPTER) {
        if (req->msglen - *offset >= 28 && s->adapter_opens &&
            ldl_le_p(data + *offset + 24) == gpu_adapter_handle(s)) {
            *status = 0;
        } else {
            *status = STATUS_INVALID_PARAMETER;
        }
        goto status_only;
    }
    if (*command == DXG_STOP_ADAPTER) {
        *status = 0; /* No rendering resources exist to drain yet. */
        goto status_only;
    }
    if (*command == DXG_INTERNAL_ADAPTER_INFO && s->adapter_opens) {
        /* dxgkvmb_command_getinternaladapterinfo_return, interface 40:
         * four DWORDs, LUID, WCHAR[80], WCHAR[260], and a final vGPU LUID.
         * This identifies the logical backend; it does not advertise any
         * D3D12 UMD feature level or make an unsupported graphics call work. */
        stl_le_p(response + 8, ASB_HOST_DDI_VERSION);
        stq_le_p(response + 16, gpu_adapter_luid(s));
        gpu_string(response + 24, 80, gpu_adapter_name(s));
        gpu_string(response + 184, 260, gpu_adapter_index(s) ? "ROOT\\ASBMETAL\\0001" : "ROOT\\ASBMETAL\\0000");
        stq_le_p(response + 704, gpu_adapter_luid(s));
        *status = 0;
        trace_asb_gpupv_adapter_info(ASB_HOST_DDI_VERSION, gpu_adapter_luid(s), 712);
        return 712;
    }
    if (*command == DXG_GET_STANDARD_ALLOCATION_DATA) {
        /* Interface 40: header[24], type and three size/index DWORDs, then
         * standard surface data. The return is status, two sizes, surface
         * data[24], followed by each requested private-data buffer. */
        *status = STATUS_INVALID_PARAMETER;
        if (ASB_GPUPV_GET_CLASS(s)->global || !s->host || !qatomic_read(&s->driver_package_enabled) ||
            !s->adapter_opens || !req->need_comp || req->msglen - *offset != 64 ||
            !g_hash_table_lookup(s->host->processes,
                                 GUINT_TO_POINTER(ldl_le_p(data + *offset + 8)))) {
            goto status_only;
        }
        uint32_t type = ldl_le_p(data + *offset + 24);
        uint32_t alloc_size = ldl_le_p(data + *offset + 28);
        uint32_t resource_size = ldl_le_p(data + *offset + 32);
        uint32_t physical = ldl_le_p(data + *offset + 36);
        uint32_t width = ldl_le_p(data + *offset + 40);
        uint32_t height = ldl_le_p(data + *offset + 44);
        bool staging = type == 3;
        uint32_t format = staging ? 22 : ldl_le_p(data + *offset + 48);
        uint32_t dxgi = staging ? 88 : format == 21 ? 87 : format == 22 ? 88 : format == 32 ? 28
                                      : format == 113 ? 10
                                      : format == 31 ? 24
                                      : type == 1 && format == 91 ? 49
                                      : type == 1 && format == 92 ? 61
                                      : type == 1 && format == 28 ? 65 : 0;
        uint64_t pitch = ROUND_UP((uint64_t)width * asb_surface_format_bytes(dxgi), 256);
        uint64_t bytes = ROUND_UP(pitch * height, type == 2 || staging ? 4096 : 65536);
        if ((type != 1 && type != 2 && !staging) || !dxgi) {
            *status = STATUS_NOT_SUPPORTED;
        } else if (!physical && width && width <= 16384 && height && height <= 16384 &&
                   bytes <= ASB_STANDARD_SURFACE_MAX_BYTES &&
                   (!alloc_size || alloc_size == sizeof(AsbStandardSurface)) &&
                   (!resource_size || resource_size == sizeof(AsbStandardSurface))) {
            AsbStandardSurface info = {
                .magic = cpu_to_le64(ASB_STANDARD_SURFACE_MAGIC),
                .version = cpu_to_le32(ASB_STANDARD_SURFACE_VERSION),
                .kind = cpu_to_le32(staging ? ASB_SURFACE_KIND_STAGING : type),
                .width = cpu_to_le32(width),
                .height = cpu_to_le32(height),
                .format = cpu_to_le32(dxgi),
                .row_pitch = cpu_to_le32(pitch),
                .bytes = cpu_to_le64(bytes),
            };
            unsigned length = 36;
            stl_le_p(response + 4, sizeof(info));
            stl_le_p(response + 8, sizeof(info));
            memcpy(response + 12, data + *offset + 40, 24);
            if (type == 2) {
                stl_le_p(response + 24, pitch);
            } else if (staging) {
                stl_le_p(response + 20, pitch);
            }
            if (alloc_size) {
                memcpy(response + length, &info, sizeof(info));
                length += sizeof(info);
            }
            if (resource_size) {
                memcpy(response + length, &info, sizeof(info));
                length += sizeof(info);
            }
            *status = 0;
            stl_le_p(response, *status);
            trace_asb_gpupv_standard_surface(type, width, height, format, alloc_size, resource_size,
                                             *status);
            return length;
        }
        trace_asb_gpupv_standard_surface(type, width, height, format, alloc_size, resource_size,
                                         *status);
        goto status_only;
    }
    if (*command == DXG_QUERY_ADAPTER_INFO && s->adapter_opens) {
        /* Published D3DKMT_QUERYADAPTERINFO payload. Interface 40 returns
         * NTSTATUS followed immediately by the query's private data. */
        uint32_t query, bytes;
        unsigned result_bytes = 4;

        if (req->msglen - *offset < 32) {
            *status = STATUS_INVALID_PARAMETER;
            goto status_only;
        }
        query = ldl_le_p(data + *offset + 24);
        bytes = ldl_le_p(data + *offset + 28);
        AsbGpuProcess *owner = s->host ? g_hash_table_lookup(s->host->processes,
            GUINT_TO_POINTER(ldl_le_p(data + *offset + 8))) : NULL;
        bool linux_process = owner && (owner->flags & DXG_PROCESS_FLAG_LINUX);
        if (bytes > req->msglen - *offset - 32) {
            *status = STATUS_INVALID_PARAMETER;
            goto status_only;
        }
        if (bytes > ASB_RESPONSE_MAX - 4) {
            *status = STATUS_INVALID_PARAMETER;
            goto status_only;
        }
        /* Native Windows validates the complete private-data span before
         * reading NTSTATUS. Keep typed error replies intact as well. */
        memcpy(response + 4, data + *offset + 32, bytes);
        result_bytes = 4 + bytes;
        if (query == KMT_PHYSICAL_ADAPTER_COUNT && bytes == 4) {
            stl_le_p(response + 4, 1); /* One logical Metal backend. */
            *status = 0;
        } else if (query == KMT_PHYSICAL_ADAPTER_DEVICE_IDS && bytes == 28) {
            if (ldl_le_p(data + *offset + 32) != 0) {
                *status = STATUS_INVALID_PARAMETER;
            } else {
                stl_le_p(response + 8, s->physical_vendor);
                stl_le_p(response + 12, s->physical_device);
                stl_le_p(response + 16, s->physical_subvendor);
                stl_le_p(response + 20, s->physical_subsystem);
                stl_le_p(response + 24, s->physical_revision);
                stl_le_p(response + 28, s->physical_bus);
                *status = 0;
            }
        } else if (qatomic_read(&s->driver_package_enabled) &&
                   query == KMT_CURRENT_DISPLAY_MODE &&
                   bytes == sizeof(s->display_mode)) {
            if (ldl_le_p(response + 4)) {
                *status = STATUS_INVALID_PARAMETER;
            } else if (s->display_mode.width && s->display_mode.height) {
                memcpy(response + 4, &s->display_mode, sizeof(s->display_mode));
                *status = 0;
            }
        } else if (qatomic_read(&s->driver_package_enabled) && query == 3 && bytes == 24) {
            /* The file-backed device aperture is a dedicated virtual segment,
             * outside guest general-purpose RAM. Count only allocatable data,
             * not pool metadata, the unbacked MMIO reservation, or the worker's
             * additional native copies of those same surfaces. */
            memset(response + 4, 0, 24);
            if (s->host && s->host->surface_ram) {
                stq_le_p(response + 4, s->host->budget ? s->host->budget->page->capacity :
                         s->host->surface_bytes - s->host->surface_data_offset);
            }
            uint64_t shared = gpu_system_memory_budget(gpu_adapter_control(s));
            stq_le_p(response + 20, shared);
            trace_asb_gpupv_segment_sizes(ldq_le_p(response + 4), 0, shared);
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && query == 5 && bytes == 12) {
            memset(response + 4, 0, 12);
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && (query == 11 || query == 55 || query == 19) &&
                   bytes == 4) {
            /* CHECKDRIVERUPDATESTATUS[_RENDER] returns a BOOL. There is no
             * driver update in progress. Direct flip is also unsupported.
             * The native runtime asks this after
             * loading the UMD and before calling OpenAdapter12. */
            stl_le_p(response + 4, 0);
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && query == 25 && bytes == 78) {
            /* D3DKMT_NODEMETADATA: packed physical-adapter/node selector,
             * followed by the same metadata as DDIGETNODEMETADATA. */
            uint32_t selector = ldl_le_p(response + 4);
            memset(response + 8, 0, 74);
            *status = STATUS_INVALID_PARAMETER;
            if (!selector) {
                gpu_node_metadata(response + 8);
                *status = 0;
            }
            trace_asb_gpupv_node(selector, *status);
        } else if (qatomic_read(&s->driver_package_enabled) && query == 27 && bytes == 4) {
            /* KMTQAITYPE_XBOX is a BOOL query, not an optional capability
             * request. This Windows PC adapter is not an Xbox adapter. */
            stl_le_p(response + 4, 0);
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && (query == 13 || query == 56) && bytes == 4) {
            stl_le_p(response + 4, ASB_KMT_DRIVER_VERSION);
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && (query == 15 || query == 57) && bytes == 4) {
            stl_le_p(response + 4, 0x81); /* RenderSupported, Paravirtualized. */
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && (query == 17 || query == 58) && bytes == 12) {
            memset(response + 4, 0, 12);
            stl_le_p(response + 12, 1); /* WDDM 1.2 SupportNonVGA only. */
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && (query == 8 || query == 54) && bytes == 2080) {
            memset(response + 4, 0, 2080);
            gpu_string(response + 4, 260, gpu_adapter_name(s));
            gpu_string(response + 1044, 260, "No DAC (render-only)");
            gpu_string(response + 1564, 260, "AppSandbox virtual Metal adapter");
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && query == 18 && bytes == 8) {
            if (s->umd_version_valid && !linux_process) {
                stq_le_p(response + 4, s->umd_version);
                *status = 0;
            } else {
                *status = STATUS_NOT_SUPPORTED;
            }
        } else if (qatomic_read(&s->driver_package_enabled) &&
                   (query == 22 || query == 24 || query == 59 || query == 70 || query == 75 ||
                    query == 76 || query == 77 || query == 80) &&
                   bytes == 4) {
            /* Typed WDDM 1.3/2.0/2.7/2.9/3.0/3.1 and cross-adapter flags.
             * Optional MMU, hardware scheduling/flip queues, displayables,
             * native fences and cross-adapter resources stay off. New runtime
             * queries still require a valid zero value on an older driver. */
            stl_le_p(response + 4, 0);
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && query == 60 && bytes == 80) {
            memset(response + 4, 0, 80);
            gpu_string(response + 4, 40, gpu_adapter_index(s) ? "{53420002-0041-0000-8000-000000000001}" : "{53420001-0041-0000-8000-000000000001}");
            *status = 0;
        } else if (qatomic_read(&s->driver_package_enabled) && (query == 65 || query == 66) && bytes == 8192) {
            memset(response + 4, 0, 8192);
            gpu_string(response + 4, 4096, gpu_adapter_name(s));
            *status = 0;
        } else if (query == KMT_QUERY_REGISTRY && qatomic_read(&s->driver_package_enabled)) {
            *status = gpu_registry(s, data + *offset + 32, bytes, response + 4, linux_process);
            if (bytes >= 552) {
                trace_asb_gpupv_registry(ldl_le_p(response + 4), ldl_le_p(response + 8),
                                         ldl_le_p(response + 544), ldl_le_p(response + 540),
                                         *status);
            }
        } else if (query == KMT_UMD_FILE_NAME && qatomic_read(&s->driver_package_enabled) && bytes == 524) {
            uint32_t version = ldl_le_p(response + 4);

            /* DXGI CheckInterfaceSupport(IID_IDXGIDevice) probes versions
             * 0..3 and advances only after STATUS_INVALID_PARAMETER. Reject
             * an unavailable version with that status so it can reach the
             * real D3D12 UMD; STATUS_NOT_SUPPORTED terminates the search. */
            memset(response + 8, 0, 520);
            *status = STATUS_INVALID_PARAMETER;
            if (version == 3 || (version == 2 && !linux_process && s->umd_d3d11)) {
                const char *path = gpu_umd_path(s, linux_process, true);
                if (path) {
                    gpu_string(response + 8, 260, path);
                    *status = 0;
                }
            }
        }
        stl_le_p(response, *status);
        trace_asb_gpupv_query(query, bytes, *status);
        return result_bytes;
    }
    if (*command == DXG_GET_REGISTRY_KEYS) {
        char path[261] = "";
        /* GETREGISTRYKEYS_RETURN starts with an entry count, then NTSTATUS.
         * A four-byte status-only reply would be interpreted as a huge count
         * and leave status uninitialized in the native Windows client. */
        if (req->msglen - *offset < 544 || !gpu_registry_name(data + *offset + 24, path)) {
            *status = STATUS_INVALID_PARAMETER;
        } else if (s->adapter_opens && qatomic_read(&s->driver_package_enabled) &&
                   !ASB_GPUPV_GET_CLASS(s)->global &&
                   (!g_ascii_strcasecmp(path, "Classes") ||
                    !g_ascii_strcasecmp(path, "MediaFoundation\\Transforms"))) {
            *status = 0; /* No class registrations or media transforms. */
        }
        stl_le_p(response + 4, *status);
        trace_asb_gpupv_registry_keys(path, *status);
        return 8; /* Empty entry list and initialized status, including errors. */
    }
    if (*command == DXG_DDI_QUERY_ADAPTER_INFO) {
        uint32_t query, input_size, output_size;

        if (req->msglen - *offset < 40) {
            *status = STATUS_INVALID_PARAMETER;
            return 0;
        }
        query = ldl_le_p(data + *offset + 24);
        input_size = ldl_le_p(data + *offset + 28);
        output_size = ldl_le_p(data + *offset + 32);
        if (!s->adapter_opens || !qatomic_read(&s->driver_package_enabled) || ASB_GPUPV_GET_CLASS(s)->global) {
            trace_asb_gpupv_ddi(query, input_size, output_size, *status);
            return 0;
        }
        if (input_size > req->msglen - *offset - 40 || output_size > ASB_RESPONSE_MAX) {
            *status = STATUS_INVALID_PARAMETER;
            return 0;
        }
        /* This command returns raw output bytes, without an NTSTATUS prefix.
         * Describe the single render-only virtual endpoint. Memory management,
         * preemption, display, overlays and submission remain unadvertised.
         * The UMD separately negotiates its experimental native D3D12 ABI. */
        if (query == 1 && !input_size && output_size == 584) {
            stq_le_p(response, UINT64_MAX);   /* HighestAcceptableAddress. */
            stl_le_p(response + 64, 1);       /* SchedulingCaps.MultiEngineAware. */
            stl_le_p(response + 76, 1);       /* NbAsymetricProcessingNodes. */
            stl_le_p(response + 336, ASB_DXGK_WDDM_VERSION);
            response[536] = 1;                /* SupportNonVGA. */
            stl_le_p(response + 576, 4);      /* MiscCaps.VirtualGpuOnly. */
            *status = 0;
        } else if (query == 15 && input_size == 4 &&
                   (output_size == 24 || output_size == 32) &&
                   ldl_le_p(data + *offset + 36) == 0) {
            /* DXGK_PHYSICALADAPTERCAPS for logical physical adapter zero. */
            stw_le_p(response, 1); /* NumExecutionNodes; paging node zero. */
            *status = 0;
        }
        trace_asb_gpupv_ddi(query, input_size, output_size, *status);
        if (!*status) {
            return output_size;
        }
        /* There is no status field in this reply. A short/empty completion
         * makes the native client reject the output. Never send a four-byte
         * NTSTATUS which could instead be consumed as four bytes of caps. */
        return 0;
    }
    if (*command == DXG_QUERY_STATISTICS) {
        /* Published QUERYSTATISTICS wire ABI: header[24], ARM64
         * D3DKMT_QUERYSTATISTICS[0x328]. Replies are NTSTATUS, padding,
         * then the complete 0x308-byte result union, including on failure. */
        uint32_t type = UINT32_MAX, physical = UINT32_MAX;

        *status = STATUS_INVALID_PARAMETER;
        if (req->msglen - *offset == 24 + 0x328) {
            const uint8_t *args = data + *offset + 24;
            type = ldl_le_p(args);
            physical = type == 11 ? lduw_le_p(args + 0x320) : 0;
            if (!ASB_GPUPV_GET_CLASS(s)->global && s->adapter_opens && qatomic_read(&s->driver_package_enabled) &&
                req->need_comp && s->host) {
                *status = STATUS_NOT_SUPPORTED;
                if ((type == 0 || type == 11) && !physical) {
                    /* One virtual execution node, no VidMm-managed segments
                     * or VidPn sources. Metal allocations and their shared
                     * aperture are backend-owned, not a declared VidMm
                     * segment. This endpoint does not submit WDDM DMA or
                     * paging packets, so those counters are zero. Native
                     * GPU usage/timing queries remain unsupported. */
                    stl_le_p(response + 8 + 4, 1); /* NodeCount. */
                    *status = 0;
                } else if ((type == 0 || type == 11) && physical) {
                    *status = STATUS_INVALID_PARAMETER;
                }
            }
        }
        stl_le_p(response, *status);
        trace_asb_gpupv_statistics(type, physical, *status);
        return 8 + 0x308;
    }
    if (*command == DXG_GET_NODE_METADATA) {
        uint32_t node = UINT32_MAX;
        if (req->msglen - *offset < 28) {
            *status = STATUS_INVALID_PARAMETER;
        } else {
            node = ldl_le_p(data + *offset + 24);
            if (s->adapter_opens && qatomic_read(&s->driver_package_enabled) && !ASB_GPUPV_GET_CLASS(s)->global &&
                node == 0) {
                gpu_node_metadata(response);
                *status = 0;
            } else if (node != 0) {
                *status = STATUS_INVALID_PARAMETER;
            }
        }
        stl_le_p(response + 76, *status);
        trace_asb_gpupv_node(node, *status);
        return 80; /* 74-byte DXGK_NODEMETADATA, two pad bytes, NTSTATUS. */
    }
    if (*command == DXG_GET_DRIVER_STORE_FILE) {
        /* Windows cleanup uses the close/reset flag with no output arguments.
         * This package is pre-staged; streaming file transfers are unsupported. */
        *status = STATUS_NOT_SUPPORTED;
        if (req->msglen - *offset < 25) {
            *status = STATUS_INVALID_PARAMETER;
        } else if (((const uint8_t *)req->msg)[*offset + 24] == 1) {
            *status = 0;
        }
        stl_le_p(response + 16, *status);
        return 584; /* GETDRIVERSTOREFILE_RETURN; status is at offset 16. */
    }
    if (*command == DXG_GET_NEXT_HARDLINK) {
        /* Our self-contained UMD package has no links to populate in System32. */
        *status = qatomic_read(&s->driver_package_enabled) ? STATUS_NO_MORE_FILES : STATUS_NOT_SUPPORTED;
        stl_le_p(response, *status);
        return 1056;
    }
status_only:
    stl_le_p(response, *status);
    return 4;
}

static gboolean gpu_remove_process_device(gpointer key, gpointer value, gpointer owner)
{
    AsbGpuDevice *device = value;
    if (device->process != GPOINTER_TO_UINT(owner)) {
        return false;
    }
    trace_asb_gpupv_device_destroy(device->handle);
    return true;
}

static gboolean gpu_remove_context(gpointer key, gpointer value, gpointer owner)
{
    AsbGpuContext *context = value;
    if (context->device != GPOINTER_TO_UINT(owner)) {
        return false;
    }
    trace_asb_gpupv_context_destroy(context->handle);
    return true;
}

static gboolean gpu_remove_process_context(gpointer key, gpointer value, gpointer owner)
{
    AsbGpuContext *context = value;
    if (context->process != GPOINTER_TO_UINT(owner)) {
        return false;
    }
    trace_asb_gpupv_context_destroy(context->handle);
    return true;
}

static void gpu_notify(VMBusChannel *chan)
{
    AsbGpuPv *s = ASB_GPUPV(vmbus_channel_device(chan));
    assert(in_aio_context_home_thread(s->host->ctx));
    if (qatomic_read(&s->host->stopping)) {
        return;
    }
    bool global = ASB_GPUPV_GET_CLASS(s)->global;
    unsigned processed = 0;
    VMBusChanReq *req;

    gpu_flush_cpu_waits(s->host);
    gpu_flush_cpu_responses(s->host);
    gpu_flush_presents(s->host);
    gpu_control_flush(s->host);
    if (vmbus_channel_recv_start(chan)) {
        return;
    }
    while (processed < 64 && (req = vmbus_channel_recv_peek(chan, sizeof(*req)))) {
        if (global && req->pkt_type == VMBUS_PACKET_COMP &&
            gpu_ack_cpu_event(s->host, req)) {
            vmbus_free_req(req);
            vmbus_channel_recv_pop(chan);
            processed++;
            continue;
        }
        int control = gpu_control_escape(s, req);
        if (!control)
            control = gpu_control_memory_query(s, req);
        if (!control)
            control = gpu_control_clock_query(s, req);
        if (!control)
            control = gpu_control_surface(s, req);
        if (control < 0) {
            vmbus_free_req(req);
            break; /* Completion-ring pressure leaves the peek unconsumed. */
        }
        if (control || gpu_control_gpu_wait(s, req)) {
            vmbus_channel_recv_pop(chan);
            processed++;
            continue;
        }
        uint8_t response[ASB_RESPONSE_MAX];
        uint32_t command, offset, status;
        VMBusGpadl *pending_page;
        AsbGpuSystemPreparation pending_system;
        AsbGpuFence *pending_fence;
        AsbGpuProcess *pending_process;
        AsbGpuDevice *pending_device;
        AsbGpuContext *pending_context;
        AsbGpuPagingQueue *pending_paging_queue;
        AsbGpuCpuWait *pending_wait;
        AsbGpuDeferredSignal *pending_signal;
        AsbGpuAllocation *pending_allocation;
        AsbGpuPendingShare *pending_share;
        AsbGpuPresent *pending_present;
        unsigned length = gpu_response(
            s, req, response, &command, &offset, &status, &pending_page, &pending_system, &pending_fence,
            &pending_process, &pending_device, &pending_context, &pending_paging_queue,
            &pending_wait, &pending_signal, &pending_allocation, &pending_share, &pending_present);
        if (!global && (command == DXG_OPEN_ADAPTER || command == DXG_INTERNAL_ADAPTER_INFO ||
                        command == DXG_QUERY_ADAPTER_INFO)) {
            const uint8_t *data = req->msg;
            uint32_t query = command == DXG_QUERY_ADAPTER_INFO && req->msglen >= offset + 28
                             ? ldl_le_p(data + offset + 24) : UINT32_MAX;
            trace_asb_gpupv_adapter_route(gpu_adapter_index(s), gpu_adapter_luid(s),
                                        offset == 16 ? ldq_le_p(data + 8) : 0,
                                        command, query, status);
        }
        bool first = false;
        if (command < 1024) {
            uint64_t mask = UINT64_C(1) << (command % 64);
            first = !(s->traced_commands[command / 64] & mask);
            s->traced_commands[command / 64] |= mask;
        }
        bool log = s->traced++ < 128 || first || status || command == DXG_CREATE_DEVICE ||
                   command == DXG_CREATE_CONTEXT || command == DXG_CREATE_SYNC_OBJECT ||
                   command == 1002 || command == 1004 || command == 1005 || command == 1006 ||
                   command == 33 || command == 61 || command == 27 || command == 34 ||
                   command == 35 || command == 37 || command == 42 ||
                   command == DXG_SIGNAL_SYNC_OBJECT || command == DXG_WAIT_SYNC_OBJECT_CPU ||
                   command == DXG_WAIT_SYNC_OBJECT_GPU ||
                   command == DXG_GET_STANDARD_ALLOCATION_DATA || command == 4 || command == 5 ||
                   command == 11 || command == 12 || command == 23 || command == 24 ||
                   command == 32 || command == 45 || command == DXG_CREATE_PAGING_QUEUE ||
                   command == DXG_DESTROY_PAGING_QUEUE;
        if (log) {
            trace_asb_gpupv_packet(global, req->pkt_type, req->msglen, req->transaction_id,
                                   req->need_comp, command, offset);
            if (trace_event_get_state(TRACE_ASB_GPUPV_PAYLOAD)) {
                char hex[1025];
                unsigned bytes = MIN(req->msglen, command == 4 ? 512 : 96);
                for (unsigned i = 0; i < bytes; i++) {
                    snprintf(hex + i * 2, 3, "%02x", ((uint8_t *)req->msg)[i]);
                }
                hex[bytes * 2] = 0;
                trace_asb_gpupv_payload(global, bytes, hex);
            }
        }
        if (!s->linux_guest && !status && req->need_comp && length == sizeof(uint32_t) &&
            ((command == DXG_WAIT_SYNC_OBJECT_CPU && pending_wait) ||
             (command == DXG_SIGNAL_SYNC_OBJECT && !pending_signal &&
              !ldl_le_p((uint8_t *)req->msg + offset + 32))) &&
            gpu_defer_cpu_response(s->host, req, command, pending_wait)) {
            vmbus_channel_recv_pop(chan);
            processed++;
            gpu_flush_cpu_waits(s->host);
            continue;
        }
        if (!status && command == DXG_SIGNAL_SYNC_OBJECT && !pending_signal) {
            gpu_flush_cpu_waits(s->host);
        }
        if (req->need_comp) {
            int result = vmbus_channel_reserve(chan, 0, length);
            if (!result) {
                result = vmbus_channel_send_completion(req, response, length);
            }
            if (log) {
                trace_asb_gpupv_response(global, command, status, length, result);
            }
            if (result < 0) {
                gpu_system_preparation_clear(&pending_system, pending_page);
                vmbus_put_gpadl(pending_page);
                gpu_fence_free(pending_fence);
                gpu_process_free(pending_process);
                g_free(pending_device);
                g_free(pending_context);
                g_free(pending_paging_queue);
                g_free(pending_wait);
                gpu_deferred_free(pending_signal);
                gpu_surface_pending_abort(pending_allocation);
                gpu_pending_share_free(pending_share);
                gpu_present_free(pending_present);
                vmbus_free_req(req);
                break; /* Retain the request for send-ring backpressure. */
            }
        }
        /* Commit only after the completion was written. A retained request
         * must not open another handle when send-ring backpressure clears. */
        if (!status) {
            if (pending_signal) {
                gpu_deferred_accept(pending_signal->control, pending_signal);
                pending_signal = NULL;
            }
            if (command == 34 && pending_present) {
                gpu_present_commit(s->host, pending_present);
                pending_present = NULL;
            } else if (command == 1004 && pending_share && pending_share->surface) {
                g_hash_table_insert(s->host->nt_surface_shares,
                                    GUINT_TO_POINTER(pending_share->handle),
                                    pending_share->surface);
                trace_asb_gpupv_allocation_share(
                    pending_share->handle,
                    le64_to_cpu(pending_share->surface->surface.resource_key),
                    pending_share->surface->slot);
                pending_share->surface = NULL;
                gpu_pending_share_free(pending_share);
                pending_share = NULL;
                s->host->next_nt_surface_handle++;
            } else if (command == 1004 && pending_share) {
                g_hash_table_insert(s->host->nt_fence_shares,
                                    GUINT_TO_POINTER(pending_share->handle),
                                    pending_share->backing);
                trace_asb_gpupv_fence_share(pending_share->handle,
                                            pending_share->backing->shared_handle,
                                            pending_share->backing->page);
                pending_share->backing = NULL;
                gpu_pending_share_free(pending_share);
                pending_share = NULL;
                s->host->next_nt_fence_handle++;
            } else if (command == 1005) {
                uint32_t handle = ldl_le_p((uint8_t *)req->msg + offset + 24);
                g_hash_table_remove(s->host->nt_fence_shares, GUINT_TO_POINTER(handle));
                g_hash_table_remove(s->host->nt_surface_shares, GUINT_TO_POINTER(handle));
            } else if ((command == 4 || command == 32) && pending_allocation) {
                gpu_surface_commit(s->host, pending_allocation);
                pending_allocation = NULL;
            } else if (command == 45 && pending_page) {
                const uint8_t *data = (uint8_t *)req->msg + offset;
                AsbGpuAllocation *a = gpu_surface_lookup(
                    s->host, ldl_le_p(data + 8), ldl_le_p(data + 24), 0, ldl_le_p(data + 28));
                a->gpadl = ldl_le_p(data + 32);
                if (pending_system.ranges) {
                    AsbGpuControl *c = gpu_adapter_control(s);
                    AsbGpuSurfaceBacking *backing = a->backing;
                    AsbGpuControlMessage prepare = {
                        .magic = cpu_to_le64(ASB_GPU_CONTROL_MAGIC),
                        .version = cpu_to_le32(ASB_GPU_CONTROL_VERSION),
                        .type = cpu_to_le32(ASB_GPU_CONTROL_PREPARE_SYSTEM_HEAP),
                        .epoch = cpu_to_le64(c->epoch),
                        .client = cpu_to_le64(backing->slot + 1),
                        .sequence = backing->surface.resource_key,
                        .status = cpu_to_le32(backing->owner_process),
                        .object = backing->surface.bytes,
                        .value = cpu_to_le64(g_bytes_get_size(pending_system.ranges) /
                                             sizeof(AsbGpuSystemMemoryRange)),
                    };
                    if (gpu_control_send_payload(c, &prepare, pending_system.ranges, pending_system.fd)) {
                        backing->system_gpadl = pending_page;
                        backing->system_gpadl_id = a->gpadl;
                        pending_system.ranges = NULL;
                        pending_system.fd = -1;
                    }
                }
                trace_asb_gpupv_allocation_gpadl(a->handle, a->gpadl,
                                                 le64_to_cpu(a->backing->surface.bytes));
            } else if (command == 5) {
                gpu_surface_destroy_commit(s->host, (uint8_t *)req->msg + offset);
            } else if (command == DXG_OPEN_ADAPTER) {
                s->adapter_opens++;
            } else if (command == DXG_CHANGE_VIDEO_MEMORY_RESERVATION) {
                const uint8_t *args = (uint8_t *)req->msg + offset;
                AsbGpuProcess *process = g_hash_table_lookup(s->host->processes,
                    GUINT_TO_POINTER(ldl_le_p(args + 8)));
                unsigned adapter = gpu_adapter_index(s), segment = ldl_le_p(args + 36);
                uint64_t reservation = ldq_le_p(args + 40);
                if (process->memory_reservation[adapter][segment] != reservation) {
                    process->memory_reservation[adapter][segment] = reservation;
                    s->host->budget_change_pending = s->host->global_channel != NULL;
                }
            } else if (command == DXG_CLOSE_ADAPTER) {
                s->adapter_opens--;
            } else if (command == DXG_SET_IO_SPACE) {
                /* Retain the handle, not a reference which would keep a
                 * torn-down GPADL in VMBus's table. Actual shared-page access
                 * must acquire a live mapping for that operation. */
                s->shared_page_gpadl = ldl_le_p((uint8_t *)req->msg + offset + 40);
                s->io_space_start = ldq_le_p((uint8_t *)req->msg + offset + 24);
                s->io_space_length = ldq_le_p((uint8_t *)req->msg + offset + 32);
                trace_asb_gpupv_io_space(s->io_space_start, s->io_space_length,
                                         s->shared_page_gpadl);
            } else if ((command == DXG_CREATE_SYNC_OBJECT || command == 1002) && pending_fence) {
                trace_asb_gpupv_fence_create(pending_fence->handle, gpu_fence_value(pending_fence));
                g_hash_table_insert(s->host->fences, GUINT_TO_POINTER(pending_fence->handle),
                                    pending_fence);
                s->host->next_fence_handle++;
                gpu_fence_publish(s->host, pending_fence);
                if (pending_fence->monitored) {
                    s->host->fence_pages[pending_fence->page] = true;
                    trace_asb_gpupv_monitored_create(
                        pending_fence->handle, pending_fence->process, pending_fence->device,
                        ASB_GPUPV_MMIO_BASE + pending_fence->page * ASB_FENCE_PAGE_SIZE,
                        gpu_fence_value(pending_fence));
                }
                pending_fence = NULL;
            } else if ((command == DXG_WAIT_SYNC_OBJECT_CPU || command == DXG_SIGNAL_SYNC_OBJECT) && pending_wait) {
                gpu_register_cpu_wait(s->host, pending_wait);
                pending_wait = NULL;
                if (command == DXG_SIGNAL_SYNC_OBJECT) {
                    gpu_flush_cpu_waits(s->host);
                }
            } else if (command == DXG_DESTROY_SYNC_OBJECT) {
                uint32_t handle = ldl_le_p((uint8_t *)req->msg + offset + 24);
                gpu_dispose_fence(
                    s->host, g_hash_table_lookup(s->host->fences, GUINT_TO_POINTER(handle)));
                g_hash_table_remove(s->host->fences, GUINT_TO_POINTER(handle));
                trace_asb_gpupv_fence_destroy(handle);
            } else if (command == DXG_CREATE_PROCESS && pending_process) {
                gpu_process_publish(s->host, pending_process);
                trace_asb_gpupv_process_create(pending_process->handle, pending_process->process_id,
                                               pending_process->flags);
                g_hash_table_insert(s->host->processes, GUINT_TO_POINTER(pending_process->handle),
                                    pending_process);
                s->host->next_process_handle++;
                pending_process = NULL;
            } else if (command == DXG_DESTROY_PROCESS) {
                uint32_t handle = ldl_le_p((uint8_t *)req->msg + offset + 8);
                for (unsigned i = 0; i < 2; i++) {
                    AsbGpuControl *c = s->host->controls[i];
                    if (c) {
                        gpu_deferred_cancel(c, handle, false);
                        gpu_future_cancel_owner(c, handle, 0);
                    }
                }
                gpu_surface_clear(s->host, handle, 0);
                gpu_present_cancel(s->host, handle, 0, 0);
                gpu_cancel_cpu_waits(s->host, handle, 0, 0);
                gpu_clear_paging_queues(s->host, handle, 0);
                gpu_clear_owned_fences(s->host, handle, 0);
                g_hash_table_foreach_remove(s->host->contexts, gpu_remove_process_context,
                                            GUINT_TO_POINTER(handle));
                g_hash_table_foreach_remove(s->host->devices, gpu_remove_process_device,
                                            GUINT_TO_POINTER(handle));
                g_hash_table_remove(s->host->processes, GUINT_TO_POINTER(handle));
                for (unsigned i = 0; i < 2; i++) {
                    AsbGpuControl *c = s->host->controls[i];
                    if (!c || !c->epoch) {
                        continue;
                    }
                    c->process_exit_pending = true;
                }
                trace_asb_gpupv_process_destroy(handle);
            } else if (command == DXG_CREATE_DEVICE && pending_device) {
                trace_asb_gpupv_device_create(pending_device->handle, pending_device->process,
                                              pending_device->cdd_device, pending_device->flags);
                g_hash_table_insert(s->host->devices, GUINT_TO_POINTER(pending_device->handle),
                                    pending_device);
                s->host->next_device_handle++;
                pending_device = NULL;
            } else if (command == DXG_DESTROY_DEVICE) {
                uint32_t handle = ldl_le_p((uint8_t *)req->msg + offset + 24);
                gpu_future_cancel_owner(gpu_adapter_control(s), 0, handle);
                gpu_surface_clear(s->host, 0, handle);
                gpu_present_cancel(s->host, 0, handle, 0);
                gpu_clear_paging_queues(s->host, 0, handle);
                gpu_clear_owned_fences(s->host, 0, handle);
                g_hash_table_foreach_remove(s->host->contexts, gpu_remove_context,
                                            GUINT_TO_POINTER(handle));
                g_hash_table_remove(s->host->devices, GUINT_TO_POINTER(handle));
                gpu_rpc_retire_stale_clients(gpu_adapter_control(s));
                trace_asb_gpupv_device_destroy(handle);
            } else if (command == DXG_CREATE_CONTEXT && pending_context) {
                trace_asb_gpupv_context_create(pending_context->handle, pending_context->device,
                                               pending_context->client_hint,
                                               pending_context->flags);
                g_hash_table_insert(s->host->contexts, GUINT_TO_POINTER(pending_context->handle),
                                    pending_context);
                s->host->next_context_handle++;
                pending_context = NULL;
            } else if (command == DXG_DESTROY_CONTEXT) {
                uint32_t handle = ldl_le_p((uint8_t *)req->msg + offset + 24);
                gpu_future_detach_context(gpu_adapter_control(s), handle);
                gpu_present_cancel(s->host, 0, 0, handle);
                g_hash_table_remove(s->host->contexts, GUINT_TO_POINTER(handle));
                trace_asb_gpupv_context_destroy(handle);
            } else if (command == DXG_CREATE_PAGING_QUEUE && pending_paging_queue &&
                       pending_fence) {
                AsbGpuPagingQueue *queue = pending_paging_queue;
                s->host->fence_pages[queue->page] = true;
                g_hash_table_insert(s->host->paging_queues, GUINT_TO_POINTER(queue->handle), queue);
                g_hash_table_insert(s->host->fences, GUINT_TO_POINTER(pending_fence->handle),
                                    pending_fence);
                s->host->next_paging_queue_handle++;
                s->host->next_fence_handle++;
                trace_asb_gpupv_paging_create(queue->handle, queue->device, queue->sync_object,
                                              ASB_GPUPV_MMIO_BASE +
                                                  queue->page * ASB_FENCE_PAGE_SIZE);
                pending_paging_queue = NULL;
                pending_fence = NULL;
            } else if (command == DXG_DESTROY_PAGING_QUEUE) {
                uint32_t handle = ldl_le_p((uint8_t *)req->msg + offset + 24);
                AsbGpuPagingQueue *queue =
                    g_hash_table_lookup(s->host->paging_queues, GUINT_TO_POINTER(handle));
                gpu_dispose_paging_queue(s->host, queue);
                g_hash_table_remove(s->host->paging_queues, GUINT_TO_POINTER(handle));
            }
        }
        gpu_system_preparation_clear(&pending_system, pending_page);
        vmbus_put_gpadl(pending_page);
        gpu_fence_free(pending_fence);
        gpu_process_free(pending_process);
        g_free(pending_device);
        g_free(pending_context);
        g_free(pending_paging_queue);
        g_free(pending_wait);
        gpu_deferred_free(pending_signal);
        gpu_surface_pending_abort(pending_allocation);
        gpu_pending_share_free(pending_share);
        gpu_present_free(pending_present);
        vmbus_free_req(req);
        vmbus_channel_recv_pop(chan);
        processed++;
    }
    vmbus_channel_recv_done(chan);
    gpu_control_flush(s->host);
    gpu_flush_cpu_waits(s->host);
    gpu_flush_cpu_responses(s->host);
    gpu_flush_presents(s->host);
    if (processed == 64) {
        vmbus_channel_notify_host(chan);
    }
}

static int gpu_open(VMBusChannel *chan)
{
    AsbGpuPv *s = ASB_GPUPV(vmbus_channel_device(chan));
    assert(in_aio_context_home_thread(s->host->ctx));
    if (qatomic_read(&s->host->stopping)) {
        return -ENODEV;
    }
    if (ASB_GPUPV_GET_CLASS(s)->global) {
        s->host->global_channel = chan;
    }
    trace_asb_gpupv_channel(ASB_GPUPV_GET_CLASS(s)->global, true);
    return 0;
}

static void gpu_clear_devices(AsbGpuPv *s)
{
    if (!ASB_GPUPV_GET_CLASS(s)->global) {
        GHashTableIter iter;
        gpointer opaque;
        unsigned adapter = gpu_adapter_index(s);
        g_hash_table_iter_init(&iter, s->host->processes);
        while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
            AsbGpuProcess *process = opaque;
            if (process->memory_reservation[adapter][0] || process->memory_reservation[adapter][1]) {
                memset(process->memory_reservation[adapter], 0, sizeof(process->memory_reservation[adapter]));
                s->host->budget_change_pending = s->host->global_channel != NULL;
            }
        }
    }
    if (!ASB_GPUPV_GET_CLASS(s)->global && s->host->controls[1]) {
        GHashTableIter iter;
        gpointer opaque;
        unsigned adapter = gpu_adapter_index(s);
        AsbGpuControl *c = s->host->controls[adapter];
        g_hash_table_iter_init(&iter, s->host->devices);
        while (g_hash_table_iter_next(&iter, NULL, &opaque)) {
            AsbGpuDevice *d = opaque;
            if (d->adapter != adapter) {
                continue;
            }
            gpu_future_cancel_owner(c, 0, d->handle);
            gpu_surface_clear(s->host, 0, d->handle);
            gpu_present_cancel(s->host, 0, d->handle, 0);
            gpu_cancel_cpu_waits(s->host, 0, d->handle, 0);
            gpu_clear_paging_queues(s->host, 0, d->handle);
            gpu_clear_owned_fences(s->host, 0, d->handle);
            g_hash_table_foreach_remove(s->host->contexts, gpu_remove_context,
                                        GUINT_TO_POINTER(d->handle));
            g_hash_table_iter_remove(&iter);
        }
        gpu_rpc_retire_stale_clients(c);
        return;
    }
    for (unsigned i = 0; i < 2; i++) {
        gpu_future_cancel_owner(s->host->controls[i], 0, 0);
    }
    gpu_surface_clear(s->host, 0, 0);
    gpu_present_clear(s->host);
    g_hash_table_remove_all(s->host->nt_surface_shares);
    gpu_cancel_cpu_waits(s->host, 0, 0, 0);
    gpu_clear_paging_queues(s->host, 0, 0);
    gpu_clear_owned_fences(s->host, 0, 0);
    g_hash_table_remove_all(s->host->nt_fence_shares);
    if (s->host && g_hash_table_size(s->host->contexts)) {
        trace_asb_gpupv_context_clear(g_hash_table_size(s->host->contexts));
        g_hash_table_remove_all(s->host->contexts);
    }
    if (s->host && g_hash_table_size(s->host->devices)) {
        trace_asb_gpupv_device_clear(g_hash_table_size(s->host->devices));
        g_hash_table_remove_all(s->host->devices);
    }
    for (unsigned i = 0; i < 2; i++) {
        gpu_rpc_retire_stale_clients(s->host->controls[i]);
    }
}

static void gpu_clear_fences(AsbGpuPv *s)
{
    if (s->host && (ASB_GPUPV_GET_CLASS(s)->global || !s->host->controls[1]) && g_hash_table_size(s->host->fences)) {
        trace_asb_gpupv_fence_clear(g_hash_table_size(s->host->fences));
        g_hash_table_remove_all(s->host->fences);
    }
}

static void gpu_clear_processes(AsbGpuPv *s)
{
    if (s->host && ASB_GPUPV_GET_CLASS(s)->global && g_hash_table_size(s->host->processes)) {
        trace_asb_gpupv_process_clear(g_hash_table_size(s->host->processes));
        g_hash_table_remove_all(s->host->processes);
    }
}

static void gpu_close(VMBusChannel *chan)
{
    AsbGpuPv *s = ASB_GPUPV(vmbus_channel_device(chan));
    assert(in_aio_context_home_thread(s->host->ctx));
    gpu_control_cancel_channel(s->host, chan);
    gpu_cancel_cpu_responses(s->host, chan, ASB_GPUPV_GET_CLASS(s)->global);
    if (ASB_GPUPV_GET_CLASS(s)->global) {
        s->host->global_channel = NULL;
        s->host->budget_change_pending = false;
    }
    s->adapter_opens = 0;
    memset(&s->display_mode, 0, sizeof(s->display_mode));
    s->shared_page_gpadl = 0;
    s->io_space_start = s->io_space_length = 0;
    gpu_clear_devices(s);
    gpu_clear_fences(s);
    gpu_clear_processes(s);
    trace_asb_gpupv_channel(ASB_GPUPV_GET_CLASS(s)->global, false);
}

static void gpu_reset(VMBusDevice *dev)
{
    AsbGpuPv *s = ASB_GPUPV(dev);
    assert(in_aio_context_home_thread(s->host->ctx));
    gpu_cancel_cpu_responses(s->host, vmbus_device_channel(dev, 0),
                             ASB_GPUPV_GET_CLASS(s)->global);
    if (ASB_GPUPV_GET_CLASS(s)->global) {
        s->host->global_channel = NULL;
        s->host->budget_change_pending = false;
    }
    s->traced = 0;
    s->adapter_opens = 0;
    s->shared_page_gpadl = 0;
    s->io_space_start = s->io_space_length = 0;
    /* x-driver-package is host policy, not guest channel state. Preserve it
     * across PnP resets so adapter discovery sees the configured package.
     * New device instances still default to the zero-initialized false value. */
    gpu_clear_devices(s);
    gpu_clear_fences(s);
    gpu_clear_processes(s);
}

typedef struct AsbGpuPe {
    const uint8_t *data;
    size_t bytes;
    const uint8_t *sections;
    uint16_t section_count;
    uint32_t header_bytes;
    uint32_t image_bytes;
} AsbGpuPe;

static bool gpu_pe_range(const AsbGpuPe *pe, uint64_t offset, uint64_t bytes)
{
    return offset <= pe->bytes && bytes <= pe->bytes - offset;
}

static const uint8_t *gpu_pe_rva(const AsbGpuPe *pe, uint32_t rva, uint32_t bytes)
{
    const uint8_t *result = NULL;

    if (rva >= pe->image_bytes || bytes > pe->image_bytes - rva) {
        return NULL;
    }
    if (rva < pe->header_bytes && bytes <= pe->header_bytes - rva &&
        gpu_pe_range(pe, rva, bytes)) {
        result = pe->data + rva;
    }
    for (unsigned i = 0; i < pe->section_count; i++) {
        const uint8_t *section = pe->sections + i * 40;
        uint32_t address = ldl_le_p(section + 12);
        uint32_t raw_bytes = ldl_le_p(section + 16);
        uint32_t raw_offset = ldl_le_p(section + 20);

        if (rva >= address && rva - address < raw_bytes &&
            bytes <= raw_bytes - (rva - address)) {
            uint64_t offset = (uint64_t)raw_offset + rva - address;
            if (result || !gpu_pe_range(pe, offset, bytes)) {
                return NULL;
            }
            result = pe->data + offset;
        }
    }
    return result;
}

static bool gpu_pe_resource(const uint8_t *resource, uint32_t bytes, uint32_t directory,
                            int32_t id, uint32_t *entry)
{
    if (directory > bytes || bytes - directory < 16) {
        return false;
    }
    uint32_t count = (uint32_t)lduw_le_p(resource + directory + 12) +
                     lduw_le_p(resource + directory + 14);
    if (count > (bytes - directory - 16) / 8) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *item = resource + directory + 16 + i * 8;
        uint32_t name = ldl_le_p(item);
        if (!(name & UINT32_C(0x80000000)) && (id < 0 || name == (uint32_t)id)) {
            *entry = ldl_le_p(item + 4);
            return true;
        }
    }
    return false;
}

static bool gpu_pe_export(const AsbGpuPe *pe, uint32_t rva, uint32_t bytes,
                          const char *name)
{
    if (!rva || bytes < 40) {
        return false;
    }
    const uint8_t *exports = gpu_pe_rva(pe, rva, bytes);
    if (!exports) {
        return false;
    }
    uint32_t function_count = ldl_le_p(exports + 20);
    uint32_t name_count = ldl_le_p(exports + 24);
    if (!function_count || !name_count || function_count > pe->image_bytes / 4 ||
        name_count > pe->image_bytes / 4) {
        return false;
    }
    const uint8_t *functions = gpu_pe_rva(pe, ldl_le_p(exports + 28), function_count * 4);
    const uint8_t *names = gpu_pe_rva(pe, ldl_le_p(exports + 32), name_count * 4);
    const uint8_t *ordinals = gpu_pe_rva(pe, ldl_le_p(exports + 36), name_count * 2);
    if (!functions || !names || !ordinals) {
        return false;
    }
    size_t length = strlen(name) + 1;
    for (uint32_t i = 0; i < name_count; i++) {
        const uint8_t *candidate = gpu_pe_rva(pe, ldl_le_p(names + i * 4), length);
        if (candidate && !memcmp(candidate, name, length)) {
            uint16_t ordinal = lduw_le_p(ordinals + i * 2);
            if (ordinal >= function_count) {
                return false;
            }
            uint32_t function = ldl_le_p(functions + ordinal * 4);
            return function && gpu_pe_rva(pe, function, 1) != NULL;
        }
    }
    return false;
}

static bool gpu_pe_version(const AsbGpuPe *input, uint64_t *version, bool *d3d11)
{
    AsbGpuPe pe = *input;
    if (!gpu_pe_range(&pe, 0, 64) || lduw_le_p(pe.data) != 0x5a4d) {
        return false;
    }
    uint32_t nt = ldl_le_p(pe.data + 60);
    if (nt < 64 || !gpu_pe_range(&pe, nt, 24) || ldl_le_p(pe.data + nt) != 0x4550 ||
        !(lduw_le_p(pe.data + nt + 22) & 0x2000)) {
        return false;
    }
    uint16_t optional_bytes = lduw_le_p(pe.data + nt + 20);
    uint64_t optional_offset = (uint64_t)nt + 24;
    if (!gpu_pe_range(&pe, optional_offset, optional_bytes) || optional_bytes < 64) {
        return false;
    }
    const uint8_t *optional = pe.data + optional_offset;
    uint16_t magic = lduw_le_p(optional);
    unsigned directories = magic == 0x10b ? 96 : magic == 0x20b ? 112 : 0;
    if (!directories || optional_bytes < directories + 24 ||
        ldl_le_p(optional + directories - 4) < 3 ||
        ldl_le_p(optional + directories - 4) > (optional_bytes - directories) / 8) {
        return false;
    }
    pe.section_count = lduw_le_p(pe.data + nt + 6);
    pe.header_bytes = ldl_le_p(optional + 60);
    pe.image_bytes = ldl_le_p(optional + 56);
    uint64_t section_offset = optional_offset + optional_bytes;
    uint64_t section_bytes = (uint64_t)pe.section_count * 40;
    if (!pe.section_count || !gpu_pe_range(&pe, section_offset, section_bytes) ||
        pe.header_bytes > pe.bytes || pe.header_bytes > pe.image_bytes ||
        section_offset + section_bytes > pe.header_bytes) {
        return false;
    }
    pe.sections = pe.data + section_offset;
    for (unsigned i = 0; i < pe.section_count; i++) {
        const uint8_t *section = pe.sections + i * 40;
        uint32_t virtual_bytes = ldl_le_p(section + 8);
        uint32_t address = ldl_le_p(section + 12);
        uint32_t raw_bytes = ldl_le_p(section + 16);
        uint32_t raw_offset = ldl_le_p(section + 20);
        if ((uint64_t)address + MAX(virtual_bytes, raw_bytes) > pe.image_bytes ||
            (raw_bytes && (raw_offset < pe.header_bytes ||
                           !gpu_pe_range(&pe, raw_offset, raw_bytes)))) {
            return false;
        }
    }
    uint32_t resource_rva = ldl_le_p(optional + directories + 16);
    uint32_t resource_bytes = ldl_le_p(optional + directories + 20);
    const uint8_t *resource = gpu_pe_rva(&pe, resource_rva, resource_bytes);
    uint32_t entry;
    if (!resource_rva || !resource_bytes || !resource ||
        !gpu_pe_resource(resource, resource_bytes, 0, 16, &entry) || !(entry >> 31) ||
        !gpu_pe_resource(resource, resource_bytes, entry & UINT32_C(0x7fffffff), 1, &entry) ||
        !(entry >> 31) ||
        !gpu_pe_resource(resource, resource_bytes, entry & UINT32_C(0x7fffffff), -1, &entry) ||
        (entry >> 31) || entry > resource_bytes || resource_bytes - entry < 16) {
        return false;
    }
    uint32_t value_bytes = ldl_le_p(resource + entry + 4);
    const uint8_t *value = gpu_pe_rva(&pe, ldl_le_p(resource + entry), value_bytes);
    static const char key[] = "VS_VERSION_INFO";
    unsigned fixed_offset = (6 + sizeof(key) * 2 + 3) & ~3U;
    if (!value || value_bytes < fixed_offset + 52 ||
        lduw_le_p(value) < fixed_offset + 52 || lduw_le_p(value) > value_bytes ||
        lduw_le_p(value + 2) != 52 || lduw_le_p(value + 4) != 0) {
        return false;
    }
    for (unsigned i = 0; i < sizeof(key); i++) {
        if (lduw_le_p(value + 6 + i * 2) != key[i]) {
            return false;
        }
    }
    const uint8_t *fixed = value + fixed_offset;
    if (ldl_le_p(fixed) != UINT32_C(0xfeef04bd) || ldl_le_p(fixed + 4) != 0x10000) {
        return false;
    }
    *version = ((uint64_t)ldl_le_p(fixed + 8) << 32) | ldl_le_p(fixed + 12);
    *d3d11 = gpu_pe_export(&pe, ldl_le_p(optional + directories),
                          ldl_le_p(optional + directories + 4), "OpenAdapter10_2");
    return true;
}

static bool gpu_umd_version(AsbGpuPv *s, Error **errp)
{
    g_autoptr(GError) error = NULL;
    GMappedFile *file = g_mapped_file_new(s->umd_path, false, &error);
    if (!file) {
        error_setg(errp, "Cannot read GPU-PV UMD metadata from '%s': %s", s->umd_path,
                   error->message);
        return false;
    }
    AsbGpuPe pe = {
        .data = (const uint8_t *)g_mapped_file_get_contents(file),
        .bytes = g_mapped_file_get_length(file),
    };
    bool valid = gpu_pe_version(&pe, &s->umd_version, &s->umd_d3d11);
    g_mapped_file_unref(file);
    if (!valid) {
        error_setg(errp, "GPU-PV UMD '%s' has no valid PE VERSIONINFO resource", s->umd_path);
        return false;
    }
    s->umd_version_valid = true;
    return true;
}

static bool gpu_surface_open_backing(AsbGpuPv *s, Error **errp)
{
    AsbGpuHost *host = s->host;
    uint64_t size = s->surface_bytes + ASB_GPU_BUDGET_PAGE_SIZE;
    int prepared = qemu_create(s->surface_path, O_RDWR | O_NOFOLLOW | O_NONBLOCK,
                               0644, errp);
    if (prepared < 0) {
        return false;
    }
    struct stat before, mapped;
    if (fstat(prepared, &before) < 0) {
        error_setg_errno(errp, errno, "Cannot inspect GPU surface backing");
        qemu_close(prepared);
        return false;
    }
    if (!S_ISREG(before.st_mode)) {
        error_setg(errp, "GPU surface backing must be a regular file");
        qemu_close(prepared);
        return false;
    }
    if (before.st_size != size && ftruncate(prepared, size) < 0) {
        error_setg_errno(errp, errno, "Cannot size GPU surface backing");
        qemu_close(prepared);
        return false;
    }
    if (!memory_region_init_ram_from_file(&s->surface_memory, OBJECT(s),
                                          "asb-gpupv-primary-surfaces", s->surface_bytes, 65536,
                                          RAM_SHARED | RAM_NAMED_FILE, s->surface_path, 0, errp)) {
        qemu_close(prepared);
        return false;
    }
    int fd = memory_region_get_fd(&s->surface_memory);
    bool matched = fd >= 0 && fstat(fd, &mapped) == 0 && mapped.st_size == size &&
                   before.st_dev == mapped.st_dev && before.st_ino == mapped.st_ino;
    qemu_close(prepared);
    if (!matched) {
        error_setg(errp, "GPU surface backing changed while mapping it");
        object_unparent(OBJECT(&s->surface_memory));
        return false;
    }
    AsbGpuBudgetPage *page = mmap(NULL, ASB_GPU_BUDGET_PAGE_SIZE,
                                  PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                  s->surface_bytes);
    if (page == MAP_FAILED) {
        error_setg_errno(errp, errno, "Cannot map GPU memory budget backing");
        object_unparent(OBJECT(&s->surface_memory));
        return false;
    }
    *page = (AsbGpuBudgetPage){
        .magic = ASB_GPU_BUDGET_MAGIC,
        .epoch = host->surface_epoch,
        .capacity = s->dedicated_bytes ? s->dedicated_bytes : s->surface_bytes - host->surface_data_offset,
    };
    host->budget = g_new(AsbGpuBudget, 1);
    *host->budget = (AsbGpuBudget){ .page = page, .refs = 1 };
    return true;
}

static void gpu_realize(VMBusDevice *dev, Error **errp)
{
    AsbGpuPv *s = ASB_GPUPV(dev);
    dev->channel_flags = VMBUS_CHANNEL_ENUMERATE_DEVICE_INTERFACE;
    if (!s->linux_guest) {
        dev->channel_flags |= VMBUS_CHANNEL_SERVER_SUPPORTS_GPADLS;
    }
    if (ASB_GPUPV_GET_CLASS(s)->global) {
        s->host->linux_handle_layout = s->linux_guest;
    }
    s->umd_version_valid = false;
    s->umd_d3d11 = false;
    if (s->umd_path) {
        if (ASB_GPUPV_GET_CLASS(s)->global) {
            error_setg(errp, "Configure the GPU-PV UMD file on the per-adapter endpoint");
            return;
        }
        if (!gpu_umd_version(s, errp)) {
            return;
        }
    }
    if (!ASB_GPUPV_GET_CLASS(s)->global || !s->surface_path) {
        return;
    }
    if (!asb_surface_pool_layout(s->surface_slots, &s->host->surface_process_offset,
                                 &s->host->surface_data_offset) ||
        s->surface_bytes < (uint64_t)s->host->surface_data_offset + 65536 ||
        s->surface_bytes % 65536 ||
        s->surface_bytes > ASB_GPUPV_MMIO_SIZE - ASB_FENCE_RAM_SIZE) {
        error_setg(errp, "GPU surface pool must be 64-KiB aligned and fit the GPU aperture");
        return;
    }
    if (s->dedicated_bytes && ((s->dedicated_bytes & 65535) ||
                              s->dedicated_bytes > s->surface_bytes - s->host->surface_data_offset)) {
        error_setg(errp, "Dedicated GPU memory must be 64-KiB aligned and fit the surface pool");
        return;
    }
    s->host->surface_blocks = g_try_new0(bool, s->surface_bytes / 65536);
    if (!s->host->surface_blocks) {
        error_setg(errp, "Cannot allocate GPU surface pool ownership metadata");
        return;
    }
    s->host->surface_bytes = s->surface_bytes;
    s->host->surface_slots = s->surface_slots;
#ifndef CONFIG_DARWIN
    if (!gpu_control_realize(s->host, s->surface_path, 0, errp) ||
        (s->secondary_umd_path && !gpu_control_realize(s->host, s->surface_path, 1, errp))) {
        aio_wait_bh_oneshot(s->host->ctx, gpu_control_unrealize, s->host);
        g_clear_pointer(&s->host->surface_blocks, g_free);
        s->host->surface_bytes = 0;
        return;
    }
#endif
    s->host->surface_epoch = ((uint64_t)g_random_int() << 32) | g_random_int();
    if (!s->host->surface_epoch) {
        s->host->surface_epoch = 1;
    }
    if (!gpu_surface_open_backing(s, errp)) {
        aio_wait_bh_oneshot(s->host->ctx, gpu_control_unrealize, s->host);
        g_clear_pointer(&s->host->surface_blocks, g_free);
        s->host->surface_bytes = 0;
        return;
    }
    memory_region_init_alias(&s->surface_data, OBJECT(s), "asb-gpupv-surface-data",
                             &s->surface_memory, s->host->surface_data_offset,
                             s->surface_bytes - s->host->surface_data_offset);
    memory_region_add_subregion(get_system_memory(),
                                ASB_GPUPV_MMIO_BASE + ASB_FENCE_RAM_SIZE + s->host->surface_data_offset,
                                &s->surface_data);
    s->host->surface_memory = &s->surface_memory;
    s->host->surface_ram = memory_region_get_ram_ptr(&s->surface_memory);
    memset(s->host->surface_ram, 0, s->host->surface_data_offset);
    AsbSurfacePoolHeader *header = (void *)s->host->surface_ram;
    header->epoch = cpu_to_le64(s->host->surface_epoch);
    header->bytes = cpu_to_le64(s->surface_bytes);
    header->version = cpu_to_le32(ASB_STANDARD_SURFACE_VERSION);
    header->slots = cpu_to_le32(s->host->surface_slots);
    header->process_magic = cpu_to_le64(ASB_PROCESS_POOL_MAGIC);
    header->process_offset = cpu_to_le32(s->host->surface_process_offset);
    header->process_slots = cpu_to_le32(ASB_PROCESS_POOL_SLOTS);
    header->features =
        cpu_to_le32(ASB_SURFACE_POOL_FEATURE_BUFFERS | ASB_SURFACE_POOL_FEATURE_ADMISSION |
                    ASB_SURFACE_POOL_FEATURE_NATIVE_LEASES |
                    ASB_SURFACE_POOL_FEATURE_BGRX_PRIMARY | ASB_SURFACE_POOL_FEATURE_RG_SHARED |
                    ASB_SURFACE_POOL_FEATURE_DYNAMIC_MEMORY_BUDGET |
                    ASB_SURFACE_POOL_FEATURE_FP16 |
                    ASB_SURFACE_POOL_FEATURE_RGB10A2 | ASB_SURFACE_POOL_FEATURE_ALPHA8_SHARED |
                    ASB_SURFACE_POOL_FEATURE_BACKING_ACCOUNTING |
                    ASB_SURFACE_POOL_FEATURE_EXACT_RPC_PROCESS |
                    ASB_SURFACE_POOL_FEATURE_CLIENT_EXIT |
                    ASB_SURFACE_POOL_FEATURE_WRITE_COMBINE |
                    ASB_SURFACE_POOL_FEATURE_DEDICATED_LIMIT |
#ifdef ASB_EXTERNAL_HEAPS
                    (gpu_external_capable(s->host) ? ASB_SURFACE_POOL_FEATURE_EXTERNAL_HEAP : 0) |
#endif
                    (qatomic_read(&gpu_clock_source) ? ASB_SURFACE_POOL_FEATURE_CLOCK_CONTROL : 0));
#ifdef CONFIG_DARWIN
    asb_gpu_rendezvous_set_control_start(gpu_control_start, s);
#else
    smp_wmb();
    header->magic = cpu_to_le64(ASB_SURFACE_POOL_MAGIC);
    aio_wait_bh_oneshot(s->host->ctx, gpu_control_attach, s->host);
#endif
}

static void gpu_unrealize_context(void *opaque)
{
    AsbGpuPv *s = opaque;
    gpu_reset(&s->parent_obj);
    if (ASB_GPUPV_GET_CLASS(s)->global) {
        gpu_control_unrealize(s->host);
    }
}

static void gpu_unrealize(VMBusDevice *dev)
{
    AsbGpuPv *s = ASB_GPUPV(dev);
    if (ASB_GPUPV_GET_CLASS(s)->global) {
        qatomic_set(&s->host->stopping, true);
#ifdef CONFIG_DARWIN
        asb_gpu_rendezvous_set_control_start(NULL, NULL);
#endif
    }
    aio_wait_bh_oneshot(s->host->ctx, gpu_unrealize_context, s);
    if (ASB_GPUPV_GET_CLASS(s)->global && s->host->surface_ram) {
        memory_region_del_subregion(get_system_memory(), &s->surface_data);
        s->host->surface_ram = NULL;
    }
    if (ASB_GPUPV_GET_CLASS(s)->global && s->host && s->host->fence_mapped) {
        memory_region_del_subregion(get_system_memory(), &s->fence_memory);
        s->host->fence_mapped = false;
        s->host->fence_ram = NULL;
    }
}

static void gpu_finalize(Object *obj)
{
    AsbGpuPv *s = ASB_GPUPV(obj);
    if (s->host && !--s->host->refs) {
        iothread_destroy(s->host->iothread);
        g_hash_table_unref(s->host->nt_fence_shares);
        g_hash_table_unref(s->host->fences);
        g_hash_table_unref(s->host->shared_syncs);
        g_hash_table_unref(s->host->processes);
        g_hash_table_unref(s->host->devices);
        g_hash_table_unref(s->host->contexts);
        g_hash_table_unref(s->host->paging_queues);
        g_hash_table_unref(s->host->nt_surface_shares);
        g_hash_table_unref(s->host->surface_reservations);
        g_hash_table_unref(s->host->allocations);
        g_hash_table_unref(s->host->native_resources);
        GHashTableIter retired;
        gpointer value;
        g_hash_table_iter_init(&retired, s->host->retired_surfaces);
        while (g_hash_table_iter_next(&retired, NULL, &value)) {
            gpu_surface_backing_destroy(value);
        }
        g_hash_table_unref(s->host->retired_surfaces);
        g_hash_table_unref(s->host->surface_backings);
        g_array_unref(s->host->free_surface_slots);
        g_hash_table_unref(s->host->shared_surfaces);
        gpu_budget_unref(s->host->budget);
        g_free(s->host->surface_blocks);
        g_free(s->host);
    }
    if (s->global_peer) {
        object_unref(OBJECT(s->global_peer));
    }
}

static bool gpu_get_package(Object *obj, Error **errp)
{
    return qatomic_read(&ASB_GPUPV(obj)->driver_package_enabled);
}

static void gpu_set_package(Object *obj, bool value, Error **errp)
{
    AsbGpuPv *s = ASB_GPUPV(obj);
    if (value && ASB_GPUPV_GET_CLASS(s)->global) {
        error_setg(errp, "Enable the driver package on the per-adapter endpoint");
        return;
    }
    qatomic_set(&s->driver_package_enabled, value);
    trace_asb_gpupv_package(value);
}

static bool gpu_inline_enabled(VMBusDevice *dev)
{
    AsbGpuPv *s = ASB_GPUPV(dev);
    return !s->host->ctx && qatomic_read(&s->inline_dispatch);
}

static AioContext *gpu_channel_context(VMBusDevice *dev)
{
    return ASB_GPUPV(dev)->host->ctx;
}

static bool gpu_get_inline(Object *obj, Error **errp)
{
    return qatomic_read(&ASB_GPUPV(obj)->inline_dispatch);
}

static void gpu_set_inline(Object *obj, bool value, Error **errp)
{
    qatomic_set(&ASB_GPUPV(obj)->inline_dispatch, value);
}

static void gpu_instance_init(Object *obj)
{
    ASB_GPUPV(obj)->inline_dispatch = false;
    object_property_add_bool(obj, "x-inline-dispatch", gpu_get_inline, gpu_set_inline);
    object_property_set_description(
        obj, "x-inline-dispatch", "Prefer vCPU dispatch when no channel IOThread is configured");
    object_property_add_bool(obj, "x-driver-package", gpu_get_package, gpu_set_package);
    object_property_set_description(
        obj, "x-driver-package",
        "Expose the staged lab UMD package; host policy survives guest resets");
}

static const Property gpu_properties[] = {
    DEFINE_PROP_UINT32("x-physical-vendor-id", AsbGpuPv, physical_vendor, ASB_VRD_VENDOR_ID),
    DEFINE_PROP_UINT32("x-physical-device-id", AsbGpuPv, physical_device, ASB_VRD_DEVICE_ID),
    DEFINE_PROP_UINT32("x-physical-subvendor-id", AsbGpuPv, physical_subvendor, 0x1af4),
    DEFINE_PROP_UINT32("x-physical-subsystem-id", AsbGpuPv, physical_subsystem, 0x1100),
    DEFINE_PROP_UINT32("x-physical-revision-id", AsbGpuPv, physical_revision, 1),
    DEFINE_PROP_UINT32("x-physical-bus-type", AsbGpuPv, physical_bus, 5),
    DEFINE_PROP_STRING("x-surface-file", AsbGpuPv, surface_path),
    DEFINE_PROP_STRING("x-umd-file", AsbGpuPv, umd_path),
    DEFINE_PROP_STRING("x-secondary-umd-file", AsbGpuPv, secondary_umd_path),
    DEFINE_PROP_SIZE("x-surface-pool-size", AsbGpuPv, surface_bytes, ASB_SURFACE_POOL_BYTES),
    DEFINE_PROP_UINT32("x-surface-pool-slots", AsbGpuPv, surface_slots, ASB_SURFACE_POOL_SLOTS),
    DEFINE_PROP_SIZE("x-dedicated-memory-size", AsbGpuPv, dedicated_bytes, 0),
    DEFINE_PROP_BOOL("x-linux-guest", AsbGpuPv, linux_guest, false),
};

static void gpu_base_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VMBusDeviceClass *vdc = VMBUS_DEVICE_CLASS(klass);
    dc->user_creatable = false;
    device_class_set_props(dc, gpu_properties);
    vdc->vmdev_realize = gpu_realize;
    vdc->open_channel = gpu_open;
    vdc->close_channel = gpu_close;
    vdc->chan_notify_cb = gpu_notify;
    vdc->gpadl_revoke = gpu_gpadl_revoke;
    vdc->chan_aio_context = gpu_channel_context;
    vdc->chan_notify_vcpu_enabled = gpu_inline_enabled;
    vdc->vmdev_reset = gpu_reset;
    vdc->vmdev_unrealize = gpu_unrealize;
}

static void gpu_class_init(ObjectClass *klass, const void *data)
{
    AsbGpuPvClass *gc = ASB_GPUPV_CLASS(klass);
    VMBusDeviceClass *vdc = VMBUS_DEVICE_CLASS(klass);
    gc->global = data == (void *)1;
    gc->secondary = data == (void *)2;
    vdc->mmio_size_mb = gc->global ? ASB_GPUPV_MMIO_MB : 0;
    qemu_uuid_parse(gc->global ? ASB_GPUPV_GLOBAL_CLASS : ASB_GPUPV_ADAPTER_CLASS, &vdc->classid);
    qemu_uuid_parse(gc->global ? ASB_GPUPV_GLOBAL_INSTANCE : (gc->secondary ? ASB_GPUPV_TEST_ADAPTER_INSTANCE : ASB_GPUPV_ADAPTER_INSTANCE),
                    &vdc->instanceid);
    DEVICE_CLASS(klass)->desc = gc->global ? "AppSandbox GPU-PV global host channel"
                                           : "AppSandbox GPU-PV adapter host channel";
}

void asb_gpupv_create(VMBus *bus, Object *parent, bool vpci)
{
    DeviceState *global = qdev_new(TYPE_ASB_GPUPV_GLOBAL);
    DeviceState *adapter = qdev_new(TYPE_ASB_GPUPV_ADAPTER);
    AsbGpuHost *host = g_new0(AsbGpuHost, 1);
    host->refs = 2;
#ifdef ASB_EXTERNAL_HEAPS
    host->external_owner = OBJECT(global);
#endif
    host->iothread = iothread_create("asb-gpupv", &error_fatal);
    host->ctx = iothread_get_aio_context(host->iothread);
    host->next_fence_handle = 0x41000001;
    host->fences = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_fence_free);
    host->shared_syncs = g_hash_table_new(g_direct_hash, g_direct_equal);
    host->nt_fence_shares =
        g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_fence_owner_unref);
    host->next_shared_sync_handle = 0x4a000001;
    host->next_nt_fence_handle = 0x4b000001;
    host->next_process_handle = 0x42000001;
    host->processes = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_process_free);
    host->next_device_handle = 0x43000001;
    host->devices = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    host->next_context_handle = 0x44000001;
    host->contexts = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_context_free);
    host->next_paging_queue_handle = 0x45000001;
    host->paging_queues = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    host->allocations =
        g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_surface_allocation_free);
    host->surface_reservations =
        g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_surface_allocation_free);
    host->native_resources = g_hash_table_new(g_direct_hash, g_direct_equal);
    host->surface_backings = g_hash_table_new(g_direct_hash, g_direct_equal);
    host->retired_surfaces = g_hash_table_new(g_direct_hash, g_direct_equal);
    host->free_surface_slots = g_array_new(false, false, sizeof(uint32_t));
    host->shared_surfaces = g_hash_table_new(g_direct_hash, g_direct_equal);
    host->nt_surface_shares =
        g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gpu_surface_backing_unref);
    host->next_nt_surface_handle = 0x4c000001;
    host->next_resource_handle = 0x46000001;
    host->next_allocation_handle = 0x47000001;
    ASB_GPUPV(global)->host = host;
    ASB_GPUPV(adapter)->host = host;
    object_property_add_child(parent, "asb-gpupv-global", OBJECT(global));
    object_property_add_child(parent, "asb-gpupv-adapter", OBJECT(adapter));
    /* Back only the fence pool, not the full reserved 8-GiB GPU aperture.
     * The adapter pins the global endpoint which owns this embedded region. */
    memory_region_init_ram(&ASB_GPUPV(global)->fence_memory, OBJECT(global),
                           "asb-gpupv-fence-pages", ASB_FENCE_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), ASB_GPUPV_MMIO_BASE,
                                &ASB_GPUPV(global)->fence_memory);
    host->fence_memory = &ASB_GPUPV(global)->fence_memory;
    host->fence_ram = memory_region_get_ram_ptr(host->fence_memory);
    host->fence_mapped = true;
    ASB_GPUPV(adapter)->global_peer = ASB_GPUPV(global);
    object_ref(OBJECT(global));
    qdev_realize_and_unref(global, BUS(bus), &error_fatal);
    qdev_realize_and_unref(adapter, BUS(bus), &error_fatal);
    if (vpci) {
        AsbGpuPv *s = ASB_GPUPV(adapter);
        asb_gpupv_vpci_create(bus, parent, false, s->physical_vendor,
                             s->physical_device, s->physical_subvendor,
                             s->physical_subsystem, s->physical_revision);
    }
    if (ASB_GPUPV(global)->secondary_umd_path) {
        DeviceState *secondary = qdev_new(TYPE_ASB_GPUPV_TEST_ADAPTER);
        ASB_GPUPV(secondary)->host = host;
        ASB_GPUPV(secondary)->global_peer = ASB_GPUPV(global);
        host->refs++;
        object_ref(OBJECT(global));
        object_property_add_child(parent, "asb-gpupv-test-adapter", OBJECT(secondary));
        object_property_set_str(OBJECT(secondary), "x-umd-file",
                                ASB_GPUPV(global)->secondary_umd_path, &error_fatal);
        object_property_set_bool(OBJECT(secondary), "x-driver-package", true, &error_fatal);
        if (vpci) {
            AsbGpuPv *primary = ASB_GPUPV(adapter);
            AsbGpuPv *s = ASB_GPUPV(secondary);
            s->physical_vendor = primary->physical_vendor;
            s->physical_device = primary->physical_device;
            s->physical_subvendor = primary->physical_subvendor;
            s->physical_subsystem = primary->physical_subsystem;
            s->physical_revision = primary->physical_revision;
            s->physical_bus = primary->physical_bus;
        }
        qdev_realize_and_unref(secondary, BUS(bus), &error_fatal);
        if (vpci) {
            AsbGpuPv *s = ASB_GPUPV(secondary);
            asb_gpupv_vpci_create(bus, parent, true, s->physical_vendor,
                                 s->physical_device, s->physical_subvendor,
                                 s->physical_subsystem, s->physical_revision);
        }
    }
}

static const TypeInfo gpu_types[] = {
#ifdef ASB_EXTERNAL_HEAPS
    {.name = TYPE_ASB_GPU_EXTERNAL_RANGE,
     .parent = TYPE_OBJECT,
     .instance_size = sizeof(AsbGpuExternalRange),
     .instance_finalize = gpu_external_range_finalize},
#endif
    {.name = TYPE_ASB_GPUPV,
     .parent = TYPE_VMBUS_DEVICE,
     .abstract = true,
     .instance_size = sizeof(AsbGpuPv),
     .class_size = sizeof(AsbGpuPvClass),
     .instance_init = gpu_instance_init,
     .instance_finalize = gpu_finalize,
     .class_init = gpu_base_class_init},
    {.name = TYPE_ASB_GPUPV_GLOBAL,
     .parent = TYPE_ASB_GPUPV,
     .class_init = gpu_class_init,
     .class_data = (void *)1},
    {.name = TYPE_ASB_GPUPV_ADAPTER, .parent = TYPE_ASB_GPUPV, .class_init = gpu_class_init},
    {.name = TYPE_ASB_GPUPV_TEST_ADAPTER, .parent = TYPE_ASB_GPUPV,
     .class_init = gpu_class_init, .class_data = (void *)2},
};
DEFINE_TYPES(gpu_types)
