/*****************************************************************************\
     Snes9x - Portable Super Nintendo Entertainment System (TM) emulator.
                This file is licensed under the Snes9x License.
   For further information, consult the LICENSE file in the root directory.
\*****************************************************************************/

#include "snes9x.h"
#include "memmap.h"

#define CPU								SA1
#define ICPU							SA1
#define Registers						SA1Registers
#define OpenBus							SA1OpenBus
#define S9xGetByte						S9xSA1GetByte
#define S9xGetWord						S9xSA1GetWord
#define S9xSetByte						S9xSA1SetByte
#define S9xSetWord						S9xSA1SetWord
#define S9xSetPCBase					S9xSA1SetPCBase
#define S9xOpcodesM1X1					S9xSA1OpcodesM1X1
#define S9xOpcodesM1X0					S9xSA1OpcodesM1X0
#define S9xOpcodesM0X1					S9xSA1OpcodesM0X1
#define S9xOpcodesM0X0					S9xSA1OpcodesM0X0
#define S9xOpcodesE1					S9xSA1OpcodesE1
#define S9xOpcodesSlow					S9xSA1OpcodesSlow
#define S9xOpcode_IRQ					S9xSA1Opcode_IRQ
#define S9xOpcode_NMI					S9xSA1Opcode_NMI
#define S9xUnpackStatus					S9xSA1UnpackStatus
#define S9xPackStatus					S9xSA1PackStatus
#define S9xFixCycles					S9xSA1FixCycles
#define Immediate8						SA1Immediate8
#define Immediate16						SA1Immediate16
#define Relative						SA1Relative
#define RelativeLong					SA1RelativeLong
#define Absolute						SA1Absolute
#define AbsoluteLong					SA1AbsoluteLong
#define AbsoluteIndirect				SA1AbsoluteIndirect
#define AbsoluteIndirectLong			SA1AbsoluteIndirectLong
#define AbsoluteIndexedIndirect			SA1AbsoluteIndexedIndirect
#define Direct							SA1Direct
#define DirectIndirectIndexed			SA1DirectIndirectIndexed
#define DirectIndirectIndexedLong		SA1DirectIndirectIndexedLong
#define DirectIndexedIndirect			SA1DirectIndexedIndirect
#define DirectIndexedX					SA1DirectIndexedX
#define DirectIndexedY					SA1DirectIndexedY
#define AbsoluteIndexedX				SA1AbsoluteIndexedX
#define AbsoluteIndexedY				SA1AbsoluteIndexedY
#define AbsoluteLongIndexedX			SA1AbsoluteLongIndexedX
#define DirectIndirect					SA1DirectIndirect
#define DirectIndirectLong				SA1DirectIndirectLong
#define StackRelative					SA1StackRelative
#define StackRelativeIndirectIndexed	SA1StackRelativeIndirectIndexed

#define SA1_OPCODES

#include "cpuops.cpp"

static void S9xSA1UpdateTimer (void);

#ifdef _EE
extern int ps2_idle_enabled;
#ifndef _MIPS_ARCH_R5900 /* PS2: lives in scratchpad RAM, see ps2/Makefile */
uint8 S9xSA1IdleLoopLive = 0;
#endif
static int32 sa1_slice_end = 0;

struct SA1LoopState
{
	uint32 pbpc;
	int32 cycles;
	uint16 a, x, y, d, s, p;
	uint8 db, carry, zero, negative, overflow, open_bus;
};

static SA1LoopState sa1_last;
static uint8 sa1_last_kind = 0;
static uint8 sa1_last_len = 0;
static uint8 sa1_last_code[16];

struct SA1KnownLoop
{
	bool valid;
	SA1LoopState s;
	int32 c;
	uint32 recip;
	int32 mem_speed;
	uint16 target_pc;
	bool in_rom;
	uint8 code_len;
	const uint8 *code_ptr;
	uint8 code[16];
	uint8 nbytes;
	const uint8 *byte_ptr[16];
	uint8 byte_val[16];
};
static SA1KnownLoop sa1_known;

void S9xSA1IdleReset (void)
{
	S9xSA1IdleLoopLive = 0;
	sa1_last_kind = 0;
	sa1_known.valid = false;
}

