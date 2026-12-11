//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * elf_dyn.cpp —— 最小 ELF 动态链接器 (内核态, 加载期重定位)
 * ----------------------------------------------------------------------------
 * 目标: 让用户态程序不再各自静态链一份 libc, 而是共享一份 /mp/libsky.so。
 *
 * 设计取舍 (为什么"内核直接加载"而不是用户态 ld.so):
 *   * 链接时用 `ld --no-dynamic-linker` 生成主程序 —— 这样 ELF 里**没有**
 *     PT_INTERP, 内核不需要先把解释器跑起来再回头加载主程序 (那要求主程序
 *     自己能在未重定位的状态下执行, 复杂度高得多);
 *   * 主程序保持 ET_EXEC (固定地址 0x400000), 内核只需给 .so 选一个基址;
 *   * 全部在加载期解析 (等价 LD_BIND_NOW), 不做 PLT 延迟绑定 ——
 *     实现简单, 而且失败一定发生在"进程还没开始跑"的时候, 好定位。
 *
 * 支持的重定位 (足够覆盖 ld 为我们的用户态产生的全部种类):
 *   .so  自身: R_X86_64_RELATIVE / 64 / GLOB_DAT / JUMP_SLOT / TPOFF64
 *   主程序   : 同上 (JUMP_SLOT / GLOB_DAT 指向 .so 的导出符号)
 * 其它类型一律**拒绝加载并打印**, 绝不放一个未重定位的槽进用户态。
 * R_X86_64_64 (S+A) 是后面补的: luajit.so 的 lj_lib_load[] 六个 luaopen_*
 * 函数指针表就是它, 缺了整份 .so 加载期直接失败。
 *
 * TLS: libsky.so 带 STATIC_TLS (非零初值的 __thread 已改成零初值, 见
 *   lib/stdc/algo/rand.c), 所以 .so 的 TLS 必须与主程序的 TLS 一起放进
 *   同一个线程块 (variant II)。做法: 把 .so 的 TLS 段放在块首, 主程序 TLS
 *   顺延 —— exec.cpp 里 tls_offset/memsz 传入的正是"顺延后的偏移", 于是
 *   %fs 基址与 TPOFF 公式天然一致。
 * ==========================================================================*/
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/schedule/syscall.h>
#include <klib/errno.h>
#include <elf/elf.h>
#include <mem/pmm.h>
#include <arch/x86_64/cpu/smap.h>   // SmapGuard

/* elf.h 把类型放在 Elf64 命名空间里; 本文件里用到很多次, 统一引入 */
using Elf64::Elf64_Ehdr;
using Elf64::Elf64_Phdr;
using Elf64::Elf64_Dyn;
using Elf64::Elf64_Sym;
using Elf64::Elf64_Rela;

#include <klib/str.h>
#define __strcpy strcpy
#define __strcmp strcmp
/* 注意: 内核的 _memcpy 是**转置序** (src, dest, size), 与 memcpy 相反。
   本文件统一用 __memcpy 的正常顺序, 不要用 _memcpy。 */

/* 读取 DT_NEEDED 指向的共享库需要文件系统接口 */
#include <fs/fc.h>
#include <fs/fd.h>
#include <elf/elf_image.h>   // kelf_read_file / kelf_validate_image

#define DL_ENABLE_LOGS 1

/* ---------- ELF 动态段常量 (kernel/include/elf/elf.h 未定义这些) ---------- */
#define DT_NULL            0
#define DT_NEEDED          1
#define DT_PLTRELSZ        2
#define DT_HASH            4
#define DT_STRTAB          5
#define DT_SYMTAB          6
#define DT_RELA            7
#define DT_RELASZ          8
#define DT_RELAENT         9
#define DT_STRSZ           10
#define DT_SYMENT          11
#define DT_PLTREL          20
#define DT_JMPREL          23
#define DT_RELACOUNT       0x6ffffff9ULL
#define DT_FLAGS           30
#define DT_FLAGS_1         0x6ffffffbULL
#define DF_STATIC_TLS      0x10

#define R_X86_64_64        1
#define R_X86_64_GLOB_DAT  6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_COPY      5
#define R_X86_64_TPOFF64   18

#define STB_LOCAL          0
#define STB_GLOBAL         1
#define STB_WEAK           2

/* 共享库的固定加载基址。选在用户栈 (高地址) 与主程序 (0x400000) 之间,
 * 远离二者, 也远离 PIE 的随机区间 [0x10000000, 0x40000000)。 */
#define DL_SO_BASE         0x0000700000000000ULL
#define DL_MAX_DEPS        4
/* 每个依赖库独占一段虚拟地址: 第 k 个 .so 落在 DL_SO_BASE + k * DL_SO_STRIDE。
 * 16MB 的间隔远大于实测的 libsky.so(0x40000) / luajit.so(0x34000), 又不会
 * 碰到用户栈。基址不同是必须的 —— 两个 .so 都映射到 DL_SO_BASE 的话, 后一个
 * 会直接盖住前一个的 PT_LOAD。 */
#define DL_SO_STRIDE       0x0000000001000000ULL

/* 导出符号条目。
 * 名字**必须复制进来**, 不能只存指向 .so 里字符串表的指针 —— 那个字符串表
 * 在目标进程的地址空间里, 重定位结束、页表切回内核之后再去解引用就会以
 * (CS=0x8, CR2=0x700000000038) 的形式把内核打崩 (实测踩过)。
 * 名字内联存放在条目里 (而不是再单独分配字符串池): 一条记录一次分配,
 * 增长时整块 realloc, 不会产生碎片, 查找也不需要二次间接。
 * 长名截断 —— C++ 修饰名可能很长, 56 字节足够区分我们导出的符号。 */
#define DL_NAME_MAX      56
#define DL_EXPORTS_INIT  256      /* 初始容量 (libsky.so 实测 287 个导出) */
#define DL_HTAB_EMPTY    0xFFFFFFFFu

struct dl_sym {
    uint32_t hash;
    uint64_t value;
    char     name[DL_NAME_MAX];
};

struct dl_obj {
    char     name[64];
    uint64_t base;          /* 运行期基址: ET_DYN 的 load_bias; ET_EXEC 为 0 */
    uint64_t bias;          /* 加到"链接期虚拟地址"上得到运行期地址的增量 */
    uint64_t img;           /* 该对象 ELF 镜像在内核里的地址 (仅主程序用) */
    uint64_t img_len;
    uint64_t symtab, strtab, syment;
    uint64_t nsym;                               /* .dynsym 条目数 (COPY 用) */
    uint64_t rela, relasz, relaent, relacount, jmprel, pltrelsz;
    uint64_t tls_memsz, tls_filesz, tls_align;   /* 来自 PT_TLS */
    uint64_t tls_src_off;                        /* PT_TLS 在文件里的偏移 */
    uint64_t tls_base;                           /* 本模块 TLS 在合并块里的起始偏移 */
    uint64_t mapped_size;                        /* PT_LOAD 覆盖的实际字节数 */
    /* 导出表: **动态分配 + 按需增长**。
       原来的固定 `dl_sym exports[512]` 有两个毛病:
         1) libsky.so 现在就有 287 个导出, 余量不足一倍; 一旦超过 512 会
            **静默丢弃**后续符号, 表现成"某个符号解析不到"的诡异链接错误;
         2) 512 × 72B ≈ 36KB/对象, 5 个对象就是 180KB 常驻 BSS, 白占内存。
       现在改为 kmalloc 增长 (容量翻倍), 用完 kfree。 */
    dl_sym  *exports;
    uint32_t nexports;
    uint32_t exports_cap;
    /* 符号名哈希索引 (开放寻址, 存 exports[] 的下标)。
     * 为什么需要: 重定位阶段每个 GLOB_DAT/JUMP_SLOT 都要查一次符号,
     * 原来是对 exports[] 线性扫描 —— 287 个导出 × 约 300 条重定位,
     * 量级是 8 万次比较; 换成哈希后每个符号基本一次命中。
     * 表长取 >= 2×nexports 的 2 的幂, 空槽用 DL_HTAB_EMPTY 标记,
     * 删除一律不做 (整表重建), 所以不必处理墓碑。 */
    uint32_t *htab;
    uint32_t  htab_sz;      /* 表长 (2 的幂); 0 表示尚未构建 */
    uint32_t  htab_cap;     /* htab 已分配的表长, 复用它避免反复 kmalloc */
    uint64_t hash_tab;      /* DT_HASH 的**链接期虚拟地址** */
    bool     is_so;         /* true = 共享库 (用于区分 TPOFF 修正) */
};

