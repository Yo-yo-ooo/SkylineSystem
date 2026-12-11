//SPDX-FileCopyrightText: 2026 Yo-yoo-ooo
//SPDX-License-Identifier: GPL-2.0-only

#include <klib/klib.h>

extern "C" {

typedef uint64_t __attribute__((__may_alias__, aligned(1))) unaligned_uint64_t;
typedef uint32_t __attribute__((__may_alias__, aligned(1))) unaligned_uint32_t;
typedef uint16_t __attribute__((__may_alias__, aligned(1))) unaligned_uint16_t;

func_optimize(3) void *memset_fscpuf(void *dst, const int32_t val, size_t n) {
    void *ret = dst;
    uint8_t *d = (uint8_t *)dst;
    uint8_t c = (uint8_t)val;

#if defined(__x86_64__)
    if (n >= 48) {
        asm volatile ("rep stosb"
                      : "+D"(dst), "+c"(n)
                      : "a"(val)
                      : "memory");
        return ret;
    }
#else
    if (n >= sizeof(uint64_t)) {
        size_t align = (uintptr_t)d & 7;
        if (align) {
            size_t head = 8 - align;
            if (head > n) head = n;
            for (size_t i = 0; i < head; i++) d[i] = c;
            d += head;
            n -= head;
        }

        uint64_t val64 = (uint64_t)c;
        val64 |= val64 << 8;
        val64 |= val64 << 16;
        val64 |= val64 << 32;

        while (n >= 64) {
            ((unaligned_uint64_t *)d)[0] = val64;
            ((unaligned_uint64_t *)d)[1] = val64;
            ((unaligned_uint64_t *)d)[2] = val64;
            ((unaligned_uint64_t *)d)[3] = val64;
            ((unaligned_uint64_t *)d)[4] = val64;
            ((unaligned_uint64_t *)d)[5] = val64;
            ((unaligned_uint64_t *)d)[6] = val64;
            ((unaligned_uint64_t *)d)[7] = val64;
            d += 64;
            n -= 64;
        }

        while (n >= 8) {
            *(unaligned_uint64_t *)d = val64;
            d += 8;
            n -= 8;
        }
    }
#endif

    while (n--) *d++ = c;
    return ret;
}

func_optimize(3) void *memcpy_fscpuf(void *dst, const void *src, size_t n) {
    void *ret = dst;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

#if defined(__x86_64__)
    if (n >= 16) {
        asm volatile ("rep movsb"
                      : "+D"(dst), "+S"(src), "+c"(n)
                      :: "memory");
        return ret;
    }
#else
    if (n >= sizeof(uint64_t)) {
        size_t align = (uintptr_t)d & 7;
        if (align) {
            size_t head = 8 - align;
            if (head > n) head = n;
            for (size_t i = 0; i < head; i++) d[i] = s[i];
            d += head;
            s += head;
            n -= head;
        }

        while (n >= 64) {
            ((unaligned_uint64_t *)d)[0] = ((const unaligned_uint64_t *)s)[0];
            ((unaligned_uint64_t *)d)[1] = ((const unaligned_uint64_t *)s)[1];
            ((unaligned_uint64_t *)d)[2] = ((const unaligned_uint64_t *)s)[2];
            ((unaligned_uint64_t *)d)[3] = ((const unaligned_uint64_t *)s)[3];
            ((unaligned_uint64_t *)d)[4] = ((const unaligned_uint64_t *)s)[4];
            ((unaligned_uint64_t *)d)[5] = ((const unaligned_uint64_t *)s)[5];
            ((unaligned_uint64_t *)d)[6] = ((const unaligned_uint64_t *)s)[6];
            ((unaligned_uint64_t *)d)[7] = ((const unaligned_uint64_t *)s)[7];
            d += 64;
            s += 64;
            n -= 64;
        }

        while (n >= 8) {
            *(unaligned_uint64_t *)d = *(const unaligned_uint64_t *)s;
            d += 8;
            s += 8;
            n -= 8;
        }
    }
#endif

    while (n--) *d++ = *s++;
    return ret;
}

func_optimize(3) void *memmove_fscpuf(void *dst, const void *src, size_t n) {
    if (dst == src || n == 0) return dst;

    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    if (s > d) {
        // 正向拷贝
#if defined(__x86_64__)
        if (n >= 16) {
            asm volatile ("rep movsb"
                          : "+D"(dst), "+S"(src), "+c"(n)
                          :: "memory");
            return dst;
        }
        /* ============ 修复: 小尺寸正向拷贝被静默丢弃 ============
           原实现在 x86_64 上 n < 16 时既不拷贝也不 return —— 直接落到函数
           末尾 return dst, 源数据原封不动。
           受害者: ART 的 remove_child16/remove_child4 用
             _memmove(n->keys+pos, n->keys+pos+1, num_children-1-pos)
           平移 keys[] (目的地址低于源地址, 1~15 字节, 正好落进这个空洞);
           同一次删除里 children[] 的 _memmove 是 8 字节指针 ×同样元素数
           (>= 16 字节) 走 rep movsb 正常执行 —— 于是 keys[] 与 children[]
           从被删键位置起整体错位一格, num_children 还少 1。
           之后 find_child 按 keys[] 定位到**错位的** children 槽, 取出的是
           另一个 pid 的叶子, leaf_matches 失败 → art_search 返回 NULL,
           活着的 pid 被 kill(pid,0) 判死 → WM 把活窗口 drop 掉。
           art_insert_internal 的前缀调整 _memmove(n->partial, n->partial+
           prefix_diff+1, ...) 同样中招。 */
        while (n--) *d++ = *s++;
        return dst;
#else
        return memcpy_fscpuf(dst, src, n);
#endif
    } else {
        // 反向拷贝
#if defined(__x86_64__)

        d += n;
        s += n;
        
        // 先处理尾部未对齐部分
        size_t align = (uintptr_t)d & 7;
        if (align) {
            size_t tail = align;
            if (tail > n) tail = n;
            for (size_t i = 0; i < tail; i++) *--d = *--s;
            n -= tail;
        }

        // 反向主循环展开
        /* ============ 修复: 64 字节块内必须**从高到低**逐字拷贝 ============
           原实现 d/s 先整体回退 64 字节, 然后按 [0]→[7] 递增顺序搬 8 个字。
           区间重叠且 dst > src 时 (memmove 的反向场景正是如此), 写 d[0] 会盖掉
           s[1] 的源数据, 后续字读到的是已被污染的值 —— 整块被"顺移"成第一字
           的重复。ART 的 add_child16/add_child4 用
             _memmove(n->children+idx+1, n->children+idx, (nc-idx)*sizeof(void*))
           把 children[] 整体后移一槽 (dst > src, 重叠), 一旦要挪的槽数 >= 8
           (>= 64 字节) 就正好落进这个循环。 */
        while (n >= 64) {
            d -= 64; s -= 64;
            ((unaligned_uint64_t *)d)[7] = ((const unaligned_uint64_t *)s)[7];
            ((unaligned_uint64_t *)d)[6] = ((const unaligned_uint64_t *)s)[6];
            ((unaligned_uint64_t *)d)[5] = ((const unaligned_uint64_t *)s)[5];
            ((unaligned_uint64_t *)d)[4] = ((const unaligned_uint64_t *)s)[4];
            ((unaligned_uint64_t *)d)[3] = ((const unaligned_uint64_t *)s)[3];
            ((unaligned_uint64_t *)d)[2] = ((const unaligned_uint64_t *)s)[2];
            ((unaligned_uint64_t *)d)[1] = ((const unaligned_uint64_t *)s)[1];
            ((unaligned_uint64_t *)d)[0] = ((const unaligned_uint64_t *)s)[0];
            n -= 64;
        }

        while (n >= 8) {
            d -= 8; s -= 8;
            *(unaligned_uint64_t *)d = *(const unaligned_uint64_t *)s;
            n -= 8;
        }

        while (n--) *--d = *--s;
#else
        d += n;
        s += n;

        size_t align = (uintptr_t)d & 7;
        if (align) {
            size_t tail = align;
            if (tail > n) tail = n;
            for (size_t i = 0; i < tail; i++) *--d = *--s;
            n -= tail;
        }

        /* 同上: 块内必须从高到低, 否则重叠区间会被污染 */
        while (n >= 64) {
            d -= 64; s -= 64;
            ((unaligned_uint64_t *)d)[7] = ((const unaligned_uint64_t *)s)[7];
            ((unaligned_uint64_t *)d)[6] = ((const unaligned_uint64_t *)s)[6];
            ((unaligned_uint64_t *)d)[5] = ((const unaligned_uint64_t *)s)[5];
            ((unaligned_uint64_t *)d)[4] = ((const unaligned_uint64_t *)s)[4];
            ((unaligned_uint64_t *)d)[3] = ((const unaligned_uint64_t *)s)[3];
            ((unaligned_uint64_t *)d)[2] = ((const unaligned_uint64_t *)s)[2];
            ((unaligned_uint64_t *)d)[1] = ((const unaligned_uint64_t *)s)[1];
            ((unaligned_uint64_t *)d)[0] = ((const unaligned_uint64_t *)s)[0];
            n -= 64;
        }

        while (n >= 8) {
            d -= 8; s -= 8;
            *(unaligned_uint64_t *)d = *(const unaligned_uint64_t *)s;
            n -= 8;
        }

        while (n--) *--d = *--s;
#endif
    }

    return dst;
}

func_optimize(3)
int32_t memcmp_fscpuf(const void *left, const void *right, size_t len) {
    const uint8_t *l = (const uint8_t *)left;
    const uint8_t *r = (const uint8_t *)right;

    // 8 字节块比较
    while (len >= 8) {
        uint64_t l64 = *(const unaligned_uint64_t *)l;
        uint64_t r64 = *(const unaligned_uint64_t *)r;
        if (l64 != r64) {
            uint64_t diff = l64 ^ r64;
            int byte_pos = __builtin_ctzll(diff) / 8;
            return (int32_t)l[byte_pos] - (int32_t)r[byte_pos];
        }
        l += 8;
        r += 8;
        len -= 8;
    }

    // 4 字节块比较
    while (len >= 4) {
        uint32_t l32 = *(const unaligned_uint32_t *)l;
        uint32_t r32 = *(const unaligned_uint32_t *)r;
        if (l32 != r32) {
            uint32_t diff = l32 ^ r32;
            int byte_pos = __builtin_ctz(diff) / 8;
            return (int32_t)l[byte_pos] - (int32_t)r[byte_pos];
        }
        l += 4;
        r += 4;
        len -= 4;
    }

    // 逐字节比较
    while (len--) {
        if (*l != *r) {
            return (int32_t)*l - (int32_t)*r;
        }
        l++;
        r++;
    }

    return 0;
}

func_optimize(3) void bzero(void *dst, size_t n) {
    uint8_t *d = (uint8_t *)dst;

#if defined(__x86_64__)
    if (n >= 48) {
        asm volatile ("rep stosb"
                      : "+D"(dst), "+c"(n)
                      : "a"(0)
                      : "memory");
        return;
    }
#elif defined(__riscv64)
    uint16_t cbo_size = 0;
    with_preempt_disabled({
        cbo_size = this_cpu()->cbo_size;
    });

    if (__builtin_expect(cbo_size != 0, 1)) {
        if (has_align((uint64_t)dst, cbo_size)) {
            while (n >= cbo_size) {
                asm volatile ("cbo.zero (%0)" :: "r"(dst));
                dst += cbo_size;
                n -= cbo_size;
            }
        }
    }
#endif

    if (n >= sizeof(uint64_t)) {
        size_t align = (uintptr_t)d & 7;
        if (align) {
            size_t head = 8 - align;
            if (head > n) head = n;
            for (size_t i = 0; i < head; i++) d[i] = 0;
            d += head;
            n -= head;
        }

        while (n >= 64) {
            ((unaligned_uint64_t *)d)[0] = 0;
            ((unaligned_uint64_t *)d)[1] = 0;
            ((unaligned_uint64_t *)d)[2] = 0;
            ((unaligned_uint64_t *)d)[3] = 0;
            ((unaligned_uint64_t *)d)[4] = 0;
            ((unaligned_uint64_t *)d)[5] = 0;
            ((unaligned_uint64_t *)d)[6] = 0;
            ((unaligned_uint64_t *)d)[7] = 0;
            d += 64;
            n -= 64;
        }

        while (n >= 8) {
            *(unaligned_uint64_t *)d = 0;
            d += 8;
            n -= 8;
        }
    }

    while (n--) *d++ = 0;
}

} // extern "C"