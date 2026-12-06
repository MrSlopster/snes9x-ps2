/* R5900 assembly runtime for the SA-1 65c816 dynamic recompiler (ps2_sa1_jit.cpp).
 *
 * Pinned registers while inside SA-1 JIT execution:
 *   $s0 = SA1.Cycles          (int32)
 *   $s1 = limit               (int32, S9xSA1MainLoop target cycles)
 *   $s2 = SA1Registers.A.W    (uint16, 0..0xFFFF)
 *   $s3 = SA1Registers.X.W    (uint16, 0..0xFFFF)
 *   $s4 = SA1Registers.Y.W    (uint16, 0..0xFFFF)
 *   $s5 = SA1Registers.S.W    (uint16, 0..0xFFFF)
 *   $s6 = 0x70000000          (EE Scratchpad base: SA1Registers @ 0x00E4, SA1OpenBus @ 0x00F8)
 *   $s7 = &SA1                (struct SSA1 *)
 *   $fp = Memory.FillRAM+0x3000 (uint8 *, 2 KB SA-1 I-RAM base)
 *
 * Stack frame of ps2_sa1_jit_enter (128 bytes, 16-byte aligned):
 *   0..15($sp)   o32 argument save area
 *   16($sp)      tag_hi (uint32)
 *   20($sp)      &sa1_sets[0][0] (void *)
 *   24($sp)      Memory.SRAM (uint8 *)
 *   28($sp)      jit temp0 (preserved across C helper calls)
 *   32($sp)      jit temp1 (preserved across C helper calls)
 *   40..112($sp) saved $s0..$s7, $fp, $ra (64-bit)
 */

#define SA1_SET_MASK     0x01FF /* 512 sets x 4 ways */

/* Scratchpad ($s6-relative) offsets for SA1Registers & SA1OpenBus */
#define SPR_SA1_DB       0x00E4
#define SPR_SA1_P        0x00E6
#define SPR_SA1_A        0x00E8
#define SPR_SA1_D        0x00EA
#define SPR_SA1_S        0x00EC
#define SPR_SA1_X        0x00EE
#define SPR_SA1_Y        0x00F0
#define SPR_SA1_PCW      0x00F4
#define SPR_SA1_PB       0x00F6
#define SPR_SA1_OPENBUS  0x00F8
#define SPR_SA1_IDLELIVE 0x00F9

/* struct SSA1 ($s7-relative) offsets */
#define SA1_OFF_CARRY     0x0008
#define SA1_OFF_ZERO      0x0009
#define SA1_OFF_NEG       0x000A
#define SA1_OFF_OV        0x000B
#define SA1_OFF_SHIFTEDPB 0x000C
#define SA1_OFF_SHIFTEDDB 0x0010
#define SA1_OFF_FLAGS     0x0014
#define SA1_OFF_CYCLES    0x0018
#define SA1_OFF_MAP       0x0068
#define SA1_OFF_WRITEMAP  0x4128
#define SA1_OFF_BWRAM     0x8128

/* CMemory map sentinel values (from memmap.h) */
#define MAP_PPU_VAL        1
#define MAP_LOROM_SRAM_VAL 2
#define MAP_HIROM_SRAM_VAL 4
#define MAP_SA1RAM_VAL        6
#define MAP_BWRAM_VAL         7
#define MAP_BWRAM_BITMAP_VAL  8
#define MAP_LAST_VAL          19

/* Offsets relative to (&SA1 + SA1_OFF_BWRAM) */
#define SA1_TAIL_ARITH_OP  0x18
#define SA1_TAIL_OP1       0x1C
#define SA1_TAIL_OP2       0x1E
#define SA1_TAIL_SUM_LO    0x20
#define SA1_TAIL_SUM_HI    0x24
#define SA1_TAIL_VBFMT     0x29

	.set noreorder
	.set noat
	.text

/* struct Sa1EnterArgs { void *sa1; int32 limit; uint32 tag_hi; void *sets; uint8 *iram; uint8 *sram; };
 * void ps2_sa1_jit_enter(void *code=$a0, Sa1EnterArgs *args=$a1) */
	.globl ps2_sa1_jit_enter
	.align 4
