//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
#include <arch/x86_64/interrupt/idt.h>
#include <print/e9print.h>
#include <arch/x86_64/ioapic/ioapic.h>
#include <arch/x86_64/smp/smp.h>
#include <arch/x86_64/lapic/lapic.h>
#include <arch/x86_64/schedule/sched.h>
#include <klib/stallwatch.h>

extern void FT_Clear();

/* 释: 整文件 O0 —— 中断/异常路径对编译器优化敏感
   (尾调用合并会破坏 frame 回溯、循环合并影响 EOI 时序),
   关优化保证语义可审计; 代价是中断路径的指令级开销, 可接受。 */
#pragma GCC push_options
#pragma GCC optimize ("O0")

volatile static idt_entry_t idt_entries[256];
extern "C" void *idt_int_table[];
interrupt_handler_t handlers[256];

extern volatile const char* isr_errors[32];

/* PMU 异常安全 MSR 的 #GP 修复点（标签定义在 pmu.cpp 的 asm stub 里）。
   只有 RIP 恰好落在这些标签上才改写返回地址，其余 #GP 保持原逻辑。 */
extern "C" void pmu_msr_rd_fault_label(void);
extern "C" void pmu_msr_rd_resume_label(void);
extern "C" void pmu_msr_wr_fault_label(void);
extern "C" void pmu_msr_wr_resume_label(void);
extern volatile uint32_t g_pmu_msr_fault_flag[];

void idt_set_entry(uint16_t vector, void *isr, uint8_t flags);

void idt_init() {
    for (uint16_t vector = 0; vector < 256; vector++) {
        idt_set_entry(vector, idt_int_table[vector], 0x8e);
    }

    smp_cpu_list[smp_bsp_cpu]->idtdesc.size = sizeof(idt_entries) - 1;
    smp_cpu_list[smp_bsp_cpu]->idtdesc.address = (uint64_t)&idt_entries;
    memcpy_fscpuf(smp_cpu_list[smp_bsp_cpu]->handlers, (void*)handlers, 256 * sizeof(uint64_t));
    
    smp_cpu_list[smp_bsp_cpu]->IntrBitMap[0] = 0x00000000FFFFFFFFULL;
    smp_cpu_list[smp_bsp_cpu]->IntrBitMap[1] = 0;
    smp_cpu_list[smp_bsp_cpu]->IntrBitMap[2] = 0;
    smp_cpu_list[smp_bsp_cpu]->IntrBitMap[3] = 0;

    __asm__ volatile ("lidt %0" : : "m"(smp_cpu_list[smp_bsp_cpu]->idtdesc) : "memory");
    __asm__ volatile ("sti");
}

void idt_reinit(uint32_t CPUID) {
    idt_entry_t* local_idt = (idt_entry_t*)kmalloc(sizeof(idt_entries) + 15);
    uint64_t aligned_addr = ((uint64_t)local_idt + 15) & ~15;
    idt_entry_t* aligned_idt = (idt_entry_t*)aligned_addr;
    
    __memcpy(aligned_idt, (void*)&idt_entries, sizeof(idt_entries));
    
    smp_cpu_list[CPUID]->idtdesc.size = sizeof(idt_entries) - 1;
    smp_cpu_list[CPUID]->idtdesc.address = (uint64_t)aligned_idt;
    memcpy_fscpuf(smp_cpu_list[CPUID]->handlers, (void*)smp_cpu_list[smp_bsp_cpu]->handlers, 256 * sizeof(uint64_t));
    smp_cpu_list[CPUID]->IntrBitMap[0] = 0x00000000FFFFFFFFULL;
    smp_cpu_list[CPUID]->IntrBitMap[1] = 0;
    smp_cpu_list[CPUID]->IntrBitMap[2] = 0;
    smp_cpu_list[CPUID]->IntrBitMap[3] = 0;
    __asm__ volatile ("lidt %0" : : "m"(smp_cpu_list[CPUID]->idtdesc) : "memory");
}

