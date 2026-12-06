//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * cpu_offline.cpp —— Tier0 下线掩码的**状态**与 LAPIC id 查询。
 *
 * 这里刻意不含任何 dosvm 语义：置位/清位的策略在
 * kernel/modules/x86_64/dosvm/offline_mask.cpp（Tier1）。内核镜像里不再有
 * dosvm_* 实现。
 * ==========================================================================*/
#include <arch/x86_64/smp/cpu_offline.h>

/* apic_id_to_logical[] 由 smp.cpp 维护：MAX_CPU*2 项，0xFF = 无效映射。 */
extern uint32_t apic_id_to_logical[MAX_CPU * 2];

volatile uint64_t g_cpu_offline_mask = 0;
volatile uint64_t g_cpu_offline_mask_hi = 0;

int smp_lapic_is_offline(uint32_t lapic_id) {
    /* apic_id_to_logical[] 是 MAX_CPU*2 项，0xFF = 无效映射；
       超界（例如 x2APIC 的大 id）一律当作"不离线"，宁可不拦也不能
       用越界下标读内存。 */
    if (lapic_id >= (uint32_t)(MAX_CPU * 2)) return 0;
    const uint32_t logical = apic_id_to_logical[lapic_id];
    if (logical == 0xFFu || logical >= (uint32_t)MAX_CPU) return 0;
    return cpu_is_offline(logical);
}