ps2_sa1_jit_enter:
	addiu	$sp, $sp, -128
	sd	$ra, 112($sp)
	sd	$fp, 104($sp)
	sd	$s7, 96($sp)
	sd	$s6, 88($sp)
	sd	$s5, 80($sp)
	sd	$s4, 72($sp)
	sd	$s3, 64($sp)
	sd	$s2, 56($sp)
	sd	$s1, 48($sp)
	sd	$s0, 40($sp)

	lw	$s7, 0($a1)		/* &SA1 */
	lw	$s1, 4($a1)		/* limit */
	lw	$8, 8($a1)		/* tag_hi */
	lw	$9, 12($a1)		/* sets */
	lw	$fp, 16($a1)		/* iram */
	lw	$10, 20($a1)		/* sram */
	sw	$8, 16($sp)
	sw	$9, 20($sp)
	sw	$10, 24($sp)

	lui	$s6, 0x7000
	lw	$s0, SA1_OFF_CYCLES($s7)
	lhu	$s2, SPR_SA1_A($s6)
	lhu	$s3, SPR_SA1_X($s6)
	lhu	$s4, SPR_SA1_Y($s6)
	lhu	$s5, SPR_SA1_S($s6)

	jr	$a0
	nop

/* Exit SA-1 JIT cleanly at PC=$a0 (uint16 in current bank; PB already updated if cross-bank). */
	.globl ps2_sa1_jit_exit_pc
	.align 4
ps2_sa1_jit_exit_pc:
	sh	$a0, SPR_SA1_PCW($s6)
	sw	$s0, SA1_OFF_CYCLES($s7)
	sh	$s2, SPR_SA1_A($s6)
	sh	$s3, SPR_SA1_X($s6)
	sh	$s4, SPR_SA1_Y($s6)
	sh	$s5, SPR_SA1_S($s6)

	ld	$s0, 40($sp)
	ld	$s1, 48($sp)
	ld	$s2, 56($sp)
	ld	$s3, 64($sp)
	ld	$s4, 72($sp)
	ld	$s5, 80($sp)
	ld	$s6, 88($sp)
	ld	$s7, 96($sp)
	ld	$fp, 104($sp)
	ld	$ra, 112($sp)
	jr	$ra
	addiu	$sp, $sp, 128

/* Dynamic block lookup & chain: $a0 = target_pc (uint16, same bank & flags as 16($sp)). */
	.globl ps2_sa1_jit_chain
	.align 4
ps2_sa1_jit_chain:
	andi	$a0, $a0, 0xFFFF
	lw	$8, 16($sp)		/* tag_hi */
	or	$8, $8, $a0		/* full tag */
	srl	$9, $8, 9
	xor	$9, $9, $8
	andi	$9, $9, SA1_SET_MASK
	sll	$9, $9, 6		/* * 64 bytes per 4-way set */
	lw	$10, 20($sp)		/* &sa1_sets[0][0] */
	addu	$9, $10, $9

	lw	$11, 0($9)
	beq	$11, $8, .Lsa1_hit
	nop
	lw	$11, 16($9)
	beq	$11, $8, .Lsa1_hit1
	nop
	lw	$11, 32($9)
	beq	$11, $8, .Lsa1_hit2
	nop
	lw	$11, 48($9)
	bne	$11, $8, ps2_sa1_jit_exit_pc
	addiu	$9, $9, 48
	b	.Lsa1_hit
	nop
.Lsa1_hit1:
	b	.Lsa1_hit
	addiu	$9, $9, 16
.Lsa1_hit2:
	addiu	$9, $9, 32
.Lsa1_hit:
	lw	$25, 4($9)		/* ent->code */
	lw	$10, 8($9)		/* ent->max_cyc */
	addu	$10, $s0, $10
	slt	$at, $10, $s1		/* SA1.Cycles + max_cyc < limit ? */
	beq	$at, $zero, ps2_sa1_jit_exit_pc
	nop
	jr	$25
	nop

/* Lazy direct-block-link trampoline:
 *   Called via:  jal ps2_sa1_jit_link_tramp; ori $a0, $zero, target_pc
 *   $ra - 8 points to the 2-word slot (patched to `j code; nop` if same-bank). */
	.globl ps2_sa1_jit_link_tramp
	.align 4
