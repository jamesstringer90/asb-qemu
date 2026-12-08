/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/hyperv/asb-gpupv.h"
#include "hw/pci/pci.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_ASB_VPCI "asb-gpupv-vpci"
OBJECT_DECLARE_SIMPLE_TYPE(AsbVpci, ASB_VPCI)

enum {
    VPCI_BUS_RELATIONS = 0x42490000,
    VPCI_QUERY_BUS_RELATIONS = 0x42490001,
    VPCI_DEVICE_POWER_STATE_CHANGE = 0x42490004,
    VPCI_CURRENT_RESOURCE_REQUIREMENTS = 0x42490005,
    VPCI_GET_RESOURCES = 0x42490006,
    VPCI_FDO_D0_ENTRY = 0x42490007,
    VPCI_FDO_D0_EXIT = 0x42490008,
    VPCI_ASSIGNED_RESOURCES = 0x42490010,
    VPCI_RELEASE_RESOURCES = 0x42490011,
    VPCI_QUERY_PROTOCOL_VERSION = 0x42490013,
    VPCI_ASSIGNED_RESOURCES2 = 0x42490016,
    VPCI_BUS_RELATIONS2 = 0x42490019,
    VPCI_ASSIGNED_RESOURCES3 = 0x4249001a,
};

enum {
    VPCI_VERSION_RS1 = 0x10002,
    VPCI_VERSION_VB = 0x10003,
    VPCI_VERSION_FE = 0x10004,
    VPCI_STATUS_INVALID_PARAMETER = 0xc000000d,
    VPCI_STATUS_REVISION_MISMATCH = 0xc0000059,
    VPCI_STATUS_NOT_SUPPORTED = 0xc00000bb,
    VPCI_STATUS_INVALID_DEVICE_STATE = 0xc0000184,
};

#define VPCI_CONFIG_PAGE 0x1000
#define VPCI_MMIO_BYTES (VPCI_CONFIG_PAGE * 2)
#define VPCI_RESOURCE_COUNT 6
#define VPCI_RESOURCE_BYTES 20
#define VPCI_RESOURCE_LIST_BYTES (8 + VPCI_RESOURCE_COUNT * VPCI_RESOURCE_BYTES)
#define VPCI_TRANSLATE_BYTES (VPCI_RESOURCE_LIST_BYTES + 8)

struct AsbVpci {
    VMBusDevice parent;
    MemoryRegion mmio;
    uint64_t mmio_base;
    uint64_t transaction;
    uint32_t version;
    uint32_t slot;
    uint32_t guest_caps;
    uint16_t vendor, device, subvendor, subsystem;
    uint8_t revision;
    bool secondary;
    bool mapped;
    bool pending_completion;
    bool pending_relations;
    bool relations_first;
    uint32_t completion_bytes;
    uint8_t completion[VPCI_TRANSLATE_BYTES];
    uint8_t config[PCI_CONFIG_SPACE_SIZE];
};

static uint64_t vpci_config_read(void *opaque, hwaddr addr, unsigned size)
{
    AsbVpci *s = opaque;
    uint64_t value = 0;

    if (!s->mapped || addr < VPCI_CONFIG_PAGE || s->slot) {
        return UINT32_MAX;
    }
    addr -= VPCI_CONFIG_PAGE;
    if (addr < sizeof(s->config)) {
        for (unsigned i = 0; i < size && addr + i < sizeof(s->config); i++) {
            value |= (uint64_t)s->config[addr + i] << (i * 8);
        }
    }
    trace_asb_vpci_config_read(addr, size, value);
    return value;
}

static void vpci_config_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    AsbVpci *s = opaque;

    if (!s->mapped) {
        return;
    }
    if (!addr && size == 4) {
        s->slot = value;
        return;
    }
    if (addr < VPCI_CONFIG_PAGE || s->slot) {
        return;
    }
    addr -= VPCI_CONFIG_PAGE;
    trace_asb_vpci_config_write(addr, size, value);
    if (addr == 0xd0 && size == 4) {
        stl_le_p(s->config + addr, value);
    } else if (addr == 0xd4 && size == 4) {
        s->guest_caps = value;
    } else if (addr >= PCI_COMMAND && addr + size <= PCI_COMMAND + 2) {
        uint16_t command = lduw_le_p(s->config + PCI_COMMAND);
        uint16_t mask = ((1U << (size * 8)) - 1) <<
                        ((addr - PCI_COMMAND) * 8);
        mask &= PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
                PCI_COMMAND_INTX_DISABLE;
        command = (command & ~mask) |
                  ((value << ((addr - PCI_COMMAND) * 8)) & mask);
        stw_le_p(s->config + PCI_COMMAND, command);
    }
}

