<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->

# Scheduler: EEVDF placement, progress feedback, and timer/wakeup latency

Source: `kernel/src/arch/x86_64/schedule/sched.cpp`, `task.cpp`, `timer.cpp`, `syscall/`.

This describes what the scheduler does, and — where it matters — what it deliberately doesn't.

## 1. Structure

Each CPU has a red-black tree run queue keyed by virtual deadline. On enqueue,
`deadline = vruntime + slice × 1024 / weight` (the base slice is fixed wall-clock; weight only scales
the *virtual* deadline, as in Linux EEVDF). Since the offset is weight-dependent, deadline order is no
longer vruntime order: higher-weight threads get earlier virtual deadlines and are selected more often.
Nodes carry a `min_vruntime_subtree` augmentation, and the comparison points prefetch (`PREFETCH_R`).

Placement is the full EEVDF `place_entity` shape and no longer clamps vruntime to the average:

- new entity: START_DEBIT — `vruntime = avg + slice × 1024 / weight`;
- wake after sleep: restore the saved weighted lag, symmetrically clamped to ±2 × slice;
- continuously runnable / migrated: clamp lag to ±2 × slice on both sides. The lagging side bounds
  accumulated credit; the leading side bounds how far a low-weight thread can run ahead (otherwise it
  can stay ineligible for a long time — fatal if it holds a lock another CPU is spinning on).

`vruntime` advances by real elapsed milliseconds × 1024 / weight, and `avg_vruntime` advances at the
load-weighted rate.

`Pick()` takes the earliest virtual deadline among eligible entities (`vruntime <= avg_vruntime`),
falling back to the earliest deadline when none is eligible.

## 2. Progress feedback (default: AUTO → PMU if present, else off)

`sched_feedback_mode` defaults to AUTO: mode 2 (PMU) when the PMU is available, otherwise mode 0
(pure EEVDF). Stock QEMU/TCG exposes no PMU and therefore runs pure EEVDF; the patched QEMU 8.2.2
TCG model in `tests/pmu/` exercises mode 2 without real hardware. RIP is mode 1 and only used when
explicitly forced.

Why not RIP by default: a DOOM A/B on the same ISO measured 33.96 FPS with RIP vs 33.84 FPS without
(0.35%, inside run-to-run noise), and the model's p99 wake latency differed by one tick. `tests/sched`
SCENARIO 10 (4 busy + 1 interactive) likewise shows RIP feedback moving the worst-case wake latency by
roughly one tick with essentially identical p50/p99 and switch counts. The feedback path stays for
experimentation, but it is not enabled by default: RIP remains a weak proxy for progress; AUTO resolves
to PMU when present and to off otherwise, and mode 2 exists to give the same machinery a real signal.

Mode can be changed at runtime through syscall 32 (`sched_ctl`, slot 32) or at boot from an optional
`/mp/sched.mode` file: the `hw` boot probe reads the first line (0..3), applies it, and logs
`[hw] sched.mode=... -> resolved=...` plus the kernel's `[sched] feedback mode old -> new`. Editing
that one file on `disk.img` is enough for an A/B on the same ISO; no kernel rebuild.

- **1 = RIP delta** (legacy): samples RIP movement between ticks. RIP delta measures code-position
  movement, not work — a tight compute loop and a spin loop look identical.
- **2 = PMU retired instructions**: reads `IA32_FIXED_CTR0` (CPUID.0AH fixed counter 0); an explicit
  mode-2 request resolves to mode 1 (RIP) when the PMU is unavailable. AUTO never selects RIP.
  See §2b.
- **3 = AUTO** (default): resolve to 2 when the PMU is available, otherwise 0. `SetMode(0/1/2)`
  overrides it; `SetMode(3)` restores automatic.

When enabled, samples go through a Q10 fixed-point dual-channel EWMA, producing a fast/slow
multiplier `mult` clamped to [0.25x, 2.5x] plus a signed correction `adj` of ±4 ticks. Together they
set the thread's slice length:

```text
eff_quantum = (base × fused_mult >> 10) + adj
```

