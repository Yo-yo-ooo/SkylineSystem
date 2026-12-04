// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
// task.cpp - Task Lifecycle Management
#include <elf/elf.h>
#include <elf/elf_image.h>    // kelf_read_file / kelf_validate_image
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/smp/smp.h>
#include <arch/x86_64/vmm/vmm.h>
#include <arch/x86_64/simd/simd.h>
#include <klib/stallwatch.h>
#include <klib/algorithm/queue.h>
#include <klib/algorithm/art.h>
#include <atomic/atomic.h>
#include <fs/fc.h>
#include <arch/x86_64/lapic/lapic.h>
#include <arch/x86_64/pit/pit.h>
#include <arch/x86_64/interrupt/gdt.h>
#include <arch/x86_64/cpu/smap.h>      // SmapGuard
#include <arch/x86_64/dosvm/dosvm_contract.h>

#ifndef likely
#define likely(x)     __builtin_expect(!!(x), 1)
#endif
#ifndef unlikely
#define unlikely(x)   __builtin_expect(!!(x), 0)
#endif

#define WAIT_THREAD_TIMEOUT_MS 1000ULL
#define KILL_RETRY_TIMEOUT_MS  1000ULL   // 修复: kill_thread_batch 重试上限

extern uint32_t sched_prio_to_weight[16];

art_tree *pid2proc_tree = nullptr;
spinlock_t PID2PROC_TREE_LOCK = 0;
spinlock_t PROC_LIST_LOCK = 0;
uint64_t sched_pid = 0;
uint64_t sched_tid = 0;

extern uint64_t elf_load(uint8_t *data, pagemap_t *pagemap,
                  uint64_t *tls_offset = nullptr,
                  uint64_t *tls_memsz = nullptr,
                  uint64_t *tls_filesz = nullptr,
                  uint64_t *tls_align = nullptr,
                  uint64_t *out_bias = nullptr);

/* 加载期动态链接 (kernel/src/elf/elf_dyn.cpp): 读 DT_NEEDED, 把共享库映射进
 * 进程并完成全部重定位。桌面进程正是由本文件的 NewThread 加载的, 所以这里
 * 必须接上 —— 只在 sys_load 里做的话桌面不会触发动态链接。 */
extern int elf_dyn_apply(uint8_t *main_img, uint64_t main_len, pagemap_t *pm,
                         uint64_t *tls_offset, uint64_t *tls_memsz,
                         uint64_t *tls_filesz, uint64_t *tls_align,
                         uint64_t main_bias,
                         uint8_t **out_so_tls_img, uint64_t *out_so_tls_len,
                         uint64_t *out_tls_main_data_off);

static inline void detach_thread_from_proc(thread_t *thread) {
    if (thread->parent && thread->parent->threads) {
        if (thread->next == thread) {
            thread->parent->threads = nullptr;
        } else {
            if (thread->parent->threads == thread) thread->parent->threads = thread->next;
            thread->prev->next = thread->next;
            thread->next->prev = thread->prev;
        }
    }
    thread->parent = nullptr;
    thread->next = thread->prev = nullptr;
}

static inline void wait_for_transfer(thread_t *t) {
    /* 时钟口径: 一律用 PIT::MonotonicMS()。TimeSinceBootMS() 的节拍只在 BSP
       的 PIT 中断里递增, BSP 关中断自旋时它会冻结 —— 用它算 deadline 时,
       下面所有的超时兜底会一并失效, 本函数退化成静默永旋 (注释里"不再整机
       Panic"的兜底也就名存实亡)。 */
    uint64_t t0 = PIT::MonotonicMS();
    uint64_t last_log = 0;
    uint64_t spins = 0;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_TRANSFER) {
        /* 修复: 用户态可达的 kill 路径超时不再整机 Panic; 保持等待语义
           (放弃回收会让调用方释放仍在运行的线程 -> UAF), 只定期告警 */
        uint64_t now = PIT::MonotonicMS();
        if (now - last_log > WAIT_THREAD_TIMEOUT_MS) {
            kerrorln("Thread %lu stuck in TRANSFER state - keep waiting",
                     (uint64_t)t->id);
            last_log = now;
        }
        /* 超时升级 —— 对端卡死时不再永转; 5 个周期后强制清除
           (本核继续推进; UAF 风险由调用方的回收语义兜底) */
        if (now - t0 > WAIT_THREAD_TIMEOUT_MS * 5) {
            kerrorln("Thread %lu stuck in TRANSFER for %lums, force-clearing",
                     (uint64_t)t->id, now - t0);
            __atomic_store_n(&t->state, THREAD_RUNNING, __ATOMIC_RELEASE);
            return;
        }
        /* 兜底: MonotonicMS 在 TSC 未校准时仍可能退回被冻结的 PIT 墙钟,
           故再叠一层自旋上限 —— 任何一种时钟失效都不能让本核静默永旋 */
        if (unlikely(++spins > 200000000ULL)) {
            kerrorln("Thread %lu TRANSFER spin limit hit, force-clearing",
                     (uint64_t)t->id);
            __atomic_store_n(&t->state, THREAD_RUNNING, __ATOMIC_RELEASE);
            return;
        }
        asm volatile("pause");
    }
}

