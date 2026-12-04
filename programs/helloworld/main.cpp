//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* hw: 启动期自检程序 (boot-time smoke test)。
 *
 * 它是内核在桌面之后启动的第一个用户态进程, 所以这里顺带做一次
 * "系统调用返回值链路"体检: 逐个 syscall 单独接返回值, 打印出来。
 * (曾经发生过 syscall 返回值被 %rax 覆盖而全部变成 0 的事故 —— 桌面因此
 *  拿到全 0 的帧缓冲几何信息并自杀; 见 docs/debug-hang-2026-10-11.md 第 11 节。
 *  在这里留一行体检输出, 以后再出同类问题一眼可见。)
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <syscall.h>

#define SYS_GETPID_NR   8
#define SYS_GETTID_NR   7

/* ============================================================================
 * TLS 探针 (动态链接调试用)
 * ----------------------------------------------------------------------------
 * 注意 (踩过的坑): 这里**不能**写死 `%fs:0x2feb8` 这种偏移 —— 那是 libsky.so
 * 里 tls_data 的偏移, 只对动态链接的进程成立。静态程序 (hw.elf 自己) 的 TLS
 * 块只有它自己的 PT_TLS (32 字节), 写死偏移会直接读飞:
 *   Segfault: unmapped addr=0x7FA826816268, %fs=0x7FA8267E63B0
 *   差值正好 = 0x2feb8  <- 一眼看出是探针自己干的
 * 所以改成通过**真实 TLS 变量**取值, 让编译器和链接器算出正确偏移。
 * ==========================================================================*/
static __thread int probe_tls_var = -1;   /* 初值 -1, 便于判断"读到初值了" */

/* 可选: /mp/sched.mode 首行 0..3，在启动期设置调度反馈模式。
 * 同一份 ISO 只需改磁盘镜像里这个文本文件就能做 A/B（0=off 1=RIP
 * 2=PMU 3=AUTO），不必重编内核。文件缺失/非法则保持默认。 */
static int read_sched_mode_file(void) {
    FILE *f = fopen("/mp/sched.mode", "r");
    if (!f) return -1;
    char b[16] = {0};
    char *r = fgets(b, sizeof(b), f);
    fclose(f);
    if (!r) return -1;
    char *end = 0;
    long v = strtol(b, &end, 10);
    if (end == b || v < 0 || v > 3) return -1;
    return (int)v;
}

static void tls_probe(void) {
    uint64_t fs = 0;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(fs));

    /* 编译器会为这两行生成正确的 TLS 访问 (静态程序是 local-exec,
       动态程序是 GOT/TPOFF), 偏移由链接器决定, 不写死。 */
    int v = probe_tls_var;
    probe_tls_var = 0x5A5A;
    int v2 = probe_tls_var;

    char b[224];
    int n = snprintf(b, sizeof(b),
        "[hw] tls probe: fs=%llx tcb_self=%llx var_init=%d var_after=%d\n",
        (unsigned long long)fs, (unsigned long long)fs,
        (int)v, (int)v2);
    if (n > 0) syscall(SYS_DBGSOUT, (long)b, (long)n, 0, 0, 0, 0);
}