That value is used in exactly one place: the LAPIC oneshot timer duration, the `get_dynamic_quantum()`
call site in `sched.cpp`.

What it does not touch:

- `Pick()` never sees `mult` or `adj`; selection stays deadline-decided, and the feedback never
  enters the accounting path.
- `vruntime` is charged by real time and is not scaled by the multiplier.
- So the feedback shapes preemption rhythm and interrupt latency — busy-waiting threads get
  interrupted more often, progressing threads get longer uninterrupted runs — and does not change CPU
  share. Fairness stays with vruntime.

### 2b. PMU signal (mode 2)

`kernel/src/arch/x86_64/pmu/pmu.cpp` programs fixed counter 0 per logical CPU:

- detect with CPUID.0AH (version, fixed-counter count, and fixed counter 0 = instructions retired);
- `IA32_FIXED_CTR_CTRL = 0b11` (OS+User), `IA32_PERF_GLOBAL_CTRL |= 1<<32`, reset `IA32_FIXED_CTR0`;
- lazy per-CPU init on first use; a boot self-test runs a known loop and disables the PMU if the
  counter does not advance (some virtualized/TCG setups advertise the leaf but do not count).

The scheduler snapshots the counter at dispatch and diffs at switch-out; a thread cannot migrate
inside a slice, so both reads come from the same per-CPU counter. Known bias: interrupt and kernel
instructions executed during the slice are charged to the running thread.

### 2c. Wakeup preemption

`TriggerPreempt()` requests preemption when a woken thread should beat the current one. Remote CPUs
get a `SCHED_VEC` IPI immediately; a same-CPU request sets `need_resched` and is consumed at the next
timer tick — unless `CheckPreempt()` runs first. It is now called on syscall exit (after the handler
has released its locks), so a mutex unlock inside a syscall preempts the unlocker before returning to
user mode instead of waiting up to a full quantum.

The desktop `[perf]` line reports `preempt=req/fires/self/ipi/consumed/tick` (syscall 32 ops 4..9),
`wake=<avg_us>/<max_us>` (ops 10..12), and `ipi=<avg_us>/<max_us>` (ops 13..15), all TSC cycles
converted with the desktop's TSC-per-ms. Desktop and DOOM runs both measured `wake` at **4–5 µs
average / ~190 µs max** with ~1.3k same-CPU requests, 0 `CheckPreempt` self-IPIs, and consumption by
`Switch` or the PIT tick's `Yield` in the same scheduler/timer call. Real cross-CPU preempt IPIs were
absent from both workloads, so `hw` injects one diagnostic `SCHED_VEC` into CPUs 1..3 at boot
(`sched_ctl` op 16, trusted only, then op 18 resets the IPI-latency counters); the measured IPI-to-`Switch`
latency was **113 µs average / 212 µs max**. `CheckPreempt` remains a fallback for syscall-context
wakeups.

The desktop cursor thread (2 ms absolute period) additionally measures how late it actually resumes
(`t1 − due`, including the yield top-up) and reports `cursor=<avg_us>/<max_us>` in `[perf]`; a second
pair `csleep=<avg_us>/<max_us>` records only the sleep return relative to `due`, splitting
"timer woke late" from "yield took long". The first split measured `csleep` at ~0.85 ms of a ~1.3 ms
total, so the timer clock, not the yield path, dominated.

The timer wheel and `Sleep` now use `PIT::FineMS()`: HPET nanoseconds / 1e6 when HPET is available,
falling back to the PIT millisecond clock. `vruntime` accounting still uses `TimeSinceBootMS()`. With
the fine clock, `csleep` fell to **~0.58 ms** and `cursor` to **~0.81 ms** (max ~10 ms). The remaining
floor is the 1 ms quantization of the timer-wheel deadlines.

Thread placement was tested as a tail-latency fix: letting the kernel pick the least-loaded CPU for
the cursor thread (`sys_thread_launch` hint `UINT64_MAX`) made the DOOM-loaded average worse
(~2.2 ms vs ~1.2 ms with the fixed CPU 0 placement), while the ~140 ms maximum stayed. The spikes are
the timer wake itself being delayed by long kernel/interrupt-masked sections, not by CPU choice, so
the fixed placement is kept.