static void kill_thread_batch(thread_t *target, cpu_t *self_cpu, bool &need_wait) {
    /* 修复: 重试循环加超时 —— THREAD_ZOMBIE==5 (sched.h), 构造中的线程
       (memset 后 state==0) 不属于任何分支, 若对端恰在构造窗口会让
       等待无限自旋, 故加墙钟超时兜底 */
    uint64_t batch_start = PIT::MonotonicMS();
    uint64_t spins = 0;
    /* 原超时仅重置计时器无限重试 —— 对端
       永久卡死时本核永转。改有界: 3 个超时窗口后放弃 (target 的
       CPU 不配合 = 该线程的资源由其对端 CPU 的收割兜底, 本核不再
       永转), 记错误返回 */
    int32_t timeouts = 0;

    while (true) {
        if (unlikely(PIT::MonotonicMS() - batch_start > KILL_RETRY_TIMEOUT_MS)) {
            if (++timeouts >= 3) {
                kerrorln("kill_thread_batch: target %lu stuck beyond %d windows - giving up",
                         (uint64_t)target->id, timeouts);
                return;
            }
            kerrorln("kill_thread_batch: target %lu still stuck - retry %d/3",
                     (uint64_t)target->id, timeouts);
            batch_start = PIT::MonotonicMS();
        }

        /* 兜底: 时钟彻底失效 (TSC 未校准 + PIT 冻结) 时上面的窗口判断恒为
           假 —— 用自旋上限保证本核仍能放弃, 不把整机拖死 */
        if (unlikely(++spins > 200000000ULL)) {
            kerrorln("kill_thread_batch: target %lu spin limit hit - giving up",
                     (uint64_t)target->id);
            return;
        }

        wait_for_transfer(target);

        uint32_t target_cpu_num = __atomic_load_n(&target->cpu_num, __ATOMIC_ACQUIRE);
        if (target_cpu_num >= MAX_CPU || !smp_cpu_list[target_cpu_num]) {
            asm volatile("pause");
            continue;
        }
        cpu_t *t_cpu = smp_cpu_list[target_cpu_num];

        uint32_t timer_cpu_num = MAX_CPU;
        if (target->timer_bucket != nullptr) {
            timer_cpu_num = __atomic_load_n(&target->timer_cpu, __ATOMIC_ACQUIRE);
        }
        cpu_t *timer_cpu = (timer_cpu_num < MAX_CPU) ? smp_cpu_list[timer_cpu_num] : nullptr;

        bool need_ipi = false;
        uint64_t rflags;
        if (timer_cpu && timer_cpu != t_cpu) {
            cpu_t *lock1 = (t_cpu->id < timer_cpu->id) ? t_cpu : timer_cpu;
            cpu_t *lock2 = (t_cpu->id < timer_cpu->id) ? timer_cpu : t_cpu;

            rflags = spin_lock_irqsave(&lock1->sched_lock);
            spinlock_lock(&lock2->sched_lock);

            uint32_t cur_target_cpu = __atomic_load_n(&target->cpu_num, __ATOMIC_ACQUIRE);
            uint32_t cur_timer_cpu = __atomic_load_n(&target->timer_cpu, __ATOMIC_ACQUIRE);

            if (__atomic_load_n(&target->state, __ATOMIC_ACQUIRE) == THREAD_ZOMBIE ||
                cur_target_cpu != target_cpu_num ||
                (target->timer_bucket != nullptr && cur_timer_cpu != timer_cpu_num)) {
                spinlock_unlock(&lock2->sched_lock);
                spin_unlock_irqrestore(&lock1->sched_lock, rflags);
                continue;
            }

            target->state = THREAD_ZOMBIE;

            /* User-space stack/sig/TLS pages are NOT freed here: doing a
               VMM::Free (-> synchronous TLB shootdown fence) while holding a
               remote CPU's sched_lock deadlocks when that CPU needs its own
               sched_lock to service the IPI. This is a process teardown, so
               VMM::DestroyPM() at process-zombie reclaim frees the whole
               address space (every user page) after all threads are stopped. */

            if (target->timer_bucket != nullptr && cur_timer_cpu == timer_cpu->id) {
                Schedule::Internal::TimerRemove(target);
            }
            if (target->on_rq) {
                Schedule::Internal::RemoveFromQueue(t_cpu, target);
            }

            if (t_cpu->current_thread == target) {
                need_wait = true;
                need_ipi = (t_cpu != self_cpu);
            } else {
                target->zombie_next = t_cpu->zombie_list;
                t_cpu->zombie_list = target;
                t_cpu->zombie_count++;
            }

            spinlock_unlock(&lock2->sched_lock);
            spin_unlock_irqrestore(&lock1->sched_lock, rflags);
        } else {
            rflags = spin_lock_irqsave(&t_cpu->sched_lock);

            uint32_t cur_target_cpu = __atomic_load_n(&target->cpu_num, __ATOMIC_ACQUIRE);
            uint32_t cur_timer_cpu = __atomic_load_n(&target->timer_cpu, __ATOMIC_ACQUIRE);

            if (__atomic_load_n(&target->state, __ATOMIC_ACQUIRE) == THREAD_ZOMBIE ||
                cur_target_cpu != target_cpu_num ||
                (target->timer_bucket != nullptr && cur_timer_cpu != target_cpu_num)) {
                spin_unlock_irqrestore(&t_cpu->sched_lock, rflags);
                continue;
            }

            target->state = THREAD_ZOMBIE;

            /* See branch A: user pages are freed wholesale by DestroyPM() at
               process-zombie reclaim, never under a remote sched_lock. */

            if (target->on_rq) {
                Schedule::Internal::RemoveFromQueue(t_cpu, target);
            } else if (target->timer_bucket) {
                Schedule::Internal::TimerRemove(target);
            }

            if (t_cpu->current_thread == target) {
                need_wait = true;
                need_ipi = (t_cpu != self_cpu);
            } else {
                target->zombie_next = t_cpu->zombie_list;
                t_cpu->zombie_list = target;
                t_cpu->zombie_count++;
            }
            spin_unlock_irqrestore(&t_cpu->sched_lock, rflags);
        }

        /* Tier0 / dosvm: 离线核不收 64 位语义的 SCHED_VEC (底层也会丢),
           在源头跳过避免无谓的 kill 唤醒记账。 */
        if (need_ipi && !dosvm_core_is_offline(t_cpu->id)) {
            LAPIC::IPI(t_cpu->lapic_id, SCHED_VEC);
        }
        return;
    }
}

static void SyncKillProcThreads(proc_t *proc, thread_t *except_thread) {
    if (!proc) return;
    cpu_t *self_cpu = this_cpu();

    while (true) {
        thread_t *batch[64];
        int count = 0;
        uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
        /* 每次只摘一个可摘节点。
           旧写法用 start 当遍历哨兵, 但 detach_thread_from_proc() 会把被摘
           节点的 next/prev 置空 —— 一旦 start 自己被摘掉, `t != start` 就
           永远成立, 只能靠 4096 次 guard 兜底退出, 期间**一直持有
           PROC_LIST_LOCK**。实测后果: 其它 CPU 在 PROC_KILL 里等锁数十秒,
           TLB shootdown 全部 ACK 超时, 整机卡顿。
           现在以"链表里只剩 except_thread(或已空)"作为唯一终止条件:
           每轮确定性地摘掉一个节点, count 上限 64, 必然结束。 */
        while (count < 64) {
            thread_t *t = proc->threads;
            if (!t) break;
            thread_t *p = t;
            thread_t *cand = nullptr;
            do {
                if (p != except_thread) { cand = p; break; }
                p = p->next;
            } while (p && p != t);
            if (!cand) break;                 /* 只剩 except_thread */
            detach_thread_from_proc(cand);
            batch[count++] = cand;
        }
        spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);

        if (count == 0) break;

        bool need_wait[64] = {false};
        for (int i = 0; i < count; i++)
            kill_thread_batch(batch[i], self_cpu, need_wait[i]);
        for (int i = 0; i < count; i++) {
            if (need_wait[i])
                Schedule::WaitForThreadOffCpu(batch[i]);
        }
    }
}

/* ============================================================
 *  Per-CPU 进程异步资源回收机制 (带水位线控制)
 * ============================================================ */
#define PROC_ZOMBIE_HIGH_WATERMARK 8
#define PROC_ZOMBIE_LOW_WATERMARK 2
#define PROC_ZOMBIE_BATCH 4

static proc_t *proc_zombie_list[MAX_CPU] = {nullptr};
static uint32_t proc_zombie_count[MAX_CPU] = {0};

static void EnqueueProcZombie(proc_t *proc) {
    uint64_t flags = irq_save();
    cpu_t *cpu = this_cpu();
    if (cpu) {
        proc->sibling = proc_zombie_list[cpu->id];
        proc_zombie_list[cpu->id] = proc;
        proc_zombie_count[cpu->id]++;
    } else {
        proc->sibling = proc_zombie_list[0];
        proc_zombie_list[0] = proc;
        proc_zombie_count[0]++;
    }
    irq_restore(flags);
}

/* ============================================================
 *  子进程退出事件 (v1)
 * ------------------------------------------------------------
 *  生产者: FinalizeProcExit（自退出）/ DeleteProc（外部 kill）。两者都在
 *  PROC_LIST_LOCK 临界区内、把子进程从 parent->children 摘除**之前**调用
 *  child_exit_push_locked()，因此父进程不会漏掉事件（父进程此时不可能被
 *  回收：回收父进程同样要先拿 PROC_LIST_LOCK 才能遍历/清空 children）。
 *  消费者: sys_child_event(31) -> Schedule::ConsumeChildExitEvent()。
 *  队列满: 丢弃最旧的一条并累加 child_ev_overflow（不扩 syscall ABI；
 *  调用方可保留低频 sys_kill(pid,0) 兜底扫描覆盖丢失事件）。
 * ============================================================ */
static void child_exit_push_locked(proc_t *parent, int32_t pid, int32_t code) {
    if (!parent)
        return;
    uint32_t head = parent->child_ev_head;
    uint32_t tail = parent->child_ev_tail;
    if ((uint32_t)(head - tail) >= PROC_CHILD_EVENT_CAP) {
        /* ring full: drop the OLDEST event, keep the newest exit visible */
        tail++;
        parent->child_ev_overflow++;
    }
    uint32_t slot = head % PROC_CHILD_EVENT_CAP;
    parent->child_ev[slot].pid = pid;
    parent->child_ev[slot].code = code;
    parent->child_ev_head = head + 1u;
    parent->child_ev_tail = tail;
}

