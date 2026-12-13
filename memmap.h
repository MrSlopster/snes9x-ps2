/*****************************************************************************\
     Snes9x - Portable Super Nintendo Entertainment System (TM) emulator.
                This file is licensed under the Snes9x License.
   For further information, consult the LICENSE file in the root directory.
\*****************************************************************************/

#ifndef _MEMMAP_H_
#define _MEMMAP_H_

#define MEMMAP_BLOCK_SIZE	(0x1000)
#define MEMMAP_NUM_BLOCKS	(0x1000000 / MEMMAP_BLOCK_SIZE)
#define MEMMAP_SHIFT		(12)
#define MEMMAP_MASK			(MEMMAP_BLOCK_SIZE - 1)

#include <string>
#include <vector>
#include <cstdint>

#ifdef _MIPS_ARCH_R5900
/* PS2: SNES Low WRAM ($0000-$1FFF, 8 KB) lives in the top half of EE
 * scratchpad RAM (0x70002000-0x70003FFF): zero D-cache misses on every
 * direct-page, stack and low-RAM access. Upper WRAM ($2000-$1FFFF) stays
 * in Memory.RAM; save states copy the 8 KB back and forth. */
#define S9xLowWRAM ((uint8 *) 0x70002000)
extern "C" void ps2_jit_wram_write_hit(uint32_t page);
extern "C" void ps2_jit_wram_write_hit_addr16(uint32_t addr24);
static inline void S9xJitCheckWRAMWrite(uint32_t addr24)
{
	if (__builtin_expect((addr24 >> 17) == 0x3Fu, 0))
	{
		uint32_t page = (addr24 >> 10) & 0x7Fu;
		if (__builtin_expect(((const uint8_t *)0x70001F40u)[page] != 0, 0))
		{
			if (page < 8u)
			{
				uint32_t a13 = addr24 & 0x1FFFu;
				if ((((const uint8_t *)0x70001F20u)[a13 >> 8] >> ((a13 >> 5) & 7u)) & 1u)
					ps2_jit_wram_write_hit(page);
			}
			else
				ps2_jit_wram_write_hit(page);
		}
	}
	else if (__builtin_expect(*(const uint8_t *)0x70001F14u != 0, 0))
	{
		if ((addr24 & 0x40E000u) == 0u)
		{
			uint32_t a13 = addr24 & 0x1FFFu;
			uint8_t m = ((const uint8_t *)0x70001F20u)[a13 >> 8];
			if (__builtin_expect(((m >> ((a13 >> 5) & 7u)) & 1u) != 0, 0))
				ps2_jit_wram_write_hit(a13 >> 10);
		}
	}
}
static inline void S9xJitCheckWRAMWrite16(uint32_t addr24)
{
	if (__builtin_expect((addr24 >> 17) == 0x3Fu, 0))
	{
		uint32_t p0 = (addr24 >> 10) & 0x7Fu;
		uint32_t p1 = ((addr24 + 1u) >> 10) & 0x7Fu;
		const uint8_t *wcode = (const uint8_t *)0x70001F40u;
		if (__builtin_expect((wcode[p0] | wcode[p1]) != 0, 0))
		{
			if (p0 < 8u)
			{
				uint32_t a0 = addr24 & 0x1FFFu;
				const uint8_t *lwcode = (const uint8_t *)0x70001F20u;
				uint32_t hit = (lwcode[a0 >> 8] >> ((a0 >> 5) & 7u)) & 1u;
				if (a0 < 0x1FFFu)
					hit |= (lwcode[(a0 + 1u) >> 8] >> (((a0 + 1u) >> 5) & 7u)) & 1u;
				else if (wcode[8] != 0)
					hit = 1u;
				if (hit)
					ps2_jit_wram_write_hit_addr16(addr24);
			}
			else
				ps2_jit_wram_write_hit_addr16(addr24);
		}
	}
	else if (__builtin_expect(*(const uint8_t *)0x70001F14u != 0, 0))
	{
		if ((addr24 & 0x40E000u) == 0u)
		{
			uint32_t a0 = addr24 & 0x1FFFu;
			uint32_t a1 = (addr24 + 1u) & 0x1FFFu;
			const uint8_t *lwcode = (const uint8_t *)0x70001F20u;
			uint32_t hit = ((lwcode[a0 >> 8] >> ((a0 >> 5) & 7u)) |
			                (lwcode[a1 >> 8] >> ((a1 >> 5) & 7u))) & 1u;
			if (__builtin_expect(hit != 0, 0))
				ps2_jit_wram_write_hit_addr16(a0);
		}
	}
}
#elif defined(_EE)
#define S9xLowWRAM (Memory.RAM)
#endif