`[perf]` also reports `tgap=<avg_us>/<max_us>`: the interval between consecutive entries to
`Schedule::Switch` on a CPU (syscall 32 ops 19..21, microseconds; op 22 resets it — trusted only — so
the boot phase does not pollute the maximum). It separates "timer wheel could not run because
interrupts stayed disabled" (large `tgap`) from "flag/timer fired but the thread was not picked"
(normal `tgap` with large `csleep`).

`syscall_entry` runs every syscall with `cli`, so a long syscall masks timer interrupts just like a
long kernel lock section. `sched_ctl` op 23 and `[syscall] slow nr=...` log syscalls over 5 ms
(`[perf]` shows the count as `sslow=`). An idle boot recorded:
`nr=2 (fread) 273 ms`, `nr=12 (load) 124 ms`, `nr=0 (fopen) 11 ms`, `nr=21 (dev_mmap) 8 ms`;
`nr=28 (sleep)` appears long because the measurement includes the requested sleep. Those `fread`/
`load` syscalls are the mechanism behind the 10–20 ms tick gaps and the 669 ms startup spike; fixing
them means shortening the disk-wait IRQ-masked path (e.g. AHCI polling) or moving the I/O off the
calling thread.

A cooperative-yield attempt was first tried at 16 KiB spacing inside the 8 KiB `fread` big-read loop
(`Schedule::Yield()`, software `SCHED_VEC`, no IF needed). It cut the slow `fread` worst case
273→~150 ms and the startup cursor spike 669→33 ms, but a DOOM run produced a `STALL WATCHDOG`
(CPU 1 waiting on a lock held by CPU 0 in interrupt context), so it was reverted.

A bounded retry at **128 KiB spacing** (16 yields for a 2 MiB read, so the interaction-thread wait is
bounded by roughly one 128 KiB disk chunk instead of the whole read) was validated with four runs
(two 50 s idle boots, two 65 s DOOM runs): **all `stalls=0 panic=0`**. DOOM `tgap` maximum fell from
669 ms to 152 ms and cursor maximum from 669 ms to 215 ms; average cursor stayed host-load dependent
(~2.7 ms in that run). The bounded version is kept, with the caveat that the stall is intermittent —
four clean runs do not prove the lock/IRQ root cause is gone.

A similar bounded-yield attempt inside `kelf_read_file` (128 KiB chunks, yielding between chunks) was
**reverted**: one DOOM run hit a kernel page fault (`memcpy_fscpuf`, bogus kernel stack pointer,
held-lock snapshot at `printf_`). The generic ELF reader is called from contexts that may hold locks
or run before/around scheduler setup, so it is not a safe yield point; `load` remains a long
IRQ-masked syscall. After reverting, two DOOM runs gave one intermittent `STALL WATCHDOG` and one
clean run — the stall is still environmental/pre-existing, not proven fixed.

A DOOM run measured `tgap` average ~0.47 ms with a single **669 ms** maximum that exactly matched a
669 ms cursor/csleep spike at `t≈8.6 s`; the 10–21 ms routine gaps were interleaved with dynamic
`kmod` loads and ELF mapping. Steady-state (after startup) the cursor tail was ~20–30 ms. So the
large interactive tail comes from long interrupt-masked kernel sections during module/ELF loading,
not from the timer wheel or from which CPU runs the thread.

For the record, the pre-HPET timer-rearm history: the first measurement was **~1.5 ms average /
26 ms max** because timer wheels only ran when the running thread's quantum expired, so a 2 ms sleeper
sharing a CPU with a long-quantum thread waited far too long. `Schedule::Switch` now clamps the LAPIC
oneshot to 1 ms whenever `TimerPending()` is true (except on the idle path, which already did this), so
`TimerTickWheels` runs and can wake short sleepers even while a long quantum is in flight. With the
1 ms rearm alone the cursor metric was **~0.7–1.2 ms average / 10–12 ms max across runs** (from
~1.5 ms / 21–26 ms). Two alternatives were measured and rejected: raising the PIT to 1000 Hz made it
worse (~2.0 ms average, more interrupts), and arming to the nearest timer expiry made it much worse
(~6.2 ms, because the coarse PIT millisecond can keep the expiry "not reached" while the LAPIC keeps
firing). The fixed 1 ms rearm stays; the HPET fine clock described above is layered on top of it.

