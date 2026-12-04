//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/*
 * pmu.cpp — x86_64 架构 PMU 最小封装 (Tier 0)
 *
 * 目标不是做一个 perf 子系统，而是给调度器提供比 RIP 差分更可靠的
 * 进度信号：退休指令数。固定功能计数器 0 在 Intel/AMD 上由
 * IA32_FIXED_CTR0 暴露（CPUID.0AH 报告），只需三个 MSR：
 *
 *   IA32_FIXED_CTR_CTRL (0x38D)      使能 counter 0 的 OS/User 计数
 *   IA32_PERF_GLOBAL_CTRL (0x38F)    bit32 打开 fixed counter 0
 *   IA32_FIXED_CTR0 (0x309)          48-bit 退休指令计数
 *
 * 计数器每逻辑 CPU 独立。调度器在 dispatch 时快照、switch-out 时读
 * 差值，因此线程在同一个核的一个 slice 内不会跨计数器。
 *
 * 不可用路径：CPUID 版本 0 / 无固定计数器 / 自检 delta=0（部分
 * 虚拟化或 TCG 环境只暴露 CPUID 不实现计数）。此时 available=0，
 * 所有读接口返回 0，调度器回退 RIP 差分，绝不写不存在的 MSR。
 *
 * 注意：计数器会把中断处理、内核路径的指令也计入当前线程的差值；
 * 这是进度信号的已知偏差（与 RIP 方案同源），文档里明确标注。
 */
#include <arch/x86_64/pmu/pmu.h>
#include <arch/x86_64/smp/smp.h>
#include <atomic/atomic.h>
#include <klib/kio.h>
#include <klib/kprintf.h>
#include <pdef.h>

#define IA32_FIXED_CTR_CTRL       0x38D
#define IA32_PERF_GLOBAL_OVF_CTRL 0x390
#define IA32_PERF_GLOBAL_CTRL     0x38F
#define IA32_FIXED_CTR0           0x309

/* 固定计数器 0：bit0 = OS, bit1 = User, bit2 = ANY, bit3 = PMI */
#define FIXED_CTR0_OS_USER 0x3ULL
/* PERF_GLOBAL_CTRL: bit32 = fixed counter 0 enable */
#define GLOBAL_FIXED_CTR0  (1ULL << 32)

/* ---- 异常安全的 MSR 访问 ---------------------------------------------
 * 无效 MSR 会在 rdmsr/wrmsr 上触发 #GP。这里在指令前/后放全局标签，
 * idt.cpp 的 #GP 处理器识别标签地址后把 RIP 改到 resume 标签并置
 * fault flag —— 内核不再 hcf。用于真机 CPUID 误报/虚拟化不实现 MSR
 * 的场景；QEMU 也会用它自检（sched_ctl op24 + hw 启动探针）。 */
volatile uint32_t g_pmu_msr_fault_flag[MAX_CPU];

extern "C" {
void pmu_msr_rd_fault_label(void);
void pmu_msr_rd_resume_label(void);
void pmu_msr_wr_fault_label(void);
void pmu_msr_wr_resume_label(void);
}

__attribute__((noinline)) static uint64_t pmu_msr_rd_stub(uint32_t msr)
{
    uint64_t val;
    __asm__ __volatile__(
        ".globl pmu_msr_rd_fault_label\n"
        "pmu_msr_rd_fault_label:\n\t"
        "rdmsr\n\t"
        ".globl pmu_msr_rd_resume_label\n"
        "pmu_msr_rd_resume_label:\n\t"
        "shlq $32, %%rdx\n\t"
        "orq %%rdx, %%rax\n\t"
        : "=a"(val)
        : "c"(msr)
        : "rdx", "memory");
    return val;
}

__attribute__((noinline)) static void pmu_msr_wr_stub(uint32_t msr,
                                                      uint32_t lo, uint32_t hi)
{
    __asm__ __volatile__(
        ".globl pmu_msr_wr_fault_label\n"
        "pmu_msr_wr_fault_label:\n\t"
        "wrmsr\n\t"
        ".globl pmu_msr_wr_resume_label\n"
        "pmu_msr_wr_resume_label:\n\t"
        "nop\n\t"
        :: "c"(msr), "a"(lo), "d"(hi) : "memory");
}

static inline uint32_t pmu_cpu_index(void)
{
    cpu_t *c = this_cpu();
    return (c && c->id < MAX_CPU) ? c->id : 0u;
}

bool PmuMsrReadSafe(uint32_t msr, uint64_t *out)
{
    uint32_t id = pmu_cpu_index();
    __atomic_store_n(&g_pmu_msr_fault_flag[id], 0u, __ATOMIC_RELAXED);
    uint64_t v = pmu_msr_rd_stub(msr);
    if (__atomic_load_n(&g_pmu_msr_fault_flag[id], __ATOMIC_ACQUIRE))
        return false;
    if (out)
        *out = v;
    return true;
}