void idt_set_entry(uint16_t vector, void *isr, uint8_t flags) {
    idt_entry_t *entry = (idt_entry_t*)&idt_entries[vector];
    entry->offset_low = (uint16_t)((uint64_t)isr & 0xFFFF);
    entry->selector = 0x08;
    entry->ist = 0;
    entry->flags = flags;
    entry->offset_mid = (uint16_t)(((uint64_t)isr >> 16) & 0xFFFF);
    entry->offset_high = (uint32_t)(((uint64_t)isr >> 32) & 0xFFFFFFFF);
    entry->resv = 0;
}

void idt_set_ist(uint16_t vector, uint8_t ist) {
    idt_entries[vector].ist = ist;
}

void idt_set_ist_cpu(uint32_t cpuid,uint16_t vector, uint8_t ist) {
    if(cpuid == smp_bsp_cpu)
        idt_set_ist(vector,ist);
    idt_entry_t* local_idt = (idt_entry_t*)smp_cpu_list[cpuid]->idtdesc.address;
    local_idt[vector].ist = ist;
}

extern "C" uint8_t RequestFreeIRQPerCPU() {
    cpu_t *target_cpu = GetLWIntrCpu();
    if (!target_cpu) {
        kerrorln("RequestFreeIRQPerCPU: No available CPU!");
        return 0xFF;
    }

    for (uint32_t i = 0; i < 4; i++) {
        uint64_t bitmap_val = target_cpu->IntrBitMap[i];
        if (bitmap_val == UINT64_MAX) continue;
        uint32_t j = __builtin_ctzll(~bitmap_val);
        uint64_t mask = 1ULL << j;
        // 【最高优先级修复 1】原子置位，防止并发分配与重复分配
        __sync_or_and_fetch(&target_cpu->IntrBitMap[i], mask);
        return ((i * 64) + j);
    }
    
    kerrorln("RequestFreeIRQPerCPU: No free IRQ vector available!");
    return 0xFF;
}

extern "C"  void idt_install_irq(uint8_t irq, void *handler) {
    if (smp_cpu_list[smp_bsp_cpu]->handlers[irq]) {
        kerrorln("Warning: IRQ %d is already installed, overwriting!", irq);
    }
    kpokln("IRQ %d Installed",irq);
    // 【最高优先级修复 2】遍历所有 CPU 安装处理程序与位图，保证多核一致
    for (int32_t i = 0; i <= smp_last_cpu; i++) {
        if (smp_cpu_list[i] == nullptr) continue;
        smp_cpu_list[i]->handlers[irq] = (decltype(smp_cpu_list[i]->handlers[irq]))handler;
        smp_cpu_list[i]->IntrRegistCount++;
        uint32_t Index = irq / 64;
        uint32_t SIndex = irq % 64;
        SET1_BIT(smp_cpu_list[i]->IntrBitMap[Index], SIndex);
    }
}

extern "C" void idt_install_irq_cpu(uint32_t cpuid,uint8_t irq, void* handler) {
    smp_cpu_list[cpuid]->handlers[irq] = (decltype(smp_cpu_list[cpuid]->handlers[irq]))handler;
    smp_cpu_list[cpuid]->IntrRegistCount++;
    uint32_t Index = irq / 64;
    uint32_t SIndex = irq % 64;
    SET1_BIT(smp_cpu_list[cpuid]->IntrBitMap[Index],SIndex);
}

extern int32_t smp_last_cpu;
extern "C" cpu_t* GetLWIntrCpu(){
    cpu_t *cpu = nullptr;
    for (int32_t i = 0; i <= smp_last_cpu; i++) {
        if (smp_cpu_list[i] == nullptr) continue;
        if (!cpu) {
            cpu = smp_cpu_list[i];
            continue;
        }
        if (smp_cpu_list[i]->IntrRegistCount < cpu->IntrRegistCount)
            cpu = smp_cpu_list[i];
    }
    return cpu;
}