### 2d. Intermittent lock stall observed (mode-independent)

During boot testing, one CPU intermittently stopped being scheduled while it spun on a lock
(`FFFF90000000EE20`, acquired at a module site). The full-CPU panorama shows the waited lock's holder
absent from every CPU slot, the other CPUs inside their own `sched_lock` with interrupts disabled, and
a negative TSC age caused by a lock taken between the report's TSC sample and the slot read (now
clamped to 0). The same signature appears with feedback off and on, so it is a pre-existing lock/IRQ
lifetime issue (a spinlock held across a schedule/sleep, or a nested re-acquisition), not EEVDF
accounting.

Round 3 added the tooling needed to identify the owner: each CPU now keeps a depth-4 **held-lock
stack** (`held_lock`/`held_site`/`held_tsc`), the report resolves a waited lock against every CPU's
stack and prints the owner CPU + depth (or `not tracked`), and the kmod loader logs each module's
`img=<base>+<size>` so an address can be mapped back to a module. The stall did not reproduce in 12
instrumented boots (both feedback modes), so it remains an open item; the next occurrence should name
the owner directly.

A later DOOM run reproduced the stall: CPU 1 sat for 3.75 s while CPU 0 held a lock at
`kmod_lock_acquire` in interrupt context. A kmod lock-spin log (waiter's lock address, caller and wait
time) is being validated by another agent to name the deadlock pair; the root cause is still open — do
not treat this as resolved.

A different signature appeared during a PMU-fix boot: CPU 3's scheduler heartbeat went stale for
3–15 s (repeated reports) while the rest of the system kept running; CPU 0's snapshot was inside
`TimerTickWheels` holding `sched_lock` (symbolized from the same build). Since the heartbeat advances
only when a CPU enters `Switch`, this points at a lost LAPIC tick rather than a lock deadlock.

Diagnostics added in rounds 25/26: each CPU slot records whether its LAPIC timer is armed and the last
`StopTimer` site code (1 = Switch entry, 2 = Yield, 3 = PAUSE, 4 = Sleep, 5 = Exit); stall dumps print
`LAPIC timer: armed/STOPPED` and the site code. Two paths that could return with the timer stopped are
also fixed defensively: `Sleep` rearms a 1 ms tick when the deadline already passed instead of
returning without `Yield`, and `Resume` arms a local oneshot after its self-IPI so a `PAUSE`/`Resume`
pair cannot leave the CPU tickless. Five instrumented boots (three before the rearm fixes, two after)
showed no stall, so the root cause remains open until the next occurrence is captured with timer state.

Each CPU also keeps a ring of its last eight `Switch` gaps (microseconds + raw TSC). Stall dumps print
it as `recent tick gaps`, so the next report shows whether the scheduler cadence degraded gradually
(interrupt latency creeping up) or vanished between two entries (timer stopped / vector not delivered).

Per-CPU scheduling counters are exposed through `sched_ctl` op 28 (context switches) / op 29
(thread_steals<<32 | steal_attempts) / op 30 (push_success<<32 | try_pushes); `hw` logs
`[hw] cpuN: ctx=... steal=... push=...` at boot, which shows whether SMP load-balancing paths are
actually exercised instead of being inferred from code. The desktop `[perf]` line aggregates them as
`sched=<ctx>/<steal_ok>:<attempts>/<push_ok>:<attempts>` and adds per-CPU queue lengths
`runq=c0,c1,c2,c3` (op 31: thread_count<<32 | has_runnable | has_surplus).