bool PmuMsrWriteSafe(uint32_t msr, uint64_t value)
{
    uint32_t id = pmu_cpu_index();
    __atomic_store_n(&g_pmu_msr_fault_flag[id], 0u, __ATOMIC_RELAXED);
    pmu_msr_wr_stub(msr, (uint32_t)value, (uint32_t)(value >> 32));
    return __atomic_load_n(&g_pmu_msr_fault_flag[id], __ATOMIC_ACQUIRE) == 0u;
}

static pmu_info_t g_pmu;
static uint8_t g_pmu_cpu_ready[MAX_CPU];

static inline bool pmu_program_this_cpu(void)
{
    /* 清 overflow 状态：只清本机实际存在的 fixed 计数器位
       （不能假设永远是 3 个）。全部走异常安全路径。 */
    uint32_t nf = g_pmu.num_fixed;
    uint64_t ovf_mask = (nf >= 4u) ? 0xFULL : ((1ULL << nf) - 1ULL);
    if (!PmuMsrWriteSafe(IA32_PERF_GLOBAL_OVF_CTRL, ovf_mask))
        return false;
    if (!PmuMsrWriteSafe(IA32_FIXED_CTR_CTRL, FIXED_CTR0_OS_USER))
        return false;
    uint64_t global = 0;
    if (!PmuMsrReadSafe(IA32_PERF_GLOBAL_CTRL, &global))
        return false;
    global |= GLOBAL_FIXED_CTR0;
    if (!PmuMsrWriteSafe(IA32_PERF_GLOBAL_CTRL, global))
        return false;
    if (!PmuMsrWriteSafe(IA32_FIXED_CTR0, 0))
        return false;
    return true;
}

void PmuInitCpu(void)
{
    if (unlikely(!__atomic_load_n(&g_pmu.available, __ATOMIC_ACQUIRE)))
        return;

    cpu_t *cpu = this_cpu();
    uint32_t id = cpu ? cpu->id : 0u;
    if (unlikely(id >= MAX_CPU))
        return;
    if (likely(__atomic_load_n(&g_pmu_cpu_ready[id], __ATOMIC_ACQUIRE)))
        return;

    if (!pmu_program_this_cpu()) {
        __atomic_store_n(&g_pmu.msr_faulted, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pmu.available, 0u, __ATOMIC_RELEASE);
        kinfoln("[pmu] MSR programming faulted on cpu %u — disabled", id);
        return;
    }
    __atomic_store_n(&g_pmu_cpu_ready[id], 1u, __ATOMIC_RELEASE);
}

bool PmuAvailable(void)
{
    return __atomic_load_n(&g_pmu.available, __ATOMIC_ACQUIRE) != 0;
}

