# 0045: JIT and undefined-behaviour fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Item-24 batch A14 covers six fork-scan commits addressing Dynarmic JIT floating-point
conversion flags, emitter exception diagnostics, x64 spin-lock MXCSR leakage,
GPU dirty memory collection shifts, and NSO program-argument buffer bounds:

1. **Unsigned negative `FPToFixed` rounding (`6387fc331d`)**: `Dynarmic::FP::FPToFixed`
   returned `0` with `FPExc::InvalidOp` for every nonzero negative input converted to an
   unsigned integer or fixed-point type. Arm's `FPToFixed` rounds the scaled value first and
   raises `InvalidOp` only when the rounded result is negative; a negative value in
   `(-1, 0) * 2^-fbits` that rounds to `0` produces `0` with `FPExc::Inexact`.
2. **Negative `FPToFixed` round-up overflow (`553622b664`)**: `FPToFixed`'s overflow check
   added the round-up increment to `value.mantissa` unconditionally. For negative inputs,
   rounding up adds `+1` in two's complement and reduces magnitude toward zero, so values
   such as `-2147483647.5` (32-bit) and `-32767.5` (16-bit) rounded toward zero or plus
   infinity falsely overflowed with `InvalidOp` instead of returning `-2147483647` /
   `-32767` with `Inexact`.
3. **Silent `std::terminate` on x64 block emission (`86ca531f85`)**: `A64EmitX64::Emit` is
   `noexcept`, so an `Xbyak::Error` (such as code-buffer overrun) or `std::exception` thrown
   during emission terminated the process without reporting the guest PC, location
   descriptor, or error code.
4. **Stray `FPSR.IXC` from lazy x64 `SpinLock` initialization (`043a83d7d2`)**: The first
   `Dynarmic::SpinLock::Lock` in a process lazily emits its x64 lock/unlock routines under
   `std::call_once` using an `Xbyak::CodeGenerator`. When the first call occurs inside a
   JIT exclusive-access host callback (`ReadAndMark` / `DoExclusiveOperation`), the guest's
   MXCSR is loaded and host floating-point work during initialization sets x86 `PE`, leaking
   a stray `FPSR.IXC` (`0x10`) into guest state.
5. **NSO program-argument buffer overflow (`81c7b958a2`)**: `AppLoader_NSO::LoadModule`
   copied `Settings::values.program_args` into a fixed `0x9000`-byte block after a
   `0x20`-byte `NSOArgumentHeader` without checking length, writing past `codeset.memory`
   for arguments longer than `0x8FE0` bytes and omitting the argument block from the 32-bit
   image-size overflow check.

