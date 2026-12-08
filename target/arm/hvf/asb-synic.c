/*
 * ARM64 HVF SynIC transport for the AppSandbox GPU-PV laboratory.
 * Uses QEMU's shared SynIC/VMBus protocol machinery with native GIC delivery.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "system/hvf.h"
#include "system/hvf_int.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "hw/core/irq.h"
#include "hw/hyperv/hyperv.h"
#include "hw/hyperv/vmbus-bridge.h"
#include "hw/hyperv/asb-gpupv.h"
#include "asb-synic.h"
#include "trace.h"

#define SINT_MASKED (UINT64_C(1) << 16)
#define SINT_POLLING (UINT64_C(1) << 18)
#define SINT_VALID UINT64_C(0x5001f)
#define PAGE_GPA(value) ((value) & ~UINT64_C(0xfff))

#define STIMER_ENABLE 1
#define STIMER_PERIODIC 2
#define STIMER_AUTOENABLE 8
#define STIMER_DIRECT 0x1000
/* ARM64 direct vectors are five-bit private interrupt IDs. */
#define STIMER_VALID UINT64_C(0xf11ff)

static int private_irq(CPUState *cpu, unsigned intid)
{
    assert(qemu_cpu_is_self(cpu));
    smp_wmb();
    if (hvf_irqchip_in_kernel()) {
        hv_return_t status = hv_gic_set_redistributor_reg(cpu->accel->fd,
            HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0, UINT64_C(1) << intid);
        if (cpu->accel->asb_native_irq_audits++ < 8) {
            uint64_t enabled = 0, group = 0, group_enable = 0, pmr = 0;
            uint64_t rpr = 0, priority = 0, cpsr = 0, pending = 0;
            unsigned failures = 0;
#define AUDIT(bit, call) do { if ((call) != HV_SUCCESS) { failures |= (bit); } } while (0)
            AUDIT(1, hv_gic_get_redistributor_reg(cpu->accel->fd,
                HV_GIC_REDISTRIBUTOR_REG_GICR_ISENABLER0, &enabled));
            AUDIT(2, hv_gic_get_redistributor_reg(cpu->accel->fd,
                HV_GIC_REDISTRIBUTOR_REG_GICR_IGROUPR0, &group));
            AUDIT(4, hv_gic_get_icc_reg(cpu->accel->fd,
                HV_GIC_ICC_REG_IGRPEN1_EL1, &group_enable));
            AUDIT(8, hv_gic_get_icc_reg(cpu->accel->fd, HV_GIC_ICC_REG_PMR_EL1, &pmr));
            AUDIT(16, hv_gic_get_icc_reg(cpu->accel->fd, HV_GIC_ICC_REG_RPR_EL1, &rpr));
            AUDIT(32, hv_gic_get_redistributor_reg(cpu->accel->fd,
                HV_GIC_REDISTRIBUTOR_REG_GICR_IPRIORITYR0 + 4 * (intid / 4), &priority));
            AUDIT(64, hv_vcpu_get_reg(cpu->accel->fd, HV_REG_CPSR, &cpsr));
            AUDIT(128, hv_gic_get_redistributor_reg(cpu->accel->fd,
                HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0, &pending));
#undef AUDIT
            trace_hvf_gpupv_native_irq_state(cpu->cpu_index, intid, status, failures,
                enabled, group, group_enable, (priority >> (8 * (intid % 4))) & 0xff);
            trace_hvf_gpupv_native_irq_masks(cpu->cpu_index, pmr, rpr, cpsr, pending);
        }
        return status == HV_SUCCESS ? 0 : -EIO;
    }
    return virt_asb_synic_inject(VIRT_MACHINE(qdev_get_machine()),
                                cpu->cpu_index, intid) ? 0 : -EINVAL;
}

typedef struct AsbSynicTimer {
    CPUState *cpu;
    QEMUTimer *timer;
    uint64_t config, count, deadline, expiration;
    unsigned index;
    bool pending, queued;
} AsbSynicTimer;

