/* R5900 SPC700 (S-SMP) dynamic recompiler (see ps2_smp_jit.h). */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>

extern "C" {
#include <kernel.h>
}

#include "snes9x.h"
#include "apu/bapu/snes/snes.hpp"
#include "ps2_smp_jit.h"

/* Disabled by default (opt-in via smp_jit=1 in ps2.cfg): on the R5900's
 * 16 KB I-cache, SMP::ee_enter() at -Os (~12 KB active code) stays cache-warm
 * across 32-scanline batches, whereas 700+ compiled SPC700 blocks (~187 KB)
 * execute ~1x per batch and add I$/D$ capacity misses on real hardware. */
int ps2_smp_jit_enabled = 0;
uint32_t ps2_smp_jit_stat_blocks = 0;
uint32_t ps2_smp_jit_stat_bytes = 0;
uint32_t ps2_smp_jit_stat_resets = 0;

#ifdef _MIPS_ARCH_R5900

/* Scratchpad layout (0x70001FC0..0x70001FFF) shared with ps2_smp_jit_asm.S. */
#define SPR_SWCODE   0x1FC0
#define SPR_SRD      0x1FE0
#define SPR_SWR      0x1FE2
#define SPR_SDP      0x1FE4
#define SPR_SSP      0x1FE6
#define SPR_SYA      0x1FE8
#define SPR_SBIT     0x1FEA
#define SPR_SOPNUM   0x1FEC
#define SPR_SKEY_HI  0x1FF0
#define SPR_SHASH    0x1FF4
#define SPR_SSYNC    0x1FF8

struct SmpJitRegs
{
	int32_t clock;
	uint16_t pc;
	uint8_t a, x, y, sp, psw, pad;
};
static_assert(offsetof(SmpJitRegs, clock) == 0, "clock offset");
static_assert(offsetof(SmpJitRegs, pc) == 4, "pc offset");
static_assert(offsetof(SmpJitRegs, a) == 6, "a offset");
static_assert(offsetof(SmpJitRegs, psw) == 10, "psw offset");

extern "C" {
void ps2_smp_jit_enter(void *code, uint8_t *apuram, SmpJitRegs *r);
void ps2_smp_jit_chain(void);
void ps2_smp_jit_chain_psw(void);
void ps2_smp_jit_link_tramp(void);
void ps2_smp_jit_exit_pc(void);
void ps2_smp_jit_r8(void);
void ps2_smp_jit_w8(void);
void ps2_smp_jit_rw8(void);
void ps2_smp_jit_idle(void);
void ps2_smp_alg_adc(void);
void ps2_smp_alg_sbc(void);
void ps2_smp_alg_cmp(void);
void ps2_smp_alg_asl(void);
void ps2_smp_alg_lsr(void);
void ps2_smp_alg_rol(void);
void ps2_smp_alg_ror(void);
}

static inline void smp_sync_clock(int32_t cur_clock)
{
	int32_t *synced = (int32_t *)(0x70000000u + SPR_SSYNC);
	uint32_t delta = (uint32_t)(cur_clock - *synced);
	if (delta)
	{
		SNES::smp.tick(delta);
		*synced = cur_clock;
	}
}

extern "C" uint32_t ps2_smp_io_r8(uint32_t addr, int32_t cur_clock)
{
	smp_sync_clock(cur_clock);
	return SNES::smp.ee_read_slow((uint16_t)addr);
}

extern "C" uint32_t ps2_smp_io_w8(uint32_t addr, uint32_t val, int32_t cur_clock)
{
	smp_sync_clock(cur_clock);
	bool old_ipl = SNES::smp.status.iplrom_enable;
	SNES::smp.mmio_write((uint16_t)addr, (uint8_t)val);
	SNES::smp.apuram[(uint16_t)addr] = (uint8_t)val;
	if (__builtin_expect(SNES::smp.status.iplrom_enable != old_ipl, 0))
	{
		uint32_t kh = *(uint32_t *)(0x70000000u + SPR_SKEY_HI);
		kh = (kh & ~0x00020000u) | (SNES::smp.status.iplrom_enable ? 0x00020000u : 0u);
		*(uint32_t *)(0x70000000u + SPR_SKEY_HI) = kh;
		return 1u;
	}
	return 0u;
}

extern "C" uint32_t ps2_smp_io_rw8(uint32_t addr, uint32_t val, int32_t cur_clock)
{
	smp_sync_clock(cur_clock - 1);
	(void)SNES::smp.mmio_read((uint16_t)addr);
	return ps2_smp_io_w8(addr, val, cur_clock);
}

extern "C" int32_t ps2_smp_io_idle(uint32_t target_pc, int32_t disp, SmpJitRegs *r)
{
	(void)target_pc;
	smp_sync_clock(r->clock);
	SNES::smp.regs.pc = r->pc;
	SNES::smp.regs.B.a = r->a;
	SNES::smp.regs.x = r->x;
	SNES::smp.regs.B.y = r->y;
	SNES::smp.regs.sp = r->sp;
	SNES::smp.regs.p = r->psw;
	SNES::smp.ee_idle_check(disp);
	*(int32_t *)(0x70000000u + SPR_SSYNC) = SNES::smp.clock;
	return SNES::smp.clock;
}

/* ---- Block Cache (1024 sets x 4 ways) & 512 KB Code Cache ----------- */

#define SMP_SETS 1024
#define SMP_SET_MASK (SMP_SETS - 1)
#define SMP_WAYS 4
#define SMP_CODE_WORDS (128 * 1024) /* 512 KB of MIPS instructions */
#define SMP_MAX_INSNS 6
#define SMP_MAX_BLOCK_CYC 24 /* short enough to fire multiple blocks per 65-cycle scanline */
#define SMP_REJECT_CYC 0x00100000
#define SMP_REJECT ((void *)ps2_smp_jit_exit_pc)

struct SmpJitEntry
{
	uint32_t tag;
	void *code;
	int32_t max_cyc;
	uint32_t pad;
};
static_assert(sizeof(SmpJitEntry) == 16, "SmpJitEntry size");

static SmpJitEntry (*smp_sets)[SMP_WAYS] = NULL;
static uint32_t *smp_code = NULL;
static uint32_t *smp_exit_stub = NULL;
static uint32_t smp_used = 0;
static bool smp_ready = false;
static uint8_t smp_page_hits[256];
static uint8_t smp_page_quarantined[256];

static inline uint32_t smp_set_index(uint32_t tag)
{
	return (tag ^ (tag >> 10)) & SMP_SET_MASK;
}

static inline const SmpJitEntry *smp_lookup(uint32_t tag)
{
	const SmpJitEntry *s = smp_sets[smp_set_index(tag)];
	if (s[0].tag == tag) return &s[0];
	if (s[1].tag == tag) return &s[1];
	if (s[2].tag == tag) return &s[2];
	if (s[3].tag == tag) return &s[3];
	return NULL;
}

static const SmpJitEntry *smp_insert(uint32_t tag, void *code, int32_t max_cyc)
{
	SmpJitEntry *s = smp_sets[smp_set_index(tag)];
	for (int w = 0; w < SMP_WAYS; w++)
	{
		if (s[w].tag == tag || s[w].tag == 0)
		{
			s[w].tag = tag;
			s[w].code = code;
			s[w].max_cyc = max_cyc;
			s[w].pad = 0;
			return &s[w];
		}
	}
	s[3] = s[2];
	s[2] = s[1];
	s[1] = s[0];
	s[0].tag = tag;
	s[0].code = code;
	s[0].max_cyc = max_cyc;
	s[0].pad = 0;
	return &s[0];
}

extern "C" void ps2_smp_jit_write_hit(uint32_t page)
{
	page &= 0xFFu;
	uint32_t *wcode = (uint32_t *)(0x70000000u + SPR_SWCODE);
	if (((wcode[page >> 5] >> (page & 31u)) & 1u) == 0)
		return;
	if (++smp_page_hits[page] >= 4)
		smp_page_quarantined[page] = 1;
	ps2_smp_jit_reset();
}

static bool smp_ensure_alloc(void)
{
	if (smp_ready)
		return true;
	if (!smp_sets)
		smp_sets = (SmpJitEntry (*)[SMP_WAYS])memalign(64, SMP_SETS * sizeof(*smp_sets));
	if (!smp_code)
		smp_code = (uint32_t *)memalign(64, SMP_CODE_WORDS * sizeof(uint32_t));
	if (!smp_sets || !smp_code)
	{
		memset((void *)(0x70000000u + SPR_SWCODE), 0, 32);
		return false;
	}
	*(void **)(0x70000000u + SPR_SHASH) = (void *)&smp_sets[0][0];
	smp_ready = true;
	ps2_smp_jit_full_reset();
	return true;
}

void ps2_smp_jit_init(void)
{
	memset((void *)(0x70000000u + SPR_SWCODE), 0, 32);
	if (ps2_smp_jit_enabled)
		smp_ensure_alloc();
}

void ps2_smp_jit_reset(void)
{
	memset((void *)(0x70000000u + SPR_SWCODE), 0, 32);
	if (!smp_ready)
		return;
	memset(smp_sets, 0, SMP_SETS * sizeof(*smp_sets));
	smp_exit_stub = NULL;
	smp_used = 0;
	ps2_smp_jit_stat_blocks = 0;
	ps2_smp_jit_stat_bytes = 0;
	ps2_smp_jit_stat_resets++;
	FlushCache(0);
	FlushCache(2);
}

void ps2_smp_jit_full_reset(void)
{
	memset(smp_page_hits, 0, sizeof(smp_page_hits));
	memset(smp_page_quarantined, 0, sizeof(smp_page_quarantined));
	ps2_smp_jit_reset();
}

/* ---- MIPS Emitter --------------------------------------------------- */

enum SmpReg
{
	R_ZERO = 0,
	R_AT = 1,
	R_V0 = 2,
	R_V1 = 3,
	R_A0 = 4,
	R_A1 = 5,
	R_A2 = 6,
	R_A3 = 7,
	R_T0 = 8,
	R_T1 = 9,
	R_T2 = 10,
	R_T3 = 11,
	R_T4 = 12,
	R_T5 = 13,
	R_S0 = 16, /* clock */
	R_S1 = 17, /* A */
	R_S2 = 18, /* X */
	R_S3 = 19, /* Y */
	R_S4 = 20, /* SP */
	R_S5 = 21, /* PSW */
	R_S6 = 22, /* apuram */
	R_S7 = 23  /* 0x70000000 */
};

struct SmpEmit
{
	uint32_t *base, *p, *end;
	bool overflow;