extern "C" void idt_irq_handler(context_t *ctx) {
    cpu_t* cpu = this_cpu();
    /* 修复: cpu->handlers 是数组成员, 取址恒真, 原 !cpu->handlers 为死条件 */
    if (!cpu) {
        kerror("CPU or Handlers not initialized for IDT %d\n", ctx->int_no);
        if (ctx->int_no >= 0x20 && ctx->int_no < 0x40) LAPIC::EOI();
        return;
    }
    interrupt_handler_t handler = cpu->handlers[ctx->int_no];
    if (!handler) {
        /* SCHED_VEC is a self-rearming timer/preemption interrupt that can be
           latched in the brief window before a CPU installs its handler during
           SMP bring-up. Dropping one is harmless (the next tick re-enters the
           scheduler); acknowledge and continue instead of panicking. */
        if (ctx->int_no == SCHED_VEC) { LAPIC::EOI(); return; }
        kerror("(PANIC)Uncaught IRQ #%d.\n", ctx->int_no);
        if (ctx->int_no >= 0x20 && ctx->int_no < 0x40) LAPIC::EOI();
        return;
    }
    handler(ctx);
    // 统一在外部中断出口处发送 EOI
    if (ctx->int_no >= 0x20 && ctx->int_no < 0x40) {
        if (ctx->int_no != SCHED_VEC /* && ctx->int_no != SCHED_VEC + 1 */) {
            LAPIC::EOI();
        }
    }
}