typedef struct AsbSynicTimers {
    AsbSynicTimer timers[4];
} AsbSynicTimers;

static uint64_t reference_time(void)
{
    return asb_hvf_reference_time();
}

static void stimer_deliver(CPUState *cpu, run_on_cpu_data data)
{
    BQL_LOCK_GUARD();
    AsbSynicTimer *t = data.host_ptr;
    struct hyperv_message message = {0};
    t->queued = false;
    if (!t->pending) {
        return;
    }
    if (t->config & STIMER_DIRECT) {
        unsigned intid = (t->config >> 4) & 31;
        int result = private_irq(cpu, intid);
        if (!result) {
            t->pending = false;
        }
        trace_hvf_gpupv_stimer_direct(cpu->cpu_index, t->index, intid, result);
        return;
    }
    message.header.message_type = cpu_to_le32(0x80000010);
    message.header.payload_size = 24;
    stl_le_p(message.payload, t->index);
    stq_le_p(message.payload + 8, t->expiration);
    stq_le_p(message.payload + 16, reference_time());
    unsigned sint = (t->config >> 16) & 15;
    int result = hyperv_synic_post_message(cpu, sint, &message);
    if (!result) {
        t->pending = false;
    }
    trace_hvf_gpupv_stimer_delivery(cpu->cpu_index, t->index, sint, result);
}

static void stimer_queue(AsbSynicTimer *t)
{
    if (t->pending && !t->queued) {
        t->queued = true;
        async_run_on_cpu(t->cpu, stimer_deliver, RUN_ON_CPU_HOST_PTR(t));
    }
}

static void stimer_retry(CPUState *cpu)
{
    AsbSynicTimers *timers = cpu->accel->asb_synic_timers;
    if (timers) {
        for (unsigned i = 0; i < 4; i++) {
            stimer_queue(&timers->timers[i]);
        }
    }
}

static void stimer_schedule(AsbSynicTimer *t)
{
    /* Translate the guest's absolute reference-clock deadline into a relative
     * QEMU timer interval. The HVF reference page and TimeRefCount use the
     * pause-adjusted hardware counter; QEMU_CLOCK_VIRTUAL has its own origin.
     * Scheduling the guest deadline directly in the latter clock can deliver
     * interrupts before the guest's clock reaches the requested time. */
    uint64_t now = reference_time();
    int64_t virtual_now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t remaining = t->deadline > now ? t->deadline - now : 0;
    uint64_t limit = (INT64_MAX - virtual_now) / 100;
    timer_mod_ns(t->timer, virtual_now + MIN(remaining, limit) * 100);
    trace_hvf_gpupv_stimer_clock(t->cpu->cpu_index, t->index, t->config,
                                t->deadline, now, virtual_now / 100);
}

static void stimer_fire(void *opaque)
{
    AsbSynicTimer *t = opaque;
    uint64_t now = reference_time();
    if (!(t->config & STIMER_ENABLE) || !t->count) {
        return;
    }
    if (now < t->deadline) {
        stimer_schedule(t);
        return;
    }
    /* Coalesce delayed periodic expirations; retain the oldest pending one. */
    if (!t->pending) {
        t->expiration = t->deadline;
        t->pending = true;
    }
    stimer_queue(t);
    if (t->config & STIMER_PERIODIC) {
        uint64_t remainder = (now - t->deadline) % t->count;
        uint64_t delta = t->count - remainder;
        t->deadline = now > UINT64_MAX - delta ? UINT64_MAX : now + delta;
        stimer_schedule(t);
    } else {
        t->config &= ~STIMER_ENABLE;
    }
}

static void stimer_restart(AsbSynicTimer *t)
{
    timer_del(t->timer);
    t->pending = false;
    if (!(t->config & STIMER_ENABLE)) {
        return;
    }
    if (!(t->config & STIMER_DIRECT) && !((t->config >> 16) & 15)) {
        t->config &= ~STIMER_ENABLE;
        return;
    }
    if (!t->count) {
        return;
    }
    uint64_t now = reference_time();
    t->deadline = t->count;
    if (t->config & STIMER_PERIODIC) {
        t->deadline = now > UINT64_MAX - t->count ? UINT64_MAX : now + t->count;
    }
    stimer_schedule(t);
}

