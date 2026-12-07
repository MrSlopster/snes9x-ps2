/* R5900 assembly runtime for the SuperFX GSU dynamic recompiler (ps2_gsu_jit.cpp).
 *
 * Pinned registers while inside GSU JIT execution:
 *   $s0 = &GSU               (struct FxRegs_s *)
 *   $s1 = cycles_rem         (int32, remaining master cycles = budget - cycles)
 *   $s2 = vSign              (bit 15 is sign)
 *   $s3 = vZero              (low 16 bits == 0 means Z=1)
 *   $s4 = vCarry             (0 or 1)
 *   $s5 = GSU.pvRamBank      (uint8 *)
 *   $s6 = GSU.pvRomBank      (uint8 *)
 *   $s7 = vOverflow          (int32; (uint32)(vOverflow + 0x8000) >= 0x10000 => OV=1)
 *   $fp = gsu_tag_hi         (uint32: (cached<<27)|(mode<<25)|(ms0<<24)|(cs<<23)|(bank<<16))
 *
 * Stack frame of ps2_gsu_jit_enter (112 bytes, 16-byte aligned):
 *   0..15($sp)  o32 argument save area for C helper calls
 *   16($sp)     budget (uint32)
 *   20($sp)     &gsu_sets[0][0] (void *)
 *   24($sp)     int *out_clean
 *   32..104($sp) saved $s0..$s7, $fp, $ra (64-bit)
 */

#define GSU_SET_MASK       0x0FFF /* 4096 sets x 4 ways */

#define OFF_R0             0x000
#define OFF_R1             0x004
#define OFF_R2             0x008
#define OFF_R15            0x03C
#define OFF_COLOR          0x040
#define OFF_POR            0x044
#define OFF_STATUS         0x048
#define OFF_CBR            0x058
#define OFF_PIPE           0x06D
#define OFF_SIGN           0x074
#define OFF_ZERO           0x078
#define OFF_CARRY          0x07C
#define OFF_OV             0x080
#define OFF_APVSCREEN      0x0B8
#define OFF_X              0x138
#define OFF_SCREENHEIGHT   0x1B8
#define OFF_PVRAMBANK      0x1D0
#define OFF_PVROMBANK      0x1D4
#define OFF_PVPRGBANK      0x1D8
#define OFF_BCACHEACTIVE   0x5EC
#define OFF_CYCLES         0x804
#define OFF_CACHEMASK      0x808
#define OFF_COSTCACHE      0x80C
#define OFF_COSTMEM        0x810

	.set noreorder
	.set noat
	.text

/* uint32 ps2_gsu_jit_enter(void *code=$a0, uint32 cycles_rem=$a1, uint32 tag_hi=$a2,
 *                          void *sets=$a3, uint32 budget=16($sp), int *out_clean=20($sp))
 * Actually pass a tiny GsuEnterArgs * in $a1 so we stay in 4 register args!
 * struct GsuEnterArgs { void *gsu; uint32 budget; uint32 cycles_rem; uint32 tag_hi; void *sets; int *out_clean; };
 * void ps2_gsu_jit_enter(void *code=$a0, GsuEnterArgs *args=$a1) */
	.globl ps2_gsu_jit_enter
	.align 4
ps2_gsu_jit_enter:
	addiu	$sp, $sp, -112
	sd	$ra, 104($sp)
	sd	$fp, 96($sp)
	sd	$s7, 88($sp)
	sd	$s6, 80($sp)
	sd	$s5, 72($sp)
	sd	$s4, 64($sp)
	sd	$s3, 56($sp)
	sd	$s2, 48($sp)
	sd	$s1, 40($sp)
	sd	$s0, 32($sp)

	lw	$s0, 0($a1)		/* &GSU */
	lw	$8, 4($a1)		/* budget */
	lw	$s1, 8($a1)		/* cycles_rem */
	lw	$fp, 12($a1)		/* tag_hi */
	lw	$9, 16($a1)		/* sets */
	lw	$10, 20($a1)		/* out_clean */
	sw	$8, 16($sp)
	sw	$9, 20($sp)
	sw	$10, 24($sp)

	lw	$s2, OFF_SIGN($s0)
	lw	$s3, OFF_ZERO($s0)
	lw	$s4, OFF_CARRY($s0)
	lw	$s5, OFF_PVRAMBANK($s0)
	lw	$s6, OFF_PVROMBANK($s0)
	lw	$s7, OFF_OV($s0)

	jr	$a0
	nop