static __attribute__((noinline, cold)) int sa1_body_mode (uint8 op)
{
	switch (op)
	{
	case 0xA9: case 0xA2: case 0xA0: case 0xC9: case 0xE0: case 0xC0:
	case 0x89: case 0x29: case 0x09: case 0x49:
		return 0; /* IMM */
	case 0xA5: case 0xA6: case 0xA4: case 0xC5: case 0xE4: case 0xC4:
	case 0x24: case 0x25: case 0x05: case 0x45:
		return 1; /* DP */
	case 0xAD: case 0xAE: case 0xAC: case 0xCD: case 0xEC: case 0xCC:
	case 0x2C: case 0x2D: case 0x0D: case 0x4D:
		return 2; /* ABS */
	case 0xAF: case 0xCF: case 0x2F: case 0x0F: case 0x4F:
		return 3; /* LONG */
	case 0xEA:
		return 4; /* IMPL */
	default:
		return -1;
	}
}

static __attribute__((noinline, cold)) unsigned sa1_operand_ptrs (uint32 addr, const uint8 *out[2])
{
	uint8 *p = SA1.Map[(addr & 0xffffff) >> MEMMAP_SHIFT];
	if (p >= (uint8 *) CMemory::MAP_LAST)
	{
		out[0] = p + (addr & 0xffff);
		return 1;
	}
	switch ((pint) p)
	{
	case CMemory::MAP_BWRAM:
		out[0] = SA1.BWRAM + (addr & 0x1fff);
		return 1;
	case CMemory::MAP_SA1RAM:
	case CMemory::MAP_LOROM_SRAM:
	case CMemory::MAP_HIROM_SRAM:
		out[0] = Memory.SRAM + (addr & 0x3ffff);
		return 1;
	case CMemory::MAP_PPU:
		switch (addr & 0xffff)
		{
		case 0x2300:
			out[0] = &Memory.FillRAM[0x2209];
			out[1] = &Memory.FillRAM[0x2300];
			return 2;
		case 0x2301:
			out[0] = &Memory.FillRAM[0x2200];
			out[1] = &Memory.FillRAM[0x2301];
			return 2;
		case 0x230c:
			out[0] = &Memory.FillRAM[0x230c];
			return 1;
		default:
			return 0;
		}
	default:
		return 0;
	}
}

static inline void sa1_snapshot (SA1LoopState &s)
{
	s.pbpc = SA1Registers.PBPC;
	s.cycles = SA1.Cycles;
	s.a = SA1Registers.A.W;
	s.x = SA1Registers.X.W;
	s.y = SA1Registers.Y.W;
	s.d = SA1Registers.D.W;
	s.s = SA1Registers.S.W;
	s.p = SA1Registers.P.W;
	s.db = SA1Registers.DB;
	s.carry = SA1._Carry;
	s.zero = SA1._Zero;
	s.negative = SA1._Negative;
	s.overflow = SA1._Overflow;
	s.open_bus = SA1OpenBus;
}

static inline bool sa1_at_state (const SA1LoopState &k)
{
	return SA1Registers.PBPC == k.pbpc && SA1Registers.X.W == k.x && SA1Registers.Y.W == k.y &&
	       SA1Registers.A.W == k.a && SA1Registers.P.W == k.p && SA1Registers.S.W == k.s &&
	       SA1Registers.D.W == k.d && SA1Registers.DB == k.db && SA1._Carry == k.carry &&
	       SA1._Zero == k.zero && SA1._Negative == k.negative && SA1._Overflow == k.overflow &&
	       SA1OpenBus == k.open_bus;
}

static inline bool sa1_known_inputs_match (void)
{
	if (!sa1_known.valid || SA1.MemSpeed != sa1_known.mem_speed)
		return false;
	for (unsigned i = 0; i < sa1_known.nbytes; i++)
		if (*sa1_known.byte_ptr[i] != sa1_known.byte_val[i])
			return false;
	return sa1_known.in_rom || memcmp(sa1_known.code_ptr, sa1_known.code, sa1_known.code_len) == 0;
}

