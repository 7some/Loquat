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

## Deferred, not decided

Perf candidates with no in-scope measurement yet: `4d7412ac7`, `7fcfb6412`, `550200027`,
`d987c275f`, `0d1e04dfb`, `d3062aa77`, `05ca85f28`, `9f9e10d9e`, `746227394`; and the Linux Qt
window/Any-device series by Delio Azeredo.
