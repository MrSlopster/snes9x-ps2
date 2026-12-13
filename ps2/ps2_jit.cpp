/* R5900 65816 basic-block dynamic recompiler (see ps2_jit.h). */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>

extern "C" {
#include <kernel.h>
}

#include "snes9x.h"
#include "memmap.h"
#include "cpuexec.h"
#include "getset.h"
#include "ps2_jit.h"
#include "ps2_gsu_jit.h"
#include "ps2_sa1_jit.h"
#include "ps2_idle.h"

int ps2_jit_enabled = 1;
uint32_t ps2_jit_stat_blocks = 0;
uint32_t ps2_jit_stat_bytes = 0;
uint32_t ps2_jit_stat_resets = 0;

extern uint8 S9xIdleLoopLive;
extern bool S9xIdleLoopBlocksJit(uint32 pbpc);

#ifdef _MIPS_ARCH_R5900

/* Verify scratchpad offsets used by ps2_jit_asm.S, cpuexec.cpp, and emitted code. */
#define SPR_REG(f)   ((int)(0x0000 + offsetof(SRegisters, f)))
#define SPR_ICPU(f)  ((int)(0x0020 + offsetof(SICPU, f)))
#define SPR_CPU(f)   ((int)(0x0040 + offsetof(SCPUState, f)))
#define SPR_TIM(f)   ((int)(0x0090 + offsetof(STimings, f)))
#define SPR_OPENBUS  0x00E0
#define SPR_ROM_BITS  0x1900 /* 512 B: 4096-bit compilable ROM/Upper-WRAM block bitmap */
#define SPR_L0_CACHE  0x1B00 /* 1024 B: 64-entry direct-mapped L0 JitEntry cache */
#define SPR_KEY_HI    0x1F00
#define SPR_MAP_PTR   0x1F04
#define SPR_WMAP_PTR  0x1F08
#define SPR_HASH_PTR  0x1F0C
#define SPR_JIT_SKIP  0x1F10
#define SPR_LOW_ARMED 0x1F14 /* 1 B: non-zero iff any bit in SPR_LOW_WCODE is set */
#define SPR_LOW_WCODE 0x1F20 /* 32 B: 256-bit (32 B) Low-WRAM code-page guard bitmap */
#define SPR_WRAM_CODE 0x1F40 /* 128 B: 1 KB WRAM code-page guard table ($7E:0000-$7F:FFFF) */
#define SPR_WRAM      0x2000

static_assert(MemoryFlag == 0x20 && IndexFlag == 0x10 && Decimal == 0x08 && Emulation == 0x100, "P flags");

static_assert(SPR_REG(DB) == 0x0000, "DB offset");
static_assert(SPR_REG(P) == 0x0002, "P offset");
static_assert(SPR_REG(A) == 0x0004, "A offset");
static_assert(SPR_REG(D) == 0x0006, "D offset");
static_assert(SPR_REG(S) == 0x0008, "S offset");
static_assert(SPR_REG(X) == 0x000A, "X offset");
static_assert(SPR_REG(Y) == 0x000C, "Y offset");
static_assert(SPR_REG(PC) == 0x0010, "PC offset");
static_assert(offsetof(SRegisters, PC.B.xPB) == 0x0012, "PB offset");
static_assert(SPR_ICPU(_Carry) == 0x0028, "_Carry offset");
static_assert(SPR_ICPU(_Zero) == 0x0029, "_Zero offset");
static_assert(SPR_ICPU(_Negative) == 0x002A, "_Negative offset");
static_assert(SPR_ICPU(_Overflow) == 0x002B, "_Overflow offset");
static_assert(SPR_ICPU(ShiftedPB) == 0x002C, "ShiftedPB offset");
static_assert(SPR_ICPU(ShiftedDB) == 0x0030, "ShiftedDB offset");
static_assert(SPR_CPU(Flags) == 0x0040, "Flags offset");
static_assert(SPR_CPU(Cycles) == 0x0044, "Cycles offset");
static_assert(SPR_CPU(FastROMSpeed) == 0x0068, "FastROMSpeed offset");
static_assert(SPR_CPU(NextEvent) == 0x007C, "NextEvent offset");
static_assert(SPR_TIM(NextIRQTimer) == 0x00B4, "NextIRQTimer offset");
static_assert(CMemory::MAP_LAST == 19, "MAP_LAST constant");

/* Assembly runtime entry points (ps2_jit_asm.S). */
extern "C" {
void ps2_jit_enter(void *block, int32 limit);
void ps2_jit_chain(void);
void ps2_jit_chain_d(void);
void ps2_jit_chain_p(void);
void ps2_jit_chain_long(void);
void ps2_jit_link_tramp(void);
void ps2_jit_exit(void);
void ps2_jit_exit_pcw(void);
void ps2_jit_exit_pcw_lim(void);
void ps2_jit_mem_r8(void);
void ps2_jit_mem_r16(void);
void ps2_jit_mem_w8(void);
void ps2_jit_mem_w8_lw(void);
void ps2_jit_mem_w16(void);
void ps2_jit_mem_w16_lw(void);
}

/* C++ I/O bridges called only when Memory.Map/WriteMap < MAP_LAST (or wrap). */
extern "C" uint32 ps2_jit_io_r8(uint32 addr)
{
	return S9xGetByte(addr & 0xffffffu);
}

extern "C" uint32 ps2_jit_io_r16(uint32 addr, uint32 wrap)
{
	return S9xGetWord(addr & 0xffffffu, (enum s9xwrap_t)wrap);
}

static inline uint32 check_bail_after_write(int32 old_fast)
{
	uint32 irq_active = (CPU.IRQLine | CPU.IRQExternal) & (uint32)((Registers.PL & IRQ) == 0);
	uint32 slow = (uint32)CPU.NMIPending | irq_active | CPU.WaitingForInterrupt |
		      (uint32)Timings.IRQFlagChanging | (CPU.Flags & SCAN_KEYS_FLAG) |
		      (uint32)(CPU.FastROMSpeed != old_fast);
	int32 lim = CPU.NextEvent < Timings.NextIRQTimer ? CPU.NextEvent : Timings.NextIRQTimer;
	return (slow != 0 || CPU.Cycles + 256 >= lim) ? 1u : 0u;
}

extern "C" uint32 ps2_jit_io_w8(uint32 addr, uint32 val)
{
	int32 old_fast = CPU.FastROMSpeed;
	uint8 ob = OpenBus;
	S9xSetByte((uint8)val, addr & 0xffffffu);
	OpenBus = ob;
	return check_bail_after_write(old_fast);
}

extern "C" uint32 ps2_jit_io_w16(uint32 addr, uint32 val, uint32 wrap_order)
{
	int32 old_fast = CPU.FastROMSpeed;
	uint8 ob = OpenBus;
	S9xSetWord((uint16)val, addr & 0xffffffu, (enum s9xwrap_t)(wrap_order & 3), (enum s9xwriteorder_t)((wrap_order >> 2) & 1));
	OpenBus = ob;
	return check_bail_after_write(old_fast);
}

/* ---- L0 Scratchpad cache, 4-way L1 block table & 4 MB code cache ---- */

#define JIT_SETS 8192 /* must match JIT_SET_MASK in ps2_jit_asm.S */
#define JIT_SET_MASK (JIT_SETS - 1)
#define JIT_WAYS 4
#define JIT_L0_ENTRIES 64
#define JIT_CODE_WORDS (1024 * 1024) /* 4 MB of MIPS instructions */
#define JIT_MAX_INSNS 10
#define JIT_MAX_BLOCK_CYC 88 /* compact extended blocks run close to H-events */
#define JIT_REJECT_CYC 0x00100000

struct JitEntry
{
	uint32 tag;
	void *code;
	int32 max_cyc;
	uint32 pad;
};
static_assert(sizeof(JitEntry) == 16, "JitEntry size must match ps2_jit_asm.S");

static JitEntry (*jit_sets)[JIT_WAYS] = NULL;
static uint32 *jit_code = NULL;
static uint32 *jit_exit_stub = NULL;
static uint32 jit_used = 0;
static bool jit_ready = false;

static inline uint32 jit_l0_index(uint32 tag)
{
	return (tag ^ (tag >> 6) ^ (tag >> 16)) & (JIT_L0_ENTRIES - 1);
}

static inline uint32 jit_set_index(uint32 tag)
{
	return (tag ^ (tag >> 12) ^ (tag >> 20)) & JIT_SET_MASK;
}

/* Negative cache sentinel: points to ps2_jit_exit with huge max_cyc so
 * ps2_jit_exec, ps2_jit_chain, and direct links reject it immediately. */
#define JIT_REJECT ((void *)ps2_jit_exit)

static inline const JitEntry *jit_lookup(uint32 tag)
{
	const JitEntry *s = jit_sets[jit_set_index(tag)];
	if (s[0].tag == tag) return &s[0];
	if (s[1].tag == tag) return &s[1];
	if (s[2].tag == tag) return &s[2];
	if (s[3].tag == tag) return &s[3];
	return NULL;
}

static const JitEntry *jit_insert(uint32 tag, void *code, int32 max_cyc)
{
	JitEntry *l0 = &((JitEntry *)(0x70000000u + SPR_L0_CACHE))[jit_l0_index(tag)];
	JitEntry *s = jit_sets[jit_set_index(tag)];
	for (int w = 0; w < JIT_WAYS; w++)
	{
		if (s[w].tag == tag || s[w].tag == 0)
		{
			s[w].tag = tag;
			s[w].code = code;
			s[w].max_cyc = max_cyc;
			s[w].pad = 0;
			*l0 = s[w];
			return &s[w];
		}
	}
	/* All 4 ways occupied: shift FIFO and insert at way 0 (probed first). */
	s[3] = s[2];
	s[2] = s[1];
	s[1] = s[0];
	s[0].tag = tag;
	s[0].code = code;
	s[0].max_cyc = max_cyc;
	s[0].pad = 0;
	*l0 = s[0];
	return &s[0];
}

static uint8 wram_page_hits[128];
static uint8 wram_page_quarantined[128];
static bool low_wram_code_armed = false;

static inline bool jit_is_low_wram_blk(uint32 blk)
{
	return (blk & 0x40Eu) == 0u || blk == 0x7E0u || blk == 0x7E1u;
}

static inline bool jit_block_compilable(uint32 b)
{
	const uint32 *rom_bits = (const uint32 *)(0x70000000u + SPR_ROM_BITS);
	return ((rom_bits[(b >> 5) & 0x7Fu] >> (b & 31u)) & 1u) != 0;
}

static void jit_rebuild_rom_bitmap(void)
{
	uint32 *rom_bits = (uint32 *)(0x70000000u + SPR_ROM_BITS);
	memset(rom_bits, 0, 512);
	if (ps2_jit_enabled && jit_ready && !Settings.BS && !Settings.SDD1 && !Settings.SPC7110)
	{
		for (uint32 b = 0; b < MEMMAP_NUM_BLOCKS; b++)
		{
			if (Memory.BlockIsROM[b])
				rom_bits[b >> 5] |= (1u << (b & 31));
		}
		/* WRAM ($7E:0000-$7F:FFFF and Low-WRAM mirrors $00-$3F/$80-$BF:$0000-$1FFF):
		 * page 0 ($0000-$03FF, DP + stack) is never compiled so DP stores stay
		 * zero-overhead; pages 1..127 ($0400-$1FFFF) are guarded via SPR_WRAM_CODE. */
		for (uint32 k = 0; k < 32; k++)
		{
			uint32 b = 0x7E0u + k;
			if (Memory.BlockIsRAM[b] &&
			    Memory.Map[b] >= (uint8 *)CMemory::MAP_LAST)
				rom_bits[b >> 5] |= (1u << (b & 31));
		}
		for (uint32 bank = 0; bank < 0x100u; bank++)
		{
			if (bank & 0x40u)
				continue;
			for (uint32 k = 0; k < 2u; k++)
			{
				uint32 b = (bank << 4) | k;
				if (Memory.BlockIsRAM[b] &&
				    Memory.Map[b] >= (uint8 *)CMemory::MAP_LAST)
					rom_bits[b >> 5] |= (1u << (b & 31));
			}
		}
	}
}

extern "C" void ps2_jit_wram_write_hit(uint32 page)
{
	page &= 0x7Fu;
	uint8 *wcode = (uint8 *)(0x70000000u + SPR_WRAM_CODE);
	if (!wcode[page])
		return;
	if (++wram_page_hits[page] >= 4)
	{
		if (!wram_page_quarantined[page])
			printf("JIT: quarantining WRAM page %u\n", (unsigned)page);
		wram_page_quarantined[page] = 1;
	}
	ps2_jit_reset();
}

extern "C" void ps2_jit_wram_write_hit_addr16(uint32 addr24)
{
	uint32 p0 = (addr24 >> 10) & 0x7Fu;
	uint32 p1 = ((addr24 + 1u) >> 10) & 0x7Fu;
	uint8 *wcode = (uint8 *)(0x70000000u + SPR_WRAM_CODE);
	bool dirty = false;
	if (wcode[p0])
	{
		if (++wram_page_hits[p0] >= 4)
			wram_page_quarantined[p0] = 1;
		dirty = true;
	}
	if (p1 != p0 && wcode[p1])
	{
		if (++wram_page_hits[p1] >= 4)
			wram_page_quarantined[p1] = 1;
		dirty = true;
	}
	if (dirty)
		ps2_jit_reset();
}

void ps2_jit_init(void)
{
	if (!jit_sets)
		jit_sets = (JitEntry (*)[JIT_WAYS])memalign(64, JIT_SETS * sizeof(*jit_sets));
	if (!jit_code)
		jit_code = (uint32 *)memalign(64, JIT_CODE_WORDS * sizeof(uint32));
	if (!jit_sets || !jit_code)
	{
		jit_ready = false;
		memset((void *)(0x70000000u + SPR_ROM_BITS), 0, 512);
		*(uint8 *)(0x70000000u + SPR_LOW_ARMED) = 0;
		memset((void *)(0x70000000u + SPR_LOW_WCODE), 0, 32);
	memset((void *)(0x70000000u + SPR_WRAM_CODE), 0, 128);
		return;
	}
	*(void **)(0x70000000u + SPR_MAP_PTR) = (void *)&Memory.Map[0];
	*(void **)(0x70000000u + SPR_WMAP_PTR) = (void *)&Memory.WriteMap[0];
	*(void **)(0x70000000u + SPR_HASH_PTR) = (void *)&jit_sets[0][0];
	jit_ready = true;
	ps2_jit_full_reset();
}

void ps2_jit_reset(void)
{
	jit_rebuild_rom_bitmap();
	*(int32 *)(0x70000000u + SPR_JIT_SKIP) = -100000;
	memset((void *)(0x70000000u + SPR_L0_CACHE), 0, JIT_L0_ENTRIES * sizeof(JitEntry));
	*(uint8 *)(0x70000000u + SPR_LOW_ARMED) = 0;
	memset((void *)(0x70000000u + SPR_LOW_WCODE), 0, 32);
	memset((void *)(0x70000000u + SPR_WRAM_CODE), 0, 128);
	if (!jit_ready)
		return;
	memset(jit_sets, 0, JIT_SETS * sizeof(*jit_sets));
	jit_exit_stub = NULL;
	jit_used = 0;
	ps2_jit_stat_blocks = 0;
	ps2_jit_stat_bytes = 0;
	ps2_jit_stat_resets++;
	FlushCache(0);
	FlushCache(2);
}

void ps2_jit_full_reset(void)
{
	memset(wram_page_hits, 0, sizeof(wram_page_hits));
	memset(wram_page_quarantined, 0, sizeof(wram_page_quarantined));
	low_wram_code_armed = false;
	ps2_gsu_jit_reset();
	ps2_sa1_jit_reset();
	ps2_jit_reset();
}

/* ---- MIPS III / R5900 emitter --------------------------------------- */

