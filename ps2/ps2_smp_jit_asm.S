/* R5900 assembly runtime for the SPC700 dynamic recompiler (ps2_smp_jit.cpp).
 *
 * Pinned registers while inside SPC700 JIT execution:
 *   $s0 = SMP::clock (int32, negative while running toward 0)
 *   $s1 = regs.B.a   (uint8, 0..255)
 *   $s2 = regs.x     (uint8, 0..255)
 *   $s3 = regs.B.y   (uint8, 0..255)
 *   $s4 = regs.sp    (uint8, 0..255)
 *   $s5 = regs.p     (uint8, N(7) V(6) P(5) B(4) H(3) I(2) Z(1) C(0))
 *   $s6 = apuram     (uint8 *, 64 KB base)
 *   $s7 = 0x70000000 (EE Scratchpad base)
 *
 * Scratchpad layout ($s7-relative, 0x1FC0..0x1FFF):
 *   0x1FC0  uint32[8]  256-bit compiled code-page bitmap (256 x 256 B pages)
 *   0x1FE0  uint16     smp.rd
 *   0x1FE2  uint16     smp.wr
 *   0x1FE4  uint16     smp.dp
 *   0x1FE6  uint16     smp.sp
 *   0x1FE8  uint16     smp.ya
 *   0x1FEA  uint16     smp.bit
 *   0x1FEC  uint32     smp.opcode_number
 *   0x1FF0  uint32     smp_key_hi (0x80000000 | (ipl_en << 17) | (dp_p << 16))
 *   0x1FF4  void *     &smp_sets[0][0]
 *   0x1FF8  int32      synced_clock
 *   0x1FFC  uint32     reserved
 */

#define SMP_SET_MASK     0x03FF /* 1024 sets x 4 ways */

#define SPR_SWCODE_OFF   0x1FC0
#define SPR_SRD_OFF      0x1FE0
#define SPR_SWR_OFF      0x1FE2
#define SPR_SDP_OFF      0x1FE4
#define SPR_SSP_OFF      0x1FE6
#define SPR_SYA_OFF      0x1FE8
#define SPR_SBIT_OFF     0x1FEA
#define SPR_SOPNUM_OFF   0x1FEC
#define SPR_SKEY_HI_OFF  0x1FF0
#define SPR_SHASH_OFF    0x1FF4

	.set noreorder
	.set noat
	.text

/* struct SmpJitRegs { int32 clock; uint16 pc; uint8 a, x, y, sp, psw, pad; };
 * void ps2_smp_jit_enter(void *code=$a0, uint8 *apuram=$a1, SmpJitRegs *r=$a2) */
	.globl ps2_smp_jit_enter
	.align 4
ps2_smp_jit_enter:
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
	sw	$a2, 8($sp)		/* save SmpJitRegs * */

	lw	$s0, 0($a2)		/* clock */
	lbu	$s1, 6($a2)		/* a */
	lbu	$s2, 7($a2)		/* x */
	lbu	$s3, 8($a2)		/* y */
	lbu	$s4, 9($a2)		/* sp */
	lbu	$s5, 10($a2)		/* psw */
	move	$s6, $a1		/* apuram */
	lui	$s7, 0x7000

	jr	$a0
	nop

/* Chain after P flag in $s5 changed (CLRP, SETP, POP PSW, RET1):
 * $a0 = target PC (uint16). Updates bit 16 of smp_key_hi, then chains. */
	.globl ps2_smp_jit_chain_psw
	.align 4
ps2_smp_jit_chain_psw:
	lw	$8, SPR_SKEY_HI_OFF($s7)
	lui	$9, 0xFFFE
	ori	$9, $9, 0xFFFF
	and	$8, $8, $9
	srl	$9, $s5, 5
	andi	$9, $9, 1
	sll	$9, $9, 16
	or	$8, $8, $9
	sw	$8, SPR_SKEY_HI_OFF($s7)

/* Dynamic block-to-block chain (RET, JMP [!abs+X], or P-changed edge):
 * $a0 = target PC (uint16), $s0 = updated clock. */
	.globl ps2_smp_jit_chain
	.align 4
