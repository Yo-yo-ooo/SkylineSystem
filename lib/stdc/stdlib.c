// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT

#include <stdlib.h>

#ifdef __x86_64__
#include <base/arch/x86_64/syscall.h>
#endif

void _Exit(){
#ifdef __x86_64__
    sys_exit(0);
#endif
    __builtin_unreachable();
}

/* ISO C: abort —— 异常终止, 不返回。
   用户态没有 SIGABRT 投递机制, 直接 sys_exit(128+SIGABRT)=134,
   与 POSIX shell 的 128+signal 退出码约定一致。 */
void abort(void) {
#ifdef __x86_64__
    sys_exit(128 + 6);
#endif
    __builtin_unreachable();
}

/* ISO C: exit —— 以给定状态码终止进程, 不返回。
   用户态没有 atexit 注册表, 也没有需要刷新的 stdio 缓冲, 直接 sys_exit。 */
void exit(int status) {
#ifdef __x86_64__
    sys_exit((uint64_t)status);
#endif
    __builtin_unreachable();
}