A 35 s idle run measured ~75k context switches with 0 steals and 2 pushes; a 60 s DOOM run ~130k
switches with 0 steals and 3 pushes, while `runq` showed one CPU at 2 queued threads and the others at
0–1. Steal only runs on an idle CPU, and here every CPU kept a current thread; the push call-site gate
was `thread_count > 2`, so a CPU with 1 running + 2 queued never even attempted a push. Lowering the
gate to `> 1` made balancing active (42 pushes idle, ~245 under DOOM), but one DOOM run then produced
13 repeated "CPU 0 has not run" watchdog reports; the aggressive-gate experiment was reverted and the
conservative threshold kept. The imbalance is therefore documented rather than "fixed" — a safer
rebalancing trigger needs to avoid the stall seen here.

A global slow-spin recorder experiment was attempted and removed: logging a >38 ms wait from inside
`spinlock_lock` self-deadlocked desktop startup (`kprintf` takes `ptf_lock`), and the record-only ring
variant that replaced it also hung the same boot stage, so the experiment was fully reverted.
Lock-contention diagnosis remains stallwatch-based (held-lock stacks + the kmod trace + timer/tick-gap
state); do not re-add spin timing inside the lock primitive without first proving it safe in a boot test.

`kmod_lock_acquire/release` additionally maintain a small per-lock trace table (lock, CPU, caller,
acquire TSC). Every stall dump starts with `kmod held-lock trace:`, naming the caller of each
currently-held kmod platform lock, and `sched_ctl` op 25 reports the held count (normally 0). This
turns the recurring "held at `kmod_lock_acquire` (site …)" lines into an actual caller path.

Network-driver lock contention was also tested (a reported suspicion): the e1000 driver now logs
`[e1000] tx lock spin/hold` (>20 ms / >5 ms) and `[e1000] PollRX ...` (>5 ms of IRQ-off receive), and
a compile-time `NET_PING_STRESS` mode shortens the gateway ping from 3 s to 50 ms. Two DOOM runs under
that ~60x traffic increase produced `stalls=0 panic=0` and no TX-lock or slow-PollRX logs, so this
experiment does not support the NIC-lock hypothesis; the diagnostics stay in place and the stress
mode defaults off.

A 19-minute DOOM soak (38 016 frames) produced four `LOCK STALL WATCHDOG` reports but no panic, and
the system kept rendering; the `kmod held-lock trace` was empty at each report and the same dumps show
the reporting CPUs inside `Schedule::Yield` (`int SCHED_VEC`) with a stopped-timer site-1 entry, i.e.
normal software swearing, not a deadlock. The held-lock report condition was "holder claimed >1 s +
*any* CPU has a fresh wait record"; a CPU that just entered a spin also sets `wait_since`, so the pair
can fire spuriously. The condition now also requires the waiter's `wait_since` age to exceed 0.25 s.
This is a diagnostic-quality fix; the underlying attribution can still be noisy under long console
locks, and the stall root cause remains open.

## 3. What is (and isn't) EEVDF here

Removed (CFS-era leftovers):

- the symmetric `vruntime` clamp into `[avg−q, avg+2q]` on every enqueue ("sleeper fairness");
- the asymmetric wake clamp `[avg−4q, avg+8q]`;
- the constant `deadline = vruntime + base_quantum` offset (which made deadline order equal vruntime
  order);
- the weight-scaled wall slice (`base_quantum × weight / 1024`), which double-counted weight once the
  virtual deadline became weight-scaled.

Still not textbook EEVDF:

- the run budget truncates at `avg_vruntime` ("run until lag is exhausted"). A deadline-truncated
  variant was measured and rejected: it let RIP feedback change CPU share (1.9% spread) and pushed
  p99 wake latency from 48 to 63 ticks in the model, because a shortened slice can re-pick the same
  entity under the same deadline;
- when a feedback mode is enabled, it still changes the effective wall slice, bounded by the
  eligibility budget (mode 0 never does);
- the base quantum is adapted every 100 ms ([2,15] ticks) rather than fixed.