static const MemoryRegionOps vpci_mmio_ops = {
    .read = vpci_config_read,
    .write = vpci_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
};

static void vpci_unmap(AsbVpci *s)
{
    if (s->mapped) {
        memory_region_del_subregion(get_system_memory(), &s->mmio);
        trace_asb_vpci_mmio(s->mmio_base, false);
        s->mapped = false;
        s->mmio_base = 0;
    }
}

static bool vpci_map(AsbVpci *s, uint64_t addr)
{
    if ((addr & (VPCI_CONFIG_PAGE - 1)) ||
        addr < ASB_GPUPV_VPCI_MMIO_BASE ||
        addr > ASB_GPUPV_VPCI_MMIO_BASE + ASB_GPUPV_VPCI_MMIO_SIZE -
               VPCI_MMIO_BYTES) {
        return false;
    }
    if (s->mapped && addr == s->mmio_base) {
        return true;
    }
    MemoryRegionSection section = memory_region_find(get_system_memory(),
                                                     addr, VPCI_MMIO_BYTES);
    if (section.mr) {
        memory_region_unref(section.mr);
        return false;
    }
    vpci_unmap(s);
    memory_region_add_subregion(get_system_memory(), addr, &s->mmio);
    s->mmio_base = addr;
    s->mapped = true;
    s->slot = 0;
    trace_asb_vpci_mmio(addr, true);
    return true;
}

static void vpci_reset(VMBusDevice *dev)
{
    AsbVpci *s = ASB_VPCI(dev);

    vpci_unmap(s);
    s->version = 0;
    s->slot = 0;
    s->guest_caps = 0;
    s->pending_completion = false;
    s->pending_relations = false;
    memset(s->config, 0, sizeof(s->config));
    stw_le_p(s->config + PCI_VENDOR_ID, s->vendor);
    stw_le_p(s->config + PCI_DEVICE_ID, s->device);
    stw_le_p(s->config + PCI_STATUS, PCI_STATUS_CAP_LIST);
    s->config[PCI_CAPABILITY_LIST] = 0x40;
    s->config[PCI_REVISION_ID] = s->revision;
    stw_le_p(s->config + PCI_CLASS_DEVICE, PCI_CLASS_DISPLAY_3D);
    stw_le_p(s->config + PCI_SUBSYSTEM_VENDOR_ID, s->subvendor);
    stw_le_p(s->config + PCI_SUBSYSTEM_ID, s->subsystem);
    asb_gpupv_pci_channel_init(s->config, s->secondary,
                              ASB_GPUPV_INTERFACE_VERSION);
}

static int vpci_open(VMBusChannel *chan)
{
    vpci_reset(vmbus_channel_device(chan));
    return 0;
}

static void vpci_close(VMBusChannel *chan)
{
    vpci_reset(vmbus_channel_device(chan));
}

static bool vpci_send_relations(AsbVpci *s, VMBusChannel *chan)
{
    uint8_t reply[36] = {0};
    bool extended = s->version >= VPCI_VERSION_VB;
    unsigned size = extended ? sizeof(reply) : 28;

    stl_le_p(reply, extended ? VPCI_BUS_RELATIONS2 : VPCI_BUS_RELATIONS);
    stl_le_p(reply + 4, 1);
    stw_le_p(reply + 8, ASB_VRD_VENDOR_ID);
    stw_le_p(reply + 10, ASB_VRD_DEVICE_ID);
    reply[12] = 1;
    stw_le_p(reply + 14, PCI_CLASS_DISPLAY_3D);
    stl_le_p(reply + 24, s->secondary ? 2 : 1);

    if (vmbus_channel_reserve(chan, 0, size) < 0 ||
        vmbus_channel_send(chan, VMBUS_PACKET_DATA_INBAND, NULL, 0,
                           reply, size, false, 0) < 0) {
        return false;
    }
    s->pending_relations = false;
    return true;
}

