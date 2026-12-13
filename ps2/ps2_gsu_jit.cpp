/* R5900 SuperFX (GSU-1 / GSU-2) dynamic recompiler (see ps2_gsu_jit.h).
 *
 * Compiles ROM-resident SuperFX blocks into native R5900 code with:
 *   - Compile-time prefix folding (TO / FROM / WITH / ALT1 / ALT2 / ALT3 emit 0 insns)
 *   - Direct self-loop back-edges (LOOP + delay slot, BRA / Bcc + delay slot)
 *   - Patchable direct block-to-block links (jal link_tramp -> j target_code)
 *   - Leaf assembly 2bpp/4bpp/8bpp PLOT helpers
 *   - 100% exact GSU master-cycle and 512-byte instruction-cache line accounting
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <malloc.h>

#ifdef _MIPS_ARCH_R5900
extern "C" {
#include <kernel.h>
}
#endif

#include "snes9x.h"
#include "fxinst.h"
#include "fxemu.h"
#include "ps2_gsu_jit.h"

uint32_t ps2_gsu_jit_stat_blocks = 0;
uint32_t ps2_gsu_jit_stat_bytes = 0;
uint32_t ps2_gsu_jit_stat_resets = 0;
uint32_t ps2_gsu_clean_key = 0xFFFFFFFFu;

#ifdef _MIPS_ARCH_R5900

/* Verify FxRegs_s offsets assumed by ps2_gsu_jit_asm.S */
static_assert(offsetof(FxRegs_s, avReg) == 0x000, "avReg offset");
static_assert(offsetof(FxRegs_s, vColorReg) == 0x040, "vColorReg offset");
static_assert(offsetof(FxRegs_s, vPlotOptionReg) == 0x044, "vPlotOptionReg offset");
static_assert(offsetof(FxRegs_s, vStatusReg) == 0x048, "vStatusReg offset");
static_assert(offsetof(FxRegs_s, vCacheBaseReg) == 0x058, "vCacheBaseReg offset");
static_assert(offsetof(FxRegs_s, vPipe) == 0x06D, "vPipe offset");
static_assert(offsetof(FxRegs_s, vSign) == 0x074, "vSign offset");
static_assert(offsetof(FxRegs_s, vZero) == 0x078, "vZero offset");
static_assert(offsetof(FxRegs_s, vCarry) == 0x07C, "vCarry offset");
static_assert(offsetof(FxRegs_s, vOverflow) == 0x080, "vOverflow offset");
static_assert(offsetof(FxRegs_s, apvScreen) == 0x0B8, "apvScreen offset");
static_assert(offsetof(FxRegs_s, x) == 0x138, "x offset");
static_assert(offsetof(FxRegs_s, vScreenHeight) == 0x1B8, "vScreenHeight offset");
static_assert(offsetof(FxRegs_s, pvRamBank) == 0x1D0, "pvRamBank offset");
static_assert(offsetof(FxRegs_s, pvRomBank) == 0x1D4, "pvRomBank offset");
static_assert(offsetof(FxRegs_s, pvPrgBank) == 0x1D8, "pvPrgBank offset");
static_assert(offsetof(FxRegs_s, bCacheActive) == 0x5EC, "bCacheActive offset");
static_assert(offsetof(FxRegs_s, vCycles) == 0x804, "vCycles offset");
static_assert(offsetof(FxRegs_s, vCacheMask) == 0x808, "vCacheMask offset");
static_assert(offsetof(FxRegs_s, vCostCache) == 0x80C, "vCostCache offset");
static_assert(offsetof(FxRegs_s, vCostMem) == 0x810, "vCostMem offset");

struct GsuEnterArgs
{
	void *gsu;
	uint32_t budget;
	uint32_t cycles_rem;
	uint32_t tag_hi;
	void *sets;
	int *out_clean;
};
static_assert(offsetof(GsuEnterArgs, gsu) == 0, "gsu");
static_assert(offsetof(GsuEnterArgs, budget) == 4, "budget");
static_assert(offsetof(GsuEnterArgs, cycles_rem) == 8, "cycles_rem");
static_assert(offsetof(GsuEnterArgs, tag_hi) == 12, "tag_hi");
static_assert(offsetof(GsuEnterArgs, sets) == 16, "sets");
static_assert(offsetof(GsuEnterArgs, out_clean) == 20, "out_clean");

extern "C" {
void ps2_gsu_jit_enter(void *code, GsuEnterArgs *args);
void ps2_gsu_jit_exit_pc(void);
void ps2_gsu_jit_exit_raw(void);
void ps2_gsu_jit_chain(void);
void ps2_gsu_jit_chain_nop(void);
void ps2_gsu_jit_check_target(void);
void ps2_gsu_jit_link_tramp(void);
void ps2_gsu_jit_link_tramp_chk(void);
void ps2_gsu_plot_mode0(void);
void ps2_gsu_plot_mode1(void);
void ps2_gsu_plot_span_mode1(void);
void ps2_gsu_plot_mode3(void);
}

static void ps2_gsu_cmode_recompute(void)
{
	if (GSU.vPlotOptionReg & PLOT_OBJECT)
		GSU.vScreenHeight = 256;
	else
		GSU.vScreenHeight = GSU.vScreenRealHeight;
	fx_computeScreenPointers();
}

static void ps2_gsu_cache_flush(uint32_t new_cbr)
{
	fx_flushCache();
	GSU.vCacheBaseReg = new_cbr;
	GSU.bCacheActive = TRUE;
}

/* ---- Block Cache (512 sets x 4 ways) & 256 KB Code Buffer ----------- */

#define GSU_SETS        4096
#define GSU_SET_MASK    (GSU_SETS - 1)
#define GSU_WAYS        4
#define GSU_CODE_WORDS  (512 * 1024) /* 2 MB */
#define GSU_MAX_INSNS   24
#define GSU_MAX_NLINES  15
#define GSU_REJECT      ((void *)ps2_gsu_jit_exit_pc)

struct GsuJitEntry
{
	uint32_t tag;
	void *code;
	uint32_t meta;
	uint32_t pad;
};
static_assert(sizeof(GsuJitEntry) == 16, "GsuJitEntry size");

#define GSU_L0_SIZE     128
#define GSU_L0_MASK     (GSU_L0_SIZE - 1)
static GsuJitEntry gsu_l0[GSU_L0_SIZE] __attribute__((aligned(64)));
static GsuJitEntry (*gsu_sets)[GSU_WAYS] = NULL;
static uint32_t *gsu_code = NULL;
static uint32_t gsu_used = 0;
static bool gsu_ready = false;

static inline uint32_t gsu_set_index(uint32_t tag)
{
	return (tag ^ (tag >> 11) ^ (tag >> 20)) & GSU_SET_MASK;
}

static inline const GsuJitEntry *gsu_lookup(uint32_t tag)
{
	const GsuJitEntry *s = gsu_sets[gsu_set_index(tag)];
	if (s[0].tag == tag) return &s[0];
	if (s[1].tag == tag) return &s[1];
	if (s[2].tag == tag) return &s[2];
	if (s[3].tag == tag) return &s[3];
	return NULL;
}

static const GsuJitEntry *gsu_insert(uint32_t tag, void *code, uint32_t meta, uint32_t uncond_lines = 0)
{
	GsuJitEntry *s = gsu_sets[gsu_set_index(tag)];
	for (int i = 0; i < GSU_WAYS; i++)
	{
		if (s[i].tag == 0 || s[i].tag == tag)
		{
			s[i].tag = tag;
			s[i].code = code;
			s[i].meta = meta;
			s[i].pad = uncond_lines;
			return &s[i];
		}
	}
	s[3] = s[2];
	s[2] = s[1];
	s[1] = s[0];
	s[0].tag = tag;
	s[0].code = code;
	s[0].meta = meta;
	s[0].pad = uncond_lines;
	return &s[0];
}

static bool gsu_alloc_failed = false;

static __attribute__((noinline, cold)) bool gsu_ensure_alloc(void)
{
	if (gsu_ready)
		return true;
	if (gsu_alloc_failed)
		return false;
	if (!gsu_sets)
		gsu_sets = (GsuJitEntry (*)[GSU_WAYS])memalign(64, GSU_SETS * sizeof(*gsu_sets));
	if (!gsu_code)
		gsu_code = (uint32_t *)memalign(64, GSU_CODE_WORDS * sizeof(uint32_t));
	if (!gsu_sets || !gsu_code)
	{
		gsu_alloc_failed = true;
		return false;
	}
	memset(gsu_sets, 0, GSU_SETS * sizeof(*gsu_sets));
	memset(gsu_l0, 0, sizeof(gsu_l0));
	gsu_used = 0;
	gsu_ready = true;
	return true;
}

void ps2_gsu_jit_reset(void)
{
	ps2_gsu_clean_key = 0xFFFFFFFFu;
	memset(gsu_l0, 0, sizeof(gsu_l0));
	if (!gsu_ready)
		return;
	memset(gsu_sets, 0, GSU_SETS * sizeof(*gsu_sets));
	gsu_used = 0;
	ps2_gsu_jit_stat_blocks = 0;
	ps2_gsu_jit_stat_bytes = 0;
	ps2_gsu_jit_stat_resets++;
	FlushCache(0);
	FlushCache(2);
}

/* ---- Minimal MIPS III / R5900 Emitter ------------------------------- */

enum GsuMipsReg
{
	R_ZERO = 0, R_AT = 1, R_V0 = 2, R_V1 = 3,
	R_A0 = 4, R_A1 = 5, R_A2 = 6, R_A3 = 7,
	R_T0 = 8, R_T1 = 9, R_T2 = 10, R_T3 = 11,
	R_T4 = 12, R_T5 = 13, R_T6 = 14, R_T7 = 15,
	R_S0 = 16, /* &GSU */
	R_S1 = 17, /* cycles_rem */
	R_S2 = 18, /* vSign */
	R_S3 = 19, /* vZero */
	R_S4 = 20, /* vCarry */
	R_S5 = 21, /* pvRamBank */
	R_S6 = 22, /* pvRomBank */
	R_S7 = 23, /* vOverflow */
	R_T8 = 24, R_T9 = 25,
	R_SP = 29, R_FP = 30, R_RA = 31
};

struct GsuEmit
{
	uint32_t *base;
	uint32_t *p;
	uint32_t *limit;
	bool overflow;

	inline void raw(uint32_t w)
	{
		if (p < limit)
			*p++ = w;
		else
			overflow = true;
	}
	inline void rtype(int rs, int rt, int rd, int sa, int fn)
	{
		raw(((uint32_t)rs << 21) | ((uint32_t)rt << 16) | ((uint32_t)rd << 11) |
		    ((uint32_t)sa << 6) | (uint32_t)fn);
	}
	inline void itype(int op, int rs, int rt, int imm)
	{
		raw(((uint32_t)op << 26) | ((uint32_t)rs << 21) | ((uint32_t)rt << 16) |
		    ((uint32_t)imm & 0xFFFFu));
	}
	inline void jtype(int op, const void *target)
	{
		uint32_t a = (uint32_t)(uintptr_t)target;
		raw(((uint32_t)op << 26) | ((a >> 2) & 0x03FFFFFFu));
	}

	inline void nop() { raw(0); }
	inline void move(int d, int s) { rtype(s, 0, d, 0, 0x25); }
	inline void addu(int d, int s, int t) { rtype(s, t, d, 0, 0x21); }
	inline void subu(int d, int s, int t) { rtype(s, t, d, 0, 0x23); }
	inline void and_(int d, int s, int t) { rtype(s, t, d, 0, 0x24); }
	inline void or_(int d, int s, int t) { rtype(s, t, d, 0, 0x25); }
	inline void xor_(int d, int s, int t) { rtype(s, t, d, 0, 0x26); }
	inline void nor(int d, int s, int t) { rtype(s, t, d, 0, 0x27); }
	inline void slt(int d, int s, int t) { rtype(s, t, d, 0, 0x2A); }
	inline void sltu(int d, int s, int t) { rtype(s, t, d, 0, 0x2B); }
	inline void sll(int d, int t, int sa) { rtype(0, t, d, sa, 0x00); }
	inline void srl(int d, int t, int sa) { rtype(0, t, d, sa, 0x02); }
	inline void sra(int d, int t, int sa) { rtype(0, t, d, sa, 0x03); }
	inline void srlv(int d, int t, int s) { rtype(s, t, d, 0, 0x06); }
	inline void mult(int s, int t) { rtype(s, t, 0, 0, 0x18); }
	inline void mflo(int d) { rtype(0, 0, d, 0, 0x12); }

	inline void addiu(int t, int s, int imm) { itype(0x09, s, t, imm); }
	inline void slti(int t, int s, int imm) { itype(0x0A, s, t, imm); }
	inline void sltiu(int t, int s, int imm) { itype(0x0B, s, t, imm); }
	inline void andi(int t, int s, int imm) { itype(0x0C, s, t, imm); }
	inline void ori(int t, int s, int imm) { itype(0x0D, s, t, imm); }
	inline void xori(int t, int s, int imm) { itype(0x0E, s, t, imm); }
	inline void lui(int t, int imm) { itype(0x0F, 0, t, imm); }

	inline void lbu(int t, int off, int b) { itype(0x24, b, t, off); }
	inline void lhu(int t, int off, int b) { itype(0x25, b, t, off); }
	inline void lw(int t, int off, int b) { itype(0x23, b, t, off); }
	inline void sb(int t, int off, int b) { itype(0x28, b, t, off); }
	inline void sw(int t, int off, int b) { itype(0x2B, b, t, off); }

	inline uint32_t *beq(int s, int t) { uint32_t *w = p; itype(0x04, s, t, 0); return w; }
	inline uint32_t *bne(int s, int t) { uint32_t *w = p; itype(0x05, s, t, 0); return w; }
	inline void patch_br_to(uint32_t *br, const uint32_t *target)
	{
		if (br < base || br >= limit)
			return;
		int32_t rel = (int32_t)(target - (br + 1));
		*br = (*br & 0xFFFF0000u) | ((uint32_t)rel & 0xFFFFu);
	}
	inline void patch_br(uint32_t *br) { patch_br_to(br, p); }