enum MipsReg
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
	R_T6 = 14,
	R_T7 = 15,
	R_S0 = 16, /* CPU.Cycles */
	R_S1 = 17, /* limit */
	R_S2 = 18, /* A.W */
	R_S3 = 19, /* X.W */
	R_S4 = 20, /* Y.W */
	R_S5 = 21, /* S.W */
	R_S6 = 22, /* 0x70000000 SPR base */
	R_S7 = 23, /* D.W */
	R_T8 = 24,
	R_T9 = 25,
	R_FP = 30, /* ICPU.ShiftedDB */
	R_RA = 31
};

struct Emit
{
	uint32 *base;
	uint32 *p;
	uint32 *end;
	bool overflow;

	inline void w(uint32 insn)
	{
		if (p < end)
			*p++ = insn;
		else
			overflow = true;
	}

	inline uint32 *pos(void) { return p; }

	/* R-type */
	inline void rtype(int rs, int rt, int rd, int sa, int fn)
	{
		w(((rs & 31) << 21) | ((rt & 31) << 16) | ((rd & 31) << 11) | ((sa & 31) << 6) | (fn & 63));
	}
	/* I-type */
	inline void itype(int op, int rs, int rt, int imm)
	{
		w(((op & 63) << 26) | ((rs & 31) << 21) | ((rt & 31) << 16) | (imm & 0xFFFF));
	}
	/* J-type */
	inline void jtype(int op, const void *target)
	{
		w(((op & 63) << 26) | (((uint32)(uintptr_t)target >> 2) & 0x03FFFFFF));
	}

	inline void nop(void) { w(0); }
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
	inline void srlv(int d, int t, int s) { rtype(s, t, d, 0, 0x06); }
	inline void move(int d, int s) { or_(d, s, R_ZERO); }

	inline void addiu(int t, int s, int imm) { itype(0x09, s, t, imm); }
	inline void sltiu(int t, int s, int imm) { itype(0x0B, s, t, imm); }
	inline void andi(int t, int s, int imm) { itype(0x0C, s, t, imm); }
	inline void ori(int t, int s, int imm) { itype(0x0D, s, t, imm); }
	inline void xori(int t, int s, int imm) { itype(0x0E, s, t, imm); }
	inline void lui(int t, int imm) { itype(0x0F, 0, t, imm); }

	inline void lbu(int t, int off, int b) { itype(0x24, b, t, off); }
	inline void lhu(int t, int off, int b) { itype(0x25, b, t, off); }
	inline void lw(int t, int off, int b) { itype(0x23, b, t, off); }
	inline void sb(int t, int off, int b) { itype(0x28, b, t, off); }
	inline void sh(int t, int off, int b) { itype(0x29, b, t, off); }
	inline void sw(int t, int off, int b) { itype(0x2B, b, t, off); }

	inline uint32 *beq(int s, int t) { uint32 *at = p; itype(0x04, s, t, 0); return at; }
	inline uint32 *bne(int s, int t) { uint32 *at = p; itype(0x05, s, t, 0); return at; }
	inline uint32 *beqz(int s) { return beq(s, R_ZERO); }
	inline uint32 *bnez(int s) { return bne(s, R_ZERO); }
	inline uint32 *b_uncond(void) { return beq(R_ZERO, R_ZERO); }

	inline void patch_br(uint32 *br)
	{
		int disp = (int)(p - (br + 1));
		*br = (*br & 0xFFFF0000u) | (uint32)(disp & 0xFFFF);
	}

	inline void patch_br_to(uint32 *br, const uint32 *target)
	{
		int disp = (int)(target - (br + 1));
		*br = (*br & 0xFFFF0000u) | (uint32)(disp & 0xFFFF);
	}

	inline void j(const void *target) { jtype(0x02, target); }
	inline void jal(const void *target) { jtype(0x03, target); }

	inline void li16(int t, uint32 v)
	{
		ori(t, R_ZERO, (int)(v & 0xFFFF));
	}
	inline void li32(int t, uint32 v)
	{
		if (v <= 0xFFFF)
			ori(t, R_ZERO, (int)v);
		else
		{
			lui(t, (int)(v >> 16));
			if (v & 0xFFFF)
				ori(t, t, (int)(v & 0xFFFF));
		}
	}
};

/* Patch a 6-word unlinked direct-link slot in place once target_tag exists. */
extern "C" const JitEntry *ps2_jit_resolve_link(uint32 *slot, uint32 target_tag)
{
	const JitEntry *ent = jit_lookup(target_tag);
	if (!ent)
		return NULL;
	uint16 target_pc = (uint16)(target_tag & 0xFFFFu);
	Emit pe;
	pe.base = slot;
	pe.p = slot;
	pe.end = slot + 6;
	pe.overflow = false;
	if (ent->code == JIT_REJECT)
	{
		pe.j((const void *)ps2_jit_exit_pcw);
		pe.li16(R_A0, target_pc);
		FlushCache(0);
		FlushCache(2);
		return NULL;
	}
	const uint32 *exit_stub = (slot + 5) + (int16)(slot[4] & 0xFFFFu);
	pe.addiu(R_T0, R_S0, ent->max_cyc);
	pe.slt(R_AT, R_T0, R_S1);
	uint32 *br = pe.beqz(R_AT);
	pe.patch_br_to(br, exit_stub);
	pe.li16(R_A0, target_pc);
	pe.j(ent->code);
	pe.nop();
	FlushCache(0);
	FlushCache(2);
	return ent;
}

/* ---- 65816 code generation helpers ---------------------------------- */

struct JitCtx
{
	struct TakenStub
	{
		uint32 *br_insn;
		uint16 target_pc;
		int pending_cyc_taken;
		uint32 key_hi;
	};

	Emit e;
	const uint8 *rom_block; /* CPU.PCBase */
	uint32 shifted_pb;      /* ICPU.ShiftedPB */
	uint32 entry_tag;
	uint32 entry_key_hi;
	uint16 pc;
	bool m8, x8, fast_rom, dl_nz, dec, d_zero;
	int mem_speed;
	int pending_cyc;
	int max_cyc;
	int max_taken_cyc;
	int num_stubs;
	TakenStub stubs[JIT_MAX_INSNS];

	inline uint32 cur_key_hi(void) const
	{
		uint32 flags = (m8 ? 1u : 0u) | ((x8 ? 1u : 0u) << 1) | ((fast_rom ? 1u : 0u) << 2) |
			       ((dl_nz ? 1u : 0u) << 3) | ((dec ? 1u : 0u) << 4) | ((d_zero ? 1u : 0u) << 5);
		return 0x80000000u | (flags << 24) | shifted_pb;
	}

	/* Sync SPR_KEY_HI before leaving block if REP/SEP/CLD/SED changed M/X/D. */
	inline void flush_key(void)
	{
		uint32 kh = cur_key_hi();
		if (kh != entry_key_hi)
		{
			e.lui(R_T0, (int)(kh >> 16));
			e.sw(R_T0, SPR_KEY_HI, R_S6);
		}
	}

	inline bool has_bytes(int n) const
	{
		return ((pc & MEMMAP_MASK) + n) < MEMMAP_BLOCK_SIZE;
	}
	inline uint8 rd8(int off) const { return rom_block[(uint16)(pc + off)]; }
	inline uint16 rd16(int off) const
	{
		return (uint16)rd8(off) | ((uint16)rd8(off + 1) << 8);
	}
	inline uint32 rd24(int off) const
	{
		return (uint32)rd8(off) | ((uint32)rd8(off + 1) << 8) | ((uint32)rd8(off + 2) << 16);
	}

	inline void flush_cyc(void)
	{
		if (pending_cyc)
		{
			e.addiu(R_S0, R_S0, pending_cyc);
			pending_cyc = 0;
		}
	}

	/* Set Z/N for 8-bit value in reg (already masked to 0..255). */
	inline void set_zn8(int reg)
	{
		e.sb(reg, SPR_ICPU(_Zero), R_S6);
		e.sb(reg, SPR_ICPU(_Negative), R_S6);
	}

	/* Set Z/N for 16-bit value in reg (already masked to 0..65535). Clobbers R_T7. */
	inline void set_zn16(int reg)
	{
		e.sltu(R_T7, R_ZERO, reg);
		e.sb(R_T7, SPR_ICPU(_Zero), R_S6);
		e.srl(R_T7, reg, 8);
		e.sb(R_T7, SPR_ICPU(_Negative), R_S6);
	}

	/* Update AL (low byte of $s2) from reg (0..255). */
	inline void set_al(int reg)
	{
		e.andi(R_S2, R_S2, 0xFF00);
		e.or_(R_S2, R_S2, reg);
	}

	/* Emit exit to S9xMainLoop at constant PCw. */
	inline void emit_exit(uint16 target_pc)
	{
		flush_cyc();
		e.j((const void *)ps2_jit_exit_pcw);
		e.li16(R_A0, target_pc);
	}

	void emit_direct_link_core(uint16 target_pc, uint32 kh)
	{
		uint32 target_tag = kh | target_pc;
		if (target_tag == entry_tag)
		{
			/* Self-loop edge: target code & final max_cyc are already known! */
			e.addiu(R_T0, R_S0, max_cyc);
			e.slt(R_AT, R_T0, R_S1);
			uint32 *br = e.beqz(R_AT);
			e.patch_br_to(br, jit_exit_stub);
			e.li16(R_A0, target_pc);
			e.j((const void *)e.base);
			e.nop();
			return;
		}

		const JitEntry *ent = jit_lookup(target_tag);
		if (ent)
		{
			if (ent->code == JIT_REJECT)
			{
				e.j((const void *)ps2_jit_exit_pcw);
				e.li16(R_A0, target_pc);
			}
			else
			{
				e.addiu(R_T0, R_S0, ent->max_cyc);
				e.slt(R_AT, R_T0, R_S1);
				uint32 *br = e.beqz(R_AT);
				e.patch_br_to(br, jit_exit_stub);
				e.li16(R_A0, target_pc);
				e.j(ent->code);
				e.nop();
			}
			return;
		}

		/* 6-word patchable slot resolved on first hit after target compiles. */
		e.lui(R_A1, (int)(target_tag >> 16));
		e.ori(R_A1, R_A1, (int)(target_tag & 0xFFFFu));
		e.jal((const void *)ps2_jit_link_tramp);
		e.li16(R_A0, target_pc);
		uint32 *br_exit = e.b_uncond();
		e.patch_br_to(br_exit, jit_exit_stub);
		e.nop();
	}

	/* Emit direct-linked intra-bank jump to constant target_pc with explicit key_hi. */
	void emit_direct_link_with_key(uint16 target_pc, uint32 kh)
	{
		uint32 target_pbpc = shifted_pb | target_pc;
		bool target_compilable = jit_block_compilable((target_pbpc & 0xFFFFFFu) >> MEMMAP_SHIFT);
		bool target_fast = ((target_pbpc & 0x800000u) != 0) && ((target_pbpc & 0x408000u) != 0) &&
				   (CPU.FastROMSpeed == ONE_CYCLE);
		if (!target_compilable)
		{
			e.j((const void *)ps2_jit_exit_pcw);
			e.li16(R_A0, target_pc);
			return;
		}
		if (target_fast != fast_rom)
		{
			kh = (kh & ~0x04000000u) | (target_fast ? 0x04000000u : 0u);
			e.lui(R_T0, (int)(kh >> 16));
			e.sw(R_T0, SPR_KEY_HI, R_S6);
		}
		emit_direct_link_core(target_pc, kh);
	}

	/* Emit chain to constant PCw within same bank. */
	inline void emit_chain(uint16 target_pc)
	{
		flush_key();
		flush_cyc();
		emit_direct_link_with_key(target_pc, cur_key_hi());
	}

	/* Emit cross-bank chain to constant 24-bit PBPC with direct J-type block linking! */
	inline void emit_chain_long(uint32 target_pbpc)
	{
		if ((target_pbpc & 0xFF0000u) == shifted_pb)
		{
			emit_chain((uint16)(target_pbpc & 0xFFFFu));
			return;
		}
		uint32 new_pb = (target_pbpc >> 16) & 0xFFu;
		uint32 new_shifted_pb = new_pb << 16;
		uint16 target_pc = (uint16)(target_pbpc & 0xFFFFu);
		bool target_compilable = jit_block_compilable((target_pbpc & 0xFFFFFFu) >> MEMMAP_SHIFT);
		bool target_fast = ((target_pbpc & 0x800000u) != 0) && ((target_pbpc & 0x408000u) != 0) &&
				   (CPU.FastROMSpeed == ONE_CYCLE);
		uint32 new_kh = (cur_key_hi() & 0xBB000000u) | (target_fast ? 0x04000000u : 0u) | new_shifted_pb;
		flush_cyc();
		if (new_pb)
		{
			e.li16(R_T0, new_pb);
			e.sb(R_T0, SPR_REG(PC) + 2, R_S6);
			e.lui(R_T0, (int)new_pb);
			e.sw(R_T0, SPR_ICPU(ShiftedPB), R_S6);
		}
		else
		{
			e.sb(R_ZERO, SPR_REG(PC) + 2, R_S6);
			e.sw(R_ZERO, SPR_ICPU(ShiftedPB), R_S6);
		}
		if (!target_compilable)
		{
			e.j((const void *)ps2_jit_exit_pcw);
			e.li16(R_A0, target_pc);
			return;
		}
		e.lui(R_T0, (int)(new_kh >> 16));
		e.sw(R_T0, SPR_KEY_HI, R_S6);
		emit_direct_link_core(target_pc, new_kh);
	}

	/* Emit bail to S9xMainLoop at insn_pc inside a cold branch WITHOUT
	 * modifying pending_cyc for the fallthrough path. */
	inline void emit_bail_at(uint16 insn_pc, int cyc_before)
	{
		if (cyc_before)
			e.addiu(R_S0, R_S0, cyc_before);
		e.j((const void *)ps2_jit_exit_pcw);
		e.li16(R_A0, insn_pc);
	}

	/* True iff [target, branch_start) in ROM could be skipped by ps2_idle.cpp
	 * (only side-effect-free IMM/DP/ABS/LONG/IMPL polling ops, excluding PPU/CPU
	 * status regs $2100-$213F and $4200-$421F which ps2_idle marks LOOP_IMPURE). */
	bool is_idle_candidate(uint16 target, uint16 branch_start) const
	{
		if ((target & ~MEMMAP_MASK) != (branch_start & ~MEMMAP_MASK))
			return false;
		uint16 pos = target;
		while (pos != branch_start)
		{
			uint8 bop = rom_block[pos];
			uint16 len = 0;
			switch (bop)
			{
			case 0xEA:
				len = 1;
				break;
			case 0xA9: case 0xC9: case 0x89: case 0x29: case 0x09: case 0x49:
				len = m8 ? 2 : 3;
				break;
			case 0xA2: case 0xA0: case 0xE0: case 0xC0:
				len = x8 ? 2 : 3;
				break;
			case 0xA5: case 0xA6: case 0xA4: case 0xC5: case 0xE4: case 0xC4:
			case 0x24: case 0x25: case 0x05: case 0x45:
				len = 2;
				break;
			case 0xAD: case 0xAE: case 0xAC: case 0xCD: case 0xEC: case 0xCC:
			case 0x2C: case 0x2D: case 0x0D: case 0x4D:
			{
				len = 3;
				if ((uint16)(branch_start - pos) < 3)
					return false;
				uint16 off = (uint16)rom_block[(uint16)(pos + 1)] |
					     ((uint16)rom_block[(uint16)(pos + 2)] << 8);
				if ((off >= 0x2100 && off < 0x2140) || (off >= 0x4200 && off < 0x4220))
					return false;
				break;
			}
			case 0xAF: case 0xCF: case 0x2F: case 0x0F: case 0x4F:
			{
				len = 4;
				if ((uint16)(branch_start - pos) < 4)
					return false;
				uint32 la = (uint32)rom_block[(uint16)(pos + 1)] |
					    ((uint32)rom_block[(uint16)(pos + 2)] << 8) |
					    ((uint32)rom_block[(uint16)(pos + 3)] << 16);
				uint8 *mp = Memory.Map[(la & 0xFFFFFFu) >> MEMMAP_SHIFT];
				bool ok_op = (mp >= (uint8 *)CMemory::MAP_LAST) ||
					     (mp == (uint8 *)CMemory::MAP_PPU && (la & 0xFFC0u) == 0x2140u) ||
					     (Settings.SuperFX && mp == (uint8 *)CMemory::MAP_PPU &&
					      (la & 0xFFFFu) >= 0x3000u && (la & 0xFFFFu) <= 0x32FFu && (la & 0xFFFFu) != 0x3031u);
				if (!ok_op)
					return false;
				break;
			}
			default:
				return false;
			}
			if ((uint16)(branch_start - pos) < len)
				return false;
			pos = (uint16)(pos + len);
		}
		return true;
	}

