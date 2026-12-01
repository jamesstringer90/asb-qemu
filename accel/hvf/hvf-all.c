/*
 * QEMU Hypervisor.framework support
 *
 * This work is licensed under the terms of the GNU GPL, version 2.  See
 * the COPYING file in the top-level directory.
 *
 * Contributions after 2012-01-13 are licensed under the terms of the
 * GNU GPL, version 2 or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "qapi/qapi-visit-common.h"
#include "accel/accel-ops.h"
#include "exec/cpu-common.h"
#include "migration/blocker.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/hvf.h"
#include "system/hvf_int.h"
#include "system/ramblock.h"
#include "system/runstate.h"
#include <Hypervisor/hv_vm_allocate.h>
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "hw/core/boards.h"
#include "trace.h"

bool hvf_allowed;
bool hvf_kernel_irqchip;
bool hvf_nested_virt;
static bool hvf_kernel_irqchip_override;

typedef enum HVFExternalRAMState {
    HVF_EXTERNAL_RAM_ATTACHING,
    HVF_EXTERNAL_RAM_ATTACHED,
    HVF_EXTERNAL_RAM_DETACHING,
    HVF_EXTERNAL_RAM_DETACHED,
} HVFExternalRAMState;

typedef struct HVFExternalRAM {
    hwaddr gpa;
    uint64_t size;
    HVFExternalRAMState state;
} HVFExternalRAM;

static GHashTable *hvf_external_ram;
static Error *hvf_external_ram_migration_blocker;
static const VMStateDescription vmstate_hvf_external_ram = {
    .name = "hvf-external-ram",
    .unmigratable = true,
};

void hvf_nested_virt_enable(bool nested_virt)
{
    hvf_nested_virt = nested_virt;
}

const char *hvf_return_string(hv_return_t ret)
{
    switch (ret) {
    case HV_SUCCESS:      return "HV_SUCCESS";
    case HV_ERROR:        return "HV_ERROR";
    case HV_BUSY:         return "HV_BUSY";
    case HV_BAD_ARGUMENT: return "HV_BAD_ARGUMENT";
    case HV_NO_RESOURCES: return "HV_NO_RESOURCES";
    case HV_NO_DEVICE:    return "HV_NO_DEVICE";
    case HV_UNSUPPORTED:  return "HV_UNSUPPORTED";
    case HV_DENIED:       return "HV_DENIED";
    default:              return "[unknown hv_return value]";
    }
}

void assert_hvf_ok_impl(hv_return_t ret, const char *file, unsigned int line,
                        const char *exp)
{
    if (ret == HV_SUCCESS) {
        return;
    }

    error_report("Error: %s = %s (0x%x, at %s:%u)",
        exp, hvf_return_string(ret), ret, file, line);

    abort();
}

bool hvf_anon_ram_supported(void)
{
    if (__builtin_available(macOS 12.1, *)) {
        return true;
    }
    return false;
}

void *hvf_anon_ram_alloc(size_t size, Error **errp)
{
    if (__builtin_available(macOS 12.1, *)) {
        void *memory = NULL;
        hv_return_t result = hv_vm_allocate(&memory, size, HV_ALLOCATE_DEFAULT);
        if (result != HV_SUCCESS) {
            error_setg(errp, "Cannot allocate HVF guest memory: %s (0x%x)",
                       hvf_return_string(result), result);
            return NULL;
        }
        return memory;
    }
    error_setg(errp, "HVF guest memory allocation requires macOS 12.1");
    return NULL;
}

void hvf_anon_ram_free(void *memory, size_t size)
{
    if (__builtin_available(macOS 12.1, *)) {
        assert_hvf_ok(hv_vm_deallocate(memory, size));
        return;
    }
    g_assert_not_reached();
}

static void do_hv_vm_protect(hwaddr start, size_t size,
                             hv_memory_flags_t flags)
{
    intptr_t page_mask = qemu_real_host_page_mask();
    hv_return_t ret;

    trace_hvf_vm_protect(start, size, flags,
                         flags & HV_MEMORY_READ  ? 'R' : '-',
                         flags & HV_MEMORY_WRITE ? 'W' : '-',
                         flags & HV_MEMORY_EXEC  ? 'X' : '-');
    g_assert(!((uintptr_t)start & ~page_mask));
    g_assert(!(size & ~page_mask));

    ret = hv_vm_protect(start, size, flags);
    assert_hvf_ok(ret);
}

void hvf_protect_clean_range(hwaddr addr, size_t size)
{
    do_hv_vm_protect(addr, size, HV_MEMORY_READ | HV_MEMORY_EXEC);
}

void hvf_unprotect_dirty_range(hwaddr addr, size_t size)
{
    do_hv_vm_protect(addr, size,
                     HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
}

static hv_return_t hvf_map_range(void *mem, hwaddr gpa, size_t size,
                                hv_memory_flags_t flags)
{
    trace_hvf_vm_map(gpa, size, mem, flags,
                     flags & HV_MEMORY_READ ? 'R' : '-',
                     flags & HV_MEMORY_WRITE ? 'W' : '-',
                     flags & HV_MEMORY_EXEC ? 'X' : '-');
    return hv_vm_map(mem, gpa, size, flags);
}

static hv_return_t hvf_unmap_range(hwaddr gpa, size_t size)
{
    trace_hvf_vm_unmap(gpa, size);
    return hv_vm_unmap(gpa, size);
}

static void hvf_set_phys_mem(MemoryRegionSection *section, bool add)
{
    MemoryRegion *area = section->mr;
    bool writable = !area->readonly && !area->rom_device;
    hv_memory_flags_t flags;
    uint64_t page_size = qemu_real_host_page_size();
    uint64_t gpa = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);
    hv_return_t ret;
    void *mem;

    if (!memory_region_is_ram(area)) {
        if (writable) {
            return;
        } else if (!memory_region_is_romd(area)) {
            /*
             * If the memory device is not in romd_mode, then we actually want
             * to remove the hvf memory slot so all accesses will trap.
             */
             add = false;
        }
    }

    if (!QEMU_IS_ALIGNED(size, page_size) ||
        !QEMU_IS_ALIGNED(gpa, page_size)) {
        /* Not page aligned, so we can not map as RAM */
        add = false;
    }

    if (!add) {
        ret = hvf_unmap_range(gpa, size);
        assert_hvf_ok(ret);
        return;
    }

    flags = HV_MEMORY_READ | HV_MEMORY_EXEC | (writable ? HV_MEMORY_WRITE : 0);
    mem = memory_region_get_ram_ptr(area) + section->offset_within_region;

    ret = hvf_map_range(mem, gpa, size, flags);
    assert_hvf_ok(ret);
}

