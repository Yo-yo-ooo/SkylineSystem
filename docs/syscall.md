<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->

# System call ABI (not POSIX)

Source: `kernel/include/arch/x86_64/schedule/syscalln.h`,
`kernel/src/arch/x86_64/schedule/syscall.cpp`, `syscall/*.cpp`.

SkylineSystem doesn't try to be Linux/POSIX ABI compatible. The table below lists the base calls
numbered 0-16 in numeric order, plus the later additions through slot 31. The kmod fixed-contract table
is now 0..31 (32 entries, no reserved holes); slot 32 is a Tier0 debug entry inside the reserved
32..63 range, and 33..63 remain undefined. Register conventions are pinned by
`lib/base/arch/x86_64/syscall.c` and the per-call implementations under `syscall/`; this document only
fixes the numbers and semantics.

Additions in 2026-11: fixed slot 22 = `mkdir` (`ext4_dir_mk`, used by Setup to create
`/mp/system`), fixed slot 23 = `readdir` (`ext4_dir_open` / `ext4_dir_entry_next`, used by Explorer
to enumerate real ext4 directories), fixed slot 31 = `child_event` (the desktop drains child exit
events, replacing the 500ms `sys_kill(pid,0)` polling), and the reserved debug slot 32 = `sched_ctl`
(§1).

## 1. Calling convention

- Entry goes through MSR `LSTAR`, installed by `syscall_init()`.
- Call number in `rax`; arguments follow System V register order.
- Return value in `rax`; negative means an error code.
- Kernel-side handling finishes with interrupts disabled or under a spinlock. On return `swapgs`
  switches back to the user GS.

### Debug: scheduler progress-feedback control (32, 2026-11)