	inline void w(uint32_t insn)
	{
		if (p < end) *p++ = insn;
		else overflow = true;
	}
	inline void rtype(int rs, int rt, int rd, int sa, int fn)
	{
		w(((rs & 31) << 21) | ((rt & 31) << 16) | ((rd & 31) << 11) | ((sa & 31) << 6) | (fn & 63));
	}
	inline void itype(int op, int rs, int rt, int imm)
	{
		w(((op & 63) << 26) | ((rs & 31) << 21) | ((rt & 31) << 16) | (imm & 0xFFFF));
	}
	inline void jtype(int op, const void *target)
	{
		w(((op & 63) << 26) | (((uint32_t)(uintptr_t)target >> 2) & 0x03FFFFFF));
	}

	inline void nop(void) { w(0); }
	inline void addu(int d, int s, int t) { rtype(s, t, d, 0, 0x21); }
	inline void subu(int d, int s, int t) { rtype(s, t, d, 0, 0x23); }
	inline void and_(int d, int s, int t) { rtype(s, t, d, 0, 0x24); }
	inline void or_(int d, int s, int t) { rtype(s, t, d, 0, 0x25); }
	inline void xor_(int d, int s, int t) { rtype(s, t, d, 0, 0x26); }
	inline void slt(int d, int s, int t) { rtype(s, t, d, 0, 0x2A); }
	inline void sltu(int d, int s, int t) { rtype(s, t, d, 0, 0x2B); }
	inline void sll(int d, int t, int sa) { rtype(0, t, d, sa, 0x00); }
	inline void srl(int d, int t, int sa) { rtype(0, t, d, sa, 0x02); }
	inline void multu(int s, int t) { rtype(s, t, 0, 0, 0x19); }
	inline void mflo(int d) { rtype(0, 0, d, 0, 0x12); }
	inline void move(int d, int s) { or_(d, s, R_ZERO); }

	inline void addiu(int t, int s, int imm) { itype(0x09, s, t, imm); }
	inline void sltiu(int t, int s, int imm) { itype(0x0B, s, t, imm); }
	inline void andi(int t, int s, int imm) { itype(0x0C, s, t, imm); }
	inline void ori(int t, int s, int imm) { itype(0x0D, s, t, imm); }
	inline void xori(int t, int s, int imm) { itype(0x0E, s, t, imm); }
	inline void lui(int t, int imm) { itype(0x0F, 0, t, imm); }

	inline void lbu(int t, int off, int b) { itype(0x24, b, t, off); }
	inline void sb(int t, int off, int b) { itype(0x28, b, t, off); }
	inline void sh(int t, int off, int b) { itype(0x29, b, t, off); }
	inline void sw(int t, int off, int b) { itype(0x2B, b, t, off); }

	inline uint32_t *beq(int s, int t) { uint32_t *at = p; itype(0x04, s, t, 0); return at; }
	inline uint32_t *bne(int s, int t) { uint32_t *at = p; itype(0x05, s, t, 0); return at; }
	inline uint32_t *beqz(int s) { return beq(s, R_ZERO); }
	inline uint32_t *bnez(int s) { return bne(s, R_ZERO); }
	inline uint32_t *b_uncond(void) { return beq(R_ZERO, R_ZERO); }

	inline void patch_br(uint32_t *br)
	{
		int disp = (int)(p - (br + 1));
		*br = (*br & 0xFFFF0000u) | (uint32_t)(disp & 0xFFFF);
	}
	inline void patch_br_to(uint32_t *br, const uint32_t *target)
	{
		int disp = (int)(target - (br + 1));
		*br = (*br & 0xFFFF0000u) | (uint32_t)(disp & 0xFFFF);
	}

	inline void j(const void *target) { jtype(0x02, target); }
	inline void jal(const void *target) { jtype(0x03, target); }
	inline void li16(int t, uint32_t v) { ori(t, R_ZERO, (int)(v & 0xFFFFu)); }
};

extern "C" const SmpJitEntry *ps2_smp_jit_resolve_link(uint32_t *slot, uint32_t target_tag)
{
	const SmpJitEntry *ent = smp_lookup(target_tag);
	if (!ent)
		return NULL;
	uint16_t target_pc = (uint16_t)(target_tag & 0xFFFFu);
	SmpEmit pe = { slot, slot, slot + 6, false };
	if (ent->code == SMP_REJECT)
	{
		pe.j((const void *)ps2_smp_jit_exit_pc);
		pe.li16(R_A0, target_pc);
		FlushCache(0);
		FlushCache(2);
		return NULL;
	}
	const uint32_t *exit_stub = (slot + 5) + (int16_t)(slot[4] & 0xFFFFu);
	pe.addiu(R_T0, R_S0, ent->max_cyc);
	pe.slt(R_AT, R_T0, R_ZERO);
	uint32_t *br = pe.beqz(R_AT);
	pe.patch_br_to(br, exit_stub);
	pe.li16(R_A0, target_pc);
	pe.j(ent->code);
	pe.nop();
	FlushCache(0);
	FlushCache(2);
	return ent;
}

static bool smp_pc_compilable(uint16_t pc, bool ipl_en)
{
	if (pc < 0x0200u)
		return false;
	if (pc >= 0xFFC0u && ipl_en)
		return true;
	return smp_page_quarantined[pc >> 8] == 0;
}

static inline uint8_t smp_code_byte(uint16_t addr, bool ipl_en)
{
	if (addr >= 0xFFC0u && ipl_en)
		return SNES::SMP::iplrom[addr & 0x3Fu];
	return SNES::smp.apuram[addr];
}

/* Matches timing.cpp's ee_idle_check loop body criteria at compile time. */
static bool is_smp_idle_loop(uint16_t target, uint16_t after, bool dp_p, bool ipl_en)
{
	int disp = (int)(int16_t)(target - after);
	if (disp >= 0 || disp < -12 || dp_p || target < 0x0100u || after > 0xFFC0u)
		return false;
	uint16_t pos = target, end = (uint16_t)(after - 2u);
	while (pos != end)
	{
		if ((uint16_t)(end - pos) < 1u)
			return false;
		uint8_t op = smp_code_byte(pos, ipl_en);
		uint16_t len = 0;
		bool mem_op = false;
		switch (op)
		{
		case 0x00: len = 1; break;
		case 0xe8: case 0x8d: case 0xcd:
		case 0x68: case 0xc8: case 0xad: len = 2; break;
		case 0xe4: case 0xeb: case 0xf8:
		case 0x64: case 0x3e: case 0x7e: len = 2; mem_op = true; break;
		case 0xe5: case 0xec: case 0xe9:
		case 0x65: case 0x1e: case 0x5e: len = 3; mem_op = true; break;
		default: return false;
		}
		if ((uint16_t)(end - pos) < len)
			return false;
		if (mem_op)
		{
			uint8_t a = smp_code_byte((uint16_t)(pos + 1u), ipl_en);
			if (len == 3 && smp_code_byte((uint16_t)(pos + 2u), ipl_en) != 0)
				return false;
			if (a < 0xF4u || (a > 0xF7u && a < 0xFDu))
				return false;
		}
		pos = (uint16_t)(pos + len);
	}
	return true;
}

/* ---- SPC700 Code Generator ------------------------------------------ */

struct SmpCtx
{
	struct TakenStub
	{
		uint32_t *br_insn;
		uint16_t target_pc;
		int pending_cyc_taken;
		uint8_t last_op;
		uint32_t key_hi;
		bool idle_loop;
		int8_t idle_disp;
	};

	SmpEmit e;
	uint32_t entry_tag;
	uint32_t entry_key_hi;
	uint16_t pc;
	bool dp_p;   /* regs.p.p (direct page $0100 vs $0000) */
	bool ipl_en; /* status.iplrom_enable */
	int pending_cyc;
	int max_cyc;
	int max_taken_cyc;
	uint8_t last_op;
	int num_stubs;
	TakenStub stubs[SMP_MAX_INSNS];

	inline uint32_t cur_key_hi(void) const
	{
		return 0x80000000u | (ipl_en ? 0x00020000u : 0u) | (dp_p ? 0x00010000u : 0u);
	}

	/* Check that [pc, pc + n) stays in compilable memory without crossing
	 * between RAM and IPL ROM at $FFC0 (when ipl_en is set) or wrapping $FFFF. */
	inline bool can_fetch(int n) const
	{
		uint32_t end_pc = (uint32_t)pc + (uint32_t)n;
		if (end_pc > 0x10000u)
			return false;
		for (int i = 0; i < n; i++)
		{
			uint16_t a = (uint16_t)(pc + i);
			if (!smp_pc_compilable(a, ipl_en))
				return false;
		}
		return true;
	}

	inline uint8_t rd_code8(int off) const { return smp_code_byte((uint16_t)(pc + off), ipl_en); }
	inline uint16_t rd_code16(int off) const
	{
		return (uint16_t)rd_code8(off) | ((uint16_t)rd_code8(off + 1) << 8);
	}

	inline void add_cyc(int n)
	{
		pending_cyc += n;
		max_cyc += n;
	}

	inline void flush_cyc(void)
	{
		if (pending_cyc)
		{
			e.addiu(R_S0, R_S0, pending_cyc);
			pending_cyc = 0;
		}
	}

	inline void flush_opnum(uint8_t op)
	{
		e.li16(R_T0, op);
		e.sw(R_T0, SPR_SOPNUM, R_S7);
	}

	inline void set_spr16_const(int spr_off, uint16_t val)
	{
		if (val == 0)
			e.sh(R_ZERO, spr_off, R_S7);
		else
		{
			e.li16(R_T0, val);
			e.sh(R_T0, spr_off, R_S7);
		}
	}

	inline void set_spr16_reg(int spr_off, int reg)
	{
		e.sh(reg, spr_off, R_S7);
	}

	/* Update N (bit 7) and Z (bit 1) of $s5 from 8-bit value in reg (0..255). */
	inline void set_zn8(int reg)
	{
		e.andi(R_S5, R_S5, 0x7D);
		e.andi(R_T0, reg, 0x80);
		e.sltiu(R_T1, reg, 1);
		e.sll(R_T1, R_T1, 1);
		e.or_(R_S5, R_S5, R_T0);
		e.or_(R_S5, R_S5, R_T1);
	}

	/* Update N (bit 7) and Z (bit 1) of $s5 from 16-bit value in reg (0..65535). */
	inline void set_zn16(int reg)
	{
		e.andi(R_S5, R_S5, 0x7D);
		e.srl(R_T0, reg, 8);
		e.andi(R_T0, R_T0, 0x80);
		e.sltiu(R_T1, reg, 1);
		e.sll(R_T1, R_T1, 1);
		e.or_(R_S5, R_S5, R_T0);
		e.or_(R_S5, R_S5, R_T1);
	}