/* ------------------------------------------------------------------ */
/* 小工具                                                             */
/* ------------------------------------------------------------------ */
static inline uint64_t dl_align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }
static inline uint64_t dl_align_up(uint64_t v, uint64_t a) {
    return a ? ((v + a - 1) & ~(a - 1)) : v;
}

/* GNU/SysV ELF 符号名哈希 (与 ld 的 --hash-style=sysv 一致) */
static uint32_t dl_elf_hash(const char *s) {
    uint32_t h = 0, g;
    while (*s) {
        h = (h << 4) + (uint8_t)*s++;
        g = h & 0xF0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

/* 模块级共享状态 (文件作用域, elf_dyn_prepare 由 static 保护串行调用)。
   各模块 TLS 在合并块里的起始偏移现在存在**每个对象自己的**
   dl_obj::tls_base 里 (主程序恒为 0, .so 依次顺延) —— 多个 DT_NEEDED 之后
   一个全局 so_base 不够用了。布局固定为 [ 主程序 TLS | so[1] | so[2] | ... ]:
   - .so 用的是 initial-exec/GOTTPOFF, 它的 GOT 槽里放的是 TPOFF
     (相对**线程指针**的偏移, Variant II 下为负), 加载器可以自由修正;
   - **主程序**用的是 local-exec (编译器把偏移直接编进指令), 所以主程序的
     TLS 必须落在偏移 0 —— 否则它的 `%fs:off` 会读到 .so 的数据。
     实测: 桌面 (PIE, local-exec) 的 qsbr_slot 读到的是 .so 的 tls_data,
     于是 malloc 走了错误支路并崩溃。 */

/* g_tls_fs_off = 线程指针相对 tls_mem 的偏移, 即 ALIGN_UP(合并后总大小, align)。
 * TPOFF64 的正确算法是:
 *     TPOFF = (变量在块内的偏移) - (线程指针在块内的偏移)
 *           = (module_tls_base + addend) - g_tls_fs_off
 * 实测踩过的错误写法是 `addend - module_tls_base`: 它给出 -128, 而正确值是
 * -960 (module_base=128, 总大小=1088)。差 832 字节, 于是 `%fs + (-128)` 落进了
 * `tls_large_cache` 数组中间 —— 分配器的 `qsbr_slot` 与"某个缓存堆指针"共用
 * 同一块内存, 读出来的 slot 就是那个指针的低 32 位, malloc 于是走了错误支路
 * 并在 `lock xadd` 上崩。这个 bug 伪装成"TLS 被写坏", 查了好几轮。 */
static uint64_t g_tls_fs_off = 0;

/* 清空"指向镜像内部"的指针字段。dl_parse_dynamic 可能被调用两次 (先在内核
 * 缓冲上取 PT_TLS/DT_NEEDED, 再在目标进程页表里正式解析), 第二次之前必须
 * 把这些字段清掉 —— 否则第一次留下的"内核缓冲地址"会在用户页表下被解引用,
 * 直接内核 #PF (实测踩过: CS=0x8, CR2=0x700000000038)。 */
static void dl_reset_image_refs(dl_obj *o) {
    o->symtab = o->strtab = 0;
    o->rela = o->relasz = o->relaent = o->relacount = 0;
    o->jmprel = o->pltrelsz = 0;
    o->nsym = 0;
    /* 只清空"已用条数", **保留已分配的缓冲区** —— dl_parse_dynamic 会被调用
       两次 (先在内核缓冲上取 PT_TLS, 再在目标页表里正式解析), 保留容量可以
       让第二次不用重新 kmalloc, 也不会泄漏。缓冲区最终由 dl_exports_free 回收。
       哈希索引同理: 置 htab_sz=0 让它失效 (内容已过期), 表内存留着复用,
       dl_parse_dynamic 结束时会被重建。 */
    o->nexports = 0;
    o->htab_sz = 0;
}

/* 把"动态段里的地址"折算成运行期虚拟地址。
 * 关键点: **不要**用"小于 mapped_size 就当偏移"这种启发式 —— 实测 PIE 主程序
 * 的 DT_STRTAB/DT_RELA 是 0x40xxxx 这样的链接期虚拟地址, 而 mapped_size 只有
 * 几百 KB, 于是会被误判成偏移, 重定位就会往**文件偏移**对应的地址写, 直接把
 * 镜像写坏 (表现为用户态跳到 0x20B6 这种垃圾地址且没有任何日志)。
 * 正确做法: 一律按链接期虚拟地址处理, 加上对象的 bias。 */
static inline uint64_t dl_va(dl_obj *o, uint64_t v) { return v ? (o->bias + v) : 0; }

/* 链接期虚拟地址 -> 文件内偏移 (ELF 镜像在内存里, 只有主程序用得到) */
static uint64_t dl_vaddr_to_off(uint64_t img, uint64_t img_len, uint64_t va) {
    if (img_len < sizeof(Elf64_Ehdr)) return ~0ULL;
    Elf64_Ehdr *eh = (Elf64_Ehdr*)img;
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > img_len) return ~0ULL;
    Elf64_Phdr *ph = (Elf64_Phdr*)(img + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != 1 /* PT_LOAD */) continue;
        if (va >= ph[i].p_vaddr && va < ph[i].p_vaddr + ph[i].p_filesz)
            return ph[i].p_offset + (va - ph[i].p_vaddr);
    }
    /* 也可能直接就是文件偏移 (ET_EXEC 且链接脚本如此) */
    if (va < img_len) return va;
    return ~0ULL;
}

/* 确保导出表至少能放下 need 条记录。返回 0 成功, <0 失败 (内存不足)。
 * 增长策略: 容量翻倍, 新块 kmalloc + 拷贝 + 释放旧块。
 * 注意这里跑在**目标进程页表**下 (dl_parse_dynamic 在 SwitchPageMap 之后
 * 调用), 但 kmalloc/kfree 只碰内核堆, 与 CR3 无关, 所以是安全的。 */
static int dl_exports_reserve(dl_obj *o, uint32_t need) {
    if (need <= o->exports_cap) return 0;
    uint32_t cap = o->exports_cap ? o->exports_cap : DL_EXPORTS_INIT;
    while (cap < need) {
        if (cap > 0x100000u) return -ENOMEM;      /* 上限, 防失控 */
        cap <<= 1;
    }
    dl_sym *n = (dl_sym*)kmalloc((uint64_t)cap * sizeof(dl_sym));
    if (!n) return -ENOMEM;
    if (o->exports && o->nexports)
        __memcpy(n, o->exports, (uint64_t)o->nexports * sizeof(dl_sym));
    if (o->exports) kfree(o->exports);
    o->exports = n;
    o->exports_cap = cap;
    return 0;
}

/* 释放某个对象的导出表与哈希索引 */
static void dl_exports_free(dl_obj *o) {
    if (o->exports) { kfree(o->exports); o->exports = nullptr; }
    if (o->htab)    { kfree(o->htab);    o->htab = nullptr; }
    o->nexports = 0;
    o->exports_cap = 0;
    o->htab_sz = 0;
    o->htab_cap = 0;
}

