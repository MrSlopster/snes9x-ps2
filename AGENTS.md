# Notes for agents working on this repository

Snes9x 1.63 with a PlayStation 2 port. The upstream core lives at the top
level; all port code is in `ps2/`. Branch: `ps2-port`. The base upstream
commit is `1bcc369`.

## Ground rules

- Edits to core files are guarded by `#ifdef _EE` (port) or
  `_MIPS_ARCH_R5900` (real hardware only), so the tree still builds as
  plain upstream for the host oracle.
- Speed-ups must be exact unless they sit behind a user setting. "Exact"
  means the host oracle's checksums match pristine upstream (below).
  Approximate paths so far: `Sound: Fast (SPU2 voices)`, and
  `Renderer: GS` - which is checked against the software renderer instead:
  `gs_compare=1` in `ps2.cfg` renders every GS band both ways, reads the GS
  picture back and logs differing pixels (`GSCMP` lines). It should report
  none; bands the GS path does not handle fall back to software.
- Do not commit agent tooling or its output (plans, specs, session state);
  see `.gitignore`. Anything other agents need goes in this file.
- The R5900 has a 16 KB instruction cache, an 8 KB data cache, traps on
  misaligned loads and takes ~37 cycles for a division. PCSX2 models none
  of the first three: "works in PCSX2" is necessary, not sufficient.

## Building

```sh
# PS2 ELF (ps2/snes9x.elf), in the ps2dev container
podman run --rm -v "$PWD":/src -w /src/ps2 localhost/snes9x-ps2build make -j16
# the container: FROM ghcr.io/ps2dev/ps2dev:latest + `apk add make bash`
```

`ps2/Makefile` does not track core headers: after editing one (for example
`apu/bapu/smp/smp.hpp`), `touch` the `.cpp` files that include it.
`ps2/snesspu/` is the port's own IOP module; it is built by the same make
and embedded in the ELF.

## Verifying

- `make -C ps2/tests` - host unit tests (pad mapping, pixel format, SPC700
  timers, BRR to SPU2 ADPCM transcoder). All must print `GREEN/PASS`.
- Host oracle, `ps2/tools/oracle/`: a headless build of any core tree that
  prints `PFRAME <n> <video crc> apu <state crc>` every 60 frames.
  Build it twice, out of tree - pristine upstream with
  `DEFS=-DPIXEL_FORMAT=RGB555`, and this tree with
  `DEFS="-D_EE -DPIXEL_FORMAT=BGR555 -DORACLE_IDLE_STATS -I<repo>/ps2"` and
  `EXTRA_SRCS` = `ps2/ps2_idle.cpp ps2/ps2_spu_core.cpp
  ps2/ps2_brr_adpcm.cpp ps2/tools/oracle/spu2sim.cpp` - and diff the
  `PFRAME` lines over a long run (20000 frames, several games), without
  input and with `--seed N` (random pad input, the same in both builds):
  without input a game never leaves its title screen, and a skipper bug
  that only showed in gameplay got through that way. Its Makefile does not
  track headers either: delete the affected objects.
  - `--idle-shadow`: skip no idle loop, but check every skip that would
    have been taken against what the 65816 then really does (reports
    "N skips checked, M wrong"; M must be 0). `--no-idle` switches the
    skipper off.
  - `--smp-selftest N`: the port's SPC700 loop against the reference
    `op_step()` from random states.
  - `--wav F` / `--fast-wav F` and `sndcmp.py`: record the accurate sound
    output and the fast path (through a software SPU2) and compare them.
- On the PS2 (or PCSX2) the same `PFRAME` lines, plus `PROF` (time per
  frame by bucket), `PMC` (cache misses and other counters) and `PSAMP`
  (PC samples), are printed with Settings > Overlay > Profiler and sent
  over UDP when the network log is on (`ps2/tools/netlog.py` receives).
  The video half of `PFRAME` is comparable with the oracle; the APU half
  only in accurate sound mode.
- Measure before optimising. Counting opcodes and memory accesses in an
  instrumented oracle build has been more reliable than guessing from a
  sample profile, and several plausible micro-optimisations measured as
  losses.

## What the console's counters say (F-Zero demo race, 2026-11-27)