static bool hvf_external_ram_disjoint(MemoryRegion *root, hwaddr gpa,
                                      uint64_t size)
{
    Int128 start = int128_make64(gpa);
    Int128 end = int128_add(start, int128_make64(size));
    MemoryRegion *other;

    if (!root || root != address_space_memory.root || root->container ||
        root->addr || !root->enabled || root->alias || root->terminates ||
        int128_lt(root->size, end)) {
        return false;
    }

    QTAILQ_FOREACH(other, &root->subregions, subregions_link) {
        Int128 other_start = int128_make64(other->addr);
        Int128 other_end = int128_add(other_start, other->size);

        if (int128_nz(other->size) && int128_lt(start, other_end) &&
            int128_lt(other_start, end)) {
            return false;
        }
    }
    return true;
}

static bool hvf_external_ram_block_migration(Error **errp)
{
    error_setg(&hvf_external_ram_migration_blocker,
               "HVF external RAM cannot be saved, restored or migrated");
    if (migrate_add_blocker(&hvf_external_ram_migration_blocker, errp)) {
        return false;
    }
    if (vmstate_register_with_alias_id(NULL, 0, &vmstate_hvf_external_ram,
                                       NULL, -1, 0, errp)) {
        migrate_del_blocker(&hvf_external_ram_migration_blocker);
        return false;
    }
    return true;
}

static void hvf_external_ram_unblock_migration(void)
{
    vmstate_unregister(NULL, &vmstate_hvf_external_ram, NULL);
    migrate_del_blocker(&hvf_external_ram_migration_blocker);
}

static bool hvf_external_ram_section_matches(const MemoryRegionSection *section,
                                             const HVFExternalRAM *entry)
{
    return !section->offset_within_region && !section->readonly &&
           section->offset_within_address_space == entry->gpa &&
           int128_eq(section->size, int128_make64(entry->size));
}

