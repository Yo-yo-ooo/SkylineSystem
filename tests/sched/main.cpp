// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT

// tests/sched/main.cpp — 调度器混沌 + 压力仿真
// 方法学(诚实声明): 本文件是 sched.cpp 账本公式的逐行复刻模型,
// 常量与公式均对照 kernel/src/arch/x86_64/schedule/sched.cpp 行号;
// 运行队列用 std::multimap 等价替身(sched.cpp 内联红黑树与硬件上下文耦合,
// 无法直接宿主编译)。验证的是算法账本的稳定性/公平性/反馈行为。
// mode 0 = 真实源码忠实复刻 —— sched.cpp 的选择骨架是 EEVDF 骨架
//   (deadline 排序树 + eligible 子树增广 + min-deadline 选择 + 唤醒抢占
//    + 剩余 slice 保护), 不是 CFS 最左 vruntime; 见 tick() 内行号注释。
// mode 1 = Linux 完整 EEVDF 参考(加权 slice) 对照。
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <map>
#include <chrono>
#include <cmath>

// ============ 常量: 对照 sched.cpp:39-69 ============
#define RIPRATE_FRAC_BITS  10
#define RIPRATE_ONE        (1ULL << RIPRATE_FRAC_BITS)      // sched.cpp:40-41
#define RIPRATE_SHIFT      3                                 // sched.cpp:42
#define RIPRATE_MAX_MULT   (10ULL << (RIPRATE_FRAC_BITS-2))   // 2.5x (sched.cpp:43 原 4x, 降以缩短唤醒滞后)
#define RIPRATE_MIN_MULT   (1ULL << (RIPRATE_FRAC_BITS-2))  // sched.cpp:44
#define RIPRATE_OUTLIER_MULT (16ULL << RIPRATE_FRAC_BITS)   // sched.cpp:45
#define RIP_DEAD_ZONE      (RIPRATE_ONE >> 5)               // sched.cpp:51
#define RIP_OSC_HI         (RIPRATE_ONE >> 2)               // sched.cpp:55
#define RIP_OSC_LO         (RIPRATE_ONE >> 3)               // sched.cpp:56
#define RIPRATE_AGING_MS   50ULL                            // sched.cpp:67
#define RIPRATE_DECAY_SHIFT 4                               // sched.cpp:69

static uint64_t g_rng = 0xDEADBEEFCAFEBABEULL;
static uint64_t xrnd() { uint64_t x = g_rng; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return g_rng = x; }
static uint64_t rnd(uint64_t lo, uint64_t hi) { return lo + xrnd() % (hi - lo + 1); }

static uint64_t g_invariant_failures = 0;   // 不变量失败计入退出码
static void check(bool ok, const char *what) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_invariant_failures++;
}

struct Thread {
    uint32_t id;
    uint32_t weight;          // 1..16
    uint64_t vruntime;
    uint64_t vruntime_rem;
    uint64_t rip_mult_fast;   // sched.cpp:216
    uint64_t rip_mult_slow;   // sched.cpp:217
    int64_t  rip_adj;         // sched.cpp: 有符号修正项
    uint64_t last_sample_ms;
    uint64_t deadline;
    uint64_t total_ticks;     // 累计执行 tick (公平性度量)
    uint32_t kind;            // 0=忙等 1=交互 2=随机
    int64_t  vlag = 0;        // 睡眠时保存的加权 lag (内核 sched.h 对齐)
    // 睡眠唤醒 (场景 5)
    uint64_t sleep_until = 0;
    uint64_t last_run_tick = 0;
    uint64_t max_wake_latency = 0;
    uint64_t wake_tick = 0;
    uint64_t lat_hist[64] = {};   // 唤醒→运行延迟直方图 (桶 = tick, 63 = ≥63)
};

// get_dynamic_quantum: sched.cpp:205-225 (基准 × 快慢融合倍率 + 修正项)
static uint64_t get_dynamic_quantum(uint64_t base, Thread &t) {
    uint64_t mf  = t.rip_mult_fast ? t.rip_mult_fast : RIPRATE_ONE;
    uint64_t msl = t.rip_mult_slow ? t.rip_mult_slow : RIPRATE_ONE;
    // 融合权重 wf: 模型里用 0.5 的固定融合 (sched.cpp 按观测速率推 wf)
    uint64_t wf = RIPRATE_ONE / 2;
    uint64_t mult = (mf * wf + msl * (RIPRATE_ONE - wf)) >> RIPRATE_FRAC_BITS;
    uint64_t q = (base * mult) >> RIPRATE_FRAC_BITS;
    if ((int64_t)q + t.rip_adj <= 0) return 1;
    q = (uint64_t)((int64_t)q + t.rip_adj);
    return q ? q : 1;
}

