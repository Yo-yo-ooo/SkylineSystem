# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# =============================================================================
# lib/luajit/Makefile —— 把上游 LuaJIT v2.1 编成 SkylineSystem 用户态共享库
#                        ../bin/luajit.so（DT_NEEDED = libsky.so）
# =============================================================================
# 上游 src/Makefile 假定的是 POSIX 宿主：mmap / mprotect / dlopen / pthread /
# signal / libm 全都在。本系统是 freestanding 自研内核 + 自研 libc
# （lib/bin/libsky.so），所以目标侧必须重新定义配置：
#
#   -DLUAJIT_OS=LUAJIT_OS_OTHER   关掉全部 POSIX 分支（dlopen / pthread /
#                                 sys/mman / sys/wait / unistd）。上游 PS4 /
#                                 PS5 / NX 的 freestanding 构建用的就是这个值。
#   -DLUAJIT_DISABLE_JIT          先不引入 mcode：JIT 要 mmap PROT_EXEC，
#                                 本系统用户态只有 SYSCALL_MMAP，没有 mprotect。
#   -DLUAJIT_DISABLE_FFI          FFI 依赖 dlopen + ctype/ccall/clib 一整套，
#                                 freestanding 下给不出来。
#   -DLUAJIT_USE_SYSMALLOC        用 libsky 的 malloc/realloc/free 顶掉
#                                 lj_alloc.c 的 mmap 分配器（GC64 下允许）。
#   -DLUAJIT_SECURITY_PRNG=0      本系统没有熵源，PRNG 退化成固定种子。只影响
#                                 math.random 与字符串哈希种子，桌面主题脚本
#                                 不涉及安全语义。
#   -DLUAJIT_NO_UNWIND            不生成 DWARF 展开表，错误回退走 VM 内部
#                                 cframe 机制（上游 PS4/PS5 同款）。
#
# 同时剔除 lib_io / lib_os / lib_package / lib_jit / lib_ffi：桌面沙箱本来就不
# 开放 io/os/package；等价的 luaL_openlibs 由 sky/lib_init_sky.c 提供。
#
# 两阶段构建（LuaJIT 的固有要求，绕不开）：
#   阶段 1  宿主工具 host/minilua（跑 dynasm + genversion）与 host/buildvm
#           （生成 lj_vm.S 与 lj_bcdef.h / lj_ffdef.h / lj_libdef.h）。
#           用宿主 gcc 编，不进镜像。
#   阶段 2  生成物 + 上游核心 .c，用 Skyline freestanding 标志编成 PIC，
#           链成 ../bin/luajit.so，libc 符号全部留给 libsky.so。
# =============================================================================

include ../../gdef.mk

CC := gcc
LD := ld

LJ      := src
GEN     := obj/gen
HOSTOBJ := obj/host
OBJ     := obj/target
BINDIR  := ../bin

TARGET  := $(BINDIR)/luajit.so

# ---- 阶段 1：宿主工具 ------------------------------------------------------
# minilua 与 buildvm 跑在宿主机上，必须用宿主 libc（stdio / malloc / libm）。
# minilua 是自包含的 Lua 5.1 解释器，不碰 lj_arch.h，给裸标志就够。
MINILUA_CFLAGS := -O2 -g

# LuaJIT 特性开关：目标对象与宿主 buildvm 必须看到同一份，否则 buildvm 抽出来的
# lj_libdef.h 会带上目标侧根本没编译的条目。实测：lib_buffer.c 里 putcdata /
# reserve / commit / ref 四个 LJLIB_CF 被 #if LJ_HASFFI 包着，buildvm 按宿主默认
# 的 FFI=on 抽出来，目标侧就找不到符号。上游 ps4build.bat / ps5build.bat 也是把
# 这套开关原样传给 host\buildvm*.c。
LJ_CONFIG := -DLUAJIT_TARGET=LUAJIT_ARCH_X64 \
             -DLUAJIT_OS=LUAJIT_OS_OTHER \
             -DLUAJIT_DISABLE_JIT \
             -DLUAJIT_DISABLE_FFI \
             -DLUAJIT_USE_SYSMALLOC \
             -DLUAJIT_SECURITY_PRNG=0 \
             -DLUAJIT_NO_UNWIND

BUILDVM_CFLAGS := -O2 -g -I$(LJ) -I$(LJ)/host -I$(GEN) -I$(GEN)/host $(LJ_CONFIG)

MINILUA := $(HOSTOBJ)/minilua
BUILDVM := $(HOSTOBJ)/buildvm

BUILDVM_C := $(LJ)/host/buildvm.c $(LJ)/host/buildvm_asm.c \
             $(LJ)/host/buildvm_peobj.c $(LJ)/host/buildvm_lib.c \
             $(LJ)/host/buildvm_fold.c
BUILDVM_O := $(patsubst %.c,$(HOSTOBJ)/%.o,$(notdir $(BUILDVM_C)))