int main(void) {
    const char *msg = "Hello, World!";
    syscall(SYS_DBGSOUT, (long)msg, 16, 0, 0, 0, 0);

    tls_probe();

    /* 逐条 syscall, 每条单独接返回值 */
    uint64_t pid = syscall(SYS_GETPID_NR, 0, 0, 0, 0, 0, 0);
    uint64_t tid = syscall(SYS_GETTID_NR, 0, 0, 0, 0, 0, 0);

    char buf[128];
    int n = snprintf(buf, sizeof(buf),
                     "[hw] syscall return check: pid=%llu tid=%llu (both must be non-zero)\n",
                     (unsigned long long)pid, (unsigned long long)tid);
    if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);

    /* sched_ctl (32) 体检: GET -> SET(AUTO) -> GET.
     * 原版 QEMU/TCG 无 PMU 时 AUTO 解析成 0；定制 TCG 或真机可用时解析成 2。 */
    {
        long before = syscall(32, 0, 0, 0, 0, 0, 0);
        long set_rc = syscall(32, 1, 3, 0, 0, 0, 0);
        long after  = syscall(32, 0, 0, 0, 0, 0, 0);
        long raw    = syscall(32, 2, 0, 0, 0, 0, 0);
        long pinfo  = syscall(32, 3, 0, 0, 0, 0, 0);
        n = snprintf(buf, sizeof(buf),
                     "[hw] sched_ctl: before=%ld set_auto=%ld after=%ld raw=%ld pmu=0x%lx\n",
                     before, set_rc, after, raw, (unsigned long)pinfo);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
    }

    /* 磁盘上的 /mp/sched.mode 优先于上面的 AUTO 探针 */
    {
        int cfg = read_sched_mode_file();
        if (cfg >= 0) {
            long rc  = syscall(32, 1, cfg, 0, 0, 0, 0);
            long raw = syscall(32, 2, 0, 0, 0, 0, 0);
            n = snprintf(buf, sizeof(buf),
                         "[hw] sched.mode=%d -> resolved=%ld raw=%ld\n",
                         cfg, rc, raw);
            if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
        }
    }

    /* 跨核抢占 IPI 诊断: 向 CPU1..3 各注入一次 SCHED_VEC, 睡 50ms 后
     * 读回 IPI→Switch 延迟（ops 13..15），用 HPET 校准的 TSC/ms 换算。 */
    {
        long tpm = syscall(32, 17, 0, 0, 0, 0, 0);
        syscall(32, 18, 0, 0, 0, 0, 0);
        long sent = 0;
        for (long c = 1; c < 4; c++)
            if (syscall(32, 16, c, 0, 0, 0, 0) == 0) sent++;
        syscall(28, 50, 0, 0, 0, 0, 0);
        long n   = syscall(32, 13, 0, 0, 0, 0, 0);
        long sum = syscall(32, 14, 0, 0, 0, 0, 0);
        long mx  = syscall(32, 15, 0, 0, 0, 0, 0);
        long avg_us = (n > 0 && tpm > 0) ? (long)(((sum / n) * 1000) / tpm) : -1;
        long max_us = (mx > 0 && tpm > 0) ? (long)((mx * 1000) / tpm) : -1;
        n = snprintf(buf, sizeof(buf),
                     "[hw] ipi_lat: sent=%ld n=%ld avg_us=%ld max_us=%ld\n",
                     sent, n, avg_us, max_us);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
    }

    /* PMU 异常安全 MSR 自检：无效 MSR 的 #GP 应被捕获（read/write 都失败 → 3）。
       返回 0 说明异常表没生效或该 MSR 意外可用，需要人工核对。 */
    {
        long mask = syscall(32, 24, 0, 0, 0, 0, 0);
        n = snprintf(buf, sizeof(buf),
                     "[hw] msr_safe: failmask=%ld (3=#GP caught, 0=TCG ignores/none)\n",
                     mask);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
    }

    /* kmod 持锁者追踪：正常应为 0；STALL 全景会打印每把锁的 caller。 */
    {
        long held = syscall(32, 25, 0, 0, 0, 0, 0);
        n = snprintf(buf, sizeof(buf),
                     "[hw] kmod_locks: held=%ld (expect 0)\n", held);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
    }

    /* PMU 运行期验证辅助：自检增量 + 每 CPU lazy 初始化位图。原版 QEMU 无 PMU 时
       两者为 0；定制 TCG/真机应看到自检 >0，ready 只覆盖实际执行过惰性初始化的 CPU。 */
    {
        long st = syscall(32, 26, 0, 0, 0, 0, 0);
        long ready = syscall(32, 27, 0, 0, 0, 0, 0);
        n = snprintf(buf, sizeof(buf),
                     "[hw] pmu_selftest=%ld ready=0x%lx\n", st, ready);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
    }

    /* 每 CPU 调度统计：上下文切换 / steal 成功-尝试 / push 成功-尝试。
       启动期就有非零值说明 SMP 负载均衡路径在工作。 */
    for (long c = 0; c < 4; c++) {
        long ctx = syscall(32, 28, c, 0, 0, 0, 0);
        long steal = syscall(32, 29, c, 0, 0, 0, 0);
        long push = syscall(32, 30, c, 0, 0, 0, 0);
        n = snprintf(buf, sizeof(buf),
                     "[hw] cpu%ld: ctx=%ld steal=%ld/%ld push=%ld/%ld\n",
                     c, ctx, steal >> 32, steal & 0xFFFFFFFF,
                     push >> 32, push & 0xFFFFFFFF);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
        long q = syscall(32, 31, c, 0, 0, 0, 0);
        n = snprintf(buf, sizeof(buf), "[hw] cpu%ld: runq=%ld flags=%ld\n",
                     c, q >> 32, q & 3);
        if (n > 0) syscall(SYS_DBGSOUT, (long)buf, (long)n, 0, 0, 0, 0);
    }

    syscall(SYS_EXIT, 0, 0, 0, 0, 0, 0); // Exit
}