One additional A14 row was already covered on `origin/main` before this batch:
- `34b2233ddb` (`QuincyForbes/Lichii`, `video_core: back micro-cuts from zortos293/Lichii
  and sleeping short polls on phones`): the only UB-fix hunk (`EDEN_NX2_COLLECT_SPLIT`,
  splitting `GPUDirtyMemoryManager::Collect` across 2 KiB transform pages to close the
  `u32` shift `>= 32` UB) is already present in `src/core/gpu_dirty_memory_manager.h:27-34,120-143`
  with regression tests in `src/tests/core/gpu_dirty_memory_manager.cpp:85-133` (ported in
  `bc5bf0fd9d` from `rikomusicx-lgtm/Ocarina2 19e0ca02a`, Lichii #1586). The remaining
  hunks are iOS `PollWait` and fork-only perf switches (`QUERY_CUTS`, `FENCE_CUTS`,
  `PROTECT_UNLOCKED`, `WORDS_POOL`, `RESUME_PUBLISH`, `USAGE_RESET_BOUNDED`).

## Decision

Port the five remaining rows as five scoped commits with zero emitted-code changes on
unaffected x64 JIT paths:

### 1. Unsigned negative `FPToFixed` rounding (`6387fc331d`)
- In `src/dynarmic/src/dynarmic/common/fp/op/FPToFixed.cpp`, compute `exponent` before the
  unsigned-negative early return and return `InvalidOp` immediately only when
  `sign && unsigned_ && exponent >= 0` (values `<= -2^62` after scaling that cannot round
  to zero and would overflow shifting).
- After scaling and rounding, if `sign && unsigned_`, process
  `int_result == 0 ? FPExc::Inexact : FPExc::InvalidOp` and return `0`.
- Wire `dynarmic::dynarmic` into `src/tests/CMakeLists.txt` and add unit and A64 JIT tests
  in `src/tests/core/jit_fp_to_fixed.cpp` (`[jit][fp_to_fixed]`).

### 2. Negative `FPToFixed` round-up overflow (`553622b664`)
- In `src/dynarmic/src/dynarmic/common/fp/op/FPToFixed.cpp`, gate the overflow-check
  mantissa round-up increment on `round_up && !sign`.
- Extend `src/tests/core/jit_fp_to_fixed.cpp` with `-2147483647.5` (32-bit), `-32767.5`
  (16-bit), and negative/positive overflow boundary checks.

### 3. x64 emitter exception diagnostics (`86ca531f85`)
- Split `A64EmitX64::Emit` into `A64EmitX64::Emit` (keeping `noexcept`) and
  `A64EmitX64::EmitBlock` in `src/dynarmic/src/dynarmic/backend/x64/a64_emit_x64.{h,cpp}`.
- Catch `const Xbyak::Error&` and `const std::exception&` in `Emit` and report guest PC,
  location descriptor, and error code/message via `UNREACHABLE_MSG`.
- Omit the fork's indirect-branch-cache hunks because Orchid does not implement that
  indirect-branch cache (`FastDispatchHint` emits only a jump to
  `terminal_handler_fast_dispatch_hint` in `a64_emit_x64.cpp:682`).
- Covered by `src/tests/core/jit_emit_exception.cpp` (`[jit][emit_exception]`), which
  executes a normal block and forks a child with a tight code cache to trigger an
  `Xbyak::Error` inside `Emit` after prelude completion.

### 4. Pre-initializing x64 `SpinLock` on host MXCSR (`043a83d7d2`)
- In `src/dynarmic/src/dynarmic/backend/x64/exclusive_monitor.cpp`, call `lock.Lock();
  lock.Unlock();` in `ExclusiveMonitor::ExclusiveMonitor` so `SpinLockImpl::GlobalInitialize`
  runs while the host MXCSR is active.
- Covered by `src/tests/core/jit_exclusive_fpsr.cpp` (`[jit][exclusive_fpsr]`) and a
  dedicated CTest entry `jit_exclusive_fpsr` in `src/tests/CMakeLists.txt` so the test
  runs in a fresh process where `SpinLock`'s `std::call_once` has not fired yet.

### 5. Console-matched NSO argument block sizing (`81c7b958a2`)
- Replace `NSO_ARGUMENT_DATA_ALLOCATION_SIZE` (`0x9000`) with `NSO_ARGUMENT_BUFFER_SIZE`
  (`0x8000`) in `src/core/loader/nso.h`.
- In `src/core/loader/nso.cpp`, reject `program_args` of `NSO_ARGUMENT_BUFFER_SIZE` or
  more when `should_pass_arguments` is true, compute `argument_block_size =
  AlignUp(2 * sizeof(u32) + 2 * arg_data.size() + NSO_ARGUMENT_BUFFER_SIZE, YUZU_PAGESIZE)`
  (matching Atmosphere's `ldr`, yielding `0x9000` for short arguments and `0x19000` for
  `0x7FFF`-byte arguments), include `argument_block_size` in the 32-bit image-size check,
  and store it in `NSOArgumentHeader::allocated_size`.
- Covered by boundary tests in `src/tests/core/nso.cpp` (`[core][loader][nso]`).

## Consequences

- Dynarmic `FPToFixed` fallback conversions match Arm rounding-before-range and negative
  round-up overflow semantics without altering x64 inline SSE codegen.
- Unexpected x64 emitter failures log the offending guest PC, location descriptor, and
  Xbyak error before aborting instead of exiting silently via `std::terminate`.
- Exclusive monitor initialization no longer pollutes guest `FPSR.IXC` on the first
  exclusive memory access.
- NSO loading cannot overflow `codeset.memory` when large `program_args` are configured
  and matches console argument-block sizing and limits.