bool hvf_external_ram_attach(MemoryRegion *mr, hwaddr gpa, Error **errp)
{
    MemoryRegion *root = get_system_memory();
    size_t page_size = qemu_real_host_page_size();
    hv_return_t ret;
    uint64_t size;
    void *mem;
    g_autofree HVFExternalRAM *entry = NULL;
    HVFExternalRAM *mapped;
    bool first;

    assert(bql_locked());
    if (!hvf_enabled() || !hvf_state || memory_region_transaction_in_progress() ||
        runstate_check(RUN_STATE_INMIGRATE) ||
        runstate_check(RUN_STATE_RESTORE_VM)) {
        error_setg(errp, "HVF external RAM cannot be attached in this state");
        return false;
    }
    if (!mr || !mr->owner || !mr->ram || !mr->terminates || !mr->enabled ||
        mr->alias || memory_region_is_mapped(mr) || mr->ram_device ||
        mr->readonly || mr->rom_device || mr->nonvolatile ||
        !QTAILQ_EMPTY(&mr->subregions) || !mr->ram_block ||
        mr->ram_block->mr != mr || mr->ram_block->flags != RAM_PREALLOC ||
        memory_region_get_dirty_log_mask(mr)) {
        error_setg(errp,
                   "HVF external RAM needs a detached writable RAM pointer region");
        return false;
    }

    size = memory_region_size(mr);
    mem = memory_region_get_ram_ptr(mr);
    if (!mem || !size || (size_t)size != size || gpa > UINT64_MAX - size ||
        (uintptr_t)mem > UINTPTR_MAX - size ||
        size != mr->ram_block->used_length ||
        !QEMU_IS_ALIGNED((uintptr_t)mem, page_size) ||
        !QEMU_IS_ALIGNED(gpa, page_size) || !QEMU_IS_ALIGNED(size, page_size) ||
        !hvf_external_ram_disjoint(root, gpa, size)) {
        error_setg(errp,
                   "HVF external RAM needs a whole aligned, unused GPA range");
        return false;
    }

    if (!hvf_external_ram) {
        hvf_external_ram = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                                 NULL, g_free);
    }
    first = !g_hash_table_size(hvf_external_ram);
    entry = g_new0(HVFExternalRAM, 1);
    entry->state = HVF_EXTERNAL_RAM_ATTACHING;
    entry->gpa = gpa;
    entry->size = size;
    if (first && !hvf_external_ram_block_migration(errp)) {
        return false;
    }

    ret = hvf_map_range(mem, gpa, size,
                        HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (ret != HV_SUCCESS) {
        if (first) {
            hvf_external_ram_unblock_migration();
        }
        error_setg(errp, "Cannot map HVF external RAM at 0x%" HWADDR_PRIx
                   ": %s (0x%x)", gpa, hvf_return_string(ret), ret);
        return false;
    }

    memory_region_ref(mr);
    mapped = g_steal_pointer(&entry);
    g_hash_table_insert(hvf_external_ram, mr, mapped);
    memory_region_add_subregion(root, gpa, mr);
    assert(mapped->state == HVF_EXTERNAL_RAM_ATTACHED);
    return true;
}

bool hvf_external_ram_detach(MemoryRegion *mr, Error **errp)
{
    MemoryRegion *root = get_system_memory();
    HVFExternalRAM *entry;
    MemoryRegionSection section;
    hv_return_t ret;
    bool matches;

    assert(bql_locked());
    if (!hvf_enabled() || !hvf_state || memory_region_transaction_in_progress()) {
        error_setg(errp, "HVF external RAM cannot be detached in this state");
        return false;
    }
    entry = hvf_external_ram ? g_hash_table_lookup(hvf_external_ram, mr) : NULL;
    if (!entry || entry->state != HVF_EXTERNAL_RAM_ATTACHED ||
        mr->container != root || mr->mapped_via_alias || mr->addr != entry->gpa) {
        error_setg(errp, "HVF external RAM is not attached as a whole region");
        return false;
    }

    section = memory_region_find(root, entry->gpa, entry->size);
    matches = section.mr == mr &&
              hvf_external_ram_section_matches(&section, entry);
    memory_region_unref(section.mr);
    if (!matches) {
        error_setg(errp, "HVF external RAM topology changed while attached");
        return false;
    }

    ret = hvf_unmap_range(entry->gpa, entry->size);
    if (ret != HV_SUCCESS) {
        error_setg(errp, "Cannot unmap HVF external RAM at 0x%" HWADDR_PRIx
                   ": %s (0x%x)", entry->gpa, hvf_return_string(ret), ret);
        return false;
    }

    entry->state = HVF_EXTERNAL_RAM_DETACHING;
    memory_region_del_subregion(root, mr);
    assert(entry->state == HVF_EXTERNAL_RAM_DETACHED);
    g_hash_table_remove(hvf_external_ram, mr);
    if (!g_hash_table_size(hvf_external_ram)) {
        hvf_external_ram_unblock_migration();
    }
    memory_region_unref(mr);
    return true;
}

static void hvf_log_start(MemoryListener *listener,
                          MemoryRegionSection *section, int old, int new)
{
    assert(new != 0);
    if (old == 0) {
        hvf_protect_clean_range(section->offset_within_address_space,
                                int128_get64(section->size));
    }
}

static void hvf_log_stop(MemoryListener *listener,
                         MemoryRegionSection *section, int old, int new)
{
    assert(old != 0);
    if (new == 0) {
        hvf_unprotect_dirty_range(section->offset_within_address_space,
                                  int128_get64(section->size));
    }
}