uint64_t PmuInstructions(void)
{
    if (unlikely(!__atomic_load_n(&g_pmu.available, __ATOMIC_ACQUIRE)))
        return 0;
    PmuInitCpu();
    if (unlikely(!__atomic_load_n(&g_pmu.available, __ATOMIC_ACQUIRE)))
        return 0;
    uint64_t v = 0;
    if (unlikely(!PmuMsrReadSafe(IA32_FIXED_CTR0, &v))) {
        __atomic_store_n(&g_pmu.msr_faulted, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pmu.available, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    return v;
}

uint64_t PmuSelfTest(void)
{
    if (unlikely(!__atomic_load_n(&g_pmu.available, __ATOMIC_ACQUIRE)))
        return 0;

    uint64_t before = 0, after = 0;
    if (unlikely(!PmuMsrReadSafe(IA32_FIXED_CTR0, &before))) {
        __atomic_store_n(&g_pmu.msr_faulted, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    volatile uint64_t acc = 0;
    for (uint32_t i = 0; i < 20000u; i++)
        acc = acc + (uint64_t)i;
    if (unlikely(!PmuMsrReadSafe(IA32_FIXED_CTR0, &after))) {
        __atomic_store_n(&g_pmu.msr_faulted, 1u, __ATOMIC_RELEASE);
        return 0;
    }

    /* 防止优化把循环删掉；acc 非零是循环确实执行过的旁证。
       差值按 48-bit 语义取模，避免窗口内恰好回绕时得到巨值。 */
    return (acc != 0) ? pmu_delta(before, after) : 0;
}

const pmu_info_t *PmuGetInfo(void)
{
    return &g_pmu;
}

void PmuInitBsp(void)
{
    /* CPUID.0AH 只是"硬件声称支持"；启用 MSR 前必须过三道门：
       1) 厂商 + max basic leaf（AMD 不用 0x0A；异常 hypervisor 可能回垃圾）
       2) 字段合理性（version/计数器数量/宽度，见 pmu_info_sane）
       3) 自检 delta > 0（CPUID 支持但虚拟化不计数时降级）
       任何一步失败都不碰 MSR —— 裸 wrmsr 在误报环境会 #GP 停机。 */
    uint32_t max_leaf = 0, vb = 0, vc = 0, vd = 0;
    cpuid(0u, 0u, &max_leaf, &vb, &vc, &vd);
    const bool is_intel = (vb == 0x756E6547u && vd == 0x49656E69u &&
                           vc == 0x6C65746Eu);   /* "GenuineIntel" */
    const bool is_amd = (vb == 0x68747541u && vd == 0x69746E65u &&
                         vc == 0x444D4163u);     /* "AuthenticAMD" */
    if (!is_intel) {
        kinfoln("[pmu] unavailable (vendor=%s regs=%08x/%08x/%08x max_leaf=%#x) "
                "— AUTO resolves to off",
                is_amd ? "AMD(architectural 0x0A not used)" : "unsupported",
                vb, vd, vc, max_leaf);
        return;
    }
    if (max_leaf < 0x0Au) {
        kinfoln("[pmu] unavailable (max basic leaf %#x < 0x0A) — AUTO resolves to off",
                max_leaf);
        return;
    }

    uint32_t a32 = 0, b32 = 0, c32 = 0, d32 = 0;
    if (!cpuid(0x0Au, 0u, &a32, &b32, &c32, &d32)) {
        kinfoln("[pmu] unavailable (CPUID.0AH not readable) — AUTO resolves to off");
        return;
    }

    pmu_decode_cpuid(a32, b32, d32, &g_pmu);
    g_pmu.available = 0;   /* 先按不可用处理，自检通过后再置 1 */

    if (!pmu_info_sane(&g_pmu)) {
        kinfoln("[pmu] unavailable (implausible CPUID.0AH decode: ver=%u gp=%u/%ub "
                "fixed=%u/%ub instr=%u) — AUTO resolves to off, explicit mode 2 "
                "falls back to RIP",
                (unsigned)g_pmu.version, (unsigned)g_pmu.num_gp,
                (unsigned)g_pmu.gp_width, (unsigned)g_pmu.num_fixed,
                (unsigned)g_pmu.fixed_width, (unsigned)g_pmu.fixed_instr);
        return;
    }

    __atomic_store_n(&g_pmu.advertised, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pmu.available, 1u, __ATOMIC_RELEASE);
    PmuInitCpu();

    uint64_t delta = PmuSelfTest();
    if (unlikely(delta == 0)) {
        /* CPUID 声明支持但实际不计数：不能把 0 当“没进展”喂给反馈，
         * 直接降级，避免所有线程被判成停滞。 */
        __atomic_store_n(&g_pmu.self_test_failed, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_pmu.available, 0u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_pmu.msr_faulted, __ATOMIC_ACQUIRE)) {
            kinfoln("[pmu] MSR access faulted (#GP caught) — disabled, "
                    "AUTO resolves to off");
        } else {
            kinfoln("[pmu] instructions-retired advertised but self-test delta=0 — disabled");
        }
        return;
    }

    kinfoln("[pmu] instructions-retired enabled: ver=%u gp=%u/%ub fixed=%u/%ub self-test delta=%llu",
            (unsigned)g_pmu.version, (unsigned)g_pmu.num_gp, (unsigned)g_pmu.gp_width,
            (unsigned)g_pmu.num_fixed, (unsigned)g_pmu.fixed_width,
            (unsigned long long)delta);
}

/* 诊断自检：对一个必然无效的 MSR 做 safe read/write。返回位掩码:
 * bit0 = read 被 #GP 捕获（期望 1），bit1 = write 被捕获（期望 1）。
 * 注意 QEMU/TCG 对未实现 MSR 可能静默忽略，此时返回 0 属预期；
 * 该路径的最终验证需要真机/会注入 #GP 的 VMM。 */
extern "C" uint32_t SchedCtlTestMsrSafe(void)
{
    uint64_t v = 0;
    bool rd_ok = PmuMsrReadSafe(0xDEAD0000u, &v);
    bool wr_ok = PmuMsrWriteSafe(0xDEAD0000u, 0);
    return (rd_ok ? 0u : 1u) | (wr_ok ? 0u : 2u);
}

/* 真机验证工具：随时触发一次 PMU 自检（返回退休指令增量，0 = 不可用/不计数）。 */
extern "C" uint64_t SchedCtlPmuSelfTest(void)
{
    return PmuSelfTest();
}

/* 每 CPU 的 lazy 初始化位图：真机上可确认所有 AP 都已编程 fixed counter。 */
extern "C" uint32_t SchedCtlPmuReadyBitmap(void)
{
    uint32_t bits = 0;
    for (uint32_t i = 0; i < MAX_CPU; i++)
        if (__atomic_load_n(&g_pmu_cpu_ready[i], __ATOMIC_ACQUIRE))
            bits |= (1u << i);
    return bits;
}