	inline void j(const void *target) { jtype(0x02, target); }
	inline void jal(const void *target) { jtype(0x03, target); }
	inline void li16(int t, uint32_t v) { ori(t, R_ZERO, (int)(v & 0xFFFFu)); }
};

/* ---- Compiler Helpers ----------------------------------------------- */

static bool gsu_is_safe_delay_slot(uint8_t op)
{
	/* Safe 1-byte non-prefix, non-control, non-R15-touching opcodes */
	switch (op)
	{
	case 0x01: /* NOP */
	case 0x03: /* LSR */
	case 0x04: /* ROL */
	case 0x30 ... 0x3b: /* STW (Rn) */
	case 0x40 ... 0x4b: /* LDW (Rn) */
	case 0x4c: /* PLOT */
	case 0x4d: /* SWAP */
	case 0x4e: /* COLOR */
	case 0x4f: /* NOT */
	case 0x50 ... 0x5e: /* ADD R0..R14 */
	case 0x60 ... 0x6e: /* SUB R0..R14 */
	case 0x70: /* MERGE */
	case 0x71 ... 0x7e: /* AND R1..R14 */
	case 0x80 ... 0x8e: /* MULT R0..R14 */
	case 0x90: /* SBK */
	case 0x95: /* SEX */
	case 0x96: /* ASR */
	case 0x97: /* ROR */
	case 0x9e: /* LOB */
	case 0x9f: /* FMULT */
	case 0xc0: /* HIB */
	case 0xc1 ... 0xce: /* OR R1..R14 */
	case 0xd0 ... 0xde: /* INC R0..R14 */
	case 0xdf: /* GETC */
	case 0xe0 ... 0xee: /* DEC R0..R14 */
	case 0xef: /* GETB */
		return true;
	default:
		return false;
	}
}

static inline bool gsu_is_prefix_op(uint8_t op)
{
	return (op >= 0x10 && op <= 0x2f) || (op >= 0x3d && op <= 0x3f) || (op >= 0xb0 && op <= 0xbf);
}

static inline void gsu_apply_prefix(uint8_t op, uint32_t &sreg, uint32_t &dreg, uint32_t &alt, uint32_t &flag_b)
{
	uint32_t n = op & 0x0Fu;
	if (op <= 0x1f)
		dreg = n;
	else if (op <= 0x2f)
	{
		flag_b = 1;
		sreg = dreg = n;
	}
	else if (op <= 0x3f)
	{
		alt = (op == 0x3d) ? 1u : (op == 0x3e) ? 2u : 3u;
		flag_b = 0;
	}
	else
		sreg = n;
}

static bool gsu_can_inline_prefixed_1byte(uint8_t op2, uint8_t ds_op)
{
	uint32_t sreg = 0, dreg = 0, alt = 0, flag_b = 0;
	gsu_apply_prefix(ds_op, sreg, dreg, alt, flag_b);
	if (flag_b)
	{
		if (op2 >= 0x10 && op2 <= 0x1e) return true; /* MOVE Rn (n != 15) */
		if (op2 >= 0xb0 && op2 <= 0xbf) return dreg != 15u; /* MOVES */
	}
	if (op2 == 0x4c && (alt & 1))
		return false; /* RPIX */
	switch (op2)
	{
	case 0x01:
	case 0x03:
	case 0x04:
	case 0x30 ... 0x3b:
	case 0x40 ... 0x4b:
	case 0x4c:
	case 0x4d:
	case 0x4e:
	case 0x4f:
	case 0x50 ... 0x5f:
	case 0x60 ... 0x6f:
	case 0x70 ... 0x7f:
	case 0x80 ... 0x8f:
	case 0x90:
	case 0x95:
	case 0x96:
	case 0x97:
	case 0x9e:
	case 0x9f:
	case 0xc0 ... 0xcf:
	case 0xd0 ... 0xdf:
	case 0xe0 ... 0xef:
	{
		bool writes_dreg = !(op2 == 0x01 || (op2 >= 0x30 && op2 <= 0x3b) || op2 == 0x4c || op2 == 0x4e ||
		                     (op2 >= 0x60 && op2 <= 0x6f && alt == 3) || op2 == 0x90 ||
		                     (op2 >= 0xd0 && op2 <= 0xdf) || (op2 >= 0xe0 && op2 <= 0xee));
		return !(writes_dreg && dreg == 15u);
	}
	default:
		return false;
	}
}

struct GsuTakenStub
{
	uint32_t *br_insn;
	uint16_t target_pc;
	uint8_t ds_op;
	uint8_t kind; /* 0 = self-loop w/ inline ds_op, 1 = external safe ds_op chain, 2 = raw exit w/ ds_op,
	               * 3 = dynamic LOOP self-check, 4 = inline BRA self-loop patch,
	               * 5 = prefix ds_op self-loop (target == start_pc+1 && prg[start_pc]==ds_op),
	               * 6 = prefix ds_op direct link (prg[target-1]==ds_op),
	               * 7 = prefix ds_op + inline 1-byte op2 at target + direct link (target+1) */
	int32_t pending_cyc;
};

struct GsuCompileCtx
{
	GsuEmit e;
	const uint8_t *prg;
	uint32_t tag_hi;
	uint32_t bank;
	uint32_t mode;
	bool cached;
	bool cache_active;
	bool cs;
	uint32_t f_cost;
	uint32_t cost_mem;
	uint32_t cost_mult;
	uint32_t cost_fmult;
	uint32_t cost_plot;

	uint16_t start_pc;
	uint16_t pc;
	uint16_t min_pc;
	uint16_t max_pc;
	uint16_t cache_base;
	uint32_t cache_mask;
	uint32_t *body_top;

	int32_t pending_cyc;
	int32_t total_cyc;
	int32_t max_cyc;

	GsuTakenStub stubs[16];
	int num_stubs;
	bool crossed_after_branch;

	inline void touch_pc(uint16_t addr)
	{
		if (addr < min_pc) min_pc = addr;
		if (addr > max_pc)
		{
			if (num_stubs > 0 && (addr >> 4) > (max_pc >> 4))
				crossed_after_branch = true;
			max_pc = addr;
		}
	}

	inline bool lines_fit(uint16_t lo, uint16_t hi) const
	{
		if (hi < lo) return false;
		uint32_t nl = ((hi >> 4) - (lo >> 4)) + 1u;
		return nl <= GSU_MAX_NLINES;
	}

	/* In cached mode, never cross a new line after a conditional branch (num_stubs > 0)
	 * so every line in [min_line..max_line] is unconditionally fetched and can be
	 * inline-filled in ps2_gsu_jit_exec with zero coldM stalls. Before any branch,
	 * allow up to 4 lines (<= 3u) even when cold so straddling LOOP bodies stay whole. */
	inline bool cached_line_ok(uint16_t addr, int cur_insns) const
	{
		if (!cached)
		{
			if (!cache_active || cur_insns == 0 || (addr >> 4) == (max_pc >> 4))
				return true;
			return num_stubs == 0 && ((uint32_t)(addr >> 4) - (uint32_t)(min_pc >> 4)) <= 3u;
		}
		uint32_t fca = (uint32_t)((addr - cache_base) & 0xFFFFu);
		if (fca >= 512u)
			return false;
		if (cur_insns == 0 || (addr >> 4) == (max_pc >> 4))
			return true;
		if (num_stubs == 0 && ((uint32_t)(addr >> 4) - (uint32_t)(min_pc >> 4)) <= 3u)
			return true;
		/* At 21.4 MHz (cs=1, e.g. Yoshi's Island), allow crossing into already-warm
		 * lines after branches (marks crossed_after_branch so inline fill is skipped). */
		if (cs && (cache_mask & (1u << (fca >> 4))) != 0)
			return true;
		return false;
	}

	inline void add_cyc(int32_t c)
	{
		pending_cyc += c;
		total_cyc += c;
		if (total_cyc > max_cyc)
			max_cyc = total_cyc;
	}

	inline void flush_cyc()
	{
		if (pending_cyc != 0)
		{
			e.addiu(R_S1, R_S1, -pending_cyc);
			pending_cyc = 0;
		}
	}

	inline void load_reg(int dst, uint32_t r, uint16_t cur_r15)
	{
		if (r == 15)
			e.li16(dst, cur_r15);
		else
			e.lw(dst, (int)(r * 4u), R_S0);
	}

	inline void store_reg(int src, uint32_t r)
	{
		e.sw(src, (int)(r * 4u), R_S0);
		if (r == 14)
		{
			/* EE_READR14: GSU.vRomBuffer = rom_bank[USEX16(reg[14])] */
			e.andi(R_T8, src, 0xFFFF);
			e.addu(R_T8, R_S6, R_T8);
			e.lbu(R_T8, 0, R_T8);
			e.sb(R_T8, (int)offsetof(FxRegs_s, vRomBuffer), R_S0);
		}
	}

	inline void emit_color_from(int reg_c)
	{
		/* reg_c holds color byte (low 8 bits) in R_T0 (clobbers R_T0, R_T1, R_T2, R_T3) */
		e.andi(R_T0, reg_c, 0xFF);
		e.lw(R_T1, (int)offsetof(FxRegs_s, vPlotOptionReg), R_S0);
		/* Fast path 1: neither PLOT_HIGHNIBBLE nor PLOT_FREEZEHIGH (~52% Yoshi, 100% sfx_bench) */
		e.andi(R_T2, R_T1, PLOT_HIGHNIBBLE | PLOT_FREEZEHIGH);
		uint32_t *br_fast = e.beq(R_T2, R_ZERO);
		e.andi(R_T2, R_T1, PLOT_HIGHNIBBLE);
		/* Fast path 2 (fallthrough!): PLOT_FREEZEHIGH only (~48% Yoshi) -> 0 taken branches */
		uint32_t *br_hi = e.bne(R_T2, R_ZERO);
		e.lw(R_T3, (int)offsetof(FxRegs_s, vColorReg), R_S0);
		e.andi(R_T3, R_T3, 0xF0);
		e.andi(R_T0, R_T0, 0x0F);
		e.or_(R_T0, R_T3, R_T0);
		uint32_t *br_done = e.beq(R_ZERO, R_ZERO);
		e.sw(R_T0, (int)offsetof(FxRegs_s, vColorReg), R_S0);
		/* Cold path: PLOT_HIGHNIBBLE set */
		e.patch_br(br_hi);
		e.andi(R_T3, R_T0, 0xF0);
		e.srl(R_T2, R_T0, 4);
		e.or_(R_T0, R_T3, R_T2);
		e.andi(R_T2, R_T1, PLOT_FREEZEHIGH);
		uint32_t *br_nofrz = e.beq(R_T2, R_ZERO);
		e.nop();
		e.lw(R_T3, (int)offsetof(FxRegs_s, vColorReg), R_S0);
		e.andi(R_T3, R_T3, 0xF0);
		e.andi(R_T0, R_T0, 0x0F);
		e.or_(R_T0, R_T3, R_T0);
		e.patch_br(br_nofrz);
		e.patch_br(br_fast);
		e.sw(R_T0, (int)offsetof(FxRegs_s, vColorReg), R_S0);
		e.patch_br(br_done);
	}

	/* Peek ahead in the current block: true iff the next non-prefix opcode
	 * will execute in this block and unconditionally overwrite S, Z, C, V
	 * without reading any flags (e.g. MERGE -> ADD -> SUB in Yoshi's loops). */
	bool next_clobbers_all_flags(uint16_t scan, int cur_insns) const
	{
		int32_t cyc_cap = cached ? 96 : 64;
		if (cur_insns + 1 >= GSU_MAX_INSNS || num_stubs >= 14 || total_cyc + (int32_t)f_cost >= cyc_cap)
			return false;
		uint32_t dr = 0, na = 0, fb = 0;
		for (int k = 0; k < 4; k++)
		{
			if (scan >= 0xFFE8u || !lines_fit(min_pc, (uint16_t)(scan + 1u)) ||
			    !cached_line_ok((uint16_t)(scan + 1u), cur_insns + 1))
				return false;
			uint8_t op = prg[scan];
			if (op >= 0x10 && op <= 0x1f && !fb) { dr = op & 15u; scan++; continue; }
			if (op >= 0x20 && op <= 0x2f)        { fb = 1; dr = op & 15u; scan++; continue; }
			if (op >= 0x3d && op <= 0x3f)        { na = (op == 0x3d) ? (na | 1u) : (op == 0x3e) ? (na | 2u) : 3u; fb = 0; scan++; continue; }
			if (op >= 0xb0 && op <= 0xbf && !fb) { scan++; continue; }
			if (op == 0x70 && dr != 15u)
				return true;
			if (op >= 0x50 && op <= 0x5f && (na & 1u) == 0u && dr != 15u)
				return true;
			if (op >= 0x60 && op <= 0x6f && na != 1u && (na == 3u || dr != 15u))
				return true;
			return false;
		}
		return false;
	}

	inline int32_t ds_extra_cycles(uint8_t ds_op) const
	{
		if (ds_op == 0x4c) return (int32_t)cost_plot;
		if ((ds_op >= 0x30 && ds_op <= 0x3b) || (ds_op >= 0x40 && ds_op <= 0x4b) || ds_op == 0x90)
			return (int32_t)(cost_mem << 1);
		if (ds_op >= 0x80 && ds_op <= 0x8e) return (int32_t)cost_mult;
		if (ds_op == 0x9f) return (int32_t)cost_fmult;
		if (ds_op == 0xef) return (int32_t)cost_mem;
		return 0;
	}