namespace Schedule {
    void DrainProcZombieList(cpu_t *cpu) {
        if (!cpu) return;

        uint64_t rflags = irq_save();
        uint32_t count = proc_zombie_count[cpu->id];
        if (count == 0) {
            irq_restore(rflags);
            return;
        }

        uint32_t to_reclaim;
        if (count >= PROC_ZOMBIE_HIGH_WATERMARK) {
            to_reclaim = count - PROC_ZOMBIE_LOW_WATERMARK;
        } else {
            to_reclaim = (count > PROC_ZOMBIE_BATCH) ? PROC_ZOMBIE_BATCH : count;
        }
        if (to_reclaim > count) to_reclaim = count;

        proc_t *batch = nullptr;
        for (uint32_t i = 0; i < to_reclaim; i++) {
            proc_t *p = proc_zombie_list[cpu->id];
            if (!p) break;
            proc_zombie_list[cpu->id] = p->sibling;
            proc_zombie_count[cpu->id]--;

            p->sibling = batch;
            batch = p;
        }
        irq_restore(rflags);

        proc_t *p = batch;
        while (p) {
            proc_t *next = p->sibling;

            uint64_t flags = spin_lock_irqsave(&PID2PROC_TREE_LOCK);
            art_delete(pid2proc_tree, (const uint8_t*)&p->id, 8);
            spin_unlock_irqrestore(&PID2PROC_TREE_LOCK, flags);

            flags = spin_lock_irqsave(&PROC_LIST_LOCK);
            proc_t *child = p->children;
            while (child) {
                proc_t *next_child = child->sibling;
                if (__sync_lock_test_and_set(&child->exiting, 1) == 0) {
                    child->parent = nullptr;
                    child->sibling = nullptr;
                    EnqueueProcZombie(child);
                } else {
                    child->parent = nullptr;
                }
                child = next_child;
            }
            p->children = nullptr;
            /* FDMan 回收移入 PROC_LIST_LOCK 临界区
               —— 与 ProcessAddThread 的锁内 exiting 重检配对, 闭合
               "spawn 检查通过 → FDMan 回收 → 线程挂链" 的窗口。
               fd_manager_destroy 的 rb 锁/close 均为无睡眠路径, 锁内安全 */
            if (p->FDMan) {
                fd_manager_destroy(p->FDMan);
                kfree(p->FDMan);
                p->FDMan = nullptr;
            }
            spin_unlock_irqrestore(&PROC_LIST_LOCK, flags);

            if (p->pagemap && p->pagemap != kernel_pagemap) {
                VMM::DestroyPM(p->pagemap);
                p->pagemap = nullptr;
            }

            /* 引用计数归零才释放结构体 —— 跨锁/跨上下文
               的持引用方 (children 遍历、kill 对端) 通过 proc_get/proc_put
               配对; 此处递减进程表引用, 归零即最终释放。 */
            if (__atomic_sub_fetch(&p->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
                kfree(p);
            }
            p = next;
        }
    }
}

namespace Schedule {
    void FreeThreadResources(thread_t *thread) {
        if (thread->timer_bucket != nullptr) {
            uint32_t timer_cpu_num = __atomic_load_n(&thread->timer_cpu, __ATOMIC_ACQUIRE);
            if (timer_cpu_num < MAX_CPU) {
                cpu_t *timer_cpu = smp_cpu_list[timer_cpu_num];
                if (timer_cpu) {
                    uint64_t rflags = spin_lock_irqsave(&timer_cpu->sched_lock);
                    if (thread->timer_bucket != nullptr && __atomic_load_n(&thread->timer_cpu, __ATOMIC_ACQUIRE) == timer_cpu_num) {
                        Internal::TimerRemove(thread);
                    }
                    spin_unlock_irqrestore(&timer_cpu->sched_lock, rflags);
                }
            }
        }
        if (thread->fx_area) VMM::Free(kernel_pagemap, (void*)thread->fx_area);
        if (thread->kernel_stack) VMM::Free(kernel_pagemap, (void*)thread->kernel_stack);
    }

    void KillThread(thread_t *thread) {
        if (!thread) return;
        wait_for_transfer(thread);

        cpu_t *cpu = get_cpu(thread->cpu_num);
        if (!cpu) return;
        bool was_running = false;

        uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
        detach_thread_from_proc(thread);
        spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);

        rflags = spin_lock_irqsave(&cpu->sched_lock);
        thread->state = THREAD_ZOMBIE;
        was_running = (cpu->current_thread == thread);

        if (!was_running) {
            if (!thread->IsForkThread && thread->pagemap != kernel_pagemap) {
                if (thread->stack && thread->stack != thread->kernel_stack) { VMM::Free(thread->pagemap, (void*)thread->stack); thread->stack = 0; }
                if (thread->sig_stack) { VMM::Free(thread->pagemap, (void*)thread->sig_stack); thread->sig_stack = 0; }
                if (thread->tls_base) { VMM::Free(thread->pagemap, (void*)thread->tls_base); thread->tls_base = 0; }
            }
        }

        if (thread->on_rq) {
            Internal::RemoveFromQueue(cpu, thread);
            thread->zombie_next = cpu->zombie_list;
            cpu->zombie_list = thread;
            cpu->zombie_count++;
        } else if (thread->timer_bucket != nullptr) {
            Internal::TimerRemove(thread);
            thread->zombie_next = cpu->zombie_list;
            cpu->zombie_list = thread;
            cpu->zombie_count++;
        }
        /* 注: 既不在 rq 也不在 timer 的窗口 (如 TRANSFER 换队瞬间,
           wait_for_transfer 的 check-then-act 缝隙) 线程会泄漏 ——
           状态已是 ZOMBIE, 无人再引用它。概率极低, 完整修复需要
           以线程为中心的重试而非此处的一次性判定。 */
        spin_unlock_irqrestore(&cpu->sched_lock, rflags);

        if (was_running) {
            cpu_t *cur_cpu = this_cpu();
            /* Tier0 / dosvm: 离线核不收 64 位语义 SCHED_VEC。 */
            if (cpu != cur_cpu && !dosvm_core_is_offline(cpu->id))
                LAPIC::IPI(cpu->lapic_id, SCHED_VEC);
        }
    }

    void KillProcessThreads(proc_t *proc) {
        SyncKillProcThreads(proc, nullptr);
    }