static bool vpci_flush(AsbVpci *s, VMBusChannel *chan)
{
    if (s->relations_first && s->pending_relations &&
        !vpci_send_relations(s, chan)) {
        return false;
    }
    if (s->pending_completion) {
        if (vmbus_channel_reserve(chan, 0, s->completion_bytes) < 0 ||
            vmbus_channel_send(chan, VMBUS_PACKET_COMP, NULL, 0,
                               s->completion, s->completion_bytes,
                               false, s->transaction) < 0) {
            return false;
        }
        s->pending_completion = false;
    }
    return !s->pending_relations || vpci_send_relations(s, chan);
}

static bool vpci_empty_resources(const uint8_t *data)
{
    for (unsigned i = 0; i < VPCI_RESOURCE_COUNT; i++) {
        const uint8_t *resource = data + i * VPCI_RESOURCE_BYTES;
        if (resource[0] || ldq_le_p(resource + 4) ||
            ldl_le_p(resource + 12)) {
            return false;
        }
    }
    return true;
}

static void vpci_request(AsbVpci *s, const VMBusChanReq *req)
{
    const uint8_t *data = req->msg;
    const unsigned size = req->msglen;
    uint32_t message = size >= 4 ? ldl_le_p(data) : 0;
    uint32_t status = VPCI_STATUS_INVALID_PARAMETER;
    bool valid_slot = size >= 8 && !ldl_le_p(data + 4);

    s->transaction = req->transaction_id;
    s->pending_completion = req->need_comp;
    s->completion_bytes = 4;
    s->pending_relations = false;
    s->relations_first = false;
    memset(s->completion, 0, sizeof(s->completion));

    if (req->pkt_type != VMBUS_PACKET_DATA_INBAND || size < 4 ||
        (!req->need_comp && message != VPCI_QUERY_BUS_RELATIONS)) {
        goto done;
    }
    if (message == VPCI_QUERY_PROTOCOL_VERSION && !s->version && size >= 8) {
        uint32_t version = ldl_le_p(data + 4);
        s->completion_bytes = 8;
        stl_le_p(s->completion + 4, VPCI_VERSION_VB);
        status = VPCI_STATUS_REVISION_MISMATCH;
        if (version >= VPCI_VERSION_RS1 && version <= VPCI_VERSION_FE) {
            s->version = version;
            status = 0;
        }
        goto done;
    }
    if (!s->version) {
        status = VPCI_STATUS_INVALID_DEVICE_STATE;
        goto done;
    }

    switch (message) {
    case VPCI_FDO_D0_ENTRY:
        if (size >= 16 && vpci_map(s, ldq_le_p(data + 8))) {
            s->pending_relations = true;
            s->relations_first = true;
            status = 0;
        }
        break;
    case VPCI_FDO_D0_EXIT:
        vpci_unmap(s);
        status = 0;
        break;
    case VPCI_QUERY_BUS_RELATIONS:
        s->pending_relations = true;
        s->completion_bytes = 0;
        status = 0;
        break;
    case VPCI_CURRENT_RESOURCE_REQUIREMENTS:
        if (valid_slot) {
            s->completion_bytes = 4 + VPCI_RESOURCE_COUNT * 4;
            status = 0;
        }
        break;
    case VPCI_GET_RESOURCES:
        if (valid_slot && size >= 32) {
            s->completion_bytes = VPCI_RESOURCE_LIST_BYTES;
            stw_le_p(s->completion, 1);
            stw_le_p(s->completion + 2, 1);
            stl_le_p(s->completion + 4, VPCI_RESOURCE_COUNT);
            trace_asb_vpci_request(message, size, 0);
            return;
        }
        break;
    case VPCI_ASSIGNED_RESOURCES:
    case VPCI_ASSIGNED_RESOURCES2:
    case VPCI_ASSIGNED_RESOURCES3:
        if (valid_slot && size >= VPCI_TRANSLATE_BYTES &&
            !ldl_le_p(data + VPCI_RESOURCE_LIST_BYTES) &&
            vpci_empty_resources(data + 8)) {
            s->completion_bytes = VPCI_TRANSLATE_BYTES;
            status = 0;
        }
        break;
    case VPCI_RELEASE_RESOURCES:
        if (valid_slot) {
            status = 0;
        }
        break;
    case VPCI_DEVICE_POWER_STATE_CHANGE:
        if (valid_slot && size >= 12 &&
            (ldl_le_p(data + 8) == 1 || ldl_le_p(data + 8) == 4)) {
            status = 0;
        }
        break;
    default:
        status = VPCI_STATUS_NOT_SUPPORTED;
        break;
    }

done:
    stl_le_p(s->completion, status);
    trace_asb_vpci_request(message, size, status);
}