	/* Fast inline load from constant 16-bit SPC address -> R_V0 (+1 cycle). */
	inline void emit_r8_const(uint16_t addr)
	{
		add_cyc(1);
		if ((addr & 0xFFF0u) == 0x00F0u)
		{
			flush_cyc();
			e.li16(R_A0, addr);
			e.jal((const void *)ps2_smp_jit_r8);
			e.nop();
		}
		else if (addr >= 0xFFC0u && ipl_en)
		{
			e.li16(R_V0, SNES::SMP::iplrom[addr & 0x3Fu]);
		}
		else if (addr < 0x8000u)
		{
			e.lbu(R_V0, (int)addr, R_S6);
		}
		else
		{
			e.li16(R_T0, addr);
			e.addu(R_T0, R_S6, R_T0);
			e.lbu(R_V0, 0, R_T0);
		}
	}

	/* Dynamic load from 16-bit address in addr_reg -> R_V0 (+1 cycle). */
	inline void emit_r8_dyn(int addr_reg)
	{
		add_cyc(1);
		if (dp_p && addr_reg == R_A0)
		{
			/* When caller specifically passes DP $01xx, emit_dp_r8_dyn handles it. */
		}
		flush_cyc();
		if (addr_reg != R_A0)
			e.move(R_A0, addr_reg);
		e.jal((const void *)ps2_smp_jit_r8);
		e.nop();
	}

	/* Dynamic DP load where idx_reg holds low byte (masked with 0xFF) -> R_V0 (+1 cycle). */
	inline void emit_dp_r8_dyn(int idx_reg)
	{
		if (dp_p)
		{
			/* Page $0100..$01FF never touches $00F0..$00FF or $FFC0! */
			add_cyc(1);
			e.andi(R_T0, idx_reg, 0xFF);
			e.addu(R_T0, R_S6, R_T0);
			e.lbu(R_V0, 0x0100, R_T0);
		}
		else
		{
			add_cyc(1);
			flush_cyc();
			e.andi(R_A0, idx_reg, 0xFF);
			e.jal((const void *)ps2_smp_jit_r8);
			e.nop();
		}
	}

	/* Write val_reg to constant DP address dp8 (+1 cycle, or +2 with dummy_read).
	 * Because compiled blocks live strictly at >= $0200, DP writes ($0000-$01FF)
	 * can NEVER hit compiled code! */
	inline void emit_dp_w8_const(uint8_t dp8, int val_reg, uint16_t next_pc, bool dummy_read)
	{
		uint16_t addr = (dp_p ? 0x0100u : 0x0000u) | dp8;
		if ((addr & 0xFFF0u) == 0x00F0u)
		{
			add_cyc(dummy_read ? 2 : 1);
			flush_cyc();
			flush_opnum(last_op);
			e.li16(R_A0, addr);
			e.move(R_A1, val_reg);
			e.jal((const void *)(dummy_read ? ps2_smp_jit_rw8 : ps2_smp_jit_w8));
			e.li16(R_A2, next_pc);
		}
		else
		{
			add_cyc(dummy_read ? 2 : 1);
			e.sb(val_reg, (int)addr, R_S6);
		}
	}

	/* Write val_reg to dynamic DP address (idx_reg & 0xFF). */
	inline void emit_dp_w8_dyn(int idx_reg, int val_reg, uint16_t next_pc, bool dummy_read)
	{
		if (dp_p)
		{
			add_cyc(dummy_read ? 2 : 1);
			e.andi(R_T0, idx_reg, 0xFF);
			e.addu(R_T0, R_S6, R_T0);
			e.sb(val_reg, 0x0100, R_T0);
		}
		else
		{
			add_cyc(dummy_read ? 2 : 1);
			flush_cyc();
			flush_opnum(last_op);
			e.andi(R_A0, idx_reg, 0xFF);
			e.move(R_A1, val_reg);
			e.jal((const void *)(dummy_read ? ps2_smp_jit_rw8 : ps2_smp_jit_w8));
			e.li16(R_A2, next_pc);
		}
	}

	/* Write val_reg to general 16-bit address in R_A0 (+1 cyc, or +2 with dummy_read). */
	inline void emit_w8_gen(int val_reg, uint16_t next_pc, bool dummy_read)
	{
		add_cyc(dummy_read ? 2 : 1);
		flush_cyc();
		flush_opnum(last_op);
		e.move(R_A1, val_reg);
		e.jal((const void *)(dummy_read ? ps2_smp_jit_rw8 : ps2_smp_jit_w8));
		e.li16(R_A2, next_pc);
	}

	/* Stack push/pop ($0100 | SP — page 1, never MMIO and never compiled code!). */
	inline void emit_push8(int val_reg)
	{
		add_cyc(1);
		e.addu(R_T0, R_S6, R_S4);
		e.sb(val_reg, 0x0100, R_T0);
		e.addiu(R_S4, R_S4, -1);
		e.andi(R_S4, R_S4, 0xFF);
	}

	inline void emit_pop8(int dst_reg)
	{
		add_cyc(1);
		e.addiu(R_S4, R_S4, 1);
		e.andi(R_S4, R_S4, 0xFF);
		e.addu(R_T0, R_S6, R_S4);
		e.lbu(dst_reg, 0x0100, R_T0);
	}

	/* ALU dispatch: x in R_A0 (or dst_reg), y in R_V0 -> result in dst_reg (or none for CMP). */
	enum SmpAlu { SA_OR, SA_AND, SA_EOR, SA_CMP, SA_ADC, SA_SBC };

	void emit_alu8(SmpAlu op, int x_reg, int dst_reg)
	{
		switch (op)
		{
		case SA_OR:
			e.or_(dst_reg, x_reg, R_V0);
			set_zn8(dst_reg);
			break;
		case SA_AND:
			e.and_(dst_reg, x_reg, R_V0);
			set_zn8(dst_reg);
			break;
		case SA_EOR:
			e.xor_(dst_reg, x_reg, R_V0);
			set_zn8(dst_reg);
			break;
		case SA_CMP:
			if (x_reg != R_A0) e.move(R_A0, x_reg);
			e.jal((const void *)ps2_smp_alg_cmp);
			e.nop();
			if (dst_reg >= 0 && dst_reg != R_V0) e.move(dst_reg, R_V0);
			break;
		case SA_ADC:
			if (x_reg != R_A0) e.move(R_A0, x_reg);
			e.jal((const void *)ps2_smp_alg_adc);
			e.nop();
			if (dst_reg != R_V0) e.move(dst_reg, R_V0);
			break;
		case SA_SBC:
			if (x_reg != R_A0) e.move(R_A0, x_reg);
			e.jal((const void *)ps2_smp_alg_sbc);
			e.nop();
			if (dst_reg != R_V0) e.move(dst_reg, R_V0);
			break;
		}
	}

	/* RMW op on value in R_V0 -> result in R_V0. */
	enum SmpRmw { SR_INC, SR_DEC, SR_ASL, SR_LSR, SR_ROL, SR_ROR };

	void emit_rmw_val(SmpRmw op, int reg)
	{
		switch (op)
		{
		case SR_INC:
			e.addiu(reg, reg, 1);
			e.andi(reg, reg, 0xFF);
			set_zn8(reg);
			break;
		case SR_DEC:
			e.addiu(reg, reg, -1);
			e.andi(reg, reg, 0xFF);
			set_zn8(reg);
			break;
		case SR_ASL:
			if (reg != R_V0) e.move(R_V0, reg);
			e.jal((const void *)ps2_smp_alg_asl);
			e.nop();
			if (reg != R_V0) e.move(reg, R_V0);
			break;
		case SR_LSR:
			if (reg != R_V0) e.move(R_V0, reg);
			e.jal((const void *)ps2_smp_alg_lsr);
			e.nop();
			if (reg != R_V0) e.move(reg, R_V0);
			break;
		case SR_ROL:
			if (reg != R_V0) e.move(R_V0, reg);
			e.jal((const void *)ps2_smp_alg_rol);
			e.nop();
			if (reg != R_V0) e.move(reg, R_V0);
			break;
		case SR_ROR:
			if (reg != R_V0) e.move(R_V0, reg);
			e.jal((const void *)ps2_smp_alg_ror);
			e.nop();
			if (reg != R_V0) e.move(reg, R_V0);
			break;
		}
	}

	void emit_direct_link(uint16_t target_pc, uint32_t kh)
	{
		if (!smp_pc_compilable(target_pc, ipl_en))
		{
			e.j((const void *)ps2_smp_jit_exit_pc);
			e.li16(R_A0, target_pc);
			return;
		}

		uint32_t target_tag = kh | target_pc;
		if (target_tag == entry_tag)
		{
			e.addiu(R_T0, R_S0, max_cyc);
			e.slt(R_AT, R_T0, R_ZERO);
			uint32_t *br = e.beqz(R_AT);
			e.patch_br_to(br, smp_exit_stub);
			e.li16(R_A0, target_pc);
			e.j((const void *)e.base);
			e.nop();
			return;
		}

		const SmpJitEntry *ent = smp_lookup(target_tag);
		if (ent)
		{
			if (ent->code == SMP_REJECT)
			{
				e.j((const void *)ps2_smp_jit_exit_pc);
				e.li16(R_A0, target_pc);
			}
			else
			{
				e.addiu(R_T0, R_S0, ent->max_cyc);
				e.slt(R_AT, R_T0, R_ZERO);
				uint32_t *br = e.beqz(R_AT);
				e.patch_br_to(br, smp_exit_stub);
				e.li16(R_A0, target_pc);
				e.j(ent->code);
				e.nop();
			}
			return;
		}

		e.lui(R_A1, (int)(target_tag >> 16));
		e.ori(R_A1, R_A1, (int)(target_tag & 0xFFFFu));
		e.jal((const void *)ps2_smp_jit_link_tramp);
		e.li16(R_A0, target_pc);
		uint32_t *br_exit = e.b_uncond();
		e.patch_br_to(br_exit, smp_exit_stub);
		e.nop();
	}

	void emit_end_jump(uint16_t target_pc)
	{
		uint32_t kh = cur_key_hi();
		if (kh != entry_key_hi)
		{
			e.lui(R_T0, (int)(kh >> 16));
			e.sw(R_T0, SPR_SKEY_HI, R_S7);
		}
		flush_opnum(last_op);
		flush_cyc();
		emit_direct_link(target_pc, kh);
	}