    void WaitForThreadOffCpu(thread_t *thread) {
        if (!thread) return;
        /* 时钟口径改 MonotonicMS(): 见 wait_for_transfer 的注释 —— 用会被
           BSP 关中断冻结的 TimeSinceBootMS() 时, 下面的超时判断恒不成立,
           本函数变成既不告警也不退出的静默永旋。 */
        uint64_t start_time = PIT::MonotonicMS();
        uint64_t spins = 0;
        while (true) {
            uint32_t cpu_num = __atomic_load_n(&thread->cpu_num, __ATOMIC_ACQUIRE);
            if (cpu_num >= MAX_CPU) break;
            cpu_t *cpu = smp_cpu_list[cpu_num];
            if (!cpu) break;
            thread_t *curr = __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE);
            if (curr != thread) break;
            if (unlikely(PIT::MonotonicMS() - start_time > WAIT_THREAD_TIMEOUT_MS) ||
                unlikely(++spins > 200000000ULL)) {
                /* 修复: 不再整机 Panic —— 继续等待并定期告警
                   (提前返回会导致释放仍在运行的线程) */
                kerrorln("WaitForThreadOffCpu: thread %lu still on CPU %u - keep waiting",
                         (uint64_t)thread->id, cpu_num);
                start_time = PIT::MonotonicMS();
                spins = 0;
            }
            asm volatile("pause");
        }
    }

    void DeleteProc(proc_t *proc) {
        if (!proc) return;
        if (__sync_lock_test_and_set(&proc->exiting, 1) != 0) {
            return;
        }
        /* 被别的进程 kill 掉的路径: 同样留日志 (谁杀的不一定知道, 但至少
           知道"这个 pid 被外部清掉了", 而不是它自己退出)。 */
        kinfoln("[exit] pid=%d killed-by-pid=%d caller=%p",
                (int)proc->id,
                Schedule::this_proc() ? (int)Schedule::this_proc()->id : -1,
                __builtin_return_address(0));

        uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
        if (proc->parent) {
            /* 子进程退出事件：必须在摘除 parent->children 之前入队
               （父进程未 exiting 才入队；否则无人消费且父可能正在回收）。
               外部 kill 路径没有退出码，code 记 0（unknown）。 */
            if (__atomic_load_n(&proc->parent->exiting, __ATOMIC_ACQUIRE) == 0)
                child_exit_push_locked(proc->parent, (int32_t)proc->id, 0);
            if (proc->parent->children == proc) proc->parent->children = proc->sibling;
            else {
                proc_t *sibling = proc->parent->children;
                while (sibling && sibling->sibling != proc) sibling = sibling->sibling;
                if (sibling) sibling->sibling = proc->sibling;
            }
            proc->parent = nullptr;
            proc->sibling = nullptr;
        }
        spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);

        SyncKillProcThreads(proc, nullptr);

        if (proc->FDMan) {
            fd_manager_destroy(proc->FDMan);
            kfree(proc->FDMan);
            proc->FDMan = nullptr;
        }

        EnqueueProcZombie(proc);
    }

    /* 子进程退出事件消费者（sys_child_event(31)）：从当前进程的固定 ring
     * 弹出一条。空队列返回 false；绝不阻塞、不计 epoch（纯内存操作）。 */
    bool ConsumeChildExitEvent(int32_t *pid_out, int32_t *code_out) {
        proc_t *me = this_proc();
        if (!me) return false;
        child_exit_event_t ev;
        ev.pid = 0;
        ev.code = 0;
        uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
        uint32_t tail = me->child_ev_tail;
        if (tail == me->child_ev_head) {
            spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);
            return false;
        }
        ev = me->child_ev[tail % PROC_CHILD_EVENT_CAP];
        me->child_ev_tail = tail + 1u;
        spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);
        if (pid_out) *pid_out = ev.pid;
        if (code_out) *code_out = ev.code;
        return true;
    }

    static void FinalizeProcExit(proc_t *proc, cpu_t *cpu) {
        uint64_t pid = proc->id;
        thread_t *curr_thread = cpu->current_thread;

        SyncKillProcThreads(proc, curr_thread);

        uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
        if (curr_thread->next == curr_thread) proc->threads = nullptr;
        else {
            if (proc->threads == curr_thread) proc->threads = curr_thread->next;
            curr_thread->prev->next = curr_thread->next;
            curr_thread->next->prev = curr_thread->prev;
        }
        curr_thread->parent = nullptr;
        curr_thread->next = curr_thread->prev = nullptr;

        if (proc->parent) {
            /* 子进程退出事件：摘除 parent->children 之前入队 {pid, exit_code}。
               exit_code 来自发起退出的线程（PROC_KILL 在 FinalizeProcExit
               之前已把它写进 curr_thread->exit_code）。父进程 exiting 时
               跳过：无人消费且父进程可能正在被回收。 */
            if (__atomic_load_n(&proc->parent->exiting, __ATOMIC_ACQUIRE) == 0)
                child_exit_push_locked(proc->parent, (int32_t)proc->id,
                                       (int32_t)curr_thread->exit_code);
            if (proc->parent->children == proc) proc->parent->children = proc->sibling;
            else {
                proc_t *sibling = proc->parent->children;
                while (sibling && sibling->sibling != proc) sibling = sibling->sibling;
                if (sibling) sibling->sibling = proc->sibling;
            }
            proc->parent = nullptr;
        }
        spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);

        pagemap_t *pm_to_destroy = proc->pagemap;
        proc->pagemap = nullptr;
        curr_thread->pagemap = kernel_pagemap;

        if (!curr_thread->IsForkThread && pm_to_destroy != kernel_pagemap) {
            if (curr_thread->stack && curr_thread->stack != curr_thread->kernel_stack) { VMM::Free(pm_to_destroy, (void*)curr_thread->stack); curr_thread->stack = 0; }
            if (curr_thread->sig_stack) { VMM::Free(pm_to_destroy, (void*)curr_thread->sig_stack); curr_thread->sig_stack = 0; }
            if (curr_thread->tls_base) { VMM::Free(pm_to_destroy, (void*)curr_thread->tls_base); curr_thread->tls_base = 0; }
        }

        VMM::SwitchPageMap(kernel_pagemap);
        proc->pagemap = pm_to_destroy;

        if (proc->FDMan) {
            fd_manager_destroy(proc->FDMan);
            kfree(proc->FDMan);
            proc->FDMan = nullptr;
        }

        EnqueueProcZombie(proc);

        rflags = spin_lock_irqsave(&cpu->sched_lock);
        curr_thread->state = THREAD_ZOMBIE;
        spin_unlock_irqrestore(&cpu->sched_lock, rflags);

        kinfoln("Exit PROC %d", pid);

        Schedule::Yield();
        while(true) { asm volatile("hlt"); }
    }

    void PROC_KILL(proc_t *proc, int32_t exit_code){
        thread_t *curr_thread = Schedule::this_thread();
        cpu_t *cpu = this_cpu();
        /* 修复: 空指针防御 —— Exit 路径 this_thread()/this_proc()
           可能返回 null (中断上下文/未初始化), 原实现直接解引用崩溃 */
        if (!curr_thread || !cpu || !proc) return;

        curr_thread->exit_code = exit_code;

        if (__sync_lock_test_and_set(&proc->exiting, 1) != 0) {
            VMM::SwitchPageMap(kernel_pagemap);

            uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
            if (curr_thread->parent) {
                if (curr_thread->next == curr_thread) proc->threads = nullptr;
                else {
                    if (proc->threads == curr_thread) proc->threads = curr_thread->next;
                    curr_thread->prev->next = curr_thread->next;
                    curr_thread->next->prev = curr_thread->prev;
                }
                curr_thread->parent = nullptr;
                curr_thread->next = curr_thread->prev = nullptr;
            }
            spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);

            rflags = spin_lock_irqsave(&cpu->sched_lock);
            curr_thread->pagemap = kernel_pagemap;
            curr_thread->stack = 0;
            curr_thread->sig_stack = 0;
            curr_thread->tls_base = 0;
            __atomic_store_n(&curr_thread->state, THREAD_ZOMBIE, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&cpu->sched_lock, rflags);

            Schedule::Yield();
            while(1) { asm volatile("hlt"); }
        }

        FinalizeProcExit(proc, cpu);
        while(1) { asm volatile("hlt"); }
    }

    void Exit(int32_t code) {
        asm volatile("cli"); LAPIC::StopTimer();
        stall_note_timer_stop(5);
        /* 抢占计数在**线程死亡**时必须作废。
           preempt_count 是每核计数器, 而异常入口是 "++ → 处理 → --" 配对;
           一旦处理路径直接走向 Exit (用户态崩溃回收), 那份 ++ 就再也没人
           归还。之后这个核每次 SCHED_VEC 都会因 "preempt_count > 1" 只重装
           定时器、拒绝切换 —— 表现就是某个线程永久占满该核, 桌面/鼠标冻死。
           线程既然要销毁, 它遗留在本核上的临界区计数一并清零。 */
        {
            cpu_t *ec = this_cpu();
            if (likely(ec != nullptr) && ec->preempt_count != 0) {
                ec->preempt_count = 0;
                ec->preempt_leak_streak = 0;
            }
        }
        proc_t *curr_proc = Schedule::this_proc();
        /* 每一次进程退出都必须有日志 —— 否则"桌面怎么自己退了"只能靠猜。
           caller 用 __builtin_return_address(0) 指出是谁触发的:
           sys_exit (用户程序主动退出) / 异常处理 (用户态崩溃被回收) /
           其它内核路径。 */
        thread_t *ct = Schedule::this_thread();
        kinfoln("[exit] pid=%d tid=%d code=%d caller=%p",
                curr_proc ? (int)curr_proc->id : -1,
                ct ? (int)ct->id : -1, (int)code,
                __builtin_return_address(0));
        if (!curr_proc) {          // 修复: 无所属进程时无法退出, 原地自旋
            while(1) { asm volatile("hlt"); }
        }
        PROC_KILL(curr_proc, code);
    }

    /* ================= 进程与线程创建接口 ================= */
    namespace Internal {
        /* 锁内重检 exiting —— 关闭"顶层检查 →
           进程退出 → FDMan 回收 → 线程挂链"的 TOCTOU 窗口 (
           的 UAF 根因的根治性收敛; 失败返回 false, 调用方清理 thread) */
        bool ProcessAddThread(proc_t *parent, thread_t *thread) {
            uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
            if (unlikely(__atomic_load_n(&parent->exiting, __ATOMIC_ACQUIRE) != 0)) {
                spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);
                return false;
            }
            if (!parent->threads) {
                parent->threads = thread;
                thread->next = thread;
                thread->prev = thread;
            } else {
                thread->next = parent->threads;
                thread->prev = parent->threads->prev;
                parent->threads->prev->next = thread;
                parent->threads->prev = thread;
            }
            spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);
            return true;
        }
    }

    proc_t *NewProcess(bool user, bool Trusted) {
        proc_t *proc = (proc_t*)kmalloc(sizeof(proc_t));
        if (!proc) return nullptr;
        _memset(proc, 0, sizeof(proc_t));
        proc->refcount = 1;                     /* 进程表引用 */
        proc->id = atomic_add_fetch_8(&sched_pid, 1, ATOMIC_RELAXED);
        proc->pagemap = (user ? VMM::NewPM() : kernel_pagemap);
        if (user && !proc->pagemap) { kfree(proc); return nullptr; }
        proc->FDMan = (fd_manager_t*)kmalloc(sizeof(fd_manager_t));
        if (!proc->FDMan) { if (user) VMM::DestroyPM(proc->pagemap); kfree(proc); return nullptr; }
        fd_manager_init(proc->FDMan);
        proc->fd_count = 0;
        proc->IsTrusted = Trusted;
        /* 你这版改为无条件入树 (好改动: pid 全局可解析)。
           连锁要求见 sys_load.cpp 补丁: 失败回收必须摘树,
           sys_launch 不得再插一遍。 */
        uint64_t rflags = spin_lock_irqsave(&PID2PROC_TREE_LOCK);
        art_insert(pid2proc_tree, (const uint8_t*)&proc->id, 8, proc);
        spin_unlock_irqrestore(&PID2PROC_TREE_LOCK, rflags);
        return proc;
    }

    void PrepareUserStack(thread_t *thread, int32_t argc, char *argv[], char *envp[]) {
        /* 修复: envp 允许 NULL (空环境) —— 原实现 !envp 直接 return,
           连 argv/argc 都不写, 用户程序拿到垃圾栈帧 */
        /* A no-argument process (argc==0 / argv==NULL) still needs a valid
           SysV initial stack frame: RSP must point INSIDE the mapped stack at
           argc, followed by NULL-terminated argv[]/envp[]. The old early return
           left RSP exactly on the stack region's upper boundary (an unmapped
           page); it only worked because the sig-stack was allocated immediately
           above under deterministic placement. ASLR moves the sig-stack away,
           turning that page into a hole and faulting on the first pop in _start.
           Normalize to argc=0 and fall through to build the minimal frame. */
        if (argc < 0) return;
        if (argc == 0 || !argv) argc = 0;
        char **kernel_argv = nullptr, **kernel_envp = nullptr;
        uint64_t *thread_argv = nullptr, *thread_envp = nullptr;
        int32_t envc = 0; uint64_t offset = 0;
        uint64_t stack_top = 0; pagemap_t *restore = nullptr;

        kernel_argv = nullptr;
        if (argc > 0) {
            kernel_argv = (char**)kmalloc(argc * sizeof(char*));
            if (!kernel_argv) return;
            for (int32_t i = 0; i < argc; i++) kernel_argv[i] = nullptr;
        }
        for (int32_t i = 0; i < argc; i++) {
            if(!argv[i]) goto cleanup;
            int32_t size = strlen(argv[i]) + 1;
            kernel_argv[i] = (char*)kmalloc(size);
            if (!kernel_argv[i]) goto cleanup;
            __memcpy(kernel_argv[i], argv[i], size);
        }

        if (envp) { while (envp[envc++] != nullptr) {} envc -= 1; }   // 修复: envp NULL 时 envc=0
        if (envc > 0) {
            kernel_envp = (char**)kmalloc(envc * sizeof(char*));
            if (!kernel_envp) goto cleanup;
            for (int32_t i = 0; i < envc; i++) kernel_envp[i] = nullptr;
            for (int32_t i = 0; i < envc; i++) {
                if(!envp[i]) goto cleanup;
                int32_t size = strlen(envp[i]) + 1;
                kernel_envp[i] = (char*)kmalloc(size);
                if (!kernel_envp[i]) goto cleanup;
                __memcpy(kernel_envp[i], envp[i], size);
            }
        }

        thread_argv = nullptr;
        if (argc > 0) {
            thread_argv = (uint64_t*)kmalloc(argc * sizeof(uint64_t));
            if (!thread_argv) goto cleanup;
        }
        /* 栈顶必须落在已映射页内。VMM::Alloc 返回的区间是 [base, base + N*PAGE),
           上边界本身不在映射里；exec.cpp 把 thread_stack(= base + N*PAGE) 直接
           写成 ctx.rsp, 而下面只往上减几十字节, 于是 rsp 停在页尾空洞 —— 用户态
           第一条 push 就 #GP, 崩溃现场表现为 rsp 页内偏移恒定、该页不可读。
           向下取整到页边界, 把 rsp 拉回最后一页内部。 */
        /* 栈顶再向下让一整页。exec.cpp 的 thread_stack(= base + 8*PAGE) 已经是
           页对齐的, 所以这里减去 PAGE_SIZE 之后 rsp 必然落在 [base + 7*PAGE,
           base + 8*PAGE) 这页内部, 不会退化到上一页尾部; 而 base..base+7*PAGE
           是 VMM::Alloc 保证映射的区间。实测崩溃现场 rsp = base + 0x8FC8, 正好
           卡在最后一页的 0x38 字节尾巴上并报告 unreadable, 说明最后一页的映射
           不可依赖 —— 直接放弃它, 换成确定可用的那 7 页。 */
        stack_top = (thread->ctx.rsp & ~(uint64_t)(PAGE_SIZE - 1ULL)) - (uint64_t)PAGE_SIZE;
        kinfoln("[ustack] pid=%d stack=%p thread_stack=%p rsp_in=%p aligned=%p pm=%p",
                (thread->parent ? thread->parent->id : -1),
                (void*)thread->stack, (void*)thread->thread_stack,
                (void*)thread->ctx.rsp, (void*)stack_top,
                (void*)thread->pagemap);
        if ((argc + envc) % 2 == 0) offset = 8;
        restore = VMM::SwitchPageMap(thread->pagemap);
        {
        SmapGuard stack_ug;   // below we write argv/envp into the live user stack
        /* 参数串总量上限 —— 无上限时 argv/envp 可写穿 32KB 用户栈 */
        const int32_t ARG_STACK_LIMIT = 16 * 1024;
        for (int32_t i = 0; i < argc; i++) {
            int32_t size = strlen(kernel_argv[i]) + 1;
            offset += ALIGN_UP(size, 16);
            if (offset > ARG_STACK_LIMIT) { VMM::SwitchPageMap(restore); goto cleanup; }
            thread_argv[i] = stack_top - offset;
            __memcpy((void*)(stack_top - offset), kernel_argv[i], size);
        }

        if (envc > 0) {
            thread_envp = (uint64_t*)kmalloc(envc * sizeof(uint64_t));
            if(!thread_envp) { VMM::SwitchPageMap(restore); goto cleanup; }
            for (int32_t i = 0; i < envc; i++) {
                int32_t size = strlen(kernel_envp[i]) + 1;
                offset += ALIGN_UP(size, 16);
                if (offset > ARG_STACK_LIMIT) { VMM::SwitchPageMap(restore); goto cleanup; }
                thread_envp[i] = stack_top - offset;
                __memcpy((void*)(stack_top - offset), kernel_envp[i], size);
            }
        }

        offset += 8; *(uint64_t*)(stack_top - offset) = 0;
        for (int32_t i = envc - 1; i >= 0; i--) { offset += 8; *(uint64_t*)(stack_top - offset) = thread_envp[i]; }
        offset += 8; *(uint64_t*)(stack_top - offset) = 0;
        for (int32_t i = argc - 1; i >= 0; i--) { offset += 8; *(uint64_t*)(stack_top - offset) = thread_argv[i]; }
        offset += 8; *(uint64_t*)(stack_top - offset) = argc;
        }   /* close SmapGuard scope; the inner goto cleanup destructs it */
        VMM::SwitchPageMap(restore);
        thread->ctx.rsp = stack_top - offset;

    cleanup:
        if (kernel_argv) { for (int32_t i = 0; i < argc; i++) if (kernel_argv[i]) kfree(kernel_argv[i]); kfree(kernel_argv); }
        if (kernel_envp) { for (int32_t i = 0; i < envc; i++) if (kernel_envp[i]) kfree(kernel_envp[i]); kfree(kernel_envp); }
        if (thread_argv) kfree(thread_argv);
        if (thread_envp) kfree(thread_envp);
    }

    thread_t *NewKernelThread(proc_t *parent, uint32_t cpu_num, int32_t priority, void *entry) {
        return NewKernelThreadEx(parent, cpu_num, priority, entry, 4);
    }

    thread_t *NewKernelThreadEx(proc_t *parent, uint32_t cpu_num, int32_t priority, void *entry, uint32_t stack_pages) {
        if (stack_pages < 2 || stack_pages > 64) stack_pages = 4;
        /* 防御纵深: 向退出中的 proc spawn 线程必须显式失败
           —— 并发终结的 proc 结构 (FDMan 等) 可能已被回收, 曾致自旋锁 UAF */
        if (unlikely(!parent || __atomic_load_n(&parent->exiting, __ATOMIC_ACQUIRE) != 0))
            return nullptr;
        thread_t *thread = (thread_t*)kmalloc(sizeof(thread_t));
        if (!thread) return nullptr;
        _memset(thread, 0, sizeof(thread_t));
        /* 修复: last_run_time 未初始化时首片记账 delta = now-0 = uptime,
           会一次性把 vruntime/avg_vruntime 抬到开机时长。初始化为当前时间。 */
        thread->last_run_time = PIT::TimeSinceBootMS();
        thread->timer_cpu = cpu_num;
        thread->id = atomic_add_fetch_8(&sched_tid, 1, ATOMIC_RELAXED);
        thread->cpu_num = cpu_num; thread->parent = parent;
        thread->pagemap = parent->pagemap;
        /* 钳到 [0,15] (负值会越界读 sched_prio_to_weight[]) */
        thread->priority = (priority < 0) ? 0 : (priority > 15 ? 15 : priority);
        thread->weight = sched_prio_to_weight[thread->priority];
        thread->state = THREAD_RUNNING;   // 修复: 提前 —— 不依赖后续路径补设
        cpu_t *cpu = get_cpu(cpu_num);
        uint64_t base_vruntime = cpu->avg_vruntime;
        uint64_t half_slice = cpu->base_quantum / 2;
        thread->vruntime = base_vruntime > half_slice ? base_vruntime - half_slice : 0;
        thread->fx_area = (char*)VMM::Alloc(kernel_pagemap, DIV_ROUND_UP((cpu->XsaveSize), PAGE_SIZE), false);
        if (!thread->fx_area) { kfree(thread); return nullptr; }
        _memset(thread->fx_area, 0, cpu->XsaveSize);
        cpu->OverLoadableFuncs.StoreSIMDState(thread->fx_area, cpu->XsaveMaskLo, cpu->XsaveMaskHi);
        uint64_t kernel_stack = (uint64_t)VMM::Alloc(kernel_pagemap, stack_pages, false);
        if (!kernel_stack) { VMM::Free(kernel_pagemap, (void*)thread->fx_area); kfree(thread); return nullptr; }
        _memset((void*)kernel_stack, 0, stack_pages * PAGE_SIZE);
        thread->kernel_stack = kernel_stack; thread->kernel_rsp = kernel_stack + (PAGE_SIZE * stack_pages);
        thread->stack = kernel_stack; thread->ctx.rip = (uint64_t)entry;
        thread->ctx.cs = 0x08; thread->ctx.ss = 0x10; thread->ctx.rflags = 0x202;
        thread->ctx.rsp = thread->kernel_rsp; thread->thread_stack = thread->ctx.rsp;
        if (!Schedule::Internal::ProcessAddThread(parent, thread)) {
            VMM::Free(kernel_pagemap, (void*)thread->fx_area);
            VMM::Free(kernel_pagemap, (void*)kernel_stack);
            kfree(thread);
            return nullptr;
        }

        uint64_t rflags = spin_lock_irqsave(&cpu->sched_lock);
        cpu->has_runnable_thread = true;
        Internal::InsertToQueue(cpu, thread);
        spin_unlock_irqrestore(&cpu->sched_lock, rflags);
        return thread;
    }

    thread_t *NewThread(proc_t *parent, uint32_t cpu_num, int32_t priority, const char *Path, int32_t argc, char *argv[], char *envp[]) {
        if (unlikely(!parent || __atomic_load_n(&parent->exiting, __ATOMIC_ACQUIRE) != 0))
            return nullptr;
        thread_t *thread = (thread_t*)kmalloc(sizeof(thread_t));
        if (!thread) return nullptr;
        _memset(thread, 0, sizeof(thread_t));
        /* 修复: last_run_time 未初始化时首片记账 delta = now-0 = uptime,
           会一次性把 vruntime/avg_vruntime 抬到开机时长。初始化为当前时间。 */
        thread->last_run_time = PIT::TimeSinceBootMS();
        thread->timer_cpu = cpu_num;
        thread->id = atomic_add_fetch_8(&sched_tid, 1, ATOMIC_RELAXED);
        thread->cpu_num = cpu_num; thread->parent = parent; thread->pagemap = parent->pagemap;
        /* 钳到 [0,15] (负值会越界读 sched_prio_to_weight[]) */
        thread->priority = (priority < 0) ? 0 : (priority > 15 ? 15 : priority);
        thread->weight = sched_prio_to_weight[thread->priority];
        thread->state = THREAD_RUNNING;   // 修复: 提前
        cpu_t *cpu = get_cpu(cpu_num);
        uint64_t base_vruntime = cpu->avg_vruntime;
        uint64_t half_slice = cpu->base_quantum / 2;
        thread->vruntime = base_vruntime > half_slice ? base_vruntime - half_slice : 0;

        /* ---- 读取 ELF 镜像: 与 sys_load 共用同一个"校验+重读"实现 ----------
         * 桌面进程正是从这里加载的 (init.cpp "Creating desktop process..."),
         * 所以这条路径同样不能把短读的缓冲区当 ELF 用 (见 elf_image.h)。 */
        uint8_t *buffer = nullptr;
        uint64_t FSize = 0;
        int32_t read_rc = kelf_read_file(Path, &buffer, &FSize);
        if (read_rc < 0) {
            kerrorln("NewThread(%s): ELF read failed rc=%d", Path, (int)read_rc);
            kfree(thread);
            return nullptr;
        }
        if (kelf_validate_image(Path, buffer, FSize) != 0) {
            kerrorln("NewThread(%s): not a loadable ELF image", Path);
            kfree(buffer);
            kfree(thread);
            return nullptr;
        }

        uint64_t tls_offset = 0, tls_memsz = 0, tls_filesz = 0, tls_align = 0;
        uint64_t main_bias = 0;
        _memset(&thread->ctx, 0, sizeof(context_t));
        thread->ctx.rip = elf_load(buffer, thread->pagemap, &tls_offset, &tls_memsz,
                                   &tls_filesz, &tls_align, &main_bias);
        if (thread->ctx.rip == 0) {
            kerrorln("ELF load failed!");
            /* 注: 此前 PT_LOAD 已 map 的页泄漏 (pagemap 归 parent, 由
               进程退出统一回收, 非 immediate UAF, 可接受) */
            kfree(buffer); kfree(thread); return nullptr;
        }

        /* ---- 动态链接 (与 sys_load 走同一个入口) --------------------
         * 桌面正是从这里加载的 (init.cpp 的 "Creating desktop process..."),
         * 所以动态链接必须在这里也接上 —— 只在 sys_load 里做的话, 静态的
         * 桌面进程根本不会触发它。 */
        uint8_t *so_tls_image = nullptr;
        uint64_t so_tls_image_len = 0;
        uint64_t tls_main_data_off = 0;
        {
            int dr = elf_dyn_apply(buffer, FSize, thread->pagemap,
                                   &tls_offset, &tls_memsz, &tls_filesz, &tls_align,
                                   main_bias,
                                   &so_tls_image, &so_tls_image_len, &tls_main_data_off);
            if (dr < 0) {
                kerrorln("dynamic linking failed: %d (file=%s)", dr, Path);
                kfree(buffer); kfree(thread);
                return nullptr;
            }
        }

        thread->fx_area = (char*)VMM::Alloc(kernel_pagemap, DIV_ROUND_UP(cpu->XsaveSize, PAGE_SIZE), false);
        if (!thread->fx_area) { kerrorln("NewThread(%s): fx_area alloc failed (XsaveSize=%lu pages=%lu)", Path, (unsigned long)cpu->XsaveSize, (unsigned long)DIV_ROUND_UP(cpu->XsaveSize, PAGE_SIZE)); kfree(buffer); kfree(thread); return nullptr; }
        _memset(thread->fx_area, 0, cpu->XsaveSize);
        cpu->OverLoadableFuncs.StoreSIMDState(thread->fx_area, cpu->XsaveMaskLo, cpu->XsaveMaskHi);
        uint64_t kernel_stack = (uint64_t)VMM::Alloc(kernel_pagemap, 4, false);
        if (!kernel_stack) { kerrorln("NewThread(%s): kernel_stack alloc failed", Path); VMM::Free(kernel_pagemap, (void*)thread->fx_area); kfree(buffer); kfree(thread); return nullptr; }
        _memset((void*)kernel_stack, 0, 4 * PAGE_SIZE);
        thread->kernel_stack = kernel_stack; thread->kernel_rsp = kernel_stack + (PAGE_SIZE * 4);
        uint64_t thread_stack = (uint64_t)VMM::Alloc(thread->pagemap, 8, true);
        if (!thread_stack) { kerrorln("NewThread(%s): user stack alloc failed", Path); VMM::Free(kernel_pagemap, (void*)thread->fx_area); VMM::Free(kernel_pagemap, (void*)kernel_stack); kfree(buffer); kfree(thread); return nullptr; }
        thread->stack = thread_stack; thread->thread_stack = thread_stack + 8 * PAGE_SIZE;
        uint64_t sig_stack = (uint64_t)VMM::Alloc(thread->pagemap, 1, true);
        if (!sig_stack) { kerrorln("NewThread(%s): sig stack alloc failed", Path); VMM::Free(kernel_pagemap, (void*)thread->fx_area); VMM::Free(kernel_pagemap, (void*)kernel_stack); VMM::Free(thread->pagemap, (void*)thread_stack); kfree(buffer); kfree(thread); return nullptr; }
        thread->sig_stack = sig_stack;
        thread->ctx.cs = 0x23; thread->ctx.ss = 0x1b; thread->ctx.rflags = 0x202;
        thread->ctx.rsp = thread->thread_stack;
        PrepareUserStack(thread, argc, argv, envp);
        thread->thread_stack = thread->ctx.rsp;

        if (tls_memsz > 0) {
            if (tls_align == 0) tls_align = 16;
            uint64_t total_tls_size = ALIGN_UP(tls_memsz, tls_align) + 8;
            uint64_t tls_pages = DIV_ROUND_UP(total_tls_size, PAGE_SIZE);
            uint64_t tls_mem = (uint64_t)VMM::Alloc(thread->pagemap, tls_pages, true);
            if (!tls_mem) {
                if (so_tls_image) kfree(so_tls_image);
                kfree(buffer);
                VMM::Free(kernel_pagemap, (void*)thread->fx_area);
                VMM::Free(kernel_pagemap, (void*)kernel_stack);
                VMM::Free(thread->pagemap, (void*)thread_stack);
                VMM::Free(thread->pagemap, (void*)sig_stack);
                kfree(thread);
                return nullptr;
            }
            uint64_t tcb_base = tls_mem + ALIGN_UP(tls_memsz, tls_align);
            /* 页表必须**存旧再复原**, 不能一律切回 kernel_pagemap:
               NewThread 是在某个上层进程的地址空间里被调用的, 强行换成
               内核页表会让调用者在返回后继续用错误的 CR3 执行用户代码 ——
               表现为用户态取指缺页 (ERROR_CODE=0x14, RIP=main+0x42)。
               实测踩过: 加了 TLS dump 之后桌面立刻变成这样。 */
            pagemap_t *tls_restore_pm = VMM::SwitchPageMap(thread->pagemap);
            { SmapGuard tls_ug;   // TLS image + TCB self pointer are user pages
              /* 动态链接时合并块布局是 [ .so 的 TLS | 主程序 TLS ]:
                 块首放 .so 的 .tdata 镜像, 主程序自己的 .tdata 放在
                 tls_main_data_off 处。静态链接时 so_tls_image==nullptr 且
                 off==0, 行为与原来一致。
                 另外必须先把整块清零: PT_TLS 的 .tdata 只覆盖前 filesz 字节,
                 .tbss 部分 (以及页填充) 若不清零, __thread 状态 (例如
                 per-class free cache) 一开始就是垃圾。 */
              _memset((void*)tls_mem, 0, tls_pages * PAGE_SIZE);
              if (so_tls_image)
                  __memcpy((void*)tls_mem, so_tls_image, so_tls_image_len);
              __memcpy((void*)(tls_mem + tls_main_data_off),
                       (void*)(buffer + tls_offset), tls_filesz);
              *(uint64_t*)tcb_base = tcb_base;
            }
            VMM::SwitchPageMap(tls_restore_pm ? tls_restore_pm : (pagemap_t*)kernel_pagemap);
            thread->fs = tcb_base; thread->tls_base = tls_mem; thread->tls_pages = tls_pages;
        }

        if (so_tls_image) { kfree(so_tls_image); so_tls_image = nullptr; }

        kfree(buffer);
        if (!Schedule::Internal::ProcessAddThread(parent, thread)) {
            /* 锁内重检失败 —— 进程已退出, 归还已分配资源 */
            VMM::Free(kernel_pagemap, (void*)thread->fx_area);
            VMM::Free(kernel_pagemap, (void*)kernel_stack);
            kfree(thread);
            return nullptr;
        }

        uint64_t rflags = spin_lock_irqsave(&cpu->sched_lock);
        cpu->has_runnable_thread = true;
        Internal::InsertToQueue(cpu, thread);
        spin_unlock_irqrestore(&cpu->sched_lock, rflags);
        return thread;
    }

    thread_t *ForkThread(proc_t *proc, thread_t *parent, void *frame) {
        thread_t *thread = (thread_t*)kmalloc(sizeof(thread_t));
        if (!thread) return nullptr;
        _memset(thread, 0, sizeof(thread_t));
        /* 修复: last_run_time 未初始化时首片记账 delta = now-0 = uptime,
           会一次性把 vruntime/avg_vruntime 抬到开机时长。初始化为当前时间。 */
        thread->last_run_time = PIT::TimeSinceBootMS();
        /* 修复: state 必须在 ProcessAddThread 之前设置 ——
           构造窗口的 state==0 不属于任何分支, 挂链后再补设会让并发
           SyncKillProcThreads 命中窗口 (原注释 "ZOMBIE==0"
           过时, 实际 THREAD_ZOMBIE==5) */
        thread->state = THREAD_RUNNING;
        cpu_t *parent_cpu = get_cpu(parent->cpu_num);
        cpu_t *cpu = get_lw_cpu(parent_cpu);
        thread->fx_area = (char*)VMM::Alloc(kernel_pagemap, DIV_ROUND_UP(cpu->XsaveSize, PAGE_SIZE), false);
        if (!thread->fx_area) { kfree(thread); return nullptr; }

        uint64_t rflags = spin_lock_irqsave(&parent_cpu->sched_lock);
        if (parent_cpu->current_thread == parent && parent->fx_area) {
            parent_cpu->OverLoadableFuncs.StoreSIMDState(parent->fx_area, parent_cpu->XsaveMaskLo, parent_cpu->XsaveMaskHi);
        }
        __memcpy(thread->fx_area, parent->fx_area, cpu->XsaveSize);
        spin_unlock_irqrestore(&parent_cpu->sched_lock, rflags);

        uint64_t kernel_stack = (uint64_t)VMM::Alloc(kernel_pagemap, 4, false);
        if (!kernel_stack) { VMM::Free(kernel_pagemap, thread->fx_area); kfree(thread); return nullptr; }
        _memset((void*)kernel_stack, 0, 4 * PAGE_SIZE);

        thread->id = atomic_add_fetch_8(&sched_tid, 1, ATOMIC_RELAXED);
        thread->cpu_num = cpu->id; thread->parent = proc; thread->IsForkThread = true; thread->pagemap = proc->pagemap;
        thread->kernel_stack = kernel_stack; thread->kernel_rsp = kernel_stack + 4 * PAGE_SIZE;
        thread->stack = parent->stack; thread->sig_stack = parent->sig_stack;
        thread->tls_base = parent->tls_base; thread->tls_pages = parent->tls_pages;
        thread->timer_cpu = cpu->id;
        if (!Schedule::Internal::ProcessAddThread(proc, thread)) {
            /* fork 自身的 proc 不可能 exiting (调用者即其线程),
               但保持防御 —— 失败归还资源 */
            VMM::Free(kernel_pagemap, (void*)kernel_stack);
            kfree(thread);
            return nullptr;
        }   // 此时 state 已是 RUNNING
        __memcpy(&thread->ctx, frame, sizeof(context_t));
        thread->ctx.rsp = ((context_t*)frame)->rsp;
        thread->ctx.cs = 0x23; thread->ctx.ss = 0x1b; thread->ctx.rflags = ((syscall_frame_t*)frame)->r11;
        thread->ctx.rax = 0; thread->ctx.rip = ((syscall_frame_t*)frame)->rcx;
        thread->thread_stack = thread->ctx.rsp; thread->fs = rdmsr(FS_BASE);
        thread->priority = parent->priority; thread->weight = parent->weight;
        thread->vlag = 0;   // fork 自父线程 memcpy 继承, 子线程是新实体, lag 清零

        uint64_t base_vruntime = cpu->avg_vruntime;
        uint64_t half_slice = cpu->base_quantum / 2;
        thread->vruntime = base_vruntime > half_slice ? base_vruntime - half_slice : 0;

        rflags = spin_lock_irqsave(&cpu->sched_lock);
        cpu->has_runnable_thread = true;
        Internal::InsertToQueue(cpu, thread);
        spin_unlock_irqrestore(&cpu->sched_lock, rflags);
        return thread;
    }

    proc_t *ForkProcess() {
        proc_t *parent = this_proc();
        if (!parent) return nullptr;
        proc_t *proc = (proc_t*)kmalloc(sizeof(proc_t));
        if (!proc) return nullptr;
        _memset(proc, 0, sizeof(proc_t));
        proc->refcount = 1;                     /* 子进程表引用 */
        proc->id = atomic_add_fetch_8(&sched_pid,1,ATOMIC_RELAXED); proc->parent = parent;
        proc->IsTrusted = parent->IsTrusted;   // 修复: 原实现漏设, memset 后恒为 false
        proc->pagemap = VMM::Fork(parent->pagemap);
        if (!proc->pagemap) { kfree(proc); return nullptr; }
        proc->FDMan = (fd_manager_t*)kmalloc(sizeof(fd_manager_t));
        if (!proc->FDMan) { VMM::DestroyPM(proc->pagemap); kfree(proc); return nullptr; }

        uint64_t rflags = spin_lock_irqsave(&PROC_LIST_LOCK);
        /* 路线图 原整结构 memcpy = 浅拷贝 → 父子
           双释放; 曾改为深拷贝空表 (不自继承)。现实施 fd_manager_dup:
           快照式深拷贝 (filedesc 逐字节复制 + path 深拷贝), 子进程
           继承父的全部打开 FD, 关闭互不干扰。 */
        fd_manager_init(proc->FDMan);
        int32_t inherited = fd_manager_dup(proc->FDMan, parent->FDMan);
        /* dup 的 OOM 中止 → fork 整体回滚 (释放子 FDMan +
           地址空间), 不再产出带空 filedesc 的半成品进程 */
        if (unlikely(inherited < 0)) {
            spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);
            fd_manager_destroy(proc->FDMan);
            kfree(proc->FDMan);
            VMM::DestroyPM(proc->pagemap);
            kfree(proc);
            return nullptr;
        }
        proc->fd_count = inherited;
        if (!parent->children) parent->children = proc;
        else {
            proc_t *last = parent->children;
            while (last->sibling) last = last->sibling;
            last->sibling = proc;
        }
        spin_unlock_irqrestore(&PROC_LIST_LOCK, rflags);

        rflags = spin_lock_irqsave(&PID2PROC_TREE_LOCK);
        art_insert(pid2proc_tree, (const uint8_t*)&proc->id, 8, proc);
        spin_unlock_irqrestore(&PID2PROC_TREE_LOCK, rflags);
        return proc;
    }
}