/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_HYPERV_ASB_GPUPV_H
#define HW_HYPERV_ASB_GPUPV_H

#include "hw/hyperv/vmbus.h"
#include "hw/hyperv/standard-surface.h"
#include "qemu/bswap.h"

/* Microsoft dxgkrnl's public VMBus interface types. */
#define ASB_GPUPV_GLOBAL_CLASS "dde9cbc0-5060-4436-9448-ea1254a5d177"
#define ASB_GPUPV_ADAPTER_CLASS "6e382d18-3336-4f4b-acc4-2b7703d4df4a"
/* Windows selects the global endpoint by both class and this fixed instance.
 * Per-adapter instances instead come from the virtual PCI adapter. */
#define ASB_GPUPV_GLOBAL_INSTANCE "711dad3a-73ce-468b-90a9-ede6906841b2"
#define ASB_GPUPV_ADAPTER_INSTANCE "53420001-0041-0000-8000-000000000001"
#define ASB_GPUPV_TEST_ADAPTER_INSTANCE "53420002-0041-0000-8000-000000000001"

#define ASB_VRD_VENDOR_ID 0x1414
#define ASB_VRD_DEVICE_ID 0x008e
#define ASB_GPUPV_INTERFACE_VERSION 40
#define ASB_GPUPV_VPCI_MMIO_BASE (ASB_GPUPV_MMIO_BASE + ASB_GPUPV_MMIO_SIZE + UINT64_C(0x100000))
#define ASB_GPUPV_VPCI_MMIO_SIZE UINT64_C(0x200000)

static inline void asb_gpupv_pci_channel_init(uint8_t *config, bool secondary,
                                              uint32_t version)
{
    QemuUUID channel;
    qemu_uuid_parse(secondary ? ASB_GPUPV_TEST_ADAPTER_INSTANCE :
                                ASB_GPUPV_ADAPTER_INSTANCE, &channel);
    channel = qemu_uuid_bswap(channel);
    memcpy(config + 0xc0, channel.data, sizeof(channel.data));
    stl_le_p(config + 0xd0, version);
    memcpy(config + 0xd4, channel.data, 8);
    stl_le_p(config + 0xdc, 0);
}

void asb_gpupv_create(VMBus *bus, Object *parent, bool vpci);
void asb_gpupv_vpci_create(VMBus *bus, Object *parent, bool secondary,
                          uint32_t vendor, uint32_t device,
                          uint32_t subvendor, uint32_t subsystem,
                          uint32_t revision);

typedef struct AsbGpuPvClockSample {
    uint64_t generation, origin, counter;
    uint32_t frequency;
} AsbGpuPvClockSample;

typedef bool (*AsbGpuPvClockSource)(uint64_t host_ns, AsbGpuPvClockSample *sample);
void asb_gpupv_set_clock_source(AsbGpuPvClockSource source);

#endif
