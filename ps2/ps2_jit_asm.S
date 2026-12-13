/* R5900 assembly runtime for the 65816 basic-block JIT (ps2_jit.cpp).
 *
 * Pinned registers while inside JIT execution:
 *   $s0 = CPU.Cycles (int32)
 *   $s1 = limit = min(CPU.NextEvent, Timings.NextIRQTimer)
 *   $s2 = Registers.A.W (uint16, 0..65535)
 *   $s3 = Registers.X.W (uint16, 0..65535)
 *   $s4 = Registers.Y.W (uint16, 0..65535)
 *   $s5 = Registers.S.W (uint16, 0..65535)
 *   $s6 = 0x70000000 (EE Scratchpad base)
 *   $s7 = Registers.D.W (uint16, 0..65535)
 *   $fp = ICPU.ShiftedDB (uint32, DB << 16)
 *
 * Scratchpad layout ($s6-relative):
 *   0x1900  uint32[128]  4096-bit ROM block bitmap
 *   0x1B00  JitEntry[64] direct-mapped L0 block cache (1 KB)
 *   0x1F00  uint32       current jit_key_hi
 *   0x1F04  void *       &Memory.Map[0]
 *   0x1F08  void *       &Memory.WriteMap[0]
 *   0x1F0C  void *       &jit_sets[0][0]
 *   0x2000  uint8[8192]  SNES Low WRAM ($0000-$1FFF)
 */

#define JIT_SET_MASK    0x1FFF /* 8192 sets */
#define MAP_LAST        19

#define SPR_L0_OFF      0x1B00
#define SPR_KEY_HI_OFF  0x1F00
#define SPR_MAP_OFF     0x1F04
#define SPR_WMAP_OFF    0x1F08
#define SPR_HASH_OFF    0x1F0C
#define SPR_SKIP_OFF    0x1F10
#define SPR_LWCODE_OFF  0x1F20
#define SPR_WCODE_OFF   0x1F40
#define SPR_WRAM_OFF    0x2000

	.set noreorder
	.set noat
	.text

/* void ps2_jit_enter(void *block, int32 limit) */
	.globl ps2_jit_enter
	.align 4
ps2_jit_enter:
	addiu	$sp, $sp, -96
	sd	$ra, 88($sp)
	sd	$fp, 80($sp)
	sd	$s7, 72($sp)
	sd	$s6, 64($sp)
	sd	$s5, 56($sp)
	sd	$s4, 48($sp)
	sd	$s3, 40($sp)
	sd	$s2, 32($sp)
	sd	$s1, 24($sp)
	sd	$s0, 16($sp)

	lui	$s6, 0x7000
	lw	$s0, 0x0044($s6)	/* CPU.Cycles */
	move	$s1, $a1		/* limit */
	lhu	$s2, 0x0004($s6)	/* A.W */
	lhu	$s3, 0x000A($s6)	/* X.W */
	lhu	$s4, 0x000C($s6)	/* Y.W */
	lhu	$s5, 0x0008($s6)	/* S.W */
	lhu	$s7, 0x0006($s6)	/* D.W */
	lw	$fp, 0x0030($s6)	/* ICPU.ShiftedDB */

	jr	$a0
	nop

/* Chain after TCD/PLD where $s7 (Registers.D.W) changed:
 * updates bit 29 (d_zero) and bit 27 (dl_nz) of jit_key_hi, then chains to $a0. */
	.globl ps2_jit_chain_d
	.align 4
ps2_jit_chain_d:
	lw	$10, SPR_KEY_HI_OFF($s6)
	lui	$11, 0x97FF		/* clear d_zero(29) and dl_nz(27) */
	and	$10, $10, $11
	andi	$11, $s7, 0xFF
	sltu	$11, $zero, $11		/* dl_nz = (DL != 0) */
	sll	$11, $11, 27
	or	$10, $10, $11
	sltiu	$11, $s7, 1		/* d_zero = (D.W == 0) */
	sll	$11, $11, 29
	or	$10, $10, $11
	b	ps2_jit_chain
	sw	$10, SPR_KEY_HI_OFF($s6)