struct CMemory
{
#ifdef _EE
	enum
	{ MAX_ROM_SIZE = 0x900000 };
#else
	enum
	{ MAX_ROM_SIZE = 0x1000000 };
#endif

	enum file_formats
	{ FILE_ZIP, FILE_JMA, FILE_DEFAULT };

	enum
	{ NOPE, YEAH, BIGFIRST, SMALLFIRST };

	enum
	{ MAP_TYPE_I_O, MAP_TYPE_ROM, MAP_TYPE_RAM };

	enum
	{
		MAP_CPU,
		MAP_PPU,
		MAP_LOROM_SRAM,
		MAP_LOROM_SRAM_B,
		MAP_HIROM_SRAM,
		MAP_DSP,
		MAP_SA1RAM,
		MAP_BWRAM,
		MAP_BWRAM_BITMAP,
		MAP_BWRAM_BITMAP2,
		MAP_SPC7110_ROM,
		MAP_SPC7110_DRAM,
		MAP_RONLY_SRAM,
		MAP_C4,
		MAP_OBC_RAM,
		MAP_SETA_DSP,
		MAP_SETA_RISC,
		MAP_BSX,
		MAP_NONE,
		MAP_LAST
	};

	uint8	NSRTHeader[32];
	int32	HeaderCount;

	uint8	RAM[0x20000];
	std::vector<uint8_t> ROMStorage;
	uint8   *ROM;
	std::vector<uint8_t> SRAMStorage;
	uint8	*SRAM;
	const size_t SRAM_SIZE = 0x80000;
#ifdef _MIPS_ARCH_R5900
	uint8	VRAM[0x10000] __attribute__((aligned(16)));
#else
	uint8	VRAM[0x10000];
#endif
	uint8	*FillRAM;
	uint8	*BWRAM;
	uint8	*C4RAM;
	uint8	*OBC1RAM;
	uint8	*BSRAM;
	uint8	*BIOSROM;

	uint8	*Map[MEMMAP_NUM_BLOCKS];
	uint8	*WriteMap[MEMMAP_NUM_BLOCKS];
	uint8	BlockIsRAM[MEMMAP_NUM_BLOCKS];
	uint8	BlockIsROM[MEMMAP_NUM_BLOCKS];
	uint8	ExtendedFormat;

	std::string ROMFilename;
	char	ROMName[ROM_NAME_LEN];
	char	ROMId[5];
	int32	CompanyId;
	uint8	ROMRegion;
	uint8	ROMSpeed;
	uint8	ROMType;
	uint8	ROMSize;
	uint32	ROMChecksum;
	uint32	ROMComplementChecksum;
	uint32	ROMCRC32;
	unsigned char ROMSHA256[32];
	int32	ROMFramesPerSecond;

	bool8	HiROM;
	bool8	LoROM;
	uint8	SRAMSize;
	uint32	SRAMMask;
	uint32	CalculatedSize;
	uint32	CalculatedChecksum;

	// ports can assign this to perform some custom action upon loading a ROM (such as adjusting controls)
	void	(*PostRomInitFunc) (void);

	bool8	Init (void);
	void	Deinit (void);

	int		ScoreHiROM (bool8, int32 romoff = 0);
	int		ScoreLoROM (bool8, int32 romoff = 0);
	int		First512BytesCountZeroes() const;
	uint32	HeaderRemove (uint32, uint8 *);
	uint32	FileLoader (uint8 *, const char *, uint32);
    bool8   LoadROMMem (const uint8 *, uint32, const char* optional_rom_filename = NULL);
	bool8	LoadROM (const char *);
    bool8	LoadROMInt (int32);
    bool8   LoadMultiCartMem (const uint8 *, uint32, const uint8 *, uint32, const uint8 *, uint32);
	bool8	LoadMultiCart (const char *, const char *);
    bool8	LoadMultiCartInt ();
	bool8	LoadSufamiTurbo ();
	bool8	LoadBSCart ();
	bool8	LoadGNEXT ();
	bool8	LoadSRAM (const char *);
	bool8	SaveSRAM (const char *);
	void	ClearSRAM (bool8 onlyNonSavedSRAM = 0);
	bool8	LoadSRTC (void);
	bool8	SaveSRTC (void);
	bool8	SaveMPAK (const char *);