static void hvf_log_clear(MemoryListener *listener,
                          MemoryRegionSection *section)
{
    /*
     * The dirty page bits within section are being cleared.
     * Some number of those pages may have been dirtied and
     * the write permission enabled.  Reset the range read-only.
     */
    hvf_protect_clean_range(section->offset_within_address_space,
                            int128_get64(section->size));
}

static void hvf_region_add(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    HVFExternalRAM *entry = hvf_external_ram ?
        g_hash_table_lookup(hvf_external_ram, section->mr) : NULL;

    if (entry) {
        assert(entry->state == HVF_EXTERNAL_RAM_ATTACHING);
        assert(hvf_external_ram_section_matches(section, entry));
        entry->state = HVF_EXTERNAL_RAM_ATTACHED;
        return;
    }
    hvf_set_phys_mem(section, true);
}

static void hvf_region_del(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    HVFExternalRAM *entry = hvf_external_ram ?
        g_hash_table_lookup(hvf_external_ram, section->mr) : NULL;

    if (entry) {
        assert(entry->state == HVF_EXTERNAL_RAM_DETACHING);
        assert(hvf_external_ram_section_matches(section, entry));
        entry->state = HVF_EXTERNAL_RAM_DETACHED;
        return;
    }
    hvf_set_phys_mem(section, false);
}

static MemoryListener hvf_memory_listener = {
    .name = "hvf",
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
    .region_add = hvf_region_add,
    .region_del = hvf_region_del,
    .log_start = hvf_log_start,
    .log_stop = hvf_log_stop,
    .log_clear = hvf_log_clear,
};

static int hvf_accel_init(AccelState *as, MachineState *ms)
{
    hv_return_t ret;
    HVFState *s = HVF_STATE(as);
    int pa_range = 36;
    MachineClass *mc = MACHINE_GET_CLASS(ms);


    if (mc->get_physical_address_range) {
        pa_range = mc->get_physical_address_range(ms,
            hvf_arch_get_default_ipa_bit_size(), hvf_arch_get_max_ipa_bit_size());
        if (pa_range < 0) {
            return -EINVAL;
        }
    }

    if (mc->get_kernel_irqchip_default) {
        bool kernel_irqchip_default = mc->get_kernel_irqchip_default(ms);
        if (!hvf_kernel_irqchip_override) {
            hvf_kernel_irqchip = kernel_irqchip_default;
        }
    }

    ret = hvf_arch_vm_create(ms, (uint32_t)pa_range);
    if (ret == HV_DENIED) {
        error_report("Could not access HVF. Is the executable signed"
                     " with com.apple.security.hypervisor entitlement?");
        exit(1);
    }
    assert_hvf_ok(ret);

    as->gdbstub.sstep_flags = SSTEP_ENABLE | SSTEP_NOIRQ;

    QTAILQ_INIT(&s->hvf_sw_breakpoints);

    hvf_state = s;
    memory_listener_register(&hvf_memory_listener, &address_space_memory);

    return hvf_arch_init();
}

static void hvf_set_kernel_irqchip(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    OnOffSplit mode;

    hvf_kernel_irqchip_override = true;
    if (!visit_type_OnOffSplit(v, name, &mode, errp)) {
        return;
    }

    switch (mode) {
    case ON_OFF_SPLIT_ON:
#ifdef HOST_X86_64
        /* macOS 12 onwards exposes an HVF virtual APIC. */
        error_setg(errp, "HVF: kernel irqchip is not currently implemented for x86.");
        break;
#else
        hvf_kernel_irqchip = true;
        break;
#endif

    case ON_OFF_SPLIT_OFF:
        hvf_kernel_irqchip = false;
        break;

    case ON_OFF_SPLIT_SPLIT:
        error_setg(errp, "HVF: split irqchip is not supported on HVF.");
        break;

    default:
        /*
         * The value was checked in visit_type_OnOffSplit() above. If
         * we get here, then something is wrong in QEMU.
         */
        abort();
    }
}

static void hvf_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    ac->name = "HVF";
    ac->init_machine = hvf_accel_init;
    ac->allowed = &hvf_allowed;
    hvf_kernel_irqchip_override = false;
    hvf_kernel_irqchip = false;
    object_class_property_add(oc, "kernel-irqchip", "on|off|split",
        NULL, hvf_set_kernel_irqchip,
        NULL, NULL);
    object_class_property_set_description(oc, "kernel-irqchip",
        "Configure HVF irqchip");
}

static const TypeInfo hvf_accel_type = {
    .name = TYPE_HVF_ACCEL,
    .parent = TYPE_ACCEL,
    .instance_size = sizeof(HVFState),
    .class_init = hvf_accel_class_init,
};

static void hvf_type_init(void)
{
    type_register_static(&hvf_accel_type);
}

type_init(hvf_type_init);