/* 构建符号名哈希索引。
 * - 表长: >= 2×nexports 的最小 2 的幂 (负载因子 <= 0.5, 线性探测足够短);
 * - 冲突: 线性探测; 空槽才插入, 所以**先出现的同名符号优先** (与 ELF
 *   动态链接"第一个定义胜出"的顺序语义一致), 重复项自然被忽略;
 * - 不做删除, 整表重建, 因此不需要墓碑标记。
 * 必须在**导出收集完成之后**调用一次。 */
static int dl_htab_build(dl_obj *o) {
    o->htab_sz = 0;
    uint32_t n = o->nexports;
    if (n == 0) return 0;

    uint32_t sz = 16;
    while (sz < n * 2) {
        if (sz >= (1u << 24)) return -ENOMEM;     /* 上限, 防失控 */
        sz <<= 1;
    }
    /* 复用更大的旧表, 避免每次解析都 kmalloc/kfree */
    if (!o->htab || o->htab_cap < sz) {
        uint32_t *t = (uint32_t*)kmalloc((uint64_t)sz * sizeof(uint32_t));
        if (!t) return -ENOMEM;
        if (o->htab) kfree(o->htab);
        o->htab = t;
        o->htab_cap = sz;
    }
    _memset(o->htab, 0xFF, (uint64_t)sz * sizeof(uint32_t));

    const uint32_t mask = sz - 1;
    for (uint32_t i = 0; i < n; i++) {
        const dl_sym *s = &o->exports[i];
        uint32_t slot = s->hash & mask;
        for (;;) {
            uint32_t j = o->htab[slot];
            if (j == DL_HTAB_EMPTY) { o->htab[slot] = i; break; }
            if (o->exports[j].hash == s->hash &&
                __strcmp(o->exports[j].name, s->name) == 0)
                break;                            /* 重复: 保留先出现的 */
            slot = (slot + 1) & mask;
        }
    }
    o->htab_sz = sz;
    return 0;
}

/* 在**单个对象**的哈希索引里查符号; 未命中返回 nullptr */
static const dl_sym *dl_obj_find(const dl_obj *o, const char *name, uint32_t h) {
    if (!o->htab || !o->htab_sz || !o->exports) return nullptr;
    const uint32_t mask = o->htab_sz - 1;
    uint32_t slot = h & mask;
    /* 上限 htab_sz 次探测: 表不会满 (负载 <= 0.5), 但防御性封顶 */
    for (uint32_t probes = 0; probes < o->htab_sz; probes++) {
        uint32_t j = o->htab[slot];
        if (j == DL_HTAB_EMPTY) return nullptr;
        const dl_sym *s = &o->exports[j];
        if (s->hash == h && __strcmp(s->name, name) == 0) return s;
        slot = (slot + 1) & mask;
    }
    return nullptr;
}

static void dl_add_export(dl_obj *o, const char *name, uint64_t value) {
    if (!name || !name[0]) return;
    /* 这里只做追加 —— 去重交给 dl_htab_build。
       原来在追加前对整表做一次线性查重, 287 个符号就是 O(n²) 次比较,
       而哈希索引本来就要求"先全部收集完再建表", 去重顺手就做了。 */
    if (dl_exports_reserve(o, o->nexports + 1) != 0) {
        kerrorln("[dynlink] %s: out of memory growing export table (%u)",
                 o->name, o->nexports);
        return;
    }
    dl_sym *e = &o->exports[o->nexports++];
    e->hash = dl_elf_hash(name);
    e->value = value;
    uint32_t k = 0;
    while (name[k] && k < DL_NAME_MAX - 1) { e->name[k] = name[k]; k++; }
    e->name[k] = 0;
}

/* 在其它对象里查找符号（skip 为 nullptr 时等价于普通全局查找）。
 * COPY 重定位必须用这个版本：COPY 的目标对象（主程序）自己的 .dynsym 里也有
 * 一个"已定义"的 COPY 符号（地址就是待填充的 BSS），普通查找会先命中它，
 * 于是把"自己的零值"拷给自己 —— 实测 _ctype/stdout/stdin/stderr 全部变成 0，
 * 桌面 Lua 的 string.format("%d") 因此报 invalid conversion specification。 */
static uint64_t dl_lookup_except(dl_obj *objs, int nobj, const char *name,
                                 const dl_obj *skip) {
    if (!name || !name[0]) return 0;
    const uint32_t h = dl_elf_hash(name);       /* 只算一次, 各对象共用 */
    for (int k = 0; k < nobj; k++) {
        if (skip && &objs[k] == skip) continue;
        const dl_sym *s = dl_obj_find(&objs[k], name, h);
        if (s) return s->value;
    }
    return 0;
}

static uint64_t dl_lookup(dl_obj *objs, int nobj, const char *name) {
    return dl_lookup_except(objs, nobj, name, nullptr);
}

/* 读取动态段; 同时把导出符号收进 exports[]。
 *
 * 寻址要点 (踩过的坑): DT_* 里的指针是**链接期虚拟地址**。对已映射进用户态
 * 的对象, 运行期地址 = bias + va; 对主程序, 它的 ELF 镜像还在内核缓冲区里,
 * 那些 VA 在**内核**里并不成立, 必须先用 PT_LOAD 反查出文件偏移, 再访问
 * o->img 里的字节。两条路都必须走对, 否则重定位会写坏镜像。 */