ps2_smp_jit_chain:
	andi	$a0, $a0, 0xFFFF
	lw	$8, SPR_SKEY_HI_OFF($s7)
	or	$8, $8, $a0		/* full tag */

	srl	$9, $8, 10
	xor	$9, $9, $8
	andi	$9, $9, SMP_SET_MASK
	sll	$9, $9, 6		/* * 64 bytes per 4-way set */
	lw	$10, SPR_SHASH_OFF($s7)
	addu	$9, $10, $9

	lw	$11, 0($9)
	beq	$11, $8, .Lsmp_hit
	nop
	lw	$11, 16($9)
	beq	$11, $8, .Lsmp_hit1
	nop
	lw	$11, 32($9)
	beq	$11, $8, .Lsmp_hit2
	nop
	lw	$11, 48($9)
	bne	$11, $8, ps2_smp_jit_exit_pc
	addiu	$9, $9, 48
	b	.Lsmp_hit
	nop
.Lsmp_hit1:
	b	.Lsmp_hit
	addiu	$9, $9, 16
.Lsmp_hit2:
	addiu	$9, $9, 32
.Lsmp_hit:
	lw	$25, 4($9)		/* ent->code */
	lw	$10, 8($9)		/* ent->max_cyc */
	sltiu	$at, $10, 0x1000
	beqz	$at, ps2_smp_jit_exit_pc
	addu	$10, $s0, $10
	slt	$at, $10, $zero		/* clock + max_cyc < 0 ? */
	beqz	$at, ps2_smp_jit_exit_pc
	nop
	jr	$25
	nop

/* Lazy direct-block-link trampoline:
 *   $a0 = target_pc (uint16)
 *   $a1 = target_tag (uint32)
 *   $ra = &slot[4] */
	.globl ps2_smp_jit_link_tramp
	.align 4
ps2_smp_jit_link_tramp:
	addiu	$sp, $sp, -16
	sd	$ra, 8($sp)
	sw	$a0, 0($sp)
	addiu	$a0, $ra, -16		/* &slot[0] */
	jal	ps2_smp_jit_resolve_link
	nop
	lw	$a0, 0($sp)
	ld	$ra, 8($sp)
	addiu	$sp, $sp, 16
	beqz	$v0, ps2_smp_jit_exit_pc
	nop
	lw	$25, 4($v0)
	lw	$10, 8($v0)
	addu	$10, $s0, $10
	slt	$at, $10, $zero
	beqz	$at, ps2_smp_jit_exit_pc
	nop
	jr	$25
	nop

/* Exit SPC700 JIT: store $a0 (PC) and pinned registers back to SmpJitRegs. */
	.globl ps2_smp_jit_exit_pc
	.align 4
ps2_smp_jit_exit_pc:
	lw	$8, 8($sp)		/* SmpJitRegs * */
	sw	$s0, 0($8)		/* clock */
	sh	$a0, 4($8)		/* pc */
	sb	$s1, 6($8)		/* a */
	sb	$s2, 7($8)		/* x */
	sb	$s3, 8($8)		/* y */
	sb	$s4, 9($8)		/* sp */
	sb	$s5, 10($8)		/* psw */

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
 * Memory & Idle-Loop Helpers (preserve $12-$15 and $s0-$s8).
 * ===================================================================== */

/* uint8 ps2_smp_jit_r8(uint32 addr=$a0) -> $v0 ($s0 already includes +1 cyc) */
	.globl ps2_smp_jit_r8
	.align 4
ps2_smp_jit_r8:
	andi	$a0, $a0, 0xFFFF
	addiu	$8, $a0, -0x00F0
	sltiu	$at, $8, 0x0010
	bnez	$at, .Lsr8_slow
	sltiu	$at, $a0, 0xFFC0
	beqz	$at, .Lsr8_slow
	addu	$9, $s6, $a0
	jr	$ra
	lbu	$v0, 0($9)

.Lsr8_slow:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$12, 16($sp)
	sw	$13, 20($sp)
	jal	ps2_smp_io_r8
	move	$a1, $s0
	lw	$12, 16($sp)
	lw	$13, 20($sp)
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

/* void ps2_smp_jit_w8(uint32 addr=$a0, uint32 val=$a1, uint32 next_pc=$a2)
 * ($s0 already includes +1 cyc for the write). */
	.globl ps2_smp_jit_w8
	.align 4
