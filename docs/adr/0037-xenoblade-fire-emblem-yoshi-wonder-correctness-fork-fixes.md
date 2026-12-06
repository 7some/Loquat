# 0037. Xenoblade, Fire Emblem, Yoshi and Wonder correctness fixes from the fork scan

Status: accepted, 2026-12-04. Fork-scan item 24, batch A6.

## Context

Batch A6 of item 24 collects fork fixes for Xenoblade Chronicles 2 (Switch 2 Edition), Fire
Emblem: Fortune's Weave, Yoshi and the Mysterious Book and Super Mario Bros. Wonder: Ampere
instructions the lowering refused, a shader capture that ended too early or too late, a buffer
cache that joined huge buffers over one shared page, and a feedback-loop check that kept a stale
answer. The ports below adapt them to Orchid. Rows main already covers are in
`.github/fork-scan-skip` with the covering line; deferred rows are in the item 24 report, not in
that file.

## Decision

### Shader lowering

- **Geometry exit liveness models FMUL, FADD, FFMA and FSETP** (`geometry_exit.h`). Fire Emblem's
  geometry programs put them between the exit setup and the body. Test encodings from the source
  commit:
  - `FMUL R3, R29, c[0x3][0x4]` writes R3; with R3 as a source it reads it.
  - `FFMA R3, R7, R8, R3` reads its third source.
  - `FSETP P0, PT, R7, R8, PT` writes P0; with P0 as the combining predicate it reads it.

  zortos293/Eglantine `b268902f42` (Zortos).
- **SHF.L.U32.HI over a zero low word** takes register, uniform and constant-buffer shift amounts,
  clamped or wrapping (`.W`): the upper word of `(high:0) << count` is `high << count`. Main lowered
  only the constant-buffer `.W` form. The uniform form (`0xc19`) reserves the uniform bank like
  every other uniform reader, so a guest write to R222 cannot overwrite UR6.
  Djihads80/Eglantine `93b4f9a351` (Rhys Denno).
- **HFMA2.RELU sends a NaN lane to zero.** The hardware RELU is a maximum against zero; main
  selected `0x7fff`. Xenoblade Chronicles 2's upscaler network leaves 16 rows of tensor padding
  unwritten, and one NaN there reached the bottom right of every frame as block noise. The Vulkan
  pipeline-cache version moves to `0x4e4f000a` because lowered code is serialized.
  joebenberry-afk/Eglantine `0daff6322d`.
- **Strongly ordered SULD.P/SUST.P** (orders 5, 7, 10) are wrapped in `MEMBAR.GL`; SULD.P accepts
  orders 0, 4, 5, 7, 10 (Xenoblade's `.STRONG.SYS` pixel-shader loads), SUST.P keeps main's 0-7 and
  adds 10. The load's destination span and the implicit coordinate span (Ra up to Ra+3 by
  dimension) of both, and the store's data span, stay below the register mirror (R216 with
  uniform registers, else R246). MasonAlexandre/Lichii `a7506fb74b` (loads) and `a949234aef`
  (stores) (Mason), via zortos293/Eglantine `f71c5ddb73` and `6628d0cc52`, which had already
  dropped the fork's A/B switch.