static void dl_parse_dynamic(dl_obj *o) {
    /* 取 ELF 头: 主程序在内核缓冲区, .so 在用户地址空间 */
    uint8_t *ehp = o->img ? (uint8_t*)o->img : (uint8_t*)(o->base);
    Elf64_Ehdr *eh = (Elf64_Ehdr*)ehp;
    /* 程序头表地址 = ELF 头地址 + e_phoff。**不能**写成 ehp + e_phoff 之外还
       再叠一次 base/bias —— 对已映射的对象, ehp 已经是运行期地址了。
       (踩过: 少加 bias 时会在 main_bias+0x38 处 #PF, 那正是 e_phoff。) */
    Elf64_Phdr *ph = (Elf64_Phdr*)(ehp + eh->e_phoff);

    auto phdr_va_to_ptr = [&](uint64_t va) -> uint8_t* {
        if (o->img) {
            uint64_t off = dl_vaddr_to_off(o->img, o->img_len, va);
            return (off == ~0ULL) ? nullptr : (uint8_t*)(o->img + off);
        }
        return (uint8_t*)dl_va(o, va);
    };

    Elf64_Dyn *d = nullptr;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == 2 /* PT_DYNAMIC */)
            d = (Elf64_Dyn*)phdr_va_to_ptr(ph[i].p_vaddr);
    if (!d) return;

    uint64_t dt_strtab = 0, dt_symtab = 0, dt_hash = 0;
    uint64_t dt_rela = 0, dt_relasz = 0, dt_relaent = 24, dt_relacount = 0;
    uint64_t dt_jmprel = 0, dt_pltrelsz = 0;
    for (Elf64_Dyn *e = d; e->d_tag != DT_NULL; e++) {
        switch (e->d_tag) {
        case DT_STRTAB:   dt_strtab   = e->d_un; break;
        case DT_SYMTAB:   dt_symtab   = e->d_un; break;
        case DT_SYMENT:   o->syment   = e->d_un; break;
        case DT_HASH:     dt_hash     = e->d_un; break;
        case DT_RELA:     dt_rela     = e->d_un; break;
        case DT_RELASZ:   dt_relasz   = e->d_un; break;
        case DT_RELAENT:  dt_relaent  = e->d_un; break;
        case DT_RELACOUNT:dt_relacount= e->d_un; break;
        case DT_JMPREL:   dt_jmprel   = e->d_un; break;
        case DT_PLTRELSZ: dt_pltrelsz = e->d_un; break;
        default: break;
        }
    }
    if (o->syment == 0) o->syment = 24;

    o->strtab    = (uint64_t)phdr_va_to_ptr(dt_strtab);
    o->symtab    = (uint64_t)phdr_va_to_ptr(dt_symtab);
    o->rela      = (uint64_t)phdr_va_to_ptr(dt_rela);
    o->relasz    = dt_relasz;
    o->relaent   = dt_relaent;
    o->relacount = dt_relacount;
    o->jmprel    = (uint64_t)phdr_va_to_ptr(dt_jmprel);
    o->pltrelsz  = dt_pltrelsz;

    if (!o->symtab || !o->strtab) {
        kerrorln("[dynlink] %s: no symtab/strtab (strtab=0x%llx symtab=0x%llx)",
                 o->name, (unsigned long long)o->strtab, (unsigned long long)o->symtab);
        return;
    }

    /* 符号表长度: 优先用 DT_HASH 的 nchain, 否则退化为"扫描到空名" */
    uint64_t nsym = 0;
    uint8_t *hp = phdr_va_to_ptr(dt_hash);
    if (hp) {
        uint32_t *h = (uint32_t*)hp;
        nsym = h[1];    /* [0]=nbucket, [1]=nchain(=符号数) */
    }
    if (nsym == 0 || nsym > 65536) {
        Elf64_Sym *s = (Elf64_Sym*)o->symtab;
        for (nsym = 1; nsym < 65536; nsym++)
            if (s[nsym].st_name == 0 && s[nsym].st_value == 0) break;
    }

    Elf64_Sym *syms = (Elf64_Sym*)o->symtab;
    const char *strs = (const char*)o->strtab;
    o->nsym = nsym;
    for (uint64_t i = 0; i < nsym; i++) {
        Elf64_Sym *s = &syms[i];
        if (s->st_shndx == 0) continue;                    /* SHN_UNDEF */
        uint8_t bind = (uint8_t)(s->st_info >> 4);
        if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
        if (s->st_name == 0) continue;
        dl_add_export(o, strs + s->st_name, o->bias + s->st_value);
    }
    /* ---- 建符号名哈希索引 ------------------------------------------
       必须在收集**全部**导出之后调用 (所以放在这里, 而不是 dl_add_export 里)。
       htab 装的是 exports[] 的下标, 重定位阶段每次查符号就是一次哈希 + 探测,
       不再线性扫 287 项。 */
    if (dl_htab_build(o) != 0) {
        kerrorln("[dynlink] %s: failed to build symbol hash index (%u entries)",
                 o->name, o->nexports);
    }

    /* cap/htab 数值给出"动态分配真的增长了"以及哈希表的负载情况:
       exports 从 256 翻倍到 512; htab 取 >= 2×287 的 2 的幂 = 1024。 */
    kinfoln("[dynlink] %s: syms=%llu exports=%u cap=%u (%llu B) "
            "htab=%u (%llu B, load=%u.%02u)",
            o->name, (unsigned long long)nsym, o->nexports, o->exports_cap,
            (unsigned long long)((uint64_t)o->exports_cap * sizeof(dl_sym)),
            o->htab_sz,
            (unsigned long long)((uint64_t)o->htab_sz * sizeof(uint32_t)),
            o->htab_sz ? (o->nexports * 100u / o->htab_sz) / 100u : 0,
            o->htab_sz ? (o->nexports * 100u / o->htab_sz) % 100u : 0);
}

/* 应用一个对象自身的重定位。exports 尚未收集完时用 skip_undef 跳过
 * (两趟: 先收集所有导出, 再统一重定位)。 */
static int dl_relocate(dl_obj *o, dl_obj *objs, int nobj, bool collect_only) {
    if (!o->symtab || !o->strtab) return 0;
    Elf64_Sym *syms = (Elf64_Sym*)o->symtab;
    const char *strs = (const char*)o->strtab;

    uint64_t total = o->relasz + o->pltrelsz;
    if (total == 0) return 0;

    /* 两段重定位表连续遍历: .rela.dyn 与 .rela.plt */
    for (int pass = 0; pass < 2; pass++) {
        uint64_t addr = pass == 0 ? o->rela : o->jmprel;
        uint64_t size = pass == 0 ? o->relasz : o->pltrelsz;
        if (!addr || !size) continue;
        for (uint64_t off = 0; off < size; off += o->relaent) {
            Elf64_Rela *r = (Elf64_Rela*)(addr + off);
            uint32_t type = (uint32_t)ELF64_R_TYPE(r->r_info);
            uint32_t si   = (uint32_t)ELF64_R_SYM(r->r_info);
            uint64_t where = o->bias + r->r_offset;
            uint64_t val = 0;

            switch (type) {
            case R_X86_64_RELATIVE:
                val = o->bias + (uint64_t)r->r_addend;
                break;
            case R_X86_64_64: {
                /* S + A: 数据里直接存"符号地址 + addend"。函数指针表就是这种
                 * —— luajit.so 的 lj_lib_load[] (luaopen_base/table/string/
                 * math/debug/bit) 六个入口全是 R_X86_64_64, 没有这一条整个
                 * luajit.so 加载期直接 -ENOTSUP。
                 * 与 GLOB_DAT/JUMP_SLOT 的区别只有 addend: 那两个写进 GOT/PLT
                 * 槽, addend 恒为 0; 这个必须把 addend 加回去。 */
                const char *nm = (si && syms[si].st_name) ? strs + syms[si].st_name : "";
                uint64_t s = dl_lookup(objs, nobj, nm);
                if (s == 0) {
                    if (collect_only) continue;      /* 稍后再试 */
                    kerrorln("[dynlink] %s: unresolved symbol '%s'", o->name, nm);
                    return -ENOENT;
                }
                val = s + (uint64_t)r->r_addend;
                break;
            }
            case R_X86_64_GLOB_DAT:
            case R_X86_64_JUMP_SLOT: {
                const char *nm = (si && syms[si].st_name) ? strs + syms[si].st_name : "";
                val = dl_lookup(objs, nobj, nm);
                if (val == 0) {
                    if (collect_only) continue;      /* 稍后再试 */
                    kerrorln("[dynlink] %s: unresolved symbol '%s'", o->name, nm);
                    return -ENOENT;
                }
                break;
            }
            case R_X86_64_TPOFF64: {
                /* STATIC_TLS + initial-exec: GOT 槽里放"相对线程指针"的偏移。
                 *
                 * ld 给出的 addend 是**模块内的** TLS 变量偏移 (以该模块的 TLS
                 * 段起点为 0)。要变成运行期可用的偏移, 必须补上"该模块 TLS 在
                 * 合并块里的起始位置", 再减去线程指针在块内的位置:
                 *
                 *     TPOFF = (module_tls_base + addend) - fs_off
                 *
                 * 其中 (Variant II, 线程指针在块尾):
                 *     module_tls_base = .so ? o->tls_base : 0
                 *     fs_off          = ALIGN_UP(合并后总大小, align)
                 *
                 * 两个都必须对:
                 *  - 漏掉 fs_off 那一项 (写成 addend - module_base) => 偏 832 字节,
                 *    `%fs+TPOFF` 落进 tls_large_cache[] 中间, 分配器的
                 *    qsbr_slot 与缓存指针共用内存, malloc 当场崩;
                 *  - 对主程序也加 module_tls_base => 主程序的 __thread 变量
                 *    整体高 module_tls_base 字节, 会读到 .so 的数据。
                 * 两者都是"每一层单独看都对"的那种 bug, 所以这里按模块区分,
                 * 不图省事。 */
                uint64_t module_tls_base = o->is_so ? o->tls_base : 0;
                val = (module_tls_base + (uint64_t)r->r_addend) - g_tls_fs_off;
                break;
            }
            case R_X86_64_COPY: {
                /* COPY 重定位: 主程序里为 .so 的某个大对象保留了一份存储
                 * (常见于非 PIE 主程序引用 .so 的全局变量), 需要在加载期把
                 * 数据从 .so 拷进主程序的 BSS 里。r_addend/sym 的 st_size
                 * 给出要拷贝的字节数。
                 * 注意: 完整 ELF 语义还要求 .so 内部对该符号的引用也改指
                 * 主程序那份 (否则出现两份状态)。我们已经按加载顺序先重定位
                 * 主程序、再重定位 .so —— 见 dl_relocate 的调用顺序 —— 但这
                 * 只对"第二次查找时能找到主程序导出"的情况成立。为安全起见
                 * 这里只做数据拷贝, 并把 COPY 的数量打印出来: 一旦用户态
                 * 出现"全局状态有两份"的怪现象, 先查这个数字。 */
                uint64_t sz = (si && si < o->nsym) ? syms[si].st_size : 0;
                const char *nm = (si && syms[si].st_name) ? strs + syms[si].st_name : "";
                if (sz == 0 || sz > (1u << 20)) {
                    kerrorln("[dynlink] %s: bad COPY size %llu for '%s'",
                             o->name, (unsigned long long)sz, nm);
                    return -EINVAL;
                }
                uint64_t src = dl_lookup_except(objs, nobj, nm, o);
                if (src == 0) {
                    if (collect_only) continue;
                    kerrorln("[dynlink] %s: COPY symbol '%s' unresolved", o->name, nm);
                    return -ENOENT;
                }
                if (!collect_only) {
                    SmapGuard ug;
                    __memcpy((void*)where, (void*)src, sz);
                    kinfoln("[dynlink] %s: COPY '%s' %llu bytes",
                            o->name, nm, (unsigned long long)sz);
                }
                continue;                       /* 已自行写入, 不走通用写回 */
            }
            default:
                kerrorln("[dynlink] %s: unsupported reloc type %u at 0x%llx",
                         o->name, type, (unsigned long long)r->r_offset);
                return -ENOTSUP;
            }
            if (collect_only && type != R_X86_64_RELATIVE) continue;
            { SmapGuard ug; *(uint64_t*)where = val; }
        }
    }
    return 0;
}

