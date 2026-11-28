#pragma once
/* R5900 65816 basic-block dynamic recompiler (PS2 port speed-up).
 *
 * Compiles ROM basic blocks in native mode (E=0) into native R5900 code,
 * keeping 65816 state pinned in MIPS callee-saved registers ($s0-$s8) with
 * $s6 = 0x70000000 (EE Scratchpad RAM: Registers/ICPU/CPU/Timings, 4096-bit
 * ROM bitmap at +0x1900, 64-entry L0 block cache at +0x1B00, and 8 KB SNES
 * Low WRAM at +0x2000). Intra-bank static edges direct-link via J-type jumps
 * with inline cycle-bound guards, while dynamic edges probe the Scratchpad L0
 * cache before the 4-way set-associative L1 table, staying 100% bit-exact
 * with the upstream interpreter. */

#include <stdint.h>

extern int ps2_jit_enabled;
extern uint32_t ps2_jit_stat_blocks;
extern uint32_t ps2_jit_stat_bytes;
extern uint32_t ps2_jit_stat_resets;

void ps2_jit_init(void);
void ps2_jit_reset(void);
void ps2_jit_full_reset(void);

/* Attempt to execute from current Registers.PBPC using compiled R5900 code.
 * Returns true if at least one block ran (and Registers/CPU/PCBase are synced
 * back on exit), false if the current PC/state should run via interpreter. */
bool ps2_jit_exec(void);