	/* Compact general memory helpers (Low-WRAM fast path lives in ps2_jit_asm.S). */
	inline void emit_read8_gen(void)
	{
		flush_cyc();
		max_cyc += 12;
		e.jal((const void *)ps2_jit_mem_r8);
		e.nop();
	}

	inline void emit_read16_gen(int wrap)
	{
		flush_cyc();
		max_cyc += 24;
		e.jal((const void *)ps2_jit_mem_r16);
		e.li16(R_A1, (uint32)wrap);
	}

	inline void emit_write8_gen(uint16 next_pc)
	{
		flush_cyc();
		max_cyc += 12;
		e.jal(low_wram_code_armed ? (const void *)ps2_jit_mem_w8_lw : (const void *)ps2_jit_mem_w8);
		e.li16(R_A2, next_pc);
	}

	inline void emit_write16_gen(uint16 next_pc, int wrap_order)
	{
		flush_cyc();
		max_cyc += 24;
		e.li16(R_A2, next_pc);
		e.jal(low_wram_code_armed ? (const void *)ps2_jit_mem_w16_lw : (const void *)ps2_jit_mem_w16);
		e.li16(R_A3, (uint32)wrap_order);
	}

	/* Direct 1-cycle Scratchpad Low-WRAM load/store helpers (zero branches,
	 * zero jal, SLOW_ONE_CYCLE folded straight into pending_cyc!). */
	inline void emit_spr_r8(int dst, uint16 off, int base_reg)
	{
		e.lbu(dst, SPR_WRAM + off, base_reg);
		pending_cyc += SLOW_ONE_CYCLE;
		max_cyc += SLOW_ONE_CYCLE;
	}

	inline void emit_spr_r16(int dst, uint16 off, int base_reg, bool aligned_ok)
	{
		if (aligned_ok && (off & 1u) == 0)
		{
			e.lhu(dst, SPR_WRAM + off, base_reg);
		}
		else
		{
			e.lbu(dst, SPR_WRAM + off, base_reg);
			e.lbu(R_T1, SPR_WRAM + off + 1, base_reg);
			e.sll(R_T1, R_T1, 8);
			e.or_(dst, dst, R_T1);
		}
		pending_cyc += SLOW_ONE_CYCLE * 2;
		max_cyc += SLOW_ONE_CYCLE * 2;
	}

	inline void emit_spr_w8(int src, uint16 off, int base_reg)
	{
		e.sb(src, SPR_WRAM + off, base_reg);
		pending_cyc += SLOW_ONE_CYCLE;
		max_cyc += SLOW_ONE_CYCLE;
	}

	inline void emit_spr_w16(int src, uint16 off, int base_reg, bool aligned_ok)
	{
		if (aligned_ok && (off & 1u) == 0)
		{
			e.sh(src, SPR_WRAM + off, base_reg);
		}
		else
		{
			e.sb(src, SPR_WRAM + off, base_reg);
			if (src == R_ZERO)
				e.sb(R_ZERO, SPR_WRAM + off + 1, base_reg);
			else
			{
				e.srl(R_T1, src, 8);
				e.sb(R_T1, SPR_WRAM + off + 1, base_reg);
			}
		}
		pending_cyc += SLOW_ONE_CYCLE * 2;
		max_cyc += SLOW_ONE_CYCLE * 2;
	}

	/* Addressing mode emitters.
	 * AccessMode: 1=READ, 2=WRITE, 3=MODIFY. */
	enum AddrMode
	{
		AM_DP,
		AM_DPX,
		AM_DPY,
		AM_ABS,
		AM_ABSX,
		AM_ABSY,
		AM_LONG,
		AM_LONGX,
		AM_DPX_IND,    /* (dp,X) */
		AM_DP_IND,     /* (dp) */
		AM_DP_IND_Y,   /* (dp),Y */
		AM_DP_IND_L,   /* [dp] */
		AM_DP_IND_L_Y, /* [dp],Y */
		AM_SR,         /* d,S */
		AM_SR_IND_Y    /* (d,S),Y */
	};

	enum MemKind
	{
		MK_GENERAL,   /* 24-bit effective address in R_A0 */
		MK_SPR_CONST, /* constant Scratchpad Low-WRAM offset spr_off in [0..0x1FFE] */
		MK_SPR_X,     /* Scratchpad Low-WRAM offset (spr_off + $s3) in [0..0x1FE] */
		MK_SPR_Y      /* Scratchpad Low-WRAM offset (spr_off + $s4) in [0..0x1FE] */
	};

	bool emit_addr(AddrMode am, int acc, MemKind &mk, uint16 &spr_off, int &wrap_out)
	{
		mk = MK_GENERAL;
		spr_off = 0;
		wrap_out = WRAP_NONE;
		switch (am)
		{
		case AM_DP:
		{
			if (!has_bytes(1))
				return false;
			uint8 dp = rd8(0);
			pc += 1;
			int cyc = mem_speed + (dl_nz ? ONE_CYCLE : 0);
			pending_cyc += cyc;
			max_cyc += cyc;
			wrap_out = WRAP_BANK;
			if (d_zero && (!low_wram_code_armed || (acc & 2) == 0 || dp != 0xFF))
			{
				mk = MK_SPR_CONST;
				spr_off = dp;
			}
			else
			{
				e.addiu(R_A0, R_S7, dp);
				e.andi(R_A0, R_A0, 0xFFFF);
			}
			return true;
		}
		case AM_DPX:
		case AM_DPY:
		{
			if (!has_bytes(1))
				return false;
			uint8 dp = rd8(0);
			pc += 1;
			int cyc = mem_speed + (dl_nz ? ONE_CYCLE : 0) + ONE_CYCLE;
			pending_cyc += cyc;
			max_cyc += cyc;
			wrap_out = WRAP_BANK;
			if (d_zero && x8 && (!low_wram_code_armed || (acc & 2) == 0))
			{
				mk = (am == AM_DPX) ? MK_SPR_X : MK_SPR_Y;
				spr_off = dp;
			}
			else
			{
				e.addiu(R_A0, R_S7, dp);
				e.addu(R_A0, R_A0, (am == AM_DPX) ? R_S3 : R_S4);
				e.andi(R_A0, R_A0, 0xFFFF);
			}
			return true;
		}
		case AM_SR:
		{
			if (!has_bytes(1))
				return false;
			uint8 sr = rd8(0);
			pc += 1;
			int cyc = mem_speed + ONE_CYCLE;
			pending_cyc += cyc;
			max_cyc += cyc;
			e.addiu(R_A0, R_S5, sr);
			e.andi(R_A0, R_A0, 0xFFFF);
			return true;
		}
		case AM_SR_IND_Y:
		{
			if (!has_bytes(1))
				return false;
			uint8 sr = rd8(0);
			pc += 1;
			int cyc = mem_speed + ONE_CYCLE;
			pending_cyc += cyc;
			max_cyc += cyc;
			e.addiu(R_A0, R_S5, sr);
			e.andi(R_A0, R_A0, 0xFFFF);
			emit_read16_gen(WRAP_NONE); /* pointer -> R_V0 */
			e.addu(R_A0, R_FP, R_V0);
			e.addu(R_A0, R_A0, R_S4);
			return true;
		}
		case AM_ABS:
		{
			if (!has_bytes(2))
				return false;
			uint16 a = rd16(0);
			pc += 2;
			pending_cyc += mem_speed * 2;
			max_cyc += mem_speed * 2;
			e.ori(R_A0, R_FP, a);
			return true;
		}
		case AM_ABSX:
		case AM_ABSY:
		{
			if (!has_bytes(2))
				return false;
			uint16 a = rd16(0);
			pc += 2;
			int idx = (am == AM_ABSX) ? R_S3 : R_S4;
			int cyc = mem_speed * 2;
			if ((acc & 2) || !x8)
			{
				cyc += ONE_CYCLE;
				pending_cyc += cyc;
				max_cyc += cyc;
				e.ori(R_A0, R_FP, a);
				e.addu(R_A0, R_A0, idx);
			}
			else
			{
				pending_cyc += cyc;
				max_cyc += cyc + ONE_CYCLE;
				flush_cyc();
				e.addiu(R_T0, idx, a & 0xFF);
				e.sltiu(R_AT, R_T0, 0x100);
				uint32 *br_nocross = e.bnez(R_AT);
				e.ori(R_A0, R_FP, a);
				e.addiu(R_S0, R_S0, ONE_CYCLE);
				e.patch_br(br_nocross);
				e.addu(R_A0, R_A0, idx);
			}
			return true;
		}
		case AM_LONG:
		{
			if (!has_bytes(3))
				return false;
			uint32 a = rd24(0);
			pc += 3;
			pending_cyc += mem_speed * 3;
			max_cyc += mem_speed * 3;
			if (((a & 0x400000u) == 0 || (a >> 16) == 0x7Eu) && (a & 0xFFFFu) < 0x1FFFu &&
			    (!low_wram_code_armed || (acc & 2) == 0 || (a & 0x1FFFu) < 0x00FFu))
			{
				mk = MK_SPR_CONST;
				spr_off = (uint16)(a & 0x1FFFu);
			}
			else
			{
				e.li32(R_A0, a);
			}
			return true;
		}
		case AM_LONGX:
		{
			if (!has_bytes(3))
				return false;
			uint32 a = rd24(0);
			pc += 3;
			pending_cyc += mem_speed * 3;
			max_cyc += mem_speed * 3;
			e.li32(R_A0, a);
			e.addu(R_A0, R_A0, R_S3);
			return true;
		}
		case AM_DPX_IND:
		{
			if (!has_bytes(1))
				return false;
			uint8 dp = rd8(0);
			pc += 1;
			int cyc = mem_speed + (dl_nz ? ONE_CYCLE : 0) + ONE_CYCLE;
			pending_cyc += cyc;
			max_cyc += cyc;
			if (d_zero && x8)
			{
				e.addu(R_T0, R_S6, R_S3);
				emit_spr_r16(R_V0, dp, R_T0, false);
			}
			else
			{
				e.addiu(R_A0, R_S7, dp);
				e.addu(R_A0, R_A0, R_S3);
				e.andi(R_A0, R_A0, 0xFFFF);
				emit_read16_gen(WRAP_NONE);
			}
			e.or_(R_A0, R_FP, R_V0);
			return true;
		}
		case AM_DP_IND:
		case AM_DP_IND_Y:
		{
			if (!has_bytes(1))
				return false;
			uint8 dp = rd8(0);
			pc += 1;
			int cyc = mem_speed + (dl_nz ? ONE_CYCLE : 0);
			pending_cyc += cyc;
			max_cyc += cyc;
			if (d_zero)
			{
				emit_spr_r16(R_V0, dp, R_S6, true);
			}
			else
			{
				e.addiu(R_A0, R_S7, dp);
				e.andi(R_A0, R_A0, 0xFFFF);
				emit_read16_gen(WRAP_NONE);
			}
			e.or_(R_A0, R_FP, R_V0);
			if (am == AM_DP_IND_Y)
			{
				if ((acc & 2) || !x8)
				{
					pending_cyc += ONE_CYCLE;
					max_cyc += ONE_CYCLE;
					e.addu(R_A0, R_A0, R_S4);
				}
				else
				{
					max_cyc += ONE_CYCLE;
					e.andi(R_T0, R_V0, 0xFF);
					e.addu(R_T0, R_T0, R_S4);
					e.sltiu(R_AT, R_T0, 0x100);
					uint32 *br_nc = e.bnez(R_AT);
					e.addu(R_A0, R_A0, R_S4);
					e.addiu(R_S0, R_S0, ONE_CYCLE);
					e.patch_br(br_nc);
				}
			}
			return true;
		}
		case AM_DP_IND_L:
		case AM_DP_IND_L_Y:
		{
			if (!has_bytes(1))
				return false;
			uint8 dp = rd8(0);
			pc += 1;
			int cyc = mem_speed + (dl_nz ? ONE_CYCLE : 0);
			pending_cyc += cyc;
			max_cyc += cyc;
			if (d_zero)
			{
				emit_spr_r16(R_T5, dp, R_S6, true);
				emit_spr_r8(R_V0, (uint16)dp + 2, R_S6);
			}
			else
			{
				e.addiu(R_T4, R_S7, dp);
				e.andi(R_T4, R_T4, 0xFFFF);
				e.move(R_A0, R_T4);
				emit_read16_gen(WRAP_NONE); /* low 16 bits -> R_V0 */
				e.move(R_T5, R_V0);
				e.addiu(R_A0, R_T4, 2);
				e.andi(R_A0, R_A0, 0xFFFF);
				emit_read8_gen(); /* bank byte -> R_V0 */
			}
			e.sll(R_V0, R_V0, 16);
			e.or_(R_A0, R_T5, R_V0);
			if (am == AM_DP_IND_L_Y)
				e.addu(R_A0, R_A0, R_S4);
			return true;
		}
		}
		return false;
	}

	/* Emit ALU operation on operand in R_V0 (8-bit or 16-bit). */
	enum AluOp
	{
		ALU_LDA,
		ALU_LDX,
		ALU_LDY,
		ALU_ORA,
		ALU_AND,
		ALU_EOR,
		ALU_ADC,
		ALU_SBC,
		ALU_CMP,
		ALU_CPX,
		ALU_CPY,
		ALU_BIT,
		ALU_BIT_IMM
	};