ps2_smp_jit_w8:
	andi	$a0, $a0, 0xFFFF
	andi	$a1, $a1, 0xFF
	addiu	$8, $a0, -0x00F0
	sltiu	$at, $8, 0x0010
	bnez	$at, .Lsw8_mmio
	addu	$9, $s6, $a0
	sb	$a1, 0($9)
	srl	$8, $a0, 13
	sll	$8, $8, 2
	addu	$8, $s7, $8
	lw	$9, SPR_SWCODE_OFF($8)
	srl	$10, $a0, 8
	srlv	$9, $9, $10
	andi	$9, $9, 1
	bnez	$9, .Lsw8_smc
	nop
	jr	$ra
	nop

.Lsw8_mmio:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$12, 16($sp)
	sw	$a2, 20($sp)
	jal	ps2_smp_io_w8
	move	$a2, $s0
	lw	$12, 16($sp)
	lw	$a0, 20($sp)
	bnez	$v0, .Lsw8_bail
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

.Lsw8_bail:
	b	ps2_smp_jit_exit_pc
	addiu	$sp, $sp, 32

.Lsw8_smc:
	move	$12, $a2
	srl	$a0, $a0, 8
	jal	ps2_smp_jit_write_hit
	andi	$a0, $a0, 0xFF
	b	ps2_smp_jit_exit_pc
	move	$a0, $12

/* void ps2_smp_jit_rw8(uint32 addr=$a0, uint32 val=$a1, uint32 next_pc=$a2)
 * Dummy-reads destination at ($s0 - 1) if MMIO, then writes val at $s0. */
	.globl ps2_smp_jit_rw8
	.align 4
ps2_smp_jit_rw8:
	andi	$a0, $a0, 0xFFFF
	andi	$a1, $a1, 0xFF
	addiu	$8, $a0, -0x00F0
	sltiu	$at, $8, 0x0010
	bnez	$at, .Lsrw8_mmio
	addu	$9, $s6, $a0
	sb	$a1, 0($9)
	srl	$8, $a0, 13
	sll	$8, $8, 2
	addu	$8, $s7, $8
	lw	$9, SPR_SWCODE_OFF($8)
	srl	$10, $a0, 8
	srlv	$9, $9, $10
	andi	$9, $9, 1
	bnez	$9, .Lsw8_smc
	nop
	jr	$ra
	nop

.Lsrw8_mmio:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$12, 16($sp)
	sw	$a2, 20($sp)
	jal	ps2_smp_io_rw8
	move	$a2, $s0
	lw	$12, 16($sp)
	lw	$a0, 20($sp)
	bnez	$v0, .Lsw8_bail
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

/* Idle-loop skip helper for short backward polling branches:
 * $a0 = target_pc (uint16), $a1 = signed disp (int32).
 * Syncs registers + clock, calls ee_idle_check(disp), reloads $s0. */
	.globl ps2_smp_jit_idle
	.align 4
ps2_smp_jit_idle:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	lw	$a2, 40($sp)		/* SmpJitRegs * from enter's 8($sp + 32) */
	sw	$s0, 0($a2)
	sh	$a0, 4($a2)
	sb	$s1, 6($a2)
	sb	$s2, 7($a2)
	sb	$s3, 8($a2)
	sb	$s4, 9($a2)
	sb	$s5, 10($a2)
	jal	ps2_smp_io_idle
	nop
	move	$s0, $v0		/* updated SMP::clock */
	ld	$ra, 24($sp)
	jr	$ra
	addiu	$sp, $sp, 32

/* =====================================================================
 * Compact shared SPC700 ALU / Shift micro-helpers (always I$-resident).
 * $a0 = x (uint8), $v0 = y (uint8) -> $v0 = result (uint8), updates $s5.
 * Preserve $12-$15!
 * ===================================================================== */

	.globl ps2_smp_alg_adc
	.align 4