ps2_sa1_jit_link_tramp:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$a0, 16($sp)
	move	$a1, $a0		/* target_pc */
	addiu	$a0, $ra, -8		/* uint32 *slot */
	jal	ps2_sa1_jit_resolve_link
	lw	$a2, 48($sp)		/* tag_hi (16 + 32) */
	lw	$a0, 16($sp)
	ld	$ra, 24($sp)
	addiu	$sp, $sp, 32
	beq	$v0, $zero, ps2_sa1_jit_exit_pc
	nop
	jr	$v0
	nop

/* =====================================================================
 * SA-1 Memory Helpers (preserve $s0..$s7, $fp; update $s0 & SA1OpenBus).
 * ===================================================================== */

/* uint8 ps2_sa1_r8(uint32 addr24=$a0) -> $v0 */
	.globl ps2_sa1_r8
	.align 4
ps2_sa1_r8:
	lui	$8, 0x00FF
	ori	$8, $8, 0xFFFF
	and	$a0, $a0, $8
	srl	$9, $a0, 12		/* block = addr >> 12 */
	sll	$9, $9, 2
	addu	$9, $s7, $9
	lw	$10, SA1_OFF_MAP($9)
	sltiu	$at, $10, MAP_LAST_VAL
	bne	$at, $zero, .Lr8_special
	andi	$11, $a0, 0xFFFF
	addu	$10, $10, $11
	lbu	$v0, 0($10)
	addiu	$s0, $s0, 6		/* SA1.MemSpeed (ONE_CYCLE = 6) */
	jr	$ra
	sb	$v0, SPR_SA1_OPENBUS($s6)

.Lr8_special:
	ori	$at, $zero, MAP_PPU_VAL
	bne	$10, $at, .Lr8_not_ppu
	ori	$at, $zero, 0x230C
	bne	$11, $at, .Lr8_slow
	nop
	/* $230C: VLD read port (L) = Memory.FillRAM[0x230C] = -0x0CF4($fp) */
	lbu	$v0, -0x0CF4($fp)
	addiu	$s0, $s0, 6
	jr	$ra
	sb	$v0, SPR_SA1_OPENBUS($s6)

.Lr8_not_ppu:
	ori	$at, $zero, MAP_SA1RAM_VAL
	beq	$10, $at, .Lr8_sram
	ori	$at, $zero, MAP_LOROM_SRAM_VAL
	beq	$10, $at, .Lr8_sram
	ori	$at, $zero, MAP_HIROM_SRAM_VAL
	beq	$10, $at, .Lr8_sram
	ori	$at, $zero, MAP_BWRAM_VAL
	bne	$10, $at, .Lr8_slow
	nop
	/* MAP_BWRAM: SA1.BWRAM + (addr & 0x1FFF), +12 cycles */
	ori	$9, $zero, SA1_OFF_BWRAM
	addu	$9, $s7, $9
	lw	$10, 0($9)
	andi	$11, $a0, 0x1FFF
	addu	$10, $10, $11
	lbu	$v0, 0($10)
	addiu	$s0, $s0, 12		/* ONE_CYCLE * 2 */
	jr	$ra
	sb	$v0, SPR_SA1_OPENBUS($s6)

.Lr8_sram:
	/* Memory.SRAM + (addr & 0x3FFFF), +12 cycles */
	lw	$10, 24($sp)		/* Memory.SRAM */
	lui	$11, 0x0003
	ori	$11, $11, 0xFFFF
	and	$11, $a0, $11
	addu	$10, $10, $11
	lbu	$v0, 0($10)
	addiu	$s0, $s0, 12
	jr	$ra
	sb	$v0, SPR_SA1_OPENBUS($s6)

.Lr8_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$s0, SA1_OFF_CYCLES($s7)
	jal	ps2_sa1_io_r8
	nop
	lw	$s0, SA1_OFF_CYCLES($s7)
	sb	$v0, SPR_SA1_OPENBUS($s6)
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

/* uint16 ps2_sa1_r16(uint32 addr24=$a0, uint32 wrap=$a1) -> $v0
 * wrap: 0=WRAP_NONE, 1=WRAP_BANK, 2=WRAP_PAGE */
	.globl ps2_sa1_r16
	.align 4