	void emit_exit(uint16_t target_pc, bool write_opnum)
	{
		uint32_t kh = cur_key_hi();
		if (kh != entry_key_hi)
		{
			e.lui(R_T0, (int)(kh >> 16));
			e.sw(R_T0, SPR_SKEY_HI, R_S7);
		}
		if (write_opnum)
			flush_opnum(last_op);
		flush_cyc();
		e.j((const void *)ps2_smp_jit_exit_pc);
		e.li16(R_A0, target_pc);
	}

	void record_taken_stub(uint32_t *br_taken, uint16_t target_pc, int extra_taken_cyc, bool check_idle, int8_t disp)
	{
		if (max_cyc + extra_taken_cyc > max_taken_cyc)
			max_taken_cyc = max_cyc + extra_taken_cyc;
		TakenStub &st = stubs[num_stubs++];
		st.br_insn = br_taken;
		st.target_pc = target_pc;
		st.pending_cyc_taken = pending_cyc + extra_taken_cyc;
		st.last_op = last_op;
		st.key_hi = cur_key_hi();
		st.idle_loop = check_idle && is_smp_idle_loop(target_pc, pc, dp_p, ipl_en);
		st.idle_disp = disp;
	}
};

static SmpCtx::SmpAlu decode_alu_hi(uint8_t op)
{
	switch (op >> 5)
	{
	case 0: return SmpCtx::SA_OR;
	case 1: return SmpCtx::SA_AND;
	case 2: return SmpCtx::SA_EOR;
	case 3: return SmpCtx::SA_CMP;
	case 4: return SmpCtx::SA_ADC;
	default: return SmpCtx::SA_SBC;
	}
}

