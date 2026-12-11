# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only
#
# tests/sched/nn/Makefile — 调度意图分类器（NN v1）宿主基准
#
# -fno-tree-vectorize 是刻意的：内核 KMOD_CXXFLAGS 是 -mno-sse，
# 标量整数；若让宿主 GCC 向量化，这里测出来的周期数就不可信。
# 想更贴近内核可再加 SCALAR=1（-mno-sse -mno-sse2 -mno-80387）。

CC      ?= gcc
CFLAGS  := -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
           -fno-tree-vectorize -I../../../kernel/include
ifeq ($(SCALAR),1)
CFLAGS  += -mno-sse -mno-sse2 -mno-80387
endif

all: nn_bench

nn_bench: nn_bench.c nn_weights.h ../../../kernel/include/kmod/contracts/sched_nn.h
	$(CC) $(CFLAGS) nn_bench.c -o $@

gen: nn_weights.h
nn_weights.h: gen_nn.py
	python3 gen_nn.py

clean:
	rm -f nn_bench

.PHONY: all gen clean