ps2_sa1_r16:
	lui	$8, 0x00FF
	ori	$8, $8, 0xFFFF
	and	$a0, $a0, $8
	andi	$11, $a0, 0x0FFF
	sltiu	$at, $11, 0x0FFF
	beq	$at, $zero, .Lr16_slow	/* block boundary */
	nop
	beq	$a1, $zero, .Lr16_nowrap
	ori	$at, $zero, 2
	beq	$a1, $at, .Lr16_chkpage
	nop
	/* WRAP_BANK: check (addr & 0xFFFF) != 0xFFFF (already < 0xFFF mod 4096 => != 0xFFFF!) */
	b	.Lr16_nowrap
	nop
.Lr16_chkpage:
	andi	$11, $a0, 0xFF
	sltiu	$at, $11, 0xFF
	beq	$at, $zero, .Lr16_slow
	nop
.Lr16_nowrap:
	srl	$9, $a0, 12
	sll	$9, $9, 2
	addu	$9, $s7, $9
	lw	$10, SA1_OFF_MAP($9)
	sltiu	$at, $10, MAP_LAST_VAL
	bne	$at, $zero, .Lr16_special
	andi	$11, $a0, 0xFFFF
	addu	$10, $10, $11
	lbu	$v0, 0($10)
	lbu	$12, 1($10)
	sb	$v0, SPR_SA1_OPENBUS($s6)
	sll	$12, $12, 8
	addiu	$s0, $s0, 12		/* SA1.MemSpeedx2 (2 * ONE_CYCLE) */
	jr	$ra
	or	$v0, $v0, $12

.Lr16_special:
	ori	$at, $zero, MAP_PPU_VAL
	bne	$10, $at, .Lr16_not_ppu
	ori	$at, $zero, 0x2306
	bne	$11, $at, .Lr16_slow
	ori	$9, $zero, SA1_OFF_BWRAM
	/* $2306/$2307: arithmetic result low 16 bits = (uint16)SA1.sum */
	addu	$9, $s7, $9
	lhu	$v0, SA1_TAIL_SUM_LO($9)
	sb	$v0, SPR_SA1_OPENBUS($s6)
	jr	$ra
	addiu	$s0, $s0, 12

.Lr16_not_ppu:
	ori	$at, $zero, MAP_SA1RAM_VAL
	beq	$10, $at, .Lr16_sram
	ori	$at, $zero, MAP_LOROM_SRAM_VAL
	beq	$10, $at, .Lr16_sram
	ori	$at, $zero, MAP_HIROM_SRAM_VAL
	beq	$10, $at, .Lr16_sram
	ori	$at, $zero, MAP_BWRAM_VAL
	bne	$10, $at, .Lr16_slow
	nop
	ori	$9, $zero, SA1_OFF_BWRAM
	addu	$9, $s7, $9
	lw	$10, 0($9)
	andi	$11, $a0, 0x1FFF
	addu	$10, $10, $11
	lbu	$v0, 0($10)
	lbu	$12, 1($10)
	sb	$v0, SPR_SA1_OPENBUS($s6)
	sll	$12, $12, 8
	addiu	$s0, $s0, 24
	jr	$ra
	or	$v0, $v0, $12

.Lr16_sram:
	lw	$10, 24($sp)
	lui	$11, 0x0003
	ori	$11, $11, 0xFFFF
	and	$11, $a0, $11
	addu	$10, $10, $11
	lbu	$v0, 0($10)
	lbu	$12, 1($10)
	sb	$v0, SPR_SA1_OPENBUS($s6)
	sll	$12, $12, 8
	addiu	$s0, $s0, 24
	jr	$ra
	or	$v0, $v0, $12

.Lr16_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$s0, SA1_OFF_CYCLES($s7)
	jal	ps2_sa1_io_r16
	nop
	lw	$s0, SA1_OFF_CYCLES($s7)
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

/* void ps2_sa1_w8(uint32 addr24=$a0, uint32 byte=$a1, uint32 next_pc=$a2)
 * Sets SA1OpenBus = byte. If MAP_PPU triggers a ROM map reset or SA1.Flags,
 * exits JIT cleanly at next_pc ($a2). */
	.globl ps2_sa1_w8
	.align 4