	/* Inline check whether a constant cached target's 16-byte line is warm
	 * (bCacheActive==1 is invariant in cached mode -> zero jal/jr BTAC misses!).
	 * Writes up to 2 branch instructions into br_cold_out[0..1] that jump to the
	 * cold exit stub on miss. */
	inline int emit_inline_cached_target_chk(uint16_t const_target, uint32_t **br_cold_out)
	{
		e.lhu(R_T0, (int)offsetof(FxRegs_s, vCacheBaseReg), R_S0);
		e.lw(R_T2, (int)offsetof(FxRegs_s, vCacheMask), R_S0);
		e.srl(R_T0, R_T0, 4);
		e.li16(R_T1, (uint16_t)(const_target >> 4));
		e.subu(R_T1, R_T1, R_T0);
		e.andi(R_T1, R_T1, 0x0FFF);
		e.sltiu(R_AT, R_T1, 32);
		br_cold_out[0] = e.beq(R_AT, R_ZERO);
		e.srlv(R_T2, R_T2, R_T1);
		e.andi(R_T2, R_T2, 1);
		br_cold_out[1] = e.beq(R_T2, R_ZERO);
		e.nop();
		return 2;
	}

	/* Emit check_target + inline safe ds_op + chain for constant or dynamic ($a0) target.
	 * On cold/mismatch target, subtracts branch_cyc and exits via exit_raw before ds_op.
	 * Caller MUST have already included (branch_cyc + f_cost + ds_extra_cycles(ds_op)) in max_cyc! */
	void emit_checked_ds_chain(bool is_const_target, uint16_t const_target, uint8_t ds_op, int32_t branch_cyc)
	{
		if (!is_const_target && ds_op == 0x01 && cache_active)
		{
			/* Dynamic target with NOP delay slot (RET / JMP / TO R15; LDW):
			 * jump straight to ps2_gsu_jit_chain_nop (zero jal/jr BTAC misses!). */
			if (branch_cyc != 0)
				e.addiu(R_S1, R_S1, -branch_cyc);
			e.j((const void *)ps2_gsu_jit_chain_nop);
			e.nop();
			return;
		}
		bool need_chk = cache_active &&
		                !(is_const_target && (const_target >> 4) >= (min_pc >> 4) && (const_target >> 4) <= (max_pc >> 4));
		uint32_t *br_cold[2] = { NULL, NULL };
		int n_cold = 0;
		bool inline_chk = false;
		if (need_chk)
		{
			if (is_const_target && cached)
			{
				n_cold = emit_inline_cached_target_chk(const_target, br_cold);
				inline_chk = true;
			}
			else
			{
				e.jal((const void *)ps2_gsu_jit_check_target);
				if (is_const_target)
					e.li16(R_A0, const_target);
				else
					e.andi(R_A0, R_A0, 0xFFFF);
				br_cold[0] = e.beq(R_V0, R_ZERO);
				e.nop();
				n_cold = 1;
			}
		}

		/* Hot path: target is cache-warm (or uncached as expected) & budget-safe! */
		int32_t extra = emit_simple_1byte(ds_op, 0, 0, 0, 0);
		int32_t tot = branch_cyc + (int32_t)f_cost + extra;
		if (tot != 0)
			e.addiu(R_S1, R_S1, -tot);
		if (is_const_target)
		{
			if (cache_active)
				emit_direct_link_checked(const_target);
			else
				emit_direct_link(const_target);
		}
		else
		{
			e.j((const void *)ps2_gsu_jit_chain);
			e.nop();
		}

		/* Cold path: exit cleanly BEFORE ds_op so interpreter handles cache fill / boundary */
		if (n_cold)
		{
			for (int k = 0; k < n_cold; k++)
				e.patch_br(br_cold[k]);
			if (branch_cyc != 0)
				e.addiu(R_S1, R_S1, -branch_cyc);
			if (inline_chk)
				e.li16(R_A0, const_target);
			e.sw(R_A0, 15 * 4, R_S0);
			e.li16(R_T1, ds_op);
			e.j((const void *)ps2_gsu_jit_exit_raw);
			e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
		}
	}

	inline int32_t prefixed_1byte_extra_cycles(uint8_t op2, uint8_t ds_op) const
	{
		uint32_t sreg = 0, dreg = 0, alt = 0, flag_b = 0;
		gsu_apply_prefix(ds_op, sreg, dreg, alt, flag_b);
		if ((op2 >= 0x30 && op2 <= 0x3b) || (op2 >= 0x40 && op2 <= 0x4b))
			return (alt & 1) ? (int32_t)cost_mem : (int32_t)(cost_mem << 1);
		if (op2 == 0x4c) return (int32_t)cost_plot;
		if (op2 >= 0x80 && op2 <= 0x8f) return (int32_t)cost_mult;
		if (op2 == 0x90) return (int32_t)(cost_mem << 1);
		if (op2 == 0x9f) return (int32_t)cost_fmult;
		if (op2 == 0xef) return (int32_t)cost_mem;
		return 0;
	}

	/* Emit check_target(target) + inline prefixed 1-byte op2 at target + direct link to target+1.
	 * Preconditions: (target & 0xF) != 0xF (so target & target+1 share a cache line),
	 * gsu_can_inline_prefixed_1byte(prg[target], ds_op) == true, and caller included
	 * (branch_cyc + 2*f_cost + prefixed_1byte_extra_cycles(prg[target], ds_op)) in max_cyc! */
	void emit_checked_prefixed_chain(uint16_t target, uint8_t ds_op, int32_t branch_cyc)
	{
		bool need_chk = cache_active &&
		                !((target >> 4) >= (min_pc >> 4) && (target >> 4) <= (max_pc >> 4));
		uint32_t *br_cold[2] = { NULL, NULL };
		int n_cold = 0;
		bool inline_chk = false;
		if (need_chk)
		{
			if (cached)
			{
				n_cold = emit_inline_cached_target_chk(target, br_cold);
				inline_chk = true;
			}
			else
			{
				e.jal((const void *)ps2_gsu_jit_check_target);
				e.li16(R_A0, target);
				br_cold[0] = e.beq(R_V0, R_ZERO);
				e.nop();
				n_cold = 1;
			}
		}

		uint32_t sreg = 0, dreg = 0, alt = 0, flag_b = 0;
		gsu_apply_prefix(ds_op, sreg, dreg, alt, flag_b);
		uint8_t op2 = prg[target];
		uint16_t next_pc = (uint16_t)(target + 1u);
		int32_t extra = 0;
		if (flag_b && op2 >= 0x10 && op2 <= 0x1e)
		{
			load_reg(R_T0, sreg, next_pc);
			store_reg(R_T0, op2 & 0x0Fu);
		}
		else if (flag_b && op2 >= 0xb0 && op2 <= 0xbf)
		{
			load_reg(R_S3, op2 & 0x0Fu, next_pc);
			e.move(R_S2, R_S3);
			e.andi(R_T0, R_S3, 0x80);
			e.sll(R_S7, R_T0, 16);
			store_reg(R_S3, dreg);
		}
		else
		{
			extra = emit_simple_1byte(op2, sreg, dreg, alt, next_pc);
		}
		int32_t tot = branch_cyc + (int32_t)(f_cost * 2u) + extra;
		if (tot != 0)
			e.addiu(R_S1, R_S1, -tot);
		if (cache_active)
			emit_direct_link_checked(next_pc);
		else
			emit_direct_link(next_pc);

		if (n_cold)
		{
			for (int k = 0; k < n_cold; k++)
				e.patch_br(br_cold[k]);
			if (branch_cyc != 0)
				e.addiu(R_S1, R_S1, -branch_cyc);
			if (inline_chk)
				e.li16(R_A0, target);
			e.sw(R_A0, 15 * 4, R_S0);
			e.li16(R_T1, ds_op);
			e.j((const void *)ps2_gsu_jit_exit_raw);
			e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
		}
	}

	inline void emit_direct_link(uint16_t target_pc)
	{
		e.jal((const void *)ps2_gsu_jit_link_tramp);
		e.li16(R_A0, target_pc);
	}

	inline void emit_direct_link_checked(uint16_t target_pc)
	{
		e.jal((const void *)ps2_gsu_jit_link_tramp_chk);
		e.li16(R_A0, target_pc);
	}

