# 0051: Tears of the Kingdom shaders the Ampere lowering rejected

Date: 2026-12-08
Status: Accepted

## Context

Item 287: Tears of the Kingdom Switch 2 Edition (`0400F2C0115B6001`, v1.4.3) draws the Depths
caverns without floor and wall textures and flickers. User logs came from two Nvidia GPUs
(RTX 3070, driver 621.47; RTX 5060, driver 620.85.2). An AMD RX 9070 XT run on the test host logs
the same rejections and also draws Zelda's and Link's hair green, so the bug is not
vendor-specific.

`LowerToMaxwell` rejected 11 of the 455 programs the game builds before the cavern scene. The
upstream lowering then failed as well. A rejected graphics program skips its draw every frame;
a rejected compute program skips its dispatch. Each gap is an instruction form the lowering did
not know:

| Native instruction | Programs |
| --- | --- |
| `SGXT` with the bit count in a register (`0x21a`) | 4 graphics |
| `F2F.F64.F32` / `F2F.F32.F64` (`0x310`), then `DMUL`, `DADD`, `DFMA` | 4 graphics |
| `S2R SR_THREAD_KILL` (`SR 0x13`) | 1 graphics |
| `TLD.LZ` with `AOFFI`, `REDUX.MIN.S32`, `RED.E.MIN.S32` on a uniform address | 1 compute |

## Decision

Lower each form to the Maxwell instructions the frontend already translates. Variants not seen
in the game stay rejected.

- `SGXT Rd, Ra, Rb`: Maxwell `BFE Rd, Ra, (min(Rb, 32) << 8)` (offset 0). Bit 73 is the signed
  form, which goes to the `BFE` signed bit 48. The bit count is clamped to 32 with an unsigned
  `IMNMX` into scratch R252. Only `word2` bit 9 and `Rb` are allowed.
- `F2F` `0x310`: `word2` is `0x00201800` for F32 to F64 and `0x00301000` for F64 to F32. The
  source is `Rb`; bit 62 is abs and bit 63 is neg, as in other Ampere ALU forms. The Maxwell `F2F`
  takes the formats at bits 8 and 10 (2 = F32, 3 = F64). The 64-bit side must be an even register
  pair.
- Double arithmetic, operation in the low byte (`0x28` DMUL, `0x29` DADD, `0x2b` DFMA), operand
  form in bits 9-11:
  - `DMUL` takes the second factor from `Rb` (form 1) or a constant buffer (form 5).
  - `DADD` takes the second addend from the `Rc` slot, bits 64-71 (form 1), or a constant buffer
    (form 3, `0x629`).
  - `DFMA` form 1 is `Ra * Rb + Rc`. Form 5 (`0xa2b`) is `Ra * cbuf + Rc` and becomes Maxwell
    `DFMA_cr`. Form 3 (`0x62b`) is `Ra * Rc + cbuf` and becomes `DFMA_rc`, which reads its
    register factor from bits 39-46.
  - Constant buffer operands must be 8-byte aligned. Any sign or modifier bits are rejected.
- `S2R SR_THREAD_KILL` (special register 19) is allowed. The Maxwell frontend already maps it to
  `IsHelperInvocation ? ~0 : 0`. The only program that uses it is a fragment shader. The builtin
  is valid only in fragment shaders, so another stage reading it would still fail later, at
  SPIR-V validation.
- `TLD` (`0xb66`) bit 76 is `AOFFI`. The upstream lowering reads the same bit. With it set and a
  2D texture, the fetch becomes Maxwell `TLDS` type 4 (`2D.LZ.AOFFI`): coordinates in `Ra`,
  `Ra + 1`, and two signed 4-bit offsets packed in `Rb` (x in bits 0-3, y in bits 4-7, as in the
  compute shader's `R2 = 0xdd` for offsets (-3, -3)). `Ra` must be even and below R254. The
  descriptor-buffer fallback cannot carry offsets and is rejected.
- `REDUX.MIN.S32` (`word2 == 0x10200`): the unsigned minimum loop with every lane value and the
  result XORed with `0x80000000`. The XOR maps signed order onto unsigned order. Inactive lanes
  still contribute the unsigned identity `~0`.
- `RED.E.MIN.S32` on a uniform address: `word2` bit 9 (insn bit 73) selects S32. It goes to the
  Maxwell `RED` type field at bit 20 (`0` U32, `1` S32). The other bits of the uniform-address
  match are unchanged.

## Verification

- Every TotK dump from both user logs' scene passes an offline checker (`LowerToMaxwell` with the
  upstream fallback, `lower_check.cpp` in the issue folder): 11 rejected programs before, 0 after.
- Catch2 `[totk]` (`src/tests/video_core/ampere_lowering.cpp`) lowers the logged instruction
  words, translates them through the Maxwell frontend and evaluates the IR with a small
  evaluator (per-lane for ballot and shuffles). An independent oracle sets the expected values:
  SGXT over counts 0-0x10000 signed and unsigned; F2F with abs and neg; all seven double forms;
  AOFFI coordinates and offsets; SR 19 with and without helper invocation; REDUX.MIN signed and
  unsigned over four active masks; RED.MIN atomic signedness. Each case also checks that
  unsupported variants are rejected. All 7 cases fail on the code before this change and pass
  after it.

## Addendum 2026-12-09: `UIMAD.WIDE.U32` with an immediate (item 308)

A user log (RTX 3070, Windows, Docked) shows a black screen as soon as a cutscene video starts.
The VP9 video itself decodes (`nx2:vdecsvc`, FFmpeg `vp9`, frames 1-600). The compute programs
that draw it are rejected: seven programs fail at `unsupported native opcode` on opcode `0x8a5`,
for example `060478a5 88888889 0f8e003f 002fc600`. The upstream fallback fails too, so each
dispatch is skipped and the screen stays black.

`0x8a5` is the immediate form (bits 9-11 = 4) of `UIMAD.WIDE.U32` (`0x2a5`): `UR(d):UR(d+1) =
URa * imm32 + URc:UR(c+1)`. `d` is bits 16-23, `a` bits 24-31, the immediate is `words[1]`, `c`
bits 64-71 (`URZ` in every logged form). The logged immediate `0x88888889` is the magic
multiplier of an unsigned division by 15.

Decision: lower `0x8a5` with the `0x2a5` sequence, passing the immediate to the Maxwell
`XMAD` immediate form (16-bit halves, as `multiply_low` does). `words[1]` is the immediate, so
its upper bits are not checked and `0xffffffff` is a valid factor. The other guards stay:
no predicate, `word2` `0x0f8e00xx`, even `d` and `c` pairs. `0x8a5` is added to the opcodes that
use the uniform register bank.

Verification: Catch2 `TotK UIMAD.WIDE.U32 with an immediate multiplies into a uniform pair`
evaluates the lowered IR against a 64-bit product (four immediates, six factors, three addends,
odd `a`, `URZ` and a register pair as `c`). The register form `0x2a5` with the same factor in a
uniform register must give the same result. A guest `R220` must keep its value across the
instruction, which holds only while `0x8a5` counts as a uniform-bank op (the bank's mirrors are
then shadowed). Five forms must be rejected: a predicate, an odd destination, `a` = `UR64`
(unmapped), an odd `c` and non-zero bits next to `c`. The case fails on the code before this
change with `unsupported native opcode` and passes after it. The test's IR evaluator gained
`FindUMsb32` (from `R2UR`) and `GetCarryFromOp` (from `IADD.CC`).