/* Clean exit at non-delay-slot instruction target_pc ($a0 = uint16 target_pc).
 * Sets R15 = (target_pc + 1) & 0xFFFF, vPipe = pvPrgBank[target_pc], *out_clean = 1. */
	.globl ps2_gsu_jit_exit_pc
	.align 4
ps2_gsu_jit_exit_pc:
	andi	$a0, $a0, 0xFFFF
	addiu	$8, $a0, 1
	andi	$8, $8, 0xFFFF
	sw	$8, OFF_R15($s0)
	lw	$9, OFF_PVPRGBANK($s0)
	addu	$9, $9, $a0
	lbu	$10, 0($9)
	sb	$10, OFF_PIPE($s0)
	lw	$11, 24($sp)		/* out_clean */
	ori	$12, $zero, 1
	b	.Lgsu_exit_common
	sw	$12, 0($11)

/* Raw exit: caller already set avReg[15] and vPipe (e.g. STOP or delay-slot exit).
 * Sets *out_clean = 0. */
	.globl ps2_gsu_jit_exit_raw
	.align 4
ps2_gsu_jit_exit_raw:
	lw	$11, 24($sp)		/* out_clean */
	sw	$zero, 0($11)
.Lgsu_exit_common:
	sw	$s2, OFF_SIGN($s0)
	sw	$s3, OFF_ZERO($s0)
	sw	$s4, OFF_CARRY($s0)
	sw	$s7, OFF_OV($s0)
	lw	$8, 16($sp)		/* budget */
	subu	$8, $8, $s1		/* cycles = budget - cycles_rem */
	sw	$8, OFF_CYCLES($s0)

	ld	$s0, 32($sp)
	ld	$s1, 40($sp)
	ld	$s2, 48($sp)
	ld	$s3, 56($sp)
	ld	$s4, 64($sp)
	ld	$s5, 72($sp)
	ld	$s6, 80($sp)
	ld	$s7, 88($sp)
	ld	$fp, 96($sp)
	ld	$ra, 104($sp)
	jr	$ra
	addiu	$sp, $sp, 112

/* Leaf check: does fetching $a0 (target_pc, uint16) match the current cached
 * mode in $fp (and if cached, is its cache line loaded in vCacheMask)?
 * Preserves $a0, $s0..$s7, $fp; clobbers $8..$11, $at; returns $v0 = 1 (ok) or 0. */
	.globl ps2_gsu_jit_check_target
	.align 4
ps2_gsu_jit_check_target:
	andi	$a0, $a0, 0xFFFF
	lui	$8, 0x0800		/* bit 27 = cached */
	and	$8, $fp, $8
	beq	$8, $zero, .Lchk_unc
	lw	$9, OFF_CBR($s0)
	lbu	$10, OFF_BCACHEACTIVE($s0)
	beq	$10, $zero, .Lchk_no
	subu	$10, $a0, $9
	andi	$10, $10, 0xFFFF
	sltiu	$at, $10, 512
	beq	$at, $zero, .Lchk_no
	srl	$10, $10, 4
	lw	$11, OFF_CACHEMASK($s0)
	srlv	$11, $11, $10
	jr	$ra
	andi	$v0, $11, 1
.Lchk_unc:
	lbu	$10, OFF_BCACHEACTIVE($s0)
	beq	$10, $zero, .Lchk_yes
	subu	$10, $a0, $9
	andi	$10, $10, 0xFFFF
	sltiu	$at, $10, 512
	bne	$at, $zero, .Lchk_no
	nop
.Lchk_yes:
	jr	$ra
	ori	$v0, $zero, 1
.Lchk_no:
	jr	$ra
	move	$v0, $zero

