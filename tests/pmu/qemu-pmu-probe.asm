; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: MIT
; Throwaway real-mode PMU probe for QEMU. Output: debugcon port E9.
BITS 16
ORG 0x7C00
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov si, m_banner
    call puts

    xor eax, eax
    cpuid
    mov [max_leaf], eax
    mov si, m_0
    call puts
    mov eax, [max_leaf]
    call puthex
    mov si, m_v
    call puts
    mov eax, ebx
    call puthex
    mov eax, edx
    call puthex
    mov eax, ecx
    call puthex
    call crlf

    cmp dword [max_leaf], 0x0A
    jb .no_leaf
    mov eax, 0x0A
    xor ecx, ecx
    cpuid
    mov [a_eax], eax
    mov [a_edx], edx
    mov si, m_a
    call puts
    mov eax, [a_eax]
    call puthex
    mov si, m_b
    call puts
    mov eax, ebx
    call puthex
    mov si, m_c
    call puts
    mov eax, ecx
    call puthex
    mov si, m_d
    call puts
    mov eax, edx
    call puthex
    call crlf

    test byte [a_eax], 0xFF
    jz .no_pmu
    test byte [a_edx], 1
    jz .no_pmu
    mov si, m_prog
    call puts

    mov ecx, 0x390       ; IA32_PERF_GLOBAL_OVF_CTRL
    mov eax, 0x0F
    xor edx, edx
    wrmsr
    mov ecx, 0x38D       ; IA32_FIXED_CTR_CTRL: OS + user
    mov eax, 3
    xor edx, edx
    wrmsr
    mov ecx, 0x38F       ; IA32_PERF_GLOBAL_CTRL: enable fixed 0
    rdmsr
    or edx, 1
    wrmsr
    mov ecx, 0x309       ; IA32_FIXED_CTR0 = 0
    xor eax, eax
    xor edx, edx
    wrmsr
    mov cx, 20000
.work:
    nop
    dec cx
    jnz .work
    mov ecx, 0x309
    rdmsr
    mov [after_lo], eax
    mov [after_hi], edx
    mov si, m_ctr
    call puts
    mov eax, [after_hi]
    call puthex
    mov eax, [after_lo]
    call puthex
    call crlf
    cmp dword [after_hi], 0
    jne .counting
    cmp dword [after_lo], 0
    je .zero
.counting:
    mov si, m_count
    jmp .done
.zero:
    mov si, m_zero
    jmp .done
.no_leaf:
    mov si, m_no_leaf
    jmp .done
.no_pmu:
    mov si, m_no_pmu
.done:
    call puts
.hang:
    cli
    hlt
    jmp .hang

puts:
    lodsb
    test al, al
    jz .ret
    out 0xE9, al
    jmp puts
.ret: ret
crlf:
    mov al, 13
    out 0xE9, al
    mov al, 10
    out 0xE9, al
    ret
puthex:                  ; Print EAX as 8 hex digits; preserve registers.
    pushad
    mov esi, eax
    mov cx, 8
.digit:
    mov eax, esi
    shr eax, 28
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .emit
    add al, 'A' - '0' - 10
.emit:
    out 0xE9, al
    shl esi, 4
    loop .digit
    popad
    ret

m_banner:  db 'PMU PROBE', 13, 10, 0
m_0:       db '0=', 0
m_v:       db ' V=', 0
m_a:       db 'A=', 0
m_b:       db ' B=', 0
m_c:       db ' C=', 0
m_d:       db ' D=', 0
m_no_leaf: db 'NO_CPUID_A', 13, 10, 0
m_no_pmu:  db 'NO_PMU', 13, 10, 0
m_prog:    db 'PROGRAMMING', 13, 10, 0
m_ctr:     db 'CTR=', 0
m_count:   db 'COUNTING', 13, 10, 0
m_zero:    db 'ZERO', 13, 10, 0
max_leaf:  dd 0
a_eax:     dd 0
a_edx:     dd 0
after_lo:  dd 0
after_hi:  dd 0

TIMES 510-($-$$) db 0
DW 0xAA55
