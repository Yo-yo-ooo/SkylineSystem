//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * platform_kernel.cpp —— kmod 平台抽象层的内核实现
 * ----------------------------------------------------------------------------
 * 只依赖内核公共设施：kmalloc/kfree、kprintf、PIT、中断开关、自旋锁。
 * 宿主测试使用 tests/kmod/host_platform.cpp 的替代实现（不编译本文件）。
 * ==========================================================================*/
#include <kmod/kmod_platform.h>

#include <stdarg.h>
#include <klib/klib.h>
#include <klib/kprintf.h>
#include <mem/heap.h>
#include <arch/x86_64/pit/pit.h>
#include <arch/x86_64/smp/smp.h>

extern "C" {

static volatile uint32_t g_kmod_lock_logs;

static inline uint64_t kmod_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* ---- kmod 锁持有者追踪 ------------------------------------------------
 * stallwatch 只能看到“锁在 kmod_lock_acquire 里被持有”，看不到是哪个
 * 调用者。这里给每把正在持有的 kmod 锁记录 (lock, cpu, caller, since)，
 * STALL 全景会打印出来，下一次锁停摆即可直接定位持锁代码路径。
 * 表很小、只在 acquire/release 时线性更新，不在热路径上。 */
#define KMOD_LOCK_TRACE_SLOTS 8
typedef struct {
    volatile uint64_t lock;
    volatile uint64_t caller;
    volatile uint64_t since;
    volatile uint32_t cpu;
    volatile uint32_t pad;
} kmod_lock_trace_t;
static kmod_lock_trace_t g_kmod_lock_trace[KMOD_LOCK_TRACE_SLOTS];

static void kmod_trace_acquire(volatile int32_t *lock, uint64_t caller)
{
    uint64_t key = (uint64_t)(uintptr_t)lock;
    uint64_t now = kmod_rdtsc();
    uint32_t cpu = this_cpu() ? this_cpu()->id : 0u;
    uint32_t slot = KMOD_LOCK_TRACE_SLOTS;
    for (uint32_t i = 0; i < KMOD_LOCK_TRACE_SLOTS; i++) {
        if (g_kmod_lock_trace[i].lock == key) {
            slot = i;
            break;
        }
        if (slot == KMOD_LOCK_TRACE_SLOTS &&
            g_kmod_lock_trace[i].lock == 0)
            slot = i;
    }
    if (slot >= KMOD_LOCK_TRACE_SLOTS)
        return;
    g_kmod_lock_trace[slot].caller = caller;
    g_kmod_lock_trace[slot].since = now;
    g_kmod_lock_trace[slot].cpu = cpu;
    g_kmod_lock_trace[slot].lock = key;
}

static void kmod_trace_release(volatile int32_t *lock)
{
    uint64_t key = (uint64_t)(uintptr_t)lock;
    for (uint32_t i = 0; i < KMOD_LOCK_TRACE_SLOTS; i++) {
        if (g_kmod_lock_trace[i].lock == key) {
            g_kmod_lock_trace[i].lock = 0;
            return;
        }
    }
}

extern "C" uint32_t KmodTraceHeldCount(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < KMOD_LOCK_TRACE_SLOTS; i++)
        if (g_kmod_lock_trace[i].lock != 0)
            n++;
    return n;
}

extern "C" void KmodTraceDumpHeldLocks(void)
{
    bool any = false;
    kerrorln("  kmod held-lock trace:");
    for (uint32_t i = 0; i < KMOD_LOCK_TRACE_SLOTS; i++) {
        if (g_kmod_lock_trace[i].lock == 0)
            continue;
        any = true;
        kerrorln("    lock=%p cpu=%u caller=%p age_tsc=%llu",
                 (void *)(uintptr_t)g_kmod_lock_trace[i].lock,
                 (unsigned)g_kmod_lock_trace[i].cpu,
                 (void *)(uintptr_t)g_kmod_lock_trace[i].caller,
                 (unsigned long long)(kmod_rdtsc() - g_kmod_lock_trace[i].since));
    }
    if (!any)
        kerrorln("    (none)");
}