/* 把 .so 的 PT_LOAD 段映射进 pagemap, 返回 0 成功。
 * base 由调用方给 (DL_SO_BASE + slot * DL_SO_STRIDE) —— 多个依赖库必须落在
 * 互不重叠的区间, 否则后映射的会把先映射的 PT_LOAD 直接盖掉。 */
static int dl_map_segments(dl_obj *o, uint8_t *img, uint64_t len, pagemap_t *pm,
                           uint64_t base) {
    Elf64_Ehdr *eh = (Elf64_Ehdr*)img;
    if (len < sizeof(Elf64_Ehdr) || eh->e_ident.c[0] != 0x7f) return -EINVAL;
    if (eh->e_type != 3 /* ET_DYN */) {
        kerrorln("[dynlink] %s: not ET_DYN (type=%d)", o->name, eh->e_type);
        return -EINVAL;
    }
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > len) return -EINVAL;

    uint64_t min_vaddr = ~0ULL, max_vaddr = 0;
    Elf64_Phdr *ph = (Elf64_Phdr*)(img + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != 1 /* PT_LOAD */) continue;
        if (ph[i].p_vaddr < min_vaddr) min_vaddr = ph[i].p_vaddr;
        uint64_t e = ph[i].p_vaddr + ph[i].p_memsz;
        if (e > max_vaddr) max_vaddr = e;
    }
    if (min_vaddr == ~0ULL || max_vaddr == 0) return -EINVAL;

    min_vaddr = dl_align_down(min_vaddr, 0x1000);
    max_vaddr = dl_align_up(max_vaddr, 0x1000);

    o->base = base;
    o->bias = o->base - min_vaddr;

    pagemap_t *restore_pm = VMM::SwitchPageMap(pm);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != 1) continue;
        uint64_t filesz = ph[i].p_filesz > ph[i].p_memsz ? ph[i].p_memsz : ph[i].p_filesz;
        if (ph[i].p_offset > len || filesz > len - ph[i].p_offset) {
            VMM::SwitchPageMap(restore_pm ? restore_pm : (pagemap_t*)kernel_pagemap);
            return -EINVAL;
        }
        uint64_t va  = ph[i].p_vaddr + o->bias;
        uint64_t end = dl_align_up(va + ph[i].p_memsz, 0x1000);
        uint64_t start = dl_align_down(va, 0x1000);
        uint64_t flags = MM_READ | MM_WRITE | MM_USER;
        for (uint64_t p = start; p < end; p += 0x1000) {
            if (VMM::GetPhysics(pm, p)) continue;
            uint64_t pg = (uint64_t)PMM::Request();
            if (!pg) {
                VMM::SwitchPageMap(restore_pm ? restore_pm : (pagemap_t*)kernel_pagemap);
                return -ENOMEM;
            }
            VMM::Map(pm, p, pg, flags);
        }
        VMM::NewMapping(pm, start, (end - start) / 0x1000, flags);
        VMM::VMA::AddRegion(pm, start, (end - start) / 0x1000, flags);
        { SmapGuard ug;
          __memcpy((void*)va, (void*)(img + ph[i].p_offset), filesz);
          if (ph[i].p_memsz > filesz)
              _memset((void*)(va + filesz), 0, ph[i].p_memsz - filesz);
        }
        /* W^X 收紧 (与 exec.cpp 同规则) */
        uint64_t prot = MM_READ | MM_USER |
                        ((ph[i].p_flags & 2) && !(ph[i].p_flags & 1) ? MM_WRITE : 0) |
                        ((ph[i].p_flags & 1) ? 0 : MM_NX);
        for (uint64_t p = start; p < end; p += 0x1000) {
            VMM::Internal::PageInfo pi = VMM::Internal::GetPageInfo(pm, p);
            if (pi.size == PAGE_2MB) {
                VMM::Map2M(pm, p, pi.phys, prot);
                __asm__ volatile("invlpg (%0)" : : "r"(p) : "memory");
                p += PAGE_2MB - 0x1000;
            } else if (pi.size == 0x1000) {
                VMM::Map4K(pm, p, pi.phys, prot);
                __asm__ volatile("invlpg (%0)" : : "r"(p) : "memory");
            }
        }
    }
    VMM::SwitchPageMap(restore_pm ? restore_pm : (pagemap_t*)kernel_pagemap);

    kinfoln("[dynlink] mapped %s at 0x%llx..0x%llx (bias 0x%llx)",
            o->name, (unsigned long long)o->base,
            (unsigned long long)(o->base + (max_vaddr - min_vaddr)),
            (unsigned long long)o->bias);
    o->mapped_size = max_vaddr - min_vaddr;   /* 供 dl_vaddr 判断 d_ptr 形态 */
    return 0;
}

/* 一个已读入内核缓冲的依赖库镜像 (DT_NEEDED 的一项)。 */
struct dl_so_img {
    uint8_t *img;
    uint64_t len;
    char     name[64];
};

/* ==================================================================
 * 统一入口 (1): 读取主程序 DT_NEEDED 指向的**全部**共享库
 * ------------------------------------------------------------------
 * 主程序通过 DT_NEEDED 声明它需要哪些 .so —— 可以有多条, 顺序就是链接顺序
 * (ld 按 -l 出现的先后写 DT_NEEDED, 动态链接的"第一个定义胜出"也按这个
 * 顺序解析, 所以这里必须保序)。
 * 内核按名字从 /mp/ 读出来。不做搜索路径 —— 镜像里 .so 就在根目录
 * (disk.img:/libsky.so, /luajit.so), 名字与 DT_NEEDED 里的 SONAME 一致,
 * 直接拼 /mp/<name> 即可; 找不到就是硬错误 (宁可启动失败, 也不要放一个
 * 未重定位的程序进用户态)。
 *
 * 返回: >0 成功 (已读入 out[0..*count-1]), 0 = 主程序没有 DT_NEEDED,
 *       <0 失败。out[].img 由调用方 kfree。
 * ================================================================== */