static __attribute__((noinline, cold)) bool sa1_decode_pure (const uint8 *code, unsigned len,
							     const uint8 *ptrs[16], uint8 vals[16], uint8 *out_nbytes)
{
	unsigned pos = 0, nb = 0;
	unsigned body_len = len - 2;
	while (pos < body_len)
	{
		uint8 op = code[pos];
		int mode = sa1_body_mode(op);
		if (mode < 0)
			return false;
		uint8 ilen = SA1.S9xOpLengths[op];
		if (pos + ilen > body_len)
			return false;
		uint32 a0 = 0, a1 = 0;
		bool has_mem = false;
		switch (mode)
		{
		case 1: /* DP */
			a0 = (SA1Registers.D.W + code[pos + 1]) & 0xffff;
			a1 = (a0 + 1) & 0xffff;
			has_mem = true;
			break;
		case 2: /* ABS */
		{
			uint16 off = (uint16) (code[pos + 1] | (code[pos + 2] << 8));
			if (off == 0xffff)
				return false;
			a0 = SA1.ShiftedDB | off;
			a1 = a0 + 1;
			has_mem = true;
			break;
		}
		case 3: /* LONG */
			a0 = code[pos + 1] | (code[pos + 2] << 8) | (code[pos + 3] << 16);
			a1 = (a0 + 1) & 0xffffff;
			has_mem = true;
			break;
		default:
			break;
		}
		if (has_mem)
		{
			const uint8 *p0[2], *p1[2];
			unsigned n0 = sa1_operand_ptrs(a0, p0);
			unsigned n1 = sa1_operand_ptrs(a1, p1);
			if (!n0 || !n1 || nb + n0 + n1 > 16)
				return false;
			for (unsigned i = 0; i < n0; i++)
			{
				ptrs[nb] = p0[i];
				vals[nb++] = *p0[i];
			}
			for (unsigned i = 0; i < n1; i++)
			{
				ptrs[nb] = p1[i];
				vals[nb++] = *p1[i];
			}
		}
		pos += ilen;
	}
	if (pos != body_len)
		return false;
	*out_nbytes = (uint8) nb;
	return true;
}

static __attribute__((noinline, cold)) void sa1_prove_and_skip (uint16 target, uint16 after_branch)
{
	unsigned len = (uint16) (after_branch - target);
	if (len < 2 || len > sizeof(sa1_known.code) || (target & MEMMAP_MASK) + len > MEMMAP_BLOCK_SIZE)
	{
		S9xSA1IdleLoopLive = 0;
		return;
	}

	const uint8 *code = SA1.PCBase + target;
	bool in_rom = code >= Memory.ROM && code < Memory.ROM + CMemory::MAX_ROM_SIZE;
	const uint8 *ptrs[16];
	uint8 vals[16], nb = 0;
	bool pure = sa1_decode_pure(code, len, ptrs, vals, &nb);
	if (!pure)
	{
		sa1_snapshot(sa1_last);
		sa1_last_kind = 2;
		S9xSA1IdleLoopLive = 1;
		return;
	}

	if (in_rom || (sa1_last_kind == 1 && sa1_last_len == len && memcmp(sa1_last_code, code, len) == 0))
	{
		int32 c = SA1.Cycles - sa1_last.cycles;
		if (c > 0 && c <= 512)
		{
			sa1_snapshot(sa1_known.s);
			sa1_known.c = c;
			sa1_known.recip = 65536u / (uint32) c;
			sa1_known.mem_speed = SA1.MemSpeed;
			sa1_known.target_pc = target;
			sa1_known.in_rom = in_rom;
			sa1_known.code_len = (uint8) len;
			sa1_known.code_ptr = code;
			memcpy(sa1_known.code, code, len);
			sa1_known.nbytes = nb;
			for (unsigned i = 0; i < nb; i++)
			{
				sa1_known.byte_ptr[i] = ptrs[i];
				sa1_known.byte_val[i] = vals[i];
			}
			sa1_known.valid = true;

			int32 room = sa1_slice_end - SA1.Cycles - 1;
			if (room >= c)
			{
				int32 k = (int32) (((uint32) room * sa1_known.recip) >> 16);
				if (k > 0)
					SA1.Cycles += k * c;
			}
			sa1_last.pbpc = SA1Registers.PBPC;
			sa1_last_kind = 1;
			S9xSA1IdleLoopLive = 1;
			return;
		}
	}

	sa1_snapshot(sa1_last);
	sa1_last_kind = 1;
	if (!in_rom)
	{
		sa1_last_len = (uint8) len;
		memcpy(sa1_last_code, code, len);
	}
	S9xSA1IdleLoopLive = 1;
}

