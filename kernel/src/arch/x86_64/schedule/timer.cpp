// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* 口径: Schedule::Sleep + 定时器轮 (tv1/tv2/tv3) 当前无调用者 ——
   全内核睡眠走 PIT::Sleep (忙等)。接活方案 = PIT::Sleep 改调本模块
   (真睡眠), 需先解引导期依赖 (PIT::Sleep 在调度器安装前被 e1000/
   xHCI 探测使用, 忙等语义在无调度器时必需)。列入路线图, 非死代码
   删除项。 */
#include <elf/elf.h>
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/interrupt/idt.h>
#include <arch/x86_64/smp/smp.h>
#include <arch/x86_64/schedule/syscall.h>
#include <arch/x86_64/vmm/vmm.h>
#include <arch/x86_64/simd/simd.h>
#include <klib/stallwatch.h>
#include <klib/algorithm/queue.h>
#include <klib/algorithm/art.h>
#include <atomic/atomic.h>
#include <arch/x86_64/pit/pit.h>
#include <arch/x86_64/lapic/lapic.h>

#define TIMER_MAX_TIMEOUT_MS (TV_SIZE * TV_SIZE * TV_SIZE)

extern volatile bool need_resched_flags[];
extern volatile uint64_t g_sched_preempt_tick;
extern void SchedAccountPreemptLatency(uint32_t cpu_id);

static void WakeupTimerThread(cpu_t* cpu, thread_t* t) {
    t->timer_bucket = nullptr; t->timer_next = nullptr; t->timer_prev = nullptr;
    if (t->state == THREAD_SLEEPING) {
        t->state = THREAD_RUNNING;
        Schedule::Internal::InsertToQueue(cpu, t);
        Schedule::TriggerPreempt(t);
    }
}

namespace Schedule {
    namespace Internal {
        void TimerRemove(thread_t* t) {
            if (t->timer_bucket == nullptr) return;
            if (t->timer_prev) t->timer_prev->timer_next = t->timer_next;
            else *t->timer_bucket = t->timer_next;
            if (t->timer_next) t->timer_next->timer_prev = t->timer_prev;
            t->timer_bucket = nullptr; t->timer_next = nullptr; t->timer_prev = nullptr;
        }

        void TimerAdd(cpu_t* cpu, thread_t* t, uint64_t expires, uint64_t now) {
            uint64_t delta = expires - now;
            t->timer_wakeup = expires; t->timer_next = nullptr; t->timer_prev = nullptr; t->timer_cpu = cpu->id;
            thread_t** bucket;
            if (delta < TV_SIZE) bucket = &cpu->tv1[expires & TV_MASK];
            else if (delta < (1ULL << (2 * TV_BITS))) bucket = &cpu->tv2[(expires >> TV_BITS) & TV_MASK];
            else bucket = &cpu->tv3[(expires >> (2 * TV_BITS)) & TV_MASK];
            if (*bucket) (*bucket)->timer_prev = t;
            t->timer_next = *bucket; t->timer_bucket = bucket; *bucket = t;
        }

        void TimerCascade(cpu_t* cpu, thread_t** tv, int idx, uint64_t now) {
            thread_t* t = tv[idx];
            tv[idx] = nullptr;
            while (t) {
                thread_t* next = t->timer_next;
                if (t->timer_wakeup <= now) WakeupTimerThread(cpu, t);
                else {
                    t->timer_bucket = nullptr; t->timer_next = nullptr; t->timer_prev = nullptr;
                    TimerAdd(cpu, t, t->timer_wakeup, now);
                }
                t = next;
            }
        }
    }