/* Dynamic chain after a branch/jump whose delay slot is NOP (0x01):
 *   $a0 = target_pc (uint16)
 * Checks whether fetching target_pc matches the current cached/uncached mode in $fp
 * (and if cached, whether target_pc's cache line is already loaded in vCacheMask),
 * AND whether cycles_rem > f_cost.
 * If yes: subtracts f_cost from $s1 and falls through to ps2_gsu_jit_chain($a0).
 * If no:  sets avReg[15] = target_pc, vPipe = 0x01 (NOP), and exits via ps2_gsu_jit_exit_raw
 *         so ee_fx_run executes the NOP + cold cache fill/boundary fetch exact to the cycle! */
	.globl ps2_gsu_jit_chain_nop
	.align 4
ps2_gsu_jit_chain_nop:
	andi	$a0, $a0, 0xFFFF
	lui	$8, 0x0800		/* bit 27 = cached */
	and	$8, $fp, $8
	beq	$8, $zero, .Lnop_uncached
	lw	$9, OFF_CBR($s0)
	/* Cached mode: need bCacheActive != 0, (target - cbr) & 0xFFFF < 512,
	 * cache_mask bit set, and cycles_rem > cost_cache. */
	lbu	$10, OFF_BCACHEACTIVE($s0)
	beq	$10, $zero, .Lnop_fallback
	subu	$10, $a0, $9
	andi	$10, $10, 0xFFFF
	sltiu	$at, $10, 512
	beq	$at, $zero, .Lnop_fallback
	srl	$10, $10, 4		/* line index 0..31 */
	lw	$11, OFF_CACHEMASK($s0)
	srlv	$11, $11, $10
	andi	$11, $11, 1
	beq	$11, $zero, .Lnop_fallback
	lw	$12, OFF_COSTCACHE($s0)
	slt	$at, $12, $s1		/* cost_cache < cycles_rem? (so cycles + cost_cache < budget) */
	beq	$at, $zero, .Lnop_fallback
	nop
	b	ps2_gsu_jit_chain
	subu	$s1, $s1, $12		/* consume NOP's fetch of target_pc */

.Lnop_uncached:
	/* Uncached mode: need bCacheActive == 0 OR (target - cbr) & 0xFFFF >= 512,
	 * and cycles_rem > cost_mem. */
	lbu	$10, OFF_BCACHEACTIVE($s0)
	beq	$10, $zero, .Lnop_unc_ok
	subu	$10, $a0, $9
	andi	$10, $10, 0xFFFF
	sltiu	$at, $10, 512
	bne	$at, $zero, .Lnop_fallback
	nop
.Lnop_unc_ok:
	lw	$12, OFF_COSTMEM($s0)
	slt	$at, $12, $s1
	beq	$at, $zero, .Lnop_fallback
	nop
	b	ps2_gsu_jit_chain
	subu	$s1, $s1, $12

.Lnop_fallback:
	/* Exit cleanly right BEFORE executing the NOP delay slot! */
	sw	$a0, OFF_R15($s0)
	ori	$8, $zero, 1
	b	ps2_gsu_jit_exit_raw
	sb	$8, OFF_PIPE($s0)

/* Dynamic block lookup & chain: $a0 = target_pc (uint16).
 * Looks up ($fp | $a0) in the 512x4 block cache. If hit, jumps to ent->code
 * (whose own prologue verifies cycles_rem and cache_mask); else exits cleanly at $a0. */
	.globl ps2_gsu_jit_chain
	.align 4
ps2_gsu_jit_chain:
	andi	$a0, $a0, 0xFFFF
	or	$8, $fp, $a0		/* full tag */
	srl	$9, $8, 11
	srl	$10, $8, 20
	xor	$9, $9, $8
	xor	$9, $9, $10
	andi	$9, $9, GSU_SET_MASK
	sll	$9, $9, 6		/* * 64 bytes per 4-way set */
	lw	$10, 20($sp)		/* &gsu_sets[0][0] */
	addu	$9, $10, $9

	lw	$11, 0($9)
	beq	$11, $8, .Lgsu_hit
	nop
	lw	$11, 16($9)
	beq	$11, $8, .Lgsu_hit1
	nop
	lw	$11, 32($9)
	beq	$11, $8, .Lgsu_hit2
	nop
	lw	$11, 48($9)
	bne	$11, $8, ps2_gsu_jit_exit_pc
	addiu	$9, $9, 48
	b	.Lgsu_hit
	nop