static void vpci_notify(VMBusChannel *chan)
{
    AsbVpci *s = ASB_VPCI(vmbus_channel_device(chan));
    VMBusChanReq *req;

    if (!vpci_flush(s, chan) || vmbus_channel_recv_start(chan) < 0) {
        return;
    }
    while ((req = vmbus_channel_recv_peek(chan, sizeof(*req)))) {
        vpci_request(s, req);
        vmbus_channel_recv_pop(chan);
        vmbus_free_req(req);
        if (!vpci_flush(s, chan)) {
            break;
        }
    }
    vmbus_channel_recv_done(chan);
}

static void vpci_realize(VMBusDevice *dev, Error **errp)
{
    AsbVpci *s = ASB_VPCI(dev);
    memory_region_init_io(&s->mmio, OBJECT(s), &vpci_mmio_ops, s,
                          "asb-gpupv-vpci-config", VPCI_MMIO_BYTES);
    vpci_reset(dev);
}

static void vpci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VMBusDeviceClass *vdc = VMBUS_DEVICE_CLASS(klass);

    dc->user_creatable = false;
    dc->desc = "App Sandbox Metal GPU virtual PCI discovery";
    qemu_uuid_parse("44c4f61d-4444-4400-9d52-802e27ede19f", &vdc->classid);
    vdc->vmdev_realize = vpci_realize;
    vdc->vmdev_reset = vpci_reset;
    vdc->vmdev_unrealize = vpci_reset;
    vdc->open_channel = vpci_open;
    vdc->close_channel = vpci_close;
    vdc->chan_notify_cb = vpci_notify;
}

void asb_gpupv_vpci_create(VMBus *bus, Object *parent, bool secondary,
                          uint32_t vendor, uint32_t device,
                          uint32_t subvendor, uint32_t subsystem,
                          uint32_t revision)
{
    DeviceState *dev = qdev_new(TYPE_ASB_VPCI);
    AsbVpci *s = ASB_VPCI(dev);

    if (!vendor || vendor >= UINT16_MAX || !device || device >= UINT16_MAX ||
        subvendor > UINT16_MAX || subsystem > UINT16_MAX ||
        revision > UINT8_MAX) {
        error_report("Invalid backing GPU identity for virtual PCI discovery");
        exit(EXIT_FAILURE);
    }
    s->secondary = secondary;
    s->vendor = vendor;
    s->device = device;
    s->subvendor = subvendor;
    s->subsystem = subsystem;
    s->revision = revision;
    qemu_uuid_parse(secondary ? "53420002-0042-0000-8000-000000000001" :
                                "53420001-0042-0000-8000-000000000001",
                    &VMBUS_DEVICE(dev)->instanceid);
    object_property_add_child(parent, secondary ? "asb-gpupv-vpci-secondary" :
                                                 "asb-gpupv-vpci", OBJECT(dev));
    qdev_realize_and_unref(dev, BUS(bus), &error_fatal);
}

static const TypeInfo vpci_type = {
    .name = TYPE_ASB_VPCI,
    .parent = TYPE_VMBUS_DEVICE,
    .instance_size = sizeof(AsbVpci),
    .class_init = vpci_class_init,
};

static void vpci_register(void)
{
    type_register_static(&vpci_type);
}
type_init(vpci_register)