void S9xSA1IdleLoopCheck (uint16 target, uint16 after_branch)
{
	if (__builtin_expect(!ps2_idle_enabled || SA1CheckEmulation() || !SA1.PCBase, 0))
	{
		S9xSA1IdleLoopLive = 0;
		return;
	}

	if (sa1_known.valid && sa1_at_state(sa1_known.s) && sa1_known_inputs_match())
	{
		int32 room = sa1_slice_end - SA1.Cycles - 1;
		if (room >= sa1_known.c)
		{
			int32 k = (int32) (((uint32) room * sa1_known.recip) >> 16);
			if (k > 0)
				SA1.Cycles += k * sa1_known.c;
		}
		sa1_last.pbpc = SA1Registers.PBPC;
		S9xSA1IdleLoopLive = 1;
		return;
	}

	/* Hot path for normal counter/work loops: registers differ from the
	 * previous pass, so just snapshot without decoding the loop body. */
	if (__builtin_expect(!S9xSA1IdleLoopLive || !sa1_at_state(sa1_last), 1))
	{
		sa1_snapshot(sa1_last);
		sa1_last_kind = 0;
		S9xSA1IdleLoopLive = 1;
		return;
	}

	sa1_prove_and_skip(target, after_branch);
}

void S9xSA1FastWait (void)
{
	if (SA1.Cycles < sa1_slice_end && SA1.PCBase &&
	    SA1.PCBase[SA1Registers.PCw] == 0xcb &&
	    (SA1Registers.PCw & MEMMAP_MASK) < MEMMAP_BLOCK_SIZE - 1)
	{
		uint32 rem = (uint32) (sa1_slice_end - SA1.Cycles);
		uint32 n = (SA1.MemSpeed == ONE_CYCLE)
			? ((rem + (ONE_CYCLE + TWO_CYCLES - 1)) / (uint32) (ONE_CYCLE + TWO_CYCLES))
			: ((rem + (TWO_CYCLES + TWO_CYCLES - 1)) / (uint32) (TWO_CYCLES + TWO_CYCLES));
		SA1OpenBus = 0xcb;
		SA1.Cycles += (int32) (n * (uint32) (SA1.MemSpeed + TWO_CYCLES));
	}
}

bool8 S9xSA1CanBatchWait (void)
{
	uint8 c2200 = Memory.FillRAM[0x2200];
	if ((c2200 & 0x70) || (Memory.FillRAM[0x2210] & 0x03))
		return FALSE;
	if (!SA1CheckFlag(IRQ) &&
	    (((Memory.FillRAM[0x220a] & 0x60) | (c2200 & 0x80)) & ~Memory.FillRAM[0x220b]))
		return FALSE;
	if (SA1.WaitingForInterrupt && SA1.PCBase &&
	    SA1.PCBase[SA1Registers.PCw] == 0xcb &&
	    (SA1Registers.PCw & MEMMAP_MASK) < MEMMAP_BLOCK_SIZE - 1)
		return TRUE;
	if (S9xSA1IdleLoopLive && sa1_known.valid &&
	    sa1_last.pbpc == sa1_known.s.pbpc &&
	    SA1Registers.PB == (uint8) (sa1_known.s.pbpc >> 16) &&
	    SA1Registers.PCw >= sa1_known.target_pc &&
	    SA1Registers.PCw < (uint16) sa1_known.s.pbpc &&
	    sa1_known_inputs_match())
		return TRUE;
	extern bool8 sa1_hv_read;
	if (!(Memory.FillRAM[0x2201] & 0xa0) && !(Memory.FillRAM[0x220a] & 0x60) &&
	    !(Memory.FillRAM[0x2230] & 0x80) && !SA1.in_char_dma && !sa1_hv_read)
		return TRUE;
	return FALSE;
}
#endif


