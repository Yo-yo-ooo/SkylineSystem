<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->

# PMU: instructions-retired as a scheduler progress signal

Source: `kernel/src/arch/x86_64/pmu/pmu.cpp`, `kernel/include/arch/x86_64/pmu/pmu.h`.

## Why

The scheduler's original progress signal was RIP movement between ticks. RIP delta measures
*code-position movement*, not work: a tight compute loop and a spin loop both look like "stuck RIP".
The PMU layer provides a better signal — retired instructions — without turning the kernel into a perf
subsystem.

## Detection

`CPUID.0AH` is decoded by `pmu_decode_cpuid()` (a pure inline in the header, so the host test can
check it without linking the kernel):

| Field | Bits | Meaning |
|---|---|---|
| `version` | EAX[7:0] | 0 = no architectural PMU |
| `num_gp` / `gp_width` | EAX[15:8] / [23:16] | general-purpose counters |
| `num_fixed` / `fixed_width` | EBX[4:0] / [12:5] | fixed-function counters |
| `fixed_instr` | EDX[0] | fixed counter 0 = instructions retired |

The PMU is only enabled when the CPU passes three gates: `CPUID.0` vendor is `GenuineIntel` and the
maximum basic leaf is at least `0x0A`; the decoded `CPUID.0AH` fields are architecturally plausible
(`version` 1..6, `num_fixed` 1..4, `fixed_width == 48`, instructions-retired supported); and the
post-programming self-test delta is non-zero. AMD and unknown vendors deliberately skip the leaf and
never touch the MSRs (AMD's architectural PMU is not the Intel 0x0A model).

## Programming

Per logical CPU (MSRs are per-CPU, so APs are initialised lazily on first use):

```text
IA32_PERF_GLOBAL_OVF_CTRL (0x390) <- (1<<num_fixed)-1   clear fixed-counter overflow
IA32_FIXED_CTR_CTRL       (0x38D) <- 0x3        counter 0: OS + User
IA32_PERF_GLOBAL_CTRL     (0x38F) |= 1 << 32    enable fixed counter 0
IA32_FIXED_CTR0           (0x309) <- 0          reset
```

`PmuInstructions()` returns the counter, masked with the reported fixed-counter width
(`pmu_delta_w()`; the enable gate currently requires 48, so this equals `pmu_delta()` but keeps the
scheduler honest if a future CPU reports another width). The scheduler snapshots it at dispatch and
diffs it at switch-out; a thread cannot migrate inside a slice, so both reads come from the same
per-CPU counter.
The dispatch snapshot is taken when the **resolved** feedback mode is PMU (so AUTO-on-real-hardware
works, not just an explicit mode 2); a thread whose snapshot is still 0 only arms it on the first
sample instead of charging the whole historical counter value as progress.

## Self-test and fallback

`PmuInitBsp()` runs a known loop after programming and requires a non-zero counter delta. If the CPUID
leaf advertises support but the counter does not advance, the PMU is disabled — a zero delta must never
be fed to the feedback as "no progress". Every read then returns 0. An explicit mode-2 request resolves
to mode 1 (RIP); AUTO resolves to mode 0 (off) whenever the PMU is unavailable, so a machine without a
usable PMU does not run RIP by default.

## Non-hardware validation with patched QEMU 8.2.2 TCG

Stock QEMU 10.1 TCG was probed with `qemu64`, `max,pmu=on`, and
`Skylake-Client,pmu=on`; all returned zero for every `CPUID.0AH` register. WSL2 KVM also
returned zero because this host's Hyper-V layer does not expose a hardware PMU. A small
opt-in TCG implementation is therefore provided for functional testing:

- `tests/pmu/qemu-8.2.2-tcg-pmu.patch` — CPUID, fixed-counter MSRs, and per-vCPU accounting.
- `tests/pmu/qemu-pmu-probe.asm` — 512-byte real-mode probe; programs `IA32_FIXED_CTR0`
  and prints raw results through QEMU debugcon.
- The patch advertises PMU version 2, zero general-purpose counters, and one 48-bit fixed
  instructions-retired counter. It does not claim cycles, PMI/PEBS, or other events.
- With `pmu=on`, TB chaining is disabled and each completed TB contributes `tb->icount` to
  its vCPU's counter. This is a TB-level functional model, not a cycle-accurate retirement
  model; exception/MSR-enable boundaries can differ from hardware. Normal runs and
  `pmu=off` are unchanged.

To reproduce in WSL/Linux, start at the SkylineSystem project root:

```sh
sudo apt-get install -y build-essential meson ninja-build pkg-config \
  libglib2.0-dev libpixman-1-dev zlib1g-dev curl nasm qemu-system-x86
export PROJECT="$PWD"
export WORK=/tmp/skyline-qemu-pmu
mkdir -p "$WORK"
cd "$WORK"
curl -L -o qemu-8.2.2.tar.xz https://download.qemu.org/qemu-8.2.2.tar.xz
tar -xf qemu-8.2.2.tar.xz
patch -d qemu-8.2.2 -p1 < "$PROJECT/tests/pmu/qemu-8.2.2-tcg-pmu.patch"
mkdir qemu-build
cd qemu-build
../qemu-8.2.2/configure --target-list=x86_64-softmmu \
  --disable-werror --disable-docs --disable-guest-agent --disable-gtk \
  --disable-sdl --disable-vnc --disable-spice --disable-opengl --disable-slirp
ninja -j6 qemu-system-x86_64
```

Probe the emulated MSR contract without booting SkylineSystem:

```sh
nasm -f bin "$PROJECT/tests/pmu/qemu-pmu-probe.asm" -o "$WORK/pmu_probe.bin"
timeout 5s "$WORK/qemu-build/qemu-system-x86_64" \
  -L /usr/share/qemu -machine pc,accel=tcg -cpu Skylake-Client,pmu=on \
  -drive format=raw,file="$WORK/pmu_probe.bin",if=floppy -boot a \
  -display none -monitor none -serial none -debugcon stdio -no-reboot -no-shutdown
```

The successful run reports `A=00000002 ... D=00000601`, then a non-zero `CTR` and
`COUNTING`. The observed 20000-iteration probe returned `0xEA65` (60005). With `pmu=off`,
the same binary reports all-zero leaf 0x0A and `NO_PMU`.

Boot the complete OS with a snapshot-only disk (no persistent disk writes):

```sh
timeout 120s "$WORK/qemu-build/qemu-system-x86_64" \
  -L /usr/share/qemu -machine q35,accel=tcg -cpu Skylake-Client,pmu=on \
  -m 2G -smp 4 -cdrom "$PROJECT/SkylineSystem-x86_64.iso" \
  -drive file="$PROJECT/disk.img",format=raw,if=ide,snapshot=on -boot d \
  -display none -monitor none -serial stdio -no-reboot -no-shutdown
```

Validated output from the 4-vCPU boot:

```text
[pmu] instructions-retired enabled: ver=2 gp=0/0b fixed=1/48b self-test delta=72032
[sched] progress feedback: mode=2 (raw=3, pmu=available)
[hw] sched_ctl: before=2 set_auto=2 after=2 raw=3 pmu=0x3010201
[hw] pmu_selftest=72032 ready=0x1
```

The `ready` bitmap is lazy: `0x1` means only the BSP needed the counter during this run, not
that AP support failed. Real hardware is still required for timing, interrupt, migration,
and exact-retirement validation.

## Limits

- Interrupt and kernel instructions executed during a slice are charged to the running thread. This is
  the same bias the RIP signal had; it is not corrected.
- The counter wraps at 2^48. `pmu_delta()` masks to 48 bits before the sanity check, so a genuine
  wrap yields the correct small delta; a reset/migration jump (now < prev and far outside any
  plausible slice) is rejected by `pmu_delta_sane()` and the sample is dropped instead of being fed
  to the feedback as a huge progress value.
- `sched_ctl` op 3 carries `bit25 = advertised` (CPUID gate passed) and `bit26 = self_test_failed`
  (CPUID claimed support but the counter did not advance). On real hardware this is what separates
  "no PMU in CPUID" from "advertised but not counting" without grepping the kernel log; stock
  QEMU/TCG is the former (`pmu=0x0`), while the patched test model reports non-zero information.
- Runtime validation: `sched_ctl` op 26 reruns `PmuSelfTest()` and returns the delta (0 =
  unavailable/not counting, trusted only); op 27 returns the per-CPU lazy-init bitmap. `hw` logs
  `[hw] pmu_selftest=<delta> ready=0x<bitmap>`; stock QEMU returns zero, the patched test model
  returns a positive delta, and real hardware must also return a positive delta. The bitmap contains
  only CPUs that have exercised the lazy-init path, not necessarily every online CPU.
- Invalid/absent MSRs are handled by an exception-table shim: `PmuMsrReadSafe()` / `PmuMsrWriteSafe()`
  put global labels around the `rdmsr`/`wrmsr`; the `#GP` handler recognizes those RIPs, sets a fault
  flag and resumes after the instruction instead of `hcf`. `sched_ctl` op 3 bit27 reports a captured
  MSR fault, and op 24 is a trusted self-test that deliberately accesses an invalid MSR and returns
  bit0/bit1 if read/write faults were caught (`hw` logs `[hw] msr_safe: failmask=...`). Note that
  QEMU/TCG normally **ignores** unimplemented MSR accesses instead of faulting, so `failmask=0` there
  is expected; the fixup is only exercised on hardware or a VMM that raises `#GP`. A synthetic-`int`
  test was tried to validate the handler in QEMU and destabilized the boot (#GP with a corrupted
  frame), so it was removed — do not reintroduce it without a proper exception stub.
- CPUID is gated, not blindly trusted: vendor/max-leaf, field sanity (`pmu_info_sane()`) and the
  self-test must pass before any MSR is written. A hypervisor that advertises the leaf but does not
  implement the MSRs would otherwise fault on the first `wrmsr`; stock QEMU/TCG reports version 0
  and is safe. A full `0xFF` CPUID decode is rejected by the sanity gate even when individual raw
  fields decode to non-zero values (the decoder reports claimed fields; sanity is the enable policy).
- Stock QEMU/TCG (including `-cpu max,pmu=on`) does not expose `CPUID.0AH`. Functional counting is
  covered by the patched model above; CPUID decoding is covered by `tests/pmu/main.cpp` and CI. On
  the stock unavailable path AUTO resolves to off (mode 0); the log's "falls back to RIP" wording
  covers only an explicit mode-2 request, which resolves to mode 1.

## Scheduler integration

`sched_feedback_mode` selects the signal: `0` off (pure EEVDF), `1` RIP, `2` PMU (an explicit mode-2
request resolves to RIP if the PMU is unavailable), `3` AUTO (the default: PMU when available,
otherwise off). The PMU is read only when the resolved mode is 2. See [scheduler.md](./scheduler.md)
§2b.