.Lgsu_hit1:
	b	.Lgsu_hit
	addiu	$9, $9, 16
.Lgsu_hit2:
	addiu	$9, $9, 32
.Lgsu_hit:
	lw	$25, 4($9)		/* ent->code */
	lui	$10, 0x1000		/* bit 28 = cache_active */
	and	$10, $fp, $10
	beq	$10, $zero, .Lgsu_go
	lw	$11, 8($9)		/* ent->meta (0 for GSU_REJECT -> nlines=0) */
	andi	$10, $11, 0x0FFF	/* min_line */
	srl	$12, $a0, 4		/* target_pc >> 4 */
	bne	$10, $12, .Lgsu_go
	srl	$11, $11, 12
	andi	$11, $11, 0xFF		/* nlines */
	addiu	$11, $11, -1
	bne	$11, $zero, .Lgsu_go
	nop
	addiu	$25, $25, 48		/* skip 12-word inline cache check! */
.Lgsu_go:
	jr	$25
	nop

/* Lazy direct-block-link trampolines:
 *   Called via:  jal ps2_gsu_jit_link_tramp[_chk]; ori $a0, $zero, target_pc
 *   So $ra - 8 points to the `jal` instruction to patch into `j target_code; nop`.
 *   _chk passes line_verified=1 so 1-line targets jump past their cache check! */
	.globl ps2_gsu_jit_link_tramp_chk
	.align 4
ps2_gsu_jit_link_tramp_chk:
	b	.Llink_tramp_common
	ori	$a3, $zero, 1

	.globl ps2_gsu_jit_link_tramp
	.align 4
ps2_gsu_jit_link_tramp:
	move	$a3, $zero
.Llink_tramp_common:
	addiu	$sp, $sp, -32
	sd	$ra, 24($sp)
	sw	$a0, 16($sp)		/* save target_pc */
	move	$a1, $a0		/* arg1 = target_pc */
	addiu	$a0, $ra, -8		/* arg0 = uint32 *slot */
	jal	ps2_gsu_jit_resolve_link
	move	$a2, $fp		/* arg2 = tag_hi */
	lw	$a0, 16($sp)
	ld	$ra, 24($sp)
	addiu	$sp, $sp, 32
	beq	$v0, $zero, ps2_gsu_jit_exit_pc
	nop
	jr	$v0
	nop

/* =====================================================================
 * Leaf Assembly PLOT Helpers (NO stack frame, preserve $s0..$s7, $fp).
 * Match fxinst.cpp ee_fx_run PLOT (modes 0, 1/2, 3) bit-for-bit.
 * Caller already incremented cycles and R15.
 * ===================================================================== */

	.section .rodata
	.align 6
.Lgsu_plot_pmask:
	.half	0x0000, 0x00FF, 0xFF00, 0xFFFF
	.align 6
.Lgsu_plot_pmask4:
	.word	0x00000000, 0x000000FF, 0x0000FF00, 0x0000FFFF
	.word	0x00FF0000, 0x00FF00FF, 0x00FFFF00, 0x00FFFFFF
	.word	0xFF000000, 0xFF0000FF, 0xFF00FF00, 0xFF00FFFF
	.word	0xFFFF0000, 0xFFFF00FF, 0xFFFFFF00, 0xFFFFFFFF

	.text

/* Mode 0 (2bpp, 4 colors) */
	.globl ps2_gsu_plot_mode0
	.align 4
ps2_gsu_plot_mode0:
	lw	$8, OFF_R1($s0)	/* R1 */
	lw	$9, OFF_R2($s0)	/* R2 */
	addiu	$10, $8, 1
	sw	$10, OFF_R1($s0)	/* R1++ */
	andi	$8, $8, 0xFF		/* x */
	andi	$9, $9, 0xFF		/* y */
	lw	$11, OFF_SCREENHEIGHT($s0)
	sltu	$at, $9, $11
	beq	$at, $zero, .Lplot_done
	lw	$12, OFF_POR($s0)	/* por */
	lw	$13, OFF_COLOR($s0)	/* vColorReg */
	andi	$14, $12, 1		/* PLOT_TRANSPARENT */
	bne	$14, $zero, .Lp0_col
	andi	$14, $13, 0x0F
	beq	$14, $zero, .Lplot_done
	nop
