/* R5900 SA-1 65c816 dynamic recompiler (see ps2_sa1_jit.h).
 *
 * Compiles native-mode (E=0) ROM-resident SA-1 65c816 blocks into R5900 code:
 *   - Constant ONE_CYCLE=2 ROM fetch timing (no FastROMSpeed/NextEvent checks)
 *   - Inline 2 KB I-RAM ($00:0000..$07FF) fast paths for DP and Stack
 *   - Direct self-loop back-edges and patchable direct block links
 *   - Pure short spin-wait loops (<= 12 B, read-only) yield to S9xSA1IdleLoopCheck
 *   - Fast assembly SA1.Map / WriteMap / BWRAM / SA1RAM helpers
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
#include "memmap.h"
#include "sa1.h"
#include "ps2_sa1_jit.h"

uint32_t ps2_sa1_jit_stat_blocks = 0;
uint32_t ps2_sa1_jit_stat_bytes = 0;
uint32_t ps2_sa1_jit_stat_resets = 0;

#ifdef _MIPS_ARCH_R5900

/* Verify struct SSA1Registers and struct SSA1 offsets assumed by ps2_sa1_jit_asm.S */
static_assert(offsetof(SSA1Registers, DB) == 0x00, "DB");
static_assert(offsetof(SSA1Registers, P) == 0x02, "P");
static_assert(offsetof(SSA1Registers, A) == 0x04, "A");
static_assert(offsetof(SSA1Registers, D) == 0x06, "D");
static_assert(offsetof(SSA1Registers, S) == 0x08, "S");
static_assert(offsetof(SSA1Registers, X) == 0x0A, "X");
static_assert(offsetof(SSA1Registers, Y) == 0x0C, "Y");
static_assert(offsetof(SSA1Registers, PC) == 0x10, "PC");
static_assert(offsetof(SSA1, _Carry) == 0x0008, "_Carry");
static_assert(offsetof(SSA1, _Zero) == 0x0009, "_Zero");
static_assert(offsetof(SSA1, _Negative) == 0x000A, "_Negative");
static_assert(offsetof(SSA1, _Overflow) == 0x000B, "_Overflow");
static_assert(offsetof(SSA1, ShiftedPB) == 0x000C, "ShiftedPB");
static_assert(offsetof(SSA1, ShiftedDB) == 0x0010, "ShiftedDB");
static_assert(offsetof(SSA1, Flags) == 0x0014, "Flags");
static_assert(offsetof(SSA1, Cycles) == 0x0018, "Cycles");
static_assert(offsetof(SSA1, Map) == 0x0068, "Map");
static_assert(offsetof(SSA1, WriteMap) == 0x4128, "WriteMap");
static_assert(offsetof(SSA1, BWRAM) == 0x8128, "BWRAM");
static_assert(offsetof(SSA1, arithmetic_op) == 0x8140, "arithmetic_op");
static_assert(offsetof(SSA1, op1) == 0x8144, "op1");
static_assert(offsetof(SSA1, op2) == 0x8146, "op2");
static_assert(offsetof(SSA1, sum) == 0x8148, "sum");
static_assert(offsetof(SSA1, VirtualBitmapFormat) == 0x8151, "VirtualBitmapFormat");

static_assert((int)CMemory::MAP_PPU == 1, "MAP_PPU");
static_assert((int)CMemory::MAP_LOROM_SRAM == 2, "MAP_LOROM_SRAM");
static_assert((int)CMemory::MAP_HIROM_SRAM == 4, "MAP_HIROM_SRAM");
static_assert((int)CMemory::MAP_SA1RAM == 6, "MAP_SA1RAM");
static_assert((int)CMemory::MAP_BWRAM == 7, "MAP_BWRAM");
static_assert((int)CMemory::MAP_BWRAM_BITMAP == 8, "MAP_BWRAM_BITMAP");
static_assert((int)CMemory::MAP_LAST == 19, "MAP_LAST");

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

struct Sa1EnterArgs
{
	void *sa1;
	int32_t limit;
	uint32_t tag_hi;
	void *sets;
	uint8_t *iram;
	uint8_t *sram;
};

extern "C" {
void ps2_sa1_jit_enter(void *code, Sa1EnterArgs *args);
void ps2_sa1_jit_exit_pc(void);
void ps2_sa1_jit_chain(void);
void ps2_sa1_jit_link_tramp(void);
void ps2_sa1_r8(void);
void ps2_sa1_r16(void);
void ps2_sa1_w8(void);
void ps2_sa1_w16(void);
}

extern "C" uint32_t ps2_sa1_io_r8(uint32_t addr)
{
	return (uint32_t)S9xSA1GetByte(addr);
}

extern "C" uint32_t ps2_sa1_io_r16(uint32_t addr, uint32_t wrap)
{
	return (uint32_t)S9xSA1GetWord(addr, (enum s9xwrap_t)wrap);
}

extern "C" uint32_t ps2_sa1_io_w8(uint32_t addr, uint32_t byte)
{
	uint32_t r0 = ps2_sa1_jit_stat_resets;
	S9xSA1SetByte((uint8)byte, addr);
	return (ps2_sa1_jit_stat_resets != r0 || SA1.Flags != 0 || SA1.WaitingForInterrupt ||
	        (Memory.FillRAM[0x2200] & 0x60) != 0) ? 1u : 0u;
}

extern "C" uint32_t ps2_sa1_io_w16(uint32_t addr, uint32_t word, uint32_t wrap_ord)
{
	uint32_t r0 = ps2_sa1_jit_stat_resets;
	enum s9xwrap_t w = (enum s9xwrap_t)(wrap_ord & 3u);
	enum s9xwriteorder_t o = (wrap_ord & 4u) ? WRITE_10 : WRITE_01;
	S9xSA1SetWord((uint16)word, addr, w, o);
	return (ps2_sa1_jit_stat_resets != r0 || SA1.Flags != 0 || SA1.WaitingForInterrupt ||
	        (Memory.FillRAM[0x2200] & 0x60) != 0) ? 1u : 0u;
}

/* ---- Block Cache (512 sets x 4 ways) & 512 KB Code Buffer ----------- */

#define SA1_SETS       512
#define SA1_SET_MASK   (SA1_SETS - 1)
#define SA1_WAYS       4
#define SA1_CODE_WORDS (128 * 1024) /* 512 KB */
#define SA1_MAX_INSNS  24
#define SA1_REJECT     ((void *)ps2_sa1_jit_exit_pc)

struct Sa1JitEntry
{
	uint32_t tag;
	void *code;
	int32_t max_cyc;
	uint32_t pad;
};
static_assert(sizeof(Sa1JitEntry) == 16, "Sa1JitEntry size");

static Sa1JitEntry (*sa1_sets)[SA1_WAYS] = NULL;
static uint32_t *sa1_code = NULL;
static uint32_t sa1_used = 0;
static bool sa1_ready = false;

static inline uint32_t sa1_set_index(uint32_t tag)
{
	return (tag ^ (tag >> 9)) & SA1_SET_MASK;
}

static inline const Sa1JitEntry *sa1_lookup(uint32_t tag)
{
	const Sa1JitEntry *s = sa1_sets[sa1_set_index(tag)];
	if (s[0].tag == tag) return &s[0];
	if (s[1].tag == tag) return &s[1];
	if (s[2].tag == tag) return &s[2];
	if (s[3].tag == tag) return &s[3];
	return NULL;
}

static const Sa1JitEntry *sa1_insert(uint32_t tag, void *code, int32_t max_cyc)
{
	Sa1JitEntry *s = sa1_sets[sa1_set_index(tag)];
	for (int i = 0; i < SA1_WAYS; i++)
	{
		if (s[i].tag == 0 || s[i].tag == tag)
		{
			s[i].tag = tag;
			s[i].code = code;
			s[i].max_cyc = max_cyc;
			return &s[i];
		}
	}
	s[3] = s[2];
	s[2] = s[1];
	s[1] = s[0];
	s[0].tag = tag;
	s[0].code = code;
	s[0].max_cyc = max_cyc;
	return &s[0];
}

static bool sa1_ensure_alloc(void)
{
	if (sa1_ready)
		return true;
	if (!sa1_sets)
		sa1_sets = (Sa1JitEntry (*)[SA1_WAYS])memalign(64, SA1_SETS * sizeof(*sa1_sets));
	if (!sa1_code)
		sa1_code = (uint32_t *)memalign(64, SA1_CODE_WORDS * sizeof(uint32_t));
	if (!sa1_sets || !sa1_code)
		return false;
	memset(sa1_sets, 0, SA1_SETS * sizeof(*sa1_sets));
	sa1_used = 0;
	sa1_ready = true;
	return true;
}

void ps2_sa1_jit_reset(void)
{
	if (!sa1_ready)
		return;
	memset(sa1_sets, 0, SA1_SETS * sizeof(*sa1_sets));
	sa1_used = 0;
	ps2_sa1_jit_stat_blocks = 0;
	ps2_sa1_jit_stat_bytes = 0;
	ps2_sa1_jit_stat_resets++;
	FlushCache(0);
	FlushCache(2);
}

static inline bool sa1_block_is_rom(uint32_t pb, uint16_t pc)
{
	uint32_t blk = ((pb << 16) | pc) >> MEMMAP_SHIFT;
	uint8 *p = SA1.Map[blk];
	if (p < (uint8 *)CMemory::MAP_LAST)
		return false;
	uint8 *addr = p + pc;
	return addr >= Memory.ROM && addr < Memory.ROM + Memory.CalculatedSize;
}

/* ---- Minimal MIPS III / R5900 Emitter ------------------------------- */

enum Sa1MipsReg
{
	R_ZERO = 0, R_AT = 1, R_V0 = 2, R_V1 = 3,
	R_A0 = 4, R_A1 = 5, R_A2 = 6, R_A3 = 7,
	R_T0 = 8, R_T1 = 9, R_T2 = 10, R_T3 = 11,
	R_T4 = 12, R_T5 = 13, R_T6 = 14, R_T7 = 15,
	R_S0 = 16, /* SA1.Cycles */
	R_S1 = 17, /* limit */
	R_S2 = 18, /* A.W */
	R_S3 = 19, /* X.W */
	R_S4 = 20, /* Y.W */
	R_S5 = 21, /* S.W */
	R_S6 = 22, /* 0x70000000 */
	R_S7 = 23, /* &SA1 */
	R_T8 = 24, R_T9 = 25,
	R_SP = 29, R_FP = 30, R_RA = 31
};

struct Sa1Emit
{
	uint32_t *base;
	uint32_t *p;
	uint32_t *limit;
	bool overflow;

	inline void raw(uint32_t w) { if (p < limit) *p++ = w; else overflow = true; }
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
		raw(((uint32_t)op << 26) | (((uint32_t)(uintptr_t)target >> 2) & 0x03FFFFFFu));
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
	inline void sllv(int d, int t, int s) { rtype(s, t, d, 0, 0x04); }
	inline void mult(int s, int t) { rtype(s, t, 0, 0, 0x18); }
	inline void mflo(int d) { rtype(0, 0, d, 0, 0x12); }
	inline void addiu(int t, int s, int imm) { itype(0x09, s, t, imm); }
	inline void sltiu(int t, int s, int imm) { itype(0x0B, s, t, imm); }
	inline void andi(int t, int s, int imm) { itype(0x0C, s, t, imm); }
	inline void ori(int t, int s, int imm) { itype(0x0D, s, t, imm); }
	inline void xori(int t, int s, int imm) { itype(0x0E, s, t, imm); }
	inline void lui(int t, int imm) { itype(0x0F, 0, t, imm); }