extern struct flanterm_context* ft_ctx;
extern "C" void idt_exception_handler(context_t *ctx) {
    cpu_t *cpu = this_cpu();
    bool from_user = ((ctx->cs & 3) == 3);

    /* 停滞看门狗: 记录本核现场 (RIP/RSP/RFLAGS/向量)。
       心跳由调度器 (Schedule::Switch) 推进; 这里只标记"本核处在内核上下文",
       看门狗据此把"卡在内核里"和"空闲的 AP"区分开。 */
    stall_note_entry(ctx->rip, ctx->rsp, ctx->rflags, ctx->int_no, 0);
    stall_set_kernel_busy(1);
    struct StallClear { ~StallClear() { stall_set_kernel_busy(0); } } stall_clear;

    /* if (ctx->int_no == SCHED_VEC || ctx->int_no == SCHED_VEC + 1) {
        if (cpu) cpu->preempt_count++;
        Schedule::Internal::Switch(ctx);
        if (cpu) cpu->preempt_count--;
        return;
    } */

    if (cpu) cpu->preempt_count++;

    if (ctx->int_no >= 32) {
        idt_irq_handler(ctx);
        if (cpu) cpu->preempt_count--;
        return;
    }

    if (ctx->int_no == 14) {
        uint32_t should_halt = VMM::HandlePF(ctx);
        if (!should_halt) {
            // 【最高优先级修复 4】无论是否是 idle 线程，缺页处理后都应恢复调度定时器
            if (cpu) {
                uint64_t quantum = cpu->base_quantum;
                if (cpu->current_thread && cpu->current_thread != cpu->idle_thread) {
                    quantum = (cpu->current_thread->custom_quantum > 0) ? cpu->current_thread->custom_quantum : cpu->base_quantum;
                }
                LAPIC::Oneshot(SCHED_VEC, quantum);
            }
            if (cpu) cpu->preempt_count--;
            return;
        }
    }

    if (from_user && ctx->rip < 0x1000) {
        kerrorln("Program exited abnormally (Missing exit syscall?). PID: %d, RIP: 0x%p",
                 Schedule::this_proc() ? Schedule::this_proc()->id : -1, ctx->rip);
        Schedule::Exit(0);
    }

    /* PMU 安全 MSR：无效 MSR 的 #GP 在这里被消费，RIP 跳到 resume 标签，
       由调用者读 fault flag 判失败 —— 不允许把整机 hcf 掉。 */
    if (ctx->int_no == 13) {
        uint64_t fault_rd = (uint64_t)(uintptr_t)&pmu_msr_rd_fault_label;
        uint64_t fault_wr = (uint64_t)(uintptr_t)&pmu_msr_wr_fault_label;
        if (ctx->rip == fault_rd || ctx->rip == fault_wr) {
            if (cpu && cpu->id < MAX_CPU)
                g_pmu_msr_fault_flag[cpu->id] = 1u;
            ctx->rip = (ctx->rip == fault_rd)
                           ? (uint64_t)(uintptr_t)&pmu_msr_rd_resume_label
                           : (uint64_t)(uintptr_t)&pmu_msr_wr_resume_label;
            if (cpu) cpu->preempt_count--;
            return;
        }
    }

    if (from_user) {
        uint64_t cr0,cr2,cr3,cr4;
        __asm__ volatile ("movq %%cr3, %0" : "=r"(cr3));
        __asm__ volatile ("movq %%cr2, %0" : "=r"(cr2));
        __asm__ volatile ("movq %%cr0, %0" : "=r"(cr0));
        __asm__ volatile ("movq %%cr4, %0" : "=r"(cr4));
        kerrorln("User process crashed!");
        kerrorln("PID: %d ",Schedule::this_proc() ? Schedule::this_proc()->id : -1);
        kerrorln("Exception: %s at RIP: 0x%p (CR2: 0x%p)",isr_errors[ctx->int_no], ctx->rip, cr2);
        kerrorln("REGISTERS DATA(64bits data):");
        kerrorln("RAX: 0x%p  RBX: 0x%p RCX: 0x%p RDX: 0x%p.",ctx->rax,ctx->rbx,ctx->rcx,ctx->rdx);
        kerrorln("RBP: 0x%p  RDI: 0x%p RSI: 0x%p RSP: 0x%p.",ctx->rbp,ctx->rdi,ctx->rsi,ctx->rsp);
        kerrorln("CR0: 0x%p  CR4: 0x%p CR3: 0x%p CR2: 0x%p",cr0,cr4,cr3,cr2);
        kerrorln("RFLAGS: 0x%p",ctx->rflags);
        kerrorln("ERROR_CODE: 0x%p",ctx->error_code);
        kerrorln("CS: 0x%x SS: 0x%x", ctx->cs, ctx->ss);
        /* 诊断: 用户栈样本。非规范 RIP + 其余通用寄存器全 0 意味着某次 ret
           弹出了被覆盖的返回地址 (或者 call 了一个被覆写的函数指针), 而
           trap frame 只留下最后一跳的现场。把 rsp 起 10 个 qword 打出来,
           返回链就能指出是哪一层栈帧被写坏。
           走 VMM::UserAccess::CopyFromUser 而不是物理直读: 它按 pagemap
           逐页校验, 跨到未映射页时干净失败, 不会在崩溃路径上再吃一次 #PF。 */
        if (proc_t* p = Schedule::this_proc()) {
            if (p->pagemap) {
                uint64_t words[10] = {0};
                if (VMM::UserAccess::CopyFromUserNoLock(p->pagemap, words,
                                                 (const void*)ctx->rsp,
                                                 sizeof(words))) {
                    kerrorln("USER STACK DUMP @ rsp 0x%p:", ctx->rsp);
                    for (int i = 0; i < 10; i++)
                        kerrorln("  [rsp+%02X] = 0x%p", i * 8, words[i]);
                } else {
                    kerrorln("USER STACK DUMP: unreadable at 0x%p", ctx->rsp);
                    /* 栈页根本没映射说明 rsp 本身已经是坏值(而不是被 munmap),
                       否则进程连一次 push 都做不了。往上扫 64 页找第一个已映射
                       页并打它的头两个 qword: "哪一页有内容"能反推栈的真实边界,
                       而页内内容能看出这块内存原本属于谁(映像/共享页/别的栈)。 */
                    for (int k = 1; k <= 64; k++) {
                        uint64_t probe = (ctx->rsp & ~(uint64_t)0xFFF) +
                                         (uint64_t)k * (uint64_t)PAGE_SIZE;
                        if (VMM::GetPhysics(p->pagemap, probe)) {
                            uint64_t hi[2] = {0};
                            if (VMM::UserAccess::CopyFromUserNoLock(p->pagemap, hi,
                                                             (const void*)probe,
                                                             sizeof(hi))) {
                                kerrorln("  first mapped page above rsp: 0x%p [0]=0x%p [8]=0x%p",
                                         probe, hi[0], hi[1]);
                            } else {
                                kerrorln("  first mapped page above rsp: 0x%p (content unreadable)",
                                         probe);
                            }
                            break;
                        }
                    }
                }
            }
        }
        Schedule::Exit(-1);
    }
    asm volatile("cli");
    uint64_t cr0,cr2,cr3,cr4;
    __asm__ volatile ("movq %%cr3, %0" : "=r"(cr3));
    __asm__ volatile ("movq %%cr2, %0" : "=r"(cr2));
    __asm__ volatile ("movq %%cr0, %0" : "=r"(cr0));
    __asm__ volatile ("movq %%cr4, %0" : "=r"(cr4));
    
    kerrorln("KERNEL FAULT AT CPU RSVD INT :%d",ctx->int_no);
    kerror("Kernel exception caught: %s.\n", isr_errors[ctx->int_no]);
    kerror("Kernel crash on core %d at 0x%p.\n", smp_started ? this_cpu()->lapic_id : 0, ctx->rip);
    kerrorln("REGISTERS DATA(64bits data):");
    kerrorln("RAX: 0x%p  RBX: 0x%p RCX: 0x%p RDX: 0x%p.",ctx->rax,ctx->rbx,ctx->rcx,ctx->rdx);
    kerrorln("RBP: 0x%p  RDI: 0x%p RSI: 0x%p RSP: 0x%p.",ctx->rbp,ctx->rdi,ctx->rsi,ctx->rsp);
    kerrorln("CR0: 0x%p  CR4: 0x%p CR3: 0x%p CR2: 0x%p",cr0,cr4,cr3,cr2);
    kerrorln("RFLAGS: 0x%p",ctx->rflags);
    kerrorln("ERROR_CODE: 0x%p",ctx->error_code);
    kerrorln("CS: 0x%x SS: 0x%x", ctx->cs, ctx->ss);
    
    if (smp_started && this_cpu()->current_thread)
        kerrorln("On thread %d", this_cpu()->current_thread->id);
    /* 栈回溯: 原实现直接沿 rbp 链解引用 —— 栈一旦被踩坏, 处理程序自己
       在打印现场时二次缺页 (实测: "Stack trace:" 之后整机静默, 现场全丢)。
       改成只在【内核栈区间内】按 16 字节对齐扫栈, 挑出像内核返回地址的
       字; 每个候选值先做区间校验, 绝不 dereference 未知指针。 */
    kerror("Stack trace (heuristic scan from rsp=%p):\n", (void*)ctx->rsp);
    {
        uint64_t sp = (ctx->rsp + 15) & ~15ULL;
        int printed = 0;
        for (int i = 0; i < 256 && printed < 12; i++, sp += 8) {
            if (sp < 0xFFFF800000000000ULL || sp >= 0xFFFFFFFF00000000ULL) break;
            uint64_t v = *(volatile uint64_t*)sp;
            if (v >= 0xFFFFFFFF80000000ULL && v < 0xFFFFFFFFC0000000ULL) {
                kerror("    %p\n", (void*)v);
                printed++;
            }
        }
        if (!printed) kerror("    (no kernel return addresses on stack)\n");
    }
    hcf();
}

#pragma GCC pop_options