void *kmod_alloc(uint64_t size)
{
    if (size == 0)
        return nullptr;
    /* 16 字节对齐足够满足 ELF 段的 sh_addralign（加载器内部再按段对齐切分）；
       模块代码和数据都在 HHDM 直接映射里，页属性 RW 且未置 NX（见 VMM::Init），
       因此加载后可直接执行 —— 这是"低隔离内核态"的既有事实，治理层用
       capability/审计/回滚补足可控性，而不是假装存在硬件隔离。 */
    return kmalloc_aligned(size, 16);
}

void kmod_free(void *ptr, uint64_t size)
{
    (void)size;
    if (ptr)
        kfree(ptr);
}

void kmod_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf_(fmt, ap);
    va_end(ap);
}

uint64_t kmod_uptime_ms(void)
{
    /* PIT 未初始化或 IRQ 尚未开启时 TicksSinceBoot 为 0：预算判定会读到 0，
       不会误判超时。真正的"init 卡死"由 stallwatch/看门狗在别处兜底。 */
    return PIT::TimeSinceBootMS();
}

void kmod_wait_ms(uint32_t ms)
{
    if (ms == 0u) {
        __asm__ volatile("pause" ::: "memory");
        return;
    }
    /* 引导期（interrupts disabled / 调度器未上线）：不能 PIT::Sleep（没有
       定时器中断推进等待队列）。此时用 PIT 单调毫秒忙等兜底；组件图/自检
       在 sti 之前单线程执行，等待窗口只可能来自 quiesce 排空且时长极短。 */
    if (!Interrupt::State()) {
        uint64_t deadline = PIT::MonotonicMS() + (uint64_t)ms;
        while (PIT::MonotonicMS() < deadline)
            __asm__ volatile("pause" ::: "memory");
        return;
    }
    /* 热替换/排空只在调度器已运行的线程上下文发生（引导期加载不做等待），
       所以这里可以直接用真睡眠；不要把本函数用于 bootstrap 上下文。 */
    PIT::Sleep((uint64_t)ms);
}

uint64_t kmod_lock_acquire(volatile int32_t *lock)
{
    bool was = Interrupt::SaveMask();
    /* 先观察忙锁：死锁时 spinlock_lock 永远不返回，只有这里能留下
     * "谁在等、等哪个地址、等多久"的现场。短等待零额外成本（一次
     * 原子读 + 分支）。 */
    uint64_t t0 = kmod_rdtsc();
    uint64_t ms0 = PIT::MonotonicMS();
    uint64_t spin = 0;
    bool logged = false;
    while (__atomic_load_n((int32_t *)lock, __ATOMIC_RELAXED) != 0) {
        __asm__ volatile("pause" ::: "memory");
        if (unlikely((++spin & 0x3ffu) == 0u) && !logged) {
            uint64_t el_ms = PIT::MonotonicMS() - ms0;
            if (el_ms > 20ull) {
                uint64_t us = (kmod_rdtsc() - t0) / 1000ull;
                uint32_t lg = __atomic_fetch_add(&g_kmod_lock_logs, 1u,
                                                 __ATOMIC_RELAXED);
                if (lg < 16u) {
                    cpu_t *c = this_cpu();
                    kerrorln("[kmod] lock spin %llu ms (~%llu kcyc) cpu=%d lock=%p caller=%p",
                             (unsigned long long)el_ms,
                             (unsigned long long)us,
                             c ? (int)c->id : -1,
                             (void *)lock,
                             __builtin_return_address(0));
                }
                logged = true;
            }
        }
    }
    spinlock_lock((int32_t *)lock);
    kmod_trace_acquire(lock, (uint64_t)(uintptr_t)__builtin_return_address(0));
    return was ? 1ull : 0ull;
}

void kmod_lock_release(volatile int32_t *lock, uint64_t flags)
{
    spinlock_unlock((int32_t *)lock);
    kmod_trace_release(lock);
    Interrupt::Restore(flags != 0ull);
}

uint32_t kmod_cpu_id(void)
{
    return this_cpu()->id;
}

} /* extern "C" */