Measured over ps2link with `show_fps=3` (PMC lines) and `psamp_all=1`
(every PC-sample bucket), 65816 bucket only, per frame:

- 1.75 M instructions in 1.03 M issue cycles, but 2.7 M cycles elapse:
  about 60% of the 65816's time is stalls.
- 18 k instruction-cache and 13 k data-cache misses. Taking out branch
  costs, a miss costs roughly 45-50 cycles, so 1 k misses is about
  0.16 ms. Misses, not instruction count, are what to optimise.
- The hot code is not small: 169 opcode handlers (19 KB touched, spread
  over 176 KB), 8 KB of memory-access and PPU-register code, and the
  SPC700 loop touches 19 KB of its 61 KB by itself. 80% of busy samples
  need 22 KB of code; the cache holds 16.
- Tried and measured, none a reliable win: the opcode handlers at `-O2`
  (9.42 ms against 9.34 at `-O3`) and `-Os` (9.70 ms, with 10% fewer
  I-cache misses); linking the hot functions first in sample order
  (9.14 ms with every sampled function listed, 9.43 ms with only the
  hottest 94). Layout changes move the result by +-0.15 ms either way, so
  a change smaller than that proves nothing.
- Also no win: `dma.cpp` and `ppu.cpp` at `-Os` (6 k more data-cache
  misses - switch statements become jump tables in `.rodata`), and the
  idle hook's own data plus `DMA[]` in the scratchpad (0.3 k fewer data
  misses, lost again on the instruction side). The opcode tables in the
  scratchpad did hold up (15.2 k to 12.6 k data misses with every frame
  rendered).
- Compare builds with `frameskip=0`. With the default (Auto) a scene near
  the limit skips rendering now and then, and the picture and video
  buckets then say how many frames were skipped, not what a frame costs:
  the F-Zero race reads 2.7 ms picture + 0.5 ms video on Auto and
  5.7 + 1.4 ms with every frame rendered (41 GS bands, about 1370 tiles
  and 240 KB of GS data per frame). That, not the 65816's caches, is the
  largest single cost left in that scene.
- A cache model is available on the host: build the oracle with `-g` and
  run it under `valgrind --tool=cachegrind --I1=16384,2,64
  --D1=8192,2,64`. It models the software renderer and the accurate DSP,
  not the GS and SPU2 paths, but the 65816 side carries over: it put the
  opcode table at 1.6 k data misses a frame before that was measured on
  the console (2.1 k).

## Where things are

| Area | Files |
| --- | --- |
| Main loop, settings, pacing, `bench=1` runner | `ps2/ps2_main.cpp`, `ps2_config.*`, `ps2_menu.*` |
| EE 16 KB Scratchpad layout (`0x70000000-0x70003FFF`) | `ps2/ps2_spad.*`, `memmap.h` (`S9xLowWRAM` at `0x70002000`) |
| Video (GS, double buffer, 512-wide hi-res) | `ps2/ps2_video.*` |
| GS renderer (Modes 0-7, Hi-Res, EXTBG, Direct Colour, Mosaic, brightness math, VU0/MMI/UCAB) | `ps2/ps2_gs.*`, `tile.cpp`, hooks in `gfx.cpp` / `gfx.h` / `ppu.h` (`S9xGS*`) |
| IOP modules & R3000A BRR->ADPCM + SPU2 Core 1 echo | `ps2/ps2_iop.*`, `ps2/snesspu/` (`SNESSPU_RPC_ID` + async `SNESSPU_RPC_BRR_ID`) |
| Accurate sound output & packed Gaussian DSP table | `ps2/s9x_sound_driver_audsrv.*`, `apu/bapu/dsp/SPC_DSP.cpp` (`ee_gauss4`) |
| Fast sound (SPU2 voices + hardware echo) | `ps2/ps2_spu.*`, `ps2_spu_core.*`, `ps2_brr_adpcm.*`, `apu/bapu/dsp/SPC_DSP.*` (`fast_*`) |
| 65816 idle-loop & inert H-event skipping, DMA batching | `ps2/ps2_idle.*`, `cpuexec.cpp`, `dma.cpp` (`s9x_dma_safe_bytes`) |
| 65816 R5900 dynamic recompiler (ROM + guarded Upper WRAM) | `ps2/ps2_jit.*`, `ps2/ps2_jit_asm.S`, Scratchpad filter in `cpuexec.cpp` (`jit=0` disables) |
| SPC700 loop, idle skip, lazy timers, opt-in R5900 JIT | `apu/bapu/smp/` (`ee_*`), `ps2/ps2_smp_jit.*`, `ps2/ps2_smp_jit_asm.S` (`smp_jit=1` enables) |
| Deferred APU queue, division-free clock, handshake skip | `apu/apu.cpp` |
| Profiler | `ps2/ps2_prof.*` |
| Hang watchdog (reports the stuck PC and stage over the network log) | `ps2/ps2_watchdog.*` |
| Network log | `ps2/ps2_net.*` (settings from `mc0:/SYS-CONF/IPCONFIG.DAT`) |