ps2_smp_alg_adc:
	andi	$8, $s5, 1
	addu	$9, $a0, $v0
	addu	$9, $9, $8
	andi	$s5, $s5, 0x34		/* keep P(5), B(4), I(2) */
	srl	$8, $9, 8
	or	$s5, $s5, $8
	andi	$10, $9, 0x80
	or	$s5, $s5, $10
	xor	$8, $a0, $v0
	xor	$10, $8, $9
	srl	$10, $10, 1
	andi	$10, $10, 0x08
	or	$s5, $s5, $10
	nor	$8, $8, $zero
	xor	$10, $a0, $9
	and	$8, $8, $10
	srl	$8, $8, 1
	andi	$8, $8, 0x40
	or	$s5, $s5, $8
	andi	$v0, $9, 0xFF
	sltiu	$8, $v0, 1
	sll	$8, $8, 1
	jr	$ra
	or	$s5, $s5, $8

	.globl ps2_smp_alg_sbc
	.align 4
ps2_smp_alg_sbc:
	andi	$8, $s5, 1
	subu	$9, $a0, $v0
	addu	$9, $9, $8
	addiu	$9, $9, -1
	andi	$s5, $s5, 0x34
	slt	$8, $9, $zero
	xori	$8, $8, 1
	or	$s5, $s5, $8
	andi	$10, $9, 0x80
	or	$s5, $s5, $10
	xor	$8, $a0, $v0
	xor	$10, $8, $9
	srl	$10, $10, 1
	xori	$10, $10, 0x08
	andi	$10, $10, 0x08
	or	$s5, $s5, $10
	xor	$10, $a0, $9
	and	$8, $8, $10
	srl	$8, $8, 1
	andi	$8, $8, 0x40
	or	$s5, $s5, $8
	andi	$v0, $9, 0xFF
	sltiu	$8, $v0, 1
	sll	$8, $8, 1
	jr	$ra
	or	$s5, $s5, $8

	.globl ps2_smp_alg_cmp
	.align 4
ps2_smp_alg_cmp:
	subu	$9, $a0, $v0
	andi	$s5, $s5, 0x7C		/* keep V, P, B, H, I */
	slt	$8, $9, $zero
	xori	$8, $8, 1
	or	$s5, $s5, $8
	andi	$10, $9, 0x80
	or	$s5, $s5, $10
	andi	$9, $9, 0xFF
	sltiu	$8, $9, 1
	sll	$8, $8, 1
	or	$s5, $s5, $8
	jr	$ra
	move	$v0, $a0

	.globl ps2_smp_alg_asl
	.align 4
ps2_smp_alg_asl:
	andi	$s5, $s5, 0x7C
	srl	$8, $v0, 7
	andi	$8, $8, 1
	or	$s5, $s5, $8
	sll	$v0, $v0, 1
	andi	$v0, $v0, 0xFF
	andi	$9, $v0, 0x80
	or	$s5, $s5, $9
	sltiu	$8, $v0, 1
	sll	$8, $8, 1
	jr	$ra
	or	$s5, $s5, $8

	.globl ps2_smp_alg_lsr
	.align 4
ps2_smp_alg_lsr:
	andi	$s5, $s5, 0x7C
	andi	$8, $v0, 1
	or	$s5, $s5, $8
	srl	$v0, $v0, 1
	sltiu	$8, $v0, 1
	sll	$8, $8, 1
	jr	$ra
	or	$s5, $s5, $8

	.globl ps2_smp_alg_rol
	.align 4
ps2_smp_alg_rol:
	andi	$9, $s5, 1
	andi	$s5, $s5, 0x7C
	srl	$8, $v0, 7
	andi	$8, $8, 1
	or	$s5, $s5, $8
	sll	$v0, $v0, 1
	or	$v0, $v0, $9
	andi	$v0, $v0, 0xFF
	andi	$9, $v0, 0x80
	or	$s5, $s5, $9
	sltiu	$8, $v0, 1
	sll	$8, $8, 1
	jr	$ra
	or	$s5, $s5, $8

	.globl ps2_smp_alg_ror
	.align 4
ps2_smp_alg_ror:
	andi	$9, $s5, 1
	sll	$9, $9, 7
	andi	$s5, $s5, 0x7C
	andi	$8, $v0, 1
	or	$s5, $s5, $8
	srl	$v0, $v0, 1
	or	$v0, $v0, $9
	andi	$9, $v0, 0x80
	or	$s5, $s5, $9
	sltiu	$8, $v0, 1
	sll	$8, $8, 1
	jr	$ra
	or	$s5, $s5, $8