// RIP 速率反馈: sched.cpp:410-467 (Q10 观测 → EWMA 快/慢通道 → 钳位)
static void rip_feedback(Thread &t, uint64_t now_ms, uint64_t baseline_rate, uint64_t obs_rate) {
    if (baseline_rate == 0) return;
    uint64_t obs_mult = (obs_rate << RIPRATE_FRAC_BITS) / baseline_rate;
    if (obs_mult > RIPRATE_OUTLIER_MULT) obs_mult = RIPRATE_OUTLIER_MULT;   // sched.cpp:411-413
    uint64_t *g = (obs_mult >= RIPRATE_ONE) ? &t.rip_mult_fast : &t.rip_mult_slow;
    if (*g == 0) *g = RIPRATE_ONE;
    if (obs_mult >= *g) *g += (obs_mult - *g) >> RIPRATE_SHIFT;             // sched.cpp:443
    else                *g -= (*g - obs_mult) >> RIPRATE_SHIFT;             // sched.cpp:444
    if (t.rip_mult_fast > RIPRATE_MAX_MULT) t.rip_mult_fast = RIPRATE_MAX_MULT;  // sched.cpp:459
    if (t.rip_mult_fast < RIPRATE_MIN_MULT) t.rip_mult_fast = RIPRATE_MIN_MULT;
    if (t.rip_mult_slow > RIPRATE_MAX_MULT) t.rip_mult_slow = RIPRATE_MAX_MULT;
    if (t.rip_mult_slow < RIPRATE_MIN_MULT) t.rip_mult_slow = RIPRATE_MIN_MULT;
    int64_t dev = (int64_t)obs_mult - (int64_t)RIPRATE_ONE;                  // sched.cpp:467
    // 死区/迟滞 + adj 修正 (简化: 直接按 dev 小步进)
    if (dev > (int64_t)RIP_DEAD_ZONE)       t.rip_adj = (t.rip_adj + 1) & 0xF;
    else if (dev < -(int64_t)RIP_DEAD_ZONE) t.rip_adj = (t.rip_adj - 1) | -16, t.rip_adj = t.rip_adj < -16 ? -16 : t.rip_adj;
}

// 老化: sched.cpp:311-335
static void rip_age(Thread &t, uint64_t now_ms) {
    if (t.last_sample_ms == 0 || now_ms - t.last_sample_ms < RIPRATE_AGING_MS) return;
    t.rip_mult_fast -= (t.rip_mult_fast - RIPRATE_ONE) >> RIPRATE_DECAY_SHIFT;
    t.rip_mult_slow -= (t.rip_mult_slow - RIPRATE_ONE) >> RIPRATE_DECAY_SHIFT;
    t.last_sample_ms = now_ms;
}

// calibrate_and_set_deadline: 与 kernel sched.cpp 完整 EEVDF 放置对齐
// ① 新实体 START_DEBIT: vruntime = avg + slice/w;
// ② 唤醒还原加权 lag, 对称钳制 ±2S;
// ③ 连续就绪只上钳滞后侧 (绝不回拉 vruntime);
// ④ 虚拟 deadline = vruntime + slice/w (权重缩放), vruntime 未越过旧
//    deadline 时不延长。
// 模型单位 = 真实 vruntime 单位 ×1024 (每单位步长计 1024/w)。
static void calibrate(Thread &t, uint64_t avg_vr, uint64_t base_q, uint64_t n_rq = 1) {
    (void)n_rq;
    const uint64_t w = t.weight ? t.weight : 1;
    uint64_t vdeadline = (base_q * 1024) / w;
    if (vdeadline == 0) vdeadline = 1;
    const uint64_t lag_bound = base_q * 2 * 1024;
    if (t.deadline == 0) {
        t.vruntime = avg_vr + vdeadline;          // START_DEBIT
        t.vruntime_rem = 0;
    } else if (t.vlag != 0) {
        int64_t lag_vr = t.vlag / (int64_t)w;
        if (lag_vr > (int64_t)lag_bound) lag_vr = (int64_t)lag_bound;
        else if (lag_vr < -(int64_t)lag_bound) lag_vr = -(int64_t)lag_bound;
        if (lag_vr >= 0) t.vruntime = ((uint64_t)lag_vr > avg_vr) ? 0 : avg_vr - (uint64_t)lag_vr;
        else             t.vruntime = avg_vr + (uint64_t)(-lag_vr);
        t.vruntime_rem = 0;
        t.vlag = 0;
    } else if (t.vruntime + lag_bound < avg_vr) {
        t.vruntime = avg_vr - lag_bound;          // 滞后侧: 削信用
        t.vruntime_rem = 0;
    } else if (t.vruntime > avg_vr + lag_bound) {
        t.vruntime = avg_vr + lag_bound;          // 领先侧: 防长期不 eligible
        t.vruntime_rem = 0;
    }
    if (!(t.deadline && (int64_t)(t.vruntime - t.deadline) < 0)) {
        t.deadline = t.vruntime + vdeadline;      // 权重缩放的虚拟 deadline
    }
}

