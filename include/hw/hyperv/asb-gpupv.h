/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_HYPERV_ASB_GPUPV_H
#define HW_HYPERV_ASB_GPUPV_H

#include "hw/hyperv/vmbus.h"

/* Microsoft dxgkrnl's public VMBus interface types. */
#define ASB_GPUPV_GLOBAL_CLASS "dde9cbc0-5060-4436-9448-ea1254a5d177"
#define ASB_GPUPV_ADAPTER_CLASS "6e382d18-3336-4f4b-acc4-2b7703d4df4a"
/* Windows selects the global endpoint by both class and this fixed instance.
 * Per-adapter instances instead come from the virtual PCI adapter. */
#define ASB_GPUPV_GLOBAL_INSTANCE "711dad3a-73ce-468b-90a9-ede6906841b2"
#define ASB_GPUPV_ADAPTER_INSTANCE "53420001-0041-0000-8000-000000000001"
#define ASB_GPUPV_TEST_ADAPTER_INSTANCE "53420002-0041-0000-8000-000000000001"

/* Reserve guest I/O address space; backing pages are mapped per allocation. */
#define ASB_GPUPV_MMIO_MB 8192
#define ASB_GPUPV_MMIO_BASE UINT64_C(0x3000000000)
#define ASB_GPUPV_MMIO_SIZE ((uint64_t)ASB_GPUPV_MMIO_MB << 20)

void asb_gpupv_create(VMBus *bus, Object *parent);

typedef struct AsbGpuPvClockSample {
    uint64_t generation, origin, counter;
    uint32_t frequency;
} AsbGpuPvClockSample;

typedef bool (*AsbGpuPvClockSource)(uint64_t host_ns, AsbGpuPvClockSample *sample);
void asb_gpupv_set_clock_source(AsbGpuPvClockSource source);

#endif