# ---- 阶段 2：目标对象 ------------------------------------------------------
# 注意不能带 -fno-pic / -fno-pie；-ftls-model=initial-exec 与 lib/Makefile 的
# SO_CFLAGS 保持一致 —— .so 里静态 __thread 退化成 local-exec 会直接非法。
TCFLAGS := -m64 -ffreestanding -fno-stack-protector -fno-exceptions \
           -fno-unwind-tables -fno-asynchronous-unwind-tables \
           -fomit-frame-pointer -fno-common -O2 -g \
           -fPIC -ftls-model=initial-exec -nostdlib -nostdinc
TCFLAGS += -I../include/stdc -I../include \
           -I../../ablib/freestndchdrs/$(BUILD_ARCH)/include -I../../ablib
TCFLAGS += -I$(GEN) -I$(LJ)
TCFLAGS += $(LJ_CONFIG)

SO_LDFLAGS := -shared -m elf_x86_64 -z noexecstack --hash-style=sysv \
              --no-dynamic-linker -soname luajit.so

# ---- dynasm 参数：全部从 lj_arch.h 的预处理结果推导，避免手抄漂移 -----------
TARGET_TESTARCH := $(shell $(CC) $(TCFLAGS) -E -dM $(LJ)/lj_arch.h 2>/dev/null)