    void Sleep(uint64_t ms){
        if (ms == 0) return;
        while (ms > 0) {
            uint64_t chunk = ms;
            if (chunk >= TIMER_MAX_TIMEOUT_MS) chunk = TIMER_MAX_TIMEOUT_MS - 1;
            
            LAPIC::StopTimer();
            stall_note_timer_stop(4);
            thread_t* current = Schedule::this_thread();
            cpu_t* cpu = this_cpu();
            uint64_t now = PIT::FineMS();
            uint64_t expires = now + chunk;
            
            uint64_t rflags;
            asm volatile("pushfq\n\tcli\n\tpop %0" : "=r"(rflags) :: "memory");
            spinlock_lock(&cpu->sched_lock);
            if (expires <= now) current->state = THREAD_RUNNING;
            else {
                current->state = THREAD_SLEEPING;
                /* EEVDF 对齐: 出队时保存加权 lag (Linux update_entity_lag),
                   唤醒时由 calibrate_and_set_deadline 按 lag 放置 */
                uint64_t w = likely(current->weight) ? current->weight : 1024;
                current->vlag = (int64_t)(cpu->avg_vruntime - current->vruntime) * (int64_t)w;
                Schedule::Internal::TimerAdd(cpu, current, expires, now);
            }
            spinlock_unlock(&cpu->sched_lock);
            asm volatile("push %0\n\tpopfq" :: "r"(rflags) : "memory");

            if (expires > PIT::FineMS()) {
                Schedule::Yield();
            } else {
                /* 不 Yield 也必须恢复本核节拍：上面 StopTimer 已经停掉
                   LAPIC；若这里直接返回，该核会失去 SCHED_VEC 心跳
                   （实测出现过 CPU 心跳停滞 3~15s 的现场）。 */
                LAPIC::Oneshot(SCHED_VEC, cpu->lapic_ticks);
                stall_note_timer_armed();
            }
            ms -= chunk;
        }
    }

    /* 只推进本核定时器轮并唤醒到期线程，不做 resched/Yield。
       从 SCHED_VEC 的 Switch() 入口调用：AP 上的 PIT IRQ 不会来，
       原来轮子只在 BSP 的 PIT tick 里走 —— AP 上 Sleep() 的线程
       永远不会醒（用户态光标线程被 steal 到 AP 后就"卡死不动"）。 */
    void TimerTickWheels() {
        cpu_t *cpu = this_cpu();
        if (!cpu) return;
        uint64_t now = PIT::FineMS();
        if (now == cpu->timer_last_tick) return;
        if (cpu->timer_last_tick == 0 || cpu->timer_last_tick > now)
            cpu->timer_last_tick = now;

        uint64_t rflags;
        asm volatile("pushfq\n\tcli\n\tpop %0" : "=r"(rflags) :: "memory");
        spinlock_lock(&cpu->sched_lock);
        while (cpu->timer_last_tick < now) {
            cpu->timer_last_tick++;
            uint64_t tick = cpu->timer_last_tick;
            int idx1 = tick & TV_MASK;
            thread_t* t = cpu->tv1[idx1];
            cpu->tv1[idx1] = nullptr;
            while (t) {
                thread_t* next = t->timer_next;
                WakeupTimerThread(cpu, t);
                t = next;
            }
            if (idx1 == 0) {
                int idx2 = (tick >> TV_BITS) & TV_MASK;
                Schedule::Internal::TimerCascade(cpu, cpu->tv2, idx2, tick);
                if (idx2 == 0) {
                    int idx3 = (tick >> (2 * TV_BITS)) & TV_MASK;
                    Schedule::Internal::TimerCascade(cpu, cpu->tv3, idx3, tick);
                }
            }
        }
        spinlock_unlock(&cpu->sched_lock);

        asm volatile("push %0\n\tpopfq" :: "r"(rflags) : "memory");
    }

    /* 本核 tv1 里是否有等待中的睡眠线程（idle 据此决定是否 1ms 短睡）。 */
    bool TimerPending() {
        cpu_t *cpu = this_cpu();
        if (!cpu) return false;
        for (uint32_t i = 0; i < TV_SIZE; i++)
            if (cpu->tv1[i]) return true;
        return false;
    }

    void Tick() {
        TimerTickWheels();
        cpu_t *cpu = this_cpu();
        if (!cpu) return;
        if (__atomic_load_n(&need_resched_flags[cpu->id], __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&need_resched_flags[cpu->id], false, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g_sched_preempt_tick, 1u, __ATOMIC_RELAXED);
            SchedAccountPreemptLatency(cpu->id);
            Schedule::Yield();
        }
    }
}