/* Chain after PLP where $12 (R_T4) holds new Registers.PL:
 * updates bits 28 (dec), 25 (x8), 24 (m8) of jit_key_hi, then chains to $a0. */
	.globl ps2_jit_chain_p
	.align 4
ps2_jit_chain_p:
	lw	$10, SPR_KEY_HI_OFF($s6)
	lui	$11, 0xACFF		/* keep valid(31), d_zero(29), dl_nz(27), fast_rom(26), PB(23:16) */
	and	$10, $10, $11
	andi	$11, $12, 0x08		/* Decimal (bit 3) -> bit 28 */
	sll	$11, $11, 25
	or	$10, $10, $11
	andi	$11, $12, 0x10		/* IndexFlag (bit 4) -> bit 25 */
	sll	$11, $11, 21
	or	$10, $10, $11
	andi	$11, $12, 0x20		/* MemoryFlag (bit 5) -> bit 24 */
	sll	$11, $11, 19
	or	$10, $10, $11
	b	ps2_jit_chain
	sw	$10, SPR_KEY_HI_OFF($s6)

/* Cross-bank block-to-block chain (JML / JSL / RTL):
 * $a0 = 24-bit target PBPC ((PB << 16) | PCw), $s0 = updated CPU.Cycles. */
	.globl ps2_jit_chain_long
	.align 4
ps2_jit_chain_long:
	andi	$8, $a0, 0xFFFF
	sh	$8, 0x0010($s6)		/* Registers.PCw = target & 0xFFFF */
	srl	$9, $a0, 16
	andi	$9, $9, 0xFF
	sb	$9, 0x0012($s6)		/* Registers.PB = (target >> 16) & 0xFF */
	sll	$9, $9, 16
	sw	$9, 0x002C($s6)		/* ICPU.ShiftedPB = PB << 16 */

	lw	$10, SPR_KEY_HI_OFF($s6)
	lui	$11, 0xBB00		/* keep valid(31), d_zero(29), dec(28), dl_nz(27), x8(25), m8(24) */
	and	$10, $10, $11
	or	$10, $10, $9		/* insert new ShiftedPB, fast_rom = 0 */

	srl	$11, $a0, 23
	andi	$11, $11, 1
	beqz	$11, .Lcl_store_key
	nop
	lui	$11, 0x0040
	ori	$11, $11, 0x8000
	and	$11, $a0, $11
	beqz	$11, .Lcl_store_key
	nop
	lw	$11, 0x0068($s6)	/* CPU.FastROMSpeed */
	addiu	$11, $11, -6		/* ONE_CYCLE == 6 */
	bnez	$11, .Lcl_store_key
	nop
	lui	$11, 0x0400		/* bit 26: fast_rom = 1 */
	or	$10, $10, $11

.Lcl_store_key:
	sw	$10, SPR_KEY_HI_OFF($s6)
	b	ps2_jit_chain_tag
	or	$8, $10, $8		/* $8 = full 32-bit block tag */

/* Dynamic block-to-block chain within the same bank (RTS, JMP (a), JMP (a,X), JSR (a,X)):
 * $a0 = target PCw (uint16), $s0 = updated CPU.Cycles.
 * Probes 64-entry Scratchpad L0 cache first (0 D$ misses), then 4-way L1 set. */
	.globl ps2_jit_chain
	.align 4
ps2_jit_chain:
	sh	$a0, 0x0010($s6)	/* store Registers.PCw = $a0 */
	lw	$8, SPR_KEY_HI_OFF($s6)	/* jit_key_hi */
	or	$8, $8, $a0		/* full 32-bit block tag */