	void	ParseSNESHeader (uint8 *);
	void	InitROM (void);

	uint32	map_mirror (uint32, uint32);
	void	map_lorom (uint32, uint32, uint32, uint32, uint32);
	void	map_hirom (uint32, uint32, uint32, uint32, uint32);
	void	map_lorom_offset (uint32, uint32, uint32, uint32, uint32, uint32);
	void	map_hirom_offset (uint32, uint32, uint32, uint32, uint32, uint32);
	void	map_space (uint32, uint32, uint32, uint32, uint8 *);
	void	map_index (uint32, uint32, uint32, uint32, int, int);
	void	map_System (void);
	void	map_WRAM (void);
	void	map_LoROMSRAM (void);
	void	map_HiROMSRAM (void);
	void	map_DSP (void);
	void	map_C4 (void);
	void	map_OBC1 (void);
	void	map_SetaRISC (void);
	void	map_SetaDSP (void);
	void	map_WriteProtectROM (void);
	void	Map_Initialize (void);
	void	Map_LoROMMap (void);
	void	Map_NoMAD1LoROMMap (void);
	void	Map_JumboLoROMMap (void);
	void	Map_ROM24MBSLoROMMap (void);
	void	Map_SRAM512KLoROMMap (void);
	void	Map_SufamiTurboLoROMMap (void);
	void	Map_SufamiTurboPseudoLoROMMap (void);
	void	Map_SuperFXLoROMMap (void);
	void	Map_SetaDSPLoROMMap (void);
	void	Map_SDD1LoROMMap (void);
	void	Map_SDD1DecompressedMap (void);
	void	Map_SA1LoROMMap (void);
	void	Map_BSSA1LoROMMap (void);
	void	Map_HiROMMap (void);
	void	Map_ExtendedHiROMMap (void);
	void	Map_SPC7110HiROMMap (void);
	void	Map_BSCartLoROMMap(uint8);
	void	Map_BSCartHiROMMap(void);

	uint16	checksum_calc_sum (uint8 *, uint32);
	uint16	checksum_mirror_sum (uint8 *, uint32 &, uint32 mask = 0x800000);
	void	Checksum_Calculate (void);

	bool8	match_na (const char *);
	bool8	match_nn (const char *);
	bool8	match_nc (const char *);
	bool8	match_id (const char *);
	void	ApplyROMFixes (void);
    std::string SafeString(std::string s, bool allow_jis = false);
	void	CheckForAnyPatch (const char *, bool8, int32 &);

	void	MakeRomInfoText (char *);
	std::string GetMultilineROMInfo();

	const char *	MapType (void);
	const char *	StaticRAMSize (void);
	const char *	Size (void);
	const char *	Revision (void);
	const char *	KartContents (void);
	const char *	Country (void);
	const char *	PublishingCompany (void);
};

struct SMulti
{
	int		cartType;
	int32	cartSizeA, cartSizeB;
	int32	sramSizeA, sramSizeB;
	uint32	sramMaskA, sramMaskB;
	uint32	cartOffsetA, cartOffsetB;
	uint8	*sramA, *sramB;
	char	fileNameA[PATH_MAX + 1], fileNameB[PATH_MAX + 1];
};

extern CMemory	Memory;
extern SMulti	Multi;

inline bool S9xInterlaceField()
{
	return (Memory.FillRAM[0x213F] & 0x80) >> 7;
}

void S9xAutoSaveSRAM (void);
bool8 LoadZip(const char *, uint32 *, uint8 *, uint32);

enum s9xwrap_t
{
	WRAP_NONE,
	WRAP_BANK,
	WRAP_PAGE
};

enum s9xwriteorder_t
{
	WRITE_01,
	WRITE_10
};

#include "getset.h"

#endif