	void emit_alu(AluOp op, bool is8)
	{
		switch (op)
		{
		case ALU_LDA:
			if (is8)
			{
				set_al(R_V0);
				set_zn8(R_V0);
			}
			else
			{
				e.move(R_S2, R_V0);
				set_zn16(R_S2);
			}
			break;
		case ALU_LDX:
			if (is8)
			{
				e.move(R_S3, R_V0); /* XH is always 0 when X=1 */
				set_zn8(R_S3);
			}
			else
			{
				e.move(R_S3, R_V0);
				set_zn16(R_S3);
			}
			break;
		case ALU_LDY:
			if (is8)
			{
				e.move(R_S4, R_V0); /* YH is always 0 when X=1 */
				set_zn8(R_S4);
			}
			else
			{
				e.move(R_S4, R_V0);
				set_zn16(R_S4);
			}
			break;
		case ALU_ORA:
			if (is8)
			{
				e.or_(R_S2, R_S2, R_V0);
				e.andi(R_T0, R_S2, 0xFF);
				set_zn8(R_T0);
			}
			else
			{
				e.or_(R_S2, R_S2, R_V0);
				set_zn16(R_S2);
			}
			break;
		case ALU_AND:
			if (is8)
			{
				e.andi(R_T0, R_S2, 0xFF);
				e.and_(R_T0, R_T0, R_V0);
				set_al(R_T0);
				set_zn8(R_T0);
			}
			else
			{
				e.and_(R_S2, R_S2, R_V0);
				set_zn16(R_S2);
			}
			break;
		case ALU_EOR:
			if (is8)
			{
				e.xor_(R_S2, R_S2, R_V0);
				e.andi(R_T0, R_S2, 0xFF);
				set_zn8(R_T0);
			}
			else
			{
				e.xor_(R_S2, R_S2, R_V0);
				set_zn16(R_S2);
			}
			break;
		case ALU_CMP:
		case ALU_CPX:
		case ALU_CPY:
		{
			int reg = (op == ALU_CMP) ? R_S2 : ((op == ALU_CPX) ? R_S3 : R_S4);
			if (is8)
			{
				e.andi(R_T0, reg, 0xFF);
				e.sltu(R_T1, R_T0, R_V0);
				e.xori(R_T1, R_T1, 1);
				e.sb(R_T1, SPR_ICPU(_Carry), R_S6);
				e.subu(R_T0, R_T0, R_V0);
				e.andi(R_T0, R_T0, 0xFF);
				set_zn8(R_T0);
			}
			else
			{
				e.sltu(R_T1, reg, R_V0);
				e.xori(R_T1, R_T1, 1);
				e.sb(R_T1, SPR_ICPU(_Carry), R_S6);
				e.subu(R_T0, reg, R_V0);
				e.andi(R_T0, R_T0, 0xFFFF);
				set_zn16(R_T0);
			}
			break;
		}
		case ALU_BIT:
			if (is8)
			{
				e.srl(R_T0, R_V0, 6);
				e.andi(R_T0, R_T0, 1);
				e.sb(R_T0, SPR_ICPU(_Overflow), R_S6);
				e.sb(R_V0, SPR_ICPU(_Negative), R_S6);
				e.and_(R_T0, R_V0, R_S2);
				e.andi(R_T0, R_T0, 0xFF);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
			}
			else
			{
				e.srl(R_T0, R_V0, 14);
				e.andi(R_T0, R_T0, 1);
				e.sb(R_T0, SPR_ICPU(_Overflow), R_S6);
				e.srl(R_T0, R_V0, 8);
				e.sb(R_T0, SPR_ICPU(_Negative), R_S6);
				e.and_(R_T0, R_V0, R_S2);
				e.sltu(R_T0, R_ZERO, R_T0);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
			}
			break;
		case ALU_BIT_IMM:
			if (is8)
			{
				e.and_(R_T0, R_V0, R_S2);
				e.andi(R_T0, R_T0, 0xFF);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
			}
			else
			{
				e.and_(R_T0, R_V0, R_S2);
				e.sltu(R_T0, R_ZERO, R_T0);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
			}
			break;
		case ALU_ADC: /* binary mode only (dec == false guaranteed by caller) */
			e.lbu(R_T2, SPR_ICPU(_Carry), R_S6);
			if (is8)
			{
				e.andi(R_T0, R_S2, 0xFF);
				e.addu(R_T1, R_T0, R_V0);
				e.addu(R_T1, R_T1, R_T2);
				e.srl(R_T2, R_T1, 8);
				e.sb(R_T2, SPR_ICPU(_Carry), R_S6);
				e.xor_(R_T2, R_T0, R_V0);
				e.nor(R_T2, R_T2, R_ZERO);
				e.xor_(R_T3, R_V0, R_T1);
				e.and_(R_T2, R_T2, R_T3);
				e.srl(R_T2, R_T2, 7);
				e.andi(R_T2, R_T2, 1);
				e.sb(R_T2, SPR_ICPU(_Overflow), R_S6);
				e.andi(R_T1, R_T1, 0xFF);
				set_al(R_T1);
				set_zn8(R_T1);
			}
			else
			{
				e.addu(R_T1, R_S2, R_V0);
				e.addu(R_T1, R_T1, R_T2);
				e.srl(R_T2, R_T1, 16);
				e.sb(R_T2, SPR_ICPU(_Carry), R_S6);
				e.xor_(R_T2, R_S2, R_V0);
				e.nor(R_T2, R_T2, R_ZERO);
				e.xor_(R_T3, R_V0, R_T1);
				e.and_(R_T2, R_T2, R_T3);
				e.srl(R_T2, R_T2, 15);
				e.andi(R_T2, R_T2, 1);
				e.sb(R_T2, SPR_ICPU(_Overflow), R_S6);
				e.andi(R_S2, R_T1, 0xFFFF);
				set_zn16(R_S2);
			}
			break;
		case ALU_SBC: /* binary mode only */
			e.lbu(R_T2, SPR_ICPU(_Carry), R_S6);
			if (is8)
			{
				e.andi(R_T0, R_S2, 0xFF);
				e.subu(R_T1, R_T0, R_V0);
				e.addu(R_T1, R_T1, R_T2);
				e.addiu(R_T1, R_T1, -1);
				e.slt(R_T2, R_T1, R_ZERO);
				e.xori(R_T2, R_T2, 1);
				e.sb(R_T2, SPR_ICPU(_Carry), R_S6);
				e.xor_(R_T2, R_T0, R_V0);
				e.xor_(R_T3, R_T0, R_T1);
				e.and_(R_T2, R_T2, R_T3);
				e.srl(R_T2, R_T2, 7);
				e.andi(R_T2, R_T2, 1);
				e.sb(R_T2, SPR_ICPU(_Overflow), R_S6);
				e.andi(R_T1, R_T1, 0xFF);
				set_al(R_T1);
				set_zn8(R_T1);
			}
			else
			{
				e.subu(R_T1, R_S2, R_V0);
				e.addu(R_T1, R_T1, R_T2);
				e.addiu(R_T1, R_T1, -1);
				e.slt(R_T2, R_T1, R_ZERO);
				e.xori(R_T2, R_T2, 1);
				e.sb(R_T2, SPR_ICPU(_Carry), R_S6);
				e.xor_(R_T2, R_S2, R_V0);
				e.xor_(R_T3, R_S2, R_T1);
				e.and_(R_T2, R_T2, R_T3);
				e.srl(R_T2, R_T2, 15);
				e.andi(R_T2, R_T2, 1);
				e.sb(R_T2, SPR_ICPU(_Overflow), R_S6);
				e.andi(R_S2, R_T1, 0xFFFF);
				set_zn16(R_S2);
			}
			break;
		}
	}

	/* Memory read + ALU helper. */
	bool emit_mem_alu(AddrMode am, AluOp op, bool is8, int wrap_override = -1)
	{
		MemKind mk;
		uint16 spr_off;
		int wrap;
		if (!emit_addr(am, 1, mk, spr_off, wrap))
			return false;
		if (wrap_override >= 0)
			wrap = wrap_override;
		if (mk == MK_SPR_CONST)
		{
			if (is8)
			{
				emit_spr_r8(R_V0, spr_off, R_S6);
				e.sb(R_V0, SPR_OPENBUS, R_S6);
			}
			else
			{
				emit_spr_r16(R_V0, spr_off, R_S6, true);
				e.srl(R_T0, R_V0, 8);
				e.sb(R_T0, SPR_OPENBUS, R_S6);
			}
		}
		else if (mk == MK_SPR_X || mk == MK_SPR_Y)
		{
			e.addu(R_T0, R_S6, mk == MK_SPR_X ? R_S3 : R_S4);
			if (is8)
			{
				emit_spr_r8(R_V0, spr_off, R_T0);
				e.sb(R_V0, SPR_OPENBUS, R_S6);
			}
			else
			{
				emit_spr_r16(R_V0, spr_off, R_T0, false);
				e.srl(R_T0, R_V0, 8);
				e.sb(R_T0, SPR_OPENBUS, R_S6);
			}
		}
		else if (is8)
		{
			emit_read8_gen();
			e.sb(R_V0, SPR_OPENBUS, R_S6);
		}
		else
		{
			emit_read16_gen(wrap);
			e.srl(R_T0, R_V0, 8);
			e.sb(R_T0, SPR_OPENBUS, R_S6);
		}
		emit_alu(op, is8);
		return true;
	}

	/* Memory store helper (src_reg: R_S2/R_S3/R_S4/R_ZERO). */
	bool emit_mem_store(AddrMode am, int src_reg, bool is8, int wrap_override = -1)
	{
		MemKind mk;
		uint16 spr_off;
		int wrap;
		if (!emit_addr(am, 2, mk, spr_off, wrap))
			return false;
		if (wrap_override >= 0)
			wrap = wrap_override;
		if (mk == MK_SPR_CONST)
		{
			if (is8)
			{
				if (src_reg == R_ZERO)
				{
					e.sb(R_ZERO, SPR_OPENBUS, R_S6);
					emit_spr_w8(R_ZERO, spr_off, R_S6);
				}
				else
				{
					e.andi(R_A1, src_reg, 0xFF);
					e.sb(R_A1, SPR_OPENBUS, R_S6);
					emit_spr_w8(R_A1, spr_off, R_S6);
				}
			}
			else
			{
				if (src_reg == R_ZERO)
					e.sb(R_ZERO, SPR_OPENBUS, R_S6);
				else
				{
					e.srl(R_T0, src_reg, 8);
					e.sb(R_T0, SPR_OPENBUS, R_S6);
				}
				emit_spr_w16(src_reg, spr_off, R_S6, true);
			}
		}
		else if (mk == MK_SPR_X || mk == MK_SPR_Y)
		{
			e.addu(R_T0, R_S6, mk == MK_SPR_X ? R_S3 : R_S4);
			if (is8)
			{
				if (src_reg == R_ZERO)
				{
					e.sb(R_ZERO, SPR_OPENBUS, R_S6);
					emit_spr_w8(R_ZERO, spr_off, R_T0);
				}
				else
				{
					e.andi(R_A1, src_reg, 0xFF);
					e.sb(R_A1, SPR_OPENBUS, R_S6);
					emit_spr_w8(R_A1, spr_off, R_T0);
				}
			}
			else
			{
				if (src_reg == R_ZERO)
					e.sb(R_ZERO, SPR_OPENBUS, R_S6);
				else
				{
					e.srl(R_T2, src_reg, 8);
					e.sb(R_T2, SPR_OPENBUS, R_S6);
				}
				emit_spr_w16(src_reg, spr_off, R_T0, false);
			}
		}
		else if (is8)
		{
			e.andi(R_A1, src_reg, 0xFF);
			e.sb(R_A1, SPR_OPENBUS, R_S6);
			emit_write8_gen(pc);
		}
		else
		{
			e.move(R_A1, src_reg);
			e.srl(R_T0, src_reg, 8);
			e.sb(R_T0, SPR_OPENBUS, R_S6);
			emit_write16_gen(pc, wrap); /* WRITE_01 = 0 */
		}
		return true;
	}

	/* Memory RMW helper (INC/DEC/ASL/LSR/ROL/ROR/TSB/TRB). */
	enum RmwOp { RMW_ASL, RMW_LSR, RMW_ROL, RMW_ROR, RMW_INC, RMW_DEC, RMW_TSB, RMW_TRB };

	bool emit_mem_rmw(AddrMode am, RmwOp op, bool is8, int wrap_override = -1)
	{
		MemKind mk;
		uint16 spr_off;
		int wrap;
		if (!emit_addr(am, 3, mk, spr_off, wrap))
			return false;
		if (wrap_override >= 0)
			wrap = wrap_override;

		if (mk == MK_SPR_CONST)
		{
			if (is8) emit_spr_r8(R_V0, spr_off, R_S6);
			else     emit_spr_r16(R_V0, spr_off, R_S6, true);
		}
		else if (mk == MK_SPR_X || mk == MK_SPR_Y)
		{
			e.addu(R_T6, R_S6, mk == MK_SPR_X ? R_S3 : R_S4);
			if (is8) emit_spr_r8(R_V0, spr_off, R_T6);
			else     emit_spr_r16(R_V0, spr_off, R_T6, false);
		}
		else
		{
			e.move(R_T6, R_A0); /* save effective address across read */
			if (is8) emit_read8_gen();
			else     emit_read16_gen(wrap);
		}

		switch (op)
		{
		case RMW_ASL:
			e.srl(R_T0, R_V0, is8 ? 7 : 15);
			e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
			e.sll(R_A1, R_V0, 1);
			e.andi(R_A1, R_A1, is8 ? 0xFF : 0xFFFF);
			if (is8) set_zn8(R_A1); else set_zn16(R_A1);
			break;
		case RMW_LSR:
			e.andi(R_T0, R_V0, 1);
			e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
			e.srl(R_A1, R_V0, 1);
			if (is8) set_zn8(R_A1); else set_zn16(R_A1);
			break;
		case RMW_ROL:
			e.lbu(R_T1, SPR_ICPU(_Carry), R_S6);
			e.srl(R_T0, R_V0, is8 ? 7 : 15);
			e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
			e.sll(R_A1, R_V0, 1);
			e.or_(R_A1, R_A1, R_T1);
			e.andi(R_A1, R_A1, is8 ? 0xFF : 0xFFFF);
			if (is8) set_zn8(R_A1); else set_zn16(R_A1);
			break;
		case RMW_ROR:
			e.lbu(R_T1, SPR_ICPU(_Carry), R_S6);
			e.andi(R_T0, R_V0, 1);
			e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
			e.srl(R_A1, R_V0, 1);
			e.sll(R_T1, R_T1, is8 ? 7 : 15);
			e.or_(R_A1, R_A1, R_T1);
			if (is8) set_zn8(R_A1); else set_zn16(R_A1);
			break;
		case RMW_INC:
			e.addiu(R_A1, R_V0, 1);
			e.andi(R_A1, R_A1, is8 ? 0xFF : 0xFFFF);
			if (is8) set_zn8(R_A1); else set_zn16(R_A1);
			break;
		case RMW_DEC:
			e.addiu(R_A1, R_V0, -1);
			e.andi(R_A1, R_A1, is8 ? 0xFF : 0xFFFF);
			if (is8) set_zn8(R_A1); else set_zn16(R_A1);
			break;
		case RMW_TSB:
			if (is8)
			{
				e.and_(R_T0, R_V0, R_S2);
				e.andi(R_T0, R_T0, 0xFF);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
				e.or_(R_A1, R_V0, R_S2);
				e.andi(R_A1, R_A1, 0xFF);
			}
			else
			{
				e.and_(R_T0, R_V0, R_S2);
				e.sltu(R_T0, R_ZERO, R_T0);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
				e.or_(R_A1, R_V0, R_S2);
			}
			break;
		case RMW_TRB:
			if (is8)
			{
				e.and_(R_T0, R_V0, R_S2);
				e.andi(R_T0, R_T0, 0xFF);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
				e.nor(R_T0, R_S2, R_ZERO);
				e.and_(R_A1, R_V0, R_T0);
				e.andi(R_A1, R_A1, 0xFF);
			}
			else
			{
				e.and_(R_T0, R_V0, R_S2);
				e.sltu(R_T0, R_ZERO, R_T0);
				e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
				e.nor(R_T0, R_S2, R_ZERO);
				e.and_(R_A1, R_V0, R_T0);
				e.andi(R_A1, R_A1, 0xFFFF);
			}
			break;
		}
		pending_cyc += ONE_CYCLE;
		max_cyc += ONE_CYCLE;
		e.sb(R_A1, SPR_OPENBUS, R_S6); /* low byte of result */

		if (mk == MK_SPR_CONST)
		{
			if (is8) emit_spr_w8(R_A1, spr_off, R_S6);
			else     emit_spr_w16(R_A1, spr_off, R_S6, true);
		}
		else if (mk == MK_SPR_X || mk == MK_SPR_Y)
		{
			if (is8) emit_spr_w8(R_A1, spr_off, R_T6);
			else     emit_spr_w16(R_A1, spr_off, R_T6, false);
		}
		else
		{
			e.move(R_A0, R_T6);
			if (is8) emit_write8_gen(pc);
			else     emit_write16_gen(pc, wrap | 4); /* WRITE_10 = 4 */
		}
		return true;
	}

	/* If Low-WRAM JIT is active, guard direct Scratchpad stack pushes against
	 * overwriting an armed 32-byte Low-WRAM code bit (0 insns when inactive). */
	void emit_stack_smc_guard(int lo_reg, int hi_reg, uint16 insn_pc, int save_pend)
	{
		if (!low_wram_code_armed)
			return;
		e.srl(R_T1, lo_reg, 8);
		e.addu(R_T1, R_S6, R_T1);
		e.lbu(R_AT, SPR_LOW_WCODE, R_T1);
		e.srl(R_T1, lo_reg, 5);
		e.andi(R_T1, R_T1, 7);
		e.srlv(R_AT, R_AT, R_T1);
		if (hi_reg != lo_reg)
		{
			e.srl(R_T2, hi_reg, 8);
			e.addu(R_T2, R_S6, R_T2);
			e.lbu(R_T1, SPR_LOW_WCODE, R_T2);
			e.srl(R_T2, hi_reg, 5);
			e.andi(R_T2, R_T2, 7);
			e.srlv(R_T1, R_T1, R_T2);
			e.or_(R_AT, R_AT, R_T1);
		}
		e.andi(R_AT, R_AT, 1);
		uint32 *br_ok = e.beqz(R_AT);
		e.nop();
		emit_bail_at(insn_pc, save_pend);
		e.patch_br(br_ok);
	}