void S9xSA1MainLoop (void)
{
	uint8 * const fillram = Memory.FillRAM;
	uint8 c2200 = fillram[0x2200];
	if (c2200 & 0x60)
	{
#ifdef _EE
		S9xSA1IdleLoopLive = 0;
#endif
		SA1.Cycles += 6; // FIXME
		S9xSA1UpdateTimer();
		return;
	}

#ifdef _EE
	uint8 pend = (c2200 & 0x10) |
		     (!SA1CheckFlag(IRQ) ? ((fillram[0x220a] & 0x60) | (c2200 & 0x80)) : 0);
	if (__builtin_expect((pend & ~fillram[0x220b]) != 0, 0))
	{
		S9xSA1IdleLoopLive = 0;
#endif
	// SA-1 NMI
	if ((Memory.FillRAM[0x2200] & 0x10) && !(Memory.FillRAM[0x220b] & 0x10))
	{
		Memory.FillRAM[0x2301] |= 0x10;
		Memory.FillRAM[0x220b] |= 0x10;

		if (SA1.WaitingForInterrupt)
		{
			SA1.WaitingForInterrupt = FALSE;
			SA1Registers.PCw++;
		}

		S9xSA1Opcode_NMI();
	}
	else
	if (!SA1CheckFlag(IRQ))
	{
		// SA-1 Timer IRQ
		if ((Memory.FillRAM[0x220a] & 0x40) && !(Memory.FillRAM[0x220b] & 0x40))
		{
			Memory.FillRAM[0x2301] |= 0x40;

			if (SA1.WaitingForInterrupt)
			{
				SA1.WaitingForInterrupt = FALSE;
				SA1Registers.PCw++;
			}

			S9xSA1Opcode_IRQ();
		}
		else
		// SA-1 DMA IRQ
		if ((Memory.FillRAM[0x220a] & 0x20) && !(Memory.FillRAM[0x220b] & 0x20))
		{
			Memory.FillRAM[0x2301] |= 0x20;

			if (SA1.WaitingForInterrupt)
			{
				SA1.WaitingForInterrupt = FALSE;
				SA1Registers.PCw++;
			}

			S9xSA1Opcode_IRQ();
		}
		else
		// SA-1 IRQ
		if ((Memory.FillRAM[0x2200] & 0x80) && !(Memory.FillRAM[0x220b] & 0x80))
		{
			Memory.FillRAM[0x2301] |= 0x80;

			if (SA1.WaitingForInterrupt)
			{
				SA1.WaitingForInterrupt = FALSE;
				SA1Registers.PCw++;
			}

			S9xSA1Opcode_IRQ();
		}
	}
#ifdef _EE
	}
#endif

	#undef CPU
	int cycles = CPU.Cycles * 3;
	#define CPU SA1
#ifdef _EE
	sa1_slice_end = cycles;
	if (__builtin_expect(SA1.WaitingForInterrupt, 0))
		S9xSA1FastWait();
	if (SA1.Cycles >= cycles && SA1.Cycles == SA1.PrevCycles && !(fillram[0x2210] & 0x03))
		return;
#endif

#ifdef _MIPS_ARCH_R5900
	bool sa1_jit_tail = false;
#endif
	for (; SA1.Cycles < cycles && !(fillram[0x2200] & 0x60);)
	{
	#ifdef _MIPS_ARCH_R5900
		extern int ps2_jit_enabled;
		extern int ps2_sa1_jit_exec(int32_t limit);
		if (ps2_jit_enabled && !sa1_jit_tail && !S9xSA1IdleLoopLive && SA1.PCBase &&
		    (cycles - SA1.Cycles) >= 60)
		{
			int r = ps2_sa1_jit_exec(cycles);
			if (r > 0)
				continue;
			if (r < 0)
				sa1_jit_tail = true;
		}
	#endif
	#ifdef DEBUGGER
		if (SA1.Flags & TRACE_FLAG)
			S9xSA1Trace();
	#endif

		uint8				Op;
		struct SOpcodes	*Opcodes;

		if (SA1.PCBase)
		{
			SA1OpenBus = Op = SA1.PCBase[Registers.PCw];
			Opcodes = SA1.S9xOpcodes;
			SA1.Cycles += SA1.MemSpeed;
		}
		else
		{
			Op = S9xSA1GetByte(Registers.PBPC);
			Opcodes = S9xOpcodesSlow;
		}

#ifdef _EE
		if ((SA1Registers.PCw & MEMMAP_MASK) >= MEMMAP_BLOCK_SIZE - 4 &&
		    (SA1Registers.PCw & MEMMAP_MASK) + SA1.S9xOpLengths[Op] >= MEMMAP_BLOCK_SIZE)
#else
		if ((SA1Registers.PCw & MEMMAP_MASK) + SA1.S9xOpLengths[Op] >= MEMMAP_BLOCK_SIZE)
#endif
		{
			uint32	oldPC = SA1Registers.PBPC;
			S9xSA1SetPCBase(SA1Registers.PBPC);
			SA1Registers.PBPC = oldPC;
			Opcodes = S9xSA1OpcodesSlow;
		}

		Registers.PCw++;
		(*Opcodes[Op].S9xOpcode)();
	}

	S9xSA1UpdateTimer();
}