static int dyn_read_needed_all(uint8_t *main_img, uint64_t main_len,
                               dl_so_img *out, int max, int *count) {
    *count = 0;
    if (main_len < sizeof(Elf64_Ehdr)) return 0;
    Elf64_Ehdr *eh = (Elf64_Ehdr*)main_img;
    if (eh->e_ident.c[0] != 0x7f || eh->e_phoff == 0) return 0;
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > main_len) return 0;

    Elf64_Phdr *ph = (Elf64_Phdr*)(main_img + eh->e_phoff);
    Elf64_Dyn *dyn = nullptr;
    for (int i = 0; i < eh->e_phnum; i++)
        if (ph[i].p_type == 2 /* PT_DYNAMIC */)
            dyn = (Elf64_Dyn*)(main_img + ph[i].p_offset);
    if (!dyn) return 0;                         /* 静态链接的程序: 正常情况 */

    /* 第一遍只数个数: 超过 DL_MAX_DEPS 要**硬失败**, 不能像旧实现那样
       "只取第一个" 然后静默丢掉其余的 —— 那样程序能启动, 但缺的那个库
       的符号全解析不到, 故障点离根因十万八千里。 */
    int ntotal = 0;
    for (Elf64_Dyn *d = dyn; ; d++) {
        if ((uint8_t*)d + sizeof(Elf64_Dyn) > main_img + main_len) return 0;
        if (d->d_tag == DT_NULL) break;
        if (d->d_tag == DT_NEEDED) ntotal++;
    }
    if (ntotal == 0) return 0;
    if (ntotal > max) {
        kerrorln("[dynlink] main: %d DT_NEEDED entries > DL_MAX_DEPS(%d)",
                 ntotal, max);
        return -E2BIG;
    }

    uint64_t needed_off[DL_MAX_DEPS];
    int nneeded = 0;
    uint64_t strtab = 0, strsz = 0;
    for (Elf64_Dyn *d = dyn; ; d++) {
        if ((uint8_t*)d + sizeof(Elf64_Dyn) > main_img + main_len) return 0;
        if (d->d_tag == DT_NULL) break;
        if (d->d_tag == DT_NEEDED)          needed_off[nneeded++] = d->d_un;
        else if (d->d_tag == DT_STRTAB && strtab == 0) strtab = d->d_un;
        else if (d->d_tag == DT_STRSZ)      strsz = d->d_un;
    }
    if (!strtab || !strsz) return 0;

    /* DT_STRTAB 是**链接期虚拟地址** (PIE 主程序里形如 0x40xxxx), 不是文件
       偏移 —— 必须先用 PT_LOAD 反查文件偏移, 否则会把随机的镜像字节当字符串
       (实测表现: 完全读不到 DT_NEEDED, 动态链接静默不生效, 没有任何日志)。 */
    uint64_t str_off = dl_vaddr_to_off((uint64_t)main_img, main_len, strtab);
    if (str_off == ~0ULL) return 0;
    if (str_off >= main_len) return 0;
    uint64_t str_end = main_len - str_off;
    if (strsz && strsz < str_end) str_end = strsz;

    int n = 0;
    for (int i = 0; i < nneeded; i++) {
        if (needed_off[i] >= str_end) continue;
        const char *nm = (const char*)(main_img + str_off + needed_off[i]);

        /* 复制名字; 同一个库被重复声明时只读一次 (ld 正常不会这样, 但
           手写 DT_NEEDED 的工具会)。 */
        char name[64];
        uint64_t k = 0;
        while (k + 1 < sizeof(name) && nm[k] &&
               (uint64_t)(nm + k - (const char*)main_img) < main_len) {
            name[k] = nm[k]; k++;
        }
        name[k] = 0;
        if (k == 0) continue;

        bool dup = false;
        for (int j = 0; j < n; j++)
            if (__strcmp(out[j].name, name) == 0) { dup = true; break; }
        if (dup) continue;

        /* ---- 拼 /mp/<name> 并读文件 ---- */
        char path[128];
        const char *pre = "/mp/";
        uint64_t p = 0;
        while (pre[p] && p < sizeof(path) - 1) { path[p] = pre[p]; p++; }
        for (uint64_t q = 0; q < k && p < sizeof(path) - 1; q++) path[p++] = name[q];
        path[p] = 0;

        /* ---- 读整个共享库 ----------------------------------------------------
           这里原来也是"read 之后不问结果": 短读时使用未初始化/kfree 过的堆内存,
           结果就是 [dynlink] libsky.so: bad ELF header。改为公共的可靠读取 +
           结构校验 (见 elf/elf_image.h)。 */
        uint8_t *b = nullptr;
        uint64_t sz = 0;
        int32_t rrc = kelf_read_file(path, &b, &sz);
        if (rrc < 0) {
            kerrorln("[dynlink] cannot read '%s' (DT_NEEDED '%s') rc=%d",
                     path, name, (int)rrc);
            for (int j = 0; j < n; j++) kfree(out[j].img);
            *count = 0;
            return rrc;
        }
        if (kelf_validate_image(path, b, sz) != 0) {
            kerrorln("[dynlink] '%s' is not a valid shared object", path);
            kfree(b);
            for (int j = 0; j < n; j++) kfree(out[j].img);
            *count = 0;
            return -EINVAL;
        }

        out[n].img = b;
        out[n].len = sz;
        __strcpy(out[n].name, name);
        n++;
        kinfoln("[dynlink] DT_NEEDED[%d] '%s' -> %s (%llu bytes)",
                n - 1, name, path, (unsigned long long)sz);
    }
    *count = n;
    return n > 0 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* 对外的唯一入口                                                     */
/* ------------------------------------------------------------------ */
/* 在 elf_load_impl 之后调用, 完成 .so 的加载与全部重定位。
 *
 *   main_img/main_len : 主程序 ELF 原始字节 (只读, 函数内不改写)
 *   pm                : 目标进程 pagemap
 *   tls_*             : 传入主程序 TLS 描述; 若 .so 也带 TLS, 就地改写为
 *                       "合并后"的描述, 并把 *tls_main_off 设为"主程序 TLS
 *                       数据在合并块中的偏移"(调用方据此摆放数据)
 *   sos/nso           : DT_NEEDED 声明的全部共享库镜像 (顺序即链接顺序)
 *
 * 返回 0 = 成功 (含"本来就没有动态段"的情况)。 */