static bool stimer_write(CPUState *cpu, uint32_t reg, uint64_t value)
{
    AsbSynicTimer *t = &cpu->accel->asb_synic_timers->timers[(reg - 0xb0000) / 2];
    if (!(reg & 1)) {
        if (value & ~STIMER_VALID) {
            return false;
        }
        t->config = value;
    } else {
        t->count = value;
        if (!value) {
            t->config &= ~STIMER_ENABLE;
        } else if (t->config & STIMER_AUTOENABLE) {
            t->config |= STIMER_ENABLE;
        }
    }
    stimer_restart(t);
    return true;
}

static void asb_synic_native_irq(CPUState *cpu, run_on_cpu_data data)
{
    BQL_LOCK_GUARD();
    unsigned sint = data.host_int;
    AccelCPUState *state = cpu->accel;
    if (!(state->asb_synic_control & 1) ||
        (state->asb_synic_sints[sint] & (SINT_MASKED | SINT_POLLING))) {
        return;
    }
    unsigned intid = state->asb_synic_sints[sint] & 31;
    /* Apple's redistributor API must run on the owning vCPU thread. */
    hv_return_t result = hv_gic_set_redistributor_reg(state->fd,
        HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0, UINT64_C(1) << intid);
    if (trace_event_get_state(TRACE_HVF_GPUPV_SYNIC_GIC)) {
        uint64_t enabled = 0, pending = 0, group = 0;
        hv_gic_get_redistributor_reg(state->fd,
            HV_GIC_REDISTRIBUTOR_REG_GICR_ISENABLER0, &enabled);
        hv_gic_get_redistributor_reg(state->fd,
            HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0, &pending);
        hv_gic_get_redistributor_reg(state->fd,
            HV_GIC_REDISTRIBUTOR_REG_GICR_IGROUPR0, &group);
        trace_hvf_gpupv_synic_gic(cpu->cpu_index, enabled, pending, group);
    }
    if (result != HV_SUCCESS) {
        error_report("SynIC native interrupt failed: cpu=%u sint=%u status=0x%x",
                     cpu->cpu_index, sint, result);
    }
    trace_hvf_gpupv_synic_native_irq(cpu->cpu_index, sint, intid, result);
}

static int asb_synic_inject(CPUState *cpu, uint32_t sint)
{
    BQL_LOCK_GUARD();
    VirtMachineState *vms = VIRT_MACHINE(qdev_get_machine());
    AccelCPUState *state = cpu->accel;
    if (sint >= 16 || !(state->asb_synic_control & 1) ||
        (state->asb_synic_sints[sint] & (SINT_MASKED | SINT_POLLING))) {
        return 0; /* Message/event memory remains pending while masked. */
    }
    unsigned vector = state->asb_synic_sints[sint] & 0x1f;
    smp_wmb(); /* Publish message/event memory before the native interrupt. */
    if (hvf_irqchip_in_kernel()) {
        if (qemu_cpu_is_self(cpu)) {
            asb_synic_native_irq(cpu, RUN_ON_CPU_HOST_INT(sint));
        } else {
            async_run_on_cpu(cpu, asb_synic_native_irq, RUN_ON_CPU_HOST_INT(sint));
        }
    } else if (!virt_asb_synic_inject(vms, cpu->cpu_index, vector)) {
        return -EINVAL;
    }
    trace_hvf_gpupv_synic_irq(cpu->cpu_index, sint, vector);
    return 0;
}