Tests: `tests/sched` (SCENARIO 6–9) assert START_DEBIT, symmetric lag clamping, weighted virtual
deadlines, deadline-first selection, share ∝ weight, and that RIP feedback does not change shares.

## 4. Dynamic base quantum and aging

`dynamic_adjust_quantum()` moves `base_quantum` (clamped to [2,15] ticks) every 100ms based on idle
ratio and context-switch count.

On the feedback side:

- 50ms without a sample makes `mult` decay toward 1.0 in 1/16 steps and `adj` toward 0. The source
  comments record the old bug here: `(x+7)>>4` is always 0 for |adj| ≤ 8.
- Observations above 16x are clamped to 16x.
- New threads with `mult == 0` are treated as 1.0.

## 5. SMP load balancing

- Active push (`TryPush`): when this core has surplus and at least two threads, find the lightest
  target by total weight, preferring the same SIMD feature mask. Note that `cpu_simd_mask()` is an
  instruction-set bitmap, not SMT topology — the kernel keeps no APIC-ID or core-sibling data. Locks
  are taken in `cpu.id` order to avoid ABBA, batches are `SCHED_STEAL_BATCH=8`, and if the target is
  in `hlt` an IPI wakeup goes out immediately after the push.
- Lazy steal (`StealThread`): scans once every 8 throttles, same mask first, then any core.
  `spin_trylock` caps at 100 attempts. After stealing, the thread is marked `THREAD_TRANSFER`, then
  the locks are swapped and it's enqueued.

## 6. Preemption and context switch

`Schedule::Switch()` (SCHED_VEC ISR) stops the LAPIC timer first, and EOI still happens when
`this_cpu == nullptr`. APs re-arm in the early window before returning. If `preempt_count > 1`, the
flags stay set and only the oneshot is rearranged. Voluntary `yield()` takes a separate
`yield_request_flags` path.

`CheckPreempt()` is called on syscall exit (normal, sentinel, and ENOSYS paths). Its self-IPI counter
(`sched_ctl` op 5) stays 0 in desktop/DOOM runs because `Switch` or the PIT tick normally consumes
`need_resched` first; it remains a fallback for syscall-context wakeups, not an unfixed defect.

## 7. New-thread accounting

New threads used to leave `last_run_time` uninitialized at every creation site, so the first
`delta` equalled uptime and launched vruntime upward. Creation sites now initialise it, with a
defensive `== 0` check at the accounting point. Every site assigns after `memset`, so behaviour is
deterministic.

## 8. What sched_bench actually found

The benchmark now runs end to end on the real kernel: QEMU, one dedicated thread on cpu 1, network
stack delayed so the machine stays quiet.

| Phase | Result |
|---|---|
| Step (RIP feedback convergence) | t90=4ms, no overshoot |
| Pollution resistance | failed at first: base=[41,2057], mult=[785,2211] |
| Short window | failed at first: windows=0, stalled=5 |
| Oscillation hysteresis | w=[64,64], toggles=0, hysteresis holds |

The two failures turned out not to be one bug but a chain of them, each one hiding the next:

- Short windows were never detected. First hypothesis: `dynamic_adjust_quantum` had moved the
  quantum away from the bench's static assumption. Measurement said `actual base_quantum = 5 ms`,
  which falsified it. The real cause: sampling ran on timer ticks, and the target's 1.4ms slices
  rarely contain a tick, so samples landed on the companion thread's slices. Adding thread-level
  `rip_short_windows`/`rip_stalled` counters and target self-sampling confirmed target-level
  shortwin=0, stalled=0.
- A second sampling problem sat underneath it. `CheckPreempt()`'s software trap `int SCHED_VEC`
  leaves frame RIP at the trap instruction's fixed address, so deadline-preemption samples always
  report progress 0. Only hardware LAPIC ticks carry the real RIP. Since deadline preemption ends
  most slices, stalled counts were inflated. Fix: sample at switch-out, where the outgoing thread's
  `ctx.rip` is the genuine final RIP, and deduplicate against ticks.