| # | Name | Semantics |
|---|---|---|
| 32 | `SCHED_CTL` | `(op, arg)`: op 0 = GET resolved mode (`0` off, `1` RIP, `2` PMU); op 1 = SET with `arg` 0..3 (`3` = AUTO), returns the new resolved mode; op 2 = GET raw stored mode (may be `3` AUTO); op 3 = GET PMU info bitmap (bit0 available, bits 8..15 version, bits 16..23 fixed counters, bit24 instructions-retired, bit25 advertised/passed CPUID gate, bit26 advertised-but-self-test-failed, bit27 MSR access faulted); op 4 = wakeup-preempt requests; op 5 = `CheckPreempt` self-IPI fires; op 6 = same-CPU requests; op 7 = cross-CPU preempt IPIs; op 8 = `Switch` entries that consumed a pending `need_resched`; op 9 = PIT `Tick` entries that consumed it and yielded; op 10/11/12 = same-CPU wake-to-consume latency count / TSC-cycle sum / TSC-cycle max; op 13/14/15 = cross-CPU IPI-to-next-Switch latency count / TSC-cycle sum / TSC-cycle max; op 16 = diagnostic SCHED_VEC injection to CPU `arg` (trusted only); op 17 = HPET-calibrated TSC cycles per ms; op 18 = reset IPI latency counters (trusted only); op 19/20/21 = per-CPU gap between consecutive scheduler `Switch` entries: count / microsecond sum / microsecond max; op 22 = reset the tick-gap counters (trusted only); op 23 = number of syscalls that took >5 ms; op 24 = diagnostic safe-MSR self-test (invalid MSR; bit0 = read #GP caught, bit1 = write #GP caught; trusted only); op 25 = number of currently-held kmod platform locks (normally 0; STALL dumps print the per-lock caller trace); op 26 = run a PMU self-test and return the retired-instruction delta (0 = unavailable/not counting; trusted only); op 27 = per-CPU PMU lazy-init bitmap; op 28/29/30 = per-CPU context switches / (thread_steals<<32 | steal_attempts) / (push_success<<32 | try_pushes), with `arg` = CPU id; op 31 = per-CPU runqueue state (thread_count<<32 | bit0 has_runnable | bit1 has_surplus); other ops return `-EINVAL`. |

Slot 32 lives in the reserved 32..63 range, not in the 0..31 fixed contract table, so the contract
count stays 32. It is implemented by Tier0 (`syscall_registry.cpp` -> `SchedCtlGet/Set/Raw/PmuInfo`)
and used by the boot-time `hw` probe: stock QEMU logs `[hw] sched_ctl: before=0 set_auto=0 after=0
raw=3 pmu=0x0`, where AUTO resolves to off because the PMU is unavailable. The patched TCG model in
`tests/pmu/` instead validated `before=2 set_auto=2 after=2 raw=3 pmu=0x3010201`. The same probe also applies an
optional `/mp/sched.mode` file (first line 0..3) before exiting and logs
`[hw] sched.mode=N -> resolved=M raw=K`, so a mode A/B only needs a different file on the disk
image. On stock QEMU, `sched.mode=2` logs `resolved=1 raw=2`: the request is stored but the effective
signal falls back to RIP because no PMU exists. The desktop's `[perf]` line also appends
`preempt=<req>/<fires>/<self>/<ipi>/<consumed>/<tick>` (ops 4..9), `wake=<avg_us>/<max_us>`
(ops 10..12), `ipi=<avg_us>/<max_us>` (ops 13..15), `cursor=<avg_us>/<max_us>` and
`csleep=<avg_us>/<max_us>` (user-space cursor latency: total, and the sleep-return part),
`slow=<n20>/<n50>` (cursor events over 20/50 ms), `tgap=<avg_us>/<max_us>` (ops 19..21) and
`sslow=<count>` (op 23), so a live boot shows whether requests are cross-CPU (IPI) or same-CPU
(need_resched), whether `CheckPreempt` converted one into a self-IPI, how many pending flags were
consumed by a `Switch` entry or by the PIT tick's `Yield`, and how long both wake-to-consume paths
take. The `hw` probe also exercises the cross-CPU path deliberately:
`[hw] ipi_lat: sent=3 n=3 avg_us=113 max_us=212` on QEMU, via ops 16/18/13..15/17.

## 2. The table

### File I/O (0-5)

| # | Name | Semantics |
|---|---|---|
| 0 | `FOPEN` | open a path, return a file descriptor |
| 1 | `FWRITE` | write by fd |
| 2 | `FREAD` | read by fd |
| 3 | `FCLOSE` | close the fd |
| 4 | `FLSEEK` | move the file offset |
| 5 | `FSIZE` | query file size |

Behind it sits the VFS layer: hashmap mount-point resolution plus a sharded red-black tree fd
allocator. See [filesystems.md](filesystems.md).

### Process and threads (6-13)

| # | Name | Semantics |
|---|---|---|
| 6 | `THREAD_LAUNCH` | start a thread inside the current process |
| 7 | `GETTID` | current thread id |
| 8 | `GETPID` | current process id |
| 9 | `EXIT` | thread or process exit |
| 10 | `PMMAP` | map physical or device memory into the user address space |
| 11 | `YIELD` | yield the CPU voluntarily (3EVDF rarely needs it, kept anyway) |
| 12 | `LOAD` | load an ELF image |
| 13 | `LAUNCH` | create a process and start an ELF; this is how `/mp/desktop.elf` gets started |

Process and thread descriptors hang off `pid2proc_tree`, an ART radix tree, protected by
`PID2PROC_TREE_LOCK`. `NOT_RUNQ_P` is the set of threads not currently on a run queue.

### Memory (14-15)

| # | Name | Semantics |
|---|---|---|
| 14 | `MMAP` | user mmap: anonymous, file mapping or shared frames |
| 15 | `MUNMAP` | unmap |

Underneath: the VMA layer (`vma.cpp`), huge pages and CoW. See [memory.md](memory.md).

### System info (16)

| # | Name | Semantics |
|---|---|---|
| 16 | `SYSINFO` | online CPU count, memory layout, feature bits; the compositor reads it to decide how many workers to start |

### Directory enumeration (23, 2026-11)

| # | Name | Semantics |
|---|---|---|
| 23 | `READDIR` | `(const char* path, char* buf, uint64_t cap, uint64_t flags)` → bytes written, or a negative errno |

`sys_readdir` lives in `kernel/modules/x86_64/syscall/fops.cpp` and is registered by the
builtin component `kernel.syscall.file` on fixed slot 23, the slot that used to be a reserved hole.
It resolves the mount with `GetMount()`, accepts ext4 only (anything else returns `-ENOSYS`), and
iterates with `ext4_dir_open()` / `ext4_dir_entry_next()` / `ext4_dir_close()` from the in-tree
lwext4 layer. No extra mount lock is taken.

The output is line-oriented text rather than a binary struct, so kernel and userspace never have to
agree on layout or alignment:

```
d|<name>\n     directory
f|<name>\n     regular file
?|<name>\n     other inode type
\0             terminator (not counted in the return value)
```

- `.`, `..` and `inode == 0` holes are filtered in the kernel.
- Names are raw ext4 directory-entry bytes (≤ 255) and never path-qualified.
- `cap` is clamped to 64 KiB. On overflow the kernel stops at the last complete line, never mid-name.
- Errors: `-EINVAL` (cap=0 or too large), `-EFAULT` (bad user pointer), `-ENOENT` (no mount point),
  `-ENOMEM`, `-ENOSYS` (non-ext4), `-EIO` (ext4 return code).

Userspace calls it as `syscall(SYSCALL_READDIR, path, buf, cap, 0, 0, 0)`. `programs/explorer/` is
the first consumer: it sorts entries with directories first, asks sizes through `fopen`/`fsize`, and
falls back to the legacy static `/mp/files.index` when the kernel returns `-ENOSYS`.

## 3. Trade-offs

- Deliberately thin. No signal delivery (`syscall/signal.cpp` is a stub), no full socket family, no
  futex. That policy lives in userspace.
- Minimal mechanism: threads, memory mapping, files, sysinfo. Window system, compositor and shell are
  all assembled in userspace.
- Number ranges stay stable. The 0..31 fixed contract is full; slot 32 is the Tier0 debug entry and
  33..63 stay undefined, so new calls cannot be inserted into an existing number — rebuilt user ELFs
  would call the wrong entry.