static void update(CPUState *cpu)
{
    AccelCPUState *s = cpu->accel;
    hyperv_synic_update(cpu, s->asb_synic_control & 1,
        s->asb_synic_message_page & 1 ? PAGE_GPA(s->asb_synic_message_page) : 0,
        s->asb_synic_event_page & 1 ? PAGE_GPA(s->asb_synic_event_page) : 0);
    if (s->asb_synic_control & 1) {
        for (unsigned sint = 0; sint < 16; sint++) {
            if (hyperv_synic_sint_pending(cpu, sint)) {
                asb_synic_inject(cpu, sint);
            }
        }
        stimer_retry(cpu);
    }
}

/* Validate before changing a mapping. Distinct per-VP pages cannot alias;
 * exclude MMIO, ROM and ivshmem so a malformed request cannot overlay them. */
static bool valid_page(CPUState *cpu, uint32_t reg, uint64_t value)
{
    if (value & 0xffe) {
        return false;
    }
    if (!(value & 1)) {
        return true;
    }
    uint64_t page = PAGE_GPA(value);
    CPUState *other;
    CPU_FOREACH(other) {
        AccelCPUState *s = other->accel;
        if (!s) {
            continue;
        }
        uint64_t controls[] = {s->asb_synic_event_page, s->asb_synic_message_page};
        for (unsigned i = 0; i < ARRAY_SIZE(controls); i++) {
            if (other == cpu && reg == 0xa0012 + i) {
                continue;
            }
            if ((controls[i] & 1) && PAGE_GPA(controls[i]) == page) {
                return false;
            }
        }
    }
    hwaddr translated, length = 4096;
    WITH_RCU_READ_LOCK_GUARD() {
        MemoryRegion *mr = address_space_translate(&address_space_memory, page,
            &translated, &length, true, MEMTXATTRS_UNSPECIFIED);
        if (length < 4096 || !memory_region_is_ram(mr) ||
            memory_region_is_rom(mr) || memory_region_is_ram_device(mr)) {
            return false;
        }
    }
    return true;
}

bool asb_synic_read(CPUState *cpu, uint32_t reg, uint64_t *value)
{
    BQL_LOCK_GUARD();
    AccelCPUState *s = cpu->accel;
    if (reg >= 0xb0000 && reg <= 0xb0007) {
        AsbSynicTimer *t = &s->asb_synic_timers->timers[(reg - 0xb0000) / 2];
        *value = reg & 1 ? t->count : t->config;
        return true;
    }
    if (reg >= 0xa0000 && reg <= 0xa000f) {
        *value = s->asb_synic_sints[reg - 0xa0000];
        return true;
    }
    switch (reg) {
    case 0xa0010: *value = s->asb_synic_control; return true;
    case 0xa0011: *value = 1; return true;
    case 0xa0012: *value = s->asb_synic_event_page; return true;
    case 0xa0013: *value = s->asb_synic_message_page; return true;
    case 0xa0014: *value = 0; return true;
    default: return false;
    }
}

bool asb_synic_write(CPUState *cpu, uint32_t reg, uint64_t value)
{
    BQL_LOCK_GUARD();
    AccelCPUState *s = cpu->accel;
    if (reg >= 0xb0000 && reg <= 0xb0007) {
        if (!stimer_write(cpu, reg, value)) {
            return false;
        }
    } else if (reg >= 0xa0000 && reg <= 0xa000f) {
        if (value & ~SINT_VALID) {
            return false;
        }
        s->asb_synic_sints[reg - 0xa0000] = value;
    } else if (reg == 0xa0010 && value <= 1) {
        s->asb_synic_control = value;
    } else if (reg == 0xa0012 && valid_page(cpu, reg, value)) {
        s->asb_synic_event_page = value;
    } else if (reg == 0xa0013 && valid_page(cpu, reg, value)) {
        s->asb_synic_message_page = value;
    } else if (reg == 0xa0014 && value == 0) {
        hyperv_synic_eom(cpu);
    } else {
        return false;
    }
    update(cpu);
    trace_hvf_gpupv_synic_register(cpu->cpu_index, reg, value);
    return true;
}