	/* Inline Low-WRAM stack push/pull helpers; bail to interpreter if stack
	 * leaves [2, 0x1FFE] (rare/never in normal SNES games). */
	void emit_push8(int val_reg, uint16 insn_pc, int save_pend, int extra_cyc)
	{
		e.sltiu(R_AT, R_S5, 0x2000);
		uint32 *br_ok = e.bnez(R_AT);
		e.nop();
		emit_bail_at(insn_pc, save_pend);
		e.patch_br(br_ok);
		emit_stack_smc_guard(R_S5, R_S5, insn_pc, save_pend);
		e.addu(R_T0, R_S6, R_S5);
		e.sb(val_reg, SPR_WRAM, R_T0);
		e.addiu(R_S5, R_S5, -1);
		e.andi(R_S5, R_S5, 0xFFFF);
		pending_cyc += extra_cyc + SLOW_ONE_CYCLE;
		max_cyc += extra_cyc + SLOW_ONE_CYCLE;
	}

	void emit_push16(int val_reg, uint16 insn_pc, int save_pend, int extra_cyc)
	{
		e.addiu(R_T0, R_S5, -1);
		e.andi(R_T0, R_T0, 0xFFFF);
		e.sltiu(R_AT, R_T0, 0x1FFF);
		uint32 *br_ok = e.bnez(R_AT);
		e.nop();
		emit_bail_at(insn_pc, save_pend);
		e.patch_br(br_ok);
		emit_stack_smc_guard(R_T0, R_S5, insn_pc, save_pend);
		e.addu(R_T1, R_S6, R_T0);
		e.sb(val_reg, SPR_WRAM, R_T1);
		e.srl(R_T2, val_reg, 8);
		e.sb(R_T2, SPR_WRAM + 1, R_T1);
		e.addiu(R_S5, R_S5, -2);
		e.andi(R_S5, R_S5, 0xFFFF);
		pending_cyc += extra_cyc + SLOW_ONE_CYCLE * 2;
		max_cyc += extra_cyc + SLOW_ONE_CYCLE * 2;
	}

	void emit_pull8(int dst_reg, uint16 insn_pc, int save_pend, int extra_cyc)
	{
		e.addiu(R_T0, R_S5, 1);
		e.andi(R_T0, R_T0, 0xFFFF);
		e.sltiu(R_AT, R_T0, 0x2000);
		uint32 *br_ok = e.bnez(R_AT);
		e.nop();
		emit_bail_at(insn_pc, save_pend);
		e.patch_br(br_ok);
		e.move(R_S5, R_T0);
		e.addu(R_T1, R_S6, R_S5);
		e.lbu(dst_reg, SPR_WRAM, R_T1);
		pending_cyc += extra_cyc + SLOW_ONE_CYCLE;
		max_cyc += extra_cyc + SLOW_ONE_CYCLE;
	}

	void emit_pull16(int dst_reg, uint16 insn_pc, int save_pend, int extra_cyc)
	{
		e.addiu(R_T0, R_S5, 1);
		e.andi(R_T0, R_T0, 0xFFFF);
		e.sltiu(R_AT, R_T0, 0x1FFF);
		uint32 *br_ok = e.bnez(R_AT);
		e.nop();
		emit_bail_at(insn_pc, save_pend);
		e.patch_br(br_ok);
		e.addu(R_T1, R_S6, R_T0);
		e.lbu(dst_reg, SPR_WRAM, R_T1);
		e.lbu(R_T2, SPR_WRAM + 1, R_T1);
		e.sll(R_T2, R_T2, 8);
		e.or_(dst_reg, dst_reg, R_T2);
		e.addiu(R_S5, R_S5, 2);
		e.andi(R_S5, R_S5, 0xFFFF);
		pending_cyc += extra_cyc + SLOW_ONE_CYCLE * 2;
		max_cyc += extra_cyc + SLOW_ONE_CYCLE * 2;
	}

	/* Conditional relative branch (BPL/BMI/BVC/BVS/BCC/BCS/BNE/BEQ).
	 * Compiles as an extended-basic-block guard: fallthrough continues straight
	 * inline without flushing cycles or splitting the block, while taken edges
	 * jump to compact out-of-line direct-link stubs at the end of the block. */
	bool emit_cond_branch(uint8 op, uint16 insn_pc)
	{
		if (!has_bytes(1))
			return false;
		int8 disp = (int8)rd8(0);
		uint16 after = (uint16)(pc + 1);
		uint16 target = (uint16)((int16)after + disp);
		if (target < after && (uint16)(after - target) <= 12 && is_idle_candidate(target, insn_pc))
			return false;

		pc = after;
		pending_cyc += mem_speed;
		max_cyc += mem_speed;
		if (max_cyc + ONE_CYCLE > max_taken_cyc)
			max_taken_cyc = max_cyc + ONE_CYCLE;
		e.li16(R_T0, (uint8)disp);
		e.sb(R_T0, SPR_OPENBUS, R_S6);

		uint32 *br_taken = NULL;
		switch (op)
		{
		case 0x10: /* BPL: !CheckNegative() */
			e.lbu(R_T0, SPR_ICPU(_Negative), R_S6);
			e.andi(R_T0, R_T0, 0x80);
			br_taken = e.beqz(R_T0);
			break;
		case 0x30: /* BMI: CheckNegative() */
			e.lbu(R_T0, SPR_ICPU(_Negative), R_S6);
			e.andi(R_T0, R_T0, 0x80);
			br_taken = e.bnez(R_T0);
			break;
		case 0x50: /* BVC: !CheckOverflow() */
			e.lbu(R_T0, SPR_ICPU(_Overflow), R_S6);
			br_taken = e.beqz(R_T0);
			break;
		case 0x70: /* BVS: CheckOverflow() */
			e.lbu(R_T0, SPR_ICPU(_Overflow), R_S6);
			br_taken = e.bnez(R_T0);
			break;
		case 0x90: /* BCC: !CheckCarry() */
			e.lbu(R_T0, SPR_ICPU(_Carry), R_S6);
			br_taken = e.beqz(R_T0);
			break;
		case 0xB0: /* BCS: CheckCarry() */
			e.lbu(R_T0, SPR_ICPU(_Carry), R_S6);
			br_taken = e.bnez(R_T0);
			break;
		case 0xD0: /* BNE: !CheckZero() -> _Zero != 0 */
			e.lbu(R_T0, SPR_ICPU(_Zero), R_S6);
			br_taken = e.bnez(R_T0);
			break;
		case 0xF0: /* BEQ: CheckZero() -> _Zero == 0 */
			e.lbu(R_T0, SPR_ICPU(_Zero), R_S6);
			br_taken = e.beqz(R_T0);
			break;
		}
		e.nop();
		TakenStub &st = stubs[num_stubs++];
		st.br_insn = br_taken;
		st.target_pc = target;
		st.pending_cyc_taken = pending_cyc + ONE_CYCLE;
		st.key_hi = cur_key_hi();
		return true;
	}
};

/* Compile one extended basic block starting at current Registers.PBPC (native
 * mode, ROM block). Inserts into the 4-way block table + L0 cache and returns. */