ps2_jit_chain_tag:
	srl	$9, $8, 6
	xor	$9, $9, $8
	srl	$11, $8, 16
	xor	$9, $9, $11
	andi	$9, $9, 0x3F
	sll	$9, $9, 4		/* * 16 bytes */
	addu	$12, $s6, $9
	lw	$11, SPR_L0_OFF($12)
	bne	$11, $8, .Lchain_l1
	nop
	lw	$25, (SPR_L0_OFF + 4)($12)
	lw	$10, (SPR_L0_OFF + 8)($12)
	sltiu	$at, $10, 0x1000
	beqz	$at, ps2_jit_exit
	addu	$10, $s0, $10
	slt	$at, $10, $s1
	beqz	$at, ps2_jit_exit_lim
	nop
	jr	$25
	nop

.Lchain_l1:
	srl	$9, $8, 12
	xor	$9, $9, $8
	srl	$11, $8, 20
	xor	$9, $9, $11
	andi	$9, $9, JIT_SET_MASK
	sll	$9, $9, 6		/* * 64 bytes per 4-way set */
	lw	$10, SPR_HASH_OFF($s6)	/* &jit_sets[0][0] */
	addu	$9, $10, $9

	lw	$11, 0($9)		/* way 0 tag */
	beq	$11, $8, .Lchain_hit
	nop
	lw	$11, 16($9)		/* way 1 tag */
	beq	$11, $8, .Lchain_hit1
	nop
	lw	$11, 32($9)		/* way 2 tag */
	beq	$11, $8, .Lchain_hit2
	nop
	lw	$11, 48($9)		/* way 3 tag */
	bne	$11, $8, ps2_jit_exit
	addiu	$9, $9, 48
	b	.Lchain_hit
	nop
.Lchain_hit1:
	b	.Lchain_hit
	addiu	$9, $9, 16
.Lchain_hit2:
	addiu	$9, $9, 32
.Lchain_hit:
	lw	$25, 4($9)		/* entry.code */
	lw	$10, 8($9)		/* entry.max_cyc */
	sw	$8,  SPR_L0_OFF($12)
	sw	$25, (SPR_L0_OFF + 4)($12)
	sw	$10, (SPR_L0_OFF + 8)($12)
	sltiu	$at, $10, 0x1000
	beqz	$at, ps2_jit_exit
	addu	$10, $s0, $10
	slt	$at, $10, $s1		/* Cycles + max_cyc < limit? */
	beqz	$at, ps2_jit_exit_lim
	nop
	jr	$25
	nop

/* Lazy direct-block-link trampoline:
 * Called via jal from a 6-word patchable slot:
 *   $a0 = target_pc (uint16)
 *   $a1 = target_tag (uint32)
 *   $ra = &slot[4]
 */
	.globl ps2_jit_link_tramp
	.align 4
ps2_jit_link_tramp:
	sh	$a0, 0x0010($s6)	/* store Registers.PCw = target_pc */
	addiu	$sp, $sp, -16
	sd	$ra, 8($sp)
	addiu	$a0, $ra, -16		/* &slot[0] (before jal clobbers $ra!) */
	jal	ps2_jit_resolve_link
	nop
	ld	$ra, 8($sp)
	addiu	$sp, $sp, 16
	beqz	$v0, ps2_jit_exit
	nop
	lw	$25, 4($v0)		/* ent->code */
	lw	$10, 8($v0)		/* ent->max_cyc */
	addu	$10, $s0, $10
	slt	$at, $10, $s1
	beqz	$at, ps2_jit_exit_lim
	nop
	jr	$25
	nop

/* Store $a0 into PCw, record cycle-limit floor $s1, and exit to C++. */
	.globl ps2_jit_exit_pcw_lim
	.align 4
ps2_jit_exit_pcw_lim:
	sh	$a0, 0x0010($s6)
	.globl ps2_jit_exit_lim
ps2_jit_exit_lim:
	b	ps2_jit_exit
	sw	$s1, SPR_SKIP_OFF($s6)

/* Store $a0 into PCw and exit to C++. */
	.globl ps2_jit_exit_pcw
	.align 4
ps2_jit_exit_pcw:
	sh	$a0, 0x0010($s6)

/* Exit JIT: spill pinned registers back to Scratchpad RAM and return. */
	.globl ps2_jit_exit
	.align 4
