//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <klib/klib.h>
#include <arch/x86_64/interrupt/idt.h>
#include <arch/x86_64/smp/smp.h>
#include <klib/algorithm/rbtree.h> 

#define user_access_begin()  asm volatile("stac" ::: "memory")
#define user_access_end()    asm volatile("clac" ::: "memory")
/* user_access_guard 结构 (RAII 形式) 无调用者 —— 保留宏形式的
   stac/clac (SMAP 路径在用); 若未来要 RAII, 再恢复该结构 */

extern "C++" {

#define SCHED_VEC 48
#define SCHED_PREEMPTION_MAX 16
#define THREAD_INIT     0   // memset 默认值: 构造中, 任何路径不得调度/投递
#define THREAD_RUNNING  1
#define THREAD_BLOCKED  2
#define THREAD_SLEEPING 3
#define THREAD_TRANSFER 4
#define THREAD_ZOMBIE   5   


typedef struct proc_t proc_t;
#include <fs/fd.h>
typedef struct thread_t {
    /* ==== ABI 前缀: 汇编依赖 RAX+0 / RAX+8, 不得在此之前插入字段 ==== */
    uint64_t thread_stack; // RAX+0
    uint64_t kernel_rsp;   // RAX+8

    uint64_t id;
    uint32_t cpu_num;
    uint32_t priority;
    uint32_t preempt_count;
    uint64_t kernel_stack;
    int32_t state;
    uint64_t stack;
    context_t ctx;
    uint64_t fs;
    bool user;
    uint64_t sig_stack;
    pagemap_t *pagemap;
    uint64_t exit_code;
    uint64_t flags;
    uint64_t waiting_status;
    char *fx_area;
    struct thread_t *next;
    struct thread_t *prev;
    struct thread_t *list_next;
    struct thread_t *list_prev;
    struct proc_t *parent;
    uint64_t wakeup_tick;

    uint64_t timer_wakeup;
    thread_t* timer_next;
    thread_t* timer_prev;
    thread_t** timer_bucket;

    bool IsForkThread;
    /* CPU 钉扎 —— TryPush 负载均衡跳过 pinned 线程
       (lwIP RX FIFO 依赖线程与 IRQ 同核, 迁核即双生产者竞态) */
    bool pinned;

    uint64_t wait_ticks;
    uint64_t tls_base;
    uint64_t tls_pages;

    uint64_t custom_quantum;

    uint32_t timer_cpu;

    /* ==== EEVDF 公平层 ==== */
    uint64_t vruntime;        // 虚拟运行时间
    uint64_t deadline;        // 虚拟截止时间
    uint64_t last_run_time;   // 上次运行的实际时间
    uint64_t dispatch_count;  // 诊断: 本线程被调度派发的次数
    uint32_t weight;          // 线程权重 (由 priority 转换)
    rb_node_t rb_node;        // 红黑树节点，挂入 CPU 运行队列
    bool on_rq;               // 是否在运行队列红黑树中
    uint64_t vruntime_rem;    // 整型除法余数进位 (长跑精确)
    uint64_t min_vruntime_subtree; // 子树最小 vruntime (Pick 加速增广)
    int64_t  vlag;                 // 睡眠时保存的加权 lag = (avg - vruntime) * weight;
                                   // 唤醒放置用 (Linux place_entity 对齐), 用后清零
    struct thread_t *zombie_next;

    /* ==== RIP 速率反馈 ====
     * 全部依赖零初始化 (memset 0): base/mult/tag 为 0 时由防御路径
     * 接管, 无需显式构造. Fork 整体 memcpy 也安全: mult/基线继承
     * 父线程是合理初值, tag/tsc/dispatch 快照在 dispatch 处重置,
     * 陈旧值无影响. rip_last_sample_ms 刻意不在 dispatch 时重置 —
     * 离 CPU 时长必须进入老化计算.
     * pmu_dispatch_instr: PMU 退休指令数的 dispatch 快照 (模式 2)。 */
    uint64_t rip_base_self;       /* per-thread 慢基线 (1/64 EWMA); 0 = 未建 */
    uint64_t rip_mult_fast;       /* 快通道 1/4;  0 = 视作 1.0x */
    uint64_t rip_mult_slow;       /* 慢通道 1/16; 0 = 视作 1.0x */
    uint64_t rip_signal_tag;      /* pagemap ^ (cs&3); 0 = 未设置 → 首采样重臂 */
    uint64_t rip_last_tsc;        /* 上次采样 TSC (执行期分母基准) */
    uint64_t dispatch_rip;        /* 窗口起点 RIP 快照 (逐采样重臂) */
    uint64_t pmu_dispatch_instr;  /* 窗口起点 PMU 退休指令快照 (模式 2) */
    uint64_t rip_last_sample_ms;  /* 上次采样时刻 (老化计时) */
    uint64_t rip_acc_progress;    /* 累加器: 窗口内 RIP 差分合计 */
    uint64_t rip_acc_ms;          /* 累加器: 窗口内自身执行时长合计 */
    uint32_t rip_short_windows;   /* 目标级: 该线程自身的短片样本数 */
    uint32_t rip_stalled;         /* 目标级: 该线程自身的停滞样本数 */
    uint32_t rip_min_slice_ms;    /* 诊断: 该线程自身采样片长最小/最大 */
    uint32_t rip_max_slice_ms;
    int32_t  rip_quantum_adj;     /* 有符号修正项, ±4 轨道 */
    uint8_t  rip_outlier_streak;  /* 连续离群计数 (≥4 → 基线重置) */
    char     rip_pad[3];
} thread_t;

/* ---- 子进程退出事件 ring (v1) ----------------------------------------
 * 固定容量的进程内队列：子进程退出时（FinalizeProcExit / DeleteProc）在
 * 摘除 parent->children 之前把 {pid, code} 推进父进程的 ring；父进程用
 * sys_child_event(31) 逐条弹出，替代 desktop 500ms sys_kill(pid,0) 轮询。
 * 生产者/消费者都用 PROC_LIST_LOCK 串行化；head/tail 单调递增，满 8 条时
 * 丢弃最旧一条并累加 overflow（诊断计数；不扩展 syscall ABI，调用方可保留
 * 低频兜底扫描覆盖丢失事件）。 */
#define PROC_CHILD_EVENT_CAP 8u

typedef struct child_exit_event {
    int32_t pid;
    int32_t code;
} child_exit_event_t;

typedef struct proc_t {
    uint64_t id;
    thread_t *threads;
    pagemap_t *pagemap;
    struct proc_t *parent;
    struct proc_t *children;
    struct proc_t *sibling;
    int32_t fd_count;
    fd_manager_t *FDMan;
    volatile int32_t exiting;
    bool IsTrusted;
    /* 引用计数 —— 根治 exiting 的 check-then-act。
       计数语义: 1 = 进程表引用; 每持指针跨锁/跨上下文的路径
       proc_get/proc_put 配对 (children 遍历、kill 对端、waitpid)。
       refcount 归零才允许释放 FDMan/pagemap/结构体 */
    volatile int32_t refcount;
    /* 子进程退出事件 ring（见 PROC_CHILD_EVENT_CAP 注释；由 PROC_LIST_LOCK
       保护，不要绕过该锁读写）。 */
    uint32_t child_ev_head;      /* 生产者：下一条写入位置（单调） */
    uint32_t child_ev_tail;      /* 消费者：下一条读取位置（单调） */
    uint32_t child_ev_overflow;  /* 队列满丢弃最旧的累计条数（诊断） */
    child_exit_event_t child_ev[PROC_CHILD_EVENT_CAP];
} proc_t;

typedef struct procl{
    proc_t *proc;
} procl_t;

// 资源节点包装器
typedef struct KernelResource {
    rb_node_t node;          
    int64_t res_id;          
    volatile thread_t *owner;
    thread_t *wait_head;     
} KernelResource_t;

#define THREAD_QUEUE_CNT 16

extern rb_sharded_root_t res_tree;
cpu_t *get_lw_cpu(cpu_t *ref_cpu = nullptr);

static inline uint64_t irq_save() {
    uint64_t flags;
    asm volatile("pushfq\n\tcli\n\tpop %0" : "=r"(flags) :: "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    asm volatile("push %0\n\tpopfq" :: "r"(flags) : "memory");
}

/* proc 引用计数配对 —— 持指针跨锁/跨上下文的路径
   (kill 对端、children 遍历) 以 proc_get/proc_put 配对; 计数归零
   时僵尸回收器才释放结构体 */
static inline void proc_get(proc_t *p) {
    if (p) __atomic_add_fetch(&p->refcount, 1, __ATOMIC_RELAXED);
}
static inline void proc_put(proc_t *p) {
    if (p) __atomic_sub_fetch(&p->refcount, 1, __ATOMIC_ACQ_REL);
}

static inline uint64_t spin_lock_irqsave(spinlock_t *lock) {
    uint64_t flags = irq_save();
    spinlock_lock(lock);
    return flags;
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags) {
    spinlock_unlock(lock);
    irq_restore(flags);
}

static inline bool spin_trylock(spinlock_t *lock) {
    return __sync_bool_compare_and_swap(lock, 0, 1);
}
static inline bool spin_trylock_irqsave(spinlock_t *lock, uint64_t *flags) {
    *flags = irq_save();
    if (spin_trylock(lock)) return true;
    irq_restore(*flags);
    return false;
}


namespace Schedule{
    extern uint64_t procl_count;
    extern procl_t *sched_proclist;
    void DrainProcZombieList(cpu_t *cpu);

    namespace Internal{
        void Switch(context_t *ctx);
        void Preempt(context_t *ctx);

        bool ProcessAddThread(proc_t *parent, thread_t *thread);   /* 锁内重检 exiting, 失败返 false */
        
        void RemoveFromQueue(cpu_t *cpu, thread_t *thread);
        void InsertToQueue(cpu_t *cpu, thread_t *thread);
        thread_t *Pick(cpu_t *cpu);

        void TimerRemove(thread_t* t);
        void TimerAdd(cpu_t* cpu, thread_t* t, uint64_t expires);
        void TimerCascade(cpu_t* cpu, thread_t** tv, int idx);
    }
    /* 从 SCHED_VEC（Switch 入口）推进本核定时器轮；AP 没有 PIT tick，
       不这样做的话 AP 上 Sleep() 的线程永远不会被唤醒。 */
    void TimerTickWheels();
    bool TimerPending();
        /* 反馈统计导出. out 布局 (计数; [10]/[11] 为 Q10 定点):
     *  [0]samples [1]outliers [2]tag_invalid [3]short_windows
     *  [4]stalled [5]dead_zone [6]sat_hi [7]sat_lo [8]base_resets
     *  [9]tsc_mismatch [10]mean_abs_dev [11]fast_weight
     *  [12]near_reset [13]wf_clamped */
    bool GetRipStats(uint32_t cpu_id, uint64_t out[14]);

    namespace Signal{
        int32_t Raise(proc_t *process, int32_t signal);
        void DefaultHandler(int32_t signal);
    }

    void Init();
    void Install();

    proc_t *NewProcess(bool user,bool Trusted = true);
    void PrepareUserStack(thread_t *thread, int32_t argc, char *argv[], char *envp[]);
    thread_t *NewKernelThread(proc_t *parent, uint32_t cpu_num, int32_t priority, void *entry);
    /* 指定内核栈页数 (默认 4 页=16KB; 深调用链组件如 lwIP 需 8 页) */
    thread_t *NewKernelThreadEx(proc_t *parent, uint32_t cpu_num, int32_t priority, void *entry, uint32_t stack_pages);
    thread_t *NewThread(proc_t *parent, uint32_t cpu_num, int32_t priority, const char *Path, int32_t argc, char *argv[], char *envp[]);
    thread_t *ForkThread(proc_t *proc, thread_t *parent, void *frame);
    proc_t *ForkProcess();
    thread_t *this_thread();
    proc_t *this_proc();
    void Exit(int32_t code);
    void Yield();
    void PAUSE();
    void Tick();
    void Resume();
    void Sleep(uint64_t ms);   /* 接活: 定时器轮真睡眠 */

    void DeleteThread(cpu_t *cpu, thread_t *thread);
    void DeleteProc(proc_t *proc);
    void FreeThreadResources(thread_t *thread);
    void PROC_KILL(proc_t *proc);

    bool AcquireResource(int64_t res_id);
    void ReleaseResource(int64_t res_id);
    void InitResourceTable();
    void WaitForThreadOffCpu(thread_t *thread);
    void KillThread(thread_t *thread);
    void TriggerPreempt(thread_t *woken_thread);
    /* 在 syscall 返回用户态前调用：消费同核 need_resched，立刻自中断
     * 进入调度器，而不是等下一个 timer tick。 */
    void CheckPreempt(context_t *ctx);

    /* 子进程退出事件（固定 syscall 31 的内核侧消费者）：
       从**当前进程**的 child_ev ring 弹出一条 {pid, code}；返回 false = 空。
       内部取 PROC_LIST_LOCK，线程安全；可从任意线程上下文调用。 */
    bool ConsumeChildExitEvent(int32_t *pid_out, int32_t *code_out);
}

}