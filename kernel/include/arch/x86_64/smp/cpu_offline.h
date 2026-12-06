//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * cpu_offline.h —— Tier0「逻辑核已下线」掩码：状态 + 内联读路径。
 *
 * 某个 AP 会真的清 CR0.PG 进 real mode（dosvm 的 long->real->long 往返）。
 * 它一旦处在非 x64 窗口，任何按 64 位 IDT 语义投递的 IPI（SCHED_VEC /
 * TLB_FLUSH_VEC / ...）都会让它跳到一个不存在的 64 位 IDT 门 -> triple
 * fault -> 整机死。所以所有 IPI 发送路径、调度选核、TLB shootdown 都必须先
 * 查这个掩码。
 *
 * 分层（与 dosvm_contract.h 一致）：
 *   Tier0  本文件：掩码**状态** + 内联读 + LAPIC id 查询。零 dosvm 语义。
 *   Tier1  kernel/modules/x86_64/dosvm/：置位/清位**策略**与真正的往返。
 *
 * 掩码是两个字：位 N = 逻辑 cpu id N 已下线。id 0..63 在 g_cpu_offline_mask，
 * 64..127 在 g_cpu_offline_mask_hi —— MAX_CPU = 128，拆成两个字避免
 * 1ULL << >=64 的 UB 和位别名。
 *
 * 为什么状态留在 Tier0 而实现搬走：内核的 IPI/调度/TLB 路径必须能读到这个
 * 掩码，而 kmod 的符号方向是单向的（内核 .kout 导出 -> .ko 导入），内核不能
 * 反向引用模块符号 —— 把 dosvm_core_is_offline() 整个搬进 dosvm.ko 会让内核
 * 出现未定义符号。所以状态与读路径留在内核，**策略**搬进模块。读路径是内联
 * 的，比原先跨编译单元的 dosvm_core_is_offline() 调用还少一次 call。
 * ==========================================================================*/
#pragma once

#include <stdint.h>
#include <arch/x86_64/smp/smp.h>   /* MAX_CPU */

extern "C" {
/* 掩码状态。dosvm 模块直接对这两个字做原子置位/清位（见 offline_mask.cpp）。 */
extern volatile uint64_t g_cpu_offline_mask;      /* 逻辑 id 0..63   */
extern volatile uint64_t g_cpu_offline_mask_hi;   /* 逻辑 id 64..127 */

/* LAPIC 层按 lapic_id 查询（供 IPI 底层统一过滤；0xF0 专用向量放行）。 */
int smp_lapic_is_offline(uint32_t lapic_id);
}

/* 原子内建函数不接受带 volatile 限定的指针类型做泛型实参，统一在这里去掉
   限定；之后所有访问都走 __atomic_* 内建，编译器不会缓存旧值。 */
static inline uint64_t *cpu_offline_word(uint32_t cpu_id) {
    return (cpu_id < 64u) ? (uint64_t *)&g_cpu_offline_mask
                          : (uint64_t *)&g_cpu_offline_mask_hi;
}
static inline uint64_t cpu_offline_bit(uint32_t cpu_id) {
    return 1ULL << (cpu_id & 63u);
}

static inline int cpu_is_offline(uint32_t cpu_id) {
    if (cpu_id >= (uint32_t)MAX_CPU) return 0;
    return (__atomic_load_n(cpu_offline_word(cpu_id), __ATOMIC_ACQUIRE) &
            cpu_offline_bit(cpu_id)) ? 1 : 0;
}