	/* Emit any safe 1-byte opcode (used both inline and for delay slots!).
	 * `cur_r15` is only used if sreg==15 or n==15 (never true for delay slots).
	 * Returns extra cycles (beyond the 1 fetch cycle). */
	int32_t emit_simple_1byte(uint8_t op, uint32_t sreg, uint32_t dreg, uint32_t alt, uint16_t cur_r15, bool dead_flags = false)
	{
		uint32_t n = op & 0x0Fu;
		switch (op)
		{
		case 0x01: /* NOP */
			return 0;

		case 0x03: /* LSR */
			load_reg(R_T0, sreg, cur_r15);
			e.andi(R_S4, R_T0, 1);
			e.andi(R_T0, R_T0, 0xFFFF);
			e.srl(R_S3, R_T0, 1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x04: /* ROL */
			load_reg(R_T0, sreg, cur_r15);
			e.sll(R_T1, R_T0, 1);
			e.addu(R_T1, R_T1, R_S4);
			e.andi(R_S3, R_T1, 0xFFFF);
			e.srl(R_S4, R_T0, 15);
			e.andi(R_S4, R_S4, 1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x30 ... 0x3b: /* STW / STB (Rn) */
			load_reg(R_T0, n, cur_r15);
			load_reg(R_T1, sreg, cur_r15);
			e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
			e.andi(R_T2, R_T0, 0xFFFF);
			e.addu(R_T3, R_S5, R_T2);
			e.sb(R_T1, 0, R_T3);
			if (alt & 1)
				return (int32_t)cost_mem;
			e.xori(R_T2, R_T2, 1);
			e.addu(R_T3, R_S5, R_T2);
			e.srl(R_T1, R_T1, 8);
			e.sb(R_T1, 0, R_T3);
			return (int32_t)(cost_mem << 1);

		case 0x40 ... 0x4b: /* LDW / LDB (Rn) */
			load_reg(R_T0, n, cur_r15);
			e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
			e.andi(R_T2, R_T0, 0xFFFF);
			e.addu(R_T3, R_S5, R_T2);
			e.lbu(R_T1, 0, R_T3);
			if (alt & 1)
			{
				store_reg(R_T1, dreg);
				return (int32_t)cost_mem;
			}
			e.xori(R_T2, R_T2, 1);
			e.addu(R_T3, R_S5, R_T2);
			e.lbu(R_T2, 0, R_T3);
			e.sll(R_T2, R_T2, 8);
			e.or_(R_T1, R_T1, R_T2);
			store_reg(R_T1, dreg);
			return (int32_t)(cost_mem << 1);

		case 0x4c: /* PLOT (alt & 1 == 0 guaranteed here) */
			if (mode == 0)
				e.jal((const void *)ps2_gsu_plot_mode0);
			else if (mode < 3)
				e.jal((const void *)ps2_gsu_plot_mode1);
			else
				e.jal((const void *)ps2_gsu_plot_mode3);
			e.nop();
			return (int32_t)cost_plot;

		case 0x4d: /* SWAP */
			load_reg(R_T0, sreg, cur_r15);
			e.andi(R_T1, R_T0, 0xFF);
			e.sll(R_T1, R_T1, 8);
			e.srl(R_T2, R_T0, 8);
			e.andi(R_T2, R_T2, 0xFF);
			e.or_(R_S3, R_T1, R_T2);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x4e: /* COLOR (alt & 1 == 0) / CMODE (alt & 1 == 1) */
			load_reg(R_T0, sreg, cur_r15);
			if (alt & 1)
			{
				e.lw(R_T1, (int)offsetof(FxRegs_s, vPlotOptionReg), R_S0);
				e.xor_(R_T2, R_T0, R_T1);
				e.andi(R_T2, R_T2, PLOT_OBJECT);
				uint32_t *br_same = e.beq(R_T2, R_ZERO);
				e.sw(R_T0, (int)offsetof(FxRegs_s, vPlotOptionReg), R_S0);
				e.jal((const void *)ps2_gsu_cmode_recompute);
				e.nop();
				e.patch_br(br_same);
				return 0;
			}
			emit_color_from(R_T0);
			return 0;

		case 0x4f: /* NOT */
			load_reg(R_T0, sreg, cur_r15);
			e.nor(R_S3, R_T0, R_ZERO);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x50 ... 0x5f: /* ADD / ADC */
			load_reg(R_T0, sreg, cur_r15);
			if (alt & 2)
				e.li16(R_T1, n);
			else
				load_reg(R_T1, n, cur_r15);
			if (dead_flags)
			{
				e.addu(R_T2, R_T0, R_T1);
				if (alt & 1)
					e.addu(R_T2, R_T2, R_S4);
				e.andi(R_T2, R_T2, 0xFFFF);
				store_reg(R_T2, dreg);
				return 0;
			}
			e.andi(R_T0, R_T0, 0xFFFF);
			if (!(alt & 2))
				e.andi(R_T1, R_T1, 0xFFFF);
			e.addu(R_S3, R_T0, R_T1);
			if (alt & 1)
				e.addu(R_S3, R_S3, R_S4);
			e.srl(R_S4, R_S3, 16);
			e.xor_(R_T2, R_T0, R_T1);
			e.nor(R_T2, R_T2, R_ZERO);
			e.xor_(R_T3, R_T1, R_S3);
			e.and_(R_S7, R_T2, R_T3);
			e.andi(R_S7, R_S7, 0x8000);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x60 ... 0x6f: /* SUB / SBC / CMP */
			load_reg(R_T0, sreg, cur_r15);
			if (alt == 2)
				e.li16(R_T1, n);
			else
				load_reg(R_T1, n, cur_r15);
			if (dead_flags && alt != 3)
			{
				e.subu(R_T2, R_T0, R_T1);
				if (alt == 1)
				{
					e.xori(R_T3, R_S4, 1);
					e.subu(R_T2, R_T2, R_T3);
				}
				e.andi(R_T2, R_T2, 0xFFFF);
				store_reg(R_T2, dreg);
				return 0;
			}
			e.andi(R_T0, R_T0, 0xFFFF);
			if (alt != 2)
				e.andi(R_T1, R_T1, 0xFFFF);
			e.subu(R_S3, R_T0, R_T1);
			if (alt == 1)
			{
				e.xori(R_T2, R_S4, 1);
				e.subu(R_S3, R_S3, R_T2);
			}
			e.srl(R_S4, R_S3, 31);
			e.xori(R_S4, R_S4, 1);
			e.xor_(R_T2, R_T0, R_T1);
			e.xor_(R_T3, R_T0, R_S3);
			e.and_(R_S7, R_T2, R_T3);
			e.andi(R_S7, R_S7, 0x8000);
			e.move(R_S2, R_S3);
			if (alt != 3)
				store_reg(R_S3, dreg);
			return 0;

		case 0x70: /* MERGE */
			e.lw(R_T0, 7 * 4, R_S0);
			e.lw(R_T1, 8 * 4, R_S0);
			e.andi(R_T0, R_T0, 0xFF00);
			e.andi(R_T1, R_T1, 0xFF00);
			e.srl(R_T1, R_T1, 8);
			e.or_(R_T0, R_T0, R_T1);
			store_reg(R_T0, dreg);
			if (dead_flags)
				return 0;
			e.andi(R_T1, R_T0, 0xC0C0);
			e.sll(R_S7, R_T1, 16);
			e.andi(R_T1, R_T0, 0xF0F0);
			e.sltiu(R_S3, R_T1, 1);
			e.sll(R_T1, R_T0, 8);
			e.or_(R_T1, R_T0, R_T1);
			e.andi(R_S2, R_T1, 0x8000);
			e.andi(R_T1, R_T0, 0xE0E0);
			e.sltu(R_S4, R_ZERO, R_T1);
			return 0;

		case 0x71 ... 0x7f: /* AND / BIC */
			load_reg(R_T0, sreg, cur_r15);
			if (alt & 2)
				e.li16(R_T1, n);
			else
				load_reg(R_T1, n, cur_r15);
			if (alt & 1)
				e.nor(R_T1, R_T1, R_ZERO);
			e.and_(R_S3, R_T0, R_T1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x80 ... 0x8f: /* MULT / UMULT */
			load_reg(R_T0, sreg, cur_r15);
			if (alt & 1)
			{
				e.andi(R_T0, R_T0, 0xFF);
				if (alt & 2)
					e.li16(R_T1, n);
				else
				{
					load_reg(R_T1, n, cur_r15);
					e.andi(R_T1, R_T1, 0xFF);
				}
			}
			else
			{
				e.sll(R_T0, R_T0, 24);
				e.sra(R_T0, R_T0, 24);
				if (alt & 2)
					e.li16(R_T1, n);
				else
				{
					load_reg(R_T1, n, cur_r15);
					e.sll(R_T1, R_T1, 24);
					e.sra(R_T1, R_T1, 24);
				}
			}
			e.mult(R_T0, R_T1);
			e.mflo(R_S3);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return (int32_t)cost_mult;

		case 0x90: /* SBK */
			load_reg(R_T1, sreg, cur_r15);
			e.lw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
			e.andi(R_T2, R_T0, 0xFFFF);
			e.addu(R_T3, R_S5, R_T2);
			e.sb(R_T1, 0, R_T3);
			e.xori(R_T2, R_T2, 1);
			e.addu(R_T3, R_S5, R_T2);
			e.srl(R_T1, R_T1, 8);
			e.sb(R_T1, 0, R_T3);
			return (int32_t)(cost_mem << 1);

		case 0x95: /* SEX */
			load_reg(R_T0, sreg, cur_r15);
			e.sll(R_T0, R_T0, 24);
			e.sra(R_S3, R_T0, 24);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x96: /* ASR / DIV2 */
			load_reg(R_T0, sreg, cur_r15);
			e.sll(R_T0, R_T0, 16);
			e.sra(R_T0, R_T0, 16);
			e.andi(R_S4, R_T0, 1);
			e.sra(R_S3, R_T0, 1);
			if (alt & 1)
			{
				e.addiu(R_AT, R_T0, 1);
				uint32_t *br = e.bne(R_AT, R_ZERO);
				e.nop();
				e.move(R_S3, R_ZERO);
				e.patch_br(br);
			}
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x97: /* ROR */
			load_reg(R_T0, sreg, cur_r15);
			e.andi(R_T1, R_T0, 0xFFFF);
			e.srl(R_T1, R_T1, 1);
			e.sll(R_T2, R_S4, 15);
			e.or_(R_S3, R_T1, R_T2);
			e.andi(R_S4, R_T0, 1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0x9e: /* LOB */
			load_reg(R_T0, sreg, cur_r15);
			e.andi(R_T0, R_T0, 0xFF);
			e.sll(R_S3, R_T0, 8);
			e.move(R_S2, R_S3);
			store_reg(R_T0, dreg);
			return 0;

		case 0x9f: /* FMULT / LMULT */
			load_reg(R_T0, sreg, cur_r15);
			e.sll(R_T0, R_T0, 16);
			e.sra(R_T0, R_T0, 16);
			e.lw(R_T1, 6 * 4, R_S0);
			e.sll(R_T1, R_T1, 16);
			e.sra(R_T1, R_T1, 16);
			e.mult(R_T0, R_T1);
			e.mflo(R_T2);
			e.srl(R_S3, R_T2, 16);
			e.move(R_S2, R_S3);
			if (alt & 1)
			{
				e.sw(R_T2, 4 * 4, R_S0);
				store_reg(R_S3, dreg);
				if (dreg == 4)
					e.srl(R_S4, R_S3, 15);
				else
					e.srl(R_S4, R_T2, 15);
			}
			else
			{
				store_reg(R_S3, dreg);
				e.srl(R_S4, R_T2, 15);
			}
			e.andi(R_S4, R_S4, 1);
			return (int32_t)cost_fmult;

		case 0xc0: /* HIB */
			load_reg(R_T0, sreg, cur_r15);
			e.srl(R_T0, R_T0, 8);
			e.andi(R_T0, R_T0, 0xFF);
			e.sll(R_S3, R_T0, 8);
			e.move(R_S2, R_S3);
			store_reg(R_T0, dreg);
			return 0;

		case 0xc1 ... 0xcf: /* OR / XOR */
			load_reg(R_T0, sreg, cur_r15);
			if (alt & 2)
				e.li16(R_T1, n);
			else
				load_reg(R_T1, n, cur_r15);
			if (alt & 1)
				e.xor_(R_S3, R_T0, R_T1);
			else
				e.or_(R_S3, R_T0, R_T1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, dreg);
			return 0;

		case 0xd0 ... 0xde: /* INC Rn */
			e.lw(R_T0, (int)(n * 4u), R_S0);
			e.addiu(R_S3, R_T0, 1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, n);
			return 0;

		case 0xdf: /* GETC / RAMB / ROMB */
			if (alt < 2)
			{
				e.lbu(R_T0, (int)offsetof(FxRegs_s, vRomBuffer), R_S0);
				emit_color_from(R_T0);
			}
			else if (alt == 2)
			{
				load_reg(R_T0, sreg, cur_r15);
				e.andi(R_T0, R_T0, FX_RAM_BANKS - 1);
				e.sw(R_T0, (int)offsetof(FxRegs_s, vRamBankReg), R_S0);
				e.sll(R_T0, R_T0, 2);
				e.addu(R_T0, R_S0, R_T0);
				e.lw(R_S5, (int)offsetof(FxRegs_s, apvRamBank), R_T0);
				e.sw(R_S5, (int)offsetof(FxRegs_s, pvRamBank), R_S0);
			}
			else
			{
				load_reg(R_T0, sreg, cur_r15);
				e.andi(R_T0, R_T0, 0x7F);
				e.sw(R_T0, (int)offsetof(FxRegs_s, vRomBankReg), R_S0);
				e.sll(R_T0, R_T0, 2);
				e.addu(R_T0, R_S0, R_T0);
				e.lw(R_S6, (int)offsetof(FxRegs_s, apvRomBank), R_T0);
				e.sw(R_S6, (int)offsetof(FxRegs_s, pvRomBank), R_S0);
			}
			return 0;

		case 0xe0 ... 0xee: /* DEC Rn */
			e.lw(R_T0, (int)(n * 4u), R_S0);
			e.addiu(R_S3, R_T0, -1);
			e.move(R_S2, R_S3);
			store_reg(R_S3, n);
			return 0;

		case 0xef: /* GETB / GETBH / GETBL / GETBS */
			e.lbu(R_T0, (int)offsetof(FxRegs_s, vRomBuffer), R_S0);
			if (alt == 1)
			{
				load_reg(R_T1, sreg, cur_r15);
				e.andi(R_T1, R_T1, 0xFF);
				e.sll(R_T0, R_T0, 8);
				e.or_(R_T0, R_T1, R_T0);
			}
			else if (alt == 2)
			{
				load_reg(R_T1, sreg, cur_r15);
				e.andi(R_T1, R_T1, 0xFF00);
				e.or_(R_T0, R_T1, R_T0);
			}
			else if (alt == 3)
			{
				e.sll(R_T0, R_T0, 24);
				e.sra(R_T0, R_T0, 24);
			}
			store_reg(R_T0, dreg);
			return (int32_t)cost_mem;

		default:
			return 0;
		}
	}

	/* Emit branch taken test: returns branch instruction that jumps to taken_stub when TAKEN. */
	uint32_t *emit_cond_branch_taken(uint8_t op)
	{
		switch (op)
		{
		case 0x06: /* BGE: ((sign & 0x8000) != 0) == (ov_flag) */
		case 0x07: /* BLT: ((sign & 0x8000) != 0) != (ov_flag) */
			e.ori(R_AT, R_ZERO, 0x8000);
			e.addu(R_T0, R_S7, R_AT);
			e.srl(R_T0, R_T0, 16);
			e.sltu(R_T0, R_ZERO, R_T0);  /* ov_bit = 0/1 */
			e.srl(R_T1, R_S2, 15);
			e.andi(R_T1, R_T1, 1);       /* s_bit = 0/1 */
			if (op == 0x06)
				return e.beq(R_T0, R_T1);
			else
				return e.bne(R_T0, R_T1);

		case 0x08: /* BNE */
			e.andi(R_T0, R_S3, 0xFFFF);
			return e.bne(R_T0, R_ZERO);

		case 0x09: /* BEQ */
			e.andi(R_T0, R_S3, 0xFFFF);
			return e.beq(R_T0, R_ZERO);

		case 0x0a: /* BPL */
			e.andi(R_T0, R_S2, 0x8000);
			return e.beq(R_T0, R_ZERO);

		case 0x0b: /* BMI */
			e.andi(R_T0, R_S2, 0x8000);
			return e.bne(R_T0, R_ZERO);

		case 0x0c: /* BCC */
			e.andi(R_T0, R_S4, 1);
			return e.beq(R_T0, R_ZERO);

		case 0x0d: /* BCS */
			e.andi(R_T0, R_S4, 1);
			return e.bne(R_T0, R_ZERO);

		case 0x0e: /* BVC */
		case 0x0f: /* BVS */
			e.ori(R_AT, R_ZERO, 0x8000);
			e.addu(R_T0, R_S7, R_AT);
			e.srl(R_T0, R_T0, 16);
			if (op == 0x0e)
				return e.beq(R_T0, R_ZERO);
			else
				return e.bne(R_T0, R_ZERO);

		default:
			return NULL;
		}
	}
};

static __attribute__((noinline, cold)) const GsuJitEntry *gsu_compile_block(uint32_t tag, uint32_t tag_hi, uint16_t start_pc)
{
	if (start_pc >= 0xFFE8u)
		return gsu_insert(tag, GSU_REJECT, 0);

	if (gsu_used + 1024u >= GSU_CODE_WORDS)
		ps2_gsu_jit_reset();

	uint32_t bank = (tag_hi >> 16) & 0x7Fu;
	bool cs = ((tag_hi >> 23) & 1u) != 0;
	bool ms0 = ((tag_hi >> 24) & 1u) != 0;
	uint32_t mode = (tag_hi >> 25) & 3u;
	bool cached = ((tag_hi >> 27) & 1u) != 0;
	bool cache_active = ((tag_hi >> 28) & 1u) != 0;

	GsuCompileCtx c;
	memset(&c, 0, sizeof(c));
	c.e.base = gsu_code + gsu_used;
	c.e.p = c.e.base;
	c.e.limit = gsu_code + GSU_CODE_WORDS - 64u;
	c.e.overflow = false;
	c.prg = GSU.apvRomBank[bank];
	c.tag_hi = tag_hi;
	c.bank = bank;
	c.mode = mode;
	c.cached = cached;
	c.cache_active = cache_active;
	c.cs = cs;
	c.cost_mem = cs ? 5u : 6u;
	c.f_cost = cached ? (cs ? 1u : 2u) : c.cost_mem;
	c.cost_mult = ms0 ? 1u : 2u;
	c.cost_fmult = (ms0 ? 3u : 7u) * (cs ? 1u : 2u);
	c.cost_plot = (mode == 0) ? (((c.cost_mem << 1) >> 3) + 1u)
	            : ((mode < 3) ? (((c.cost_mem << 2) >> 3) + 1u)
	                          : (c.cost_mem + 1u));
	c.start_pc = start_pc;
	c.pc = start_pc;
	c.min_pc = start_pc;
	c.max_pc = start_pc;
	c.cache_base = (uint16_t)GSU.vCacheBaseReg;
	c.cache_mask = GSU.vCacheMask;

	/* Reserve prologue: 3 words (budget-only) when cache inactive, else 15 words
	 * (inline 12-word cache check with zero jal/BTAC miss + 3-word budget check at +12). */
	uint32_t prologue_words = cache_active ? 15u : 3u;
	for (uint32_t i = 0; i < prologue_words; i++)
		c.e.nop();
	c.body_top = c.e.p;

	/* Clean state rollback snapshot (used if a prefix sequence hits an unsupported op) */
	uint32_t *clean_p = c.e.p;
	uint16_t clean_pc = c.pc;
	uint16_t clean_min_pc = c.min_pc;
	uint16_t clean_max_pc = c.max_pc;
	int32_t clean_pending_cyc = 0;
	int32_t clean_total_cyc = 0;
	int32_t clean_max_cyc = 0;
	int clean_num_stubs = 0;
	int clean_insns = 0;
	bool clean_crossed = false;

	uint32_t sreg = 0, dreg = 0, alt = 0, flag_b = 0;
	int insns = 0;
	bool ended = false;
	bool stopped_by_lines = false;
	bool stop_after_clean = false;

	auto save_clean = [&]() {
		clean_p = c.e.p;
		clean_pc = c.pc;
		clean_min_pc = c.min_pc;
		clean_max_pc = c.max_pc;
		clean_pending_cyc = c.pending_cyc;
		clean_total_cyc = c.total_cyc;
		clean_max_cyc = c.max_cyc;
		clean_num_stubs = c.num_stubs;
		clean_insns = insns;
		clean_crossed = c.crossed_after_branch;
	};

	auto restore_clean = [&]() {
		c.e.p = clean_p;
		c.pc = clean_pc;
		c.min_pc = clean_min_pc;
		c.max_pc = clean_max_pc;
		c.pending_cyc = clean_pending_cyc;
		c.total_cyc = clean_total_cyc;
		c.max_cyc = clean_max_cyc;
		c.num_stubs = clean_num_stubs;
		c.crossed_after_branch = clean_crossed;
		insns = clean_insns;
		sreg = dreg = alt = flag_b = 0;
	};

	while (!c.e.overflow)
	{
		bool is_clean = (sreg == 0 && dreg == 0 && alt == 0 && flag_b == 0);
		if (is_clean)
		{
			save_clean();
			int32_t cyc_cap = cached ? 96 : 64;
			if (stop_after_clean || insns >= GSU_MAX_INSNS || (insns > 0 && c.total_cyc >= cyc_cap) ||
			    c.pc >= 0xFFE8u || c.num_stubs >= 14)
				break;
		}
		else if (c.pc >= 0xFFE8u)
		{
			restore_clean();
			break;
		}

		uint8_t op = c.prg[c.pc];
		uint32_t n = op & 0x0Fu;
		uint16_t cur_r15 = (uint16_t)(c.pc + 1u);

		/* Check if fetching pc + 1 fits within our cache span & warm lines */
		if (!c.lines_fit(c.min_pc, (uint16_t)(c.pc + 1u)) || !c.cached_line_ok((uint16_t)(c.pc + 1u), insns))
		{
			stopped_by_lines = true;
			restore_clean();
			break;
		}

		/* Prefixes: TO (when !B), WITH, ALT1..3, FROM (when !B) -> zero R5900 code! */
		if (op >= 0x10 && op <= 0x1f && !flag_b)
		{
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			dreg = n;
			c.pc++;
			continue;
		}
		if (op >= 0x20 && op <= 0x2f)
		{
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			flag_b = 1;
			sreg = dreg = n;
			c.pc++;
			continue;
		}
		if (op >= 0x3d && op <= 0x3f)
		{
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			if (op == 0x3d) alt |= 1;
			else if (op == 0x3e) alt |= 2;
			else alt = 3;
			flag_b = 0;
			c.pc++;
			continue;
		}
		if (op >= 0xb0 && op <= 0xbf && !flag_b)
		{
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			sreg = n;
			c.pc++;
			continue;
		}

		/* Special / rare / control opcodes */
		if (op == 0x00) /* STOP */
		{
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			c.flush_cyc();
			/* status &= ~(FLG_G|FLG_ALT1|FLG_ALT2|FLG_B); if (!(CFGR & 0x80)) status |= FLG_IRQ; */
			e_stop:
			c.e.lw(R_T0, (int)offsetof(FxRegs_s, vStatusReg), R_S0);
			c.e.andi(R_T0, R_T0, (int)(~(FLG_G | FLG_ALT1 | FLG_ALT2 | FLG_B) & 0xFFFF));
			c.e.lw(R_T1, (int)offsetof(FxRegs_s, pvRegisters), R_S0);
			c.e.lbu(R_T1, GSU_CFGR, R_T1);
			c.e.andi(R_T1, R_T1, 0x80);
			uint32_t *br_noirq = c.e.bne(R_T1, R_ZERO);
			c.e.nop();
			c.e.ori(R_T0, R_T0, FLG_IRQ);
			c.e.patch_br(br_noirq);
			c.e.sw(R_T0, (int)offsetof(FxRegs_s, vStatusReg), R_S0);
			c.e.sw(R_ZERO, (int)offsetof(FxRegs_s, vCounter), R_S0);
			c.e.sw(R_ZERO, (int)offsetof(FxRegs_s, vInstCount), R_S0);
			c.e.sw(R_ZERO, (int)offsetof(FxRegs_s, vPlotOptionReg), R_S0);
			c.e.li16(R_T2, 1);
			c.e.sb(R_T2, (int)offsetof(FxRegs_s, vPipe), R_S0);
			c.e.li16(R_T2, (uint16_t)(c.pc + 2u));
			c.e.sw(R_T2, 15 * 4, R_S0);
			c.e.j((const void *)ps2_gsu_jit_exit_raw);
			c.e.nop();
			insns++;
			ended = true;
			break;
		}
		(void)&&e_stop;

		if (op == 0x02) /* CACHE */
		{
			uint16_t new_cbr = (uint16_t)(cur_r15 & 0xFFF0u);
			c.touch_pc(cur_r15);
			c.add_cyc((int32_t)c.f_cost);
			if (cached)
			{
				/* Fast path: if bCacheActive && vCacheBaseReg == new_cbr, CACHE is a 1-cycle no-op! */
				c.e.lw(R_T0, (int)offsetof(FxRegs_s, vCacheBaseReg), R_S0);
				c.e.li16(R_T1, new_cbr);
				uint32_t *br_flush = c.e.bne(R_T0, R_T1);
				c.e.nop();
				/* No-op path continues in block; flush path emits C call + clean exit at cur_r15 */
				GsuTakenStub &st = c.stubs[c.num_stubs++];
				st.br_insn = br_flush;
				st.target_pc = cur_r15;
				st.ds_op = 0;
				st.kind = 8; /* CACHE flush + clean exit at cur_r15 */
				st.pending_cyc = c.pending_cyc;
				c.pc++;
				sreg = dreg = alt = flag_b = 0;
				insns++;
				continue;
			}
			else
			{
				/* Uncached block: flush cache, set vCacheBaseReg = new_cbr, bCacheActive = 1, exit clean at cur_r15 */
				c.flush_cyc();
				c.e.jal((const void *)ps2_gsu_cache_flush);
				c.e.li16(R_A0, new_cbr);
				c.e.j((const void *)ps2_gsu_jit_exit_pc);
				c.e.li16(R_A0, cur_r15);
				insns++;
				ended = true;
				break;
			}
		}

		/* Reject RPIX (0x4c + ALT1) - rare (CMODE 0x4e + ALT1 is inlined) */
		if (op == 0x4c && (alt & 1))
		{
			restore_clean();
			break;
		}

		/* BRA (0x05) */
		if (op == 0x05)
		{
			if (!c.lines_fit(c.min_pc, (uint16_t)(c.pc + 2u)) || !c.cached_line_ok((uint16_t)(c.pc + 2u), insns))
			{
				stopped_by_lines = true;
				restore_clean();
				break;
			}
			int8_t disp = (int8_t)c.prg[(uint16_t)(c.pc + 1u)];
			uint8_t ds_op = c.prg[(uint16_t)(c.pc + 2u)];
			uint16_t target = (uint16_t)(c.pc + 2 + (int)disp);
			if (!is_clean)
			{
				/* BRA preserves active prefix (sreg/dreg/alt/flag_b) for its delay slot (e.g. Star Fox 01:A6CE: WITH R3; BRA; SUB R3)! */
				bool ds_writes_dreg = !(ds_op == 0x01 || (ds_op >= 0x30 && ds_op <= 0x3b) || ds_op == 0x4c || ds_op == 0x4e ||
				                        (ds_op >= 0x60 && ds_op <= 0x6f && alt == 3) || ds_op == 0x90 ||
				                        (ds_op >= 0xd0 && ds_op <= 0xdf) || (ds_op >= 0xe0 && ds_op <= 0xee));
				bool can_ds = gsu_is_safe_delay_slot(ds_op) &&
				              !(ds_op == 0x4c && (alt & 1)) &&
				              !(ds_writes_dreg && dreg == 15u);
				if (!can_ds)
				{
					restore_clean();
					break;
				}
				c.touch_pc((uint16_t)(c.pc + 2u));
				c.add_cyc((int32_t)(c.f_cost * 2u));
				int32_t ds_extra = ((ds_op >= 0x30 && ds_op <= 0x3b) || (ds_op >= 0x40 && ds_op <= 0x4b))
				                 ? ((alt & 1) ? (int32_t)c.cost_mem : (int32_t)(c.cost_mem << 1))
				                 : c.ds_extra_cycles(ds_op);
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + ds_extra;
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
				int32_t bcyc = c.pending_cyc;
				c.pending_cyc = 0;

				bool need_chk = c.cache_active &&
				                !((target >> 4) >= (c.min_pc >> 4) && (target >> 4) <= (c.max_pc >> 4));
				uint32_t *br_cold[2] = { NULL, NULL };
				int n_cold = 0;
				bool inline_chk = false;
				if (need_chk)
				{
					if (c.cached)
					{
						n_cold = c.emit_inline_cached_target_chk(target, br_cold);
						inline_chk = true;
					}
					else
					{
						c.e.jal((const void *)ps2_gsu_jit_check_target);
						c.e.li16(R_A0, target);
						br_cold[0] = c.e.beq(R_V0, R_ZERO);
						c.e.nop();
						n_cold = 1;
					}
				}

				int32_t extra = c.emit_simple_1byte(ds_op, sreg, dreg, alt, target);
				int32_t tot = bcyc + (int32_t)c.f_cost + extra;
				if (tot != 0)
					c.e.addiu(R_S1, R_S1, -tot);
				if (c.cache_active)
					c.emit_direct_link_checked(target);
				else
					c.emit_direct_link(target);

				if (n_cold)
				{
					for (int k = 0; k < n_cold; k++)
						c.e.patch_br(br_cold[k]);
					if (bcyc != 0)
						c.e.addiu(R_S1, R_S1, -bcyc);
					if (sreg)
					{
						c.e.addiu(R_T0, R_S0, (int)(sreg * 4u));
						c.e.sw(R_T0, (int)offsetof(FxRegs_s, pvSreg), R_S0);
					}
					if (dreg)
					{
						c.e.addiu(R_T0, R_S0, (int)(dreg * 4u));
						c.e.sw(R_T0, (int)offsetof(FxRegs_s, pvDreg), R_S0);
					}
					uint32_t st_bits = ((alt & 1u) ? FLG_ALT1 : 0u) | ((alt & 2u) ? FLG_ALT2 : 0u) | (flag_b ? FLG_B : 0u);
					if (st_bits)
					{
						c.e.lw(R_T0, (int)offsetof(FxRegs_s, vStatusReg), R_S0);
						c.e.ori(R_T0, R_T0, (int)st_bits);
						c.e.sw(R_T0, (int)offsetof(FxRegs_s, vStatusReg), R_S0);
					}
					if (inline_chk)
						c.e.li16(R_A0, target);
					c.e.sw(R_A0, 15 * 4, R_S0);
					c.e.li16(R_T1, ds_op);
					c.e.j((const void *)ps2_gsu_jit_exit_raw);
					c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
				}
				insns++;
				ended = true;
				break;
			}
			c.touch_pc((uint16_t)(c.pc + 2u));
			c.add_cyc((int32_t)(c.f_cost * 2u));
			if (target == c.start_pc && gsu_is_safe_delay_slot(ds_op))
			{
				/* Self-loop! Execute ds_op inline, charge fetch of start_pc, loop to body_top */
				int32_t extra = c.emit_simple_1byte(ds_op, 0, 0, 0, 0);
				c.add_cyc((int32_t)c.f_cost + extra);
				c.flush_cyc();
				/* Check budget before looping back to body_top; patched at end of compile */
				GsuTakenStub &st = c.stubs[c.num_stubs++];
				st.br_insn = c.e.p; /* placeholder: emit 2 words for slti+bne to exit_start, then j body_top */
				st.target_pc = c.start_pc;
				st.ds_op = 0;
				st.kind = 4; /* inline self-loop check patch */
				st.pending_cyc = 0;
				c.e.nop();
				c.e.nop();
				c.e.nop();
				c.e.j((const void *)c.body_top);
				c.e.nop();
			}
			else if (gsu_is_safe_delay_slot(ds_op))
			{
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
				int32_t bcyc = c.pending_cyc;
				c.pending_cyc = 0;
				c.emit_checked_ds_chain(true, target, ds_op, bcyc);
			}
			else if (gsu_is_prefix_op(ds_op) && target == (uint16_t)(c.start_pc + 1u) && c.prg[c.start_pc] == ds_op)
			{
				c.flush_cyc();
				GsuTakenStub &st = c.stubs[c.num_stubs++];
				st.br_insn = c.e.p;
				st.target_pc = c.start_pc;
				st.ds_op = 0;
				st.kind = 4;
				st.pending_cyc = 0;
				c.e.nop();
				c.e.nop();
				c.e.nop();
				c.e.j((const void *)c.body_top);
				c.e.nop();
			}
			else if (gsu_is_prefix_op(ds_op) && target > 0u && target - 1u < 0xFFE8u && c.prg[target - 1u] == ds_op)
			{
				c.flush_cyc();
				c.emit_direct_link((uint16_t)(target - 1u));
			}
			else if (gsu_is_prefix_op(ds_op) && (target & 0xFu) != 0xFu && target < 0xFFE8u &&
			         gsu_can_inline_prefixed_1byte(c.prg[target], ds_op))
			{
				int32_t tcyc = c.total_cyc + (int32_t)(c.f_cost * 2u) + c.prefixed_1byte_extra_cycles(c.prg[target], ds_op);
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
				int32_t bcyc = c.pending_cyc;
				c.pending_cyc = 0;
				c.emit_checked_prefixed_chain(target, ds_op, bcyc);
			}
			else
			{
				c.flush_cyc();
				c.e.li16(R_T0, target);
				c.e.sw(R_T0, 15 * 4, R_S0);
				c.e.li16(R_T1, ds_op);
				c.e.j((const void *)ps2_gsu_jit_exit_raw);
				c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
			}
			insns++;
			ended = true;
			break;
		}

		/* Conditional branches BGE..BVS (0x06..0x0f) */
		if (op >= 0x06 && op <= 0x0f)
		{
			if (!is_clean || !c.lines_fit(c.min_pc, (uint16_t)(c.pc + 2u)) || !c.cached_line_ok((uint16_t)(c.pc + 2u), insns))
			{
				stopped_by_lines = is_clean;
				restore_clean();
				break;
			}
			int8_t disp = (int8_t)c.prg[(uint16_t)(c.pc + 1u)];
			uint8_t ds_op = c.prg[(uint16_t)(c.pc + 2u)];
			uint16_t target = (uint16_t)(c.pc + 2 + (int)disp);
			uint16_t fall = (uint16_t)(c.pc + 3u);
			bool ds_is_prefix = gsu_is_prefix_op(ds_op);
			bool fall_hot = c.lines_fit(c.min_pc, fall) && c.cached_line_ok(fall, insns + 1) &&
			                (!c.cached || (fall >> 4) == ((uint16_t)(c.pc + 2u) >> 4));

			if (!gsu_is_safe_delay_slot(ds_op) && !ds_is_prefix)
			{
				/* Rare non-simple delay slot: stop before branch */
				restore_clean();
				break;
			}

			c.touch_pc(fall_hot ? fall : (uint16_t)(c.pc + 2u));
			c.add_cyc((int32_t)(c.f_cost * 2u));

			uint32_t *br = c.emit_cond_branch_taken(op);
			c.e.nop();

			/* Record taken stub (emitted after main body) */
			GsuTakenStub &st = c.stubs[c.num_stubs++];
			st.br_insn = br;
			st.target_pc = target;
			st.ds_op = ds_op;
			st.pending_cyc = c.pending_cyc;
			if (ds_is_prefix)
			{
				if (target == (uint16_t)(c.start_pc + 1u) && c.prg[c.start_pc] == ds_op)
				{
					st.kind = 5;
				}
				else if (target > 0u && target - 1u < 0xFFE8u && c.prg[target - 1u] == ds_op)
				{
					st.kind = 6;
				}
				else if ((target & 0xFu) != 0xFu && target < 0xFFE8u &&
				         gsu_can_inline_prefixed_1byte(c.prg[target], ds_op))
				{
					st.kind = 7;
					int32_t tcyc = c.total_cyc + (int32_t)(c.f_cost * 2u) +
					               c.prefixed_1byte_extra_cycles(c.prg[target], ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
				}
				else
				{
					st.kind = 2;
				}
			}
			else if (target == c.start_pc)
			{
				st.kind = 0; /* self-loop w/ inline ds_op */
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
			}
			else
			{
				/* Safe 1-byte ds_op (including NOP, PLOT, INC, DEC, ADD, ...): check_target + inline ds_op + direct link! */
				st.kind = 1;
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
			}

			if (!fall_hot)
			{
				/* Fallthrough crosses a cache line: chain natively when warm, else exit_raw to fill! */
				int32_t bcyc = c.pending_cyc;
				c.pending_cyc = 0;
				if (!ds_is_prefix)
				{
					int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					c.emit_checked_ds_chain(true, fall, ds_op, bcyc);
				}
				else if ((fall & 0xFu) != 0xFu && fall < 0xFFE8u &&
				         gsu_can_inline_prefixed_1byte(c.prg[fall], ds_op))
				{
					int32_t tcyc = c.total_cyc + (int32_t)(c.f_cost * 2u) +
					               c.prefixed_1byte_extra_cycles(c.prg[fall], ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					c.emit_checked_prefixed_chain(fall, ds_op, bcyc);
				}
				else
				{
					if (bcyc != 0)
						c.e.addiu(R_S1, R_S1, -bcyc);
					c.e.li16(R_T0, fall);
					c.e.sw(R_T0, 15 * 4, R_S0);
					c.e.li16(R_T1, ds_op);
					c.e.j((const void *)ps2_gsu_jit_exit_raw);
					c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
				}
				insns++;
				ended = true;
				break;
			}

			if (ds_is_prefix)
			{
				/* Fallthrough path: fold prefix ds_op at compile time (0 R5900 insns!) */
				gsu_apply_prefix(ds_op, sreg, dreg, alt, flag_b);
				c.add_cyc((int32_t)c.f_cost);
				c.pc = fall;
				insns++;
				if (target < fall)
					stop_after_clean = true;
				continue;
			}

			/* Fallthrough path: execute ds_op inline, charge fetch of `fall`, continue compiling at `fall`! */
			int32_t extra = c.emit_simple_1byte(ds_op, 0, 0, 0, 0);
			c.add_cyc((int32_t)c.f_cost + extra);
			c.pc = fall;
			sreg = dreg = alt = flag_b = 0;
			insns++;
			if (target < fall)
				break; /* stop after backward Bcc to avoid duplicating outer loops */
			continue;
		}

		/* MOVE Rn (0x10..0x1f when flag_b == 1) */
		if (op >= 0x10 && op <= 0x1f && flag_b)
		{
			if (n == 15)
			{
				/* MOVE R15, Rs (RET when Rs == R11!) */
				uint8_t ds_op = c.prg[(uint16_t)(c.pc + 1u)];
				c.touch_pc((uint16_t)(c.pc + 1u));
				c.add_cyc((int32_t)c.f_cost);
				c.load_reg(R_A0, sreg, cur_r15);
				if (gsu_is_safe_delay_slot(ds_op))
				{
					int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					int32_t bcyc = c.pending_cyc;
					c.pending_cyc = 0;
					c.emit_checked_ds_chain(false, 0, ds_op, bcyc);
				}
				else
				{
					c.flush_cyc();
					c.e.sw(R_A0, 15 * 4, R_S0);
					c.e.li16(R_T1, ds_op);
					c.e.j((const void *)ps2_gsu_jit_exit_raw);
					c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
				}
				insns++;
				ended = true;
				break;
			}
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			c.load_reg(R_T0, sreg, cur_r15);
			c.store_reg(R_T0, n);
			c.pc++;
			sreg = dreg = alt = flag_b = 0;
			insns++;
			if (n == 13)
				break; /* start fresh block at LOOP target R13! */
			continue;
		}

		/* LOOP (0x3c) */
		if (op == 0x3c)
		{
			uint8_t ds_op = c.prg[(uint16_t)(c.pc + 1u)];
			uint16_t fall = (uint16_t)(c.pc + 2u);
			bool fall_hot = c.lines_fit(c.min_pc, fall) &&
			                ((fall >> 4) == ((uint16_t)(c.pc + 1u) >> 4));
			if (!gsu_is_safe_delay_slot(ds_op))
			{
				restore_clean();
				break;
			}
			c.touch_pc(fall_hot ? fall : (uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);

			/* Fast 8-pixel-cell Mode 1/2 span path for tight `LOOP ; PLOT` self-loops! */
			if (insns == 0 && ds_op == 0x4c && (c.mode == 1u || c.mode == 2u))
			{
				uint32_t iter_cyc = (c.f_cost << 1) + c.cost_plot;
				uint32_t recip16 = 65536u / iter_cyc;
				c.e.lw(R_T0, 13 * 4, R_S0);
				c.e.andi(R_T0, R_T0, 0xFFFF);
				c.e.li16(R_T1, c.start_pc);
				uint32_t *br_nospan = c.e.bne(R_T0, R_T1);
				c.e.li16(R_A0, (uint16_t)iter_cyc);
				c.e.li16(R_A1, (uint16_t)recip16);
				c.e.jal((const void *)ps2_gsu_plot_span_mode1);
				c.e.li16(R_A2, (uint16_t)iter_cyc);
				c.e.patch_br(br_nospan);
			}

			/* v = --reg[12]; sign = zero = v; */
			c.e.lw(R_T0, 12 * 4, R_S0);
			c.e.addiu(R_S3, R_T0, -1);
			c.e.move(R_S2, R_S3);
			c.e.sw(R_S3, 12 * 4, R_S0);
			c.e.andi(R_T0, R_S3, 0xFFFF);
			uint32_t *br = c.e.bne(R_T0, R_ZERO);
			c.e.nop();

			/* Taken stub: checks R13 == start_pc for tight self-loop (incl. PLOT!), else chain_nop / exit_raw */
			GsuTakenStub &st = c.stubs[c.num_stubs++];
			st.br_insn = br;
			st.target_pc = c.start_pc;
			st.ds_op = ds_op;
			st.pending_cyc = c.pending_cyc;
			st.kind = 3;
			{
				int32_t taken_extra = (ds_op == 0x4c) ? (int32_t)c.cost_plot
				                    : ((ds_op >= 0x30 && ds_op <= 0x3b) || (ds_op >= 0x40 && ds_op <= 0x4b) || ds_op == 0x90) ? (int32_t)(c.cost_mem << 1)
				                    : (ds_op >= 0x80 && ds_op <= 0x8e) ? (int32_t)c.cost_mult
				                    : (ds_op == 0x9f) ? (int32_t)c.cost_fmult
				                    : (ds_op == 0xef) ? (int32_t)c.cost_mem : 0;
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + taken_extra;
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
			}

			if (!fall_hot)
			{
				/* Fallthrough crosses a cache line: chain natively when warm, else exit_raw to fill! */
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
				int32_t bcyc = c.pending_cyc;
				c.pending_cyc = 0;
				c.emit_checked_ds_chain(true, fall, ds_op, bcyc);
				insns++;
				ended = true;
				break;
			}

			/* Fallthrough (R12 == 0): execute ds_op inline, charge fetch of `fall` and stop block! */
			int32_t extra = c.emit_simple_1byte(ds_op, 0, 0, 0, 0);
			c.add_cyc((int32_t)c.f_cost + extra);
			c.pc = fall;
			sreg = dreg = alt = flag_b = 0;
			insns++;
			break; /* keep LOOP block minimal so R13==start_pc stays tiny & hot */
		}

		/* LINK #1..#4 (0x91..0x94) */
		if (op >= 0x91 && op <= 0x94)
		{
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			c.e.li16(R_T0, (uint16_t)(cur_r15 + n));
			c.e.sw(R_T0, 11 * 4, R_S0);
			c.pc++;
			sreg = dreg = alt = flag_b = 0;
			insns++;
			continue;
		}

		/* JMP / LJMP (0x98..0x9d) */
		if (op >= 0x98 && op <= 0x9d)
		{
			if (alt & 1)
			{
				/* LJMP: rare bank switch + cache flush; stop before it */
				restore_clean();
				break;
			}
			uint8_t ds_op = c.prg[(uint16_t)(c.pc + 1u)];
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			c.load_reg(R_A0, n, cur_r15);
			if (gsu_is_safe_delay_slot(ds_op))
			{
				int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
				if (tcyc > c.max_cyc) c.max_cyc = tcyc;
				int32_t bcyc = c.pending_cyc;
				c.pending_cyc = 0;
				c.emit_checked_ds_chain(false, 0, ds_op, bcyc);
			}
			else
			{
				c.flush_cyc();
				c.e.sw(R_A0, 15 * 4, R_S0);
				c.e.li16(R_T1, ds_op);
				c.e.j((const void *)ps2_gsu_jit_exit_raw);
				c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
			}
			insns++;
			ended = true;
			break;
		}

		/* IBT / LMS / SMS (0xa0..0xaf) */
		if (op >= 0xa0 && op <= 0xaf)
		{
			if (n == 15 && alt != 2)
			{
				/* Writing R15 via IBT/LMS: rare indirect jump, stop before it */
				restore_clean();
				break;
			}
			if (!c.lines_fit(c.min_pc, (uint16_t)(c.pc + 2u)) || !c.cached_line_ok((uint16_t)(c.pc + 2u), insns))
			{
				stopped_by_lines = true;
				restore_clean();
				break;
			}
			uint8_t imm = c.prg[(uint16_t)(c.pc + 1u)];
			c.touch_pc((uint16_t)(c.pc + 2u));
			c.add_cyc((int32_t)(c.f_cost * 2u));
			if (alt == 0)
			{
				int32_t sv = (int32_t)(int8_t)imm;
				c.e.addiu(R_T0, R_ZERO, sv);
				c.store_reg(R_T0, n);
			}
			else if (alt == 2) /* SMS */
			{
				uint32_t adr = (uint32_t)imm << 1;
				c.add_cyc((int32_t)(c.cost_mem << 1));
				c.load_reg(R_T1, n, cur_r15);
				c.e.li16(R_T0, adr);
				c.e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
				c.e.sb(R_T1, (int)adr, R_S5);
				c.e.srl(R_T1, R_T1, 8);
				c.e.sb(R_T1, (int)(adr + 1u), R_S5);
			}
			else /* LMS (alt == 1 or 3) */
			{
				uint32_t adr = (uint32_t)imm << 1;
				c.add_cyc((int32_t)(c.cost_mem << 1));
				c.e.li16(R_T0, adr);
				c.e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
				c.e.lbu(R_T1, (int)adr, R_S5);
				c.e.lbu(R_T2, (int)(adr + 1u), R_S5);
				c.e.sll(R_T2, R_T2, 8);
				c.e.or_(R_T1, R_T1, R_T2);
				c.store_reg(R_T1, n);
			}
			c.pc = (uint16_t)(c.pc + 2u);
			sreg = dreg = alt = flag_b = 0;
			insns++;
			continue;
		}

		/* MOVES Rn (0xb0..0xbf when flag_b == 1) */
		if (op >= 0xb0 && op <= 0xbf && flag_b)
		{
			if (dreg == 15)
			{
				restore_clean();
				break;
			}
			c.touch_pc((uint16_t)(c.pc + 1u));
			c.add_cyc((int32_t)c.f_cost);
			c.load_reg(R_S3, n, cur_r15);
			c.e.move(R_S2, R_S3);
			c.e.andi(R_T0, R_S3, 0x80);
			c.e.sll(R_S7, R_T0, 16);
			c.store_reg(R_S3, dreg);
			c.pc++;
			sreg = dreg = alt = flag_b = 0;
			insns++;
			continue;
		}

		/* IWT / LM / SM (0xf0..0xff) */
		if (op >= 0xf0 && op <= 0xff)
		{
			if (!c.lines_fit(c.min_pc, (uint16_t)(c.pc + 3u)) || !c.cached_line_ok((uint16_t)(c.pc + 3u), insns))
			{
				stopped_by_lines = true;
				restore_clean();
				break;
			}
			uint16_t imm16 = (uint16_t)c.prg[(uint16_t)(c.pc + 1u)] |
			                 ((uint16_t)c.prg[(uint16_t)(c.pc + 2u)] << 8);
			if (alt == 0 && n == 15)
			{
				/* IWT R15, #imm16: constant direct jump with delay slot! */
				uint8_t ds_op = c.prg[(uint16_t)(c.pc + 3u)];
				c.touch_pc((uint16_t)(c.pc + 3u));
				c.add_cyc((int32_t)(c.f_cost * 3u));
				if (gsu_is_safe_delay_slot(ds_op))
				{
					int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					int32_t bcyc = c.pending_cyc;
					c.pending_cyc = 0;
					c.emit_checked_ds_chain(true, imm16, ds_op, bcyc);
				}
				else if (gsu_is_prefix_op(ds_op) && imm16 > 0u && imm16 - 1u < 0xFFE8u && c.prg[imm16 - 1u] == ds_op)
				{
					c.flush_cyc();
					c.emit_direct_link((uint16_t)(imm16 - 1u));
				}
				else if (gsu_is_prefix_op(ds_op) && (imm16 & 0xFu) != 0xFu && imm16 < 0xFFE8u &&
				         gsu_can_inline_prefixed_1byte(c.prg[imm16], ds_op))
				{
					int32_t tcyc = c.total_cyc + (int32_t)(c.f_cost * 2u) + c.prefixed_1byte_extra_cycles(c.prg[imm16], ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					int32_t bcyc = c.pending_cyc;
					c.pending_cyc = 0;
					c.emit_checked_prefixed_chain(imm16, ds_op, bcyc);
				}
				else
				{
					c.flush_cyc();
					c.e.li16(R_T0, imm16);
					c.e.sw(R_T0, 15 * 4, R_S0);
					c.e.li16(R_T1, ds_op);
					c.e.j((const void *)ps2_gsu_jit_exit_raw);
					c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
				}
				insns++;
				ended = true;
				break;
			}
			if (n == 15 && alt != 2)
			{
				/* LM R15, (imm16): indirect jump/return from RAM with delay slot! */
				uint8_t ds_op = c.prg[(uint16_t)(c.pc + 3u)];
				c.touch_pc((uint16_t)(c.pc + 3u));
				c.add_cyc((int32_t)(c.f_cost * 3u + (c.cost_mem << 1)));
				c.e.li16(R_T0, imm16);
				c.e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
				c.e.addu(R_T2, R_S5, R_T0);
				c.e.lbu(R_A0, 0, R_T2);
				c.e.li16(R_T0, imm16 ^ 1u);
				c.e.addu(R_T2, R_S5, R_T0);
				c.e.lbu(R_T2, 0, R_T2);
				c.e.sll(R_T2, R_T2, 8);
				c.e.or_(R_A0, R_A0, R_T2);
				if (gsu_is_safe_delay_slot(ds_op))
				{
					int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					int32_t bcyc = c.pending_cyc;
					c.pending_cyc = 0;
					c.emit_checked_ds_chain(false, 0, ds_op, bcyc);
				}
				else
				{
					c.flush_cyc();
					c.e.sw(R_A0, 15 * 4, R_S0);
					c.e.li16(R_T1, ds_op);
					c.e.j((const void *)ps2_gsu_jit_exit_raw);
					c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
				}
				insns++;
				ended = true;
				break;
			}
			c.touch_pc((uint16_t)(c.pc + 3u));
			c.add_cyc((int32_t)(c.f_cost * 3u));
			if (alt == 0) /* IWT Rn, #imm16 */
			{
				c.e.li16(R_T0, imm16);
				c.store_reg(R_T0, n);
			}
			else if (alt == 2) /* SM (imm16), Rn */
			{
				c.add_cyc((int32_t)(c.cost_mem << 1));
				c.load_reg(R_T1, n, cur_r15);
				c.e.li16(R_T0, imm16);
				c.e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
				c.e.addu(R_T2, R_S5, R_T0);
				c.e.sb(R_T1, 0, R_T2);
				c.e.li16(R_T0, imm16 ^ 1u);
				c.e.addu(R_T2, R_S5, R_T0);
				c.e.srl(R_T1, R_T1, 8);
				c.e.sb(R_T1, 0, R_T2);
			}
			else /* LM Rn, (imm16) */
			{
				c.add_cyc((int32_t)(c.cost_mem << 1));
				c.e.li16(R_T0, imm16);
				c.e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
				c.e.addu(R_T2, R_S5, R_T0);
				c.e.lbu(R_T1, 0, R_T2);
				c.e.li16(R_T0, imm16 ^ 1u);
				c.e.addu(R_T2, R_S5, R_T0);
				c.e.lbu(R_T2, 0, R_T2);
				c.e.sll(R_T2, R_T2, 8);
				c.e.or_(R_T1, R_T1, R_T2);
				c.store_reg(R_T1, n);
			}
			c.pc = (uint16_t)(c.pc + 3u);
			sreg = dreg = alt = flag_b = 0;
			insns++;
			if (n == 13 && alt != 2)
				break;
			continue;
		}

		/* All remaining 1-byte ALU / mem / PLOT / COLOR / GETC / GETB / INC / DEC ops.
		 * If dreg == 15: handle hot Star Fox indirect returns/jumps (TO R15; LDW/LDB, GETB). */
		bool writes_dreg = !(op == 0x01 || (op >= 0x30 && op <= 0x3b) || op == 0x4c || op == 0x4e ||
		                     (op >= 0x60 && op <= 0x6f && alt == 3) || op == 0x90 ||
		                     (op >= 0xd0 && op <= 0xdf) || (op >= 0xe0 && op <= 0xee));
		if (writes_dreg && dreg == 15)
		{
			if ((op >= 0x40 && op <= 0x4b) || (op >= 0x50 && op <= 0x5f) || op == 0xef)
			{
				uint8_t ds_op = c.prg[(uint16_t)(c.pc + 1u)];
				c.touch_pc((uint16_t)(c.pc + 1u));
				if (op >= 0x40 && op <= 0x4b)
				{
					/* TO R15; LDW/LDB (Rn): Star Fox subroutine RETURN (TO R15; LDW (R10); NOP)! */
					c.load_reg(R_T0, n, cur_r15);
					c.e.sw(R_T0, (int)offsetof(FxRegs_s, vLastRamAdr), R_S0);
					c.e.andi(R_T2, R_T0, 0xFFFF);
					c.e.addu(R_T3, R_S5, R_T2);
					c.e.lbu(R_A0, 0, R_T3);
					if (alt & 1)
					{
						c.add_cyc((int32_t)(c.f_cost + c.cost_mem));
					}
					else
					{
						c.e.xori(R_T2, R_T2, 1);
						c.e.addu(R_T3, R_S5, R_T2);
						c.e.lbu(R_T2, 0, R_T3);
						c.e.sll(R_T2, R_T2, 8);
						c.e.or_(R_A0, R_A0, R_T2);
						c.add_cyc((int32_t)(c.f_cost + (c.cost_mem << 1)));
					}
				}
				else if (op >= 0x50 && op <= 0x5f)
				{
					/* TO R15; ADD/ADC Rn/#n: Star Fox jump table / relative jump! */
					c.load_reg(R_T0, sreg, cur_r15);
					if (alt & 2)
						c.e.li16(R_T1, n);
					else
						c.load_reg(R_T1, n, cur_r15);
					c.e.andi(R_T0, R_T0, 0xFFFF);
					if (!(alt & 2))
						c.e.andi(R_T1, R_T1, 0xFFFF);
					c.e.addu(R_S3, R_T0, R_T1);
					if (alt & 1)
						c.e.addu(R_S3, R_S3, R_S4);
					c.e.srl(R_S4, R_S3, 16);
					c.e.xor_(R_T2, R_T0, R_T1);
					c.e.nor(R_T2, R_T2, R_ZERO);
					c.e.xor_(R_T3, R_T1, R_S3);
					c.e.and_(R_S7, R_T2, R_T3);
					c.e.andi(R_S7, R_S7, 0x8000);
					c.e.move(R_S2, R_S3);
					c.e.andi(R_A0, R_S3, 0xFFFF);
					c.add_cyc((int32_t)c.f_cost);
				}
				else
				{
					/* TO R15; GETB/GETBH/GETBL/GETBS: Star Fox inline byte jump! */
					c.e.lbu(R_A0, (int)offsetof(FxRegs_s, vRomBuffer), R_S0);
					if (alt == 1)
					{
						c.load_reg(R_T1, sreg, cur_r15);
						c.e.andi(R_T1, R_T1, 0xFF);
						c.e.sll(R_A0, R_A0, 8);
						c.e.or_(R_A0, R_T1, R_A0);
					}
					else if (alt == 2)
					{
						c.load_reg(R_T1, sreg, cur_r15);
						c.e.andi(R_T1, R_T1, 0xFF00);
						c.e.or_(R_A0, R_T1, R_A0);
					}
					else if (alt == 3)
					{
						c.e.sll(R_A0, R_A0, 24);
						c.e.sra(R_A0, R_A0, 24);
					}
					c.add_cyc((int32_t)(c.f_cost + c.cost_mem));
				}

				if (gsu_is_safe_delay_slot(ds_op))
				{
					int32_t tcyc = c.total_cyc + (int32_t)c.f_cost + c.ds_extra_cycles(ds_op);
					if (tcyc > c.max_cyc) c.max_cyc = tcyc;
					int32_t bcyc = c.pending_cyc;
					c.pending_cyc = 0;
					c.emit_checked_ds_chain(false, 0, ds_op, bcyc);
				}
				else
				{
					c.flush_cyc();
					c.e.andi(R_A0, R_A0, 0xFFFF);
					c.e.sw(R_A0, 15 * 4, R_S0);
					c.e.li16(R_T1, ds_op);
					c.e.j((const void *)ps2_gsu_jit_exit_raw);
					c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
				}
				insns++;
				ended = true;
				break;
			}
			restore_clean();
			break;
		}

		c.touch_pc((uint16_t)(c.pc + 1u));
		uint32_t wrote_r13 = (writes_dreg && dreg == 13);
		bool dead_fl = !wrote_r13 && !stop_after_clean && c.next_clobbers_all_flags((uint16_t)(c.pc + 1u), insns);
		int32_t extra = c.emit_simple_1byte(op, sreg, dreg, alt, cur_r15, dead_fl);
		c.add_cyc((int32_t)c.f_cost + extra);
		c.pc++;
		sreg = dreg = alt = flag_b = 0;
		insns++;
		if (wrote_r13)
			break;
	}

	if (insns == 0 || c.e.overflow)
	{
		if (insns == 0 && !stopped_by_lines)
			return gsu_insert(tag, GSU_REJECT, 0);
		return NULL;
	}

	if (!ended)
	{
		c.flush_cyc();
		/* c.pc was already touched by the last instruction's cur_r15 fetch,
		 * so its 16-byte cache line is guaranteed already verified by our prologue! */
		if (c.cache_active)
			c.emit_direct_link_checked(c.pc);
		else
			c.emit_direct_link(c.pc);
	}

	/* Emit exit_start stub (used by prologue and self-loop budget check) */
	uint32_t *exit_start = c.e.p;
	c.e.j((const void *)ps2_gsu_jit_exit_pc);
	c.e.li16(R_A0, c.start_pc);

	/* Emit taken-branch and LOOP stubs */
	for (int i = 0; i < c.num_stubs; i++)
	{
		const GsuTakenStub &st = c.stubs[i];
		if (st.kind == 4)
		{
			/* Patch inline BRA self-loop budget check */
			GsuEmit pe = { st.br_insn, st.br_insn, st.br_insn + 3, false };
			pe.slti(R_AT, R_S1, c.max_cyc + 1);
			uint32_t *br = pe.bne(R_AT, R_ZERO);
			pe.patch_br_to(br, exit_start);
			pe.nop();
			continue;
		}

		c.e.patch_br(st.br_insn);
		if (st.kind == 0)
		{
			/* Bcc self-loop back to start_pc with safe inline ds_op */
			int32_t extra = c.emit_simple_1byte(st.ds_op, 0, 0, 0, 0);
			int32_t cyc = st.pending_cyc + (int32_t)c.f_cost + extra;
			if (cyc != 0)
				c.e.addiu(R_S1, R_S1, -cyc);
			c.e.slti(R_AT, R_S1, c.max_cyc + 1);
			uint32_t *br_ex = c.e.bne(R_AT, R_ZERO);
			c.e.patch_br_to(br_ex, exit_start);
			c.e.nop();
			c.e.j((const void *)c.body_top);
			c.e.nop();
		}
		else if (st.kind == 1)
		{
			/* External Bcc with safe 1-byte delay slot: check_target + inline ds_op + direct link! */
			c.emit_checked_ds_chain(true, st.target_pc, st.ds_op, st.pending_cyc);
		}
		else if (st.kind == 2)
		{
			/* External Bcc with non-safe delay slot: exit before ds_op */
			if (st.pending_cyc != 0)
				c.e.addiu(R_S1, R_S1, -st.pending_cyc);
			c.e.li16(R_T0, st.target_pc);
			c.e.sw(R_T0, 15 * 4, R_S0);
			c.e.li16(R_T1, st.ds_op);
			c.e.j((const void *)ps2_gsu_jit_exit_raw);
			c.e.sb(R_T1, (int)offsetof(FxRegs_s, vPipe), R_S0);
		}
		else if (st.kind == 3)
		{
			/* LOOP taken: fast-path R13 == start_pc (stays 100% native!), else checked_ds_chain! */
			c.e.lw(R_A0, 13 * 4, R_S0);
			c.e.andi(R_A0, R_A0, 0xFFFF);
			c.e.li16(R_T1, c.start_pc);
			uint32_t *br_other = c.e.bne(R_A0, R_T1);
			c.e.nop();

			/* R13 == start_pc! Execute ds_op (e.g., PLOT!) and jump straight to body_top! */
			int32_t extra = c.emit_simple_1byte(st.ds_op, 0, 0, 0, 0);
			int32_t cyc = st.pending_cyc + (int32_t)c.f_cost + extra;
			if (cyc != 0)
				c.e.addiu(R_S1, R_S1, -cyc);
			c.e.slti(R_AT, R_S1, c.max_cyc + 1);
			uint32_t *br_ex = c.e.bne(R_AT, R_ZERO);
			c.e.patch_br_to(br_ex, exit_start);
			c.e.nop();
			c.e.j((const void *)c.body_top);
			c.e.nop();

			/* R13 != start_pc: still inline ds_op and chain directly to R13! */
			c.e.patch_br(br_other);
			c.emit_checked_ds_chain(false, 0, st.ds_op, st.pending_cyc);
		}
		else if (st.kind == 5)
		{
			/* Prefix ds_op self-loop (target == start_pc + 1 && prg[start_pc] == ds_op) */
			if (st.pending_cyc != 0)
				c.e.addiu(R_S1, R_S1, -st.pending_cyc);
			c.e.slti(R_AT, R_S1, c.max_cyc + 1);
			uint32_t *br_ex = c.e.bne(R_AT, R_ZERO);
			c.e.patch_br_to(br_ex, exit_start);
			c.e.nop();
			c.e.j((const void *)c.body_top);
			c.e.nop();
		}
		else if (st.kind == 6)
		{
			/* Prefix ds_op matches prg[target - 1]: direct link to target - 1! */
			if (st.pending_cyc != 0)
				c.e.addiu(R_S1, R_S1, -st.pending_cyc);
			uint16_t tgt = (uint16_t)(st.target_pc - 1u);
			if (c.cache_active && (tgt >> 4) >= (c.min_pc >> 4) && (tgt >> 4) <= (c.max_pc >> 4))
				c.emit_direct_link_checked(tgt);
			else
				c.emit_direct_link(tgt);
		}
		else if (st.kind == 7)
		{
			/* Prefix ds_op + inline 1-byte op2 at target + direct link to target + 1 */
			c.emit_checked_prefixed_chain(st.target_pc, st.ds_op, st.pending_cyc);
		}
		else if (st.kind == 8)
		{
			/* CACHE flush path: update vCacheBaseReg & vCacheMask, then exit clean at cur_r15 */
			if (st.pending_cyc != 0)
				c.e.addiu(R_S1, R_S1, -st.pending_cyc);
			c.e.jal((const void *)ps2_gsu_cache_flush);
			c.e.li16(R_A0, (uint16_t)(st.target_pc & 0xFFF0u));
			c.e.j((const void *)ps2_gsu_jit_exit_pc);
			c.e.li16(R_A0, st.target_pc);
		}
	}

	if (c.e.overflow)
		return NULL;

	/* Patch prologue with final min_line, nlines, base_mask, max_cyc */
	uint32_t min_line = c.min_pc >> 4;
	uint32_t nlines = ((c.max_pc >> 4) - min_line) + 1u;
	if (nlines > GSU_MAX_NLINES || c.max_cyc > 30000)
		return gsu_insert(tag, GSU_REJECT, 0);

	GsuEmit pe = { c.e.base, c.e.base, c.e.base + prologue_words, false };
	if (cache_active)
	{
		/* Words 0..11: inline cache check (bCacheActive==1 is invariant; zero jal/BTAC miss!
		 * Skipped by _chk direct links when nlines == 1 -> jumps straight to word 12!). */
		if (cached)
		{
			uint32_t base_mask = (1u << nlines) - 1u;
			pe.lhu(R_T0, (int)offsetof(FxRegs_s, vCacheBaseReg), R_S0); /* 0 */
			pe.lw(R_T2, (int)offsetof(FxRegs_s, vCacheMask), R_S0);     /* 1 */
			pe.srl(R_T0, R_T0, 4);                                      /* 2 */
			pe.li16(R_T1, min_line & 0xFFFu);                           /* 3 */
			pe.subu(R_T1, R_T1, R_T0);                                  /* 4 */
			pe.andi(R_T1, R_T1, 0x0FFF);                                /* 5 */
			pe.sltiu(R_AT, R_T1, (int)(33u - nlines));                  /* 6 */
			uint32_t *b1 = pe.beq(R_AT, R_ZERO);                        /* 7 */
			pe.patch_br_to(b1, exit_start);
			pe.srlv(R_T2, R_T2, R_T1);                                  /* 8 */
			pe.andi(R_T2, R_T2, (int)base_mask);                        /* 9 */
			if (nlines == 1u)
			{
				uint32_t *b2 = pe.beq(R_T2, R_ZERO);                /* 10 */
				pe.patch_br_to(b2, exit_start);
				pe.nop();                                           /* 11 */
			}
			else
			{
				pe.addiu(R_T2, R_T2, -(int)base_mask);              /* 10 */
				uint32_t *b2 = pe.bne(R_T2, R_ZERO);                /* 11 */
				pe.patch_br_to(b2, exit_start);
			}
		}
		else
		{
			/* !cached && cache_active: verify [min_line..min_line+nlines-1] misses [cbr>>4..+31] */
			pe.lhu(R_T0, (int)offsetof(FxRegs_s, vCacheBaseReg), R_S0); /* 0 */
			pe.li16(R_T1, min_line & 0xFFFu);                           /* 1 */
			pe.srl(R_T0, R_T0, 4);                                      /* 2 */
			pe.subu(R_T1, R_T1, R_T0);                                  /* 3 */
			pe.andi(R_T1, R_T1, 0x0FFF);                                /* 4 */
			pe.sltiu(R_AT, R_T1, 32);                                   /* 5 */
			uint32_t *b1 = pe.bne(R_AT, R_ZERO);                        /* 6 */
			pe.patch_br_to(b1, exit_start);
			pe.nop();                                                   /* 7 */
			pe.sltiu(R_AT, R_T1, (int)(4097u - nlines));                /* 8 */
			uint32_t *b2 = pe.beq(R_AT, R_ZERO);                        /* 9 */
			pe.patch_br_to(b2, exit_start);
			pe.nop();                                                   /* 10 */
			pe.nop();                                                   /* 11 */
		}
	}
	/* Budget check (words 12..14 if cache_active, else 0..2).
	 * NOTE: for cached nlines >= 2, word 12 is ALSO the delay slot of word 11's bne! */
	pe.slti(R_AT, R_S1, c.max_cyc + 1);
	uint32_t *b0 = pe.bne(R_AT, R_ZERO);
	pe.patch_br_to(b0, exit_start);
	pe.nop();

	uint32_t words = (uint32_t)(c.e.p - c.e.base);
	uint32_t aligned_words = (words + 3u) & ~3u;
	gsu_used += aligned_words;
	ps2_gsu_jit_stat_blocks++;
	ps2_gsu_jit_stat_bytes = gsu_used * 4u;

	FlushCache(0);
	FlushCache(2);

	uint32_t mc_meta = (c.max_cyc > 4095) ? 4095u : (uint32_t)c.max_cyc;
	uint32_t meta = (min_line & 0xFFFu) | ((nlines & 0xFFu) << 12) | ((mc_meta & 0xFFFu) << 20);
	return gsu_insert(tag, (void *)c.e.base, meta, c.crossed_after_branch ? 0u : 1u);
}

extern "C" void *ps2_gsu_jit_resolve_link(uint32_t *slot, uint32_t target_pc, uint32_t tag_hi, uint32_t line_verified)
{
	target_pc &= 0xFFFFu;
	uint32_t tag = tag_hi | target_pc;
	uint32_t resets0 = ps2_gsu_jit_stat_resets;
	const GsuJitEntry *ent = gsu_lookup(tag);
	if (!ent)
	{
		ent = gsu_compile_block(tag, tag_hi, (uint16_t)target_pc);
		if (!ent || ps2_gsu_jit_stat_resets != resets0)
			return NULL;
	}
	GsuEmit pe = { slot, slot, slot + 2, false };
	if (ent->code == GSU_REJECT)
	{
		pe.j((const void *)ps2_gsu_jit_exit_pc);
		pe.li16(R_A0, target_pc);
		FlushCache(0);
		FlushCache(2);
		return NULL;
	}
	void *dest = ent->code;
	if (line_verified && (tag_hi & (1u << 28)))
	{
		uint32_t min_line = ent->meta & 0xFFFu;
		uint32_t nlines = (ent->meta >> 12) & 0xFFu;
		if (nlines == 1u && min_line == (target_pc >> 4))
			dest = (void *)((uint32_t *)ent->code + 12); /* skip inline cache check! */
	}
	pe.j(dest);
	pe.nop();
	FlushCache(0);
	FlushCache(2);
	return dest;
}

uint32_t ps2_gsu_jit_exec(uint32_t cycles, uint32_t budget, int *out_clean)
{
	*out_clean = 1;
	if (__builtin_expect(!gsu_ready && !gsu_ensure_alloc(), 0))
		return cycles;

	GsuEnterArgs args;
	args.gsu = &GSU;
	args.budget = budget;
	args.sets = (void *)&gsu_sets[0][0];
	args.out_clean = out_clean;

	for (;;)
	{
		if (cycles >= budget || budget - cycles <= GSU.vCostCache)
		{
			*out_clean = 2;
			return cycles;
		}

		uint32_t bank = GSU.vPrgBankReg & 0x7Fu;
		if (bank >= 0x70u && bank <= 0x73u)
			return cycles; /* GSU executing from RAM: let interpreter handle */
		if (GSU.vMode > 3u)
			return cycles;

		uint16_t start_pc = (uint16_t)((GSU.avReg[15] - 1u) & 0xFFFFu);
		bool cache_active = (GSU.bCacheActive != 0);
		bool cached = false;
		uint32_t start_fca = 0;
		if (cache_active)
		{
			start_fca = (uint32_t)((start_pc - GSU.vCacheBaseReg) & 0xFFFFu);
			if (start_fca < 512u)
			{
				if (!(GSU.vCacheMask & (1u << (start_fca >> 4))) && (start_pc & 0xFu) == 0xFu)
					return cycles; /* 1/16 edge: start_pc is at line end, first fetch is next line */
				cached = true;
			}
		}

		uint32_t cs = (GSU.vCostCache == 1u) ? 1u : 0u;
		uint32_t ms0 = (GSU.vCostMult == 1u) ? 1u : 0u;
		uint32_t tag_hi = 0x80000000u | (cache_active ? (1u << 28) : 0u) | (cached ? (1u << 27) : 0u) |
		                  ((GSU.vMode & 3u) << 25) | (ms0 << 24) | (cs << 23) | (bank << 16);
		uint32_t tag = tag_hi | start_pc;

		uint32_t l0_idx = (tag ^ (tag >> 8) ^ (tag >> 16)) & GSU_L0_MASK;
		const GsuJitEntry *ent = &gsu_l0[l0_idx];
		if (__builtin_expect(ent->tag != tag, 0))
		{
			ent = gsu_lookup(tag);
			if (!ent)
			{
				ent = gsu_compile_block(tag, tag_hi, start_pc);
				if (!ent)
					return cycles;
			}
			gsu_l0[l0_idx] = *ent;
		}
		if (ent->code == GSU_REJECT)
			return cycles;

		uint32_t max_cyc = (ent->meta >> 20) & 0xFFFu;
		if (budget - cycles <= max_cyc)
		{
			*out_clean = 2;
			return cycles;
		}
		if (cache_active)
		{
			uint32_t min_line = ent->meta & 0xFFFu;
			uint32_t nlines = (ent->meta >> 12) & 0xFFu;
			uint32_t off = (min_line - (GSU.vCacheBaseReg >> 4)) & 0xFFFu;
			if (cached)
			{
				uint32_t mask = (1u << nlines) - 1u;
				if (off > (32u - nlines))
					return cycles;
				uint32_t missing = mask & ~(GSU.vCacheMask >> off);
				if (__builtin_expect(missing != 0, 0))
				{
					if (!ent->pad && missing != (1u << ((start_fca >> 4) - off)))
						return cycles;
					uint32_t fill_cyc = (uint32_t)__builtin_popcount(missing) * (GSU.vCostMem << 4);
					if (budget - cycles <= max_cyc + fill_cyc)
					{
						*out_clean = 2;
						return cycles;
					}
					GSU.vCacheMask |= (missing << off);
					cycles += fill_cyc;
				}
			}
			else
			{
				if (off < 32u || off + nlines > 4096u)
					return cycles;
			}
		}

		args.cycles_rem = budget - cycles;
		args.tag_hi = tag_hi;

		/* Both budget and cache status are verified above: enter straight at body_top! */
		ps2_gsu_jit_enter((void *)((uint32_t *)ent->code + (cache_active ? 15 : 3)), &args);
		uint32_t after = GSU.vCycles;
		if (after <= cycles)
			return cycles;
		cycles = after;
		if (!(GSU.vStatusReg & FLG_G) || cycles >= budget || !*out_clean)
			return cycles;
	}
}

#else

void ps2_gsu_jit_reset(void) {}
uint32_t ps2_gsu_jit_exec(uint32_t cycles, uint32_t budget, int *out_clean)
{
	(void)budget;
	*out_clean = 1;
	return cycles;
}

#endif
