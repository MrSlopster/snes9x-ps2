#ifndef PS2_SA1_JIT_H
#define PS2_SA1_JIT_H

#include <stdint.h>

extern uint32_t ps2_sa1_jit_stat_blocks;
extern uint32_t ps2_sa1_jit_stat_bytes;
extern uint32_t ps2_sa1_jit_stat_resets;

void ps2_sa1_jit_reset(void);

/* Run compiled SA-1 65c816 native-mode ROM blocks until SA1.Cycles approaches
 * `limit` or an unhandled opcode / flag / idle-loop exit occurs.
 * Returns >0 if compiled blocks ran, 0 if uncompilable/rejected, <0 if tail
 * of slice is too short for the cached block. */
int ps2_sa1_jit_exec(int32_t limit);

#endif