- **TLD.SCR.LZ.MS with a uniform-register handle** (`0xf66`, bit 78 = multisample): x, y in Ra and
  Ra+1, the sample index alone in Rb, which Maxwell `TLD.B.MS` takes after the handle. Encoding
  from Shine Post: Be Your Idol! (#2647), pixel shader `0x1161204a00` at `0x120`:
  `TLD.SCR.LZ.MS R7, R2, R7, UR4, 2D, 0x1`. A 2D-array multisample fetch stays rejected.
  zortos293/Eglantine `455c2b85ad` (Zortos).
- **One rule for implicit register spans.** `RegisterOperands` (`register_pressure.h`) lists per
  opcode each register field and how many consecutive registers the lowering reads or writes from
  it; register shadowing and the lowering share it. Before any opcode is lowered, a span that
  starts below the reserved registers (R216 with the uniform bank, else R246) and ends inside them
  is rejected, so a follow-on channel, coordinate or data register cannot touch a uniform mirror or
  the lowering scratch. Opcodes outside the table keep their own checks (SULD.P above). Review R1
  found the SULD/SUST coordinate and SUST data spans and the TLD.MS Ra+1; review R2 found the
  `0xf66` destination channels on both output paths (R215 with two channels wrote channel 1 into
  UR0, likewise R213 with four channels and a second destination at R215). The per-opcode checks
  for SUST.P and `0xf66` went into the table. With `0xf66` in it, a destination or Ra at or above
  R216 is shadowed like the other texture fetches instead of rejected. Deviation from main: main
  checks spans only when an instruction is shadowed; the real-dump fixtures (Shine Post's
  `0xf66`, Kirby's uniform-handle TEX, the Xenoblade surface accesses) still lower.
  Review R3 found TMML (`0xb69`) outside the table, pre-existing on main since 1517ba02d3: Rd
  R214 with four channels, or a second destination at R215, wrote into the UR0 mirror (R243
  without the bank into the scratch at R246), and Ra+1, read when Rb is RZ, was unbounded too.
  The systematic sweep over the texture opcodes outside the table found the same gap in TXQ.B
  (`0x370`), whose lowering reads the handle Ra and Ra+1 as LOD. TMML (Rd span, second
  destination, Ra or Ra/Ra+1, Rb) and TXQ/TXQ.B (Rd span, second destination, Ra or Ra/Ra+1) are
  now in the table, so these fields are shadowed or rejected like the other fetches. The pre-check
  that decides whether bits 32-39 name a register for non-register forms is derived from the
  table (plus TEX `0xb60`, which the table does not list) instead of a second hand-kept list,
  which had missed TMML's Rb. TEX keeps its entry because its array depth comparison path bounds
  the reference register Rb only below R248, so without the pre-check Rb R246 would read the
  lowering scratch. Checked and left out of the table because their own checks bound
  every span: TEX `0x361`/`0xb60` (even-aligned pairs, `limit` checks), TLD4.B `0x364`, SULD
  `0xb97`, `0x998`/`0x99c`; the non-texture opcodes outside it (`0x311`, `0x312`, `0x3a1`,
  `0xf8c`, `0x23a`, `0xfae`, `0x2a5`, `0xab9`) read aligned pairs, single registers or uniform
  registers only.
  Review R4 decided the fallback `lower_to_maxwell_upstream.h` (taken when this lowering rejects a
  non-geometry, non-tessellation program) follows the same rule. Before, it had its own bit-32
  list (`0xb60`, `0xb66`) and no span check: with the uniform bank, TMML Rd R213 with four
  channels, its second destination or Ra+1 at R215, TMML.B (`0x36a`) Ra+1/Ra+2, TMML.U (`0xf69`)
  Rd/Ra+1/second destination, and TXQ's second destination R215 reached the mirrors; Rb R216 of
  TMML/TMML.U and TMML.B's handle Rb R216 were read unchecked. Its own TMML bounds use R246
  even with the bank. Both lowerings now call `NamesRegisterAtBit32` and `SpanCrossesReserved`
  (`register_pressure.h`) on the same table, the fallback against its own reserved base (R216 minus
  the UR28+ mirrors, else R246; R2UR UR28 moves it to R214). The TMML entry counts coordinates per
  dimension as the fallback lowers them (1D 1, 2D 2, 3D and cube 3; split Ra/Rb when Rb is not RZ)
  and covers `0xf69` (handle in a uniform register) and `0x36a` (all coordinates in Ra, handle in
  Rb). The fallback only rejects (no shadowing), so a register at or above its base stays rejected
  there while this lowering shadows it; below the base both agree (parity test). TMML keeps a
  single-register bit-32 operand (`coordinates - in_a <= 1` for 1D-3D/cube, avoiding a zero-count
  span), and TXQ's `min(channels, 2)` already counts 1 register for a single-channel query (pinned
  at `boundary - 1`).
  Follow-up (Item 224) closed three review notes on R4:
  (1) `RegisterOperands` now uses a shared `TmmlCoordinateCount` (`{1, 2, 3, 3}` for 1D/2D/3D/cube,
  `0` for dimensions `>= 4`) and returns `std::nullopt` for unsupported TMML dimensions `>= 4`
  instead of clamping to 3 coordinates (which over-counted dimension 4/6 and under-counted 7 in
  `RegisterOperands`/`PrepareRegisterPressure` and reported a span error before the mode check,
  though both lowerings already rejected every dimension `>= 4`);
  (2) TMML's inner register bounds in `lower_to_maxwell_upstream.h` and `lower_to_maxwell.h` no
  longer hardcode `246` — guest register and span bounds come from the shared table against
  `reserved` via `TmmlCoordinateCount`/`TmmlSourceACount`, leaving only explicit RZ (`255`) and
  uniform-handle (`~0U` / `255`) rejections inside the opcode cases;
  (3) the parity test covers every fixture including fallback-only forms (`TMML.B`, `TMML.U`,
  `TMML` 1D/3D/cube, and `UR28+` boundary `214`), checking cross-lowering span-error parity,
  two-stage primary-then-fallback dispatch, and equivalent fallback request forms (opener order,
  alternate uniform openers, instruction shift, and UR28/UR29 retries).
- **Shared compare-and-swap** (Ampere `0x38d`, `ATOMS.CAS`, `ATOMS.CAST.SPIN`) for Fire Emblem's
  local-exposure grid builder, which was rejected every frame and left the grid NaN (black
  environment). New IR `SharedAtomicCompareExchange32` (SPIR-V `OpAtomicCompareExchange`, GLSL
  `atomicCompSwap`, GLASM throws). `.CAS` returns the old word; `.CAST.SPIN` returns whether it
  stored (`R1 = (R252 == R250)` after moving compare and new value to R250/R251). The 64-bit form
  stays rejected. `.CAST.SPIN` with destination RZ stops after the CAS: the compare would only
  rewrite scratch R252 and discard into RZ, so it is skipped. Maxwell `ATOMS.CAS` with compare
  register R254 takes RZ as the new value (the pair would be R254/R255), since `IR::Reg` arithmetic
  throws when it reaches RZ. The fork's encoding-field tests are replaced by one that runs the lowered words
  through the Maxwell translator and an IR evaluator. zortos293/Eglantine `895da3e238` (Zortos).
- **An address offset outside s32 keeps the access global** (`TrackLowAddress`): an `IAdd64`
  immediate of 2 GiB or more was cut and the access rebased on the wrong offset. Reduction: main
  has no packed-holder table pointer search, so the fork's second site does not apply.
  cridus/Lichii-for-duskbloods-cridus `4d6b865f2a` (Kurebayashi).

### Native program capture (Xenoblade cutscenes)

`ProgramCapture` no longer lets a `BRA.DIV` that only branches diverged threads (opcode `0x947`,
word 1 bits 0-1 = 2) extend the forward target, and the main-program `EXIT` must also carry the
true second predicate (bits 87-90 = 7), the same rules the lowering applies. The closing
self-branch follows them too (no `.DIV`, both predicates true) for the jump-table end and for
`FallbackEnd`, and the geometry-handler `EXIT` ends a capture only after its setup was
recognized. Before, capture and
lowering disagreed on the end and the shader was rejected, dropping cutscene draws.
logicdelos/Eglantine `67cf19a1c2`, partial. Reductions:

- The fork's end at the closing self-branch after an unconditional EXIT is not ported: main
  already takes that self-branch, but only as `FallbackEnd` when the capture runs into an invalid
  branch; ending every capture there broke Donkey Kong Bananza's level loading.
- Re-evaluating rejected programs is already in main: `ShaderCache::RecheckRejection`
  (`shader_cache.cpp:300`) compares the rejected bytes again every 250 ms. The fork's page watch
  is not ported.
- The farthest-target rejection message is diagnostics only.

### Texture cache

- **Cube-array TIC with a load/store hint builds its image** (`image_info.cpp`): Switch 2
  cube-array headers asking for Maxwell GOBs set `load_store_hint`; the `UNIMPLEMENTED_IF` there
  asserted (Fire Emblem boot). joebenberry-afk/Eglantine `247a8eaa73`, partial. Its macro change
  is not ported on purpose: the fork collects consecutive macro methods as arguments of the first
  macro, while main ends the call at the next even macro register and starts the second macro
  there (`StartsAnotherMacro`, `maxwell_3d.cpp:41-44`, used in `ProcessMacro` at `226-232`),
  which Kirby Air Riders needs (ADR 0025, `b291757872`); the macro test sends 11/12/21/22 and sees
  11 and 21 reach two macros. Its unimplemented-service counters (`LogUnimplementedCommandCounts`)
  and `EDEN_NX2_PERF_VERIFY` checks (`IsRegionUploadPending`, hot pages) are diagnostics main does
  not have.
- **The feedback-loop cache keys on the bound views** (`CheckFeedbackLoop`): main reused its last
  answer while render targets and descriptor tables were unchanged, but the same tables can bind
  different views (a draw that samples the depth target right after one that did not), so the
  barrier was skipped. The key is now an FNV-1a hash of the view ids; `texture_bindings_serial` is
  removed. `slot_vector` hands a freed view id to the next view, so `RemoveImageViewReferences`
  drops the cached answer whenever views are deleted. QuincyForbes/Lichii `5e77fe37f6` (Quincy
  Forbes), partial. Not ported: the Vulkan render-area push constant and applet capture
  (deferred); the stream-UBO write serial and hot-page check (main's `BindSmallUniformReusing`
  takes no write serial and has no hot pages); the skipped-upload re-marking and the inline-upload
  staging guard (main's `MappedUploadMemory` has no early exit for unmapped staging, and its
  upload staging comes from host-mapped `MemoryUsage::Upload` buffers); the
  puller's `CurrentReleaseWord` acquire check (main has no native syncpoint shim); the binding
  and render-target memos (absent in main). The alias-tick change does not apply: the fork stops
  skipped active-render-target aliases from advancing the tick, and main's `SynchronizeAliases`
  skips no alias.

### Buffer cache (Yoshi and the Mysterious Book compute pages)

- **A large buffer sharing at most one page with the new range is cut, not joined**
  (`ResolveOverlaps`, `CreateBuffer`). An overlap of 128 MiB or more created in an earlier frame
  whose shared span is at most one `CACHING_PAGESIZE` goes into `OverlapResult::cut`;
  `CreateBuffer` downloads its written memory and deletes it before inserting the new buffer.
  Joining it chained buffers into ever larger ones. Buffers created this frame
  (`frame_created_buffers`, cleared in `TickFrame`) are always joined, so one frame cannot cut and
  recreate the same range in a loop. myshadowww/Lichii `3bf4580248` (JohnsGoated; origin
  zortos293/Lichii#1534).
- **Indirect compute arguments are resolved inside the binding retry**
  (`UpdateComputeBuffers(indirect_address)`). The 12-byte argument range is found before the
  storage bindings are final, so a later `ObtainIndirectBuffer` cannot cut or delete a buffer a
  descriptor already points at. myshadowww/Lichii `5140c8f25d` (myshadowww).

## Consequences

Each port has a test that goes red without it through the production route (lowering plus Maxwell
translator, `ProgramCapture`, `ImageInfo`, `TextureCache`, `BufferCache` with a fixture runtime).
The HFMA2 change invalidates the Vulkan pipeline cache once.