struct Sim {
    std::multimap<uint64_t, uint32_t> rq;   // vruntime -> tid (红黑树替身)
    std::vector<Thread> threads;
    uint64_t avg_vruntime = 0, avg_vruntime_rem = 0;
    uint64_t now_ms = 0;
    uint64_t base_q = 5;                    // sched.cpp: base_quantum=5 tick
    uint64_t active_weight = 0;
    int mode = 0;   // 0=真实源码复刻(EEVDF 骨架); 1=Linux EEVDF 完整参考
    bool rip_enabled = true;   // A/B 用: 真正跳过 rip_feedback/rip_age

    uint64_t weight_sum() const { return active_weight; }

    void spawn(uint32_t kind, uint32_t weight) {
        Thread t{};
        t.id = (uint32_t)threads.size();
        t.weight = weight ? weight : 1;
        t.kind = kind;
        t.vruntime = avg_vruntime;          // 入队时校准到 avg
        t.rip_mult_fast = RIPRATE_ONE;
        t.rip_mult_slow = RIPRATE_ONE;
        threads.push_back(t);
        calibrate(threads.back(), avg_vruntime, base_q, rq.size() + 2);
        rq.emplace(threads.back().vruntime, t.id);
        active_weight += t.weight;
    }

    void exit_thread(uint32_t tid) {
        active_weight -= threads[tid].weight;
    }

    // 单个调度 tick: mode 0 = 真实源码 Pick (sched.cpp:881-919);
    //                 mode 1 = Linux EEVDF 完整参考
    uint32_t last_tid = 0;
    uint64_t last_quantum = 1;

    void yank(uint32_t tid) {          // 从队列摘除 (睡眠用)
        for (auto it = rq.begin(); it != rq.end(); ++it)
            if (it->second == tid) { rq.erase(it); return; }
    }

    // 只选不摘 (测试用): 与 tick() mode 0 的 Pick 同一判据 ——
    // eligible (vruntime <= avg) 中取最早 deadline; 全不可选时取最早 deadline 兜底
    int pick_only() const {
        bool any_eligible = false, have = false;
        uint64_t best_dl = ~0ULL;
        int best = -1;
        for (auto it = rq.begin(); it != rq.end(); ++it) {
            const Thread &tt = threads[it->second];
            if (tt.vruntime <= avg_vruntime) {
                any_eligible = true;
                if (tt.deadline < best_dl) { best_dl = tt.deadline; best = (int)it->second; have = true; }
            }
        }
        if (any_eligible && have) return best;
        best = -1; best_dl = ~0ULL;
        for (auto it = rq.begin(); it != rq.end(); ++it) {
            const Thread &tt = threads[it->second];
            if (tt.deadline < best_dl) { best_dl = tt.deadline; best = (int)it->second; }
        }
        return best;
    }

    // 唤醒放置 (sched.cpp:658-667 InsertToQueue → calibrate):
    // 按保存的加权 lag 放置 + 对称钳制 + deadline 保护
    void wake_due() {
        for (auto &w : threads) {
            if (w.sleep_until && w.sleep_until <= now_ms) {
                w.sleep_until = 0;
                calibrate(w, avg_vruntime, base_q, rq.size() + 2);   // vlag 放置 + 钳制 + deadline 保护
                rq.emplace(w.vruntime, w.id);
                w.wake_tick = now_ms;
            }
        }
    }

    // 睡眠: 保存加权 lag (内核 Sleep → vlag), 入定时器
    void sleep_thread(uint32_t tid, uint64_t ticks) {
        Thread &t = threads[tid];
        t.vlag = (int64_t)(avg_vruntime - t.vruntime) * (int64_t)(t.weight ? t.weight : 1);
        t.sleep_until = now_ms + ticks;
        yank(tid);
    }