ps2_sa1_w8:
	sb	$a1, SPR_SA1_OPENBUS($s6)
	lui	$8, 0x00FF
	ori	$8, $8, 0xFFFF
	and	$a0, $a0, $8
	srl	$9, $a0, 12
	sll	$9, $9, 2
	addu	$9, $s7, $9
	lw	$10, SA1_OFF_WRITEMAP($9)
	sltiu	$at, $10, MAP_LAST_VAL
	bne	$at, $zero, .Lw8_special
	andi	$11, $a0, 0xFFFF
	addu	$10, $10, $11
	jr	$ra
	sb	$a1, 0($10)

.Lw8_special:
	ori	$at, $zero, MAP_SA1RAM_VAL
	beq	$10, $at, .Lw8_sram
	ori	$at, $zero, MAP_LOROM_SRAM_VAL
	beq	$10, $at, .Lw8_sram
	ori	$at, $zero, MAP_HIROM_SRAM_VAL
	beq	$10, $at, .Lw8_sram
	ori	$at, $zero, MAP_BWRAM_VAL
	bne	$10, $at, .Lw8_chk_bmp
	nop
	ori	$9, $zero, SA1_OFF_BWRAM
	addu	$9, $s7, $9
	lw	$10, 0($9)
	andi	$11, $a0, 0x1FFF
	addu	$10, $10, $11
	jr	$ra
	sb	$a1, 0($10)

.Lw8_chk_bmp:
	ori	$at, $zero, MAP_BWRAM_BITMAP_VAL
	bne	$10, $at, .Lw8_slow
	ori	$9, $zero, SA1_OFF_BWRAM
	addu	$9, $s7, $9
	lbu	$8, SA1_TAIL_VBFMT($9)
	ori	$at, $zero, 2
	beq	$8, $at, .Lw8_slow
	lw	$10, 24($sp)		/* Memory.SRAM */
	/* 4bpp virtual bitmap: SRAM[(addr >> 1) & 0x3FFFF], nibble (addr & 1) << 2 */
	srl	$11, $a0, 1
	lui	$8, 0x0003
	ori	$8, $8, 0xFFFF
	and	$11, $11, $8
	addu	$10, $10, $11
	andi	$12, $a0, 1
	sll	$12, $12, 2
	ori	$8, $zero, 15
	sllv	$8, $8, $12
	nor	$8, $8, $zero
	andi	$9, $a1, 15
	sllv	$9, $9, $12
	lbu	$11, 0($10)
	and	$11, $11, $8
	or	$11, $11, $9
	jr	$ra
	sb	$11, 0($10)

.Lw8_sram:
	lw	$10, 24($sp)
	lui	$11, 0x0003
	ori	$11, $11, 0xFFFF
	and	$11, $a0, $11
	addu	$10, $10, $11
	jr	$ra
	sb	$a1, 0($10)

.Lw8_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$a2, 16($sp)		/* save next_pc */
	sw	$s0, SA1_OFF_CYCLES($s7)
	jal	ps2_sa1_io_w8
	nop
	lw	$s0, SA1_OFF_CYCLES($s7)
	lw	$a0, 16($sp)		/* next_pc in case abort */
	ld	$ra, 24($sp)
	addiu	$sp, $sp, 32
	bne	$v0, $zero, ps2_sa1_jit_exit_pc
	nop
	jr	$ra
	nop

/* void ps2_sa1_w16(uint32 addr24=$a0, uint32 word=$a1, uint32 wrap_ord=$a2, uint32 next_pc=$a3)
 * wrap_ord: low 2 bits = wrap (0=NONE,1=BANK,2=PAGE), bit 2 = write_order (0=01, 1=10).
 * Sets SA1OpenBus = (write_order ? lo : hi). */
	.globl ps2_sa1_w16
	.align 4
ps2_sa1_w16:
	andi	$8, $a2, 4
	bne	$8, $zero, .Lw16_ob_lo
	srl	$9, $a1, 8
	b	.Lw16_ob_set
	sb	$9, SPR_SA1_OPENBUS($s6)
.Lw16_ob_lo:
	sb	$a1, SPR_SA1_OPENBUS($s6)
.Lw16_ob_set:
	lui	$8, 0x00FF
	ori	$8, $8, 0xFFFF
	and	$a0, $a0, $8
	andi	$11, $a0, 0x0FFF
	sltiu	$at, $11, 0x0FFF
	beq	$at, $zero, .Lw16_slow
	andi	$8, $a2, 3
	ori	$at, $zero, 2
	bne	$8, $at, .Lw16_nowrap
	nop
	andi	$11, $a0, 0xFF
	sltiu	$at, $11, 0xFF
	beq	$at, $zero, .Lw16_slow
	nop