static const SmpJitEntry *smp_compile_block(uint32_t tag, uint32_t key_hi, uint16_t start_pc, bool dp_p, bool ipl_en)
{
	if (smp_used + 1024 > SMP_CODE_WORDS)
		ps2_smp_jit_reset();

	if (!smp_exit_stub || (smp_code + smp_used) - smp_exit_stub > 16384)
	{
		uint32_t *stub = smp_code + smp_used;
		SmpEmit se = { stub, stub, stub + 4, false };
		se.j((const void *)ps2_smp_jit_exit_pc);
		se.nop();
		se.nop();
		se.nop();
		smp_exit_stub = stub;
		smp_used += 4;
	}

	SmpCtx c;
	c.e.base = smp_code + smp_used;
	c.e.p = c.e.base;
	c.e.end = smp_code + SMP_CODE_WORDS;
	c.e.overflow = false;
	c.entry_tag = tag;
	c.entry_key_hi = key_hi;
	c.pc = start_pc;
	c.dp_p = dp_p;
	c.ipl_en = ipl_en;
	c.pending_cyc = 0;
	c.max_cyc = 0;
	c.max_taken_cyc = 0;
	c.last_op = 0;
	c.num_stubs = 0;

	int insns = 0;
	bool ended = false;
	bool must_exit = false;

	while (insns < SMP_MAX_INSNS && !ended && c.max_cyc < SMP_MAX_BLOCK_CYC)
	{
		if (!c.can_fetch(1))
		{
			must_exit = true;
			break;
		}

		uint16_t insn_pc = c.pc;
		uint32_t *save_p = c.e.p;
		int save_pending = c.pending_cyc;
		int save_max = c.max_cyc;
		int save_max_taken = c.max_taken_cyc;
		uint8_t save_last_op = c.last_op;
		int save_stubs = c.num_stubs;
		bool save_dp_p = c.dp_p;

		uint8_t op = c.rd_code8(0);
		c.pc++;
		c.add_cyc(1);
		c.last_op = op;

		bool ok = true;
		switch (op)
		{
		/* ---- Misc / Flag / Stack / MUL ---- */
		case 0x00: /* NOP */
			c.add_cyc(1);
			break;
		case 0x60: /* CLRC */
			c.add_cyc(1);
			c.e.andi(R_S5, R_S5, 0xFE);
			break;
		case 0x80: /* SETC */
			c.add_cyc(1);
			c.e.ori(R_S5, R_S5, 0x01);
			break;
		case 0xed: /* NOTC */
			c.add_cyc(2);
			c.e.xori(R_S5, R_S5, 0x01);
			break;
		case 0xe0: /* CLRV (clears V and H) */
			c.add_cyc(1);
			c.e.andi(R_S5, R_S5, ~0x48 & 0xFF);
			break;
		case 0x20: /* CLRP */
			c.add_cyc(1);
			c.e.andi(R_S5, R_S5, ~0x20 & 0xFF);
			c.dp_p = false;
			break;
		case 0x40: /* SETP */
			c.add_cyc(1);
			c.e.ori(R_S5, R_S5, 0x20);
			c.dp_p = true;
			break;
		case 0xa0: /* EI */
			c.add_cyc(2);
			c.e.ori(R_S5, R_S5, 0x04);
			break;
		case 0xc0: /* DI */
			c.add_cyc(2);
			c.e.andi(R_S5, R_S5, ~0x04 & 0xFF);
			break;
		case 0x9f: /* XCN A */
			c.add_cyc(4);
			c.e.srl(R_T0, R_S1, 4);
			c.e.sll(R_T1, R_S1, 4);
			c.e.or_(R_S1, R_T0, R_T1);
			c.e.andi(R_S1, R_S1, 0xFF);
			c.set_zn8(R_S1);
			break;
		case 0xcf: /* MUL YA */
			c.add_cyc(8);
			c.e.multu(R_S3, R_S1);
			c.e.mflo(R_T2);
			c.set_spr16_reg(SPR_SYA, R_T2);
			c.e.andi(R_S1, R_T2, 0xFF);
			c.e.srl(R_S3, R_T2, 8);
			c.e.andi(R_S3, R_S3, 0xFF);
			c.set_zn8(R_S3);
			break;
		case 0x2d: /* PUSH A */   c.add_cyc(2); c.emit_push8(R_S1); break;
		case 0x4d: /* PUSH X */   c.add_cyc(2); c.emit_push8(R_S2); break;
		case 0x6d: /* PUSH Y */   c.add_cyc(2); c.emit_push8(R_S3); break;
		case 0x0d: /* PUSH PSW */ c.add_cyc(2); c.emit_push8(R_S5); break;
		case 0xae: /* POP A */    c.add_cyc(2); c.emit_pop8(R_S1); break;
		case 0xce: /* POP X */    c.add_cyc(2); c.emit_pop8(R_S2); break;
		case 0xee: /* POP Y */    c.add_cyc(2); c.emit_pop8(R_S3); break;
		case 0x8e: /* POP PSW */
			c.add_cyc(2);
			c.emit_pop8(R_S5);
			c.flush_opnum(c.last_op);
			c.flush_cyc();
			c.e.j((const void *)ps2_smp_jit_chain_psw);
			c.e.li16(R_A0, c.pc);
			ended = true;
			break;

		/* SET1 / CLR1 dp.bit */
		case 0x02: case 0x22: case 0x42: case 0x62: case 0x82: case 0xa2: case 0xc2: case 0xe2:
		case 0x12: case 0x32: case 0x52: case 0x72: case 0x92: case 0xb2: case 0xd2: case 0xf2:
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			uint16_t addr = (c.dp_p ? 0x0100u : 0x0000u) | dp8;
			c.emit_r8_const(addr);
			int bit = op >> 5;
			if (op & 0x10)
				c.e.andi(R_T4, R_V0, ~(1 << bit) & 0xFF);
			else
				c.e.ori(R_T4, R_V0, 1 << bit);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.emit_dp_w8_const(dp8, R_T4, c.pc, false);
			break;
		}

		/* ---- Register-Register & Immediate MOV ---- */
		case 0x7d: /* MOV A, X */  c.add_cyc(1); c.e.move(R_S1, R_S2); c.set_zn8(R_S1); break;
		case 0xdd: /* MOV A, Y */  c.add_cyc(1); c.e.move(R_S1, R_S3); c.set_zn8(R_S1); break;
		case 0x5d: /* MOV X, A */  c.add_cyc(1); c.e.move(R_S2, R_S1); c.set_zn8(R_S2); break;
		case 0xfd: /* MOV Y, A */  c.add_cyc(1); c.e.move(R_S3, R_S1); c.set_zn8(R_S3); break;
		case 0x9d: /* MOV X, SP */ c.add_cyc(1); c.e.move(R_S2, R_S4); c.set_zn8(R_S2); break;
		case 0xbd: /* MOV SP, X */ c.add_cyc(1); c.e.move(R_S4, R_S2); break;

		case 0xe8: case 0xcd: case 0x8d: /* MOV A/X/Y, #imm */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t imm = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			int dst = (op == 0xe8) ? R_S1 : (op == 0xcd ? R_S2 : R_S3);
			c.e.li16(dst, imm);
			c.set_zn8(dst);
			break;
		}

		/* ---- MOV Loads ---- */
		case 0xe6: /* MOV A, (X) */
			c.add_cyc(1);
			c.emit_dp_r8_dyn(R_S2);
			c.e.move(R_S1, R_V0);
			c.set_zn8(R_S1);
			break;
		case 0xbf: /* MOV A, (X)+ */
			c.add_cyc(1);
			c.emit_dp_r8_dyn(R_S2);
			c.add_cyc(1);
			c.e.addiu(R_S2, R_S2, 1);
			c.e.andi(R_S2, R_S2, 0xFF);
			c.e.move(R_S1, R_V0);
			c.set_zn8(R_S1);
			break;
		case 0xe4: case 0xf8: case 0xeb: /* MOV A/X/Y, dp */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SSP, dp8);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			int dst = (op == 0xe4) ? R_S1 : (op == 0xf8 ? R_S2 : R_S3);
			c.e.move(dst, R_V0);
			c.set_zn8(dst);
			break;
		}
		case 0xf4: case 0xf9: case 0xfb: /* MOV A,dp+X / MOV X,dp+Y / MOV Y,dp+X */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SSP, dp8);
			int idx = (op == 0xf9) ? R_S3 : R_S2;
			c.e.addiu(R_T2, idx, dp8);
			c.emit_dp_r8_dyn(R_T2);
			int dst = (op == 0xf4) ? R_S1 : (op == 0xf9 ? R_S2 : R_S3);
			c.e.move(dst, R_V0);
			c.set_zn8(dst);
			break;
		}
		case 0xe5: case 0xe9: case 0xec: /* MOV A/X/Y, !abs */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SSP, addr);
			c.emit_r8_const(addr);
			int dst = (op == 0xe5) ? R_S1 : (op == 0xe9 ? R_S2 : R_S3);
			c.e.move(dst, R_V0);
			c.set_zn8(dst);
			break;
		}
		case 0xf5: case 0xf6: /* MOV A, !abs+X / !abs+Y */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(3);
			c.set_spr16_const(SPR_SSP, addr);
			c.e.li16(R_A0, addr);
			c.e.addu(R_A0, R_A0, (op == 0xf5) ? R_S2 : R_S3);
			c.emit_r8_dyn(R_A0);
			c.e.move(R_S1, R_V0);
			c.set_zn8(R_S1);
			break;
		}
		case 0xe7: /* MOV A, [dp+X] */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.e.addiu(R_T4, R_S2, dp8);
			c.set_spr16_reg(SPR_SDP, R_T4);
			c.emit_dp_r8_dyn(R_T4);
			c.e.move(R_T5, R_V0);
			c.e.addiu(R_T2, R_T4, 1);
			c.emit_dp_r8_dyn(R_T2);
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T5, R_T5, R_V0);
			c.set_spr16_reg(SPR_SSP, R_T5);
			c.emit_r8_dyn(R_T5);
			c.e.move(R_S1, R_V0);
			c.set_zn8(R_S1);
			break;
		}
		case 0xf7: /* MOV A, [dp]+Y */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, dp8);
			uint16_t pbase = c.dp_p ? 0x0100u : 0x0000u;
			c.emit_r8_const(pbase | dp8);
			c.e.move(R_T4, R_V0);
			c.emit_r8_const(pbase | (uint8_t)(dp8 + 1u));
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T4, R_T4, R_V0);
			c.set_spr16_reg(SPR_SSP, R_T4);
			c.e.addu(R_A0, R_T4, R_S3);
			c.emit_r8_dyn(R_A0);
			c.e.move(R_S1, R_V0);
			c.set_zn8(R_S1);
			break;
		}
		case 0xba: /* MOVW YA, dp */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SSP, dp8);
			uint16_t pbase = c.dp_p ? 0x0100u : 0x0000u;
			c.emit_r8_const(pbase | dp8);
			c.e.move(R_S1, R_V0);
			c.add_cyc(1);
			c.emit_r8_const(pbase | (uint8_t)(dp8 + 1u));
			c.e.move(R_S3, R_V0);
			c.e.sll(R_T2, R_S3, 8);
			c.e.or_(R_T2, R_T2, R_S1);
			c.set_zn16(R_T2);
			break;
		}

		/* ---- MOV Stores ---- */
		case 0xfa: /* MOV dp, dp (no dummy read) */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t src_dp = c.rd_code8(0);
			uint8_t dst_dp = c.rd_code8(1);
			c.pc += 2;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SSP, src_dp);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | src_dp);
			c.e.move(R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dst_dp);
			c.emit_dp_w8_const(dst_dp, R_T4, c.pc, false);
			break;
		}
		case 0x8f: /* MOV dp, #imm (dummy read) */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t imm = c.rd_code8(0);
			uint8_t dp8 = c.rd_code8(1);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SRD, imm);
			c.set_spr16_const(SPR_SDP, dp8);
			c.e.li16(R_T4, imm);
			c.emit_dp_w8_const(dp8, R_T4, c.pc, true);
			break;
		}
		case 0xc6: /* MOV (X), A (dummy read) */
			c.add_cyc(1);
			c.emit_dp_w8_dyn(R_S2, R_S1, c.pc, true);
			break;
		case 0xaf: /* MOV (X)+, A (no dummy read) */
			c.add_cyc(2);
			c.e.move(R_T4, R_S2);
			c.e.addiu(R_S2, R_S2, 1);
			c.e.andi(R_S2, R_S2, 0xFF);
			c.emit_dp_w8_dyn(R_T4, R_S1, c.pc, false);
			break;
		case 0xc4: case 0xd8: case 0xcb: /* MOV dp, A/X/Y (dummy read) */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			int src = (op == 0xc4) ? R_S1 : (op == 0xd8 ? R_S2 : R_S3);
			c.emit_dp_w8_const(dp8, src, c.pc, true);
			break;
		}
		case 0xd4: case 0xd9: case 0xdb: /* MOV dp+X,A / dp+Y,X / dp+X,Y (dummy read) */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			int idx = (op == 0xd9) ? R_S3 : R_S2;
			int src = (op == 0xd4) ? R_S1 : (op == 0xd9 ? R_S2 : R_S3);
			c.e.addiu(R_T4, idx, dp8);
			c.set_spr16_reg(SPR_SDP, R_T4);
			c.emit_dp_w8_dyn(R_T4, src, c.pc, true);
			break;
		}
		case 0xc5: case 0xc9: case 0xcc: /* MOV !abs, A/X/Y (dummy read) */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, addr);
			int src = (op == 0xc5) ? R_S1 : (op == 0xc9 ? R_S2 : R_S3);
			c.e.li16(R_A0, addr);
			c.emit_w8_gen(src, c.pc, true);
			break;
		}
		case 0xd5: case 0xd6: /* MOV !abs+X/Y, A (dummy read) */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(3);
			c.e.li16(R_T4, addr);
			c.e.addu(R_T4, R_T4, (op == 0xd5) ? R_S2 : R_S3);
			c.e.andi(R_T4, R_T4, 0xFFFF);
			c.set_spr16_reg(SPR_SDP, R_T4);
			c.e.move(R_A0, R_T4);
			c.emit_w8_gen(R_S1, c.pc, true);
			break;
		}
		case 0xc7: /* MOV [dp+X], A */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.e.addiu(R_T4, R_S2, dp8);
			c.set_spr16_reg(SPR_SSP, R_T4);
			c.emit_dp_r8_dyn(R_T4);
			c.e.move(R_T5, R_V0);
			c.e.addiu(R_T2, R_T4, 1);
			c.emit_dp_r8_dyn(R_T2);
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T5, R_T5, R_V0);
			c.set_spr16_reg(SPR_SDP, R_T5);
			c.e.move(R_A0, R_T5);
			c.emit_w8_gen(R_S1, c.pc, true);
			break;
		}
		case 0xd7: /* MOV [dp]+Y, A */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SSP, dp8);
			uint16_t pbase = c.dp_p ? 0x0100u : 0x0000u;
			c.emit_r8_const(pbase | dp8);
			c.e.move(R_T4, R_V0);
			c.emit_r8_const(pbase | (uint8_t)(dp8 + 1u));
			c.add_cyc(1);
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T4, R_T4, R_V0);
			c.e.addu(R_T4, R_T4, R_S3);
			c.e.andi(R_T4, R_T4, 0xFFFF);
			c.set_spr16_reg(SPR_SDP, R_T4);
			c.e.move(R_A0, R_T4);
			c.emit_w8_gen(R_S1, c.pc, true);
			break;
		}
		case 0xda: /* MOVW dp, YA */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			if (!c.dp_p && (dp8 == 0xF0u || dp8 == 0xF1u)) { ok = false; break; }
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			/* Dummy read + write low byte at dp8, then write high byte at (dp8 + 1) & 0xFF. */
			c.emit_dp_w8_const(dp8, R_S1, c.pc, true);
			c.emit_dp_w8_const((uint8_t)(dp8 + 1u), R_S3, c.pc, false);
			break;
		}

		/* ---- ALU Operations ---- */
		case 0x08: case 0x28: case 0x48: case 0x68: case 0x88: case 0xa8: /* ALU A, #imm */
		case 0xc8: case 0xad: /* CMP X/Y, #imm */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t imm = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SRD, imm);
			c.e.li16(R_V0, imm);
			int reg = (op == 0xc8) ? R_S2 : (op == 0xad ? R_S3 : R_S1);
			SmpCtx::SmpAlu aop = (op == 0xc8 || op == 0xad) ? SmpCtx::SA_CMP : decode_alu_hi(op);
			c.emit_alu8(aop, reg, reg);
			break;
		}
		case 0x06: case 0x26: case 0x46: case 0x66: case 0x86: case 0xa6: /* ALU A, (X) */
			c.add_cyc(1);
			c.emit_dp_r8_dyn(R_S2);
			c.set_spr16_reg(SPR_SRD, R_V0);
			c.emit_alu8(decode_alu_hi(op), R_S1, R_S1);
			break;

		case 0x04: case 0x24: case 0x44: case 0x64: case 0x84: case 0xa4: /* ALU A, dp */
		case 0x3e: case 0x7e: /* CMP X/Y, dp */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			c.set_spr16_reg(SPR_SRD, R_V0);
			int reg = (op == 0x3e) ? R_S2 : (op == 0x7e ? R_S3 : R_S1);
			SmpCtx::SmpAlu aop = (op == 0x3e || op == 0x7e) ? SmpCtx::SA_CMP : decode_alu_hi(op);
			c.emit_alu8(aop, reg, reg);
			break;
		}
		case 0x14: case 0x34: case 0x54: case 0x74: case 0x94: case 0xb4: /* ALU A, dp+X */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, dp8);
			c.e.addiu(R_T2, R_S2, dp8);
			c.emit_dp_r8_dyn(R_T2);
			c.set_spr16_reg(SPR_SRD, R_V0);
			c.emit_alu8(decode_alu_hi(op), R_S1, R_S1);
			break;
		}
		case 0x05: case 0x25: case 0x45: case 0x65: case 0x85: case 0xa5: /* ALU A, !abs */
		case 0x1e: case 0x5e: /* CMP X/Y, !abs */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, addr);
			c.emit_r8_const(addr);
			c.set_spr16_reg(SPR_SRD, R_V0);
			int reg = (op == 0x1e) ? R_S2 : (op == 0x5e ? R_S3 : R_S1);
			SmpCtx::SmpAlu aop = (op == 0x1e || op == 0x5e) ? SmpCtx::SA_CMP : decode_alu_hi(op);
			c.emit_alu8(aop, reg, reg);
			break;
		}
		case 0x15: case 0x35: case 0x55: case 0x75: case 0x95: case 0xb5: /* ALU A, !abs+X */
		case 0x16: case 0x36: case 0x56: case 0x76: case 0x96: case 0xb6: /* ALU A, !abs+Y */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(3);
			c.set_spr16_const(SPR_SDP, addr);
			c.e.li16(R_A0, addr);
			c.e.addu(R_A0, R_A0, (op & 1) ? R_S2 : R_S3);
			c.emit_r8_dyn(R_A0);
			c.set_spr16_reg(SPR_SRD, R_V0);
			c.emit_alu8(decode_alu_hi(op), R_S1, R_S1);
			break;
		}
		case 0x07: case 0x27: case 0x47: case 0x67: case 0x87: case 0xa7: /* ALU A, [dp+X] */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.e.addiu(R_T4, R_S2, dp8);
			c.set_spr16_reg(SPR_SDP, R_T4);
			c.emit_dp_r8_dyn(R_T4);
			c.e.move(R_T5, R_V0);
			c.e.addiu(R_T2, R_T4, 1);
			c.emit_dp_r8_dyn(R_T2);
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T5, R_T5, R_V0);
			c.set_spr16_reg(SPR_SSP, R_T5);
			c.emit_r8_dyn(R_T5);
			c.set_spr16_reg(SPR_SRD, R_V0);
			c.emit_alu8(decode_alu_hi(op), R_S1, R_S1);
			break;
		}
		case 0x17: case 0x37: case 0x57: case 0x77: case 0x97: case 0xb7: /* ALU A, [dp]+Y */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, dp8);
			uint16_t pbase = c.dp_p ? 0x0100u : 0x0000u;
			c.emit_r8_const(pbase | dp8);
			c.e.move(R_T4, R_V0);
			c.emit_r8_const(pbase | (uint8_t)(dp8 + 1u));
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T4, R_T4, R_V0);
			c.set_spr16_reg(SPR_SSP, R_T4);
			c.e.addu(R_A0, R_T4, R_S3);
			c.emit_r8_dyn(R_A0);
			c.set_spr16_reg(SPR_SRD, R_V0);
			c.emit_alu8(decode_alu_hi(op), R_S1, R_S1);
			break;
		}
		case 0x19: case 0x39: case 0x59: case 0x79: case 0x99: case 0xb9: /* ALU (X), (Y) */
		{
			c.add_cyc(1);
			c.emit_dp_r8_dyn(R_S3);
			c.e.move(R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.emit_dp_r8_dyn(R_S2);
			SmpCtx::SmpAlu aop = decode_alu_hi(op);
			c.e.move(R_A0, R_V0);
			c.e.move(R_V0, R_T4);
			c.emit_alu8(aop, R_A0, R_T5);
			c.set_spr16_reg(SPR_SWR, R_T5);
			if (aop == SmpCtx::SA_CMP)
				c.add_cyc(1);
			else
				c.emit_dp_w8_dyn(R_S2, R_T5, c.pc, false);
			break;
		}
		case 0x09: case 0x29: case 0x49: case 0x69: case 0x89: case 0xa9: /* ALU dp, dp */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t src_dp = c.rd_code8(0);
			uint8_t dst_dp = c.rd_code8(1);
			c.pc += 2;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SSP, src_dp);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | src_dp);
			c.e.move(R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dst_dp);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dst_dp);
			SmpCtx::SmpAlu aop = decode_alu_hi(op);
			c.e.move(R_A0, R_V0);
			c.e.move(R_V0, R_T4);
			c.emit_alu8(aop, R_A0, R_T5);
			c.set_spr16_reg(SPR_SWR, R_T5);
			if (aop == SmpCtx::SA_CMP)
				c.add_cyc(1);
			else
				c.emit_dp_w8_const(dst_dp, R_T5, c.pc, false);
			break;
		}
		case 0x18: case 0x38: case 0x58: case 0x78: case 0x98: case 0xb8: /* ALU dp, #imm */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t imm = c.rd_code8(0);
			uint8_t dp8 = c.rd_code8(1);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SRD, imm);
			c.set_spr16_const(SPR_SDP, dp8);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			SmpCtx::SmpAlu aop = decode_alu_hi(op);
			c.e.move(R_A0, R_V0);
			c.e.li16(R_V0, imm);
			c.emit_alu8(aop, R_A0, R_T5);
			c.set_spr16_reg(SPR_SWR, R_T5);
			if (aop == SmpCtx::SA_CMP)
				c.add_cyc(1);
			else
				c.emit_dp_w8_const(dp8, R_T5, c.pc, false);
			break;
		}
		case 0x7a: case 0x9a: case 0x5a: /* ADDW / SUBW / CMPW YA, dp */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			uint16_t pbase = c.dp_p ? 0x0100u : 0x0000u;
			c.emit_r8_const(pbase | dp8);
			c.e.move(R_T4, R_V0);
			if (op != 0x5a)
				c.add_cyc(1);
			c.emit_r8_const(pbase | (uint8_t)(dp8 + 1u));
			c.e.sll(R_T5, R_V0, 8);
			c.e.or_(R_T5, R_T4, R_T5);
			c.set_spr16_reg(SPR_SRD, R_T5);
			if (op == 0x5a)
			{
				c.e.sll(R_T0, R_S3, 8);
				c.e.or_(R_T0, R_T0, R_S1);
				c.e.subu(R_T1, R_T0, R_T5);
				c.e.andi(R_S5, R_S5, 0x7C);
				c.e.slt(R_T2, R_T1, R_ZERO);
				c.e.xori(R_T2, R_T2, 1);
				c.e.or_(R_S5, R_S5, R_T2);
				c.e.srl(R_T2, R_T1, 8);
				c.e.andi(R_T2, R_T2, 0x80);
				c.e.or_(R_S5, R_S5, R_T2);
				c.e.andi(R_T1, R_T1, 0xFFFF);
				c.e.sltiu(R_T2, R_T1, 1);
				c.e.sll(R_T2, R_T2, 1);
				c.e.or_(R_S5, R_S5, R_T2);
			}
			else if (op == 0x7a)
			{
				c.e.andi(R_S5, R_S5, 0xFE); /* C = 0 */
				c.e.move(R_A0, R_S1);
				c.e.move(R_V0, R_T4);
				c.e.jal((const void *)ps2_smp_alg_adc);
				c.e.nop();
				c.e.move(R_S1, R_V0);
				c.e.move(R_A0, R_S3);
				c.e.srl(R_V0, R_T5, 8);
				c.e.jal((const void *)ps2_smp_alg_adc);
				c.e.nop();
				c.e.move(R_S3, R_V0);
				c.e.or_(R_T0, R_S1, R_S3);
				c.e.andi(R_S5, R_S5, 0xFD);
				c.e.sltiu(R_T1, R_T0, 1);
				c.e.sll(R_T1, R_T1, 1);
				c.e.or_(R_S5, R_S5, R_T1);
			}
			else /* 0x9a SUBW */
			{
				c.e.ori(R_S5, R_S5, 0x01); /* C = 1 */
				c.e.move(R_A0, R_S1);
				c.e.move(R_V0, R_T4);
				c.e.jal((const void *)ps2_smp_alg_sbc);
				c.e.nop();
				c.e.move(R_S1, R_V0);
				c.e.move(R_A0, R_S3);
				c.e.srl(R_V0, R_T5, 8);
				c.e.jal((const void *)ps2_smp_alg_sbc);
				c.e.nop();
				c.e.move(R_S3, R_V0);
				c.e.or_(R_T0, R_S1, R_S3);
				c.e.andi(R_S5, R_S5, 0xFD);
				c.e.sltiu(R_T1, R_T0, 1);
				c.e.sll(R_T1, R_T1, 1);
				c.e.or_(R_S5, R_S5, R_T1);
			}
			break;
		}

		/* ---- 1-Bit Operations (MOV1 / AND1 / OR1 / EOR1 / NOT1) ---- */
		case 0xaa: case 0xca: case 0x4a: case 0x6a: case 0x8a: case 0xea: case 0x0a: case 0x2a:
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t raw = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			uint16_t b = raw >> 13;
			uint16_t addr = raw & 0x1FFFu;
			c.set_spr16_const(SPR_SBIT, b);
			c.set_spr16_const(op == 0xaa ? SPR_SSP : SPR_SDP, addr);
			c.emit_r8_const(addr);
			if (op == 0xca)
			{
				c.add_cyc(1);
				c.e.andi(R_T0, R_S5, 1);
				c.e.sll(R_T0, R_T0, b);
				c.e.andi(R_T4, R_V0, ~(1 << b) & 0xFF);
				c.e.or_(R_T4, R_T4, R_T0);
				c.set_spr16_reg(SPR_SRD, R_T4);
				c.e.li16(R_A0, addr);
				c.emit_w8_gen(R_T4, c.pc, false);
			}
			else if (op == 0xea)
			{
				c.e.xori(R_T4, R_V0, 1 << b);
				c.set_spr16_reg(SPR_SRD, R_T4);
				c.e.li16(R_A0, addr);
				c.emit_w8_gen(R_T4, c.pc, false);
			}
			else
			{
				c.set_spr16_reg(SPR_SRD, R_V0);
				if (op == 0x8a || op == 0x0a || op == 0x2a)
					c.add_cyc(1);
				c.e.srl(R_T0, R_V0, b);
				c.e.andi(R_T0, R_T0, 1);
				if (op == 0x6a || op == 0x2a)
					c.e.xori(R_T0, R_T0, 1);
				if (op == 0xaa)
				{
					c.e.andi(R_S5, R_S5, 0xFE);
					c.e.or_(R_S5, R_S5, R_T0);
				}
				else if (op == 0x4a || op == 0x6a)
				{
					c.e.ori(R_T0, R_T0, 0xFE);
					c.e.and_(R_S5, R_S5, R_T0);
				}
				else if (op == 0x8a)
					c.e.xor_(R_S5, R_S5, R_T0);
				else
					c.e.or_(R_S5, R_S5, R_T0);
			}
			break;
		}

		/* ---- RMW Operations ---- */
		case 0xbc: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_INC, R_S1); break;
		case 0x3d: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_INC, R_S2); break;
		case 0xfc: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_INC, R_S3); break;
		case 0x9c: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_DEC, R_S1); break;
		case 0x1d: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_DEC, R_S2); break;
		case 0xdc: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_DEC, R_S3); break;
		case 0x1c: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_ASL, R_S1); break;
		case 0x5c: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_LSR, R_S1); break;
		case 0x3c: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_ROL, R_S1); break;
		case 0x7c: c.add_cyc(1); c.emit_rmw_val(SmpCtx::SR_ROR, R_S1); break;

		case 0xab: case 0x8b: case 0x0b: case 0x4b: case 0x2b: case 0x6b: /* RMW dp */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			SmpCtx::SmpRmw rop = op == 0xab ? SmpCtx::SR_INC : op == 0x8b ? SmpCtx::SR_DEC :
					     op == 0x0b ? SmpCtx::SR_ASL : op == 0x4b ? SmpCtx::SR_LSR :
					     op == 0x2b ? SmpCtx::SR_ROL : SmpCtx::SR_ROR;
			c.emit_rmw_val(rop, R_V0);
			c.e.move(R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.emit_dp_w8_const(dp8, R_T4, c.pc, false);
			break;
		}
		case 0xbb: case 0x9b: case 0x1b: case 0x5b: case 0x3b: case 0x7b: /* RMW dp+X */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			c.pc++;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, dp8);
			c.e.addiu(R_T4, R_S2, dp8);
			c.emit_dp_r8_dyn(R_T4);
			SmpCtx::SmpRmw rop = op == 0xbb ? SmpCtx::SR_INC : op == 0x9b ? SmpCtx::SR_DEC :
					     op == 0x1b ? SmpCtx::SR_ASL : op == 0x5b ? SmpCtx::SR_LSR :
					     op == 0x3b ? SmpCtx::SR_ROL : SmpCtx::SR_ROR;
			c.emit_rmw_val(rop, R_V0);
			c.e.move(R_T5, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T5);
			c.emit_dp_w8_dyn(R_T4, R_T5, c.pc, false);
			break;
		}
		case 0xac: case 0x8c: case 0x0c: case 0x4c: case 0x2c: case 0x6c: /* RMW !abs */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, addr);
			c.emit_r8_const(addr);
			SmpCtx::SmpRmw rop = op == 0xac ? SmpCtx::SR_INC : op == 0x8c ? SmpCtx::SR_DEC :
					     op == 0x0c ? SmpCtx::SR_ASL : op == 0x4c ? SmpCtx::SR_LSR :
					     op == 0x2c ? SmpCtx::SR_ROL : SmpCtx::SR_ROR;
			c.emit_rmw_val(rop, R_V0);
			c.e.move(R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.e.li16(R_A0, addr);
			c.emit_w8_gen(R_T4, c.pc, false);
			break;
		}
		case 0x0e: case 0x4e: /* TSET1 / TCLR1 !abs */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t addr = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SDP, addr);
			c.emit_r8_const(addr);
			c.e.move(R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.e.subu(R_T0, R_S1, R_T4);
			c.e.andi(R_T0, R_T0, 0xFF);
			c.set_zn8(R_T0);
			/* Second read before write (6 cycles total, matches oppseudo_rmw.cpp:223). */
			c.emit_r8_const(addr);
			if (op == 0x0e)
				c.e.or_(R_T4, R_T4, R_S1);
			else
			{
				c.e.xori(R_T0, R_S1, 0xFF);
				c.e.and_(R_T4, R_T4, R_T0);
			}
			c.e.li16(R_A0, addr);
			c.emit_w8_gen(R_T4, c.pc, false);
			break;
		}
		case 0x3a: case 0x1a: /* INCW / DECW dp */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			if (!c.dp_p && (dp8 == 0xF0u || dp8 == 0xF1u)) { ok = false; break; }
			c.pc++;
			c.add_cyc(1);
			uint16_t pbase = c.dp_p ? 0x0100u : 0x0000u;
			c.emit_r8_const(pbase | dp8);
			c.e.addiu(R_T4, R_V0, (op == 0x3a) ? 1 : -1);
			c.e.andi(R_T4, R_T4, 0xFFFF);
			c.set_spr16_const(SPR_SDP, (uint16_t)dp8 + 1u);
			c.e.andi(R_T0, R_T4, 0xFF);
			c.emit_dp_w8_const(dp8, R_T0, c.pc, false);
			c.emit_r8_const(pbase | (uint8_t)(dp8 + 1u));
			c.e.sll(R_V0, R_V0, 8);
			c.e.addu(R_T4, R_T4, R_V0);
			c.e.andi(R_T4, R_T4, 0xFFFF);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.e.srl(R_T0, R_T4, 8);
			c.emit_dp_w8_const((uint8_t)(dp8 + 1u), R_T0, c.pc, false);
			c.set_zn16(R_T4);
			break;
		}

		/* ---- Branches, Jumps, Calls, Returns ---- */
		case 0x2f: /* BRA rel */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t raw = c.rd_code8(0);
			int8_t disp = (int8_t)raw;
			c.pc++;
			c.add_cyc(3);
			c.set_spr16_const(SPR_SRD, raw);
			uint16_t target = (uint16_t)((int32_t)c.pc + disp);
			if (is_smp_idle_loop(target, c.pc, c.dp_p, c.ipl_en))
			{
				c.flush_opnum(c.last_op);
				c.flush_cyc();
				c.e.li16(R_A0, target);
				c.e.jal((const void *)ps2_smp_jit_idle);
				c.e.addiu(R_A1, R_ZERO, disp);
				c.emit_direct_link(target, c.cur_key_hi());
			}
			else
			{
				c.emit_end_jump(target);
			}
			ended = true;
			break;
		}
		case 0xf0: case 0xd0: case 0xb0: case 0x90: case 0x70: case 0x50: case 0x30: case 0x10:
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t raw = c.rd_code8(0);
			int8_t disp = (int8_t)raw;
			c.pc++;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SRD, raw);
			uint16_t target = (uint16_t)((int32_t)c.pc + disp);
			int mask = (op == 0xf0 || op == 0xd0) ? 0x02 :
				   (op == 0xb0 || op == 0x90) ? 0x01 :
				   (op == 0x70 || op == 0x50) ? 0x40 : 0x80;
			bool take_nz = (op == 0xf0 || op == 0xb0 || op == 0x70 || op == 0x30);
			c.e.andi(R_T0, R_S5, mask);
			uint32_t *br = take_nz ? c.e.bnez(R_T0) : c.e.beqz(R_T0);
			c.e.nop();
			c.record_taken_stub(br, target, 2, true, disp);
			break;
		}
		/* BBS / BBC dp.bit, rel */
		case 0x03: case 0x23: case 0x43: case 0x63: case 0x83: case 0xa3: case 0xc3: case 0xe3:
		case 0x13: case 0x33: case 0x53: case 0x73: case 0x93: case 0xb3: case 0xd3: case 0xf3:
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			uint8_t raw = c.rd_code8(1);
			c.pc += 2;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			c.set_spr16_reg(SPR_SSP, R_V0);
			c.add_cyc(2); /* readpc(rel) + op_io() */
			c.set_spr16_const(SPR_SRD, raw);
			uint16_t target = (uint16_t)((int32_t)c.pc + (int8_t)raw);
			c.e.andi(R_T0, R_V0, 1 << (op >> 5));
			uint32_t *br = (op & 0x10) ? c.e.beqz(R_T0) : c.e.bnez(R_T0);
			c.e.nop();
			c.record_taken_stub(br, target, 2, false, 0);
			break;
		}
		case 0x2e: case 0xde: /* CBNE dp, rel / CBNE dp+X, rel */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			uint8_t raw = c.rd_code8(1);
			c.pc += 2;
			c.set_spr16_const(SPR_SDP, dp8);
			if (op == 0x2e)
			{
				c.add_cyc(1);
				c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			}
			else
			{
				c.add_cyc(2);
				c.e.addiu(R_T2, R_S2, dp8);
				c.emit_dp_r8_dyn(R_T2);
			}
			c.set_spr16_reg(SPR_SSP, R_V0);
			c.add_cyc(2); /* readpc(rel) + op_io() */
			c.set_spr16_const(SPR_SRD, raw);
			uint16_t target = (uint16_t)((int32_t)c.pc + (int8_t)raw);
			uint32_t *br = c.e.bne(R_S1, R_V0);
			c.e.nop();
			c.record_taken_stub(br, target, 2, false, 0);
			break;
		}
		case 0x6e: /* DBNZ dp, rel */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint8_t dp8 = c.rd_code8(0);
			if (!c.dp_p && dp8 >= 0xF0u) { ok = false; break; }
			uint8_t raw = c.rd_code8(1);
			c.pc += 2;
			c.add_cyc(1);
			c.set_spr16_const(SPR_SDP, dp8);
			c.emit_r8_const((c.dp_p ? 0x0100u : 0x0000u) | dp8);
			c.e.addiu(R_T4, R_V0, -1);
			c.e.andi(R_T4, R_T4, 0xFFFF); /* uint16 --wr */
			c.set_spr16_reg(SPR_SWR, R_T4);
			c.e.andi(R_T4, R_T4, 0xFF);
			c.emit_dp_w8_const(dp8, R_T4, c.pc, false);
			c.add_cyc(1); /* readpc(rel) */
			c.set_spr16_const(SPR_SRD, raw);
			uint16_t target = (uint16_t)((int32_t)c.pc + (int8_t)raw);
			uint32_t *br = c.e.bnez(R_T4);
			c.e.nop();
			c.record_taken_stub(br, target, 2, false, 0);
			break;
		}
		case 0xfe: /* DBNZ Y, rel */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t raw = c.rd_code8(0);
			c.pc++;
			c.add_cyc(3);
			c.set_spr16_const(SPR_SRD, raw);
			c.e.addiu(R_S3, R_S3, -1);
			c.e.andi(R_S3, R_S3, 0xFF);
			uint16_t target = (uint16_t)((int32_t)c.pc + (int8_t)raw);
			uint32_t *br = c.e.bnez(R_S3);
			c.e.nop();
			c.record_taken_stub(br, target, 2, false, 0);
			break;
		}
		case 0x5f: /* JMP !abs */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t target = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(2);
			c.set_spr16_const(SPR_SRD, target);
			c.emit_end_jump(target);
			ended = true;
			break;
		}
		case 0x1f: /* JMP [!abs+X] */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t base = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(3);
			c.e.li16(R_T4, base);
			c.e.addu(R_T4, R_T4, R_S2);
			c.e.andi(R_T4, R_T4, 0xFFFF);
			c.set_spr16_reg(SPR_SDP, R_T4);
			c.emit_r8_dyn(R_T4);
			c.e.move(R_T5, R_V0);
			c.e.addiu(R_A0, R_T4, 1);
			c.emit_r8_dyn(R_A0);
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T5, R_T5, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T5);
			uint32_t kh = c.cur_key_hi();
			if (kh != c.entry_key_hi)
			{
				c.e.lui(R_T0, (int)(kh >> 16));
				c.e.sw(R_T0, SPR_SKEY_HI, R_S7);
			}
			c.flush_opnum(c.last_op);
			c.flush_cyc();
			c.e.j((const void *)ps2_smp_jit_chain);
			c.e.move(R_A0, R_T5);
			ended = true;
			break;
		}
		case 0x3f: /* CALL !abs */
		{
			if (!c.can_fetch(2)) { ok = false; break; }
			uint16_t target = c.rd_code16(0);
			c.pc += 2;
			c.add_cyc(5);
			c.set_spr16_const(SPR_SRD, target);
			c.e.li16(R_T2, c.pc >> 8);
			c.emit_push8(R_T2);
			c.e.li16(R_T2, c.pc & 0xFFu);
			c.emit_push8(R_T2);
			c.emit_end_jump(target);
			ended = true;
			break;
		}
		case 0x4f: /* PCALL upage */
		{
			if (!c.can_fetch(1)) { ok = false; break; }
			uint8_t up = c.rd_code8(0);
			c.pc++;
			c.add_cyc(3);
			c.set_spr16_const(SPR_SRD, up);
			c.e.li16(R_T2, c.pc >> 8);
			c.emit_push8(R_T2);
			c.e.li16(R_T2, c.pc & 0xFFu);
			c.emit_push8(R_T2);
			c.emit_end_jump((uint16_t)(0xFF00u | up));
			ended = true;
			break;
		}
		/* TCALL 0..15 */
		case 0x01: case 0x11: case 0x21: case 0x31: case 0x41: case 0x51: case 0x61: case 0x71:
		case 0x81: case 0x91: case 0xa1: case 0xb1: case 0xc1: case 0xd1: case 0xe1: case 0xf1:
		{
			uint16_t vec = (uint16_t)(0xFFDEu - ((op >> 4) << 1));
			c.set_spr16_const(SPR_SDP, vec);
			c.emit_r8_const(vec);
			c.e.move(R_T4, R_V0);
			c.emit_r8_const((uint16_t)(vec + 1u));
			c.e.sll(R_V0, R_V0, 8);
			c.e.or_(R_T4, R_T4, R_V0);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.add_cyc(3);
			c.e.li16(R_T2, c.pc >> 8);
			c.emit_push8(R_T2);
			c.e.li16(R_T2, c.pc & 0xFFu);
			c.emit_push8(R_T2);
			uint32_t kh = c.cur_key_hi();
			if (kh != c.entry_key_hi)
			{
				c.e.lui(R_T0, (int)(kh >> 16));
				c.e.sw(R_T0, SPR_SKEY_HI, R_S7);
			}
			c.flush_opnum(c.last_op);
			c.flush_cyc();
			c.e.j((const void *)ps2_smp_jit_chain);
			c.e.move(R_A0, R_T4);
			ended = true;
			break;
		}
		case 0x6f: /* RET */
		{
			c.emit_pop8(R_T4);
			c.emit_pop8(R_T5);
			c.add_cyc(2);
			c.e.sll(R_T5, R_T5, 8);
			c.e.or_(R_T4, R_T4, R_T5);
			c.set_spr16_reg(SPR_SRD, R_T4);
			uint32_t kh = c.cur_key_hi();
			if (kh != c.entry_key_hi)
			{
				c.e.lui(R_T0, (int)(kh >> 16));
				c.e.sw(R_T0, SPR_SKEY_HI, R_S7);
			}
			c.flush_opnum(c.last_op);
			c.flush_cyc();
			c.e.j((const void *)ps2_smp_jit_chain);
			c.e.move(R_A0, R_T4);
			ended = true;
			break;
		}
		case 0x7f: /* RET1 */
		{
			c.emit_pop8(R_S5);
			c.emit_pop8(R_T4);
			c.emit_pop8(R_T5);
			c.add_cyc(2);
			c.e.sll(R_T5, R_T5, 8);
			c.e.or_(R_T4, R_T4, R_T5);
			c.set_spr16_reg(SPR_SRD, R_T4);
			c.flush_opnum(c.last_op);
			c.flush_cyc();
			c.e.j((const void *)ps2_smp_jit_chain_psw);
			c.e.move(R_A0, R_T4);
			ended = true;
			break;
		}

		default:
			/* Rare / halt opcodes (BRK 0x0f, DIV 0x9e, DAA 0xdf, DAS 0xbe, SLEEP 0xef, STOP 0xff):
			 * step cleanly in ee_enter()'s interpreter! */
			ok = false;
			break;
		}

		if (!ok || c.e.overflow)
		{
			c.pc = insn_pc;
			c.e.p = save_p;
			c.pending_cyc = save_pending;
			c.max_cyc = save_max;
			c.max_taken_cyc = save_max_taken;
			c.last_op = save_last_op;
			c.num_stubs = save_stubs;
			c.dp_p = save_dp_p;
			must_exit = true;
			break;
		}
		insns++;
	}

	if (insns == 0 || c.e.overflow)
	{
		if (insns == 0)
		{
			if (!(start_pc >= 0xFFC0u && ipl_en))
			{
				uint32_t pg = start_pc >> 8;
				((uint32_t *)(0x70000000u + SPR_SWCODE))[pg >> 5] |= (1u << (pg & 31u));
			}
			return smp_insert(tag, SMP_REJECT, SMP_REJECT_CYC);
		}
		return NULL;
	}

	if (c.max_taken_cyc > c.max_cyc)
		c.max_cyc = c.max_taken_cyc;

	if (!ended)
	{
		if (must_exit)
			c.emit_exit(c.pc, true);
		else
			c.emit_end_jump(c.pc);
	}

	for (int i = 0; i < c.num_stubs; i++)
	{
		const SmpCtx::TakenStub &st = c.stubs[i];
		c.e.patch_br(st.br_insn);
		if (st.key_hi != c.entry_key_hi)
		{
			c.e.lui(R_T0, (int)(st.key_hi >> 16));
			c.e.sw(R_T0, SPR_SKEY_HI, R_S7);
		}
		c.flush_opnum(st.last_op);
		c.e.addiu(R_S0, R_S0, st.pending_cyc_taken);
		if (st.idle_loop)
		{
			c.e.li16(R_A0, st.target_pc);
			c.e.jal((const void *)ps2_smp_jit_idle);
			c.e.addiu(R_A1, R_ZERO, st.idle_disp);
		}
		c.emit_direct_link(st.target_pc, st.key_hi);
	}

	if (c.e.overflow)
		return NULL;

	/* Arm 256-byte page write-guards for every apuram byte decoded into this block
	 * (including up to 12 bytes before start_pc if idle-loop lookahead inspected them). */
	{
		uint32_t *wcode = (uint32_t *)(0x70000000u + SPR_SWCODE);
		uint32_t lo = (start_pc >= 0x020Cu) ? (start_pc - 12u) : 0x0200u;
		uint32_t hi = (c.pc > start_pc) ? (uint32_t)(c.pc - 1u) : (uint32_t)start_pc;
		for (uint32_t pg = (lo >> 8); pg <= (hi >> 8); pg++)
		{
			if (pg == 0xFFu && ipl_en && lo >= 0xFFC0u)
				continue;
			wcode[(pg >> 5) & 7u] |= (1u << (pg & 31u));
		}
	}

	uint32_t words = (uint32_t)(c.e.p - c.e.base);
	uint32_t aligned_words = (words + 3u) & ~3u;
	smp_used += aligned_words;
	ps2_smp_jit_stat_blocks++;
	ps2_smp_jit_stat_bytes = smp_used * 4u;

	FlushCache(0);
	FlushCache(2);

	return smp_insert(tag, (void *)c.e.base, c.max_cyc);
}

