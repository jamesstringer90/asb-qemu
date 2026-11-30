/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GPU-PV discovery probe. This exposes the documented Microsoft VRD PCI
 * identity and Linux dxgkrnl's configuration layout, and traces accesses.
 * It does not implement VMBus or claim to execute graphics commands.
 */
#include "qemu/osdep.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "hw/hyperv/asb-gpupv.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_ASB_VRD_PROBE "asb-vrd-probe"
OBJECT_DECLARE_SIMPLE_TYPE(AsbVrdProbe, ASB_VRD_PROBE)

struct AsbVrdProbe {
    PCIDevice parent_obj;
    uint32_t protocol_version;
    uint32_t guest_caps;
    bool secondary;
};

static uint32_t asb_vrd_read(PCIDevice *dev, uint32_t addr, int len)
{
    uint32_t value = pci_default_read_config(dev, addr, len);
    if (addr + len > 0xc0) {
        trace_asb_vrd_config_read(addr, len, value);
    }
    return value;
}

static void asb_vrd_write(PCIDevice *dev, uint32_t addr, uint32_t value, int len)
{
    AsbVrdProbe *s = ASB_VRD_PROBE(dev);
    if (addr + len > 0xc0) {
        trace_asb_vrd_config_write(addr, len, value);
    }
    /* Guest caps share an offset with the read-only host adapter LUID. */
    if (addr == 0xd4 && len == 4) {
        s->guest_caps = value;
        return;
    }
    pci_default_write_config(dev, addr, value, len);
}

static void asb_vrd_realize(PCIDevice *dev, Error **errp)
{
    AsbVrdProbe *s = ASB_VRD_PROBE(dev);
    /* Fixed lab channel instance. First 8 bytes also form the adapter LUID. */
    QemuUUID channel;
    qemu_uuid_parse(s->secondary ? ASB_GPUPV_TEST_ADAPTER_INSTANCE : ASB_GPUPV_ADAPTER_INSTANCE, &channel);
    channel = qemu_uuid_bswap(channel); /* PCI and VMBus use the same LE GUID. */
    memcpy(dev->config + 0xc0, channel.data, sizeof(channel.data));
    pci_set_long(dev->config + 0xd0, s->protocol_version);
    memcpy(dev->config + 0xd4, channel.data, 8);
    pci_set_long(dev->config + 0xdc, 0); /* No direct guest-memory mapping. */
    memset(dev->wmask + 0xd0, 0xff, 4); /* Interface version negotiation. */
}

static const Property asb_vrd_properties[] = {
    DEFINE_PROP_UINT32("protocol-version", AsbVrdProbe, protocol_version, 40),
    DEFINE_PROP_BOOL("secondary", AsbVrdProbe, secondary, false),
};

static void asb_vrd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);
    pc->realize = asb_vrd_realize;
    pc->config_read = asb_vrd_read;
    pc->config_write = asb_vrd_write;
    pc->vendor_id = 0x1414;
    pc->device_id = 0x008e;
    pc->class_id = PCI_CLASS_DISPLAY_OTHER;
    pc->revision = 1;
    dc->desc = "AppSandbox GPU-PV PCI discovery probe (no rendering)";
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, asb_vrd_properties);
}

static const TypeInfo asb_vrd_info = {
    .name = TYPE_ASB_VRD_PROBE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(AsbVrdProbe),
    .class_init = asb_vrd_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void asb_vrd_register_types(void)
{
    type_register_static(&asb_vrd_info);
}
type_init(asb_vrd_register_types)