int elf_dyn_prepare(uint8_t *main_img, uint64_t main_len, pagemap_t *pm,
                    uint64_t *tls_offset, uint64_t *tls_memsz,
                    uint64_t *tls_filesz, uint64_t *tls_align,
                    dl_so_img *sos, int nso,
                    uint64_t *tls_main_off,
                    uint8_t *so_tls_out, uint64_t so_tls_out_cap,
                    uint64_t main_bias) {
    if (tls_main_off) *tls_main_off = 0;
    /* 对象表较大 (每个 dl_obj 带 512 条导出, 共几十 KB), 放栈上不安全 ——
       内核栈只有几页。用文件级 static: elf_dyn_prepare 只在进程加载期被调用,
       而加载是在调用者上下文里同步完成的, 不存在并发进入。
       (若将来要在运行期并发 dlopen, 这里必须改成加锁或改成堆分配。) */
    static dl_obj objs[DL_MAX_DEPS + 1];
    _memset(objs, 0, sizeof(objs));
    int nobj = 0;

    /* 导出表是 kmalloc 出来的, 每条退出路径都必须回收 —— 内核堆没有"进程
       退出自动清账"这回事, 漏一次就是每个进程泄漏几十 KB。
       objs[] 本身是 static, 所以这里用 lambda 统一处理, 不依赖作用域析构。 */
    auto dl_cleanup = [&]() {
        for (int i = 0; i < nobj; i++) dl_exports_free(&objs[i]);
    };

    /* ---- 主程序 (索引 0) ----
     * PIE 主程序的链接期地址要加 main_bias 才是运行期地址 (实测 kernel 给的
     * bias 形如 0x19368cd000); 非 PIE 的 ET_EXEC 则 main_bias==0。
     * o->img 指向内核里的 ELF 镜像 —— 主程序的 DT_* 虚拟地址在内核态并不成立,
     * 必须靠 PT_LOAD 反查文件偏移 (见 dl_parse_dynamic)。 */
    dl_obj *mo = &objs[nobj++];
    mo->base = main_bias;
    mo->bias = main_bias;
    mo->img = (uint64_t)main_img;
    mo->img_len = main_len;
    __strcpy(mo->name, "main");
    mo->tls_memsz = (tls_memsz ? *tls_memsz : 0);
    mo->tls_filesz = (tls_filesz ? *tls_filesz : 0);
    mo->tls_align = (tls_align && *tls_align ? *tls_align : 8);
    dl_parse_dynamic(mo);
    kinfoln("[dynlink] main: bias=0x%llx exports=%u syms=%llu",
            (unsigned long long)main_bias, mo->nexports,
            (unsigned long long)mo->nsym);

    /* ---- 共享库 (索引 1..nso) ---- */
    for (int i = 0; i < nso; i++) {
        uint8_t *so_img = sos[i].img;
        uint64_t so_len = sos[i].len;
        dl_obj *so = &objs[nobj];
        _memset(so, 0, sizeof(*so));
        so->tls_align = 8;
        so->is_so = true;              /* 用于 TPOFF64 的模块基址修正 */
        {
            uint64_t k = 0;
            for (const char *p = sos[i].name; *p && k < 63; p++) so->name[k++] = *p;
            so->name[k] = 0;
        }

        Elf64_Ehdr *seh = (Elf64_Ehdr*)so_img;
        /* 双重校验: 除了这里原有的"程序头表不越界", 再走一遍公共 ELF 校验
           (魔数/位数/机型/每个 PT_LOAD 的文件范围)。缓冲区如今来自
           kelf_read_file(), 但校验仍不能省 —— 少一次校验就意味着一次坏镜像
           会把内核映射成用户的代码段。 */
        if (kelf_validate_image(so->name, so_img, so_len) != 0 ||
            seh->e_phoff + (uint64_t)seh->e_phnum * sizeof(Elf64_Phdr) > so_len) {
            kerrorln("[dynlink] %s: bad ELF header", so->name);
            dl_cleanup();
            return -EINVAL;
        }
        Elf64_Phdr *sph = (Elf64_Phdr*)(so_img + seh->e_phoff);
        for (int k = 0; k < seh->e_phnum; k++)
            if (sph[k].p_type == 7 /* PT_TLS */) {
                so->tls_memsz   = sph[k].p_memsz;
                so->tls_filesz  = sph[k].p_filesz;
                so->tls_align   = sph[k].p_align ? sph[k].p_align : 8;
                so->tls_src_off = sph[k].p_offset;
            }

        /* 每个依赖库落在自己的 16MB 槽里 —— 基址相同的话后一个会直接盖掉
           前一个的 PT_LOAD。 */
        uint64_t base = DL_SO_BASE + (uint64_t)i * DL_SO_STRIDE;
        if (dl_map_segments(so, so_img, so_len, pm, base) != 0) {
            kerrorln("[dynlink] failed to map %s", so->name);
            dl_cleanup();
            return -EINVAL;
        }
        nobj++;
    }

    /* ==================================================================
     * 从这里开始**整段都在目标进程的地址空间里**执行。
     * --------------------------------------------------------------
     * .so 的 PT_LOAD 段是映射进 pm 的, 内核当前 CR3 里没有 0x7000_0000_0000
     * 这些地址 —— 在外部解引用会以 (CS=0x8, CR2=0x700000000038) 直接把内核
     * 打崩。实测踩过两次: 一次是 dl_parse_dynamic, 一次是 dl_relocate。
     * 所以解析 + 两趟重定位必须全部包在这里面; 期间不要做任何可能切走页表的
     * 操作 (kmalloc 等一律提到切换之前)。
     * ================================================================== */
    pagemap_t *restore_pm = VMM::SwitchPageMap(pm);
    /* SMAP: .so 的页是用户页 (MM_USER), 内核读它们的字节必须显式开 AC 位,
       否则就是 #PF。exec.cpp 的 ELF 拷贝也是这么做的。 */
    SmapGuard dyn_ug;

    /* 主程序的动态段: 现在它已经映射在 pm 里了, 直接用运行期地址解析
       (比走内核缓冲 + PT_LOAD 反查更直接, 也顺带验证重定位目标可达)。
       必须先清掉上一次在内核缓冲上解析留下的指针, 见 dl_reset_image_refs。 */
    dl_reset_image_refs(mo);
    mo->img = 0;
    mo->img_len = 0;
    dl_parse_dynamic(mo);
    kinfoln("[dynlink] main: bias=0x%llx exports=%u syms=%llu",
            (unsigned long long)main_bias, mo->nexports,
            (unsigned long long)mo->nsym);

    for (int k = 1; k < nobj; k++) {
        dl_reset_image_refs(&objs[k]);
        /* 注意: 不要在这里重取 PT_TLS —— 映射前读的是内核里的 so_img,
           与页表无关, 已经取好了; 清空只针对"镜像内部指针"。 */
        dl_parse_dynamic(&objs[k]);
        kinfoln("[dynlink] %s: exports=%u syms=%llu",
                objs[k].name, objs[k].nexports, (unsigned long long)objs[k].nsym);
    }

    /* ==================================================================
     * TLS 布局必须在**重定位之前**定下来
     * --------------------------------------------------------------
     * 原因: TPOFF64 的修正量要参与重定位计算, 而它由"各模块 TLS 多大、
     * 谁在块首"决定 —— 这些信息在解析完 PT_TLS 后就有, 不需要等重定位。
     * 见 dl_relocate 的 R_X86_64_TPOFF64 分支。
     *
     * 布局固定为 [ 主程序 TLS | so[1] TLS | so[2] TLS | ... ], 主程序占块首:
     * 主程序是 local-exec, 它的 %fs 偏移在链接期就烤死了, 块首必须是它;
     * .so 是 initial-exec, 偏移由加载器写进 GOT, 顺延即可。每个模块的起点
     * 记在 dl_obj::tls_base, dl_relocate 用它算 TPOFF。
     *
     * **不要**在这里加 TCB 的 8 字节: 消费方 (exec.cpp / task.cpp) 自己会算
     *     tcb_base = tls_mem + ALIGN_UP(tls_memsz, tls_align)
     *     total    = ALIGN_UP(tls_memsz, tls_align) + 8   <- +8 在那边
     * 这里多加 8 会让 fs_off 整体偏 8 字节, libsky 分配器的 qsbr_slot 落到
     * 结构体外, 触发它的 TLS 守卫直接 exit(77) —— 实测三个客户端同时这样死掉。
     * ================================================================== */
    uint64_t main_mem = (tls_memsz ? *tls_memsz : 0);
    uint64_t total    = main_mem;
    uint64_t maxalign = (tls_align && *tls_align > 1) ? *tls_align : 8;
    for (int k = 1; k < nobj; k++) {
        if (objs[k].tls_memsz == 0) { objs[k].tls_base = 0; continue; }
        uint64_t a = objs[k].tls_align > 1 ? objs[k].tls_align : 8;
        objs[k].tls_base = dl_align_up(total, a);
        total = objs[k].tls_base + objs[k].tls_memsz;
        if (a > maxalign) maxalign = a;
        kinfoln("[dynlink] TLS: %s @%llu (%llu bytes, align %llu)",
                objs[k].name, (unsigned long long)objs[k].tls_base,
                (unsigned long long)objs[k].tls_memsz, (unsigned long long)a);
    }
    /* 线程指针相对块首的偏移。消费方建块时用的是
       `tcb_base = tls_mem + ALIGN_UP(tls_memsz, tls_align)`, 所以这里必须用
       同一个式子, 否则 TPOFF 会整体偏掉 (实测差 832 字节)。 */
    g_tls_fs_off = dl_align_up(total, maxalign);
    if (tls_align) *tls_align = maxalign;
    if (tls_memsz) *tls_memsz = total;
    if (tls_main_off) *tls_main_off = 0;
    if (main_mem == 0) {
        /* 主程序没有 PT_TLS: 消费方仍会按 tls_offset/tls_filesz 拷"主程序的
           .tdata", 必须清零 —— 否则会从 ELF 文件偏移 0 开始拷, 把 "\x7fELF"
           覆盖到合并块开头, 正好冲掉 so[1] 的 .tdata 镜像。实测现象: 客户端
           qsbr_slot 读到 0x464c457f, 分配器护栏 exit(77), 三个窗口客户端
           全部瞬间死亡。 */
        if (tls_offset) *tls_offset = 0;
        if (tls_filesz) *tls_filesz = 0;
    }

    /* 每个 .so 的 .tdata 镜像按**各自的 tls_base** 落进 so_tls_out ——
       消费方把整块 so_tls_out 拷到合并块首, 所以这里的偏移必须与 dl_relocate
       里 TPOFF64 用的 module_tls_base 完全一致。
       旧实现固定放在偏移 0, 与 so 的 tls_base(=ALIGN_UP(main_mem, so_align))
       差了一个 main_mem: 主程序带 PT_TLS 时, .so 的已初始化 TLS 变量会去读
       .tbss 的 0。桌面主程序 PT_TLS memsz=0x80、libsky .tdata=0x20, 正好差
       128 字节。 */
    for (int k = 1; k < nobj; k++) {
        uint64_t f = objs[k].tls_filesz;
        if (!f || !so_tls_out) continue;
        if (objs[k].tls_base + f > so_tls_out_cap) {
            kerrorln("[dynlink] %s: TLS image (%llu+%llu) exceeds buffer (%llu)",
                     objs[k].name, (unsigned long long)objs[k].tls_base,
                     (unsigned long long)f, (unsigned long long)so_tls_out_cap);
            continue;
        }
        __memcpy(so_tls_out + objs[k].tls_base,
                 (void*)(sos[k - 1].img + objs[k].tls_src_off), f);
    }

    /* 把最终布局打出来 —— 排查 TLS 偏移问题时这是第一手资料 (当年就是靠
       "算出期望地址 vs 实测地址"才看出差 832 字节)。 */
    kinfoln("[dynlink] TLS layout: main=%llu @0, total=%llu, align=%llu, "
            "fs_off=%llu, main TPOFF@addend0=%lld",
            (unsigned long long)main_mem, (unsigned long long)total,
            (unsigned long long)maxalign, (unsigned long long)g_tls_fs_off,
            (long long)(0 - g_tls_fs_off));

    /* 第一趟: 只做 RELATIVE (让字符串表/GOT 自身可用) */
    for (int k = 0; k < nobj; k++) {
        if (dl_relocate(&objs[k], objs, nobj, true) != 0) {
            VMM::SwitchPageMap(restore_pm ? restore_pm : (pagemap_t*)kernel_pagemap);
            dl_cleanup();
            return -EINVAL;
        }
    }
    /* 第二趟: 解析跨对象符号 (JUMP_SLOT / GLOB_DAT / TPOFF64 / COPY) */
    for (int k = 0; k < nobj; k++) {
        int r = dl_relocate(&objs[k], objs, nobj, false);
        if (r != 0) {
            VMM::SwitchPageMap(restore_pm ? restore_pm : (pagemap_t*)kernel_pagemap);
            dl_cleanup();
            return r;
        }
    }
    VMM::SwitchPageMap(restore_pm ? restore_pm : (pagemap_t*)kernel_pagemap);
    /* 至此 exports 里的名字都已是内核副本, 后续不再需要目标页表。 */

    kinfoln("[dynlink] done: %d object(s), main exports=%u",
            nobj, mo->nexports);

    /* 重定位做完就不再需要导出表 (后续没有 dlopen / 延迟绑定) —— 立刻还回
       内核堆。表容量按需增长过, 这里一并释放。 */
    dl_cleanup();
    return 0;
}