.Lp0_col:
	andi	$14, $12, 2		/* PLOT_DITHER */
	beq	$14, $zero, .Lp0_addr
	xor	$15, $8, $9
	andi	$15, $15, 1
	beq	$15, $zero, .Lp0_addr
	nop
	srl	$13, $13, 4
.Lp0_addr:
	srl	$10, $9, 3		/* y >> 3 */
	sll	$10, $10, 2
	addu	$10, $s0, $10
	lw	$11, OFF_APVSCREEN($10)
	srl	$10, $8, 3		/* x >> 3 */
	sll	$10, $10, 2
	addu	$10, $s0, $10
	lw	$12, OFF_X($10)
	addu	$11, $11, $12
	andi	$9, $9, 7
	sll	$9, $9, 1
	addu	$11, $11, $9		/* a16 */

	andi	$8, $8, 7
	ori	$14, $zero, 0x8080
	srlv	$14, $14, $8		/* m */
	nor	$15, $14, $zero		/* ~m */
	lui	$24, %hi(.Lgsu_plot_pmask)
	addiu	$24, $24, %lo(.Lgsu_plot_pmask)

	andi	$25, $13, 3
	sll	$25, $25, 1
	addu	$25, $24, $25
	lhu	$25, 0($25)
	lhu	$10, 0($11)
	and	$10, $10, $15
	and	$25, $25, $14
	or	$10, $10, $25
	jr	$ra
	sh	$10, 0($11)

/* Mode 1 & 2 (4bpp, 16 colors) */
	.globl ps2_gsu_plot_mode1
	.align 4
ps2_gsu_plot_mode1:
	lw	$8, OFF_R1($s0)		/* R1 */
	lui	$24, %hi(.Lgsu_plot_pmask4)
	lw	$9, OFF_R2($s0)		/* R2 */
	addiu	$24, $24, %lo(.Lgsu_plot_pmask4)
	lw	$12, OFF_POR($s0)	/* POR */
	addiu	$10, $8, 1
	lw	$13, OFF_COLOR($s0)	/* COLOR */
	andi	$8, $8, 0xFF		/* x */
	sw	$10, OFF_R1($s0)	/* R1++ */
	andi	$14, $12, 3		/* PLOT_TRANSPARENT | PLOT_DITHER */
	lw	$11, OFF_SCREENHEIGHT($s0)
	bne	$14, $zero, .Lp1_por_slow
	andi	$15, $13, 0x0F		/* c = COLOR & 0x0F */
	beq	$15, $zero, .Lplot_done
	andi	$9, $9, 0xFF		/* y */
	sltu	$at, $9, $11		/* y < vScreenHeight? (0-cycle stall) */
	beq	$at, $zero, .Lplot_done
	srl	$10, $9, 3		/* y >> 3 */
.Lp1_addr:
	/* Interleave Y-table, X-table, and 4-plane LUT loads for R5900 dual-issue */
	srl	$14, $8, 3		/* x >> 3 */
	sll	$10, $10, 2
	sll	$14, $14, 2
	sll	$25, $15, 2		/* c * 4 */
	addu	$10, $s0, $10
	addu	$14, $s0, $14
	lw	$11, OFF_APVSCREEN($10)
	addu	$25, $24, $25
	lw	$12, OFF_X($14)
	andi	$9, $9, 7
	lw	$25, 0($25)
	sll	$9, $9, 1
	andi	$8, $8, 7
	ori	$14, $zero, 0x8080
	addu	$11, $11, $12
	srlv	$14, $14, $8		/* m (upper 16 bits = 0) */
	addu	$11, $11, $9		/* a16 */
	nor	$15, $14, $zero		/* ~m */
	lhu	$10, 0($11)
	srl	$24, $25, 16		/* planes 2-3 */
	lhu	$12, 16($11)
	and	$25, $25, $14		/* planes 0-1 & m */
	and	$24, $24, $14		/* planes 2-3 & m */
	and	$10, $10, $15
	and	$12, $12, $15
	or	$10, $10, $25
	or	$12, $12, $24
	sh	$10, 0($11)
	jr	$ra
	sh	$12, 16($11)

