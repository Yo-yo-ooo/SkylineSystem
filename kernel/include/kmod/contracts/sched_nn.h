//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * kernel/include/kmod/contracts/sched_nn.h —— 调度策略的定点推理核（NN v1）
 * ============================================================================
 * 定位：这不是"调度算法"，是一个**纯函数推理核**。只做整数乘加、逐层重量化、
 * argmax；不做 I/O、不分配、不读写全局状态、不看锁。因此可被三处复用而不
 * 产生语义分叉：策略 .ko（慢路径）、宿主测试（逐位对齐训练侧模拟器）、
 * 未来的影子模式（只算不用）。
 *
 * 为什么是"级联"而不是一个更大的网络（本轮设计变更的核心）：
 *   标量 x86 上 imul 吞吐 1/cycle、add 吞吐 4/cycle，但标量三元权重的条件
 *   加减要 3~4 条 ALU 指令才能替代一条 imul —— **三元化在标量下不会更快，
 *   只把权重压小 4 倍**（L1 命中时这点体积没意义）。真正的加速只有两条：
 *   少算（级联 / 低秩）、以及每个 MAC 带更多信息。
 *   所以本设计把"快"放快路径、"强"放慢路径：
 *     Gate : 16 -> 16 -> 8          384 MAC   一眼清楚的线程到此为止
 *     Full : 48 -> 64 -> 32 -> 8   5376 MAC   只在 Gate 不自信时升级
 *   Full 的 48 维 = 16 维当前特征 + 8 槽 x 4 维历史窗口。历史窗口是 EWMA
 *   标量拿不到的信息（周期性、抖动、突发长度），"更强"来自这里，不是来自
 *   多加几层。
 *
 * 数值契约（必须与 tests/sched/nn/gen_nn.py 的模拟器逐位一致）：
 *   x, w ∈ int8; acc ∈ int32 精确累加（|acc| <= 64*127*127 < 2^21）
 *   y = clamp( (acc * mul + (1 << (shift-1))) >> shift )   shift = 15
 *   mul = round(s_x * s_w / s_a * 2^15)                    每层一个（per-tensor）
 *   bias 已折算进 acc 域：b_q = round(b / (s_x * s_w))
 *   末层用 snn_layer_final() 直接输出 raw acc（argmax 对正比例不变）
 *   ReLU 在重量化之后、clamp 之前（与训练侧一致）
 *
 * 确定性：全整数、无浮点、无表驱动分支 —— 同一组权重在任何机器上给出逐位
 *   相同的 logits。这是能挂进 selftest 的前提（对照 sched.cpp 默认路径的
 *   "逐位一致"约定）。
 * ==========================================================================*/
#ifndef _KMOD_CONTRACT_SCHED_NN_H_
#define _KMOD_CONTRACT_SCHED_NN_H_

#include <stdint.h>
#include <stddef.h>
#include <kmod/kmod_abi.h>

/* ---- 维度（改动必须升 ABI，训练侧同步） ------------------------------ */
#define SNN_FEAT_N      16   /* 当前特征维 */
#define SNN_HIST_SLOT    8   /* 历史槽数 */
#define SNN_HIST_DIM     4   /* 每槽：wake_period / run_len / ipc / wait */
#define SNN_TFEAT_N     (SNN_FEAT_N + SNN_HIST_SLOT * SNN_HIST_DIM)  /* 48 */
#define SNN_CLASS_N      8
#define SNN_GATE_H      16
#define SNN_H1          64
#define SNN_H2          32

#define SNN_REQUANT_SHIFT 15

#define SNN_LF_RELU   0x01u
#define SNN_LF_FINAL  0x02u