ps2_jit_exit:
	sw	$s0, 0x0044($s6)	/* CPU.Cycles */
	sh	$s2, 0x0004($s6)	/* A.W */
	sh	$s3, 0x000A($s6)	/* X.W */
	sh	$s4, 0x000C($s6)	/* Y.W */
	sh	$s5, 0x0008($s6)	/* S.W */
	sh	$s7, 0x0006($s6)	/* D.W */

	ld	$s0, 16($sp)
	ld	$s1, 24($sp)
	ld	$s2, 32($sp)
	ld	$s3, 40($sp)
	ld	$s4, 48($sp)
	ld	$s5, 56($sp)
	ld	$s6, 64($sp)
	ld	$s7, 72($sp)
	ld	$fp, 80($sp)
	ld	$ra, 88($sp)
	jr	$ra
	addiu	$sp, $sp, 96

/* =====================================================================
 * Shared fast memory helpers (called via jal from compiled blocks).
 * Preserve $12-$15 (R_T4..R_T7) and $s0-$s8. Use $8-$11 as scratch.
 * ===================================================================== */

.macro MEM_SPEED addr_reg, out_reg, tmp_reg
	lui	\tmp_reg, 0x40
	ori	\tmp_reg, \tmp_reg, 0x8000
	and	\tmp_reg, \addr_reg, \tmp_reg
	beqz	\tmp_reg, 1f
	nop
	lui	\tmp_reg, 0x80
	and	\tmp_reg, \addr_reg, \tmp_reg
	beqz	\tmp_reg, 2f
	nop
	b	3f
	lw	\out_reg, 0x0068($s6)	/* CPU.FastROMSpeed */
1:
	addiu	\tmp_reg, \addr_reg, 0x6000
	andi	\tmp_reg, \tmp_reg, 0x4000
	bnez	\tmp_reg, 2f
	nop
	addiu	\tmp_reg, \addr_reg, -0x4000
	andi	\tmp_reg, \tmp_reg, 0x7E00
	bnez	\tmp_reg, 4f
	nop
	b	3f
	li	\out_reg, 12		/* TWO_CYCLES */
4:
	b	3f
	li	\out_reg, 6		/* ONE_CYCLE */
2:
	li	\out_reg, 8		/* SLOW_ONE_CYCLE */
3:
.endm

/* uint8 ps2_jit_mem_r8(uint32 addr=$a0) -> $v0 */
	.globl ps2_jit_mem_r8
	.align 4
ps2_jit_mem_r8:
	lui	$8, 0x0040
	ori	$8, $8, 0xE000
	and	$8, $a0, $8
	bnez	$8, .Lr8_map
	andi	$9, $a0, 0x1FFF
	addu	$9, $s6, $9
	lbu	$v0, SPR_WRAM_OFF($9)
	jr	$ra
	addiu	$s0, $s0, 8		/* SLOW_ONE_CYCLE */

.Lr8_map:
	srl	$8, $a0, 12
	andi	$8, $8, 0xFFF
	sll	$8, $8, 2
	lw	$9, SPR_MAP_OFF($s6)	/* Memory.Map */
	addu	$9, $9, $8
	lw	$8, 0($9)		/* GetAddress */
	sltiu	$at, $8, MAP_LAST
	bnez	$at, .Lr8_slow
	andi	$9, $a0, 0xFFFF
	addu	$8, $8, $9
	lbu	$v0, 0($8)
	MEM_SPEED $a0, $10, $11
	jr	$ra
	addu	$s0, $s0, $10

.Lr8_slow:
	addiu	$sp, $sp, -48
	sd	$ra, 40($sp)
	sw	$12, 16($sp)
	sw	$13, 20($sp)
	sw	$14, 24($sp)
	sw	$s0, 0x0044($s6)
	jal	ps2_jit_io_r8
	nop
	lw	$s0, 0x0044($s6)
	lw	$8, 0x007C($s6)
	lw	$9, 0x00B4($s6)
	slt	$at, $8, $9
	movn	$9, $8, $at
	move	$s1, $9
	lw	$12, 16($sp)
	lw	$13, 20($sp)
	lw	$14, 24($sp)
	ld	$ra, 40($sp)
	jr	$ra
	addiu	$sp, $sp, 48

