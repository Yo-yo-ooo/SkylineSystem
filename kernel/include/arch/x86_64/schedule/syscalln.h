//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
#pragma once
#ifndef _X86_64_SYSCALLN_H_
#define _X86_64_SYSCALLN_H_

#define SYSCALL_FOPEN           0
#define SYSCALL_FWRITE          1
#define SYSCALL_FREAD           2
#define SYSCALL_FCLOSE          3
#define SYSCALL_FLSEEK          4
#define SYSCALL_FSIZE           5

#define SYSCALL_THREAD_LAUNCH   6
#define SYSCALL_GETTID          7
#define SYSCALL_GETPID          8
#define SYSCALL_EXIT            9
#define SYSCALL_PMMAP           10
#define SYSCALL_YIELD           11
#define SYSCALL_LOAD            12
#define SYSCALL_LAUNCH          13

#define SYSCALL_MMAP            14
#define SYSCALL_MUNMAP          15

#define SYSCALL_SYSINFO         16

/* 补全后段编号的命名宏 (原 syscall.cpp 用裸数字 17-26) */
#define SYSCALL_TIME            17
#define SYSCALL_ARCH_PRCTL      18
#define SYSCALL_KILL            19
#define SYSCALL_GETRANDOM       20
#define SYSCALL_DEV_MMAP        21
#define SYSCALL_DBGSOUT         24
#define SYSCALL_DEV_GETINFO     25
#define SYSCALL_DEV_IOCTL       26
#define SYSCALL_MONOTONIC_MS    27   /* 毫秒级单调时钟 */
#define SYSCALL_SLEEP_MS        28   /* 毫秒级真睡眠 */

/* ---- kmod 治理自省槽（固定契约；实现由 Tier0 kmod 子系统提供） ---- */
#define SYSCALL_KMOD_INFO       29   /* 写模块表快照，返回记录数；语义固定 */
#define SYSCALL_KMOD_PROBE      30   /* 诊断探针：返回 MAGIC|impl_generation<<32；
                                        语义固定，实现允许被治理层热替换 */

/* ---- 调试/实验槽（32..63 保留区；不进 0..31 固定契约表） ----
 * 32: sched_ctl. a0=0 GET -> 解析后的进度反馈模式;
 *     a0=1 SET(a1=mode 0..3) -> 新解析模式; 其它 -EINVAL。 */
#define SYSCALL_SCHED_CTL       32

#endif