static const JitEntry *compile_block(uint32 tag, uint32 key_hi)
{
	{
		uint32 pbpc = ICPU.ShiftedPB | Registers.PCw;
		uint32 entry_blk = (pbpc >> MEMMAP_SHIFT) & 0xFFFu;
		if (jit_is_low_wram_blk(entry_blk))
		{
			uint32 a13 = Registers.PCw & 0x1FFFu;
			/* Never compile page 0 ($0000-$00FF: direct page) or a quarantined 1 KB page. */
			if (a13 < 0x0100u || wram_page_quarantined[a13 >> 10])
				return NULL;
			/* First Low-WRAM block compiled for this ROM: arm stack SMC guards
			 * and reset existing blocks once so every push checks SPR_WRAM_CODE. */
			if (!low_wram_code_armed)
			{
				low_wram_code_armed = true;
				ps2_jit_reset();
			}
		}
		else if ((pbpc >> 17) == 0x3Fu && wram_page_quarantined[(pbpc >> 10) & 0x7Fu])
		{
			return NULL;
		}
	}

	if (jit_used + 2048 > JIT_CODE_WORDS)
		ps2_jit_reset();

	if (!jit_exit_stub || (jit_code + jit_used) - jit_exit_stub > 16384)
	{
		uint32 *stub = jit_code + jit_used;
		Emit se = { stub, stub, stub + 4, false };
		se.j((const void *)ps2_jit_exit_pcw_lim);
		se.nop();
		se.nop();
		se.nop();
		jit_exit_stub = stub;
		jit_used += 4;
	}

	JitCtx c;
	c.e.base = jit_code + jit_used;
	c.e.p = c.e.base;
	c.e.end = jit_code + JIT_CODE_WORDS;
	c.e.overflow = false;
	c.rom_block = CPU.PCBase;
	c.shifted_pb = ICPU.ShiftedPB;
	c.entry_tag = tag;
	c.entry_key_hi = key_hi;
	c.pc = Registers.PCw;
	c.m8 = CheckMemory() != 0;
	c.x8 = CheckIndex() != 0;
	c.fast_rom = (CPU.MemSpeed == ONE_CYCLE);
	c.dl_nz = (Registers.DL != 0);
	c.dec = CheckDecimal() != 0;
	c.d_zero = (Registers.D.W == 0);
	c.mem_speed = CPU.MemSpeed;
	c.pending_cyc = 0;
	c.max_cyc = 0;
	c.max_taken_cyc = 0;
	c.num_stubs = 0;

	int insns = 0;
	bool ended = false;
	bool must_exit = false;

	while (insns < JIT_MAX_INSNS && !ended && c.max_cyc < JIT_MAX_BLOCK_CYC)
	{
		if (!c.has_bytes(4))
		{
			must_exit = true;
			break; /* stay clear of 4 KB block-end SlowOp boundary */
		}

		uint16 insn_pc = c.pc;
		uint32 *save_p = c.e.pos();
		int save_pending = c.pending_cyc;
		int save_max = c.max_cyc;
		int save_max_taken = c.max_taken_cyc;
		int save_stubs = c.num_stubs;
		bool save_m8 = c.m8, save_x8 = c.x8, save_dec = c.dec;

		uint8 op = c.rd8(0);
		c.pc++;
		c.pending_cyc += c.mem_speed;
		c.max_cyc += c.mem_speed;

		bool ok = true;
		switch (op)
		{
		/* ---- Implied / Flag / Register ops ---- */
		case 0xEA: /* NOP */
			c.pending_cyc += ONE_CYCLE;
			c.max_cyc += ONE_CYCLE;
			break;
		case 0x18: /* CLC */
			c.e.sb(R_ZERO, SPR_ICPU(_Carry), R_S6);
			c.pending_cyc += ONE_CYCLE;
			c.max_cyc += ONE_CYCLE;
			break;
		case 0x38: /* SEC */
			c.e.li16(R_T0, 1);
			c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
			c.pending_cyc += ONE_CYCLE;
			c.max_cyc += ONE_CYCLE;
			break;
		case 0xB8: /* CLV */
			c.e.sb(R_ZERO, SPR_ICPU(_Overflow), R_S6);
			c.pending_cyc += ONE_CYCLE;
			c.max_cyc += ONE_CYCLE;
			break;
		case 0xD8: /* CLD */
			c.e.lbu(R_T0, SPR_REG(P), R_S6);
			c.e.andi(R_T0, R_T0, ~Decimal & 0xFF);
			c.e.sb(R_T0, SPR_REG(P), R_S6);
			c.dec = false;
			c.pending_cyc += ONE_CYCLE;
			c.max_cyc += ONE_CYCLE;
			break;
		case 0xF8: /* SED */
			c.e.lbu(R_T0, SPR_REG(P), R_S6);
			c.e.ori(R_T0, R_T0, Decimal);
			c.e.sb(R_T0, SPR_REG(P), R_S6);
			c.dec = true;
			c.pending_cyc += ONE_CYCLE;
			c.max_cyc += ONE_CYCLE;
			break;
		case 0xEB: /* XBA */
			c.e.srl(R_T0, R_S2, 8);
			c.e.sll(R_T1, R_S2, 8);
			c.e.andi(R_T1, R_T1, 0xFF00);
			c.e.or_(R_S2, R_T1, R_T0);
			c.set_zn8(R_T0);
			c.pending_cyc += TWO_CYCLES;
			c.max_cyc += TWO_CYCLES;
			break;
		case 0xAA: /* TAX */
			if (c.x8) { c.e.andi(R_S3, R_S2, 0xFF); c.set_zn8(R_S3); }
			else      { c.e.move(R_S3, R_S2); c.set_zn16(R_S3); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0xA8: /* TAY */
			if (c.x8) { c.e.andi(R_S4, R_S2, 0xFF); c.set_zn8(R_S4); }
			else      { c.e.move(R_S4, R_S2); c.set_zn16(R_S4); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x8A: /* TXA */
			if (c.m8) { c.e.andi(R_T0, R_S3, 0xFF); c.set_al(R_T0); c.set_zn8(R_T0); }
			else      { c.e.move(R_S2, R_S3); c.set_zn16(R_S2); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x98: /* TYA */
			if (c.m8) { c.e.andi(R_T0, R_S4, 0xFF); c.set_al(R_T0); c.set_zn8(R_T0); }
			else      { c.e.move(R_S2, R_S4); c.set_zn16(R_S2); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x9B: /* TXY */
			c.e.move(R_S4, R_S3);
			if (c.x8) c.set_zn8(R_S4); else c.set_zn16(R_S4);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0xBB: /* TYX */
			c.e.move(R_S3, R_S4);
			if (c.x8) c.set_zn8(R_S3); else c.set_zn16(R_S3);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0xBA: /* TSX */
			if (c.x8) { c.e.andi(R_S3, R_S5, 0xFF); c.set_zn8(R_S3); }
			else      { c.e.move(R_S3, R_S5); c.set_zn16(R_S3); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x9A: /* TXS */
			c.e.move(R_S5, R_S3);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x5B: /* TCD */
			c.e.move(R_S7, R_S2);
			c.set_zn16(R_S7);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain_d);
			c.e.li16(R_A0, c.pc);
			ended = true;
			break;
		case 0x7B: /* TDC */
			c.e.move(R_S2, R_S7);
			c.set_zn16(R_S2);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x1B: /* TCS */
			c.e.move(R_S5, R_S2);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x3B: /* TSC */
			c.e.move(R_S2, R_S5);
			c.set_zn16(R_S2);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0xE8: /* INX */
			c.e.addiu(R_S3, R_S3, 1);
			c.e.andi(R_S3, R_S3, c.x8 ? 0xFF : 0xFFFF);
			if (c.x8) c.set_zn8(R_S3); else c.set_zn16(R_S3);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0xCA: /* DEX */
			c.e.addiu(R_S3, R_S3, -1);
			c.e.andi(R_S3, R_S3, c.x8 ? 0xFF : 0xFFFF);
			if (c.x8) c.set_zn8(R_S3); else c.set_zn16(R_S3);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0xC8: /* INY */
			c.e.addiu(R_S4, R_S4, 1);
			c.e.andi(R_S4, R_S4, c.x8 ? 0xFF : 0xFFFF);
			if (c.x8) c.set_zn8(R_S4); else c.set_zn16(R_S4);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x88: /* DEY */
			c.e.addiu(R_S4, R_S4, -1);
			c.e.andi(R_S4, R_S4, c.x8 ? 0xFF : 0xFFFF);
			if (c.x8) c.set_zn8(R_S4); else c.set_zn16(R_S4);
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x1A: /* INC A */
			if (c.m8) { c.e.addiu(R_T0, R_S2, 1); c.e.andi(R_T0, R_T0, 0xFF); c.set_al(R_T0); c.set_zn8(R_T0); }
			else      { c.e.addiu(R_S2, R_S2, 1); c.e.andi(R_S2, R_S2, 0xFFFF); c.set_zn16(R_S2); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x3A: /* DEC A */
			if (c.m8) { c.e.addiu(R_T0, R_S2, -1); c.e.andi(R_T0, R_T0, 0xFF); c.set_al(R_T0); c.set_zn8(R_T0); }
			else      { c.e.addiu(R_S2, R_S2, -1); c.e.andi(R_S2, R_S2, 0xFFFF); c.set_zn16(R_S2); }
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x0A: /* ASL A */
			if (c.m8)
			{
				c.e.srl(R_T0, R_S2, 7); c.e.andi(R_T0, R_T0, 1); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.sll(R_T0, R_S2, 1); c.e.andi(R_T0, R_T0, 0xFF); c.set_al(R_T0); c.set_zn8(R_T0);
			}
			else
			{
				c.e.srl(R_T0, R_S2, 15); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.sll(R_S2, R_S2, 1); c.e.andi(R_S2, R_S2, 0xFFFF); c.set_zn16(R_S2);
			}
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x4A: /* LSR A */
			if (c.m8)
			{
				c.e.andi(R_T0, R_S2, 1); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.andi(R_T0, R_S2, 0xFF); c.e.srl(R_T0, R_T0, 1); c.set_al(R_T0); c.set_zn8(R_T0);
			}
			else
			{
				c.e.andi(R_T0, R_S2, 1); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.srl(R_S2, R_S2, 1); c.set_zn16(R_S2);
			}
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x2A: /* ROL A */
			c.e.lbu(R_T1, SPR_ICPU(_Carry), R_S6);
			if (c.m8)
			{
				c.e.srl(R_T0, R_S2, 7); c.e.andi(R_T0, R_T0, 1); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.sll(R_T0, R_S2, 1); c.e.or_(R_T0, R_T0, R_T1); c.e.andi(R_T0, R_T0, 0xFF);
				c.set_al(R_T0); c.set_zn8(R_T0);
			}
			else
			{
				c.e.srl(R_T0, R_S2, 15); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.sll(R_S2, R_S2, 1); c.e.or_(R_S2, R_S2, R_T1); c.e.andi(R_S2, R_S2, 0xFFFF);
				c.set_zn16(R_S2);
			}
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;
		case 0x6A: /* ROR A */
			c.e.lbu(R_T1, SPR_ICPU(_Carry), R_S6);
			if (c.m8)
			{
				c.e.andi(R_T0, R_S2, 1); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.andi(R_T0, R_S2, 0xFF); c.e.srl(R_T0, R_T0, 1);
				c.e.sll(R_T1, R_T1, 7); c.e.or_(R_T0, R_T0, R_T1);
				c.set_al(R_T0); c.set_zn8(R_T0);
			}
			else
			{
				c.e.andi(R_T0, R_S2, 1); c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
				c.e.srl(R_S2, R_S2, 1); c.e.sll(R_T1, R_T1, 15); c.e.or_(R_S2, R_S2, R_T1);
				c.set_zn16(R_S2);
			}
			c.pending_cyc += ONE_CYCLE; c.max_cyc += ONE_CYCLE;
			break;

		/* ---- Immediate ALU / Loads ---- */
		case 0xA9: case 0x09: case 0x29: case 0x49: case 0x69: case 0xC9: case 0xE9: case 0x89:
		{
			if ((op == 0x69 || op == 0xE9) && c.dec) { ok = false; break; }
			int n = c.m8 ? 1 : 2;
			uint32 v = c.m8 ? c.rd8(0) : c.rd16(0);
			c.pc += n;
			c.pending_cyc += c.mem_speed * n;
			c.max_cyc += c.mem_speed * n;
			c.e.li16(R_V0, v);
			c.e.li16(R_T0, c.m8 ? v : (v >> 8));
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			JitCtx::AluOp aop = op == 0xA9 ? JitCtx::ALU_LDA :
					    op == 0x09 ? JitCtx::ALU_ORA :
					    op == 0x29 ? JitCtx::ALU_AND :
					    op == 0x49 ? JitCtx::ALU_EOR :
					    op == 0x69 ? JitCtx::ALU_ADC :
					    op == 0xC9 ? JitCtx::ALU_CMP :
					    op == 0xE9 ? JitCtx::ALU_SBC : JitCtx::ALU_BIT_IMM;
			c.emit_alu(aop, c.m8);
			break;
		}
		case 0xA2: case 0xA0: case 0xE0: case 0xC0: /* LDX/LDY/CPX/CPY #imm */
		{
			int n = c.x8 ? 1 : 2;
			uint32 v = c.x8 ? c.rd8(0) : c.rd16(0);
			c.pc += n;
			c.pending_cyc += c.mem_speed * n;
			c.max_cyc += c.mem_speed * n;
			c.e.li16(R_V0, v);
			c.e.li16(R_T0, c.x8 ? v : (v >> 8));
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			JitCtx::AluOp aop = op == 0xA2 ? JitCtx::ALU_LDX :
					    op == 0xA0 ? JitCtx::ALU_LDY :
					    op == 0xE0 ? JitCtx::ALU_CPX : JitCtx::ALU_CPY;
			c.emit_alu(aop, c.x8);
			break;
		}

		/* ---- LDA / ORA / AND / EOR / ADC / SBC / CMP memory modes ---- */
		#define MEM_ALU_GROUP(base, aop) \
			case (base) + 0x01: ok = c.emit_mem_alu(JitCtx::AM_DPX_IND, aop, c.m8); break; \
			case (base) + 0x03: ok = c.emit_mem_alu(JitCtx::AM_SR, aop, c.m8); break; \
			case (base) + 0x05: ok = c.emit_mem_alu(JitCtx::AM_DP, aop, c.m8); break; \
			case (base) + 0x07: ok = c.emit_mem_alu(JitCtx::AM_DP_IND_L, aop, c.m8); break; \
			case (base) + 0x0D: ok = c.emit_mem_alu(JitCtx::AM_ABS, aop, c.m8); break; \
			case (base) + 0x0F: ok = c.emit_mem_alu(JitCtx::AM_LONG, aop, c.m8); break; \
			case (base) + 0x11: ok = c.emit_mem_alu(JitCtx::AM_DP_IND_Y, aop, c.m8); break; \
			case (base) + 0x12: ok = c.emit_mem_alu(JitCtx::AM_DP_IND, aop, c.m8); break; \
			case (base) + 0x13: ok = c.emit_mem_alu(JitCtx::AM_SR_IND_Y, aop, c.m8); break; \
			case (base) + 0x15: ok = c.emit_mem_alu(JitCtx::AM_DPX, aop, c.m8); break; \
			case (base) + 0x17: ok = c.emit_mem_alu(JitCtx::AM_DP_IND_L_Y, aop, c.m8); break; \
			case (base) + 0x19: ok = c.emit_mem_alu(JitCtx::AM_ABSY, aop, c.m8); break; \
			case (base) + 0x1D: ok = c.emit_mem_alu(JitCtx::AM_ABSX, aop, c.m8); break; \
			case (base) + 0x1F: ok = c.emit_mem_alu(JitCtx::AM_LONGX, aop, c.m8); break;

		MEM_ALU_GROUP(0xA0, JitCtx::ALU_LDA)
		MEM_ALU_GROUP(0x00, JitCtx::ALU_ORA)
		MEM_ALU_GROUP(0x20, JitCtx::ALU_AND)
		MEM_ALU_GROUP(0x40, JitCtx::ALU_EOR)
		MEM_ALU_GROUP(0xC0, JitCtx::ALU_CMP)
		#undef MEM_ALU_GROUP

		case 0x61: case 0x63: case 0x65: case 0x67: case 0x6D: case 0x6F:
		case 0x71: case 0x72: case 0x73: case 0x75: case 0x77: case 0x79: case 0x7D: case 0x7F:
		case 0xE1: case 0xE3: case 0xE5: case 0xE7: case 0xED: case 0xEF:
		case 0xF1: case 0xF2: case 0xF3: case 0xF5: case 0xF7: case 0xF9: case 0xFD: case 0xFF:
		{
			if (c.dec) { ok = false; break; }
			JitCtx::AluOp aop = (op < 0x80) ? JitCtx::ALU_ADC : JitCtx::ALU_SBC;
			uint8 lo = op & 0x1F;
			JitCtx::AddrMode am = lo == 0x01 ? JitCtx::AM_DPX_IND :
					      lo == 0x03 ? JitCtx::AM_SR :
					      lo == 0x05 ? JitCtx::AM_DP :
					      lo == 0x07 ? JitCtx::AM_DP_IND_L :
					      lo == 0x0D ? JitCtx::AM_ABS :
					      lo == 0x0F ? JitCtx::AM_LONG :
					      lo == 0x11 ? JitCtx::AM_DP_IND_Y :
					      lo == 0x12 ? JitCtx::AM_DP_IND :
					      lo == 0x13 ? JitCtx::AM_SR_IND_Y :
					      lo == 0x15 ? JitCtx::AM_DPX :
					      lo == 0x17 ? JitCtx::AM_DP_IND_L_Y :
					      lo == 0x19 ? JitCtx::AM_ABSY :
					      lo == 0x1D ? JitCtx::AM_ABSX : JitCtx::AM_LONGX;
			ok = c.emit_mem_alu(am, aop, c.m8);
			break;
		}

		/* ---- LDX / LDY / CPX / CPY / BIT memory modes ---- */
		case 0xA6: ok = c.emit_mem_alu(JitCtx::AM_DP, JitCtx::ALU_LDX, c.x8); break;
		case 0xB6: ok = c.emit_mem_alu(JitCtx::AM_DPY, JitCtx::ALU_LDX, c.x8); break;
		case 0xAE: ok = c.emit_mem_alu(JitCtx::AM_ABS, JitCtx::ALU_LDX, c.x8, WRAP_BANK); break;
		case 0xBE: ok = c.emit_mem_alu(JitCtx::AM_ABSY, JitCtx::ALU_LDX, c.x8, WRAP_BANK); break;

		case 0xA4: ok = c.emit_mem_alu(JitCtx::AM_DP, JitCtx::ALU_LDY, c.x8); break;
		case 0xB4: ok = c.emit_mem_alu(JitCtx::AM_DPX, JitCtx::ALU_LDY, c.x8); break;
		case 0xAC: ok = c.emit_mem_alu(JitCtx::AM_ABS, JitCtx::ALU_LDY, c.x8, WRAP_BANK); break;
		case 0xBC: ok = c.emit_mem_alu(JitCtx::AM_ABSX, JitCtx::ALU_LDY, c.x8, WRAP_BANK); break;

		case 0xE4: ok = c.emit_mem_alu(JitCtx::AM_DP, JitCtx::ALU_CPX, c.x8); break;
		case 0xEC: ok = c.emit_mem_alu(JitCtx::AM_ABS, JitCtx::ALU_CPX, c.x8); break;
		case 0xC4: ok = c.emit_mem_alu(JitCtx::AM_DP, JitCtx::ALU_CPY, c.x8); break;
		case 0xCC: ok = c.emit_mem_alu(JitCtx::AM_ABS, JitCtx::ALU_CPY, c.x8); break;

		case 0x24: ok = c.emit_mem_alu(JitCtx::AM_DP, JitCtx::ALU_BIT, c.m8); break;
		case 0x34: ok = c.emit_mem_alu(JitCtx::AM_DPX, JitCtx::ALU_BIT, c.m8); break;
		case 0x2C: ok = c.emit_mem_alu(JitCtx::AM_ABS, JitCtx::ALU_BIT, c.m8); break;
		case 0x3C: ok = c.emit_mem_alu(JitCtx::AM_ABSX, JitCtx::ALU_BIT, c.m8); break;

		/* ---- STA / STX / STY / STZ ---- */
		case 0x81: ok = c.emit_mem_store(JitCtx::AM_DPX_IND, R_S2, c.m8); break;
		case 0x83: ok = c.emit_mem_store(JitCtx::AM_SR, R_S2, c.m8); break;
		case 0x85: ok = c.emit_mem_store(JitCtx::AM_DP, R_S2, c.m8); break;
		case 0x87: ok = c.emit_mem_store(JitCtx::AM_DP_IND_L, R_S2, c.m8); break;
		case 0x8D: ok = c.emit_mem_store(JitCtx::AM_ABS, R_S2, c.m8); break;
		case 0x8F: ok = c.emit_mem_store(JitCtx::AM_LONG, R_S2, c.m8); break;
		case 0x91: ok = c.emit_mem_store(JitCtx::AM_DP_IND_Y, R_S2, c.m8); break;
		case 0x92: ok = c.emit_mem_store(JitCtx::AM_DP_IND, R_S2, c.m8); break;
		case 0x93: ok = c.emit_mem_store(JitCtx::AM_SR_IND_Y, R_S2, c.m8); break;
		case 0x95: ok = c.emit_mem_store(JitCtx::AM_DPX, R_S2, c.m8); break;
		case 0x97: ok = c.emit_mem_store(JitCtx::AM_DP_IND_L_Y, R_S2, c.m8); break;
		case 0x99: ok = c.emit_mem_store(JitCtx::AM_ABSY, R_S2, c.m8); break;
		case 0x9D: ok = c.emit_mem_store(JitCtx::AM_ABSX, R_S2, c.m8); break;
		case 0x9F: ok = c.emit_mem_store(JitCtx::AM_LONGX, R_S2, c.m8); break;

		case 0x86: ok = c.emit_mem_store(JitCtx::AM_DP, R_S3, c.x8); break;
		case 0x96: ok = c.emit_mem_store(JitCtx::AM_DPY, R_S3, c.x8); break;
		case 0x8E: ok = c.emit_mem_store(JitCtx::AM_ABS, R_S3, c.x8, WRAP_BANK); break;

		case 0x84: ok = c.emit_mem_store(JitCtx::AM_DP, R_S4, c.x8); break;
		case 0x94: ok = c.emit_mem_store(JitCtx::AM_DPX, R_S4, c.x8); break;
		case 0x8C: ok = c.emit_mem_store(JitCtx::AM_ABS, R_S4, c.x8, WRAP_BANK); break;

		case 0x64: ok = c.emit_mem_store(JitCtx::AM_DP, R_ZERO, c.m8); break;
		case 0x74: ok = c.emit_mem_store(JitCtx::AM_DPX, R_ZERO, c.m8); break;
		case 0x9C: ok = c.emit_mem_store(JitCtx::AM_ABS, R_ZERO, c.m8); break;
		case 0x9E: ok = c.emit_mem_store(JitCtx::AM_ABSX, R_ZERO, c.m8); break;

		/* ---- RMW: ASL / LSR / ROL / ROR / INC / DEC / TSB / TRB ---- */
		case 0x06: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_ASL, c.m8); break;
		case 0x16: ok = c.emit_mem_rmw(JitCtx::AM_DPX, JitCtx::RMW_ASL, c.m8); break;
		case 0x0E: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_ASL, c.m8); break;
		case 0x1E: ok = c.emit_mem_rmw(JitCtx::AM_ABSX, JitCtx::RMW_ASL, c.m8); break;

		case 0x46: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_LSR, c.m8); break;
		case 0x56: ok = c.emit_mem_rmw(JitCtx::AM_DPX, JitCtx::RMW_LSR, c.m8); break;
		case 0x4E: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_LSR, c.m8); break;
		case 0x5E: ok = c.emit_mem_rmw(JitCtx::AM_ABSX, JitCtx::RMW_LSR, c.m8); break;

		case 0x26: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_ROL, c.m8); break;
		case 0x36: ok = c.emit_mem_rmw(JitCtx::AM_DPX, JitCtx::RMW_ROL, c.m8); break;
		case 0x2E: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_ROL, c.m8); break;
		case 0x3E: ok = c.emit_mem_rmw(JitCtx::AM_ABSX, JitCtx::RMW_ROL, c.m8); break;

		case 0x66: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_ROR, c.m8); break;
		case 0x76: ok = c.emit_mem_rmw(JitCtx::AM_DPX, JitCtx::RMW_ROR, c.m8); break;
		case 0x6E: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_ROR, c.m8); break;
		case 0x7E: ok = c.emit_mem_rmw(JitCtx::AM_ABSX, JitCtx::RMW_ROR, c.m8); break;

		case 0xE6: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_INC, c.m8); break;
		case 0xF6: ok = c.emit_mem_rmw(JitCtx::AM_DPX, JitCtx::RMW_INC, c.m8); break;
		case 0xEE: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_INC, c.m8); break;
		case 0xFE: ok = c.emit_mem_rmw(JitCtx::AM_ABSX, JitCtx::RMW_INC, c.m8); break;

		case 0xC6: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_DEC, c.m8); break;
		case 0xD6: ok = c.emit_mem_rmw(JitCtx::AM_DPX, JitCtx::RMW_DEC, c.m8); break;
		case 0xCE: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_DEC, c.m8); break;
		case 0xDE: ok = c.emit_mem_rmw(JitCtx::AM_ABSX, JitCtx::RMW_DEC, c.m8); break;

		case 0x04: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_TSB, c.m8); break;
		case 0x0C: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_TSB, c.m8, WRAP_BANK); break;
		case 0x14: ok = c.emit_mem_rmw(JitCtx::AM_DP, JitCtx::RMW_TRB, c.m8); break;
		case 0x1C: ok = c.emit_mem_rmw(JitCtx::AM_ABS, JitCtx::RMW_TRB, c.m8, WRAP_BANK); break;

		/* ---- Stack Push / Pull ---- */
		case 0xF4: /* PEA abs */
		{
			uint16 val = c.rd16(0);
			c.pc += 2;
			c.e.li16(R_T4, val);
			c.emit_push16(R_T4, insn_pc, save_pending, c.mem_speed * 2);
			c.e.li16(R_T0, val & 0xFF);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			break;
		}
		case 0x62: /* PER rel16 */
		{
			int16 disp = (int16)c.rd16(0);
			uint16 after = (uint16)(c.pc + 2);
			uint16 val = (uint16)((int32)after + disp);
			c.pc = after;
			c.e.li16(R_T4, val);
			c.emit_push16(R_T4, insn_pc, save_pending, c.mem_speed * 2);
			c.e.li16(R_T0, val & 0xFF);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			break;
		}
		case 0xD4: /* PEI (dp) */
		{
			uint8 dp = c.rd8(0);
			c.pc += 1;
			/* Verify stack room before reading indirect word so bail leaves state clean. */
			c.e.addiu(R_T0, R_S5, -1);
			c.e.andi(R_T0, R_T0, 0xFFFF);
			c.e.sltiu(R_AT, R_T0, 0x1FFF);
			uint32 *br_ok = c.e.bnez(R_AT);
			c.e.nop();
			c.emit_bail_at(insn_pc, save_pending);
			c.e.patch_br(br_ok);
			c.emit_stack_smc_guard(R_T0, R_S5, insn_pc, save_pending);
			int cyc = c.mem_speed + (c.dl_nz ? ONE_CYCLE : 0);
			c.pending_cyc += cyc;
			c.max_cyc += cyc;
			c.e.li16(R_T0, dp);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			if (c.d_zero)
			{
				c.emit_spr_r16(R_V0, dp, R_S6, true);
			}
			else
			{
				c.e.addiu(R_A0, R_S7, dp);
				c.e.andi(R_A0, R_A0, 0xFFFF);
				c.emit_read16_gen(WRAP_NONE); /* R_V0 = val */
			}
			c.e.addiu(R_T0, R_S5, -1);
			c.e.andi(R_T0, R_T0, 0xFFFF);
			c.e.addu(R_T1, R_S6, R_T0);
			c.e.sb(R_V0, SPR_WRAM, R_T1);
			c.e.srl(R_T2, R_V0, 8);
			c.e.sb(R_T2, SPR_WRAM + 1, R_T1);
			c.e.addiu(R_S5, R_S5, -2);
			c.e.andi(R_S5, R_S5, 0xFFFF);
			c.pending_cyc += SLOW_ONE_CYCLE * 2;
			c.max_cyc += SLOW_ONE_CYCLE * 2;
			c.e.sb(R_V0, SPR_OPENBUS, R_S6);
			break;
		}
		case 0x48: /* PHA */
			if (c.m8) { c.emit_push8(R_S2, insn_pc, save_pending, ONE_CYCLE); c.e.sb(R_S2, SPR_OPENBUS, R_S6); }
			else      { c.emit_push16(R_S2, insn_pc, save_pending, ONE_CYCLE); c.e.sb(R_S2, SPR_OPENBUS, R_S6); }
			break;
		case 0xDA: /* PHX */
			if (c.x8) { c.emit_push8(R_S3, insn_pc, save_pending, ONE_CYCLE); c.e.sb(R_S3, SPR_OPENBUS, R_S6); }
			else      { c.emit_push16(R_S3, insn_pc, save_pending, ONE_CYCLE); c.e.sb(R_S3, SPR_OPENBUS, R_S6); }
			break;
		case 0x5A: /* PHY */
			if (c.x8) { c.emit_push8(R_S4, insn_pc, save_pending, ONE_CYCLE); c.e.sb(R_S4, SPR_OPENBUS, R_S6); }
			else      { c.emit_push16(R_S4, insn_pc, save_pending, ONE_CYCLE); c.e.sb(R_S4, SPR_OPENBUS, R_S6); }
			break;
		case 0x8B: /* PHB */
			c.e.lbu(R_T4, SPR_REG(DB), R_S6);
			c.emit_push8(R_T4, insn_pc, save_pending, ONE_CYCLE);
			c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			break;
		case 0x4B: /* PHK */
			c.e.lbu(R_T4, SPR_REG(PC) + 2, R_S6);
			c.emit_push8(R_T4, insn_pc, save_pending, ONE_CYCLE);
			c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			break;
		case 0x0B: /* PHD */
			c.emit_push16(R_S7, insn_pc, save_pending, ONE_CYCLE);
			c.e.sb(R_S7, SPR_OPENBUS, R_S6);
			break;
		case 0x08: /* PHP */
			c.e.lbu(R_T4, SPR_REG(P), R_S6);
			c.e.andi(R_T4, R_T4, 0x3C);
			c.e.lbu(R_T5, SPR_ICPU(_Carry), R_S6);
			c.e.or_(R_T4, R_T4, R_T5);
			c.e.lbu(R_T5, SPR_ICPU(_Zero), R_S6);
			c.e.sltiu(R_T5, R_T5, 1);
			c.e.sll(R_T5, R_T5, 1);
			c.e.or_(R_T4, R_T4, R_T5);
			c.e.lbu(R_T5, SPR_ICPU(_Negative), R_S6);
			c.e.andi(R_T5, R_T5, 0x80);
			c.e.or_(R_T4, R_T4, R_T5);
			c.e.lbu(R_T5, SPR_ICPU(_Overflow), R_S6);
			c.e.sll(R_T5, R_T5, 6);
			c.e.or_(R_T4, R_T4, R_T5);
			c.e.sb(R_T4, SPR_REG(P), R_S6);
			c.emit_push8(R_T4, insn_pc, save_pending, ONE_CYCLE);
			c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			break;
		case 0x68: /* PLA */
			if (c.m8)
			{
				c.emit_pull8(R_T4, insn_pc, save_pending, TWO_CYCLES);
				c.set_al(R_T4);
				c.set_zn8(R_T4);
				c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			}
			else
			{
				c.emit_pull16(R_S2, insn_pc, save_pending, TWO_CYCLES);
				c.set_zn16(R_S2);
				c.e.srl(R_T4, R_S2, 8);
				c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			}
			break;
		case 0xFA: /* PLX */
			if (c.x8) { c.emit_pull8(R_S3, insn_pc, save_pending, TWO_CYCLES); c.set_zn8(R_S3); c.e.sb(R_S3, SPR_OPENBUS, R_S6); }
			else      { c.emit_pull16(R_S3, insn_pc, save_pending, TWO_CYCLES); c.set_zn16(R_S3); c.e.srl(R_T4, R_S3, 8); c.e.sb(R_T4, SPR_OPENBUS, R_S6); }
			break;
		case 0x7A: /* PLY */
			if (c.x8) { c.emit_pull8(R_S4, insn_pc, save_pending, TWO_CYCLES); c.set_zn8(R_S4); c.e.sb(R_S4, SPR_OPENBUS, R_S6); }
			else      { c.emit_pull16(R_S4, insn_pc, save_pending, TWO_CYCLES); c.set_zn16(R_S4); c.e.srl(R_T4, R_S4, 8); c.e.sb(R_T4, SPR_OPENBUS, R_S6); }
			break;
		case 0x2B: /* PLD */
			c.emit_pull16(R_S7, insn_pc, save_pending, TWO_CYCLES);
			c.set_zn16(R_S7);
			c.e.srl(R_T4, R_S7, 8);
			c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain_d);
			c.e.li16(R_A0, c.pc);
			ended = true;
			break;
		case 0xAB: /* PLB */
			c.emit_pull8(R_T4, insn_pc, save_pending, TWO_CYCLES);
			c.e.sb(R_T4, SPR_REG(DB), R_S6);
			c.e.sll(R_FP, R_T4, 16);
			c.e.sw(R_FP, SPR_ICPU(ShiftedDB), R_S6);
			c.set_zn8(R_T4);
			c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			break;
		case 0x28: /* PLP */
		{
			c.emit_pull8(R_T4, insn_pc, save_pending, TWO_CYCLES);
			c.e.sb(R_T4, SPR_REG(P), R_S6);
			c.e.sb(R_T4, SPR_OPENBUS, R_S6);
			c.e.andi(R_T0, R_T4, Carry);
			c.e.sb(R_T0, SPR_ICPU(_Carry), R_S6);
			c.e.andi(R_T0, R_T4, Zero);
			c.e.xori(R_T0, R_T0, Zero);
			c.e.sb(R_T0, SPR_ICPU(_Zero), R_S6);
			c.e.andi(R_T0, R_T4, Negative);
			c.e.sb(R_T0, SPR_ICPU(_Negative), R_S6);
			c.e.srl(R_T0, R_T4, 6);
			c.e.andi(R_T0, R_T0, 1);
			c.e.sb(R_T0, SPR_ICPU(_Overflow), R_S6);
			c.e.andi(R_T0, R_T4, IndexFlag);
			uint32 *br_x16 = c.e.beqz(R_T0);
			c.e.nop();
			c.e.andi(R_S3, R_S3, 0xFF);
			c.e.andi(R_S4, R_S4, 0xFF);
			c.e.patch_br(br_x16);
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain_p);
			c.e.li16(R_A0, c.pc);
			ended = true;
			break;
		}

		/* ---- REP / SEP (compile straight through without block exit!) ---- */
		case 0xC2: /* REP #imm */
		case 0xE2: /* SEP #imm */
		{
			uint8 imm = c.rd8(0);
			c.pc += 1;
			c.pending_cyc += c.mem_speed + ONE_CYCLE;
			c.max_cyc += c.mem_speed + ONE_CYCLE;
			c.e.li16(R_T0, imm);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			if (op == 0xC2)
			{
				uint8 mask = (uint8)~imm;
				c.e.lbu(R_T1, SPR_REG(P), R_S6);
				c.e.andi(R_T1, R_T1, mask);
				c.e.sb(R_T1, SPR_REG(P), R_S6);
				if (imm & Carry)    c.e.sb(R_ZERO, SPR_ICPU(_Carry), R_S6);
				if (imm & Overflow) c.e.sb(R_ZERO, SPR_ICPU(_Overflow), R_S6);
				if (imm & Negative) c.e.sb(R_ZERO, SPR_ICPU(_Negative), R_S6);
				if (imm & Zero)     { c.e.li16(R_T2, Zero); c.e.sb(R_T2, SPR_ICPU(_Zero), R_S6); }
				if (imm & MemoryFlag) c.m8 = false;
				if (imm & IndexFlag)  c.x8 = false;
				if (imm & Decimal)    c.dec = false;
			}
			else
			{
				c.e.lbu(R_T1, SPR_REG(P), R_S6);
				c.e.ori(R_T1, R_T1, imm);
				c.e.sb(R_T1, SPR_REG(P), R_S6);
				if (imm & Carry)    { c.e.li16(R_T2, 1); c.e.sb(R_T2, SPR_ICPU(_Carry), R_S6); }
				if (imm & Overflow) { c.e.li16(R_T2, 1); c.e.sb(R_T2, SPR_ICPU(_Overflow), R_S6); }
				if (imm & Negative) { c.e.li16(R_T2, 0x80); c.e.sb(R_T2, SPR_ICPU(_Negative), R_S6); }
				if (imm & Zero)     c.e.sb(R_ZERO, SPR_ICPU(_Zero), R_S6);
				if (imm & MemoryFlag) c.m8 = true;
				if (imm & IndexFlag)
				{
					c.x8 = true;
					c.e.andi(R_S3, R_S3, 0xFF);
					c.e.andi(R_S4, R_S4, 0xFF);
				}
				if (imm & Decimal) c.dec = true;
			}
			break;
		}

		/* ---- Branches & Control Flow ---- */
		case 0x10: case 0x30: case 0x50: case 0x70:
		case 0x90: case 0xB0: case 0xD0: case 0xF0:
			ok = c.emit_cond_branch(op, insn_pc);
			break;
		case 0x80: /* BRA */
		{
			int8 disp = (int8)c.rd8(0);
			uint16 after = (uint16)(c.pc + 1);
			uint16 target = (uint16)((int16)after + disp);
			if (target < after && (uint16)(after - target) <= 12 && c.is_idle_candidate(target, insn_pc))
			{
				ok = false; /* let idle-loop skipper handle BRA -2 etc. */
				break;
			}
			c.pc = after;
			c.pending_cyc += c.mem_speed + ONE_CYCLE;
			c.max_cyc += c.mem_speed + ONE_CYCLE;
			c.e.li16(R_T0, (uint8)disp);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.emit_chain(target);
			ended = true;
			break;
		}
		case 0x82: /* BRL */
		{
			int16 disp = (int16)c.rd16(0);
			uint16 after = (uint16)(c.pc + 2);
			uint16 target = (uint16)((int32)after + disp);
			c.pc = after;
			c.pending_cyc += c.mem_speed * 2 + ONE_CYCLE;
			c.max_cyc += c.mem_speed * 2 + ONE_CYCLE;
			c.e.li16(R_T0, (uint8)((uint16)disp >> 8));
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.emit_chain(target);
			ended = true;
			break;
		}
		case 0x4C: /* JMP abs */
		{
			uint16 target = c.rd16(0);
			c.pc += 2;
			c.pending_cyc += c.mem_speed * 2;
			c.max_cyc += c.mem_speed * 2;
			c.e.li16(R_T0, target >> 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.emit_chain(target);
			ended = true;
			break;
		}
		case 0x6C: /* JMP (abs) */
		{
			uint16 ptr = c.rd16(0);
			c.pc += 2;
			c.pending_cyc += c.mem_speed * 2;
			c.max_cyc += c.mem_speed * 2;
			c.e.li16(R_T0, ptr >> 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			if (ptr < 0x1FFF)
			{
				c.emit_spr_r16(R_V0, ptr, R_S6, true);
			}
			else
			{
				c.e.li16(R_A0, ptr);
				c.emit_read16_gen(WRAP_NONE);
			}
			c.e.srl(R_T0, R_V0, 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain);
			c.e.move(R_A0, R_V0);
			ended = true;
			break;
		}
		case 0x7C: /* JMP (abs,X) */
		{
			uint16 base = c.rd16(0);
			c.pc += 2;
			c.pending_cyc += c.mem_speed * 2 + ONE_CYCLE;
			c.max_cyc += c.mem_speed * 2 + ONE_CYCLE;
			c.e.li16(R_T0, base >> 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.e.li16(R_A0, base);
			c.e.addu(R_A0, R_A0, R_S3);
			c.e.andi(R_A0, R_A0, 0xFFFF);
			if (c.shifted_pb)
			{
				c.e.lui(R_T0, (int)(c.shifted_pb >> 16));
				c.e.or_(R_A0, R_A0, R_T0);
			}
			c.emit_read16_gen(WRAP_BANK);
			c.e.srl(R_T0, R_V0, 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain);
			c.e.move(R_A0, R_V0);
			ended = true;
			break;
		}
		case 0x5C: /* JML long */
		{
			uint32 target = c.rd24(0);
			c.pc += 3;
			c.pending_cyc += c.mem_speed * 3;
			c.max_cyc += c.mem_speed * 3;
			c.e.li16(R_T0, (target >> 16) & 0xFF);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.emit_chain_long(target);
			ended = true;
			break;
		}
		case 0xDC: /* JML [abs] */
		{
			uint16 ptr = c.rd16(0);
			c.pc += 2;
			c.pending_cyc += c.mem_speed * 2;
			c.max_cyc += c.mem_speed * 2;
			c.e.li16(R_T0, ptr >> 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			if (ptr < 0x1FFE)
			{
				c.emit_spr_r16(R_T5, ptr, R_S6, true);
				c.e.srl(R_T0, R_T5, 8);
				c.e.sb(R_T0, SPR_OPENBUS, R_S6);
				c.emit_spr_r8(R_V0, ptr + 2, R_S6);
			}
			else
			{
				c.e.li16(R_A0, ptr);
				c.emit_read16_gen(WRAP_NONE);
				c.e.move(R_T5, R_V0);
				c.e.srl(R_T0, R_V0, 8);
				c.e.sb(R_T0, SPR_OPENBUS, R_S6);
				uint32 ptr2 = (uint32)ptr + 2;
				c.e.li32(R_A0, ptr2);
				c.emit_read8_gen();
			}
			c.e.sb(R_V0, SPR_OPENBUS, R_S6);
			c.e.sll(R_V0, R_V0, 16);
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain_long);
			c.e.or_(R_A0, R_T5, R_V0);
			ended = true;
			break;
		}
		case 0x20: /* JSR abs */
		{
			uint16 target = c.rd16(0);
			uint16 ret = (uint16)(c.pc + 1); /* PCw after 2-byte operand minus 1 */
			c.pc += 2;
			c.e.li16(R_T4, ret);
			c.emit_push16(R_T4, insn_pc, save_pending, c.mem_speed * 2 + ONE_CYCLE);
			c.emit_chain(target);
			ended = true;
			break;
		}
		case 0xFC: /* JSR (abs,X) */
		{
			uint16 base = c.rd16(0);
			uint16 ret = (uint16)(c.pc + 1);
			c.pc += 2;
			/* Check stack room before reading indirect jump target. */
			c.e.addiu(R_T0, R_S5, -1);
			c.e.andi(R_T0, R_T0, 0xFFFF);
			c.e.sltiu(R_AT, R_T0, 0x1FFF);
			uint32 *br_ok = c.e.bnez(R_AT);
			c.e.nop();
			c.emit_bail_at(insn_pc, save_pending);
			c.e.patch_br(br_ok);
			c.emit_stack_smc_guard(R_T0, R_S5, insn_pc, save_pending);
			c.pending_cyc += c.mem_speed * 2 + ONE_CYCLE;
			c.max_cyc += c.mem_speed * 2 + ONE_CYCLE;
			c.e.li16(R_T0, base >> 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.e.li16(R_A0, base);
			c.e.addu(R_A0, R_A0, R_S3);
			c.e.andi(R_A0, R_A0, 0xFFFF);
			if (c.shifted_pb)
			{
				c.e.lui(R_T0, (int)(c.shifted_pb >> 16));
				c.e.or_(R_A0, R_A0, R_T0);
			}
			c.emit_read16_gen(WRAP_BANK); /* R_V0 = addr2 */
			c.e.srl(R_T0, R_V0, 8);
			c.e.sb(R_T0, SPR_OPENBUS, R_S6);
			c.e.addiu(R_T0, R_S5, -1);
			c.e.andi(R_T0, R_T0, 0xFFFF);
			c.e.addu(R_T1, R_S6, R_T0);
			c.e.li16(R_T2, ret);
			c.e.sb(R_T2, SPR_WRAM, R_T1);
			c.e.srl(R_T2, R_T2, 8);
			c.e.sb(R_T2, SPR_WRAM + 1, R_T1);
			c.e.addiu(R_S5, R_S5, -2);
			c.e.andi(R_S5, R_S5, 0xFFFF);
			c.pending_cyc += SLOW_ONE_CYCLE * 2;
			c.max_cyc += SLOW_ONE_CYCLE * 2;
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain);
			c.e.move(R_A0, R_V0);
			ended = true;
			break;
		}
		case 0x60: /* RTS */
		{
			c.emit_pull16(R_A0, insn_pc, save_pending, TWO_CYCLES + ONE_CYCLE);
			c.e.addiu(R_A0, R_A0, 1);
			c.e.andi(R_A0, R_A0, 0xFFFF);
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain);
			c.e.nop();
			ended = true;
			break;
		}
		case 0x22: /* JSL long */
		{
			uint32 target = c.rd24(0);
			uint16 ret = (uint16)(c.pc + 2); /* PCw after 3-byte operand minus 1 */
			c.pc += 3;
			c.e.addiu(R_T0, R_S5, -2);
			c.e.andi(R_T0, R_T0, 0xFFFF);
			c.e.sltiu(R_AT, R_T0, 0x1FFE);
			uint32 *br_ok = c.e.bnez(R_AT);
			c.e.nop();
			c.emit_bail_at(insn_pc, save_pending);
			c.e.patch_br(br_ok);
			c.emit_stack_smc_guard(R_T0, R_S5, insn_pc, save_pending);
			c.e.lbu(R_T4, SPR_REG(PC) + 2, R_S6);
			c.e.addu(R_T1, R_S6, R_S5);
			c.e.sb(R_T4, SPR_WRAM, R_T1);
			c.e.li16(R_T5, ret);
			c.e.sb(R_T5, SPR_WRAM - 2, R_T1);
			c.e.srl(R_T6, R_T5, 8);
			c.e.sb(R_T6, SPR_WRAM - 1, R_T1);
			c.e.addiu(R_S5, R_S5, -3);
			c.e.andi(R_S5, R_S5, 0xFFFF);
			c.pending_cyc += c.mem_speed * 3 + ONE_CYCLE + SLOW_ONE_CYCLE * 3;
			c.max_cyc += c.mem_speed * 3 + ONE_CYCLE + SLOW_ONE_CYCLE * 3;
			c.emit_chain_long(target);
			ended = true;
			break;
		}
		case 0x6B: /* RTL */
		{
			c.e.addiu(R_T0, R_S5, 1);
			c.e.andi(R_T0, R_T0, 0xFFFF);
			c.e.sltiu(R_AT, R_T0, 0x1FFE);
			uint32 *br_ok = c.e.bnez(R_AT);
			c.e.nop();
			c.emit_bail_at(insn_pc, save_pending);
			c.e.patch_br(br_ok);
			c.e.addu(R_T1, R_S6, R_T0);
			c.e.lbu(R_A0, SPR_WRAM, R_T1);
			c.e.lbu(R_T2, SPR_WRAM + 1, R_T1);
			c.e.lbu(R_T3, SPR_WRAM + 2, R_T1);
			c.e.sll(R_T2, R_T2, 8);
			c.e.or_(R_A0, R_A0, R_T2);
			c.e.addiu(R_A0, R_A0, 1);
			c.e.andi(R_A0, R_A0, 0xFFFF);
			c.e.sll(R_T3, R_T3, 16);
			c.e.addiu(R_S5, R_S5, 3);
			c.e.andi(R_S5, R_S5, 0xFFFF);
			c.pending_cyc += TWO_CYCLES + SLOW_ONE_CYCLE * 3;
			c.max_cyc += TWO_CYCLES + SLOW_ONE_CYCLE * 3;
			c.flush_key();
			c.flush_cyc();
			c.e.j((const void *)ps2_jit_chain_long);
			c.e.or_(R_A0, R_A0, R_T3);
			ended = true;
			break;
		}

		default:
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
			c.num_stubs = save_stubs;
			c.m8 = save_m8;
			c.x8 = save_x8;
			c.dec = save_dec;
			must_exit = true;
			break;
		}
		insns++;
	}

	if (insns == 0 || c.e.overflow)
	{
		if (insns == 0)
		{
			uint32 entry_blk = ((c.shifted_pb | Registers.PCw) >> MEMMAP_SHIFT) & 0xFFFu;
			if ((entry_blk & 0xFE0u) == 0x7E0u)
			{
				uint32 page = (((entry_blk & 0x1Fu) << 12) + (Registers.PCw & 0xFFFu)) >> 10;
				((uint8 *)(0x70000000u + SPR_WRAM_CODE))[page & 0x7Fu] = 1;
			}
			else if (jit_is_low_wram_blk(entry_blk))
			{
				uint32 addr13 = Registers.PCw & 0x1FFFu;
				uint32 bit = addr13 >> 5;
				((uint8 *)(0x70000000u + SPR_LOW_WCODE))[(bit >> 3) & 31u] |= (uint8)(1u << (bit & 7u));
				*(uint8 *)(0x70000000u + SPR_LOW_ARMED) = 1;
				((uint8 *)(0x70000000u + SPR_WRAM_CODE))[addr13 >> 10] = 1;
			}
			return jit_insert(tag, JIT_REJECT, JIT_REJECT_CYC);
		}
		return NULL;
	}

	/* If this block resides in WRAM ($7E:0100-$7F:FFFF or Low-WRAM mirrors),
	 * arm its page guard(s) in Scratchpad so any overwrite invalidates cleanly. */
	{
		uint32 start_pc = Registers.PCw;
		uint32 entry_blk = ((c.shifted_pb | start_pc) >> MEMMAP_SHIFT) & 0xFFFu;
		if ((entry_blk & 0xFE0u) == 0x7E0u || jit_is_low_wram_blk(entry_blk))
		{
			uint32 base17 = ((entry_blk & 0xFE0u) == 0x7E0u) ? ((entry_blk & 0x1Fu) << 12)
			                                                  : ((entry_blk & 1u) << 12);
			uint32 blk_lo = start_pc & ~MEMMAP_MASK;
			uint32 lo_pc = (start_pc - blk_lo > 16u) ? (start_pc - 16u) : blk_lo;
			uint32 hi_pc = (c.pc > start_pc) ? c.pc : start_pc;
			uint8 *wcode = (uint8 *)(0x70000000u + SPR_WRAM_CODE);
			uint32 pg0 = (base17 + (lo_pc & 0xFFFu)) >> 10;
			uint32 pg1 = (base17 + (hi_pc & 0xFFFu)) >> 10;
			for (uint32 pg = pg0; pg <= pg1; pg++)
				wcode[pg & 0x7Fu] = 1;
			if (base17 < 0x2000u)
			{
				uint8 *lwcode = (uint8 *)(0x70000000u + SPR_LOW_WCODE);
				uint32 lhi = (c.pc > start_pc) ? (c.pc - 1u) : start_pc;
				uint32 b0 = (base17 + (start_pc & 0xFFFu)) >> 5;
				uint32 b1 = (base17 + (lhi & 0xFFFu)) >> 5;
				for (uint32 b = b0; b <= b1; b++)
					lwcode[(b >> 3) & 31u] |= (uint8)(1u << (b & 7u));
				*(uint8 *)(0x70000000u + SPR_LOW_ARMED) = 1;
			}
		}
	}

	/* Finalize max_cyc across both fallthrough and any taken Bcc edges BEFORE
	 * emitting direct links so self-loop edges use the exact block bound. */
	if (c.max_taken_cyc > c.max_cyc)
		c.max_cyc = c.max_taken_cyc;

	/* If block ended by instruction/cycle cap, direct-link to fallthrough PCw;
	 * if it stopped before an uncompiled opcode/idle branch/4 KB edge, exit cleanly. */
	if (!ended)
	{
		if (must_exit)
			c.emit_exit(c.pc);
		else
			c.emit_chain(c.pc);
	}

	/* Emit out-of-line taken stubs for any conditional branches inside the trace. */
	for (int i = 0; i < c.num_stubs; i++)
	{
		const JitCtx::TakenStub &st = c.stubs[i];
		c.e.patch_br(st.br_insn);
		if (st.key_hi != c.entry_key_hi)
		{
			c.e.lui(R_T0, (int)(st.key_hi >> 16));
			c.e.sw(R_T0, SPR_KEY_HI, R_S6);
		}
		c.e.addiu(R_S0, R_S0, st.pending_cyc_taken);
		c.emit_direct_link_with_key(st.target_pc, st.key_hi);
	}

	if (c.e.overflow)
		return NULL;

	uint32 words = (uint32)(c.e.p - c.e.base);
	uint32 aligned_words = (words + 3u) & ~3u;
	jit_used += aligned_words;
	ps2_jit_stat_blocks++;
	ps2_jit_stat_bytes = jit_used * 4u;

	FlushCache(0);
	FlushCache(2);

	return jit_insert(tag, (void *)c.e.base, c.max_cyc);
}