	inline void lh(int t, int off, int b) { itype(0x21, b, t, off); }
	inline void lbu(int t, int off, int b) { itype(0x24, b, t, off); }
	inline void lhu(int t, int off, int b) { itype(0x25, b, t, off); }
	inline void lw(int t, int off, int b) { itype(0x23, b, t, off); }
	inline void sb(int t, int off, int b) { itype(0x28, b, t, off); }
	inline void sh(int t, int off, int b) { itype(0x29, b, t, off); }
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
	inline void li24(int t, uint32_t v)
	{
		if (v < 0x10000u)
			li16(t, v);
		else
		{
			lui(t, (int)((v >> 16) & 0xFFFFu));
			if (v & 0xFFFFu)
				ori(t, t, (int)(v & 0xFFFFu));
		}
	}
};

/* ---- SA-1 Compiler Context ------------------------------------------ */

struct Sa1TakenStub
{
	uint32_t *br_insn;
	uint16_t target_pc;
	bool self_loop;
	int32_t cyc_add;
};

struct Sa1Ctx
{
	Sa1Emit e;
	const uint8_t *pcbase;
	uint32_t pb;
	uint32_t block_id;
	bool m8;
	bool x8;
	bool dl_nz;
	bool dec;
	bool d_zero;
	bool db_zero;
	uint16_t start_pc;
	uint16_t pc;
	uint32_t *body_top;

	int32_t max_cyc;
	int32_t cur_worst_cyc;
	bool wrote_mem;

	Sa1TakenStub stubs[16];
	int num_stubs;

	inline uint8_t u8(uint16_t a) const { return pcbase[a]; }
	inline uint16_t u16(uint16_t a) const { return (uint16_t)pcbase[a] | ((uint16_t)pcbase[(uint16_t)(a + 1u)] << 8); }
	inline uint32_t u24(uint16_t a) const
	{
		return (uint32_t)pcbase[a] | ((uint32_t)pcbase[(uint16_t)(a + 1u)] << 8) |
		       ((uint32_t)pcbase[(uint16_t)(a + 2u)] << 16);
	}

	inline void add_cyc_emit(int32_t c_units, int32_t worst_extra_units = 0)
	{
		/* Input is in 2-unit steps (1 SA-1 ONE_CYCLE = 6 master cycles = 3 * 2). */
		int32_t c = c_units * 3;
		int32_t w = worst_extra_units * 3;
		if (c)
			e.addiu(R_S0, R_S0, c);
		cur_worst_cyc += c + w;
		if (cur_worst_cyc > max_cyc)
			max_cyc = cur_worst_cyc;
	}

	inline void set_openbus_imm(uint8_t v)
	{
		e.li16(R_AT, v);
		e.sb(R_AT, SPR_SA1_OPENBUS, R_S6);
	}

	inline void set_zn8(int reg)
	{
		e.sb(reg, (int)offsetof(SSA1, _Zero), R_S7);
		e.sb(reg, (int)offsetof(SSA1, _Negative), R_S7);
	}

	inline void set_zn16(int reg)
	{
		e.andi(R_AT, reg, 0xFFFF);
		e.sltu(R_AT, R_ZERO, R_AT);
		e.sb(R_AT, (int)offsetof(SSA1, _Zero), R_S7);
		e.srl(R_AT, reg, 8);
		e.sb(R_AT, (int)offsetof(SSA1, _Negative), R_S7);
	}

	/* Memory read/write with inline 2 KB I-RAM ($00:0000..$07FF) fast path for DP/Stack! */
	inline void emit_r8(int addr_reg, bool try_iram)
	{
		cur_worst_cyc += 12; /* worst-case BW-RAM/SA1RAM (ONE_CYCLE * 2 = 12) */
		if (cur_worst_cyc > max_cyc) max_cyc = cur_worst_cyc;
		if (try_iram)
		{
			/* If addr < 0x0800 -> hit $fp (I-RAM) directly! */
			e.sltiu(R_AT, addr_reg, 0x0800);
			uint32_t *br_slow = e.beq(R_AT, R_ZERO);
			e.addu(R_T8, R_FP, addr_reg);
			e.lbu(R_V0, 0, R_T8);
			e.addiu(R_S0, R_S0, 6); /* ONE_CYCLE = 6 */
			e.sb(R_V0, SPR_SA1_OPENBUS, R_S6);
			uint32_t *br_done = e.beq(R_ZERO, R_ZERO);
			e.nop();
			e.patch_br(br_slow);
			e.jal((const void *)ps2_sa1_r8);
			if (addr_reg != R_A0) e.move(R_A0, addr_reg); else e.nop();
			e.patch_br(br_done);
		}
		else
		{
			e.jal((const void *)ps2_sa1_r8);
			if (addr_reg != R_A0) e.move(R_A0, addr_reg); else e.nop();
		}
	}

	inline void emit_r16(int addr_reg, int wrap, bool try_iram)
	{
		cur_worst_cyc += 24; /* worst-case BW-RAM/SA1RAM 16-bit (4 * ONE_CYCLE) */
		if (cur_worst_cyc > max_cyc) max_cyc = cur_worst_cyc;
		if (try_iram)
		{
			e.sltiu(R_AT, addr_reg, 0x07FF);
			uint32_t *br_slow = e.beq(R_AT, R_ZERO);
			e.addu(R_T8, R_FP, addr_reg);
			e.lbu(R_V0, 0, R_T8);
			e.lbu(R_T9, 1, R_T8);
			e.sb(R_V0, SPR_SA1_OPENBUS, R_S6);
			e.sll(R_T9, R_T9, 8);
			e.or_(R_V0, R_V0, R_T9);
			e.addiu(R_S0, R_S0, 12); /* SA1.MemSpeedx2 = 12 */
			uint32_t *br_done = e.beq(R_ZERO, R_ZERO);
			e.nop();
			e.patch_br(br_slow);
			if (addr_reg != R_A0) e.move(R_A0, addr_reg);
			e.jal((const void *)ps2_sa1_r16);
			e.li16(R_A1, (uint32_t)wrap);
			e.patch_br(br_done);
		}
		else
		{
			if (addr_reg != R_A0) e.move(R_A0, addr_reg);
			e.jal((const void *)ps2_sa1_r16);
			e.li16(R_A1, (uint32_t)wrap);
		}
	}

	inline void emit_w8(int addr_reg, int val_reg, uint16_t next_pc, bool try_iram)
	{
		wrote_mem = true;
		if (try_iram)
		{
			e.sltiu(R_AT, addr_reg, 0x0800);
			uint32_t *br_slow = e.beq(R_AT, R_ZERO);
			e.addu(R_T8, R_FP, addr_reg);
			e.sb(val_reg, 0, R_T8);
			e.sb(val_reg, SPR_SA1_OPENBUS, R_S6);
			uint32_t *br_done = e.beq(R_ZERO, R_ZERO);
			e.nop();
			e.patch_br(br_slow);
			if (addr_reg != R_A0) e.move(R_A0, addr_reg);
			if (val_reg != R_A1) e.move(R_A1, val_reg);
			e.jal((const void *)ps2_sa1_w8);
			e.li16(R_A2, next_pc);
			e.patch_br(br_done);
		}
		else
		{
			if (addr_reg != R_A0) e.move(R_A0, addr_reg);
			if (val_reg != R_A1) e.move(R_A1, val_reg);
			e.jal((const void *)ps2_sa1_w8);
			e.li16(R_A2, next_pc);
		}
	}

	inline void emit_w16(int addr_reg, int val_reg, int wrap_ord, uint16_t next_pc, bool try_iram)
	{
		wrote_mem = true;
		if (try_iram)
		{
			e.sltiu(R_AT, addr_reg, 0x07FF);
			uint32_t *br_slow = e.beq(R_AT, R_ZERO);
			e.addu(R_T8, R_FP, addr_reg);
			e.sb(val_reg, 0, R_T8);
			e.srl(R_T9, val_reg, 8);
			e.sb(R_T9, 1, R_T8);
			e.sb((wrap_ord & 4) ? val_reg : R_T9, SPR_SA1_OPENBUS, R_S6);
			uint32_t *br_done = e.beq(R_ZERO, R_ZERO);
			e.nop();
			e.patch_br(br_slow);
			if (addr_reg != R_A0) e.move(R_A0, addr_reg);
			if (val_reg != R_A1) e.move(R_A1, val_reg);
			e.li16(R_A2, (uint32_t)wrap_ord);
			e.jal((const void *)ps2_sa1_w16);
			e.li16(R_A3, next_pc);
			e.patch_br(br_done);
		}
		else
		{
			if (addr_reg != R_A0) e.move(R_A0, addr_reg);
			if (val_reg != R_A1) e.move(R_A1, val_reg);
			e.li16(R_A2, (uint32_t)wrap_ord);
			e.jal((const void *)ps2_sa1_w16);
			e.li16(R_A3, next_pc);
		}
	}

	inline void emit_push8(int val_reg, uint16_t next_pc)
	{
		emit_w8(R_S5, val_reg, next_pc, true);
		e.addiu(R_S5, R_S5, -1);
		e.andi(R_S5, R_S5, 0xFFFF);
	}

	inline void emit_push16(int val_reg, uint16_t next_pc)
	{
		/* PushW: S9xSetWord(val, S-1, WRAP_BANK, WRITE_10); S -= 2; */
		e.addiu(R_T0, R_S5, -1);
		e.andi(R_T0, R_T0, 0xFFFF);
		emit_w16(R_T0, val_reg, 1 | 4, next_pc, true);
		e.addiu(R_S5, R_S5, -2);
		e.andi(R_S5, R_S5, 0xFFFF);
	}

	inline void emit_pull8()
	{
		e.addiu(R_S5, R_S5, 1);
		e.andi(R_S5, R_S5, 0xFFFF);
		emit_r8(R_S5, true);
	}

	inline void emit_pull16()
	{
		/* PullW: val = S9xGetWord(S+1, WRAP_BANK); S += 2; */
		e.addiu(R_T0, R_S5, 1);
		e.andi(R_T0, R_T0, 0xFFFF);
		emit_r16(R_T0, 1, true);
		e.addiu(R_S5, R_S5, 2);
		e.andi(R_S5, R_S5, 0xFFFF);
	}

	/* Addressing modes: compute 24-bit address into R_T0, return wrap mode and try_iram hint. */
	enum AddrMode { AM_DP, AM_DPX, AM_DPY, AM_ABS, AM_ABSX, AM_ABSY, AM_LONG, AM_LONGX, AM_IND, AM_INDY, AM_INDL, AM_INDLY, AM_SR };