.Lw16_nowrap:
	srl	$9, $a0, 12
	sll	$9, $9, 2
	addu	$9, $s7, $9
	lw	$10, SA1_OFF_WRITEMAP($9)
	sltiu	$at, $10, MAP_LAST_VAL
	bne	$at, $zero, .Lw16_special
	andi	$11, $a0, 0xFFFF
	addu	$10, $10, $11
	sb	$a1, 0($10)
	srl	$12, $a1, 8
	jr	$ra
	sb	$12, 1($10)

.Lw16_special:
	ori	$at, $zero, MAP_PPU_VAL
	bne	$10, $at, .Lw16_not_ppu
	nop
	bne	$a2, $zero, .Lw16_slow	/* only WRAP_NONE + WRITE_01 */
	ori	$at, $zero, 0x2251
	beq	$11, $at, .Lw16_2251
	ori	$at, $zero, 0x2253
	bne	$11, $at, .Lw16_slow
	ori	$9, $zero, SA1_OFF_BWRAM
	/* $2253/$2254: MB -> trigger HW signed 16x16 mul when arithmetic_op == 0 */
	addu	$9, $s7, $9
	lw	$12, SA1_TAIL_ARITH_OP($9)
	bne	$12, $zero, .Lw16_slow
	srl	$10, $a1, 8
	sb	$a1, -0x0DAD($fp)
	sb	$10, -0x0DAC($fp)
	lh	$8, SA1_TAIL_OP1($9)	/* (int16)SA1.op1 */
	sll	$11, $a1, 16
	sra	$11, $11, 16		/* (int16)word */
	mult	$8, $11
	mflo	$8
	sra	$11, $8, 31		/* sign-extend 32->64 to match C uint64 sum */
	sw	$8, SA1_TAIL_SUM_LO($9)
	sw	$11, SA1_TAIL_SUM_HI($9)
	jr	$ra
	sh	$zero, SA1_TAIL_OP2($9)

.Lw16_2251:
	/* $2251/$2252: MA -> SA1.op1 = word */
	ori	$9, $zero, SA1_OFF_BWRAM
	addu	$9, $s7, $9
	sb	$a1, -0x0DAF($fp)
	srl	$10, $a1, 8
	sb	$10, -0x0DAE($fp)
	jr	$ra
	sh	$a1, SA1_TAIL_OP1($9)

.Lw16_not_ppu:
	ori	$at, $zero, MAP_SA1RAM_VAL
	beq	$10, $at, .Lw16_sram
	ori	$at, $zero, MAP_LOROM_SRAM_VAL
	beq	$10, $at, .Lw16_sram
	ori	$at, $zero, MAP_HIROM_SRAM_VAL
	beq	$10, $at, .Lw16_sram
	ori	$at, $zero, MAP_BWRAM_VAL
	bne	$10, $at, .Lw16_slow
	nop
	ori	$9, $zero, SA1_OFF_BWRAM
	addu	$9, $s7, $9
	lw	$10, 0($9)
	andi	$11, $a0, 0x1FFF
	addu	$10, $10, $11
	sb	$a1, 0($10)
	srl	$12, $a1, 8
	jr	$ra
	sb	$12, 1($10)

.Lw16_sram:
	lw	$10, 24($sp)
	lui	$11, 0x0003
	ori	$11, $11, 0xFFFF
	and	$11, $a0, $11
	addu	$10, $10, $11
	sb	$a1, 0($10)
	srl	$12, $a1, 8
	jr	$ra
	sb	$12, 1($10)

.Lw16_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$a3, 16($sp)		/* save next_pc */
	sw	$s0, SA1_OFF_CYCLES($s7)
	jal	ps2_sa1_io_w16
	nop
	lw	$s0, SA1_OFF_CYCLES($s7)
	lw	$a0, 16($sp)
	ld	$ra, 24($sp)
	addiu	$sp, $sp, 32
	bne	$v0, $zero, ps2_sa1_jit_exit_pc
	nop
	jr	$ra
	nop
