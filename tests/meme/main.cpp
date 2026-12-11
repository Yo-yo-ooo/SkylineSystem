// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT

// tests/meme/main.cpp — kernel/src/klib/meme.cpp 的 memmove_fscpuf 回归
//
// 背景 (2026-12 定位到的"桌面随机丢窗口"根因):
//   memmove_fscpuf 的正向路径 (src > dst) 原本只在 n >= 16 时用 rep movsb,
//   n < 16 时既不拷贝也不 return —— 直接落到函数末尾静默返回, 源数据原封不动。
//   ART 的 remove_child16/remove_child4 正是用这种"目的地址低于源地址 +
//   1~15 字节"的 memmove 平移 keys[]; 同一次删除里 children[] 的 memmove 是
//   8 字节指针 × 同样元素数 (>= 16 字节) 走 rep movsb 正常执行 —— 于是
//   keys[] 与 children[] 从被删键位置起整体错位一格, num_children 还少 1。
//   之后 find_child 按 keys[] 定位到错位的 children 槽, 取到的是另一个 pid 的
//   叶子, leaf_matches 失败 → art_search 返回 NULL → 活着的 pid 被
//   kill(pid,0) 判死 → WM 把活窗口 drop 掉。
//
// 用例: 1..64 每个长度 × 每个重叠偏移 × 两个方向, 与 libc memmove 逐字节对比。
// 单独编译 meme.cpp (而不是走 tests/common/kernel_shim.cpp 里那个转发到 libc
// 的 _memmove), 否则这个缺陷在宿主测试里永远测不出来。

#include <cstdio>
#include <cstring>
#include <cstdint>

extern "C" void *memmove_fscpuf(void *dst, const void *src, size_t n);

static void fill(uint8_t *b, size_t len) {
    for (size_t i = 0; i < len; i++) b[i] = (uint8_t)(i * 7u + 3u);
}

int main() {
    int failures = 0;
    static uint8_t got[256], expect[256];

    // ---- 重叠拷贝: 长度 1..160, 偏移 0..32, dst 在前 (src>dst) / dst 在后 (src<dst)
    for (size_t n = 1; n <= 160; n++) {
        for (size_t off = 0; off <= 32; off++) {
            for (int dir = 0; dir < 2; dir++) {
                const size_t dpos = dir ? off + 8 : off;
                const size_t spos = dir ? off     : off + 8;
                if (dpos + n > sizeof(got) || spos + n > sizeof(got)) continue;

                fill(got, sizeof(got));
                fill(expect, sizeof(expect));
                memmove_fscpuf(got + dpos, got + spos, n);
                memmove(expect + dpos, expect + spos, n);

                if (memcmp(got, expect, sizeof(got)) != 0) {
                    printf("FAIL overlap n=%zu dst=+%zu src=+%zu (%s)\n",
                           n, dpos, spos, dir ? "src<dst" : "src>dst");
                    if (++failures > 20) { printf("too many failures\n"); return 1; }
                }
            }
        }
    }

    // ---- 非重叠拷贝 (dst=+128, src=+0, n<=128 才保证落在 256 字节缓冲内)
    for (size_t n = 0; n <= 128; n++) {
        fill(got, sizeof(got));
        fill(expect, sizeof(expect));
        memmove_fscpuf(got + 128, got + 0, n);
        memmove(expect + 128, expect + 0, n);
        if (memcmp(got, expect, sizeof(got)) != 0) {
            printf("FAIL disjoint n=%zu\n", n);
            if (++failures > 20) return 1;
        }
    }

    // ---- dst == src 必须是 no-op
    fill(got, sizeof(got));
    fill(expect, sizeof(expect));
    memmove_fscpuf(got + 16, got + 16, 32);
    if (memcmp(got, expect, sizeof(got)) != 0) {
        printf("FAIL dst==src must be a no-op\n");
        failures++;
    }

    printf("memmove_fscpuf RESULT: failures=%d\n", failures);
    return failures ? 1 : 0;
}