static void S9xSA1UpdateTimer (void) // FIXME
{
	SA1.PrevHCounter = SA1.HCounter;

	if (Memory.FillRAM[0x2210] & 0x80)
	{
		SA1.HCounter += (SA1.Cycles - SA1.PrevCycles);
	#ifdef _EE
		while (SA1.HCounter >= 0x800)
	#else
		if (SA1.HCounter >= 0x800)
	#endif
		{
			SA1.HCounter -= 0x800;
			SA1.PrevHCounter -= 0x800;
			if (++SA1.VCounter >= 0x200)
				SA1.VCounter = 0;
		}
	}
	else
	{
		SA1.HCounter += (SA1.Cycles - SA1.PrevCycles);
	#ifdef _EE
		while (SA1.HCounter >= Timings.H_Max_Master)
	#else
		if (SA1.HCounter >= Timings.H_Max_Master)
	#endif
		{
			SA1.HCounter -= Timings.H_Max_Master;
			SA1.PrevHCounter -= Timings.H_Max_Master;
			if (++SA1.VCounter >= Timings.V_Max_Master)
				SA1.VCounter = 0;
		}
	}

	SA1.PrevCycles = SA1.Cycles;

	bool8	thisIRQ = Memory.FillRAM[0x2210] & 0x03;

	if (Memory.FillRAM[0x2210] & 0x01)
	{
		if (SA1.PrevHCounter >= SA1.HTimerIRQPos * ONE_DOT_CYCLE || SA1.HCounter < SA1.HTimerIRQPos * ONE_DOT_CYCLE)
			thisIRQ = FALSE;
	}

	if (Memory.FillRAM[0x2210] & 0x02)
	{
		if (SA1.VCounter != SA1.VTimerIRQPos * ONE_DOT_CYCLE)
			thisIRQ = FALSE;
	}

	// SA-1 Timer IRQ control
	if (!SA1.TimerIRQLastState && thisIRQ)
	{
		Memory.FillRAM[0x2301] |= 0x40;
		if (Memory.FillRAM[0x220a] & 0x40)
		{
			Memory.FillRAM[0x220b] &= ~0x40;
		#ifdef DEBUGGER
			S9xTraceFormattedMessage("--- SA-1 Timer IRQ triggered  prev HC:%04d  curr HC:%04d  HTimer:%d Pos:%04d  VTimer:%d Pos:%03d",
				SA1.PrevHCounter, SA1.HCounter,
				(Memory.FillRAM[0x2210] & 0x01) ? 1 : 0, SA1.HTimerIRQPos * ONE_DOT_CYCLE,
				(Memory.FillRAM[0x2210] & 0x02) ? 1 : 0, SA1.VTimerIRQPos);
		#endif
		}
	}

	SA1.TimerIRQLastState = thisIRQ;
}
