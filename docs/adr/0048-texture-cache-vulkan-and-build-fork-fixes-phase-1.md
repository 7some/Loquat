# 0048: Texture cache, Vulkan and build fixes from the fork scan, phase 1

Date: 2026-12-07
Status: Accepted

## Context

Item 24 phase 1 worked the first two batches of port candidates from fork-scan issue #141 and the
first triage of #149/#175. Three ports landed; the rest were checked against `main` and turned
down with a reason in `.github/fork-scan-skip`.

1. **3D surface copies (`e911b4b29`)**: a 2D-engine copy between two block-linear 3D surfaces names
   one depth slice by its address inside the volume. `Fermi2D::Blit` asserted "Source depth is not
   one" and the copy went through the 2D image path (Orbitals logs it 126 times per run).
   `TextureCache::CopyVolumeSlice` finds the cached 3D images, maps the address to a slice with
   `slice_offsets` and copies that slice; with no cached volume, a partial rectangle, a flat source or
   mixed formats it returns false and the generic path runs as before. The `depth != 1`
   UNIMPLEMENTED check is removed; layer, operation and clip checks stay. Measured on Orbitals
   (`orbitals-gameplay-v5`, 1x, private display, ~280 s into the opening): 126 assertions
   without the port, 0 with it, cutscene rendered correctly.
2. **Evicted pipeline pointers (`c3db0ff33`, #1143)**: `EvictUnusedPipelines` drops a graphics
   pipeline idle for 9000 frames. Translating it again classifies each constant buffer slot by what
   it holds now (`IsCbufStorageBufferPointer`), so a slot that is null or unmapped around an area
   load stops being a storage buffer pointer and reads zeros for the rest of the session. The
   cache keeps the pointer slots per pipeline key (`EvictedPointerSlots`, 8192 entries, taken once)
   and seeds the next translation's environments with them. Orchid has three build paths
   (synchronous, reused shaders, queued translation); all seed from the same kept slots and the keys
   are recorded where the pipeline object is made.
3. **ZBIC decoder and PGO (`c49d3546c`)**: the decoder runs once per module, so clang's
   `-fprofile-generate` and `-fprofile-use` get `-fno-profile-generate` and `-fno-profile-instr-use`
   for that file; an instrumented decoder reported "Data corruption detected" on a real NSO.

## Turned down, with the reason

- Duskbloods network test items (`31db32ea3`, `e2caaf396`, `b60e5b908`): no Duskbloods gating in
  Orchid, title not in scope.
- `8425b7be3` (MKW compute bindings): batch 3's `native_limit` already lifts the 8 MiB cap.
- `39abf8feb`, `9d90f25bf` (sub 102 alias unmap): Orchid retains a destroyed memory's backing until
  its last alias retires on purpose; `nx2_sparse_mappings.cpp` asserts it, and the port breaks it.
- `4bf6ce215` (log flush in a signal handler): not async-signal-safe, can turn a crash into a hang.
- The remaining reasons (Windows-only, covered, tuned to Ocarina of Time) are in the skip file.

## Phase 1b: perf candidates measured against a Wonder profile

A 25 s uncapped CPU profile of Wonder (3890 samples, private harness display) gives the share of
the code each candidate touches. Candidates whose whole target is under 1 % of the samples are
turned down.

- Ported: `05ca85f28` (one cache line per processor in the exclusive monitor). The hidden test
  `[.jit_exclusive_reservation_benchmark]` measures LDADDAL through the fastmem path: four threads
  on a word each go from 72-83 ns to 7-8 ns per iteration, four threads on one word from 431-547
  to 275-290 ns. The mutation runner skips `src/dynarmic`; seven manual mutants of the monitor (inverted
  check, value written through slot 0, value read through slot 0, no-op `Clear`, no-op
  `ClearProcessor`, `CheckAndClear` keeping other reservations, the x64 friend header ignoring the
  index) all fail the test.
- Ported: `7fcfb6412` (barrier and dispatch in one scheduler command). Wonder is at the 60 fps cap
  with and without it (16.665 ms mean frame work, median difference 0.006 %), so the change is
  neutral there; Yoshi renders the same scene with the same log error groups.
- Turned down with numbers: `0d1e04dfb` (`GpuToCpuAddress` 0.9 %), `4d7412ac7` (`CopyBuffer` under
  0.2 %, its barrier part is already in Orchid), `9f9e10d9e` and `b3cb3e83a` (`__sched_yield` 0.15 %,
  both aimed at Mario Kart World), `d3062aa77` (uniform refresh path 0.4 %), `746227394` (Android
  boot time, up to 8 GiB of kept spill files). `550200027` and `d987c275f` remove NVIDIA driver
  compile stalls and cannot be measured on the RADV test host.
- Turned down as policy: Delio Azeredo's Linux Qt series. The window commits change what Orchid
  does at boot (no forced 1280x720 resize, fullscreen not restored), the Any-device commit adds a
  input factory of 348 lines without a reproduced Orchid report, and the scroll commits make settings pages
  scrollable, which Orchid's configuration dialog already is.
