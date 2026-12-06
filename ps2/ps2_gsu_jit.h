#ifndef PS2_GSU_JIT_H
#define PS2_GSU_JIT_H

#include <stdint.h>

extern uint32_t ps2_gsu_jit_stat_blocks;
extern uint32_t ps2_gsu_jit_stat_bytes;
extern uint32_t ps2_gsu_jit_stat_resets;

void ps2_gsu_jit_reset(void);

/* Execute compiled SuperFX (GSU) blocks starting from `cycles` up to `budget`.
 * Caller guarantees GSU is in a clean non-delay-slot state with
 * (vStatusReg & (FLG_ALT1|FLG_ALT2|FLG_B)) == 0 and pvSreg == pvDreg == &avReg[0].
 * Returns updated cycle count (`cycles` if nothing ran), and sets *out_clean
 * to 1 if GSU exited in a clean non-delay-slot state or 0 if exiting right
 * before a delay-slot / STOP instruction. */
uint32_t ps2_gsu_jit_exec(uint32_t cycles, uint32_t budget, int *out_clean);

#endif