DASM_AFLAGS :=
ifneq (,$(findstring LJ_LE 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D ENDIAN_LE
else
  DASM_AFLAGS += -D ENDIAN_BE
endif
ifneq (,$(findstring LJ_ARCH_BITS 64,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D P64
endif
ifneq (,$(findstring LJ_HASJIT 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D JIT
endif
ifneq (,$(findstring LJ_HASFFI 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D FFI
endif
ifneq (,$(findstring LJ_DUALNUM 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D DUALNUM
endif
ifneq (,$(findstring LJ_ARCH_HASFPU 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D FPU
endif
ifeq (,$(findstring LJ_ABI_SOFTFP 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D HFABI
endif
ifneq (,$(findstring LJ_NO_UNWIND 1,$(TARGET_TESTARCH)))
  DASM_AFLAGS += -D NO_UNWIND
endif
# x86/x64 的 lj_arch.h 不定义 LJ_ARCH_VERSION（那是 ARM/PPC 的东西），
# 这时上游也算不出 VER，留空会让 dynasm 的 -D 解析器拿到空值，干脆不加。
DASM_VER := $(subst LJ_ARCH_VERSION_,,$(filter LJ_ARCH_VERSION_%,$(subst LJ_ARCH_VERSION ,LJ_ARCH_VERSION_,$(TARGET_TESTARCH))))
ifneq (,$(DASM_VER))
  DASM_AFLAGS += -D VER=$(DASM_VER)
endif

# x64 + GC64（LJ_FR2）用 vm_x64.dasc；非 FR2 的 x64 才回落到 vm_x86.dasc。
DASM_ARCH := x64
ifeq (,$(findstring LJ_FR2 1,$(TARGET_TESTARCH)))
  DASM_ARCH := x86
endif
DASM_DASC := $(LJ)/vm_$(DASM_ARCH).dasc

# ---- 目标对象清单 ----------------------------------------------------------
# 与上游 LJCORE_O 的差别：去掉 JIT 记录器 / IR / 优化器 / mcode / FFI /
# profiler / lj_alloc（走 SYSMALLOC），以及 io / os / package / jit 四个库。
LJ_CORE_C := \
	$(LJ)/lj_assert.c $(LJ)/lj_gc.c $(LJ)/lj_err.c $(LJ)/lj_char.c $(LJ)/lj_bc.c \
	$(LJ)/lj_obj.c $(LJ)/lj_buf.c $(LJ)/lj_str.c $(LJ)/lj_tab.c $(LJ)/lj_func.c \
	$(LJ)/lj_udata.c $(LJ)/lj_meta.c $(LJ)/lj_debug.c $(LJ)/lj_prng.c \
	$(LJ)/lj_state.c $(LJ)/lj_dispatch.c $(LJ)/lj_vmevent.c $(LJ)/lj_vmmath.c \
	$(LJ)/lj_strscan.c $(LJ)/lj_strfmt.c $(LJ)/lj_strfmt_num.c $(LJ)/lj_serialize.c \
	$(LJ)/lj_api.c \
	$(LJ)/lj_lex.c $(LJ)/lj_parse.c $(LJ)/lj_bcread.c $(LJ)/lj_bcwrite.c $(LJ)/lj_load.c \
	$(LJ)/lj_lib.c $(LJ)/lib_aux.c

# buildvm 扫描的就是这份清单（-m bcdef / -m ffdef / -m libdef 的输入）。
LJLIB_C := $(LJ)/lib_base.c $(LJ)/lib_math.c $(LJ)/lib_bit.c $(LJ)/lib_string.c \
           $(LJ)/lib_table.c $(LJ)/lib_debug.c $(LJ)/lib_buffer.c

SKY_C := sky/lib_init_sky.c

LJ_C := $(LJ_CORE_C) $(LJLIB_C) $(SKY_C)
LJ_O := $(patsubst %.c,$(OBJ)/%.o,$(notdir $(LJ_C))) $(OBJ)/lj_vm.o

# lj_recdef.h / lj_folddef.h / jit/vmdef.lua 只被 lj_ffrecord.c / lj_opt_fold.c /
# lib_jit.c 引用，这三个文件都不编，所以不生成。
# luajit.h 是**公共头**（lua.h 会 include 它），生成到 src/ 与 lua.h / lauxlib.h /
# lualib.h / luaconf.h 并排 —— 这样使用者只需要 -I lib/luajit/src，不必知道
# 构建目录 obj/ 的存在。上游 src/Makefile 也是生成在源码目录里。
GEN_HDR := $(LJ)/luajit.h $(GEN)/lj_bcdef.h $(GEN)/lj_ffdef.h $(GEN)/lj_libdef.h
GEN_ASM := $(GEN)/lj_vm.S

.DEFAULT_GOAL := all
.PHONY: all clean

all: $(TARGET)

$(OBJ) $(GEN) $(GEN)/host $(HOSTOBJ) $(BINDIR):
	mkdir -p $@

# ---- 阶段 1 规则 -----------------------------------------------------------
$(MINILUA): $(LJ)/host/minilua.c | $(HOSTOBJ)
	$(CC) $(MINILUA_CFLAGS) -o $@ $< -lm

$(GEN)/luajit_relver.txt: .relver | $(GEN)
	cp $< $@

$(LJ)/luajit.h: $(LJ)/luajit_rolling.h $(GEN)/luajit_relver.txt $(MINILUA) | $(GEN)
	$(MINILUA) $(LJ)/host/genversion.lua $(LJ)/luajit_rolling.h \
		$(GEN)/luajit_relver.txt $(LJ)/luajit.h

$(GEN)/host/buildvm_arch.h: $(DASM_DASC) $(MINILUA) $(LJ)/lj_arch.h | $(GEN)/host
	$(MINILUA) dynasm/dynasm.lua $(DASM_AFLAGS) -o $@ $(DASM_DASC)

# buildvm*.c 会 include lj_obj.h -> lua.h -> luajit.h，所以生成头必须是显式
# 先决条件（否则干净构建时 make 可能先编 buildvm 再生成 luajit.h，报
# "luajit.h: No such file or directory"）。
$(HOSTOBJ)/%.o: $(LJ)/host/%.c $(GEN)/host/buildvm_arch.h $(LJ)/luajit.h | $(HOSTOBJ)
	$(CC) $(BUILDVM_CFLAGS) -c -o $@ $<

$(BUILDVM): $(BUILDVM_O) | $(HOSTOBJ)
	$(CC) $(BUILDVM_CFLAGS) -o $@ $(BUILDVM_O) -lm

$(GEN)/lj_vm.S: $(BUILDVM) | $(GEN)
	$(BUILDVM) -m elfasm -o $@

$(GEN)/lj_bcdef.h: $(BUILDVM) $(LJLIB_C) | $(GEN)
	$(BUILDVM) -m bcdef -o $@ $(LJLIB_C)

$(GEN)/lj_ffdef.h: $(BUILDVM) $(LJLIB_C) | $(GEN)
	$(BUILDVM) -m ffdef -o $@ $(LJLIB_C)

$(GEN)/lj_libdef.h: $(BUILDVM) $(LJLIB_C) | $(GEN)
	$(BUILDVM) -m libdef -o $@ $(LJLIB_C)

# ---- 阶段 2 规则 -----------------------------------------------------------
$(OBJ)/%.o: $(LJ)/%.c $(GEN_HDR) | $(OBJ)
	$(CC) $(TCFLAGS) -MMD -MP -c -o $@ $<

$(OBJ)/lib_init_sky.o: $(SKY_C) $(GEN_HDR) | $(OBJ)
	$(CC) $(TCFLAGS) -MMD -MP -c -o $@ $<

$(OBJ)/lj_vm.o: $(GEN_ASM) | $(OBJ)
	$(CC) $(TCFLAGS) -MMD -MP -c -o $@ $<

# libc 符号一律不静态链进来：-l:libsky.so 只用来登记 DT_NEEDED，真正的解析
# 留给内核加载器在加载期做。
$(TARGET): $(LJ_O) | $(BINDIR)
	$(LD) $(SO_LDFLAGS) -o $@ $(LJ_O) -L$(BINDIR) --no-as-needed -l:libsky.so

clean:
	rm -rf obj $(TARGET) $(LJ)/luajit.h

-include $(LJ_O:.o=.d)