/* uint16 ps2_jit_mem_r16(uint32 addr=$a0, uint32 wrap=$a1) -> $v0 */
	.globl ps2_jit_mem_r16
	.align 4
ps2_jit_mem_r16:
	lui	$8, 0x0040
	ori	$8, $8, 0xE000
	and	$8, $a0, $8
	bnez	$8, .Lr16_map
	andi	$9, $a0, 0x1FFF
	sltiu	$at, $9, 0x1FFF
	beqz	$at, .Lr16_map
	addu	$9, $s6, $9
	lbu	$v0, SPR_WRAM_OFF($9)
	lbu	$8, (SPR_WRAM_OFF + 1)($9)
	sll	$8, $8, 8
	or	$v0, $v0, $8
	jr	$ra
	addiu	$s0, $s0, 16		/* SLOW_ONE_CYCLE * 2 */

.Lr16_map:
	andi	$11, $a0, 0x0FFF
	li	$10, 0x0FFF
	beq	$11, $10, .Lr16_slow
	nop

	srl	$8, $a0, 12
	andi	$8, $8, 0xFFF
	sll	$8, $8, 2
	lw	$9, SPR_MAP_OFF($s6)
	addu	$9, $9, $8
	lw	$8, 0($9)
	sltiu	$at, $8, MAP_LAST
	bnez	$at, .Lr16_slow
	andi	$9, $a0, 0xFFFF
	addu	$8, $8, $9
	lbu	$v0, 0($8)
	lbu	$9, 1($8)
	sll	$9, $9, 8
	or	$v0, $v0, $9
	MEM_SPEED $a0, $10, $11
	sll	$10, $10, 1
	jr	$ra
	addu	$s0, $s0, $10

.Lr16_slow:
	addiu	$sp, $sp, -48
	sd	$ra, 40($sp)
	sw	$12, 16($sp)
	sw	$13, 20($sp)
	sw	$14, 24($sp)
	sw	$s0, 0x0044($s6)
	jal	ps2_jit_io_r16
	nop
	lw	$s0, 0x0044($s6)
	lw	$8, 0x007C($s6)
	lw	$9, 0x00B4($s6)
	slt	$at, $8, $9
	movn	$9, $8, $at
	move	$s1, $9
	lw	$12, 16($sp)
	lw	$13, 20($sp)
	lw	$14, 24($sp)
	ld	$ra, 40($sp)
	jr	$ra
	addiu	$sp, $sp, 48

/* void ps2_jit_mem_w8(uint32 addr=$a0, uint32 val=$a1, uint32 next_pcw=$a2) */
	.globl ps2_jit_mem_w8
	.align 4
ps2_jit_mem_w8:
	lui	$8, 0x0040
	ori	$8, $8, 0xE000
	and	$8, $a0, $8
	bnez	$8, .Lw8_map
	andi	$9, $a0, 0x1FFF
	addu	$9, $s6, $9
	sb	$a1, SPR_WRAM_OFF($9)
	jr	$ra
	addiu	$s0, $s0, 8		/* SLOW_ONE_CYCLE */

/* Low-WRAM-guarded variant used only when low_wram_code_armed is true. */
	.globl ps2_jit_mem_w8_lw
	.align 4
ps2_jit_mem_w8_lw:
	lui	$8, 0x0040
	ori	$8, $8, 0xE000
	and	$8, $a0, $8
	bnez	$8, .Lw8_map
	andi	$9, $a0, 0x1FFF
	addu	$10, $s6, $9
	sb	$a1, SPR_WRAM_OFF($10)
	srl	$8, $9, 8
	addu	$8, $s6, $8
	lbu	$8, SPR_LWCODE_OFF($8)
	bnez	$8, .Lw8_smc_lo
	addiu	$s0, $s0, 8		/* SLOW_ONE_CYCLE */
	jr	$ra
	nop
