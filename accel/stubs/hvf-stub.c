/*
 * HVF stubs for QEMU
 *
 *  Copyright (c) Linaro
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/hvf.h"

bool hvf_allowed;
bool hvf_kernel_irqchip;
bool hvf_nested_virt;

bool hvf_anon_ram_supported(void)
{
    return false;
}

void *hvf_anon_ram_alloc(size_t size, Error **errp)
{
    g_assert_not_reached();
}

void hvf_anon_ram_free(void *memory, size_t size)
{
    g_assert_not_reached();
}

bool hvf_external_ram_attach(MemoryRegion *mr, hwaddr gpa, Error **errp)
{
    g_assert_not_reached();
}

bool hvf_external_ram_detach(MemoryRegion *mr, Error **errp)
{
    g_assert_not_reached();
}

void hvf_nested_virt_enable(bool nested_virt)
{
    /*
     * This is called unconditionally from hw/arm/virt.c
     * because we don't know if HVF is going to be used
     * as that step of initialisation happens later.
     * As such, do nothing here instead of marking as unreachable.
     */
}