uint16_t asb_synic_hcall(uint64_t control, const uint64_t *args)
{
    BQL_LOCK_GUARD();
    if (control & ~UINT64_C(0x1ffff)) {
        return HV_STATUS_INVALID_HYPERCALL_INPUT;
    }
    bool fast = control & 0x10000;
    if ((control & 0xffff) == HV_SIGNAL_EVENT) {
        return hyperv_hcall_signal_event(args[0], fast);
    }
    struct hyperv_post_message_input message = {0};
    if (fast) {
        for (unsigned i = 0; i < 16; i++) {
            stq_le_p((uint8_t *)&message + 8 * i, args[i]);
        }
        if (message.payload_size > 112) {
            return HV_STATUS_INVALID_HYPERCALL_INPUT;
        }
    } else {
        if ((args[0] & 7) || (args[0] & 0xfff) > 4096 - sizeof(message)) {
            return HV_STATUS_INVALID_ALIGNMENT;
        }
        if (address_space_read(&address_space_memory, args[0],
            MEMTXATTRS_UNSPECIFIED, &message, sizeof(message)) != MEMTX_OK) {
            return HV_STATUS_INVALID_PARAMETER;
        }
    }
    /* WinHv leaves the alignment word after connection_id uninitialized. */
    if (message.connection_id & ~HV_CONNECTION_ID_MASK) {
        return HV_STATUS_INVALID_PARAMETER;
    }
    uint16_t status = hyperv_hcall_post_message_data(&message);
    trace_hvf_gpupv_synic_post(message.connection_id, message.message_type,
        message.payload_size, message._reserved, ldl_le_p(message.payload), status);
    return status;
}

void asb_synic_reset(VirtMachineState *vms)
{
    CPUState *cpu;
    VMBusBridge *bridge = vmbus_bridge_find();
    if (bridge) {
        device_cold_reset(DEVICE(bridge));
    }
    CPU_FOREACH(cpu) {
        AccelCPUState *s = cpu->accel;
        if (!s) {
            continue;
        }
        s->asb_synic_control = 0;
        s->asb_synic_message_page = 0;
        s->asb_synic_event_page = 0;
        s->asb_native_irq_audits = 0;
        if (s->asb_synic_timers) {
            for (unsigned i = 0; i < 4; i++) {
                AsbSynicTimer *t = &s->asb_synic_timers->timers[i];
                timer_del(t->timer);
                t->config = t->count = t->deadline = t->expiration = 0;
                t->pending = false;
            }
        }
        for (unsigned i = 0; i < 16; i++) {
            s->asb_synic_sints[i] = SINT_MASKED;
        }
        if (hyperv_is_synic_present(cpu)) {
            hyperv_synic_reset(cpu);
        }
    }
}

void asb_synic_init(VirtMachineState *vms)
{
    CPUState *cpu;
    if (!vms->asb_hyperv_probe || !vms->asb_hyperv_arm64_init_probe ||
        !vms->asb_vmbus_probe) {
        error_report("SynIC lab requires Hyper-V core and the VMBus ACPI node");
        exit(EXIT_FAILURE);
    }
    hyperv_set_sint_irq_handler(asb_synic_inject);
    CPU_FOREACH(cpu) {
        hyperv_synic_add(cpu);
        AsbSynicTimers *timers = g_new0(AsbSynicTimers, 1);
        cpu->accel->asb_synic_timers = timers;
        for (unsigned i = 0; i < 4; i++) {
            AsbSynicTimer *t = &timers->timers[i];
            t->cpu = cpu;
            t->index = i;
            t->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, stimer_fire, t);
        }
    }
    asb_synic_reset(vms);
    DeviceState *bridge = sysbus_create_simple(TYPE_VMBUS_BRIDGE, -1, NULL);
    if (vms->asb_gpupv_channels) {
        if (!vms->asb_hyperv_native_hal_probe) {
            error_report("GPU-PV host channels require the native HAL lab profile");
            exit(EXIT_FAILURE);
        }
        asb_gpupv_create(VMBUS_BRIDGE(bridge)->bus, OBJECT(vms),
                         vms->asb_gpupv_vpci);
    }
}
