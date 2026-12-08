# 0049: Xenoblade Chronicles 2 cloud flicker on AMD, rebuilt position varyings

Date: 2026-12-08
Status: Accepted

## Context

Fork scan of MorpheusCode117/Lichii (commit `1cc42a3f9`, author eyeshield117), item 265. The
fork has three commits; two were already in `main` or turned down in `.github/fork-scan-skip`. Its
`PositionVaryingPass` (adapted there from Eden PR 4575) was the one Xenoblade piece still missing.

Some games pass the clip-space position through a generic varying and divide it by `w` in the
fragment shader to get the screen position. AMD interpolates the varyings of clipped primitives
with less precision than the rasterized position, so the result is off by up to 1.5 pixels. In
Xenoblade Chronicles 2 this shows as flicker in the clouds.

## Decision

`PositionVaryingPass(vertex, fragment)` runs on the vertex B and fragment programs of a pipeline.
When the vertex shader stores the same value (or the same value plus a draw-uniform offset) in x,
y and w of a smooth generic varying and of the position, the fragment shader rebuilds those
components from `gl_FragCoord`, `1 / w` and the host viewport 0 instead of reading the varying.
A uniform offset travels in a free flat varying. The pass fails closed: unknown opcodes, indexed
attributes, viewport index/mask stores, render-area users and several stores to one attribute
leave the shaders untouched.

- The host viewport (x, y, width, height) is a new push constant member of the rescaling block
  (`HostViewport` IR opcode, `Info::uses_host_viewport`, `GetHostViewport0` in the rasterizer). It
  follows the rescaled viewport, so resolution scaling stays correct.
- Gate: Xenoblade Chronicles 2 (`0100E95004038000` and the Switch 2 Edition `0400E95004038001`),
  AMD drivers (proprietary, open source, RADV), triangle topology, fill polygon mode, no MSAA, no
  tessellation or geometry stage. These conditions are in `ShaderTranslationKey`
  (`reconstruct_position_varyings`) because translated shaders are reused between pipelines
  with the same key. `EDEN_NX2_NO_XC2_CLOUDS=1` turns the fix off for A/B comparisons.
- Differences from the fork: the fork keeps the flag in `HostTranslateInfo` and its own
  `surface_clip_viewport.h`; Orchid derives the surface-clip viewport with the render-target scale
  in `vk_rasterizer.cpp` and shares it with `UpdateViewportsState`. The GLSL and GLASM backends have
  no HostViewport emission in Orchid.
- Not taken from the same fork commit: the DLSS-to-FSR replacement (25722ce6f), the texture cache
  rewrite and the NUP add-on code, see `.github/fork-scan-skip`.

## Verification

Catch2 `[position_varying_pass]` builds a vertex and a fragment program: equal varyings are
rebuilt, a differing or flat varying is left alone, the `w` component is not run through the
viewport transform. Mutation gate on eight lines of the pass: first run 11 of 12 valid mutants killed (91.7 %), the survivor (`component != 3`) got a test for the `w` component afterwards. The
Xenoblade gates on the RDNA4 test host stopped at the first Xenoblade Chronicles: Definitive
Edition run (route checkpoint `xbde-field-hud-v5` missed, rendering and health fine, no baseline
for that game), so the cloud scene was never compared before and after: the visual effect on AMD
is not proven here.

## Consequences

Other AMD titles are untouched (title gate). A Xenoblade Chronicles 2 pipeline that matches the
conditions gets one more push constant write per draw.
