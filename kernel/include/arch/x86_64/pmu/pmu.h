//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x86_64 架构性能监控单元 (PMU) 最小封装。
 *
 * 只做一件事：把 "退休指令数" 变成调度器可用的每线程进度信号。
 * 计数器是 per-logical-CPU 的 IA32_FIXED_CTR0（固定功能计数器 0），
 * 程序化路径：
 *   CPUID.0AH 探测 -> IA32_FIXED_CTR_CTRL 使能 OS+User ->
 *   IA32_PERF_GLOBAL_CTRL 打开 fixed ctr0 -> 读 IA32_FIXED_CTR0。
 *
 * 不可用时（CPUID 版本 0、无固定计数器、或自检 delta=0，例如部分
 * 虚拟化/TCG 环境）所有读接口返回 0，调度器回退到 RIP 差分信号。
 */
typedef struct pmu_info {
    uint8_t version;       /* CPUID.0AH EAX[7:0] */
    uint8_t num_gp;        /* 通用计数器数量 */
    uint8_t gp_width;      /* 通用计数器位宽 */
    uint8_t num_fixed;     /* 固定功能计数器数量 */
    uint8_t fixed_width;   /* 固定功能计数器位宽 */
    uint8_t fixed_instr;   /* 固定计数器 0 (instructions retired) 支持 */
    uint8_t available;     /* 1 = 已启用且自检通过 */
    uint8_t advertised;    /* 1 = CPUID 通过厂商/字段合理性门控 */
    uint8_t self_test_failed; /* 1 = advertised 但自检 delta==0 被降级 */
    uint8_t msr_faulted;   /* 1 = 访问 MSR 触发 #GP，已被安全路径捕获 */
    uint8_t _pad;
} pmu_info_t;

/* 纯函数: 把 CPUID.0AH 的 EAX/EBX/EDX 解码进 pmu_info_t.
 * EDX[4:0]/EDX[12:5] 分别是固定计数器数量/位宽；EBX[1]=1 表示
 * instructions-retired 事件不可用（active-low），不能把这些字段读反。
 * available 只是"CPUID 声明支持"的初判；真正启用还要看 MSR 自检。
 * 放在头文件里是为了让宿主测试能直接验证位域解码，不需要链接内核。 */
static inline void pmu_decode_cpuid(uint32_t eax, uint32_t ebx, uint32_t edx,
                                    pmu_info_t *out)
{
    if (!out) return;
    out->version     = (uint8_t)(eax & 0xFFu);
    out->num_gp      = (uint8_t)((eax >> 8) & 0xFFu);
    out->gp_width    = (uint8_t)((eax >> 16) & 0xFFu);
    out->num_fixed   = (uint8_t)(edx & 0x1Fu);
    out->fixed_width = (uint8_t)((edx >> 5) & 0x7Fu);
    out->fixed_instr = (uint8_t)(out->num_fixed != 0 && (ebx & 0x2u) == 0);
    out->available   = (out->version != 0 && out->num_fixed != 0 &&
                        out->fixed_instr != 0) ? 1u : 0u;
    out->advertised  = 0;   /* 由 PmuInitBsp 的门控/自检填写 */
    out->self_test_failed = 0;
    out->msr_faulted = 0;
    out->_pad        = 0;
}

/* 真机安全门控：CPUID 解码只是"硬件声称支持"，启用 MSR 前还要确认
 * 字段在架构合理范围内。异常 hypervisor 返回全 1 时 available 也会是
 * 1，这里必须拒绝，否则裸 wrmsr 可能触发 #GP 停机。
 * 固定计数器宽度当前只接受 48（处理回绕的掩码按 48 硬编码）。 */
static inline bool pmu_info_sane(const pmu_info_t *p)
{
    if (!p)
        return false;
    return p->version >= 1u && p->version <= 6u &&
           p->num_gp <= 8u &&
           p->num_fixed >= 1u && p->num_fixed <= 4u &&
           p->fixed_width == 48u &&
           p->fixed_instr != 0u;
}

/* BSP 早期初始化：探测 + 编程 + 自检。幂等。 */
void PmuInitBsp(void);

/* 每 CPU 惰性初始化（AP 首次使用时调用）。幂等。 */
void PmuInitCpu(void);

bool PmuAvailable(void);

/* 当前 CPU 的退休指令累计值；不可用时返回 0。 */
uint64_t PmuInstructions(void);

/* 自检：跑一小段已知循环，返回计数器增量（0 = 不计数）。 */
uint64_t PmuSelfTest(void);

const pmu_info_t *PmuGetInfo(void);

/* 异常安全的 MSR 访问: 无效 MSR/虚拟化不实现时 #GP 会被例外表捕获并
 * 返回 false，而不是把内核打停机。真机启用 PMU 的前置安全网。 */
bool PmuMsrReadSafe(uint32_t msr, uint64_t *out);
bool PmuMsrWriteSafe(uint32_t msr, uint64_t value);

/* 计数器差值：固定功能计数器是 48-bit，回绕时先按 48-bit 掩码取模，
 * 再做 sanity 检查。为什么需要检查：CPU 复位/虚拟化迁移可能让计数器
 * 跳回 0，取模后会变成一个接近 2^48 的数；这种样本必须丢弃，不能
 * 当成“这个线程退休了 2^48 条指令”喂给反馈。 */
#define PMU_CTR_BITS 48
#define PMU_CTR_MASK ((1ULL << PMU_CTR_BITS) - 1ULL)

static inline uint64_t pmu_delta_w(uint64_t prev, uint64_t now, uint8_t width)
{
    if (width == 0u || width >= 64u)
        return now - prev;
    uint64_t mask = (1ULL << width) - 1ULL;
    return (now - prev) & mask;
}

static inline uint64_t pmu_delta(uint64_t prev, uint64_t now)
{
    return pmu_delta_w(prev, now, PMU_CTR_BITS);
}

/* 两个采样点之间 2^40 条指令已经远超任何合理 slice（~3GHz × 秒级），
 * 超过它一律按“计数器异常”丢弃。 */
#define PMU_MAX_SANE_DELTA (1ULL << 40)

static inline bool pmu_delta_sane(uint64_t delta)
{
    return delta <= PMU_MAX_SANE_DELTA;
}

#ifdef __cplusplus
}
#endif
