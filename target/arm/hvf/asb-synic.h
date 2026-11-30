/* ARM64 HVF SynIC laboratory backend. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ASB_HVF_SYNIC_H
#define ASB_HVF_SYNIC_H
#include "hw/arm/virt.h"

/* Guest-visible partition reference clock in 100 ns units. */
uint64_t asb_hvf_reference_time(void);
void asb_synic_init(VirtMachineState *vms);
void asb_synic_reset(VirtMachineState *vms);
bool asb_synic_read(CPUState *cpu, uint32_t reg, uint64_t *value);
bool asb_synic_write(CPUState *cpu, uint32_t reg, uint64_t value);
uint16_t asb_synic_hcall(uint64_t control, const uint64_t *args);

#endif
