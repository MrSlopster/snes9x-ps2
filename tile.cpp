/*****************************************************************************\
     Snes9x - Portable Super Nintendo Entertainment System (TM) emulator.
                This file is licensed under the Snes9x License.
   For further information, consult the LICENSE file in the root directory.
\*****************************************************************************/

#include "tileimpl.h"

using namespace TileImpl;

namespace {

	uint32	pixbit[8][16];
	uint8	hrbit_odd[256];
	uint8	hrbit_even[256];

	// Here are the tile converters, selected by S9xSelectTileConverter().
	// Really, except for the definition of DOBIT and the number of times it is called, they're all the same.

	#define DOBIT(n, i) \
		if ((pix = *(tp + (n)))) \
		{ \
			p1 |= pixbit[(i)][pix >> 4]; \
			p2 |= pixbit[(i)][pix & 0xf]; \
		}

#ifdef _MIPS_ARCH_R5900
	/* R5900 128-bit MMI bitplane transpose: loads 16-byte bitplane pairs
	 * with lq, extracts 8-row pixel columns in 64-bit GPRs (zero LUT loads,
	 * zero D-cache footprint), and transposes all 8x8 pixels into pCache
	 * with pextlb/pextlh/pextlw + 4x sq. */
	static alwaysinline void mmi_split_bp_pair(const uint8 *tp16, uint64 &bp0, uint64 &bp1)
	{
		uint64 mask = 0x00ff00ff00ff00ffULL;
		__asm__ __volatile__(
			"pcpyld %0, %2, %2\n\t"
			"lq     $8, 0(%3)\n\t"
			"pand   $9, $8, %0\n\t"
			"psrlh  $10, $8, 8\n\t"
			"ppacb  $8, $10, $9\n\t"
			"daddu  %0, $8, $0\n\t"
			"pcpyud %1, $8, $8\n\t"
			: "=&r"(bp0), "=&r"(bp1)
			: "r"(mask), "r"(tp16)
			: "$8", "$9", "$10");
	}

	static alwaysinline void mmi_store_cols_8x8(uint8 *dst64, uint64 c0, uint64 c1, uint64 c2, uint64 c3,
						    uint64 c4, uint64 c5, uint64 c6, uint64 c7)
	{
		__asm__ __volatile__(
			"pextlb $8,  %2, %1\n\t"
			"pextlb $9,  %4, %3\n\t"
			"pextlb $10, %6, %5\n\t"
			"pextlb $11, %8, %7\n\t"
			"pextlh $12, $9,  $8\n\t"
			"pextuh $13, $9,  $8\n\t"
			"pextlh $14, $11, $10\n\t"
			"pextuh $15, $11, $10\n\t"
			"pextlw $8,  $14, $12\n\t"
			"pextuw $9,  $14, $12\n\t"
			"pextlw $10, $15, $13\n\t"
			"pextuw $11, $15, $13\n\t"
			"sq     $8,   0(%0)\n\t"
			"sq     $9,  16(%0)\n\t"
			"sq     $10, 32(%0)\n\t"
			"sq     $11, 48(%0)\n\t"
			:
			: "r"(dst64), "r"(c0), "r"(c1), "r"(c2), "r"(c3), "r"(c4), "r"(c5), "r"(c6), "r"(c7)
			: "$8", "$9", "$10", "$11", "$12", "$13", "$14", "$15", "memory");
	}
#endif