.Lw8_smc_lo:
	srl	$10, $9, 5
	andi	$10, $10, 7
	srlv	$8, $8, $10
	andi	$8, $8, 1
	beqz	$8, .Lw8_smc_lo_ret
	nop
	sh	$a2, 0x0010($s6)
	jal	ps2_jit_wram_write_hit
	srl	$a0, $9, 10
	j	ps2_jit_exit
	nop
.Lw8_smc_lo_ret:
	jr	$ra
	nop

.Lw8_map:
	srl	$8, $a0, 12
	andi	$8, $8, 0xFFF
	sll	$8, $8, 2
	lw	$9, SPR_WMAP_OFF($s6)	/* Memory.WriteMap */
	addu	$9, $9, $8
	lw	$8, 0($9)
	sltiu	$at, $8, MAP_LAST
	bnez	$at, .Lw8_slow
	andi	$9, $a0, 0xFFFF
	addu	$8, $8, $9
	sb	$a1, 0($8)
	srl	$8, $a0, 17
	andi	$8, $8, 0x7F
	addiu	$8, $8, -0x3F
	bnez	$8, .Lw8_other
	srl	$9, $a0, 10
	andi	$9, $9, 0x7F
	addu	$9, $s6, $9
	lbu	$8, SPR_WCODE_OFF($9)
	bnez	$8, .Lw8_smc
	addiu	$s0, $s0, 8		/* $7E/$7F is always SLOW_ONE_CYCLE */
	jr	$ra
	nop
.Lw8_other:
	MEM_SPEED $a0, $10, $11
	jr	$ra
	addu	$s0, $s0, $10
.Lw8_smc:
	srl	$8, $a0, 13
	addiu	$8, $8, -0x3F0
	bnez	$8, .Lw8_smc_hi
	andi	$9, $a0, 0x1FFF
	srl	$8, $9, 8
	addu	$8, $s6, $8
	b	.Lw8_smc_lo
	lbu	$8, SPR_LWCODE_OFF($8)
.Lw8_smc_hi:
	sh	$a2, 0x0010($s6)
	srl	$a0, $a0, 10
	jal	ps2_jit_wram_write_hit
	andi	$a0, $a0, 0x7F
	j	ps2_jit_exit
	nop

.Lw8_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sh	$a2, 0x0010($s6)
	sw	$s0, 0x0044($s6)
	jal	ps2_jit_io_w8
	nop
	lw	$s0, 0x0044($s6)
	lw	$8, 0x007C($s6)
	lw	$9, 0x00B4($s6)
	slt	$at, $8, $9
	movn	$9, $8, $at
	move	$s1, $9
	bnez	$v0, .Lw_bail
	nop
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

.Lw_bail:
	addiu	$sp, $sp, 32
	j	ps2_jit_exit
	nop

/* void ps2_jit_mem_w16(uint32 addr=$a0, uint32 val=$a1, uint32 next_pcw=$a2, uint32 wrap_order=$a3) */
	.globl ps2_jit_mem_w16
	.align 4
ps2_jit_mem_w16:
	lui	$8, 0x0040
	ori	$8, $8, 0xE000
	and	$8, $a0, $8
	bnez	$8, .Lw16_map
	andi	$9, $a0, 0x1FFF
	sltiu	$at, $9, 0x1FFF
	beqz	$at, .Lw16_map
	addu	$9, $s6, $9
	sb	$a1, SPR_WRAM_OFF($9)
	srl	$8, $a1, 8
	sb	$8, (SPR_WRAM_OFF + 1)($9)
	jr	$ra
	addiu	$s0, $s0, 16		/* SLOW_ONE_CYCLE * 2 */

/* Low-WRAM-guarded variant used only when low_wram_code_armed is true. */
	.globl ps2_jit_mem_w16_lw
	.align 4