## Hardware pitfalls already hit

- `FAST_LSB_WORD_ACCESS` must stay off on the R5900 (misaligned word reads
  trap; PCSX2 does not).
- EE RPC clients spin forever binding to an IOP module that was not
  loaded: check `ps2_iop_*_ok()` first.
- ps2sdk libsd: `sceSdSetCoreAttr(SD_CORE_NOISE_CLK, ...)` corrupts the
  core attribute register (clears the unmute bit: silence on a real SPU2,
  fine in PCSX2). Write `CORE_ATTR` (`0xBF90019A + (core << 10)`) directly,
  preserving `ATTR_ON | ATTR_UNMUTE | ATTR_EX_INPUT` (`0xC001`) alongside
  noise clock and `ATTR_EFFECT_EN` (`0x0080`), and OR `0x0300` into
  `SD_PARAM_MMIX` rather than overwriting Core 0 passthrough bits.
- SIF RPC replies are transferred in 16-byte units: pad receive buffers.
- PCSX2's log drops `printf` lines longer than about 250 characters, and
  `ps2link`'s `execee` request packet caps total `argv` at 256 bytes (use
  `bench=1` in `ps2.cfg` + `<base>/bench.cfg` to run multi-ROM console
  sweeps in a single `ps2link` session without `ps2client reset`).
- GIF REGLIST packets ignore the tag's PRIM field: set the PRIM register
  with an A+D packet first.
- A 4-bit texture's palette is the 8x2 image at its CLUT base pointer; the
  CSA field picks the slot in the GS's internal table, not the source.
- A zeroed `Settings` struct is not the core's default configuration
  (`MaxSpriteTilesPerLine`, `InterpolationMethod`,
  `SuperFXClockMultiplier` must be set).
- MIPS `jal` sets `$ra = PC + 8` before executing its branch delay slot:
  never read the incoming `$ra` inside a `jal` delay slot.
- R5900 VU0 Macro `qmfc2` does **not** interlock with preceding COP2
  instructions (`vitof0`, `vmul`, `vadd`) and silently reads the stale `$vf`
  value on hardware; always use `qmfc2.i`.
- `CMemory::MAX_ROM_SIZE` is `9 MB` (`0x900000`) under `#ifdef _EE` rather
  than upstream's `16 MB`, keeping `ROMStorage` + JIT caches + GS UCAB
  streams comfortably below `_stack=0x01ec8000` (`ps2link` uses the top
  1.1 MB of the 32 MB EE RAM).
- On the R5900 (16 KB I$, 8 KB D$, 64-entry BTAC), a 65816 JIT loses to the
  interpreter if block chaining probes a large RDRAM table via `jr`, inlines
  long address-range sequences at every memory op, or retries entry on every
  interpreter step near H-events; direct J-type block linking, extended
  basic blocks across untaken `Bcc`, and Scratchpad ROM-bitmap / L0-cache /
  cycle-floor filtering keep I$, D$, and BTAC misses below the interpreter.
  Conversely, the SPC700 JIT (`ps2_smp_jit.*`) is kept opt-in (`smp_jit=1`):
  an SPC700 batch runs only ~300 instructions across ~700+ music-driver
  blocks (~187 KB), executing each compiled cache line ~1x per batch and
  doubling APU I$/D$ misses (`5.6k/3.1k -> 10.0k/5.3k`, `+0.60 ms` on
  F-Zero) compared to `-Os` `SMP::ee_enter()` (~12 KB active code).