.Lp1_por_slow:
	andi	$9, $9, 0xFF
	sltu	$at, $9, $11
	beq	$at, $zero, .Lplot_done
	andi	$14, $12, 1
	bne	$14, $zero, .Lp1_col
	andi	$15, $13, 0x0F
	beq	$15, $zero, .Lplot_done
	nop
.Lp1_col:
	andi	$14, $12, 2
	beq	$14, $zero, .Lp1_go
	xor	$14, $8, $9
	andi	$14, $14, 1
	beq	$14, $zero, .Lp1_go
	nop
	srl	$13, $13, 4
.Lp1_go:
	andi	$15, $13, 0x0F
	b	.Lp1_addr
	srl	$10, $9, 3

/* Mode 3 (8bpp, 256 colors) */
	.globl ps2_gsu_plot_mode3
	.align 4
ps2_gsu_plot_mode3:
	lw	$8, OFF_R1($s0)
	lw	$9, OFF_R2($s0)
	addiu	$10, $8, 1
	sw	$10, OFF_R1($s0)
	andi	$8, $8, 0xFF
	andi	$9, $9, 0xFF
	lw	$11, OFF_SCREENHEIGHT($s0)
	sltu	$at, $9, $11
	beq	$at, $zero, .Lplot_done
	lw	$12, OFF_POR($s0)
	lw	$13, OFF_COLOR($s0)
	andi	$13, $13, 0xFF		/* c */
	andi	$14, $12, 1		/* PLOT_TRANSPARENT */
	bne	$14, $zero, .Lp3_addr
	andi	$14, $12, 4		/* PLOT_FREEZEHIGH */
	beq	$14, $zero, .Lp3_chk8
	andi	$14, $13, 0x0F
	beq	$14, $zero, .Lplot_done
	nop
	b	.Lp3_addr
	nop
.Lp3_chk8:
	beq	$13, $zero, .Lplot_done
	nop
.Lp3_addr:
	srl	$10, $9, 3
	sll	$10, $10, 2
	addu	$10, $s0, $10
	lw	$11, OFF_APVSCREEN($10)
	srl	$10, $8, 3
	sll	$10, $10, 2
	addu	$10, $s0, $10
	lw	$12, OFF_X($10)
	addu	$11, $11, $12
	andi	$9, $9, 7
	sll	$9, $9, 1
	addu	$11, $11, $9		/* a16 */

	andi	$8, $8, 7
	ori	$14, $zero, 0x8080
	srlv	$14, $14, $8		/* m */
	nor	$15, $14, $zero		/* ~m */
	lui	$24, %hi(.Lgsu_plot_pmask)
	addiu	$24, $24, %lo(.Lgsu_plot_pmask)

	andi	$25, $13, 3
	sll	$25, $25, 1
	addu	$25, $24, $25
	lhu	$25, 0($25)
	lhu	$10, 0($11)
	and	$10, $10, $15
	and	$25, $25, $14
	or	$10, $10, $25
	sh	$10, 0($11)

	srl	$25, $13, 2
	andi	$25, $25, 3
	sll	$25, $25, 1
	addu	$25, $24, $25
	lhu	$25, 0($25)
	lhu	$10, 16($11)
	and	$10, $10, $15
	and	$25, $25, $14
	or	$10, $10, $25
	sh	$10, 16($11)

	srl	$25, $13, 4
	andi	$25, $25, 3
	sll	$25, $25, 1
	addu	$25, $24, $25
	lhu	$25, 0($25)
	lhu	$10, 32($11)
	and	$10, $10, $15
	and	$25, $25, $14
	or	$10, $10, $25
	sh	$10, 32($11)

	srl	$25, $13, 6
	andi	$25, $25, 3
	sll	$25, $25, 1
	addu	$25, $24, $25
	lhu	$25, 0($25)
	lhu	$10, 48($11)
	and	$10, $10, $15
	and	$25, $25, $14
	or	$10, $10, $25
	jr	$ra
	sh	$10, 48($11)

.Lplot_done:
	jr	$ra
	nop