ps2_jit_mem_w16_lw:
	lui	$8, 0x0040
	ori	$8, $8, 0xE000
	and	$8, $a0, $8
	bnez	$8, .Lw16_map
	andi	$9, $a0, 0x1FFF
	sltiu	$at, $9, 0x1FFF
	beqz	$at, .Lw16_map
	addu	$10, $s6, $9
	sb	$a1, SPR_WRAM_OFF($10)
	srl	$8, $a1, 8
	sb	$8, (SPR_WRAM_OFF + 1)($10)
	srl	$8, $9, 8
	addu	$8, $s6, $8
	lbu	$8, SPR_LWCODE_OFF($8)
	addiu	$10, $9, 1
	srl	$10, $10, 8
	addu	$10, $s6, $10
	lbu	$11, SPR_LWCODE_OFF($10)
	or	$8, $8, $11
	bnez	$8, .Lw16_smc_lo
	addiu	$s0, $s0, 16		/* SLOW_ONE_CYCLE * 2 */
	jr	$ra
	nop
.Lw16_smc_lo:
	srl	$8, $9, 8
	addu	$8, $s6, $8
	lbu	$8, SPR_LWCODE_OFF($8)
	srl	$10, $9, 5
	andi	$10, $10, 7
	srlv	$8, $8, $10
	addiu	$11, $9, 1
	srl	$10, $11, 8
	addu	$10, $s6, $10
	lbu	$10, SPR_LWCODE_OFF($10)
	srl	$11, $11, 5
	andi	$11, $11, 7
	srlv	$10, $10, $11
	or	$8, $8, $10
	andi	$8, $8, 1
	beqz	$8, .Lw16_smc_lo_ret
	nop
	sh	$a2, 0x0010($s6)
	jal	ps2_jit_wram_write_hit_addr16
	move	$a0, $9
	j	ps2_jit_exit
	nop
.Lw16_smc_lo_ret:
	jr	$ra
	nop

.Lw16_map:
	andi	$11, $a0, 0x0FFF
	li	$10, 0x0FFF
	beq	$11, $10, .Lw16_slow
	nop

	srl	$8, $a0, 12
	andi	$8, $8, 0xFFF
	sll	$8, $8, 2
	lw	$9, SPR_WMAP_OFF($s6)
	addu	$9, $9, $8
	lw	$8, 0($9)
	sltiu	$at, $8, MAP_LAST
	bnez	$at, .Lw16_slow
	andi	$9, $a0, 0xFFFF
	addu	$8, $8, $9
	sb	$a1, 0($8)
	srl	$9, $a1, 8
	sb	$9, 1($8)
	srl	$8, $a0, 17
	andi	$8, $8, 0x7F
	addiu	$8, $8, -0x3F
	bnez	$8, .Lw16_other
	srl	$9, $a0, 10
	andi	$9, $9, 0x7F
	addu	$9, $s6, $9
	lbu	$8, SPR_WCODE_OFF($9)
	addiu	$10, $a0, 1
	srl	$10, $10, 10
	andi	$10, $10, 0x7F
	addu	$10, $s6, $10
	lbu	$11, SPR_WCODE_OFF($10)
	or	$8, $8, $11
	bnez	$8, .Lw16_smc
	addiu	$s0, $s0, 16		/* $7E/$7F is always SLOW_ONE_CYCLE * 2 */
	jr	$ra
	nop
.Lw16_other:
	MEM_SPEED $a0, $10, $11
	sll	$10, $10, 1
	jr	$ra
	addu	$s0, $s0, $10
.Lw16_smc:
	srl	$8, $a0, 13
	addiu	$8, $8, -0x3F0
	beqz	$8, .Lw16_smc_lo
	andi	$9, $a0, 0x1FFF
	sh	$a2, 0x0010($s6)
	jal	ps2_jit_wram_write_hit_addr16
	nop
	j	ps2_jit_exit
	nop

.Lw16_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sh	$a2, 0x0010($s6)
	sw	$s0, 0x0044($s6)
	move	$a2, $a3
	jal	ps2_jit_io_w16
	nop
	lw	$s0, 0x0044($s6)
	lw	$8, 0x007C($s6)
	lw	$9, 0x00B4($s6)
	slt	$at, $8, $9
	movn	$9, $8, $at
	move	$s1, $9
	bnez	$v0, .Lw_bail
	nop
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32
