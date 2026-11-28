#pragma once
/* R5900 SPC700 (S-SMP) dynamic recompiler for the PS2 port.
 *
 * Compiles SPC700 extended basic blocks in apuram ($0200-$FFFF) and IPL ROM
 * ($FFC0-$FFFF) into native R5900 code with A/X/Y/SP/PSW/clock/apuram pinned
 * in MIPS callee-saved registers ($s0-$s7) and a 256-bit page-dirty bitmap +
 * SMP scratch state in EE Scratchpad RAM (0x70001FC0-0x70001FFF).
 *
 * 100% bit-exact with SMP::op_step() / SMP::ee_enter(), including exact
 * cycle counts, mid-instruction MMIO sync, dummy destination reads, SMP
 * save-state scratch registers (rd/wr/dp/sp/ya/bit/opcode_number), and
 * immediate self-modifying-code bailout. */

#include <stdint.h>

extern int ps2_smp_jit_enabled;
extern uint32_t ps2_smp_jit_stat_blocks;
extern uint32_t ps2_smp_jit_stat_bytes;
extern uint32_t ps2_smp_jit_stat_resets;

void ps2_smp_jit_init(void);
void ps2_smp_jit_reset(void);
void ps2_smp_jit_full_reset(void);
bool ps2_smp_jit_exec(void);

#ifdef _MIPS_ARCH_R5900
extern "C" void ps2_smp_jit_write_hit(uint32_t page);
static inline void S9xSmpJitCheckWrite(uint16_t addr)
{
	uint32_t page = addr >> 8;
	uint32_t word = ((const uint32_t *)0x70001FC0u)[page >> 5];
	if (__builtin_expect(((word >> (page & 31u)) & 1u) != 0, 0))
		ps2_smp_jit_write_hit(page);
}
#endif