/* ------------------------------------------------------------------------
 * 16 维当前特征 —— 每项都有确定的 kernel 侧来源，不允许"以后再补"。
 * 归一化到 int8 [-127,127]，Q7；归一化常数与训练侧必须一致。
 *
 *   #  名称            来源（thread_t / cpu_t）                  归一化
 *   0  wake_period     EWMA(唤醒间隔 ms)                          log2/8
 *   1  sleep_ratio     sleep / (sleep + run)                      1.0
 *   2  rq_depth        log2(cpu->thread_count + 1)                /8
 *   3  lag             (avg_vruntime - vruntime) / base_quantum   钳 ±1
 *   4  weight          log2(t->weight) / log2(8192)               /13
 *   5  slice_used      (now - t->last_run_time) / 上次 quantum     钳 1.0
 *   6  ipc             PMU retired / TSC（IA32_FIXED_CTR0）        /4
 *   7  llc_miss        **保留**（需 IA32_PERFEVTSELx，当前无）      置 0
 *   8  yield_rate      voluntary yield / dispatch_count           1.0
 *   9  oncpu           on-cpu 时间 / 墙钟                          1.0
 *  10  pinned          t->pinned ? 127 : 0                          -
 *  11  prio            t->priority / 15                            1.0
 *  12  dispatch_rate   log2(dispatch 增量 / s + 1)                 /12
 *  13  preempt_rate    g_sched_preempt_req 增量 / 本核 tick          1.0
 *  14  cpu_idle        dyn_ctx[cpu].idle_tsc / total_tsc            1.0
 *  15  wait_ms         EWMA(唤醒 -> 派发 延迟 ms)                   log2/6
 *
 * 历史槽（Full 独有）：每槽 4 维 = {wake_period, run_len, ipc, wait}，
 *   槽 0 最新；每次推理右移一格，无额外采样。
 * ---------------------------------------------------------------------- */

typedef struct snn_feat {
    int8_t cur[SNN_FEAT_N];
    int8_t hist[SNN_HIST_SLOT][SNN_HIST_DIM];
} snn_feat_t;

typedef struct snn_layer {
    const int8_t  *w;        /* [out][in] 行主序 */
    const int32_t *b;        /* [out]，已折算进 acc 域 */
    int32_t        mul;      /* Q15 重量化比例 */
    uint32_t       in;
    uint32_t       out;
    uint8_t        shift;
    uint8_t        flags;
} snn_layer_t;

typedef struct snn_model {
    snn_layer_t gate_l1, gate_l2;          /* 16 -> 16 -> 8 */
    snn_layer_t full_l1, full_l2, full_l3; /* 48 -> 64 -> 32 -> 8 */
    int32_t     gate_tau;                  /* top1-top2 < tau 则升级 */
    uint32_t    gate_cover_q10;            /* 标定覆盖率（诊断，不参与决策） */
} snn_model_t;

typedef struct snn_result {
    int32_t logits[SNN_CLASS_N];
    int32_t margin;      /* top1 - top2（raw acc 单位） */
    uint8_t cls;         /* 0..7 */
    uint8_t escalated;   /* 1 = 走了 Full */
} snn_result_t;

KMOD_ABI_STATIC_ASSERT(sizeof(snn_feat_t) == 48u, "snn_feat_t ABI freeze");
KMOD_ABI_STATIC_ASSERT(sizeof(snn_layer_t) == 32u, "snn_layer_t ABI freeze");
KMOD_ABI_STATIC_ASSERT(sizeof(snn_result_t) == 40u, "snn_result_t ABI freeze");

/* ---- 推理核（static inline，无外部依赖） ----------------------------- */

static inline int32_t snn_requant(int32_t acc, int32_t mul, uint32_t shift)
{
    /* |acc| <= 2^21、|mul| < 2^21 时乘积 < 2^42，无溢出。
       算术右移对负数实现为 floor（GCC/Clang，x86 sar）。 */
    int64_t t = (int64_t)acc * (int64_t)mul;
    t += (int64_t)1 << (shift - 1u);
    return (int32_t)(t >> shift);
}

static inline int8_t snn_sat8(int32_t v)
{
    if (v > 127) return (int8_t)127;
    if (v < -127) return (int8_t)-127;
    return (int8_t)v;
}

/* 中间层：in/out 在调用点传字面量时 GCC 完全展开。
 * 4 路累加器是必须的 —— 单累加器时 `acc += w*x` 形成 imul(3c)+add(1c)
 * 的依赖链，实测 3.2 cycles/MAC；4 路并联后压到 ~1.1 cycles/MAC
 * （imul 吞吐 1/cycle 成为上限）。这一条在宿主机上可复现，见
 * tests/sched/nn/nn_bench.c。 */
static inline void snn_layer_fwd(const snn_layer_t *L, const int8_t *x,
                                 uint32_t in, uint32_t out, int8_t *y)
{
    for (uint32_t o = 0; o < out; o++) {
        const int8_t *row = L->w + (size_t)o * in;
        int32_t a0 = L->b[o], a1 = 0, a2 = 0, a3 = 0;
        uint32_t i = 0;
        for (; i + 4u <= in; i += 4u) {
            a0 += (int32_t)row[i + 0u] * (int32_t)x[i + 0u];
            a1 += (int32_t)row[i + 1u] * (int32_t)x[i + 1u];
            a2 += (int32_t)row[i + 2u] * (int32_t)x[i + 2u];
            a3 += (int32_t)row[i + 3u] * (int32_t)x[i + 3u];
        }
        for (; i < in; i++)
            a0 += (int32_t)row[i] * (int32_t)x[i];
        int32_t acc = (a0 + a1) + (a2 + a3);
        int32_t t = snn_requant(acc, L->mul, SNN_REQUANT_SHIFT);
        if (L->flags & SNN_LF_RELU)
            t = (t > 0) ? t : 0;
        y[o] = snn_sat8(t);
    }
}