bool ps2_smp_jit_exec(void)
{
	if (__builtin_expect(!ps2_smp_jit_enabled || (!smp_ready && !smp_ensure_alloc()), 0))
		return false;

	SNES::SMP &s = SNES::smp;
	int32_t clk0 = s.clock;
	if (clk0 > -6)
		return false;

	uint16_t pc0 = s.regs.pc;
	bool ipl_en = s.status.iplrom_enable;
	if (!smp_pc_compilable(pc0, ipl_en))
		return false;

	uint8_t psw0 = (uint8_t)(unsigned)s.regs.p;
	bool dp_p = (psw0 & 0x20u) != 0;
	uint32_t key_hi = 0x80000000u | (ipl_en ? 0x00020000u : 0u) | (dp_p ? 0x00010000u : 0u);
	uint32_t tag = key_hi | pc0;

	const SmpJitEntry *ent = smp_lookup(tag);
	if (!ent)
	{
		ent = smp_compile_block(tag, key_hi, pc0, dp_p, ipl_en);
		if (!ent)
			return false;
	}
	if (ent->code == SMP_REJECT || clk0 + ent->max_cyc >= 0)
		return false;

	*(uint16_t *)(0x70000000u + SPR_SRD) = s.rd;
	*(uint16_t *)(0x70000000u + SPR_SWR) = s.wr;
	*(uint16_t *)(0x70000000u + SPR_SDP) = s.dp;
	*(uint16_t *)(0x70000000u + SPR_SSP) = s.sp;
	*(uint16_t *)(0x70000000u + SPR_SYA) = s.ya;
	*(uint16_t *)(0x70000000u + SPR_SBIT) = s.bit;
	*(uint32_t *)(0x70000000u + SPR_SOPNUM) = s.opcode_number;
	*(uint32_t *)(0x70000000u + SPR_SKEY_HI) = key_hi;
	*(int32_t *)(0x70000000u + SPR_SSYNC) = clk0;

	SmpJitRegs r;
	r.clock = clk0;
	r.pc = pc0;
	r.a = s.regs.B.a;
	r.x = s.regs.x;
	r.y = s.regs.B.y;
	r.sp = s.regs.sp;
	r.psw = psw0;
	r.pad = 0;

	ps2_smp_jit_enter(ent->code, s.apuram, &r);

	smp_sync_clock(r.clock);
	s.regs.pc = r.pc;
	s.regs.B.a = r.a;
	s.regs.x = r.x;
	s.regs.B.y = r.y;
	s.regs.sp = r.sp;
	s.regs.p = r.psw;
	s.rd = *(const uint16_t *)(0x70000000u + SPR_SRD);
	s.wr = *(const uint16_t *)(0x70000000u + SPR_SWR);
	s.dp = *(const uint16_t *)(0x70000000u + SPR_SDP);
	s.sp = *(const uint16_t *)(0x70000000u + SPR_SSP);
	s.ya = *(const uint16_t *)(0x70000000u + SPR_SYA);
	s.bit = *(const uint16_t *)(0x70000000u + SPR_SBIT);
	s.opcode_number = *(const uint32_t *)(0x70000000u + SPR_SOPNUM);
	return true;
}

#else

void ps2_smp_jit_init(void) {}
void ps2_smp_jit_reset(void) {}
void ps2_smp_jit_full_reset(void) {}
bool ps2_smp_jit_exec(void) { return false; }

#endif