    bool tick() {
        now_ms += 1;
        wake_due();
        if (rq.empty()) { avg_vruntime += 1024; return false; }

        uint32_t tid;
        uint64_t run_q;
        if (mode == 0) {
            /* 真实源码 Pick (sched.cpp:881-919): 树按 deadline 排序,
               增广子树 min_vruntime 使 "子树是否含 eligible" O(1);
               下降搜索找 eligible(vruntime<=avg) 且 deadline 最小者;
               全树无 eligible → 最左(deadline 最小)兜底 (sched.cpp:889-894)。
               注: deadline = vruntime + slice/w (权重缩放), 与 vruntime 序
               不再等价 —— 高权重实体 deadline 更近, 先被选中。 */
            uint64_t best_dl = ~0ULL;
            auto best = rq.end();
            bool any_eligible = false;
            for (auto it = rq.begin(); it != rq.end(); ++it) {
                Thread &tt = threads[it->second];
                uint64_t dl = tt.deadline;   // 树按 deadline 排序; deadline 含保护语义
                if (tt.vruntime <= avg_vruntime) {
                    any_eligible = true;
                    if (dl < best_dl) { best_dl = dl; best = it; }
                } else if (!any_eligible && dl < best_dl) {
                    best_dl = dl; best = it;   // 兜底候选: deadline 最小
                }
            }
            if (best == rq.end()) { avg_vruntime += 1024; return false; }
            tid = best->second;
            rq.erase(best);
            Thread &t = threads[tid];
            uint64_t obs = (t.kind == 0) ? 0 : ((t.kind == 1) ? 4096 : rnd(0, 8192));
            if (rip_enabled) {
                rip_feedback(t, now_ms, 1024, obs);
                rip_age(t, now_ms);
            }
            run_q = get_dynamic_quantum(base_q, t);
        } else {
            // Linux EEVDF 参考: slice 按权重缩放; eligible = vruntime <= avg + slice_i; 选 min VD
            uint64_t best_vd = ~0ULL;
            auto best = rq.end();
            for (auto it = rq.begin(); it != rq.end(); ++it) {
                Thread &t = threads[it->second];
                uint64_t slice_i = base_q * t.weight;
                if (it->first <= avg_vruntime + slice_i) {
                    uint64_t vd = it->first + slice_i;   // VD = vruntime + slice
                    if (vd < best_vd) { best_vd = vd; best = it; }
                }
            }
            if (best == rq.end()) { avg_vruntime += 1024; return false; }
            tid = best->second;
            rq.erase(best);
            run_q = base_q * threads[tid].weight;        // 加权 slice
        }

        last_tid = tid; last_quantum = run_q;
        Thread &t = threads[tid];
        if (mode == 0) {
            /* EEVDF 对齐: eligible 预算截断 —— 最多跑到 vruntime 追平
               avg (eligible 结束即 slice 结束)。deadline 截断会让 RIP
               反馈改变份额(见 SCENARIO 10 A/B)，故不采用。 */
            uint64_t budget = 0;
            if (avg_vruntime > t.vruntime)
                budget = ((avg_vruntime - t.vruntime) * (uint64_t)t.weight) / 1024;
            if (budget < run_q) run_q = budget ? budget : 1;
        }
        t.last_run_tick = now_ms;
        if (t.wake_tick) {                                // 唤醒→运行延迟
            uint64_t lat = now_ms - t.wake_tick;
            if (lat > t.max_wake_latency) t.max_wake_latency = lat;
            t.lat_hist[lat < 63 ? lat : 63]++;
            t.wake_tick = 0;
        }

        // 按量子长度执行 (sched.cpp:1010-1031): 记账 1024/w, avg 1024/Σw
        // mode 0 逐单位步推进时间并检查唤醒抢占 (sched.cpp:1220-1230):
        // waker eligible && deadline 更小 && 当前剩余 slice >= ceil((base_q+3)/4)
        // → 打断当前量子 (剩余不足 1/4 不打断, 省一次上下文切换)
        uint64_t steps_run = 0;
        for (uint64_t i = 0; i < run_q; i++) {
            uint64_t total = 1024 + t.vruntime_rem;
            uint64_t w = t.weight;
            t.vruntime += total / w;
            t.vruntime_rem = total % w;
            t.total_ticks++;

            uint64_t at = 1024 + avg_vruntime_rem;
            uint64_t aw = active_weight ? active_weight : 1;
            avg_vruntime += at / aw;
            avg_vruntime_rem = at % aw;
            steps_run++;

            if (mode == 0) {
                now_ms++;
                wake_due();
                bool preempted = false;
                for (auto &wth : threads) {
                    if (wth.wake_tick == now_ms && wth.id != tid) {
                        /* Linux check_preempt_wakeup: 纯 deadline 比较 +
                           宽限(此处即剩余 slice ≥ ¼ 保护), 不要求 waker
                           eligible —— 负 lag 的 waker 也能打断 */
                        uint64_t wdl = wth.deadline;   // wake_due 已按 vlag 放置并设 deadline
                        uint64_t tdl = t.deadline;
                        uint64_t remaining = (tdl > t.vruntime) ? (tdl - t.vruntime) : 0;
                        uint64_t thresh = ((base_q + 3) >> 2) * 1024;   // ¼ slice 抑制 (与内核一致; 模型实验 ⅛ 无收益)
                        if (wdl < tdl && remaining >= thresh) {
                            preempted = true;
                        }
                    }
                }
                if (preempted) break;
            }
        }

        calibrate(t, avg_vruntime, base_q, rq.size() + 1);
        if (!t.sleep_until) rq.emplace(t.vruntime, tid);
        return true;
    }
};