- A spawn failure imitated "the target never ran". An earlier `replace_all` only caught the
  standalone-line form of `Schedule::Exit(0)`; the inline calls in polluter and companion threads
  survived. Phase 2 killed the bench process, the exiting guard rejected phase 3's spawn, and every
  downstream measurement was reading a target that didn't exist. All phase threads now idle-spin
  instead of exiting, and `NewKernelThreadEx`/`NewThread` fail explicitly when the process is
  exiting.
- A UAF, symbolized rather than guessed. The exit-path page fault reported RIP at
  `atomic_test_and_set`, CR2=0xFFFF90000211D044 — a lock word inside a kmalloc object, freed while
  another thread still spun on it. Cause: phase threads exiting killed the bench process, and later
  phases spawned into the frame. Closing that also closed the earlier suspicion about
  `DrainProcZombieList` freeing FDMan and pagemap without global synchronisation.
- Pollution oscillation: fixed enough to pass. The denominator was first wrong (`exec_ms`
  spanned other threads' slices), then corrected to the thread's own slice length. Short slices
  truncated by deadline preemption still bias `obs_rate` low, so sampling moved to accumulator
  windows: RIP delta and duration accumulate over 4ms of the thread's own runtime, and per-slice
  noise averages out. After the fix the base phase passes with base=[1067,1309], max deviation
  under 25%; the mult phase [962,1463] still overshoots its [820,1230] bound and needs in-window
  instrumentation.
- The PIT clock froze under saturation. In the polluted phase, TCG CPU saturation stopped the
  PIT virtual clock, so `wait_done` timeouts never fired and phase 2 hung structurally. All phase
  timeouts moved to a TSC baseline (rdtsc × tsc_per_ms) and the bench finishes inside 600s.
  `sched_calibrate_tsc()` came out of the same work: PIT baseline, busy-wait with a millisecond-scale
  guard, because the early version hung at boot when the guard was large and the PIT wasn't running
  yet. It publishes `sched_tsc_per_ms` as a strong symbol.
- Timer wheels came alive. `Schedule::Sleep` plus the tv1/2/3 wheels used to be dead code.
  `PIT::Sleep` now calls into them once the scheduler is ready, while early boot keeps busy-waiting.
- Sleep now works on APs. The wheels used to be advanced only by `Schedule::Tick()` from the PIT IRQ,
  which runs on the BSP; a thread that slept on an AP never got a tick and stayed asleep forever
  (symptom: the desktop pointer froze while clicks still worked, because the cursor thread had been
  stolen to an AP). `Schedule::Switch()` now calls `TimerTickWheels()` on every SCHED_VEC, and any
  `Switch` re-arms a 1 ms LAPIC tick when `TimerPending()` reports a sleeper (idle already did this),
  so sleep wakeup latency is ~1 ms instead of "never" (or one full quantum at best).

Final state of the round: target sampled (mf=823/msl=1056), dispatch=47 with high-frequency EEVDF
selection, slice lengths min=1 max=9ms so preemption truncation is visible, and zero anomalies.

Two things stay on the list: the mult-phase overshoot above, and the exit/reclaim race between the
kill path's fd cleanup and `DrainProcZombieList`'s FDMan release. The latter only fires under dense
bench exits and never showed up in production soaks, so it's medium priority.

`sched_bench` used to have only the model path. The real-kernel hangs that blocked it — bootstrap init
calling `Yield` directly, early `PIT::Sleep`, and the init busy-wait starving a same-core thread —
are all located and bypassed: dedicated thread, init doesn't wait, and the wrapper starts the network
at the end.

## 9. Constants

| Constant | Value | Meaning |
|---|---|---|
| `SCHED_STEAL_BATCH` | 8 | push/steal batch size |
| `SCHED_STEAL_THROTTLE` | 8 | steal scan throttle |
| `ZOMBIE_RECLAIM_THRESHOLD/BATCH` | 8 / 16 | zombie thread reclamation trigger and batch |
| `RIPRATE_AGING_MS` | 50 | rate aging window |
| `RIPADJ_MIN/MAX` | -4 / +4 | direct correction range |
| `base_quantum` initial | 5 tick | about 5 ms |