/* 末层：直接吐 int32 acc，省一次无意义的重量化 */
static inline void snn_layer_final(const snn_layer_t *L, const int8_t *x,
                                   uint32_t in, uint32_t out, int32_t *v)
{
    for (uint32_t o = 0; o < out; o++) {
        const int8_t *row = L->w + (size_t)o * in;
        int32_t a0 = L->b[o], a1 = 0, a2 = 0, a3 = 0;
        uint32_t i = 0;
        for (; i + 4u <= in; i += 4u) {
            a0 += (int32_t)row[i + 0u] * (int32_t)x[i + 0u];
            a1 += (int32_t)row[i + 1u] * (int32_t)x[i + 1u];
            a2 += (int32_t)row[i + 2u] * (int32_t)x[i + 2u];
            a3 += (int32_t)row[i + 3u] * (int32_t)x[i + 3u];
        }
        for (; i < in; i++)
            a0 += (int32_t)row[i] * (int32_t)x[i];
        v[o] = (a0 + a1) + (a2 + a3);
    }
}

static inline uint32_t snn_argmax_idx(const int32_t *v)
{
    uint32_t bi = 0;
    for (uint32_t i = 1; i < SNN_CLASS_N; i++)
        if (v[i] > v[bi]) bi = i;
    return bi;
}

static inline int32_t snn_margin_of(const int32_t *v)
{
    int32_t b1 = v[0], b2 = INT32_MIN;
    for (uint32_t i = 1; i < SNN_CLASS_N; i++) {
        if (v[i] > b1) { b2 = b1; b1 = v[i]; }
        else if (v[i] > b2) { b2 = v[i]; }
    }
    return (b2 == INT32_MIN) ? b1 : (b1 - b2);
}

/* Gate：16 -> 16 -> 8，约 384 MAC */
static inline void snn_gate(const snn_model_t *m, const int8_t cur[SNN_FEAT_N],
                            int32_t logits[SNN_CLASS_N])
{
    int8_t h[SNN_GATE_H];
    snn_layer_fwd(&m->gate_l1, cur, SNN_FEAT_N, SNN_GATE_H, h);
    snn_layer_final(&m->gate_l2, h, SNN_GATE_H, SNN_CLASS_N, logits);
}

static inline void snn_pack(const snn_feat_t *f, int8_t t[SNN_TFEAT_N])
{
    for (uint32_t i = 0; i < SNN_FEAT_N; i++) t[i] = f->cur[i];
    for (uint32_t s = 0; s < SNN_HIST_SLOT; s++)
        for (uint32_t d = 0; d < SNN_HIST_DIM; d++)
            t[SNN_FEAT_N + s * SNN_HIST_DIM + d] = f->hist[s][d];
}

/* Full：48 -> 64 -> 32 -> 8，约 5376 MAC */
static inline void snn_full(const snn_model_t *m, const snn_feat_t *f,
                            int32_t logits[SNN_CLASS_N])
{
    int8_t t[SNN_TFEAT_N], h1[SNN_H1], h2[SNN_H2];
    snn_pack(f, t);
    snn_layer_fwd(&m->full_l1, t, SNN_TFEAT_N, SNN_H1, h1);
    snn_layer_fwd(&m->full_l2, h1, SNN_H1, SNN_H2, h2);
    snn_layer_final(&m->full_l3, h2, SNN_H2, SNN_CLASS_N, logits);
}

/* 级联：Gate 自信就用 Gate，否则升级 Full。cls 恒为 0..7。 */
static inline void snn_infer(const snn_model_t *m, const snn_feat_t *f,
                             snn_result_t *out)
{
    snn_gate(m, f->cur, out->logits);
    out->margin = snn_margin_of(out->logits);
    out->cls = (uint8_t)snn_argmax_idx(out->logits);
    out->escalated = 0u;

    if (out->margin < m->gate_tau) {
        snn_full(m, f, out->logits);
        out->margin = snn_margin_of(out->logits);
        out->cls = (uint8_t)snn_argmax_idx(out->logits);
        out->escalated = 1u;
    }
}

#endif /* _KMOD_CONTRACT_SCHED_NN_H_ */