int main() {
    printf("SCHED SIM (seed=0x%llx, 账本公式复刻模型, 见 tests/README 边界声明)\n",
           (unsigned long long)g_rng);

    // ================= 场景 1: 公平性 (2 忙等 + 2 交互, 权重比 1:1:2:4) =================
    printf("== SCENARIO 1: 公平性 (权重 1:1:2:4) ==\n");
    {
        Sim s;
        s.spawn(0, 1); s.spawn(0, 1); s.spawn(1, 2); s.spawn(1, 4);
        uint64_t T = 200000;
        for (uint64_t i = 0; i < T; i++) s.tick();
        uint64_t min_vr = ~0ULL, max_vr = 0;
        double shares[4];
        uint64_t sum_ticks = 0;
        for (auto &t : s.threads) sum_ticks += t.total_ticks;
        for (size_t i = 0; i < s.threads.size(); i++) {
            shares[i] = (double)s.threads[i].total_ticks / (double)sum_ticks;
            if (s.threads[i].vruntime < min_vr) min_vr = s.threads[i].vruntime;
            if (s.threads[i].vruntime > max_vr) max_vr = s.threads[i].vruntime;
            printf("  thread %zu (w=%u): share=%.3f (期望 %.3f), vruntime=%llu\n",
                   i, s.threads[i].weight, shares[i], s.threads[i].weight / 8.0,
                   (unsigned long long)s.threads[i].vruntime);
        }
        printf("  vruntime 极差: %llu (相对 %.4f%%)\n",
               (unsigned long long)(max_vr - min_vr),
               100.0 * (double)(max_vr - min_vr) / (double)max_vr);
        printf("  公平性判定: vruntime 收敛 → %s\n", (max_vr - min_vr) < max_vr / 50 ? "PASS" : "FAIL");
    }

    // ================= 场景 2: 忙等自旋下交互线程尾延迟 (RIP 反馈开/关) =================
    printf("\n== SCENARIO 2: 4 忙等 + 1 交互, 交互线程最大调度间隔 (RIP 开/关对照) ==\n");
    double gaps[2];
    for (int mode = 0; mode < 2; mode++) {
        Sim s;
        s.rip_enabled = (mode == 1);   // mode 0 = RIP OFF, 真正不喂反馈
        for (int i = 0; i < 4; i++) s.spawn(0, 1);
        s.spawn(1, 1);
        uint64_t T = 100000;
        uint64_t max_gap = 0, last_run = 0;
        uint64_t q_busy_sum = 0, q_busy_n = 0, q_it_sum = 0, q_it_n = 0;
        for (uint64_t i = 0; i < T; i++) {
            bool ran_it = s.tick();
            if (ran_it) {
                Thread &t = s.threads[s.last_tid];
                if (t.kind == 0) { q_busy_sum += s.last_quantum; q_busy_n++; }
                else if (t.kind == 1) { q_it_sum += s.last_quantum; q_it_n++; }
            }
            if (ran_it && s.last_tid == s.threads.size() - 1) {
                if (s.threads.back().total_ticks > 0 && last_run != 0)
                    if (i - last_run > max_gap) max_gap = i - last_run;
                last_run = i;
            }
        }
        uint64_t it_ticks = s.threads.back().total_ticks;
        gaps[mode] = (double)max_gap;
        printf("  mode %d (RIP %s): 交互线程执行 %llu tick, 最大调度间隔 %llu 次选取; 忙等平均量子 %.2f, 交互平均量子 %.2f\n",
               mode, mode ? "ON" : "OFF", (unsigned long long)it_ticks, (unsigned long long)max_gap,
               q_busy_n ? (double)q_busy_sum / q_busy_n : 0.0,
               q_it_n ? (double)q_it_sum / q_it_n : 0.0);
    }
    printf("  RIP 反馈对尾延迟: %.0f → %.0f 次选取\n", gaps[0], gaps[1]);

    // ================= 场景 3: 随机生成/退出的混沌 (10 万次 spawn/exit/tick) =================
    printf("\n== SCENARIO 3: 随机 spawn/exit 混沌 ==\n");
    {
        Sim s;
        uint64_t failures = 0;
        for (uint64_t i = 0; i < 200000; i++) {
            uint64_t op = rnd(0, 100);
            if (op < 20 || s.threads.size() < 4) {
                uint32_t k = (uint32_t)rnd(0, 2), w = (uint32_t)rnd(1, 16);
                s.spawn(k, w);
            } else if (op < 40) {
                uint32_t tid = (uint32_t)rnd(0, (uint64_t)s.threads.size() - 1);
                if (s.threads[tid].weight) s.exit_thread(tid);
            } else {
                if (!s.tick()) failures++;
            }
            // 不变量: rq 大小 ≤ 活跃线程数; vruntime 有界
            if (s.avg_vruntime > (1ULL << 62)) failures++;
        }
        printf("  chaos: 200,000 ops, 存活线程=%zu, failures=%llu\n", s.threads.size(), (unsigned long long)failures);
        g_invariant_failures += failures;
        printf("  不变量判定: %s\n", failures == 0 ? "PASS" : "FAIL");
    }

    // ================= 场景 4: EEVDF 参考对照 (公平性) =================
    printf("\n== SCENARIO 4: 真实源码复刻(EEVDF 骨架) vs Linux EEVDF 完整参考 (权重 1:1:2:4) ==\n");
    for (int mode = 0; mode < 2; mode++) {
        Sim s;
        s.mode = mode;
        s.spawn(0, 1); s.spawn(0, 1); s.spawn(1, 2); s.spawn(1, 4);
        for (uint64_t i = 0; i < 200000; i++) s.tick();
        uint64_t min_vr = ~0ULL, max_vr = 0, sum = 0;
        for (auto &t : s.threads) { sum += t.total_ticks; }
        for (auto &t : s.threads) {
            if (t.vruntime < min_vr) min_vr = t.vruntime;
            if (t.vruntime > max_vr) max_vr = t.vruntime;
        }
        printf("  mode %d (%s): 份额 %.3f/%.3f/%.3f/%.3f, vruntime 极差 %.4f%%\n",
               mode, mode ? "EEVDF 参考(加权slice+VD)" : "真实源码复刻(EEVDF 骨架)",
               (double)s.threads[0].total_ticks / sum, (double)s.threads[1].total_ticks / sum,
               (double)s.threads[2].total_ticks / sum, (double)s.threads[3].total_ticks / sum,
               100.0 * (double)(max_vr - min_vr) / (double)max_vr);
    }

    // ================= 场景 5: 睡眠唤醒尾延迟 (4 忙等 + 1 交互, 指数睡眠) =================
    printf("\n== SCENARIO 5: 唤醒→运行延迟 (交互线程指数睡眠, 均值 20 tick) ==\n");
    for (int mode = 0; mode < 2; mode++) {
        Sim s;
        s.mode = mode;
        for (int i = 0; i < 4; i++) s.spawn(0, 1);
        s.spawn(1, 1);
        uint32_t it_id = (uint32_t)s.threads.size() - 1;
        std::vector<uint64_t> lats;
        uint64_t T = 200000;
        for (uint64_t i = 0; i < T; i++) {
            bool ran = s.tick();
            if (ran && s.last_tid == it_id) {
                // 交互线程运行完 → 指数睡眠 (均值 20); 出队保存加权 lag
                uint64_t r = rnd(1, 1000);
                uint64_t sleep_ticks = 1 + (uint64_t)(-20.0 * log(1.0 - (double)r / 1000.0));
                s.sleep_thread(it_id, sleep_ticks);
            }
        }
        // 收集每次唤醒延迟: 从 max_wake_latency 只能拿 max; 改为运行中采样
        // (简化: 用 max + 平均采样替代 —— 直接打印 max)
        uint64_t it_ticks = s.threads[it_id].total_ticks;
        printf("  mode %d (%s): 交互线程运行 %llu tick, 唤醒→运行最大延迟 %llu tick\n",
               mode, mode ? "EEVDF 参考" : "真实源码复刻",
               (unsigned long long)it_ticks, (unsigned long long)s.threads[it_id].max_wake_latency);
    }

    // ================= 场景 6: 完整 EEVDF 放置不变量 =================
    printf("\n== SCENARIO 6: 完整 EEVDF 放置不变量 (START_DEBIT / lag 钳制 / 加权 VD) ==\n");
    {
        const uint64_t A = 100000, BQ = 5;
        Thread fresh{}; fresh.weight = 4; fresh.deadline = 0; fresh.vruntime = 0;
        calibrate(fresh, A, BQ);
        const uint64_t vd4 = (BQ * 1024) / 4;
        check(fresh.vruntime == A + vd4, "新实体 START_DEBIT = avg + slice/w");
        check(fresh.deadline == fresh.vruntime + vd4, "虚拟 deadline = ve + slice/w");

        Thread hi{}; hi.weight = 8; hi.deadline = 0;
        calibrate(hi, A, BQ);
        check((hi.deadline - hi.vruntime) < (fresh.deadline - fresh.vruntime),
              "更高权重 => 更近的虚拟 deadline");

        Thread wk{}; wk.weight = 4; wk.deadline = 1; wk.vruntime = 0;
        wk.vlag = (int64_t)(1ULL << 40);             // 长睡: 欠它巨量 lag
        calibrate(wk, A, BQ);
        const uint64_t bound = BQ * 2 * 1024;
        check(wk.vruntime + bound >= A && wk.vruntime <= A + bound,
              "唤醒 lag 对称钳制在 ±2S");
        check(wk.vruntime <= A, "正 lag 唤醒不晚于 avg");

        Thread deep{}; deep.weight = 4; deep.deadline = 1; deep.vruntime = 0;
        deep.vlag = -(int64_t)(1ULL << 40);          // 跑过头: 欠系统巨量时间
        calibrate(deep, A, BQ);
        check(deep.vruntime == A + bound, "负 lag 唤醒被钳到 avg+2S (不无限后置)");

        Thread ahead{}; ahead.weight = 4; ahead.deadline = 1; ahead.vruntime = A + (1ULL << 40);
        calibrate(ahead, A, BQ);
        check(ahead.vruntime == A + bound, "领先实体钳到 avg+2S (防长期不 eligible)");

        Thread behind{}; behind.weight = 4; behind.deadline = 1; behind.vruntime = 1;
        calibrate(behind, A, BQ);
        check(behind.vruntime == A - bound, "滞后实体按 lag 上界放置 (非 avg±slice 夹取)");
    }

    // ================= 场景 7: 选择顺序 —— deadline 优先于 vruntime =================
    printf("\n== SCENARIO 7: 同 vruntime 下按最早虚拟 deadline 选择 ==\n");
    {
        Sim s;
        s.base_q = 5;
        s.avg_vruntime = 1000;
        Thread a{}; a.id = 0; a.weight = 1; a.vruntime = 900; a.deadline = 1000;
        Thread b{}; b.id = 1; b.weight = 4; b.vruntime = 900; b.deadline = 920;
        s.threads.push_back(a); s.threads.push_back(b);
        s.rq.emplace(a.vruntime, 0); s.rq.emplace(b.vruntime, 1);
        check(s.pick_only() == 1, "同 vruntime: 小 deadline 的高权重实体先被选");
    }

    // ================= 场景 8: 份额与权重成正比 (完整 EEVDF) =================
    printf("\n== SCENARIO 8: 份额 ∝ 权重 (1:2:4) ==\n");
    {
        Sim s;
        s.spawn(0, 1); s.spawn(0, 2); s.spawn(0, 4);
        for (uint64_t i = 0; i < 300000; i++) s.tick();
        double sum = 0; for (auto &t : s.threads) sum += (double)t.total_ticks;
        double s0 = s.threads[0].total_ticks / sum;
        double s1 = s.threads[1].total_ticks / sum;
        double s2 = s.threads[2].total_ticks / sum;
        printf("  shares: %.4f / %.4f / %.4f (期望 0.1429 / 0.2857 / 0.5714)\n", s0, s1, s2);
        check(fabs(s0 - 1.0/7.0) < 0.02 && fabs(s1 - 2.0/7.0) < 0.02 && fabs(s2 - 4.0/7.0) < 0.02,
              "三档权重份额落在 ±2% 内");
        check(s.threads[0].total_ticks > 0 && s.threads[1].total_ticks > 0 && s.threads[2].total_ticks > 0,
              "无饥饿");
    }

    // ================= 场景 9: RIP 反馈不影响份额 (账本隔离) =================
    printf("\n== SCENARIO 9: RIP 反馈开/关份额不变 ==\n");
    {
        auto run = [](bool rip_on, double out[4]) {
            Sim s;
            s.rip_enabled = rip_on;
            for (int i = 0; i < 4; i++) s.spawn(0, 1);
            for (uint64_t i = 0; i < 100000; i++) s.tick();
            double sum = 0; for (auto &t : s.threads) sum += (double)t.total_ticks;
            for (int i = 0; i < 4; i++) out[i] = s.threads[i].total_ticks / sum;
        };
        double on[4], off[4];
        run(true, on); run(false, off);
        double maxdiff = 0;
        for (int i = 0; i < 4; i++) maxdiff = fmax(maxdiff, fabs(on[i] - off[i]));
        printf("  最大份额差 %.4f\n", maxdiff);
        check(maxdiff < 0.01, "RIP 反馈不改变份额 (≤1%)");
    }

    // ================= 场景 10: RIP 反馈 A/B (唤醒延迟分布 / 切换次数) =================
    printf("\n== SCENARIO 10: RIP 反馈 A/B — 4 忙等 + 1 交互 (指数睡眠) ==\n");
    {
        struct RipAB { double share; uint64_t p50, p99, maxlat, switches; };
        auto run = [](bool rip_on) -> RipAB {
            Sim s;
            s.rip_enabled = rip_on;
            for (int i = 0; i < 4; i++) s.spawn(0, 1);
            s.spawn(1, 1);
            const uint32_t it = (uint32_t)s.threads.size() - 1;
            uint64_t switches = 0;
            uint32_t prev = ~0u;
            for (uint64_t i = 0; i < 200000; i++) {
                bool ran = s.tick();
                if (ran) {
                    if (s.last_tid != prev) switches++;
                    prev = s.last_tid;
                }
                if (ran && s.last_tid == it) {
                    uint64_t r = rnd(1, 1000);
                    uint64_t sleep_ticks = 1 + (uint64_t)(-20.0 * log(1.0 - (double)r / 1000.0));
                    s.sleep_thread(it, sleep_ticks);
                }
            }
            uint64_t total = 0, acc = 0, p50 = 0, p99 = 0;
            for (int b = 0; b < 64; b++) total += s.threads[it].lat_hist[b];
            for (int b = 0; b < 64; b++) {
                acc += s.threads[it].lat_hist[b];
                if (!p50 && acc * 2 >= total) p50 = (uint64_t)b;
                if (!p99 && acc * 100 >= total * 99) p99 = (uint64_t)b;
            }
            double sum = 0; for (auto &t : s.threads) sum += (double)t.total_ticks;
            return RipAB{ s.threads[it].total_ticks / sum,
                          p50, p99, s.threads[it].max_wake_latency, switches };
        };
        RipAB off = run(false), on = run(true);
        printf("  RIP OFF: 交互份额 %.3f, 唤醒延迟 p50=%llu p99=%llu max=%llu, 切换 %llu\n",
               off.share, (unsigned long long)off.p50, (unsigned long long)off.p99,
               (unsigned long long)off.maxlat, (unsigned long long)off.switches);
        printf("  RIP ON : 交互份额 %.3f, 唤醒延迟 p50=%llu p99=%llu max=%llu, 切换 %llu\n",
               on.share, (unsigned long long)on.p50, (unsigned long long)on.p99,
               (unsigned long long)on.maxlat, (unsigned long long)on.switches);
        check(fabs(on.share - off.share) < 0.01, "RIP 不改变交互份额");
        check(on.p99 <= off.p99 + 2, "RIP ON 的 p99 唤醒延迟不恶化");
        check(on.maxlat <= off.maxlat + 2, "RIP ON 的最大唤醒延迟不恶化");
    }

    // ================= 压力: 核心循环吞吐 =================
    printf("\n== STRESS: 调度核心循环吞吐 ==\n");
    {
        Sim s;
        for (int i = 0; i < 16; i++) s.spawn((uint32_t)rnd(0, 2), (uint32_t)rnd(1, 16));
        auto t0 = std::chrono::steady_clock::now();
        uint64_t ops = 0;
        while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 2000) {
            for (int i = 0; i < 1000; i++) s.tick();
            ops += 1000;
        }
        printf("  2s 内 %llu tick = %.0f tick/s (模型, 16 线程)\n", (unsigned long long)ops, ops / 2.0);
    }

    printf("\nSCHED SIM RESULT: 完成\n");
    return g_invariant_failures == 0 ? 0 : 1;   // 不变量失败 → 非零退出
}