__attribute__((noinline)) static void jit_sync_pcbase(uint32 pbpc)
{
	S9xSetPCBase(pbpc);
}

__attribute__((noinline)) static void jit_fix_cycles(void)
{
	S9xFixCycles();
}

bool ps2_jit_exec(void)
{
	if (__builtin_expect(!ps2_jit_enabled, 0))
		return false;
	uint32 pbpc0 = Registers.PBPC;
	if (__builtin_expect(S9xIdleLoopLive != 0, 0) && S9xIdleLoopBlocksJit(pbpc0))
		return false;
	uint8 *pcbase0 = CPU.PCBase;
	uint16 pw = Registers.P.W;
	if (__builtin_expect((pw & Emulation) != 0 || !pcbase0, 0))
	{
		*(int32 *)(0x70000000u + SPR_JIT_SKIP) = CPU.NextEvent;
		return false;
	}

	int32 lim = CPU.NextEvent < Timings.NextIRQTimer ? CPU.NextEvent : Timings.NextIRQTimer;
	int32 cyc = CPU.Cycles;
	if (cyc + 12 >= lim)
	{
		*(int32 *)(0x70000000u + SPR_JIT_SKIP) = lim;
		return false;
	}

	uint16 dw = Registers.D.W;
	uint32 flags = ((pw >> 5) & 1u) |
		       ((pw >> 3) & 2u) |
		       (CPU.MemSpeed == ONE_CYCLE ? 4u : 0u) |
		       ((dw & 0xFFu) != 0 ? 8u : 0u) |
		       ((pw << 1) & 16u) |
		       (dw == 0 ? 32u : 0u);
	uint32 key_hi = 0x80000000u | (flags << 24) | ICPU.ShiftedPB;
	uint32 tag = key_hi | (pbpc0 & 0xFFFFu);

	JitEntry *l0 = &((JitEntry *)(0x70000000u + SPR_L0_CACHE))[jit_l0_index(tag)];
	const JitEntry *ent;
	if (__builtin_expect(l0->tag == tag, 1))
	{
		ent = l0;
	}
	else
	{
		ent = jit_lookup(tag);
		if (!ent)
		{
			ent = compile_block(tag, key_hi);
			if (!ent)
				return false;
		}
		else
		{
			*l0 = *ent;
		}
	}

	if (__builtin_expect(ent->code == JIT_REJECT, 0))
	{
		*(int32 *)(0x70000000u + SPR_JIT_SKIP) = cyc + ONE_CYCLE;
		return false;
	}
	if (cyc + ent->max_cyc >= lim)
	{
		*(int32 *)(0x70000000u + SPR_JIT_SKIP) = lim;
		return false;
	}

	*(uint32 *)(0x70000000u + SPR_KEY_HI) = key_hi;
	int32 fast0 = CPU.FastROMSpeed;

	ps2_jit_enter(ent->code, lim);

	uint32 pbpc1 = Registers.PBPC;
	if (__builtin_expect(((pbpc1 ^ pbpc0) >> MEMMAP_SHIFT) != 0 || CPU.FastROMSpeed != fast0 || CPU.PCBase != pcbase0, 0))
		jit_sync_pcbase(pbpc1);
	if (__builtin_expect((Registers.PL ^ (uint8)pw) & (MemoryFlag | IndexFlag), 0))
		jit_fix_cycles();

	return CPU.Cycles != cyc;
}

#else

void ps2_jit_init(void) {}
void ps2_jit_reset(void) {}
void ps2_jit_full_reset(void) {}
bool ps2_jit_exec(void) { return false; }

#endif
