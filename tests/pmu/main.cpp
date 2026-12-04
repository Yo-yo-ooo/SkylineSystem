// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT

// tests/pmu/main.cpp — CPUID.0AH (architectural PMU) 位域解码
// 目的: 没有真机/原版 TCG 不暴露 PMU 时, 验证"探测结果如何被解释"；
//       定制 TCG 的端到端计数验证见 docs/pmu.md。
// 覆盖: 无 PMU、只有通用计数器、有固定计数器但缺 instructions-retired、
//       完整支持、以及全部位域取最大值时的截断。
#include <cstdio>
#include <cstdint>
#include <arch/x86_64/pmu/pmu.h>

static int g_fail = 0;

static void check(bool ok, const char *what) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

int main() {
    printf("PMU CPUID.0AH decode test (host)\n");
    pmu_info_t p{};

    /* 1) 无架构 PMU: 版本 0 */
    pmu_decode_cpuid(0, 0, 0, &p);
    check(p.version == 0 && p.num_fixed == 0 && p.available == 0,
          "version 0 => unavailable");

    /* 2) 有版本/通用计数器, 但没有固定功能计数器 */
    pmu_decode_cpuid(0x00300401u, 0x000u, 0u, &p);
    check(p.version == 1 && p.num_gp == 4 && p.gp_width == 48 && p.available == 0,
          "no fixed counters => unavailable");

    /* 3) EDX 声明固定计数器, 但 EBX[1] 标记 instructions-retired 不可用 */
    pmu_decode_cpuid(0x00300401u, 0x002u, 0x603u, &p);
    check(p.num_fixed == 3 && p.fixed_width == 48 && p.fixed_instr == 0 && p.available == 0,
          "fixed counters without instr-retired => unavailable");

    /* 4) 完整支持: version=1 gp=4/48bit fixed=3/48bit instr=1 */
    pmu_decode_cpuid(0x00300401u, 0x000u, 0x603u, &p);
    check(p.version == 1 && p.num_gp == 4 && p.gp_width == 48 &&
          p.num_fixed == 3 && p.fixed_width == 48 && p.fixed_instr == 1 &&
          p.available == 1 && p.msr_faulted == 0,
          "full architectural PMU => available");
    check(pmu_info_sane(&p), "full architectural PMU passes sanity gate");

    /* 5) 位域边界: 所有字段取最大, 解码必须按定义宽度截断 */
    pmu_decode_cpuid(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, &p);
    check(p.version == 0xFF && p.num_gp == 0xFF && p.gp_width == 0xFF &&
          p.num_fixed == 0x1F && p.fixed_width == 0x7F && p.fixed_instr == 0 && p.available == 0,
          "bitfields mask to defined widths");
    check(!pmu_info_sane(&p), "all-0xFF decode is rejected by sanity gate");

    /* 回归: 固定计数器数量是偶数时, EDX bit0 仍是数量位而非特性位 */
    pmu_decode_cpuid(0x00300202u, 0u, (48u << 5) | 2u, &p);
    check(p.num_fixed == 2 && p.fixed_width == 48 && p.fixed_instr == 1 && p.available == 1,
          "even fixed-counter count still supports instructions retired");

    /* 6) 计数器差值: 正常 / 48-bit 回绕 / 复位异常 */
    check(pmu_delta(1000, 1500) == 500, "normal counter delta");
    const uint64_t last = PMU_CTR_MASK - 4;      /* 距回绕 5 条指令 */
    check(pmu_delta(last, 3) == 8, "48-bit wrap delta");
    check(pmu_delta_w(0xFFFFFFFEu, 3u, 32u) == 5u, "32-bit wrap delta (width-aware)");
    check(pmu_delta_w(1000u, 1500u, 0u) == 500u, "width 0 => plain subtraction");
    check(!pmu_delta_sane(pmu_delta(1000000000000ULL, 0ULL)),
          "counter reset (now < prev) is rejected as insane");
    check(pmu_delta_sane(500) && !pmu_delta_sane(1ULL << 41),
          "sanity bound rejects implausible delta");

    printf(g_fail ? "PMU TEST: FAIL (%d)\n" : "PMU TEST: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