	uint8 ConvertTile2 (uint8 *pCache, uint32 TileAddr, uint32)
	{
		uint8	*tp      = &Memory.VRAM[TileAddr];
#ifdef _MIPS_ARCH_R5900
		if (__builtin_expect((((uintptr_t)tp | (uintptr_t)pCache) & 15u) == 0, 1))
		{
			uint64 b0, b1;
			mmi_split_bp_pair(tp, b0, b1);
			if ((b0 | b1) == 0)
				return BLANK_TILE;
			const uint64 m0 = 0x0101010101010101ULL;
			const uint64 m1 = 0x0202020202020202ULL;
			uint64 c0 = ((b0 >> 7) & m0) | ((b1 >> 6) & m1);
			uint64 c1 = ((b0 >> 6) & m0) | ((b1 >> 5) & m1);
			uint64 c2 = ((b0 >> 5) & m0) | ((b1 >> 4) & m1);
			uint64 c3 = ((b0 >> 4) & m0) | ((b1 >> 3) & m1);
			uint64 c4 = ((b0 >> 3) & m0) | ((b1 >> 2) & m1);
			uint64 c5 = ((b0 >> 2) & m0) | ((b1 >> 1) & m1);
			uint64 c6 = ((b0 >> 1) & m0) | (b1 & m1);
			uint64 c7 = (b0 & m0) | ((b1 << 1) & m1);
			mmi_store_cols_8x8(pCache, c0, c1, c2, c3, c4, c5, c6, c7);
			return TRUE;
		}
#endif
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		for (line = 8; line != 0; line--, tp += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	uint8 ConvertTile4 (uint8 *pCache, uint32 TileAddr, uint32)
	{
		uint8	*tp      = &Memory.VRAM[TileAddr];
#ifdef _MIPS_ARCH_R5900
		if (__builtin_expect((((uintptr_t)tp | (uintptr_t)pCache) & 15u) == 0, 1))
		{
			uint64 b0, b1, b2, b3;
			mmi_split_bp_pair(tp, b0, b1);
			mmi_split_bp_pair(tp + 16, b2, b3);
			if ((b0 | b1 | b2 | b3) == 0)
				return BLANK_TILE;
			const uint64 m0 = 0x0101010101010101ULL;
			const uint64 m1 = 0x0202020202020202ULL;
			const uint64 m2 = 0x0404040404040404ULL;
			const uint64 m3 = 0x0808080808080808ULL;
			uint64 c0 = ((b0 >> 7) & m0) | ((b1 >> 6) & m1) | ((b2 >> 5) & m2) | ((b3 >> 4) & m3);
			uint64 c1 = ((b0 >> 6) & m0) | ((b1 >> 5) & m1) | ((b2 >> 4) & m2) | ((b3 >> 3) & m3);
			uint64 c2 = ((b0 >> 5) & m0) | ((b1 >> 4) & m1) | ((b2 >> 3) & m2) | ((b3 >> 2) & m3);
			uint64 c3 = ((b0 >> 4) & m0) | ((b1 >> 3) & m1) | ((b2 >> 2) & m2) | ((b3 >> 1) & m3);
			uint64 c4 = ((b0 >> 3) & m0) | ((b1 >> 2) & m1) | ((b2 >> 1) & m2) | (b3 & m3);
			uint64 c5 = ((b0 >> 2) & m0) | ((b1 >> 1) & m1) | (b2 & m2) | ((b3 << 1) & m3);
			uint64 c6 = ((b0 >> 1) & m0) | (b1 & m1) | ((b2 << 1) & m2) | ((b3 << 2) & m3);
			uint64 c7 = (b0 & m0) | ((b1 << 1) & m1) | ((b2 << 2) & m2) | ((b3 << 3) & m3);
			mmi_store_cols_8x8(pCache, c0, c1, c2, c3, c4, c5, c6, c7);
			return TRUE;
		}
#endif
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		for (line = 8; line != 0; line--, tp += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			DOBIT(16, 2);
			DOBIT(17, 3);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	uint8 ConvertTile8 (uint8 *pCache, uint32 TileAddr, uint32)
	{
		uint8	*tp      = &Memory.VRAM[TileAddr];
#ifdef _MIPS_ARCH_R5900
		if (__builtin_expect((((uintptr_t)tp | (uintptr_t)pCache) & 15u) == 0, 1))
		{
			uint64 b0, b1, b2, b3, b4, b5, b6, b7;
			mmi_split_bp_pair(tp, b0, b1);
			mmi_split_bp_pair(tp + 16, b2, b3);
			mmi_split_bp_pair(tp + 32, b4, b5);
			mmi_split_bp_pair(tp + 48, b6, b7);
			if ((b0 | b1 | b2 | b3 | b4 | b5 | b6 | b7) == 0)
				return BLANK_TILE;
			const uint64 m0 = 0x0101010101010101ULL;
			const uint64 m1 = 0x0202020202020202ULL;
			const uint64 m2 = 0x0404040404040404ULL;
			const uint64 m3 = 0x0808080808080808ULL;
			const uint64 m4 = 0x1010101010101010ULL;
			const uint64 m5 = 0x2020202020202020ULL;
			const uint64 m6 = 0x4040404040404040ULL;
			const uint64 m7 = 0x8080808080808080ULL;
			uint64 c0 = ((b0 >> 7) & m0) | ((b1 >> 6) & m1) | ((b2 >> 5) & m2) | ((b3 >> 4) & m3) |
				    ((b4 >> 3) & m4) | ((b5 >> 2) & m5) | ((b6 >> 1) & m6) | (b7 & m7);
			uint64 c1 = ((b0 >> 6) & m0) | ((b1 >> 5) & m1) | ((b2 >> 4) & m2) | ((b3 >> 3) & m3) |
				    ((b4 >> 2) & m4) | ((b5 >> 1) & m5) | (b6 & m6) | ((b7 << 1) & m7);
			uint64 c2 = ((b0 >> 5) & m0) | ((b1 >> 4) & m1) | ((b2 >> 3) & m2) | ((b3 >> 2) & m3) |
				    ((b4 >> 1) & m4) | (b5 & m5) | ((b6 << 1) & m6) | ((b7 << 2) & m7);
			uint64 c3 = ((b0 >> 4) & m0) | ((b1 >> 3) & m1) | ((b2 >> 2) & m2) | ((b3 >> 1) & m3) |
				    (b4 & m4) | ((b5 << 1) & m5) | ((b6 << 2) & m6) | ((b7 << 3) & m7);
			uint64 c4 = ((b0 >> 3) & m0) | ((b1 >> 2) & m1) | ((b2 >> 1) & m2) | (b3 & m3) |
				    ((b4 << 1) & m4) | ((b5 << 2) & m5) | ((b6 << 3) & m6) | ((b7 << 4) & m7);
			uint64 c5 = ((b0 >> 2) & m0) | ((b1 >> 1) & m1) | (b2 & m2) | ((b3 << 1) & m3) |
				    ((b4 << 2) & m4) | ((b5 << 3) & m5) | ((b6 << 4) & m6) | ((b7 << 5) & m7);
			uint64 c6 = ((b0 >> 1) & m0) | (b1 & m1) | ((b2 << 1) & m2) | ((b3 << 2) & m3) |
				    ((b4 << 3) & m4) | ((b5 << 4) & m5) | ((b6 << 5) & m6) | ((b7 << 6) & m7);
			uint64 c7 = (b0 & m0) | ((b1 << 1) & m1) | ((b2 << 2) & m2) | ((b3 << 3) & m3) |
				    ((b4 << 4) & m4) | ((b5 << 5) & m5) | ((b6 << 6) & m6) | ((b7 << 7) & m7);
			mmi_store_cols_8x8(pCache, c0, c1, c2, c3, c4, c5, c6, c7);
			return TRUE;
		}
#endif
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		for (line = 8; line != 0; line--, tp += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			DOBIT(16, 2);
			DOBIT(17, 3);
			DOBIT(32, 4);
			DOBIT(33, 5);
			DOBIT(48, 6);
			DOBIT(49, 7);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	#undef DOBIT

	#define DOBIT(n, i) \
		if ((pix = hrbit_odd[*(tp1 + (n))])) \
			p1 |= pixbit[(i)][pix]; \
		if ((pix = hrbit_odd[*(tp2 + (n))])) \
			p2 |= pixbit[(i)][pix];

	uint8 ConvertTile2h_odd (uint8 *pCache, uint32 TileAddr, uint32 Tile)
	{
		uint8	*tp1     = &Memory.VRAM[TileAddr], *tp2;
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		if (Tile == 0x3ff)
			tp2 = tp1 - (0x3ff << 4);
		else
			tp2 = tp1 + (1 << 4);

		for (line = 8; line != 0; line--, tp1 += 2, tp2 += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	uint8 ConvertTile4h_odd (uint8 *pCache, uint32 TileAddr, uint32 Tile)
	{
		uint8	*tp1     = &Memory.VRAM[TileAddr], *tp2;
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		if (Tile == 0x3ff)
			tp2 = tp1 - (0x3ff << 5);
		else
			tp2 = tp1 + (1 << 5);

		for (line = 8; line != 0; line--, tp1 += 2, tp2 += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			DOBIT(16, 2);
			DOBIT(17, 3);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	#undef DOBIT

	#define DOBIT(n, i) \
		if ((pix = hrbit_even[*(tp1 + (n))])) \
			p1 |= pixbit[(i)][pix]; \
		if ((pix = hrbit_even[*(tp2 + (n))])) \
			p2 |= pixbit[(i)][pix];

	uint8 ConvertTile2h_even (uint8 *pCache, uint32 TileAddr, uint32 Tile)
	{
		uint8	*tp1     = &Memory.VRAM[TileAddr], *tp2;
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		if (Tile == 0x3ff)
			tp2 = tp1 - (0x3ff << 4);
		else
			tp2 = tp1 + (1 << 4);

		for (line = 8; line != 0; line--, tp1 += 2, tp2 += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	uint8 ConvertTile4h_even (uint8 *pCache, uint32 TileAddr, uint32 Tile)
	{
		uint8	*tp1     = &Memory.VRAM[TileAddr], *tp2;
		uint32			*p       = (uint32 *) pCache;
		uint32			non_zero = 0;
		uint8			line;

		if (Tile == 0x3ff)
			tp2 = tp1 - (0x3ff << 5);
		else
			tp2 = tp1 + (1 << 5);

		for (line = 8; line != 0; line--, tp1 += 2, tp2 += 2)
		{
			uint32			p1 = 0;
			uint32			p2 = 0;
			uint8	pix;

			DOBIT( 0, 0);
			DOBIT( 1, 1);
			DOBIT(16, 2);
			DOBIT(17, 3);
			*p++ = p1;
			*p++ = p2;
			non_zero |= p1 | p2;
		}

		return (non_zero ? TRUE : BLANK_TILE);
	}

	#undef DOBIT

} // anonymous namespace

#ifdef _EE
uint8 S9xConvertTile2 (uint8 *pCache, uint32 TileAddr, uint32 Tile)
{
	return ConvertTile2(pCache, TileAddr, Tile);
}

uint8 S9xConvertTile4 (uint8 *pCache, uint32 TileAddr, uint32 Tile)
{
	return ConvertTile4(pCache, TileAddr, Tile);
}
#endif

void S9xInitTileRenderer (void)
{
	int	i;

	for (i = 0; i < 16; i++)
	{
		uint32	b = 0;

	#ifdef LSB_FIRST
		if (i & 8)
			b |= 1;
		if (i & 4)
			b |= 1 << 8;
		if (i & 2)
			b |= 1 << 16;
		if (i & 1)
			b |= 1 << 24;
	#else
		if (i & 8)
			b |= 1 << 24;
		if (i & 4)
			b |= 1 << 16;
		if (i & 2)
			b |= 1 << 8;
		if (i & 1)
			b |= 1;
	#endif

		for (uint8 bitshift = 0; bitshift < 8; bitshift++)
			pixbit[bitshift][i] = b << bitshift;
	}

	for (i = 0; i < 256; i++)
	{
		uint8	m = 0;
		uint8	s = 0;

		if (i & 0x80)
			s |= 8;
		if (i & 0x40)
			m |= 8;
		if (i & 0x20)
			s |= 4;
		if (i & 0x10)
			m |= 4;
		if (i & 0x08)
			s |= 2;
		if (i & 0x04)
			m |= 2;
		if (i & 0x02)
			s |= 1;
		if (i & 0x01)
			m |= 1;

		hrbit_odd[i]  = m;
		hrbit_even[i] = s;
	}
}

// Functions to select which converter and renderer to use.
extern template struct TileImpl::Renderers<DrawTile16, Normal1x1>;
extern template struct TileImpl::Renderers<DrawClippedTile16, Normal1x1>;
extern template struct TileImpl::Renderers<DrawMosaicPixel16, Normal1x1>;
extern template struct TileImpl::Renderers<DrawBackdrop16, Normal1x1>;
extern template struct TileImpl::Renderers<DrawMode7MosaicBG1, Normal1x1>;
extern template struct TileImpl::Renderers<DrawMode7BG1, Normal1x1>;
extern template struct TileImpl::Renderers<DrawMode7MosaicBG2, Normal1x1>;
extern template struct TileImpl::Renderers<DrawMode7BG2, Normal1x1>;

extern template struct TileImpl::Renderers<DrawTile16, Normal2x1>;
extern template struct TileImpl::Renderers<DrawClippedTile16, Normal2x1>;
extern template struct TileImpl::Renderers<DrawMosaicPixel16, Normal2x1>;
extern template struct TileImpl::Renderers<DrawBackdrop16, Normal2x1>;
extern template struct TileImpl::Renderers<DrawMode7MosaicBG1, Normal2x1>;
extern template struct TileImpl::Renderers<DrawMode7BG1, Normal2x1>;
extern template struct TileImpl::Renderers<DrawMode7MosaicBG2, Normal2x1>;
extern template struct TileImpl::Renderers<DrawMode7BG2, Normal2x1>;
extern template struct TileImpl::Renderers<DrawTile16, Interlace>;
extern template struct TileImpl::Renderers<DrawClippedTile16, Interlace>;
extern template struct TileImpl::Renderers<DrawMosaicPixel16, Interlace>;

extern template struct TileImpl::Renderers<DrawTile16, Hires>;
extern template struct TileImpl::Renderers<DrawClippedTile16, Hires>;
extern template struct TileImpl::Renderers<DrawMosaicPixel16, Hires>;
extern template struct TileImpl::Renderers<DrawBackdrop16, Hires>;
extern template struct TileImpl::Renderers<DrawMode7MosaicBG1, Hires>;
extern template struct TileImpl::Renderers<DrawMode7BG1, Hires>;
extern template struct TileImpl::Renderers<DrawMode7MosaicBG2, Hires>;
extern template struct TileImpl::Renderers<DrawMode7BG2, Hires>;
extern template struct TileImpl::Renderers<DrawTile16, HiresInterlace>;
extern template struct TileImpl::Renderers<DrawClippedTile16, HiresInterlace>;
extern template struct TileImpl::Renderers<DrawMosaicPixel16, HiresInterlace>;

void S9xSelectTileRenderers (int BGMode, bool8 sub, bool8 obj)
{
	void	(**DT)		(uint32, uint32, uint32, uint32);
	void	(**DCT)		(uint32, uint32, uint32, uint32, uint32, uint32);
	void	(**DMP)		(uint32, uint32, uint32, uint32, uint32, uint32);
	void	(**DB)		(uint32, uint32, uint32);
	void	(**DM7BG1)	(uint32, uint32, int);
	void	(**DM7BG2)	(uint32, uint32, int);
	bool8	M7M1, M7M2;

	M7M1 = PPU.BGMosaic[0] && PPU.Mosaic > 1;
	M7M2 = PPU.BGMosaic[1] && PPU.Mosaic > 1;

	bool8 interlace = obj ? FALSE : IPPU.Interlace;
	bool8 hires = !sub && (BGMode == 5 || BGMode == 6 || IPPU.PseudoHires);

	if (!IPPU.DoubleWidthPixels)	// normal width
	{
		DT     = Renderers<DrawTile16, Normal1x1>::Functions;
		DCT    = Renderers<DrawClippedTile16, Normal1x1>::Functions;
		DMP    = Renderers<DrawMosaicPixel16, Normal1x1>::Functions;
		DB     = Renderers<DrawBackdrop16, Normal1x1>::Functions;
		DM7BG1 = M7M1 ? Renderers<DrawMode7MosaicBG1, Normal1x1>::Functions : Renderers<DrawMode7BG1, Normal1x1>::Functions;
		DM7BG2 = M7M2 ? Renderers<DrawMode7MosaicBG2, Normal1x1>::Functions : Renderers<DrawMode7BG2, Normal1x1>::Functions;
		GFX.LinesPerTile = 8;
	}
	else if(hires)					// hires double width
	{
		if (interlace)
		{
			DT     = Renderers<DrawTile16, HiresInterlace>::Functions;
			DCT    = Renderers<DrawClippedTile16, HiresInterlace>::Functions;
			DMP    = Renderers<DrawMosaicPixel16, HiresInterlace>::Functions;
			DB     = Renderers<DrawBackdrop16, Hires>::Functions;
			DM7BG1 = M7M1 ? Renderers<DrawMode7MosaicBG1, Hires>::Functions : Renderers<DrawMode7BG1, Hires>::Functions;
			DM7BG2 = M7M2 ? Renderers<DrawMode7MosaicBG2, Hires>::Functions : Renderers<DrawMode7BG2, Hires>::Functions;
			GFX.LinesPerTile = 4;
		}
		else
		{
			DT     = Renderers<DrawTile16, Hires>::Functions;
			DCT    = Renderers<DrawClippedTile16, Hires>::Functions;
			DMP    = Renderers<DrawMosaicPixel16, Hires>::Functions;
			DB     = Renderers<DrawBackdrop16, Hires>::Functions;
			DM7BG1 = M7M1 ? Renderers<DrawMode7MosaicBG1, Hires>::Functions : Renderers<DrawMode7BG1, Hires>::Functions;
			DM7BG2 = M7M2 ? Renderers<DrawMode7MosaicBG2, Hires>::Functions : Renderers<DrawMode7BG2, Hires>::Functions;
			GFX.LinesPerTile = 8;
		}
	}
	else							// normal double width
	{
		if (interlace)
		{
			DT     = Renderers<DrawTile16, Interlace>::Functions;
			DCT    = Renderers<DrawClippedTile16, Interlace>::Functions;
			DMP    = Renderers<DrawMosaicPixel16, Interlace>::Functions;
			DB     = Renderers<DrawBackdrop16, Normal2x1>::Functions;
			DM7BG1 = M7M1 ? Renderers<DrawMode7MosaicBG1, Normal2x1>::Functions : Renderers<DrawMode7BG1, Normal2x1>::Functions;
			DM7BG2 = M7M2 ? Renderers<DrawMode7MosaicBG2, Normal2x1>::Functions : Renderers<DrawMode7BG2, Normal2x1>::Functions;
			GFX.LinesPerTile = 4;
		}
		else
		{
			DT     = Renderers<DrawTile16, Normal2x1>::Functions;
			DCT    = Renderers<DrawClippedTile16, Normal2x1>::Functions;
			DMP    = Renderers<DrawMosaicPixel16, Normal2x1>::Functions;
			DB     = Renderers<DrawBackdrop16, Normal2x1>::Functions;
			DM7BG1 = M7M1 ? Renderers<DrawMode7MosaicBG1, Normal2x1>::Functions : Renderers<DrawMode7BG1, Normal2x1>::Functions;
			DM7BG2 = M7M2 ? Renderers<DrawMode7MosaicBG2, Normal2x1>::Functions : Renderers<DrawMode7BG2, Normal2x1>::Functions;
			GFX.LinesPerTile = 8;
		}
	}

	GFX.DrawTileNomath        = DT[0];
	GFX.DrawClippedTileNomath = DCT[0];
	GFX.DrawMosaicPixelNomath = DMP[0];
	GFX.DrawBackdropNomath    = DB[0];
	GFX.DrawMode7BG1Nomath    = DM7BG1[0];
	GFX.DrawMode7BG2Nomath    = DM7BG2[0];

	int	i;

	if (!Settings.Transparency)
		i = 0;
	else
	{
		i = (Memory.FillRAM[0x2131] & 0x80) ? 4 : 1;
		if (Memory.FillRAM[0x2131] & 0x40)
		{
			i++;
			if (Memory.FillRAM[0x2130] & 2)
				i++;
		}
		if (IPPU.MaxBrightness != 0xf)
		{
			if (i == 1)
				i = 7;
			else if (i == 3)
				i = 8;
		}

	}

	GFX.DrawTileMath        = DT[i];
	GFX.DrawClippedTileMath = DCT[i];
	GFX.DrawMosaicPixelMath = DMP[i];
	GFX.DrawBackdropMath    = DB[i];
	GFX.DrawMode7BG1Math    = DM7BG1[i];
	GFX.DrawMode7BG2Math    = DM7BG2[i];
}

void S9xSelectTileConverter (int depth, bool8 hires, bool8 sub, bool8 mosaic)
{
	switch (depth)
	{
		case 8:
			BG.ConvertTile      = BG.ConvertTileFlip = ConvertTile8;
			BG.Buffer           = BG.BufferFlip      = IPPU.TileCache[TILE_8BIT];
			BG.Buffered         = BG.BufferedFlip    = IPPU.TileCached[TILE_8BIT];
			BG.TileShift        = 6;
			BG.PaletteShift     = 0;
			BG.PaletteMask      = 0;
			BG.DirectColourMode = Memory.FillRAM[0x2130] & 1;

			break;

		case 4:
			if (hires)
			{
				if (sub || mosaic)
				{
					BG.ConvertTile     = ConvertTile4h_even;
					BG.Buffer          = IPPU.TileCache[TILE_4BIT_EVEN];
					BG.Buffered        = IPPU.TileCached[TILE_4BIT_EVEN];
					BG.ConvertTileFlip = ConvertTile4h_odd;
					BG.BufferFlip      = IPPU.TileCache[TILE_4BIT_ODD];
					BG.BufferedFlip    = IPPU.TileCached[TILE_4BIT_ODD];
				}
				else
				{
					BG.ConvertTile     = ConvertTile4h_odd;
					BG.Buffer          = IPPU.TileCache[TILE_4BIT_ODD];
					BG.Buffered        = IPPU.TileCached[TILE_4BIT_ODD];
					BG.ConvertTileFlip = ConvertTile4h_even;
					BG.BufferFlip      = IPPU.TileCache[TILE_4BIT_EVEN];
					BG.BufferedFlip    = IPPU.TileCached[TILE_4BIT_EVEN];
				}
			}
			else
			{
				BG.ConvertTile = BG.ConvertTileFlip = ConvertTile4;
				BG.Buffer      = BG.BufferFlip      = IPPU.TileCache[TILE_4BIT];
				BG.Buffered    = BG.BufferedFlip    = IPPU.TileCached[TILE_4BIT];
			}

			BG.TileShift        = 5;
			BG.PaletteShift     = 10 - 4;
			BG.PaletteMask      = 7 << 4;
			BG.DirectColourMode = FALSE;

			break;

		case 2:
			if (hires)
			{
				if (sub || mosaic)
				{
					BG.ConvertTile     = ConvertTile2h_even;
					BG.Buffer          = IPPU.TileCache[TILE_2BIT_EVEN];
					BG.Buffered        = IPPU.TileCached[TILE_2BIT_EVEN];
					BG.ConvertTileFlip = ConvertTile2h_odd;
					BG.BufferFlip      = IPPU.TileCache[TILE_2BIT_ODD];
					BG.BufferedFlip    = IPPU.TileCached[TILE_2BIT_ODD];
				}
				else
				{
					BG.ConvertTile     = ConvertTile2h_odd;
					BG.Buffer          = IPPU.TileCache[TILE_2BIT_ODD];
					BG.Buffered        = IPPU.TileCached[TILE_2BIT_ODD];
					BG.ConvertTileFlip = ConvertTile2h_even;
					BG.BufferFlip      = IPPU.TileCache[TILE_2BIT_EVEN];
					BG.BufferedFlip    = IPPU.TileCached[TILE_2BIT_EVEN];
				}
			}
			else
			{
				BG.ConvertTile = BG.ConvertTileFlip = ConvertTile2;
				BG.Buffer      = BG.BufferFlip      = IPPU.TileCache[TILE_2BIT];
				BG.Buffered    = BG.BufferedFlip    = IPPU.TileCached[TILE_2BIT];
			}

			BG.TileShift        = 4;
			BG.PaletteShift     = 10 - 2;
			BG.PaletteMask      = 7 << 2;
			BG.DirectColourMode = FALSE;

			break;
	}
}
