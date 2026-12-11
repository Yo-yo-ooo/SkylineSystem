// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * nn_bench.c — 调度意图分类器（NN v1）的宿主基准
 * ----------------------------------------------------------------------------
 * 两件事，缺一不可：
 *   1) 逐位一致：C 推理核 vs Python 模拟器（golden 向量），任何一位不同即
 *      判失败 —— 这条保证"训练侧看到的精度就是内核侧得到的精度"。
 *   2) 真实周期：Gate / Full / 级联三种路径的 cycles/决策，含 p99。
 *      编译刻意用 -fno-tree-vectorize（+ 可选 -mno-sse），逼近内核
 *      KMOD_CXXFLAGS 的标量整数环境；否则 GCC 会向量化，测出来的数不可信。
 *
 * 构建：make -C tests/sched/nn
 * 说明：这里的绝对周期是**宿主 CPU** 的数，不是目标机；比例关系可迁移。
 * ==========================================================================*/
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "kmod/contracts/sched_nn.h"
#include "nn_weights.h"

/* 绑核：i7-1255U 这类大小核机器上，进程落在 P 核还是 E 核会让同一段
 * 代码的 p50 差 2.4 倍。不绑核测出来的"周期数"没有意义。 */
static void pin_cpu0(void)
{
#ifdef _WIN32
    SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1);
#endif
}

#define ITERS 200000

static volatile int32_t g_sink;
static uint32_t g_cyc[ITERS];

static inline uint64_t rdtsc_lf(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static void mkfeat(snn_feat_t *f, const int8_t *x)
{
    for (uint32_t i = 0; i < SNN_FEAT_N; i++) f->cur[i] = x[i];
    for (uint32_t s = 0; s < SNN_HIST_SLOT; s++)
        for (uint32_t d = 0; d < SNN_HIST_DIM; d++)
            f->hist[s][d] = x[SNN_FEAT_N + s * SNN_HIST_DIM + d];
}

static int cmpu32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void stats(const char *tag)
{
    uint32_t c[ITERS];
    for (uint32_t i = 0; i < ITERS; i++) c[i] = g_cyc[i];
    qsort(c, ITERS, sizeof(uint32_t), cmpu32);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < ITERS; i++) sum += c[i];
    printf("  %-10s mean=%6.1f  p50=%4u  p90=%4u  p99=%6u  max=%6u\n",
           tag, (double)sum / ITERS, c[ITERS / 2], c[ITERS * 9 / 10],
           c[ITERS * 99 / 100], c[ITERS - 1]);
}

int main(void)
{
    pin_cpu0();
    static snn_feat_t pool[SNN_POOL_N];
    for (uint32_t i = 0; i < SNN_POOL_N; i++)
        mkfeat(&pool[i], &snn_pool_x[i * SNN_TFEAT_N]);

    /* ---- 1) 逐位一致 -------------------------------------------------- */
    int bad = 0;
    uint32_t esc_cnt = 0;
    for (uint32_t i = 0; i < SNN_GOLDEN_N; i++) {
        snn_feat_t f;
        snn_result_t r;
        mkfeat(&f, &snn_golden_x[i * SNN_TFEAT_N]);
        snn_infer(&snn_model_v1, &f, &r);
        if ((int32_t)r.cls != snn_golden_cls[i] ||
            (int32_t)r.escalated != snn_golden_esc[i]) {
            printf("  MISMATCH cls/esc @%u: got %u/%u want %d/%d\n", i,
                   (unsigned)r.cls, (unsigned)r.escalated,
                   (int)snn_golden_cls[i], (int)snn_golden_esc[i]);
            bad++;
            continue;
        }
        for (uint32_t k = 0; k < SNN_CLASS_N; k++)
            if (r.logits[k] != snn_golden_lg[i * SNN_CLASS_N + k]) {
                printf("  MISMATCH logit[%u][%u]: got %d want %d\n", i, k,
                       (int)r.logits[k], (int)snn_golden_lg[i * SNN_CLASS_N + k]);
                bad++;
                break;
            }
    }
    printf("bit-exact: %u/%u golden vectors %s\n\n",
           SNN_GOLDEN_N - (uint32_t)bad, (unsigned)SNN_GOLDEN_N,
           bad ? "FAIL" : "OK");
    if (bad) return 1;

    /* ---- 2) 三种路径的周期 -------------------------------------------- */
    int32_t lg[SNN_CLASS_N];
    snn_result_t r;

    /* 预热 */
    for (uint32_t i = 0; i < 2000; i++) {
        snn_gate(&snn_model_v1, pool[i & (SNN_POOL_N - 1)].cur, lg);
        snn_full(&snn_model_v1, &pool[i & (SNN_POOL_N - 1)], lg);
    }

    for (uint32_t i = 0; i < ITERS; i++) {
        uint64_t t0 = rdtsc_lf();
        snn_gate(&snn_model_v1, pool[i & (SNN_POOL_N - 1)].cur, lg);
        uint64_t t1 = rdtsc_lf();
        g_cyc[i] = (uint32_t)(t1 - t0);
        g_sink += lg[0];
    }
    stats("gate");

    for (uint32_t i = 0; i < ITERS; i++) {
        uint64_t t0 = rdtsc_lf();
        snn_full(&snn_model_v1, &pool[i & (SNN_POOL_N - 1)], lg);
        uint64_t t1 = rdtsc_lf();
        g_cyc[i] = (uint32_t)(t1 - t0);
        g_sink += lg[0];
    }
    stats("full");

    esc_cnt = 0;
    for (uint32_t i = 0; i < ITERS; i++) {
        uint64_t t0 = rdtsc_lf();
        snn_infer(&snn_model_v1, &pool[i & (SNN_POOL_N - 1)], &r);
        uint64_t t1 = rdtsc_lf();
        g_cyc[i] = (uint32_t)(t1 - t0);
        esc_cnt += r.escalated;
        g_sink += r.cls;
    }
    stats("cascade");
    printf("  escalate  = %.1f%%  (gate 覆盖 %.1f%%)\n",
           100.0 * esc_cnt / ITERS, 100.0 * (1.0 - (double)esc_cnt / ITERS));

    /* 空循环基线：rdtsc 自身开销 */
    for (uint32_t i = 0; i < ITERS; i++) {
        uint64_t t0 = rdtsc_lf();
        uint64_t t1 = rdtsc_lf();
        g_cyc[i] = (uint32_t)(t1 - t0);
        g_sink += (int32_t)i;
    }
    stats("rdtsc+loop");

    printf("\nmodel bytes: weights %u + biases %u\n",
           (unsigned)(SNN_FEAT_N * SNN_GATE_H + SNN_GATE_H * SNN_CLASS_N +
                      SNN_TFEAT_N * SNN_H1 + SNN_H1 * SNN_H2 + SNN_H2 * SNN_CLASS_N),
           (unsigned)((SNN_GATE_H + SNN_CLASS_N + SNN_H1 + SNN_H2 + SNN_CLASS_N) * 4));
    return g_sink == 12345 ? 2 : 0;
}