/* ==================================================================
 * 统一的"加载期动态链接"入口 —— 两个加载器 (sys_load 与
 * Schedule::NewThread) 都调它, 避免逻辑重复。
 * 调用点: elf_load*() 之后、分配 TLS 块之前。
 * 返回 0 = 成功 (含"本来就没有 DT_NEEDED"的情况); <0 表示必须放弃启动。
 * ================================================================== */
int elf_dyn_apply(uint8_t *main_img, uint64_t main_len, pagemap_t *pm,
                  uint64_t *tls_offset, uint64_t *tls_memsz,
                  uint64_t *tls_filesz, uint64_t *tls_align,
                  uint64_t main_bias,
                  uint8_t **out_so_tls_img, uint64_t *out_so_tls_len,
                  uint64_t *out_tls_main_data_off) {
    if (out_so_tls_img)      *out_so_tls_img = nullptr;
    if (out_so_tls_len)      *out_so_tls_len = 0;
    if (out_tls_main_data_off) *out_tls_main_data_off = 0;

    dl_so_img sos[DL_MAX_DEPS];
    _memset(sos, 0, sizeof(sos));
    int nso = 0;
    uint64_t tls_main_off = 0;

    int dr = dyn_read_needed_all(main_img, main_len, sos, DL_MAX_DEPS, &nso);
    kinfoln("[dynlink] apply: dr=%d nso=%d main_bias=0x%llx",
            dr, nso, (unsigned long long)main_bias);
    if (dr < 0) {
        for (int i = 0; i < nso; i++) if (sos[i].img) kfree(sos[i].img);
        return dr;
    }
    if (dr == 0) return 0;                      /* 静态程序: 什么都不做 */

    /* .so TLS 初始镜像暂存区 (STATIC_TLS: 数据必须先落在合并块里)。
       上界取"主程序 TLS + 各 .so TLS 的 memsz 之和", 向上取整到页 —— 合并块
       的实际布局只会更紧凑, 所以这个上界一定够。
       **不能**再用固定的 4096: 消费方按 out_so_tls_len 把整块拷进 TLS 块, 而
       TLS 块只有 ALIGN_UP(tls_memsz, align)+8 字节, 缓冲比它大就是越界写。 */
    uint64_t need = (tls_memsz ? *tls_memsz : 0);
    for (int i = 0; i < nso; i++) {
        Elf64_Ehdr *eh = (Elf64_Ehdr*)sos[i].img;
        Elf64_Phdr *ph = (Elf64_Phdr*)(sos[i].img + eh->e_phoff);
        for (int k = 0; k < eh->e_phnum; k++)
            if (ph[k].p_type == 7 /* PT_TLS */) need += ph[k].p_memsz;
    }
    uint64_t cap = dl_align_up(need ? need : 4096, 4096);
    uint8_t *timg = (uint8_t*)kmalloc(cap);
    if (!timg) {
        for (int i = 0; i < nso; i++) if (sos[i].img) kfree(sos[i].img);
        return -ENOMEM;
    }
    _memset(timg, 0, cap);

    int r2 = elf_dyn_prepare(main_img, main_len, pm,
                             tls_offset, tls_memsz, tls_filesz, tls_align,
                             sos, nso,
                             &tls_main_off, timg, cap, main_bias);
    for (int i = 0; i < nso; i++) {
        if (sos[i].img) { kfree(sos[i].img); sos[i].img = nullptr; }
    }
    if (r2 != 0) {
        kerrorln("[dynlink] prepare failed: %d", r2);
        kfree(timg);
        return r2;
    }
    if (out_so_tls_img) *out_so_tls_img = timg;
    else                kfree(timg);
    /* 只交出"合并块实际用到的部分": 消费方 memcpy(tls_mem, img, len), len
       超过 ALIGN_UP(tls_memsz, align)+8 就是往 TLS 块外写。 */
    uint64_t used = (tls_memsz ? *tls_memsz : 0);
    if (used > cap) used = cap;
    if (out_so_tls_len) *out_so_tls_len = used;
    if (out_tls_main_data_off) *out_tls_main_data_off = tls_main_off;
    return 1;                                   /* >0 = 真的做了动态链接 */
}