	void emit_addr(AddrMode am, bool is_write_or_mod, int &out_wrap, bool &out_iram, uint16_t &next_pc)
	{
		out_wrap = 0; /* WRAP_NONE */
		out_iram = false;
		switch (am)
		{
		case AM_DP:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(2 + (dl_nz ? 2 : 0));
			e.lhu(R_T0, SPR_SA1_D, R_S6);
			if (imm) e.addiu(R_T0, R_T0, imm);
			e.andi(R_T0, R_T0, 0xFFFF);
			out_wrap = 1; /* WRAP_BANK */
			out_iram = true;
			break;
		}
		case AM_DPX:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(4 + (dl_nz ? 2 : 0));
			e.lhu(R_T0, SPR_SA1_D, R_S6);
			if (imm) e.addiu(R_T0, R_T0, imm);
			e.addu(R_T0, R_T0, R_S3);
			e.andi(R_T0, R_T0, 0xFFFF);
			out_wrap = 1;
			out_iram = true;
			break;
		}
		case AM_DPY:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(4 + (dl_nz ? 2 : 0));
			e.lhu(R_T0, SPR_SA1_D, R_S6);
			if (imm) e.addiu(R_T0, R_T0, imm);
			e.addu(R_T0, R_T0, R_S4);
			e.andi(R_T0, R_T0, 0xFFFF);
			out_wrap = 1;
			out_iram = true;
			break;
		}
		case AM_ABS:
		{
			uint16_t imm = u16((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 3u);
			add_cyc_emit(4);
			e.lw(R_T0, (int)offsetof(SSA1, ShiftedDB), R_S7);
			if (imm) e.ori(R_T0, R_T0, imm);
			break;
		}
		case AM_ABSX:
		case AM_ABSY:
		{
			uint16_t imm = u16((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 3u);
			int idx = (am == AM_ABSX) ? R_S3 : R_S4;
			if (is_write_or_mod || !x8)
				add_cyc_emit(6);
			else
			{
				add_cyc_emit(4, 2);
				e.addiu(R_T1, idx, (int)(imm & 0xFFu));
				e.andi(R_T1, R_T1, 0x100);
				e.srl(R_T1, R_T1, 7); /* 0 or 2 */
				e.addu(R_S0, R_S0, R_T1);
				e.sll(R_T1, R_T1, 1); /* 0 or 4 */
				e.addu(R_S0, R_S0, R_T1); /* total: 0 or 6 (ONE_CYCLE) */
			}
			e.lw(R_T0, (int)offsetof(SSA1, ShiftedDB), R_S7);
			if (imm) e.ori(R_T0, R_T0, imm);
			e.addu(R_T0, R_T0, idx);
			break;
		}
		case AM_LONG:
		{
			uint32_t imm = u24((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 4u);
			add_cyc_emit(6);
			e.li24(R_T0, imm);
			break;
		}
		case AM_LONGX:
		{
			uint32_t imm = u24((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 4u);
			add_cyc_emit(6);
			e.li24(R_T0, imm);
			e.addu(R_T0, R_T0, R_S3);
			break;
		}
		case AM_IND:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(2 + (dl_nz ? 2 : 0));
			e.lhu(R_T0, SPR_SA1_D, R_S6);
			if (imm) e.addiu(R_T0, R_T0, imm);
			e.andi(R_T0, R_T0, 0xFFFF);
			emit_r16(R_T0, 0, true);
			e.lw(R_T0, (int)offsetof(SSA1, ShiftedDB), R_S7);
			e.or_(R_T0, R_T0, R_V0);
			break;
		}
		case AM_INDY:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(2 + (dl_nz ? 2 : 0));
			e.lhu(R_T0, SPR_SA1_D, R_S6);
			if (imm) e.addiu(R_T0, R_T0, imm);
			e.andi(R_T0, R_T0, 0xFFFF);
			emit_r16(R_T0, 0, true);
			if (is_write_or_mod || !x8)
				add_cyc_emit(2);
			else
			{
				cur_worst_cyc += 6;
				if (cur_worst_cyc > max_cyc) max_cyc = cur_worst_cyc;
				e.andi(R_T1, R_V0, 0xFF);
				e.addu(R_T1, R_T1, R_S4);
				e.andi(R_T1, R_T1, 0x100);
				e.srl(R_T1, R_T1, 7); /* 0 or 2 */
				e.addu(R_S0, R_S0, R_T1);
				e.sll(R_T1, R_T1, 1); /* 0 or 4 */
				e.addu(R_S0, R_S0, R_T1); /* total: 0 or 6 (ONE_CYCLE) */
			}
			e.lw(R_T0, (int)offsetof(SSA1, ShiftedDB), R_S7);
			e.or_(R_T0, R_T0, R_V0);
			e.addu(R_T0, R_T0, R_S4);
			break;
		}
		case AM_INDL:
		case AM_INDLY:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(2 + (dl_nz ? 2 : 0));
			e.lhu(R_T0, SPR_SA1_D, R_S6);
			if (imm) e.addiu(R_T0, R_T0, imm);
			e.andi(R_T0, R_T0, 0xFFFF);
			e.sw(R_T0, 28, R_SP);
			emit_r16(R_T0, 0, true);
			e.sw(R_V0, 32, R_SP);
			e.lw(R_T0, 28, R_SP);
			e.addiu(R_T0, R_T0, 2);
			e.andi(R_T0, R_T0, 0xFFFF);
			emit_r8(R_T0, true);
			e.lw(R_T1, 32, R_SP);
			e.sll(R_V0, R_V0, 16);
			e.or_(R_T0, R_T1, R_V0);
			if (am == AM_INDLY)
				e.addu(R_T0, R_T0, R_S4);
			break;
		}
		case AM_SR:
		{
			uint8_t imm = u8((uint16_t)(pc + 1u));
			next_pc = (uint16_t)(pc + 2u);
			add_cyc_emit(4);
			e.addiu(R_T0, R_S5, imm);
			e.andi(R_T0, R_T0, 0xFFFF);
			out_iram = true;
			break;
		}
		}
	}

	/* ALU ops on A (val in R_V0, 8-bit or 16-bit per m8) */
	enum AluOp { ALU_ORA, ALU_AND, ALU_EOR, ALU_ADC, ALU_LDA, ALU_CMP, ALU_SBC, ALU_BIT };

	void emit_alu_a(AluOp aop)
	{
		if (m8)
		{
			switch (aop)
			{
			case ALU_LDA:
				e.andi(R_S2, R_S2, 0xFF00);
				e.or_(R_S2, R_S2, R_V0);
				set_zn8(R_V0);
				break;
			case ALU_ORA:
				e.or_(R_S2, R_S2, R_V0);
				set_zn8(R_S2);
				break;
			case ALU_AND:
				e.ori(R_T1, R_V0, 0xFF00);
				e.and_(R_S2, R_S2, R_T1);
				set_zn8(R_S2);
				break;
			case ALU_EOR:
				e.xor_(R_S2, R_S2, R_V0);
				set_zn8(R_S2);
				break;
			case ALU_CMP:
				e.andi(R_T1, R_S2, 0xFF);
				e.subu(R_T2, R_T1, R_V0);
				e.srl(R_T3, R_T2, 31);
				e.xori(R_T3, R_T3, 1);
				e.sb(R_T3, (int)offsetof(SSA1, _Carry), R_S7);
				set_zn8(R_T2);
				break;
			case ALU_BIT:
				e.and_(R_T1, R_S2, R_V0);
				e.sb(R_T1, (int)offsetof(SSA1, _Zero), R_S7);
				e.sb(R_V0, (int)offsetof(SSA1, _Negative), R_S7);
				e.andi(R_T2, R_V0, 0x40);
				e.sb(R_T2, (int)offsetof(SSA1, _Overflow), R_S7);
				break;
			case ALU_ADC:
				e.andi(R_T1, R_S2, 0xFF);
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.addu(R_T3, R_T1, R_V0);
				e.addu(R_T3, R_T3, R_T2);
				e.srl(R_T4, R_T3, 8);
				e.sb(R_T4, (int)offsetof(SSA1, _Carry), R_S7);
				e.xor_(R_T4, R_T1, R_V0);
				e.nor(R_T4, R_T4, R_ZERO);
				e.xor_(R_T5, R_T1, R_T3);
				e.and_(R_T4, R_T4, R_T5);
				e.andi(R_T4, R_T4, 0x80);
				e.sb(R_T4, (int)offsetof(SSA1, _Overflow), R_S7);
				e.andi(R_T3, R_T3, 0xFF);
				e.andi(R_S2, R_S2, 0xFF00);
				e.or_(R_S2, R_S2, R_T3);
				set_zn8(R_T3);
				break;
			case ALU_SBC:
				e.andi(R_T1, R_S2, 0xFF);
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.xori(R_T2, R_T2, 1);
				e.subu(R_T3, R_T1, R_V0);
				e.subu(R_T3, R_T3, R_T2);
				e.srl(R_T4, R_T3, 31);
				e.xori(R_T4, R_T4, 1);
				e.sb(R_T4, (int)offsetof(SSA1, _Carry), R_S7);
				e.xor_(R_T4, R_T1, R_V0);
				e.xor_(R_T5, R_T1, R_T3);
				e.and_(R_T4, R_T4, R_T5);
				e.andi(R_T4, R_T4, 0x80);
				e.sb(R_T4, (int)offsetof(SSA1, _Overflow), R_S7);
				e.andi(R_T3, R_T3, 0xFF);
				e.andi(R_S2, R_S2, 0xFF00);
				e.or_(R_S2, R_S2, R_T3);
				set_zn8(R_T3);
				break;
			}
		}
		else
		{
			switch (aop)
			{
			case ALU_LDA:
				e.move(R_S2, R_V0);
				set_zn16(R_S2);
				break;
			case ALU_ORA:
				e.or_(R_S2, R_S2, R_V0);
				set_zn16(R_S2);
				break;
			case ALU_AND:
				e.and_(R_S2, R_S2, R_V0);
				set_zn16(R_S2);
				break;
			case ALU_EOR:
				e.xor_(R_S2, R_S2, R_V0);
				set_zn16(R_S2);
				break;
			case ALU_CMP:
				e.subu(R_T2, R_S2, R_V0);
				e.srl(R_T3, R_T2, 31);
				e.xori(R_T3, R_T3, 1);
				e.sb(R_T3, (int)offsetof(SSA1, _Carry), R_S7);
				set_zn16(R_T2);
				break;
			case ALU_BIT:
				e.and_(R_T1, R_S2, R_V0);
				e.sltu(R_T1, R_ZERO, R_T1);
				e.sb(R_T1, (int)offsetof(SSA1, _Zero), R_S7);
				e.srl(R_T2, R_V0, 8);
				e.sb(R_T2, (int)offsetof(SSA1, _Negative), R_S7);
				e.andi(R_T2, R_T2, 0x40);
				e.sb(R_T2, (int)offsetof(SSA1, _Overflow), R_S7);
				break;
			case ALU_ADC:
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.addu(R_T3, R_S2, R_V0);
				e.addu(R_T3, R_T3, R_T2);
				e.srl(R_T4, R_T3, 16);
				e.sb(R_T4, (int)offsetof(SSA1, _Carry), R_S7);
				e.xor_(R_T4, R_S2, R_V0);
				e.nor(R_T4, R_T4, R_ZERO);
				e.xor_(R_T5, R_S2, R_T3);
				e.and_(R_T4, R_T4, R_T5);
				e.srl(R_T4, R_T4, 8);
				e.andi(R_T4, R_T4, 0x80);
				e.sb(R_T4, (int)offsetof(SSA1, _Overflow), R_S7);
				e.andi(R_S2, R_T3, 0xFFFF);
				set_zn16(R_S2);
				break;
			case ALU_SBC:
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.xori(R_T2, R_T2, 1);
				e.subu(R_T3, R_S2, R_V0);
				e.subu(R_T3, R_T3, R_T2);
				e.srl(R_T4, R_T3, 31);
				e.xori(R_T4, R_T4, 1);
				e.sb(R_T4, (int)offsetof(SSA1, _Carry), R_S7);
				e.xor_(R_T4, R_S2, R_V0);
				e.xor_(R_T5, R_S2, R_T3);
				e.and_(R_T4, R_T4, R_T5);
				e.srl(R_T4, R_T4, 8);
				e.andi(R_T4, R_T4, 0x80);
				e.sb(R_T4, (int)offsetof(SSA1, _Overflow), R_S7);
				e.andi(R_S2, R_T3, 0xFFFF);
				set_zn16(R_S2);
				break;
			}
		}
	}

	enum RmwOp { RMW_ASL, RMW_ROL, RMW_LSR, RMW_ROR, RMW_DEC, RMW_INC };

	void emit_rmw_val(RmwOp rop, int reg)
	{
		if (m8)
		{
			switch (rop)
			{
			case RMW_ASL:
				e.srl(R_T1, reg, 7);
				e.andi(R_T1, R_T1, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.sll(reg, reg, 1);
				e.andi(reg, reg, 0xFF);
				set_zn8(reg);
				break;
			case RMW_LSR:
				e.andi(R_T1, reg, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.andi(reg, reg, 0xFF);
				e.srl(reg, reg, 1);
				set_zn8(reg);
				break;
			case RMW_ROL:
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.srl(R_T1, reg, 7);
				e.andi(R_T1, R_T1, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.sll(reg, reg, 1);
				e.or_(reg, reg, R_T2);
				e.andi(reg, reg, 0xFF);
				set_zn8(reg);
				break;
			case RMW_ROR:
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.andi(R_T1, reg, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.andi(reg, reg, 0xFF);
				e.srl(reg, reg, 1);
				e.sll(R_T2, R_T2, 7);
				e.or_(reg, reg, R_T2);
				set_zn8(reg);
				break;
			case RMW_INC:
				e.addiu(reg, reg, 1);
				e.andi(reg, reg, 0xFF);
				set_zn8(reg);
				break;
			case RMW_DEC:
				e.addiu(reg, reg, -1);
				e.andi(reg, reg, 0xFF);
				set_zn8(reg);
				break;
			}
		}
		else
		{
			switch (rop)
			{
			case RMW_ASL:
				e.srl(R_T1, reg, 15);
				e.andi(R_T1, R_T1, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.sll(reg, reg, 1);
				e.andi(reg, reg, 0xFFFF);
				set_zn16(reg);
				break;
			case RMW_LSR:
				e.andi(R_T1, reg, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.andi(reg, reg, 0xFFFF);
				e.srl(reg, reg, 1);
				set_zn16(reg);
				break;
			case RMW_ROL:
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.srl(R_T1, reg, 15);
				e.andi(R_T1, R_T1, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.sll(reg, reg, 1);
				e.or_(reg, reg, R_T2);
				e.andi(reg, reg, 0xFFFF);
				set_zn16(reg);
				break;
			case RMW_ROR:
				e.lbu(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
				e.andi(R_T1, reg, 1);
				e.sb(R_T1, (int)offsetof(SSA1, _Carry), R_S7);
				e.andi(reg, reg, 0xFFFF);
				e.srl(reg, reg, 1);
				e.sll(R_T2, R_T2, 15);
				e.or_(reg, reg, R_T2);
				set_zn16(reg);
				break;
			case RMW_INC:
				e.addiu(reg, reg, 1);
				e.andi(reg, reg, 0xFFFF);
				set_zn16(reg);
				break;
			case RMW_DEC:
				e.addiu(reg, reg, -1);
				e.andi(reg, reg, 0xFFFF);
				set_zn16(reg);
				break;
			}
		}
	}

	inline void emit_direct_link(uint16_t target_pc)
	{
		e.jal((const void *)ps2_sa1_jit_link_tramp);
		e.li16(R_A0, target_pc);
	}
};

static const Sa1JitEntry *sa1_compile_block(uint32_t tag, uint32_t tag_hi, uint16_t start_pc)
{
	uint32_t pb = (tag_hi >> 16) & 0xFFu;
	if (!sa1_block_is_rom(pb, start_pc))
		return sa1_insert(tag, SA1_REJECT, 0);

	if (sa1_used + 1024u >= SA1_CODE_WORDS)
		ps2_sa1_jit_reset();

	Sa1Ctx c;
	memset(&c, 0, sizeof(c));
	c.e.base = sa1_code + sa1_used;
	c.e.p = c.e.base;
	c.e.limit = sa1_code + SA1_CODE_WORDS - 64u;
	c.pb = pb;
	c.block_id = ((pb << 16) | start_pc) >> MEMMAP_SHIFT;
	c.pcbase = SA1.Map[c.block_id];
	c.m8 = ((tag_hi >> 24) & 1u) != 0;
	c.x8 = ((tag_hi >> 25) & 1u) != 0;
	c.dl_nz = ((tag_hi >> 26) & 1u) != 0;
	c.dec = ((tag_hi >> 27) & 1u) != 0;
	c.d_zero = ((tag_hi >> 28) & 1u) != 0;
	c.db_zero = ((tag_hi >> 29) & 1u) != 0;
	c.start_pc = start_pc;
	c.pc = start_pc;

	/* Reserve 4-word entry budget check prologue (patched at end with final max_cyc) */
	for (int i = 0; i < 4; i++)
		c.e.nop();
	c.body_top = c.e.p;

	int insns = 0;
	bool ended = false;
	bool stop_after = false;

	while (!c.e.overflow && insns < SA1_MAX_INSNS && c.num_stubs < 14)
	{
		/* Keep per-block worst-case cycle budget modest so scanline slices
		 * don't dump 200+ cycles into the C++ interpreter tail on every H-event. */
		if (insns >= 6 && c.cur_worst_cyc >= 144)
			break;

		/* Stop before crossing 4 KB MEMMAP block boundary (stay >= 4 bytes from end) */
		if ((c.pc & MEMMAP_MASK) >= MEMMAP_BLOCK_SIZE - 4u)
			break;

		uint8_t op = c.u8(c.pc);

		/* Decode & emit SA-1 65c816 native-mode opcode */
		/* 1. ALU-A family: ORA/AND/EOR/ADC/STA/LDA/CMP/SBC */
		int alu_idx = -1;
		Sa1Ctx::AddrMode am = Sa1Ctx::AM_DP;
		bool is_imm = false;
		bool is_sta = false;
		switch (op & 0x1Fu)
		{
		case 0x05: am = Sa1Ctx::AM_DP;    alu_idx = op >> 5; break;
		case 0x15: am = Sa1Ctx::AM_DPX;   alu_idx = op >> 5; break;
		case 0x0D: am = Sa1Ctx::AM_ABS;   alu_idx = op >> 5; break;
		case 0x1D: am = Sa1Ctx::AM_ABSX;  alu_idx = op >> 5; break;
		case 0x19: am = Sa1Ctx::AM_ABSY;  alu_idx = op >> 5; break;
		case 0x0F: am = Sa1Ctx::AM_LONG;  alu_idx = op >> 5; break;
		case 0x1F: am = Sa1Ctx::AM_LONGX; alu_idx = op >> 5; break;
		case 0x12: am = Sa1Ctx::AM_IND;   alu_idx = op >> 5; break;
		case 0x11: am = Sa1Ctx::AM_INDY;  alu_idx = op >> 5; break;
		case 0x07: am = Sa1Ctx::AM_INDL;  alu_idx = op >> 5; break;
		case 0x17: am = Sa1Ctx::AM_INDLY; alu_idx = op >> 5; break;
		case 0x03: am = Sa1Ctx::AM_SR;    alu_idx = op >> 5; break;
		case 0x09: is_imm = true;         alu_idx = op >> 5; break;
		default: break;
		}
		if (alu_idx >= 0)
		{
			if (alu_idx == 4)
			{
				if (is_imm)
				{
					/* 0x89: BIT #imm (only sets Zero!) */
					c.add_cyc_emit(2);
					if (c.m8)
					{
						uint8_t imm = c.u8((uint16_t)(c.pc + 1u));
						c.add_cyc_emit(2);
						c.set_openbus_imm(imm);
						c.e.andi(R_T0, R_S2, imm);
						c.e.sb(R_T0, (int)offsetof(SSA1, _Zero), R_S7);
						c.pc = (uint16_t)(c.pc + 2u);
					}
					else
					{
						uint16_t imm = c.u16((uint16_t)(c.pc + 1u));
						c.add_cyc_emit(4);
						c.set_openbus_imm((uint8_t)(imm >> 8));
						c.e.andi(R_T0, R_S2, imm);
						c.e.sltu(R_T0, R_ZERO, R_T0);
						c.e.sb(R_T0, (int)offsetof(SSA1, _Zero), R_S7);
						c.pc = (uint16_t)(c.pc + 3u);
					}
					insns++;
					continue;
				}
				is_sta = true;
			}
			/* Decimal ADC/SBC: let interpreter handle */
			if (c.dec && (alu_idx == 3 || alu_idx == 7))
				break;

			static const Sa1Ctx::AluOp alu_map[8] = {
				Sa1Ctx::ALU_ORA, Sa1Ctx::ALU_AND, Sa1Ctx::ALU_EOR, Sa1Ctx::ALU_ADC,
				Sa1Ctx::ALU_LDA, Sa1Ctx::ALU_LDA, Sa1Ctx::ALU_CMP, Sa1Ctx::ALU_SBC
			};

			c.add_cyc_emit(2); /* opcode fetch */
			if (is_imm)
			{
				if (c.m8)
				{
					uint8_t imm = c.u8((uint16_t)(c.pc + 1u));
					c.add_cyc_emit(2);
					c.set_openbus_imm(imm);
					c.e.li16(R_V0, imm);
					c.emit_alu_a(alu_map[alu_idx]);
					c.pc = (uint16_t)(c.pc + 2u);
				}
				else
				{
					uint16_t imm = c.u16((uint16_t)(c.pc + 1u));
					c.add_cyc_emit(4);
					c.set_openbus_imm((uint8_t)(imm >> 8));
					c.e.li16(R_V0, imm);
					c.emit_alu_a(alu_map[alu_idx]);
					c.pc = (uint16_t)(c.pc + 3u);
				}
			}
			else if (is_sta)
			{
				if (am == Sa1Ctx::AM_DP && c.d_zero)
				{
					uint8_t imm = c.u8((uint16_t)(c.pc + 1u));
					c.wrote_mem = true;
					c.add_cyc_emit(2);
					c.e.sb(R_S2, imm, R_FP);
					if (c.m8)
						c.e.sb(R_S2, SPR_SA1_OPENBUS, R_S6);
					else
					{
						c.e.srl(R_T9, R_S2, 8);
						c.e.sb(R_T9, (int)imm + 1, R_FP);
						c.e.sb(R_T9, SPR_SA1_OPENBUS, R_S6);
					}
					c.pc = (uint16_t)(c.pc + 2u);
				}
				else if (am == Sa1Ctx::AM_ABS && !c.m8 && c.db_zero &&
				         (c.u16((uint16_t)(c.pc + 1u)) == 0x2251u || c.u16((uint16_t)(c.pc + 1u)) == 0x2253u) &&
				         SA1.WriteMap[0x2] == (uint8 *)CMemory::MAP_PPU)
				{
					/* Inline 16-bit STA $2251 (MA) / $2253 (MB -> HW signed 16x16 mul) */
					uint16_t imm = c.u16((uint16_t)(c.pc + 1u));
					uint16_t npc = (uint16_t)(c.pc + 3u);
					c.wrote_mem = true;
					c.add_cyc_emit(4);
					c.e.ori(R_T8, R_ZERO, (int)offsetof(SSA1, BWRAM));
					c.e.addu(R_T8, R_S7, R_T8);
					if (imm == 0x2251u)
					{
						c.e.srl(R_T9, R_S2, 8);
						c.e.sb(R_T9, SPR_SA1_OPENBUS, R_S6);
						c.e.sb(R_S2, -0x0DAF, R_FP);
						c.e.sb(R_T9, -0x0DAE, R_FP);
						c.e.sh(R_S2, (int)(offsetof(SSA1, op1) - offsetof(SSA1, BWRAM)), R_T8);
					}
					else
					{
						c.e.lw(R_T9, (int)(offsetof(SSA1, arithmetic_op) - offsetof(SSA1, BWRAM)), R_T8);
						uint32_t *br_slow = c.e.bne(R_T9, R_ZERO);
						c.e.srl(R_T9, R_S2, 8);
						c.e.sb(R_T9, SPR_SA1_OPENBUS, R_S6);
						c.e.sb(R_S2, -0x0DAD, R_FP);
						c.e.sb(R_T9, -0x0DAC, R_FP);
						c.e.lh(R_T0, (int)(offsetof(SSA1, op1) - offsetof(SSA1, BWRAM)), R_T8);
						c.e.sll(R_T1, R_S2, 16);
						c.e.sra(R_T1, R_T1, 16);
						c.e.mult(R_T0, R_T1);
						c.e.mflo(R_T0);
						c.e.sra(R_T1, R_T0, 31);
						c.e.sw(R_T0, (int)(offsetof(SSA1, sum) - offsetof(SSA1, BWRAM)), R_T8);
						c.e.sw(R_T1, (int)(offsetof(SSA1, sum) - offsetof(SSA1, BWRAM) + 4), R_T8);
						c.e.sh(R_ZERO, (int)(offsetof(SSA1, op2) - offsetof(SSA1, BWRAM)), R_T8);
						uint32_t *br_done = c.e.beq(R_ZERO, R_ZERO);
						c.e.nop();
						c.e.patch_br(br_slow);
						c.e.li16(R_A0, 0x2253u);
						c.e.move(R_A1, R_S2);
						c.e.li16(R_A2, 0);
						c.e.jal((const void *)ps2_sa1_w16);
						c.e.li16(R_A3, npc);
						c.e.patch_br(br_done);
					}
					c.pc = npc;
				}
				else if ((am == Sa1Ctx::AM_LONG || am == Sa1Ctx::AM_LONGX) && c.m8 &&
				         ((c.u24((uint16_t)(c.pc + 1u)) >> 16) >= 0x60u) &&
				         ((c.u24((uint16_t)(c.pc + 1u)) >> 16) <= (am == Sa1Ctx::AM_LONG ? 0x6Fu : 0x6Eu)) &&
				         SA1.WriteMap[c.u24((uint16_t)(c.pc + 1u)) >> 12] == (uint8 *)CMemory::MAP_BWRAM_BITMAP)
				{
					/* Inline 8-bit 4bpp MAP_BWRAM_BITMAP ($60..$6E) write into Memory.SRAM */
					uint32_t imm = c.u24((uint16_t)(c.pc + 1u));
					uint16_t npc = (uint16_t)(c.pc + 4u);
					c.wrote_mem = true;
					c.add_cyc_emit(6);
					c.e.li24(R_T0, imm);
					if (am == Sa1Ctx::AM_LONGX)
						c.e.addu(R_T0, R_T0, R_S3);
					c.e.ori(R_T8, R_ZERO, (int)offsetof(SSA1, BWRAM));
					c.e.addu(R_T8, R_S7, R_T8);
					c.e.lbu(R_T9, (int)(offsetof(SSA1, VirtualBitmapFormat) - offsetof(SSA1, BWRAM)), R_T8);
					c.e.li16(R_AT, 2);
					uint32_t *br_slow = c.e.beq(R_T9, R_AT);
					c.e.sb(R_S2, SPR_SA1_OPENBUS, R_S6);
					c.e.srl(R_T1, R_T0, 1);
					c.e.lui(R_T2, 0x0003);
					c.e.ori(R_T2, R_T2, 0xFFFF);
					c.e.and_(R_T1, R_T1, R_T2);
					c.e.lw(R_T8, 24, R_SP);
					c.e.addu(R_T1, R_T8, R_T1);
					c.e.andi(R_T2, R_T0, 1);
					c.e.sll(R_T2, R_T2, 2);
					c.e.li16(R_T8, 15);
					c.e.sllv(R_T8, R_T8, R_T2);
					c.e.nor(R_T8, R_T8, R_ZERO);
					c.e.andi(R_T9, R_S2, 15);
					c.e.sllv(R_T9, R_T9, R_T2);
					c.e.lbu(R_T0, 0, R_T1);
					c.e.and_(R_T0, R_T0, R_T8);
					c.e.or_(R_T0, R_T0, R_T9);
					c.e.sb(R_T0, 0, R_T1);
					uint32_t *br_done = c.e.beq(R_ZERO, R_ZERO);
					c.e.nop();
					c.e.patch_br(br_slow);
					c.e.move(R_A0, R_T0);
					c.e.move(R_A1, R_S2);
					c.e.jal((const void *)ps2_sa1_w8);
					c.e.li16(R_A2, npc);
					c.e.patch_br(br_done);
					c.pc = npc;
				}
				else if ((am == Sa1Ctx::AM_LONG || am == Sa1Ctx::AM_LONGX) &&
				         ((c.u24((uint16_t)(c.pc + 1u)) >> 16) >= 0x40u) &&
				         ((c.u24((uint16_t)(c.pc + 1u)) >> 16) <= (am == Sa1Ctx::AM_LONG ? 0x4Fu : 0x4Eu)) &&
				         SA1.WriteMap[c.u24((uint16_t)(c.pc + 1u)) >> 12] == (uint8 *)CMemory::MAP_SA1RAM)
				{
					/* Inline direct SA1RAM ($40..$4E) write into Memory.SRAM (24($sp)) */
					uint32_t imm = c.u24((uint16_t)(c.pc + 1u));
					c.wrote_mem = true;
					c.add_cyc_emit(6);
					c.e.li24(R_T0, imm & 0x3FFFFu);
					if (am == Sa1Ctx::AM_LONGX)
						c.e.addu(R_T0, R_T0, R_S3);
					c.e.lui(R_T2, 0x0003);
					c.e.ori(R_T2, R_T2, 0xFFFF);
					c.e.and_(R_T0, R_T0, R_T2);
					c.e.lw(R_T8, 24, R_SP);
					c.e.addu(R_T1, R_T8, R_T0);
					c.e.sb(R_S2, 0, R_T1);
					if (c.m8)
						c.e.sb(R_S2, SPR_SA1_OPENBUS, R_S6);
					else
					{
						c.e.addiu(R_T0, R_T0, 1);
						c.e.and_(R_T0, R_T0, R_T2);
						c.e.addu(R_T1, R_T8, R_T0);
						c.e.srl(R_T9, R_S2, 8);
						c.e.sb(R_T9, 0, R_T1);
						c.e.sb(R_T9, SPR_SA1_OPENBUS, R_S6);
					}
					c.pc = (uint16_t)(c.pc + 4u);
				}
				else
				{
					int wrap; bool iram; uint16_t npc;
					c.emit_addr(am, true, wrap, iram, npc);
					if (c.m8)
						c.emit_w8(R_T0, R_S2, npc, iram);
					else
						c.emit_w16(R_T0, R_S2, wrap, npc, iram);
					c.pc = npc;
				}
			}
			else
			{
				if (am == Sa1Ctx::AM_DP && c.d_zero)
				{
					uint8_t imm = c.u8((uint16_t)(c.pc + 1u));
					c.add_cyc_emit(2);
					if (c.m8)
					{
						c.add_cyc_emit(2);
						c.e.lbu(R_V0, imm, R_FP);
						c.e.sb(R_V0, SPR_SA1_OPENBUS, R_S6);
					}
					else
					{
						c.add_cyc_emit(4);
						c.e.lbu(R_V0, imm, R_FP);
						c.e.lbu(R_T9, (int)imm + 1, R_FP);
						c.e.sb(R_T9, SPR_SA1_OPENBUS, R_S6);
						c.e.sll(R_T9, R_T9, 8);
						c.e.or_(R_V0, R_V0, R_T9);
					}
					c.emit_alu_a(alu_map[alu_idx]);
					c.pc = (uint16_t)(c.pc + 2u);
				}
				else if (am == Sa1Ctx::AM_ABS && !c.m8 && c.db_zero &&
				         c.u16((uint16_t)(c.pc + 1u)) == 0x2306u &&
				         SA1.Map[0x2] == (uint8 *)CMemory::MAP_PPU)
				{
					/* Inline 16-bit read $2306/$2307 (SA1.sum low 16 bits) */
					c.add_cyc_emit(8); /* AM_ABS(12) + MAP_PPU 16-bit read(12) */
					c.e.ori(R_T8, R_ZERO, (int)offsetof(SSA1, BWRAM));
					c.e.addu(R_T8, R_S7, R_T8);
					c.e.lhu(R_V0, (int)(offsetof(SSA1, sum) - offsetof(SSA1, BWRAM)), R_T8);
					c.e.srl(R_AT, R_V0, 8);
					c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6);
					c.emit_alu_a(alu_map[alu_idx]);
					c.pc = (uint16_t)(c.pc + 3u);
				}
				else if (am == Sa1Ctx::AM_ABS && c.m8 && c.db_zero &&
				         c.u16((uint16_t)(c.pc + 1u)) == 0x230Cu &&
				         SA1.Map[0x2] == (uint8 *)CMemory::MAP_PPU)
				{
					/* Inline 8-bit read $230C (VLD low byte) */
					c.add_cyc_emit(6); /* AM_ABS(12) + MAP_PPU 8-bit read(6) */
					c.e.lbu(R_V0, -0x0CF4, R_FP);
					c.e.sb(R_V0, SPR_SA1_OPENBUS, R_S6);
					c.emit_alu_a(alu_map[alu_idx]);
					c.pc = (uint16_t)(c.pc + 3u);
				}
				else
				{
					int wrap; bool iram; uint16_t npc;
					c.emit_addr(am, false, wrap, iram, npc);
					if (c.m8)
						c.emit_r8(R_T0, iram);
					else
					{
						c.emit_r16(R_T0, wrap, iram);
						c.e.srl(R_AT, R_V0, 8);
						c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6);
					}
					c.emit_alu_a(alu_map[alu_idx]);
					c.pc = npc;
				}
			}
			insns++;
			continue;
		}

		/* 2. All other hot opcodes */
		bool handled = true;
		switch (op)
		{
		case 0xEA: /* NOP */
			c.add_cyc_emit(4);
			c.pc++;
			break;

		/* Flags */
		case 0x18: /* CLC */
			c.add_cyc_emit(4);
			c.e.sb(R_ZERO, (int)offsetof(SSA1, _Carry), R_S7);
			c.pc++;
			break;
		case 0x38: /* SEC */
			c.add_cyc_emit(4);
			c.e.li16(R_AT, 1);
			c.e.sb(R_AT, (int)offsetof(SSA1, _Carry), R_S7);
			c.pc++;
			break;
		case 0xB8: /* CLV */
			c.add_cyc_emit(4);
			c.e.sb(R_ZERO, (int)offsetof(SSA1, _Overflow), R_S7);
			c.pc++;
			break;
		case 0x58: /* CLI */
			c.add_cyc_emit(4);
			c.e.lbu(R_T0, SPR_SA1_P, R_S6);
			c.e.andi(R_T0, R_T0, ~IRQ & 0xFF);
			c.e.sb(R_T0, SPR_SA1_P, R_S6);
			c.pc++;
			break;
		case 0x78: /* SEI */
			c.add_cyc_emit(4);
			c.e.lbu(R_T0, SPR_SA1_P, R_S6);
			c.e.ori(R_T0, R_T0, IRQ);
			c.e.sb(R_T0, SPR_SA1_P, R_S6);
			c.pc++;
			break;
		case 0xD8: /* CLD */
			c.add_cyc_emit(4);
			c.e.lbu(R_T0, SPR_SA1_P, R_S6);
			c.e.andi(R_T0, R_T0, ~Decimal & 0xFF);
			c.e.sb(R_T0, SPR_SA1_P, R_S6);
			c.pc++;
			if (c.dec) { c.e.j((const void *)ps2_sa1_jit_exit_pc); c.e.li16(R_A0, c.pc); ended = true; }
			break;
		case 0xF8: /* SED */
			c.add_cyc_emit(4);
			c.e.lbu(R_T0, SPR_SA1_P, R_S6);
			c.e.ori(R_T0, R_T0, Decimal);
			c.e.sb(R_T0, SPR_SA1_P, R_S6);
			c.pc++;
			if (!c.dec) { c.e.j((const void *)ps2_sa1_jit_exit_pc); c.e.li16(R_A0, c.pc); ended = true; }
			break;

		/* REP / SEP */
		case 0xC2:
		case 0xE2:
		{
			uint8_t imm = c.u8((uint16_t)(c.pc + 1u));
			c.add_cyc_emit(6);
			c.set_openbus_imm(imm);
			/* Update unpacked flags if C/Z/V/N touched, plus P.L */
			if (op == 0xC2) /* REP */
			{
				c.e.lbu(R_T0, SPR_SA1_P, R_S6);
				c.e.andi(R_T0, R_T0, (~imm) & 0xFF);
				c.e.sb(R_T0, SPR_SA1_P, R_S6);
				if (imm & Carry)    c.e.sb(R_ZERO, (int)offsetof(SSA1, _Carry), R_S7);
				if (imm & Zero)     { c.e.li16(R_AT, 1); c.e.sb(R_AT, (int)offsetof(SSA1, _Zero), R_S7); }
				if (imm & Overflow) c.e.sb(R_ZERO, (int)offsetof(SSA1, _Overflow), R_S7);
				if (imm & Negative) c.e.sb(R_ZERO, (int)offsetof(SSA1, _Negative), R_S7);
			}
			else /* SEP */
			{
				c.e.lbu(R_T0, SPR_SA1_P, R_S6);
				c.e.ori(R_T0, R_T0, imm);
				c.e.sb(R_T0, SPR_SA1_P, R_S6);
				if (imm & IndexFlag)
				{
					c.e.andi(R_S3, R_S3, 0xFF);
					c.e.andi(R_S4, R_S4, 0xFF);
				}
				if (imm & Carry)    { c.e.li16(R_AT, 1); c.e.sb(R_AT, (int)offsetof(SSA1, _Carry), R_S7); }
				if (imm & Zero)     c.e.sb(R_ZERO, (int)offsetof(SSA1, _Zero), R_S7);
				if (imm & Overflow) { c.e.li16(R_AT, 1); c.e.sb(R_AT, (int)offsetof(SSA1, _Overflow), R_S7); }
				if (imm & Negative) { c.e.li16(R_AT, 0x80); c.e.sb(R_AT, (int)offsetof(SSA1, _Negative), R_S7); }
			}
			c.pc = (uint16_t)(c.pc + 2u);
			if (imm & (MemoryFlag | IndexFlag | Decimal))
			{
				/* Flag mode changed: exit cleanly so S9xSA1FixCycles & new tag_hi apply */
				c.e.j((const void *)ps2_sa1_jit_exit_pc);
				c.e.li16(R_A0, c.pc);
				ended = true;
			}
			break;
		}

		/* Accumulator RMW: ASL/ROL/LSR/ROR/INC/DEC A */
		case 0x0A: case 0x2A: case 0x4A: case 0x6A: case 0x1A: case 0x3A:
		{
			c.add_cyc_emit(4);
			Sa1Ctx::RmwOp rop = (op == 0x0A) ? Sa1Ctx::RMW_ASL
			                  : (op == 0x2A) ? Sa1Ctx::RMW_ROL
			                  : (op == 0x4A) ? Sa1Ctx::RMW_LSR
			                  : (op == 0x6A) ? Sa1Ctx::RMW_ROR
			                  : (op == 0x1A) ? Sa1Ctx::RMW_INC : Sa1Ctx::RMW_DEC;
			if (c.m8)
			{
				c.e.andi(R_T0, R_S2, 0xFF);
				c.emit_rmw_val(rop, R_T0);
				c.e.andi(R_S2, R_S2, 0xFF00);
				c.e.or_(R_S2, R_S2, R_T0);
			}
			else
				c.emit_rmw_val(rop, R_S2);
			c.pc++;
			break;
		}

		/* Memory RMW: ASL/ROL/LSR/ROR/DEC/INC dp/dp,X/abs/abs,X */
		case 0x06: case 0x16: case 0x0E: case 0x1E:
		case 0x26: case 0x36: case 0x2E: case 0x3E:
		case 0x46: case 0x56: case 0x4E: case 0x5E:
		case 0x66: case 0x76: case 0x6E: case 0x7E:
		case 0xC6: case 0xD6: case 0xCE: case 0xDE:
		case 0xE6: case 0xF6: case 0xEE: case 0xFE:
		{
			Sa1Ctx::AddrMode ram = ((op & 0x1Fu) == 0x06) ? Sa1Ctx::AM_DP
			                     : ((op & 0x1Fu) == 0x16) ? Sa1Ctx::AM_DPX
			                     : ((op & 0x1Fu) == 0x0E) ? Sa1Ctx::AM_ABS : Sa1Ctx::AM_ABSX;
			Sa1Ctx::RmwOp rop = (op < 0x20) ? Sa1Ctx::RMW_ASL
			                  : (op < 0x40) ? Sa1Ctx::RMW_ROL
			                  : (op < 0x60) ? Sa1Ctx::RMW_LSR
			                  : (op < 0x80) ? Sa1Ctx::RMW_ROR
			                  : (op < 0xE0) ? Sa1Ctx::RMW_DEC : Sa1Ctx::RMW_INC;
			c.add_cyc_emit(2);
			int wrap; bool iram; uint16_t npc;
			c.emit_addr(ram, true, wrap, iram, npc);
			c.e.sw(R_T0, 28, R_SP);
			if (c.m8)
			{
				c.emit_r8(R_T0, iram);
				c.add_cyc_emit(2);
				c.emit_rmw_val(rop, R_V0);
				c.e.lw(R_T0, 28, R_SP);
				c.emit_w8(R_T0, R_V0, npc, iram);
			}
			else
			{
				c.emit_r16(R_T0, wrap, iram);
				c.add_cyc_emit(2);
				c.emit_rmw_val(rop, R_V0);
				c.e.lw(R_T0, 28, R_SP);
				c.emit_w16(R_T0, R_V0, wrap | 4, npc, iram);
			}
			c.pc = npc;
			break;
		}

		/* BIT dp / dp,X / abs / abs,X */
		case 0x24: case 0x34: case 0x2C: case 0x3C:
		{
			Sa1Ctx::AddrMode bam = (op == 0x24) ? Sa1Ctx::AM_DP
			                     : (op == 0x34) ? Sa1Ctx::AM_DPX
			                     : (op == 0x2C) ? Sa1Ctx::AM_ABS : Sa1Ctx::AM_ABSX;
			c.add_cyc_emit(2);
			int wrap; bool iram; uint16_t npc;
			c.emit_addr(bam, false, wrap, iram, npc);
			if (c.m8)
				c.emit_r8(R_T0, iram);
			else
			{
				c.emit_r16(R_T0, wrap, iram);
				c.e.srl(R_AT, R_V0, 8);
				c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6);
			}
			c.emit_alu_a(Sa1Ctx::ALU_BIT);
			c.pc = npc;
			break;
		}

		/* INX / INY / DEX / DEY */
		case 0xE8: case 0xC8: case 0xCA: case 0x88:
		{
			c.add_cyc_emit(4);
			int r = (op == 0xE8 || op == 0xCA) ? R_S3 : R_S4;
			int d = (op == 0xE8 || op == 0xC8) ? 1 : -1;
			c.e.addiu(r, r, d);
			if (c.x8) { c.e.andi(r, r, 0xFF); c.set_zn8(r); }
			else      { c.e.andi(r, r, 0xFFFF); c.set_zn16(r); }
			c.pc++;
			break;
		}

		/* Transfers */
		case 0xAA: /* TAX */
			c.add_cyc_emit(4);
			if (c.x8) { c.e.andi(R_S3, R_S2, 0xFF); c.set_zn8(R_S3); }
			else      { c.e.move(R_S3, R_S2); c.set_zn16(R_S3); }
			c.pc++;
			break;
		case 0xA8: /* TAY */
			c.add_cyc_emit(4);
			if (c.x8) { c.e.andi(R_S4, R_S2, 0xFF); c.set_zn8(R_S4); }
			else      { c.e.move(R_S4, R_S2); c.set_zn16(R_S4); }
			c.pc++;
			break;
		case 0x8A: /* TXA */
			c.add_cyc_emit(4);
			if (c.m8) { c.e.andi(R_S2, R_S2, 0xFF00); c.e.andi(R_T0, R_S3, 0xFF); c.e.or_(R_S2, R_S2, R_T0); c.set_zn8(R_T0); }
			else      { c.e.move(R_S2, R_S3); c.set_zn16(R_S2); }
			c.pc++;
			break;
		case 0x98: /* TYA */
			c.add_cyc_emit(4);
			if (c.m8) { c.e.andi(R_S2, R_S2, 0xFF00); c.e.andi(R_T0, R_S4, 0xFF); c.e.or_(R_S2, R_S2, R_T0); c.set_zn8(R_T0); }
			else      { c.e.move(R_S2, R_S4); c.set_zn16(R_S2); }
			c.pc++;
			break;
		case 0x9B: /* TXY */
			c.add_cyc_emit(4);
			c.e.move(R_S4, R_S3);
			if (c.x8) c.set_zn8(R_S4); else c.set_zn16(R_S4);
			c.pc++;
			break;
		case 0xBB: /* TYX */
			c.add_cyc_emit(4);
			c.e.move(R_S3, R_S4);
			if (c.x8) c.set_zn8(R_S3); else c.set_zn16(R_S3);
			c.pc++;
			break;
		case 0xBA: /* TSX */
			c.add_cyc_emit(4);
			if (c.x8) { c.e.andi(R_S3, R_S5, 0xFF); c.set_zn8(R_S3); }
			else      { c.e.move(R_S3, R_S5); c.set_zn16(R_S3); }
			c.pc++;
			break;
		case 0x9A: /* TXS */
			c.add_cyc_emit(4);
			c.e.move(R_S5, R_S3);
			c.pc++;
			break;
		case 0x1B: /* TCS */
			c.add_cyc_emit(4);
			c.e.move(R_S5, R_S2);
			c.pc++;
			break;
		case 0x3B: /* TSC */
			c.add_cyc_emit(4);
			c.e.move(R_S2, R_S5);
			c.set_zn16(R_S2);
			c.pc++;
			break;
		case 0x7B: /* TDC */
			c.add_cyc_emit(4);
			c.e.lhu(R_S2, SPR_SA1_D, R_S6);
			c.set_zn16(R_S2);
			c.pc++;
			break;
		case 0x5B: /* TCD */
			c.add_cyc_emit(4);
			c.e.sh(R_S2, SPR_SA1_D, R_S6);
			c.set_zn16(R_S2);
			c.pc++;
			c.e.j((const void *)ps2_sa1_jit_exit_pc);
			c.e.li16(R_A0, c.pc);
			ended = true;
			break;
		case 0xEB: /* XBA */
			c.add_cyc_emit(6);
			c.e.srl(R_T0, R_S2, 8);
			c.e.sll(R_T1, R_S2, 8);
			c.e.andi(R_T1, R_T1, 0xFF00);
			c.e.or_(R_S2, R_T1, R_T0);
			c.set_zn8(R_T0);
			c.pc++;
			break;

		/* LDX / LDY / CPX / CPY immediate & memory */
		case 0xA2: case 0xA0: case 0xE0: case 0xC0:
		{
			c.add_cyc_emit(2);
			int r = (op == 0xA2 || op == 0xE0) ? R_S3 : R_S4;
			bool is_cmp = (op == 0xE0 || op == 0xC0);
			if (c.x8)
			{
				uint8_t imm = c.u8((uint16_t)(c.pc + 1u));
				c.add_cyc_emit(2);
				c.set_openbus_imm(imm);
				if (is_cmp)
				{
					c.e.li16(R_T0, imm);
					c.e.subu(R_T1, r, R_T0);
					c.e.srl(R_T2, R_T1, 31);
					c.e.xori(R_T2, R_T2, 1);
					c.e.sb(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
					c.set_zn8(R_T1);
				}
				else
				{
					c.e.li16(r, imm);
					c.set_zn8(r);
				}
				c.pc = (uint16_t)(c.pc + 2u);
			}
			else
			{
				uint16_t imm = c.u16((uint16_t)(c.pc + 1u));
				c.add_cyc_emit(4);
				c.set_openbus_imm((uint8_t)(imm >> 8));
				if (is_cmp)
				{
					c.e.li16(R_T0, imm);
					c.e.subu(R_T1, r, R_T0);
					c.e.srl(R_T2, R_T1, 31);
					c.e.xori(R_T2, R_T2, 1);
					c.e.sb(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
					c.set_zn16(R_T1);
				}
				else
				{
					c.e.li16(r, imm);
					c.set_zn16(r);
				}
				c.pc = (uint16_t)(c.pc + 3u);
			}
			break;
		}

		case 0xA6: case 0xB6: case 0xAE: case 0xBE: /* LDX */
		case 0xA4: case 0xB4: case 0xAC: case 0xBC: /* LDY */
		case 0xE4: case 0xEC:                       /* CPX */
		case 0xC4: case 0xCC:                       /* CPY */
		{
			Sa1Ctx::AddrMode xam = ((op & 0x1Fu) == 0x06 || (op & 0x1Fu) == 0x04) ? Sa1Ctx::AM_DP
			                     : (op == 0xB6) ? Sa1Ctx::AM_DPY
			                     : (op == 0xB4) ? Sa1Ctx::AM_DPX
			                     : ((op & 0x1Fu) == 0x0E || (op & 0x1Fu) == 0x0C) ? Sa1Ctx::AM_ABS
			                     : (op == 0xBE) ? Sa1Ctx::AM_ABSY : Sa1Ctx::AM_ABSX;
			int r = (op == 0xA6 || op == 0xB6 || op == 0xAE || op == 0xBE || op == 0xE4 || op == 0xEC) ? R_S3 : R_S4;
			bool is_cmp = (op >= 0xC0);
			c.add_cyc_emit(2);
			int wrap; bool iram; uint16_t npc;
			c.emit_addr(xam, false, wrap, iram, npc);
			if (c.x8)
			{
				c.emit_r8(R_T0, iram);
				if (is_cmp)
				{
					c.e.subu(R_T1, r, R_V0);
					c.e.srl(R_T2, R_T1, 31);
					c.e.xori(R_T2, R_T2, 1);
					c.e.sb(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
					c.set_zn8(R_T1);
				}
				else { c.e.move(r, R_V0); c.set_zn8(r); }
			}
			else
			{
				c.emit_r16(R_T0, wrap, iram);
				c.e.srl(R_AT, R_V0, 8);
				c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6);
				if (is_cmp)
				{
					c.e.subu(R_T1, r, R_V0);
					c.e.srl(R_T2, R_T1, 31);
					c.e.xori(R_T2, R_T2, 1);
					c.e.sb(R_T2, (int)offsetof(SSA1, _Carry), R_S7);
					c.set_zn16(R_T1);
				}
				else { c.e.move(r, R_V0); c.set_zn16(r); }
			}
			c.pc = npc;
			break;
		}

		/* STX / STY / STZ */
		case 0x86: case 0x96: case 0x8E:            /* STX */
		case 0x84: case 0x94: case 0x8C:            /* STY */
		case 0x64: case 0x74: case 0x9C: case 0x9E: /* STZ */
		{
			Sa1Ctx::AddrMode sam = (op == 0x86 || op == 0x84 || op == 0x64) ? Sa1Ctx::AM_DP
			                     : (op == 0x96) ? Sa1Ctx::AM_DPY
			                     : (op == 0x94 || op == 0x74) ? Sa1Ctx::AM_DPX
			                     : (op == 0x9E) ? Sa1Ctx::AM_ABSX : Sa1Ctx::AM_ABS;
			bool is_stz = (op == 0x64 || op == 0x74 || op == 0x9C || op == 0x9E);
			bool w8 = is_stz ? c.m8 : c.x8;
			int vreg = is_stz ? R_ZERO : ((op == 0x86 || op == 0x96 || op == 0x8E) ? R_S3 : R_S4);
			c.add_cyc_emit(2);
			int wrap; bool iram; uint16_t npc;
			c.emit_addr(sam, true, wrap, iram, npc);
			if (w8) c.emit_w8(R_T0, vreg, npc, iram);
			else    c.emit_w16(R_T0, vreg, wrap, npc, iram);
			c.pc = npc;
			break;
		}

		/* Stack push/pull: PHA/PHX/PHY/PHD/PHB/PHK/PLA/PLX/PLY/PLB */
		case 0x48: /* PHA */
			c.add_cyc_emit(4);
			if (c.m8) c.emit_push8(R_S2, (uint16_t)(c.pc + 1u));
			else      c.emit_push16(R_S2, (uint16_t)(c.pc + 1u));
			c.pc++;
			break;
		case 0xDA: /* PHX */
			c.add_cyc_emit(4);
			if (c.x8) c.emit_push8(R_S3, (uint16_t)(c.pc + 1u));
			else      c.emit_push16(R_S3, (uint16_t)(c.pc + 1u));
			c.pc++;
			break;
		case 0x5A: /* PHY */
			c.add_cyc_emit(4);
			if (c.x8) c.emit_push8(R_S4, (uint16_t)(c.pc + 1u));
			else      c.emit_push16(R_S4, (uint16_t)(c.pc + 1u));
			c.pc++;
			break;
		case 0x0B: /* PHD */
			c.add_cyc_emit(4);
			c.e.lhu(R_T1, SPR_SA1_D, R_S6);
			c.emit_push16(R_T1, (uint16_t)(c.pc + 1u));
			c.pc++;
			break;
		case 0x8B: /* PHB */
			c.add_cyc_emit(4);
			c.e.lbu(R_T1, SPR_SA1_DB, R_S6);
			c.emit_push8(R_T1, (uint16_t)(c.pc + 1u));
			c.pc++;
			break;
		case 0x4B: /* PHK */
			c.add_cyc_emit(4);
			c.e.li16(R_T1, c.pb);
			c.emit_push8(R_T1, (uint16_t)(c.pc + 1u));
			c.pc++;
			break;
		case 0x68: /* PLA */
			c.add_cyc_emit(6);
			if (c.m8) { c.emit_pull8(); c.e.andi(R_S2, R_S2, 0xFF00); c.e.or_(R_S2, R_S2, R_V0); c.set_zn8(R_V0); }
			else      { c.emit_pull16(); c.e.move(R_S2, R_V0); c.set_zn16(R_S2); c.e.srl(R_AT, R_S2, 8); c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6); }
			c.pc++;
			break;
		case 0xFA: /* PLX */
			c.add_cyc_emit(6);
			if (c.x8) { c.emit_pull8(); c.e.move(R_S3, R_V0); c.set_zn8(R_S3); }
			else      { c.emit_pull16(); c.e.move(R_S3, R_V0); c.set_zn16(R_S3); c.e.srl(R_AT, R_S3, 8); c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6); }
			c.pc++;
			break;
		case 0x7A: /* PLY */
			c.add_cyc_emit(6);
			if (c.x8) { c.emit_pull8(); c.e.move(R_S4, R_V0); c.set_zn8(R_S4); }
			else      { c.emit_pull16(); c.e.move(R_S4, R_V0); c.set_zn16(R_S4); c.e.srl(R_AT, R_S4, 8); c.e.sb(R_AT, SPR_SA1_OPENBUS, R_S6); }
			c.pc++;
			break;
		case 0xAB: /* PLB */
			c.add_cyc_emit(6);
			c.emit_pull8();
			c.e.sb(R_V0, SPR_SA1_DB, R_S6);
			c.e.sll(R_T0, R_V0, 16);
			c.e.sw(R_T0, (int)offsetof(SSA1, ShiftedDB), R_S7);
			c.set_zn8(R_V0);
			c.pc++;
			/* DB may change: exit cleanly so next block uses updated db_zero tag */
			c.e.j((const void *)ps2_sa1_jit_exit_pc);
			c.e.li16(R_A0, c.pc);
			ended = true;
			break;

		/* Conditional branches + BRA */
		case 0x10: case 0x30: case 0x50: case 0x70:
		case 0x90: case 0xB0: case 0xD0: case 0xF0:
		case 0x80:
		{
			int8_t disp = (int8_t)c.u8((uint16_t)(c.pc + 1u));
			uint16_t after = (uint16_t)(c.pc + 2u);
			uint16_t target = (uint16_t)((int)after + (int)disp);
			bool same_blk = ((target & ~MEMMAP_MASK) == (after & ~MEMMAP_MASK));
			/* If this looks like a tiny read-only spin-wait loop (<= 12 B backward),
			 * yield to the interpreter so S9xSA1IdleLoopCheck skips it in O(1)! */
			if (same_blk && target < after && (uint16_t)(after - target) <= 12u && !c.wrote_mem)
			{
				if (target == c.start_pc || insns == 0)
					return sa1_insert(tag, SA1_REJECT, 0x100000);
				c.e.j((const void *)ps2_sa1_jit_exit_pc);
				c.e.li16(R_A0, c.pc);
				ended = true;
				break;
			}
			c.add_cyc_emit(4);
			if (op == 0x80) /* BRA */
			{
				c.add_cyc_emit(2);
				if (same_blk && target == c.start_pc)
				{
					/* Self-loop! */
					Sa1TakenStub &st = c.stubs[c.num_stubs++];
					st.br_insn = c.e.p;
					st.target_pc = target;
					st.self_loop = true;
					st.cyc_add = -1; /* inline patch marker */
					c.e.nop(); c.e.nop(); c.e.nop(); c.e.nop();
					c.e.j((const void *)c.body_top);
					c.e.nop();
				}
				else if (same_blk)
					c.emit_direct_link(target);
				else
				{
					c.e.j((const void *)ps2_sa1_jit_exit_pc);
					c.e.li16(R_A0, target);
				}
				ended = true;
				break;
			}

			/* Test condition for Bcc */
			uint32_t *br = NULL;
			switch (op)
			{
			case 0x10: c.e.lbu(R_T0, (int)offsetof(SSA1, _Negative), R_S7); c.e.andi(R_T0, R_T0, 0x80); br = c.e.beq(R_T0, R_ZERO); break;
			case 0x30: c.e.lbu(R_T0, (int)offsetof(SSA1, _Negative), R_S7); c.e.andi(R_T0, R_T0, 0x80); br = c.e.bne(R_T0, R_ZERO); break;
			case 0x50: c.e.lbu(R_T0, (int)offsetof(SSA1, _Overflow), R_S7); br = c.e.beq(R_T0, R_ZERO); break;
			case 0x70: c.e.lbu(R_T0, (int)offsetof(SSA1, _Overflow), R_S7); br = c.e.bne(R_T0, R_ZERO); break;
			case 0x90: c.e.lbu(R_T0, (int)offsetof(SSA1, _Carry), R_S7);    br = c.e.beq(R_T0, R_ZERO); break;
			case 0xB0: c.e.lbu(R_T0, (int)offsetof(SSA1, _Carry), R_S7);    br = c.e.bne(R_T0, R_ZERO); break;
			case 0xD0: c.e.lbu(R_T0, (int)offsetof(SSA1, _Zero), R_S7);     br = c.e.bne(R_T0, R_ZERO); break;
			case 0xF0: c.e.lbu(R_T0, (int)offsetof(SSA1, _Zero), R_S7);     br = c.e.beq(R_T0, R_ZERO); break;
			}
			c.e.nop();

			Sa1TakenStub &st = c.stubs[c.num_stubs++];
			st.br_insn = br;
			st.target_pc = target;
			st.self_loop = (same_blk && target == c.start_pc);
			st.cyc_add = same_blk ? 6 : -6; /* -6 = cross-block exit after +6 (ONE_CYCLE) */
			if (c.cur_worst_cyc + 6 > c.max_cyc) c.max_cyc = c.cur_worst_cyc + 6;

			c.pc = after;
			if (target < after)
				stop_after = true;
			break;
		}

		/* JMP abs (0x4C) / JSR abs (0x20) / RTS (0x60) */
		case 0x4C:
		{
			uint16_t target = c.u16((uint16_t)(c.pc + 1u));
			c.add_cyc_emit(6);
			if (((target & ~MEMMAP_MASK) == (c.pc & ~MEMMAP_MASK)))
				c.emit_direct_link(target);
			else
			{
				c.e.j((const void *)ps2_sa1_jit_exit_pc);
				c.e.li16(R_A0, target);
			}
			ended = true;
			break;
		}
		case 0x20:
		{
			uint16_t target = c.u16((uint16_t)(c.pc + 1u));
			uint16_t ret_m1 = (uint16_t)(c.pc + 2u);
			c.add_cyc_emit(8);
			c.e.li16(R_T1, ret_m1);
			c.emit_push16(R_T1, target);
			if (((target & ~MEMMAP_MASK) == (c.pc & ~MEMMAP_MASK)))
				c.emit_direct_link(target);
			else
			{
				c.e.j((const void *)ps2_sa1_jit_exit_pc);
				c.e.li16(R_A0, target);
			}
			ended = true;
			break;
		}
		case 0x60: /* RTS */
		{
			c.add_cyc_emit(6);
			c.emit_pull16();
			c.add_cyc_emit(2);
			c.e.addiu(R_A0, R_V0, 1);
			c.e.andi(R_A0, R_A0, 0xFFFF);
			/* If return stays in same 4 KB block, chain directly; else exit so S9xSA1SetPCBase updates PCBase */
			c.e.andi(R_T0, R_A0, ~MEMMAP_MASK & 0xFFFF);
			c.e.li16(R_T1, c.start_pc & ~MEMMAP_MASK);
			uint32_t *br_cross = c.e.bne(R_T0, R_T1);
			c.e.nop();
			c.e.j((const void *)ps2_sa1_jit_chain);
			c.e.nop();
			c.e.patch_br(br_cross);
			c.e.j((const void *)ps2_sa1_jit_exit_pc);
			c.e.nop();
			ended = true;
			break;
		}

		default:
			handled = false;
			break;
		}

		if (!handled)
			break;
		insns++;
		if (ended || stop_after)
			break;
	}

	if (insns == 0 || c.e.overflow)
	{
		if (insns == 0)
			return sa1_insert(tag, SA1_REJECT, 0x100000);
		return NULL;
	}

	if (!ended)
		c.emit_direct_link(c.pc);

	uint32_t *exit_start = c.e.p;
	c.e.j((const void *)ps2_sa1_jit_exit_pc);
	c.e.li16(R_A0, c.start_pc);

	for (int i = 0; i < c.num_stubs; i++)
	{
		const Sa1TakenStub &st = c.stubs[i];
		if (st.cyc_add == -1)
		{
			/* Inline BRA self-loop budget check */
			Sa1Emit pe = { st.br_insn, st.br_insn, st.br_insn + 4, false };
			pe.addiu(R_T0, R_S0, c.max_cyc);
			pe.slt(R_AT, R_T0, R_S1);
			uint32_t *br = pe.beq(R_AT, R_ZERO);
			pe.patch_br_to(br, exit_start);
			pe.nop();
			continue;
		}
		c.e.patch_br(st.br_insn);
		c.e.addiu(R_S0, R_S0, 6); /* branch taken: +ONE_CYCLE (6) */
		if (st.self_loop)
		{
			c.e.addiu(R_T0, R_S0, c.max_cyc);
			c.e.slt(R_AT, R_T0, R_S1);
			uint32_t *br = c.e.beq(R_AT, R_ZERO);
			c.e.patch_br_to(br, exit_start);
			c.e.nop();
			c.e.j((const void *)c.body_top);
			c.e.nop();
		}
		else if (st.cyc_add > 0)
		{
			c.emit_direct_link(st.target_pc);
		}
		else
		{
			c.e.j((const void *)ps2_sa1_jit_exit_pc);
			c.e.li16(R_A0, st.target_pc);
		}
	}

	if (c.e.overflow)
		return NULL;

	/* Patch 4-word entry budget check: SA1.Cycles + max_cyc < limit */
	Sa1Emit pe = { c.e.base, c.e.base, c.e.base + 4, false };
	pe.addiu(R_T0, R_S0, c.max_cyc);
	pe.slt(R_AT, R_T0, R_S1);
	uint32_t *br_ex = pe.beq(R_AT, R_ZERO);
	pe.patch_br_to(br_ex, exit_start);
	pe.nop();

	uint32_t words = (uint32_t)(c.e.p - c.e.base);
	uint32_t aligned_words = (words + 3u) & ~3u;
	sa1_used += aligned_words;
	ps2_sa1_jit_stat_blocks++;
	ps2_sa1_jit_stat_bytes = sa1_used * 4u;

	FlushCache(0);
	FlushCache(2);

	return sa1_insert(tag, (void *)c.e.base, c.max_cyc);
}

extern "C" void *ps2_sa1_jit_resolve_link(uint32_t *slot, uint32_t target_pc, uint32_t tag_hi)
{
	target_pc &= 0xFFFFu;
	uint32_t tag = tag_hi | target_pc;
	uint32_t resets0 = ps2_sa1_jit_stat_resets;
	const Sa1JitEntry *ent = sa1_lookup(tag);
	if (!ent)
	{
		ent = sa1_compile_block(tag, tag_hi, (uint16_t)target_pc);
		if (!ent || ps2_sa1_jit_stat_resets != resets0)
			return NULL;
	}
	Sa1Emit pe = { slot, slot, slot + 2, false };
	if (ent->code == SA1_REJECT)
	{
		pe.j((const void *)ps2_sa1_jit_exit_pc);
		pe.li16(R_A0, target_pc);
		FlushCache(0);
		FlushCache(2);
		return NULL;
	}
	pe.j(ent->code);
	pe.nop();
	FlushCache(0);
	FlushCache(2);
	return ent->code;
}

int ps2_sa1_jit_exec(int32_t limit)
{
	if (__builtin_expect(!sa1_ready && !sa1_ensure_alloc(), 0))
		return 0;
	if (SA1.Cycles >= limit || SA1.Flags || SA1.WaitingForInterrupt || SA1CheckEmulation() || SA1.MemSpeed != ONE_CYCLE)
		return 0;

	uint16_t pc0 = SA1Registers.PCw;
	uint32_t pb = SA1Registers.PB;
	if (!sa1_block_is_rom(pb, pc0))
		return 0;

	uint32_t m8 = SA1CheckMemory() ? 1u : 0u;
	uint32_t x8 = SA1CheckIndex() ? 1u : 0u;
	uint32_t dl = (SA1Registers.DL != 0) ? 1u : 0u;
	uint32_t dec = SA1CheckDecimal() ? 1u : 0u;
	uint32_t d0 = (SA1Registers.D.W == 0) ? 1u : 0u;
	uint32_t db0 = (SA1Registers.DB == 0) ? 1u : 0u;
	uint32_t tag_hi = 0x80000000u | (db0 << 29) | (d0 << 28) | (dec << 27) | (dl << 26) | (x8 << 25) | (m8 << 24) | (pb << 16);
	uint32_t tag = tag_hi | pc0;

	const Sa1JitEntry *ent = sa1_lookup(tag);
	if (!ent)
	{
		ent = sa1_compile_block(tag, tag_hi, pc0);
		if (!ent)
			return 0;
	}
	if (ent->code == SA1_REJECT)
		return 0;
	if (SA1.Cycles + ent->max_cyc >= limit)
		return -1; /* tail: finish slice in interpreter without compiling mid-loop blocks */

	uint32_t p_before = SA1Registers.PL;
	int32_t cyc_before = SA1.Cycles;

	Sa1EnterArgs args;
	args.sa1 = &SA1;
	args.limit = limit;
	args.tag_hi = tag_hi;
	args.sets = (void *)&sa1_sets[0][0];
	args.iram = Memory.FillRAM + 0x3000;
	args.sram = Memory.SRAM;

	ps2_sa1_jit_enter(ent->code, &args);

	if ((SA1Registers.PL ^ p_before) & (MemoryFlag | IndexFlag))
		S9xSA1FixCycles();
	if (((SA1Registers.PCw ^ pc0) & ~MEMMAP_MASK) != 0)
		S9xSA1SetPCBase(SA1Registers.PBPC);

	if (SA1.Cycles != cyc_before)
	{
		/* Avoid redundant re-entry when exiting at the scanline tail */
		if (SA1.Cycles < limit && !((SA1Registers.PCw ^ pc0) & ~MEMMAP_MASK) &&
		    SA1Registers.PL == p_before && SA1Registers.DB == (db0 ? 0u : SA1Registers.DB))
		{
			const Sa1JitEntry *nxt = sa1_lookup(tag_hi | SA1Registers.PCw);
			if (nxt && nxt->code != SA1_REJECT && SA1.Cycles + nxt->max_cyc >= limit)
				return -1;
		}
		return 1;
	}
	return -1;
}

#else

void ps2_sa1_jit_reset(void) {}
int ps2_sa1_jit_exec(int32_t limit) { (void)limit; return 0; }

#endif
