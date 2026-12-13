/* GS renderer (see ps2_gs.h). */

#include <stdio.h>
#include <string.h>
#include <malloc.h>

extern "C" {
#include <kernel.h>
#include <dma.h>
#include <draw.h>
#include <gif_tags.h>
#include <gs_gp.h>
#include <gs_psm.h>
#include <screenshot.h>
}

#include "snes9x.h"
#include "memmap.h"
#include "ppu.h"
#include "gfx.h"
#include "tile.h"

#include "ps2_gs.h"
#include "ps2_video.h"
#include "ps2_menu.h"
#include "ps2_net.h"
#include "ps2_watchdog.h"

int ps2_gs_compare = 0;
Ps2GsStats ps2_gs_stats;

static bool enabled = false;
static const Ps2GsVram *vram = NULL;

/* ---- command stream (VIF1 + VU1 Path 1 + GIF Path 2) ---------------- */

extern "C" {
extern unsigned char ps2_vu1_tiles_bin[];
extern unsigned int size_ps2_vu1_tiles_bin;
}

#define VIF_CMD_NOP                     0x00000000u
#define VIF_CMD_STCYCL(cl, wl)          (0x01000000u | ((u32)(cl) & 0xFFu) | (((u32)(wl) & 0xFFu) << 8))
#define VIF_CMD_OFFSET(off)             (0x02000000u | ((u32)(off) & 0x3FFu))
#define VIF_CMD_BASE(base)              (0x03000000u | ((u32)(base) & 0x3FFu))
#define VIF_CMD_ITOP(n)                 (0x04000000u | ((u32)(n) & 0x3FFu))
#define VIF_CMD_STMOD(m)                (0x05000000u | ((u32)(m) & 3u))
#define VIF_CMD_FLUSH                   0x11000000u
#define VIF_CMD_MSCAL(addr)             (0x14000000u | ((u32)(addr) & 0xFFFFu))
#define VIF_CMD_MPG(addr, num)          (0x4A000000u | (((u32)(num) & 0xFFu) << 16) | ((u32)(addr) & 0xFFFFu))
#define VIF_CMD_DIRECT(qw)              (0x50000000u | ((u32)(qw) & 0xFFFFu))
#define VIF_CMD_UNPACK_V4_32(addr, num) (0x6C000000u | (((u32)(num) & 0xFFu) << 16) | ((u32)(addr) & 0x3FFu))
#define VIF_CMD_UNPACK_V4_32_DBL(num)   (0x6C008000u | (((u32)(num) & 0xFFu) << 16))
#define VIF_CMD_UNPACK_V4_16_DBL(num)   (0x6D008000u | (((u32)(num) & 0xFFu) << 16))

/* VU1 entry points (in 64-bit instruction units, from ps2_vu1_tiles.vsm):
 *   0:  Tile/Sprite/OPT expander (N <= 80: 160 in + 1 tag + 320 out = 481 <= 508 QWs)
 *   40: Mode 7 1024x1024 map strips (N <= 48: 96 in + 1 tag + 384 out = 481 <= 508 QWs)
 *   42: Mode 7 512x256 char-0 strips (N <= 48: 96 in + 1 tag + 384 out = 481 <= 508 QWs) */
#define VU1_PC_TILES  0u
#define VU1_PC_M7_MAP 40u
#define VU1_PC_M7_CH0 42u
#define VU1_BATCH_MAX 80u
#define VU1_M7_MAX    48u

#ifdef _MIPS_ARCH_R5900
/* Write a 128-bit quadword (lo64 at dst[0], hi64 at dst[1]) via sq so UCAB
 * bursts stay whole 128-bit beats. */
static alwaysinline void sq_pair(u64 *dst, u64 lo, u64 hi)
{
	__asm__ __volatile__(
		"pcpyld $8, %2, %1\n\t"
		"sq     $8, 0(%0)\n\t"
		:
		: "r"(dst), "r"(lo), "r"(hi)
		: "$8", "memory");
}
#else
static alwaysinline void sq_pair(u64 *dst, u64 lo, u64 hi)
{
	dst[0] = lo;
	dst[1] = hi;
}
#endif

/* Unified VIF1 command stream built into one of two UCAB buffers and sent
 * via DMA_CHANNEL_VIF1: raw GS register writes / image uploads / Mode 7
 * wrap in VIF1 DIRECT (GIF Path 2), while tile/sprite/OPT runs stream
 * compact 16-byte descriptors via VIF1 UNPACK V4_16 + MSCAL(0) to VU1,
 * which expands UV/XYZ2 vertices and XGKICKs to GS Path 1 in parallel. */
#define STREAM_QW 16384 /* 256 KB each */
static u64 *stream_phys[2];
static u64 *stream[2];
static int cur = 0;
static u64 *sp, *send_limit;   /* write position, flush threshold */
static u64 *run_tag = NULL;    /* open REGLIST run inside DIRECT, or NULL */
static unsigned run_count, run_nreg;
static u64 *direct_tag = NULL; /* open VIF1 DIRECT header QW, or NULL */
static bool direct_had_flush = false;
static u64 *vu1_tag = NULL;    /* open VIF1 UNPACK batch header QW, or NULL */
static unsigned vu1_count = 0;
static unsigned vu1_prog = VU1_PC_TILES;
static int pending_mscal = -1; /* deferred MSCAL PC merged into next header QW */
static bool vu1_dirty = false; /* VU1 ran since last VIF_FLUSH */
static bool vu1_ready = false;
/* Cached GS drawing state across consecutive tile sprites so unchanged
 * TEX0 / RGBAQ / PRIM registers are omitted (no redundant CLUT reloads). */
static u64 stream_tex0 = ~0ull, stream_rgbaq = ~0ull;
static u64 vu1_tile_tex0 = ~0ull, vu1_tile_rgbaq = ~0ull;
static bool stream_prim_sprite = false;
static bool stream_prim_flat = false;

#define TILE_REGS 4 /* UV, XYZ2, UV, XYZ2 */
#define TILE_QW 2
#define FLAT_REGS 4 /* RGBAQ, XYZ2, RGBAQ, XYZ2 */
#define FLAT_QW 2
#define M7_REGS 8 /* ST, XYZ3, ST, XYZ3, ST, XYZ2, ST, XYZ2 */
#define M7_QW 4

static void vu1_init(void)
{
	if (vu1_ready)
		return;
	dma_channel_initialize(DMA_CHANNEL_VIF1, NULL, 0);
	dma_channel_wait(DMA_CHANNEL_VIF1, 0);

	static u32 init_pkt[384] __attribute__((aligned(64)));
	u32 *w = init_pkt;
	*w++ = VIF_CMD_STCYCL(1, 1);
	*w++ = VIF_CMD_STMOD(0);
	*w++ = VIF_CMD_BASE(0);
	*w++ = VIF_CMD_OFFSET(508);

	/* Upload VU1 tile + Mode 7 expander microprogram to VU1 MicroMem 0. */
	unsigned prog_dwords = size_ps2_vu1_tiles_bin / 8u;
	*w++ = VIF_CMD_MPG(0, prog_dwords);
	memcpy(w, ps2_vu1_tiles_bin, prog_dwords * 8u);
	w += prog_dwords * 2u;

	/* Upload static constants to VU1 Data Memory QW 1019..1023:
	 *   QW 1019: Mode 7 1024x1024 map ST scale [2^-19 x 4]
	 *   QW 1020: Mode 7 512x256 char-0 ST scale [2^-18, 2^-17, 2^-18, 2^-17]
	 *   QW 1021: Mode 7 PACKED 8-reg GIFtag (ST, XYZ2 x 4 with ADC=1/0), EOP=1
	 *   QW 1022: [0.5f, 0.5f, 2048.0f, 2048.0f]
	 *   QW 1023: Tile PACKED 4-reg SPRITE GIFtag (UV, XYZ2, UV, XYZ2), EOP=1 */
	*w++ = VIF_CMD_UNPACK_V4_32(1019, 5);
	*w++ = 0x36000000u; /* 2^-19 */
	*w++ = 0x36000000u;
	*w++ = 0x36000000u;
	*w++ = 0x36000000u;
	*w++ = 0x36800000u; /* 2^-18 */
	*w++ = 0x37000000u; /* 2^-17 */
	*w++ = 0x36800000u; /* 2^-18 */
	*w++ = 0x37000000u; /* 2^-17 */
	*w++ = 0x00008000u; /* Mode 7 GIFtag: EOP=1, NLOOP patched by VU1 */
	*w++ = 0x80000000u; /* NREG=8, FLG=PACKED */
	*w++ = 0x52525252u; /* REGS = ST, XYZ2, ST, XYZ2, ST, XYZ2, ST, XYZ2 */
	*w++ = 0x00000000u;
	*w++ = 0x3f000000u; /* 0.5f */
	*w++ = 0x3f000000u; /* 0.5f */
	*w++ = 0x45000000u; /* 2048.0f */
	*w++ = 0x45000000u; /* 2048.0f */
	*w++ = 0x00008000u; /* Tile GIFtag: EOP=1, NLOOP patched by VU1 */
	*w++ = 0x40000000u; /* NREG=4, FLG=PACKED */
	*w++ = 0x00005353u; /* REGS = UV, XYZ2, UV, XYZ2 */
	*w++ = 0x00000000u;

	while (((unsigned)(w - init_pkt)) & 3u)
		*w++ = VIF_CMD_NOP;

	FlushCache(0);
	dma_channel_send_normal(DMA_CHANNEL_VIF1, init_pkt, (int)((w - init_pkt) / 4), 0, 0);
	dma_channel_wait(DMA_CHANNEL_VIF1, 0);
	vu1_ready = true;
}

static inline void stream_invalidate_state(void)
{
	stream_tex0 = ~0ull;
	stream_rgbaq = ~0ull;
	vu1_tile_tex0 = ~0ull;
	vu1_tile_rgbaq = ~0ull;
	stream_prim_sprite = false;
	stream_prim_flat = false;
}

static void stream_begin(void)
{
	sp = stream[cur];
	send_limit = sp + (STREAM_QW - 512) * 2;
	run_tag = NULL;
	direct_tag = NULL;
	direct_had_flush = false;
	vu1_tag = NULL;
	vu1_count = 0;
	vu1_tile_tex0 = ~0ull;
	vu1_tile_rgbaq = ~0ull;
}

static inline void reglist_close(void)
{
	if (run_tag)
	{
		run_tag[0] = GIF_SET_TAG(run_count, 1, 0, 0, GIF_FLG_REGLIST, run_nreg);
		run_tag = NULL;
	}
}

static inline void vu1_close(void)
{
	if (vu1_tag)
	{
		if (__builtin_expect(vu1_count == 0, 0))
		{
			if (vu1_tag[0] == 0ull)
				sp = vu1_tag;
			else
				vu1_tag[1] = 0ull; /* keep merged MSCAL */
		}
		else
		{
			u32 unpack = (vu1_prog == VU1_PC_TILES)
					     ? VIF_CMD_UNPACK_V4_16_DBL(vu1_count * 2u)
					     : VIF_CMD_UNPACK_V4_32_DBL(vu1_count * 2u);
			vu1_tag[1] = (u64)VIF_CMD_ITOP(vu1_count) | ((u64)unpack << 32);
			pending_mscal = (int)vu1_prog;
			vu1_dirty = true;
		}
		vu1_tag = NULL;
		vu1_count = 0;
		vu1_tile_tex0 = ~0ull;
		vu1_tile_rgbaq = ~0ull;
	}
}

static inline void direct_close(void)
{
	reglist_close();
	if (direct_tag)
	{
		unsigned dqw = (unsigned)(sp - (direct_tag + 2)) / 2;
		if (dqw == 0)
		{
			if (direct_tag[0] == 0ull)
				sp = direct_tag;
			else
				direct_tag[1] = 0ull; /* keep merged MSCAL */
		}
		else
		{
			direct_tag[1] = (u64)(direct_had_flush ? VIF_CMD_FLUSH : VIF_CMD_NOP) |
					((u64)VIF_CMD_DIRECT(dqw) << 32);
		}
		direct_tag = NULL;
		direct_had_flush = false;
	}
}

static inline void run_close(void)
{
	reglist_close();
	vu1_close();
}

static void stream_send(void)
{
	vu1_close();
	direct_close();
	if (pending_mscal >= 0)
	{
		sq_pair(sp, (u64)VIF_CMD_MSCAL((unsigned)pending_mscal), 0ull);
		sp += 2;
		pending_mscal = -1;
	}
	unsigned qw = (unsigned)(sp - stream[cur]) / 2;
	if (qw)
	{
		ps2_gs_stats.bytes += qw * 16;
		ps2_gs_stats.sends++;
		PS2_STAGE("gs: waiting for the previous buffer's DMA");
		dma_channel_wait(DMA_CHANNEL_VIF1, 0);
#ifdef _MIPS_ARCH_R5900
		/* Drain the UCAB write-combining buffer before starting DMA. */
		__asm__ __volatile__("sync.l" ::: "memory");
		(void)*(volatile u32 *)((u32)stream_phys[cur] | 0x20000000u);
#else
		FlushCache(0);
#endif
		PS2_STAGE("gs: sending a buffer");
		dma_channel_send_normal(DMA_CHANNEL_VIF1, stream_phys[cur], qw, 0, 0);
		PS2_STAGE("gs: buffer sent");
		cur ^= 1;
	}
	stream_begin();
}

/* Ensure an open VIF1 DIRECT section with room for qw more GIF qwords. */
static inline void direct_ensure(unsigned qw)
{
	if (vu1_tag)
		vu1_close();
	if (direct_tag)
	{
		if (sp + qw * 2 <= send_limit || sp == stream[cur])
			return;
		stream_send();
	}
	else if (sp + (qw + 1) * 2 > send_limit && sp != stream[cur])
		stream_send();
	u32 w0 = (pending_mscal >= 0) ? VIF_CMD_MSCAL((unsigned)pending_mscal) : VIF_CMD_NOP;
	pending_mscal = -1;
	direct_tag = sp;
	direct_had_flush = vu1_dirty;
	vu1_dirty = false;
	sq_pair(sp, (u64)w0, 0ull);
	sp += 2;
}

static inline void vu1_open_batch(unsigned prog, unsigned reserve_qw)
{
	if (vu1_tag)
		vu1_close();
	if (direct_tag)
		direct_close();
	if (sp + (reserve_qw + 3) * 2 > send_limit && sp != stream[cur])
		stream_send();
	u32 w0 = (pending_mscal >= 0) ? VIF_CMD_MSCAL((unsigned)pending_mscal) : VIF_CMD_NOP;
	pending_mscal = -1;
	vu1_tag = sp;
	vu1_count = 0;
	vu1_prog = prog;
	sq_pair(sp, (u64)w0, 0ull);
	sp += 2;
}

static inline void vu1_open(void)
{
	vu1_open_batch(VU1_PC_TILES, VU1_BATCH_MAX);
}

static void stream_sync_idle(void)
{
	vu1_close();
	if (vu1_dirty || pending_mscal >= 0)
	{
		direct_close();
		if (sp + 2 > send_limit && sp != stream[cur])
			stream_send();
		u32 w0 = (pending_mscal >= 0) ? VIF_CMD_MSCAL((unsigned)pending_mscal) : VIF_CMD_NOP;
		pending_mscal = -1;
		sq_pair(sp, (u64)w0, (u64)VIF_CMD_FLUSH << 32);
		sp += 2;
		vu1_dirty = false;
	}
	stream_send();
	dma_channel_wait(DMA_CHANNEL_VIF1, 0);
#ifdef _MIPS_ARCH_R5900
	/* Wait for VIF1 FIFO (FQC), status (VPS), VU1 (VEW), and GIF (VGW) idle. */
	while ((*(volatile u32 *)0x10003C00u) & 0x1F00000Fu)
		;
#endif
	ps2_video_settle();
}

/* An A+D packet of n registers: returns where the pairs go. */
static inline u64 *ad(unsigned n)
{
	run_close();
	direct_ensure(n + 1);
	sp[0] = GIF_SET_TAG(n, 1, 0, 0, GIF_FLG_PACKED, 1);
	sp[1] = GIF_REG_AD;
	u64 *p = sp + 2;
	sp += 2 + n * 2;
	return p;
}
#define AD(p, value, reg) ((p)[0] = (u64)(value), (p)[1] = (reg), (p) += 2)

/* Image transfer of w x h pixels to a buffer; returns where the data
 * goes ('bytes' of it, padded to whole qwords with zeros by the caller's
 * layout). */
static u64 *image(int dbp, int dbw, int psm, int x, int y, int w, int h, unsigned bytes)
{
	unsigned qw = (bytes + 15) / 16;
	run_close();
	direct_ensure(qw + 7);
	u64 *p = ad(4);
	AD(p, GS_SET_BITBLTBUF(0, 0, 0, dbp, dbw, psm), GS_REG_BITBLTBUF);
	AD(p, GS_SET_TRXPOS(0, 0, x, y, 0), GS_REG_TRXPOS);
	AD(p, GS_SET_TRXREG(w, h), GS_REG_TRXREG);
	AD(p, GS_SET_TRXDIR(0), GS_REG_TRXDIR);
	sp[0] = GIF_SET_TAG(qw, 1, 0, 0, GIF_FLG_IMAGE, 0);
	sp[1] = 0;
	u64 *data = sp + 2;
	data[qw * 2 - 1] = data[qw * 2 - 2] = 0;
	sp += 2 + qw * 2;
	return data;
}

/* ---- palettes ------------------------------------------------------- */

/* Palettes in GS memory, all views of the 256 screen colours (CSM1):
 *   clut[0]: 4bpp tiles - 16 palettes of 16 colours;
 *   clut[1]: 8bpp tiles - one 16x16 palette of 256;
 *   clut[2], clut[3]: 2bpp tiles - 32 palettes of 4 colours.
 * A 4-bit texture's palette is the 8x2 image at its CLUT base pointer, so
 * each small palette sits at the start of its own GS block (64 words) and
 * is selected by base pointer. Colour 0 of every palette is transparent:
 * alpha bit clear, which the alpha test rejects. */
static uint16 shadow4[16][16], shadow2[32][4], shadow8[256], shadow_extbg[128];
static bool clut_valid = false;
static bool extbg_valid = false;
static int dc_brightness = -1;
static bool hires_mask_valid = false;
#ifdef _MIPS_ARCH_R5900
uint16 S9xGSCGRAMDirty4 = 0xFFFFu;
uint32 S9xGSCGRAMDirty2 = 0xFFFFFFFFu;
uint8  S9xGSCGRAMDirty8 = 1u;
uint32 S9xGSObjGen = 1u;
#endif

static __attribute__((noinline)) void clut_small(int cbp, const uint16 *colours, unsigned n)
{
	uint16 *img = (uint16 *)image(cbp, 1, GS_PSM_16, 0, 0, 8, 2, 32);
	for (unsigned j = 0; j < 16; j++)
		img[j] = (uint16)((j && j < n) ? ((colours[j] & 0x7FFF) | 0x8000) : 0);
}

static __attribute__((noinline)) void clut_256(int cbp, const uint16 *colours)
{
	uint16 tmp[256];
	for (unsigned i = 0; i < 256; i++)
	{
		/* CSM1 order: bits 3 and 4 of the index swapped */
		unsigned pos = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
		tmp[pos] = (uint16)(i ? ((colours[i] & 0x7FFF) | 0x8000) : 0);
	}
	memcpy(image(cbp, 1, GS_PSM_16, 0, 0, 16, 16, 512), tmp, 512);
}

static __attribute__((noinline)) void clut_update(void)
{
	const uint16 *c = IPPU.ScreenColors;
	bool any = false;

	const bool uses_dc = (Memory.FillRAM[0x2130] & 1) &&
			     (PPU.BGMode == 3 || PPU.BGMode == 4 || PPU.BGMode == 7);
	if (uses_dc && dc_brightness != (int)PPU.Brightness)
	{
		for (unsigned p = 0; p < 8; p++)
			clut_256(vram->clut_dc[p] >> 6, DirectColourMaps[p]);
		dc_brightness = (int)PPU.Brightness;
		any = true;
	}

	const bool uses_extbg = PPU.BGMode == 7 && (Memory.FillRAM[0x2133] & 0x40);
	if (uses_extbg && (!extbg_valid || memcmp(shadow_extbg + 1, c + 1, 127 * sizeof(uint16))))
	{
		memcpy(shadow_extbg, c, sizeof(shadow_extbg));
		uint16 lo[256], hi[256];
		for (unsigned i = 0; i < 256; i++)
		{
			unsigned pos = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
			lo[pos] = (uint16)((i >= 1 && i <= 127) ? ((c[i] & 0x7FFF) | 0x8000) : 0);
			hi[pos] = (uint16)((i >= 129) ? ((c[i & 0x7F] & 0x7FFF) | 0x8000) : 0);
		}
		memcpy(image(vram->clut_extbg[0] >> 6, 1, GS_PSM_16, 0, 0, 16, 16, 512), lo, 512);
		memcpy(image(vram->clut_extbg[1] >> 6, 1, GS_PSM_16, 0, 0, 16, 16, 512), hi, 512);
		extbg_valid = true;
		any = true;
	}

	/* Dirty-bitmask CLUT sync: REGISTER_2122 / S9xFixColourBrightness mark
	 * only the palettes actually modified (skipping transparent index 0),
	 * avoiding 49 memcmp() calls and unused 2bpp CLUT uploads per HDMA band. */
	const uint32 uses2_mask = (PPU.BGMode == 0) ? 0xFFFFFFFFu :
	                          (PPU.BGMode == 1 || PPU.BGMode == 4 || PPU.BGMode == 5) ? 0x000000FFu : 0u;
	const bool uses8 = PPU.BGMode == 3 || PPU.BGMode == 4 || PPU.BGMode == 7;

#ifdef _MIPS_ARCH_R5900
	if (!clut_valid)
	{
		S9xGSCGRAMDirty4 = 0xFFFFu;
		S9xGSCGRAMDirty2 = 0xFFFFFFFFu;
		S9xGSCGRAMDirty8 = 1u;
	}
	uint32 d4 = S9xGSCGRAMDirty4;
	uint32 d2 = S9xGSCGRAMDirty2 & uses2_mask;
	bool d8 = uses8 && (S9xGSCGRAMDirty8 != 0);
	if (!d4 && !d2 && !d8)
	{
		if (any)
		{
			u64 *p = ad(1);
			AD(p, 0, GS_REG_TEXFLUSH);
			stream_tex0 = ~0ull;
		}
		return;
	}
	ps2_gs_stats.clut_bands++;

	if (d4)
	{
		S9xGSCGRAMDirty4 = 0;
		while (d4)
		{
			unsigned p = (unsigned)__builtin_ctz(d4);
			d4 &= d4 - 1u;
			const uint16 *src = c + p * 16;
			uint16 *dst = shadow4[p];
			bool diff = !clut_valid;
			if (!diff)
			{
				for (unsigned k = 1; k < 16; k++)
					if (dst[k] != src[k]) { diff = true; break; }
			}
			if (diff)
			{
				memcpy(dst, src, sizeof(shadow4[p]));
				clut_small((vram->clut[0] >> 6) + p, dst, 16);
				ps2_gs_stats.clut4++;
				any = true;
			}
		}
	}

	if (d2)
	{
		S9xGSCGRAMDirty2 &= ~uses2_mask;
		while (d2)
		{
			unsigned g = (unsigned)__builtin_ctz(d2);
			d2 &= d2 - 1u;
			const uint16 *src = c + g * 4;
			uint16 *dst = shadow2[g];
			if (!clut_valid || dst[1] != src[1] || dst[2] != src[2] || dst[3] != src[3])
			{
				dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3];
				clut_small((vram->clut[2 + (g >> 4)] >> 6) + (g & 15), dst, 4);
				ps2_gs_stats.clut2++;
				any = true;
			}
		}
	}

	if (d8)
	{
		S9xGSCGRAMDirty8 = 0;
		bool diff = !clut_valid;
		if (!diff)
		{
			for (unsigned k = 1; k < 256; k++)
				if (shadow8[k] != c[k]) { diff = true; break; }
		}
		if (diff)
		{
			memcpy(shadow8, c, sizeof(shadow8));
			ps2_gs_stats.clut8++;
			clut_256(vram->clut[1] >> 6, c);
			any = true;
		}
	}
#else
	static uint16 last[256];
	static int last_mode = -1;
	if (clut_valid && last_mode == PPU.BGMode && !memcmp(last + 1, c + 1, 255 * sizeof(uint16)))
	{
		if (any)
		{
			u64 *p = ad(1);
			AD(p, 0, GS_REG_TEXFLUSH);
			stream_tex0 = ~0ull;
		}
		return;
	}
	memcpy(last, c, sizeof(last));
	last_mode = PPU.BGMode;
	ps2_gs_stats.clut_bands++;

	for (unsigned p = 0; p < 16; p++)
		if (!clut_valid || memcmp(shadow4[p] + 1, c + p * 16 + 1, 15 * sizeof(uint16)))
		{
			memcpy(shadow4[p], c + p * 16, sizeof(shadow4[p]));
			clut_small((vram->clut[0] >> 6) + p, shadow4[p], 16);
			ps2_gs_stats.clut4++;
			any = true;
		}

	for (unsigned g = 0; g < 32; g++)
		if ((uses2_mask & (1u << g)) && (!clut_valid || memcmp(shadow2[g] + 1, c + g * 4 + 1, 3 * sizeof(uint16))))
		{
			memcpy(shadow2[g], c + g * 4, sizeof(shadow2[g]));
			clut_small((vram->clut[2 + (g >> 4)] >> 6) + (g & 15), shadow2[g], 4);
			ps2_gs_stats.clut2++;
			any = true;
		}

	if (uses8 && (!clut_valid || memcmp(shadow8 + 1, c + 1, 255 * sizeof(uint16))))
	{
		memcpy(shadow8, c, sizeof(shadow8));
		ps2_gs_stats.clut8++;
		clut_256(vram->clut[1] >> 6, c);
		any = true;
	}
	else if (!uses8)
		shadow8[1] ^= 0x8000;
#endif

	clut_valid = true;
	if (any)
	{
		u64 *p = ad(1);
		AD(p, 0, GS_REG_TEXFLUSH);
		/* CLUT contents changed: force TEX0 reload on the next tile. */
		stream_tex0 = ~0ull;
	}
}

/* ---- tiles ---------------------------------------------------------- */

/* One atlas per bit depth, direct-mapped: tile number n is at grid cell
 * (n % COLS, n / COLS), 8 pixels in from the edges. 'valid' is cleared by
 * the core when VRAM is written (S9xGSVRAMWrite, ppu.h). */
uint8 S9xGSTileValid2[4096], S9xGSTileValid4[2048], S9xGSTileValid8[1024];

struct Atlas
{
	int tbp, tbw, psm, tw, th, cols;
	uint8 *valid;
	u64 tex0; /* TEX0 without the CLUT pointer */
};
static Atlas atlas[3]; /* by BG.TileShift - 4 */

static void atlas_setup(void)
{
	atlas[0] = { vram->atlas2 >> 6, 1024 / 64, GS_PSM_4, 10, 9, 126, S9xGSTileValid2, 0 };
	atlas[1] = { vram->atlas4 >> 6, 512 / 64, GS_PSM_4, 9, 9, 63, S9xGSTileValid4, 0 };
	atlas[2] = { vram->atlas8 >> 6, 512 / 64, GS_PSM_8, 9, 8, 63, S9xGSTileValid8, 0 };
	for (int i = 0; i < 3; i++)
		atlas[i].tex0 = GS_SET_TEX0(atlas[i].tbp, atlas[i].tbw, atlas[i].psm, atlas[i].tw, atlas[i].th, 1, 0, 0,
					    GS_PSM_16, 0, 0, 1);
}

/* Exact division/remainder by 126 (n < 4096, keeping tx <= 1008 so u1 = 1016.5
 * never overflows the 14-bit GS UV register at 1024.0) or 63 (n < 2048). */
static inline void tile_xy(const Atlas &a, unsigned n, int &tx, int &ty)
{
	if (a.cols == 126)
	{
		unsigned q = (n * 2081u) >> 18;
		unsigned r = n - q * 126u;
		tx = (int)(8 + (r << 3));
		ty = (int)(8 + (q << 3));
	}
	else
	{
		unsigned q = (n + (n >> 6) + 1) >> 6;
		unsigned r = n - (q << 6) + q;
		tx = (int)(8 + (r << 3));
		ty = (int)(8 + (q << 3));
	}
}

#ifdef _MIPS_ARCH_R5900
/* R5900 128-bit MMI helpers: pack 32 4bpp pixels (32 unpacked bytes ->
 * 16 nibble-packed bytes) and de-interleave Mode 7 VRAM (odd bytes of
 * 16-bit words -> contiguous 8-bit pixels) straight into the UCAB stream. */
static inline void mmi_pack_4bpp_32(const uint8 *src16, uint8 *dst16)
{
	__asm__ __volatile__(
		"lq     $8,  0(%1)\n\t"
		"lq     $9,  16(%1)\n\t"
		"psllh  $10, $8,  12\n\t"
		"psrlh  $10, $10, 12\n\t"
		"psrlh  $11, $8,  8\n\t"
		"psllh  $11, $11, 4\n\t"
		"por    $8,  $10, $11\n\t"
		"psllh  $10, $9,  12\n\t"
		"psrlh  $10, $10, 12\n\t"
		"psrlh  $11, $9,  8\n\t"
		"psllh  $11, $11, 4\n\t"
		"por    $9,  $10, $11\n\t"
		"ppacb  $8,  $9,  $8\n\t"
		"sq     $8,  0(%0)\n\t"
		:
		: "r"(dst16), "r"(src16)
		: "$8", "$9", "$10", "$11", "memory");
}

static inline void mmi_m7_2rows(const uint8 *src16, uint8 *dst16)
{
	__asm__ __volatile__(
		"lq     $8, 0(%1)\n\t"
		"lq     $9, 16(%1)\n\t"
		"psrlh  $8, $8, 8\n\t"
		"psrlh  $9, $9, 8\n\t"
		"ppacb  $8, $9, $8\n\t"
		"sq     $8, 0(%0)\n\t"
		:
		: "r"(dst16), "r"(src16)
		: "$8", "$9", "memory");
}

static inline u64 mmi_m7_1row(const uint8 *src16)
{
	u64 row;
	__asm__ __volatile__(
		"lq     $8, 0(%1)\n\t"
		"psrlh  $8, $8, 8\n\t"
		"ppacb  %0, $0, $8\n\t"
		: "=r"(row)
		: "r"(src16)
		: "$8");
	return row;
}
#endif

static __attribute__((noinline)) void tile_upload(const Atlas &a, unsigned n, const uint8 *pix)
{
	int x, y;
	tile_xy(a, n, x, y);
	if (a.psm == GS_PSM_4)
	{
		uint8 *d = (uint8 *)image(a.tbp, a.tbw, GS_PSM_4, x, y, 8, 8, 32);
#ifdef _MIPS_ARCH_R5900
		if (((uintptr_t)pix & 15) == 0)
		{
			mmi_pack_4bpp_32(pix, d);
			mmi_pack_4bpp_32(pix + 32, d + 16);
		}
		else
#endif
		{
			for (int i = 0; i < 32; i++)
				d[i] = (uint8)((pix[i * 2] & 15) | (pix[i * 2 + 1] << 4));
		}
	}
	else
		memcpy(image(a.tbp, a.tbw, GS_PSM_8, x, y, 8, 8, 64), pix, 64);
	u64 *p = ad(1);
	AD(p, 0, GS_REG_TEXFLUSH);
	a.valid[n] = 1;
	ps2_gs_stats.uploads++;
}

/* ---- Mode 7 ---------------------------------------------------------- */

/* The Mode 7 plane is a 128x128 map of 8x8 characters, 256 colours: a
 * 1024x1024 8-bit texture here, built from VRAM (map cell = low byte of
 * a word, character data = high bytes) and kept up to date from the dirty
 * marks the core leaves on VRAM writes. Each scanline is then one
 * textured strip with the line's matrix worked into its texture
 * coordinates. */
extern struct SLineMatrixData LineMatrixData[240];

uint8 S9xGSMode7Cell[0x4000], S9xGSMode7Char[256];
uint16 S9xGSMode7List[S9X_GS_MODE7_LIST];
uint32 S9xGSMode7Count = 0;
uint8 S9xGSMode7AnyDirty = 1;
static bool m7_valid = false;
static bool m7_tile0_valid = false;

/* Characters of map row cy, cells cx0..cx0+63, as a 512x8 image. */
/* The character each map cell showed when it was last sent: games rewrite
 * map rows with what is there already (F-Zero: some 500 cells a frame, of
 * which most are unchanged), and a write alone marks the cell. */
static uint8 m7_shown[0x4000];

static void m7_upload_half_row(unsigned cy, unsigned cx0)
{
	uint8 *d = (uint8 *)image(vram->m7 >> 6, 1024 / 64, GS_PSM_8, (int)cx0 * 8, (int)cy * 8, 512, 8, 512 * 8);
	const uint8 *map = Memory.VRAM + (cy * 128 + cx0) * 2;
	for (unsigned c = 0; c < 64; c++)
	{
		unsigned ch = map[c * 2];
		m7_shown[cy * 128 + cx0 + c] = (uint8)ch;
		uint8 *o = d + c * 8;
#ifdef _MIPS_ARCH_R5900
		const uint8 *src = Memory.VRAM + (ch << 7);
		for (unsigned py = 0; py < 8; py++, src += 16, o += 512)
			*(u64 *)o = mmi_m7_1row(src);
#else
		const uint8 *src = Memory.VRAM + 1 + (ch << 7);
		for (unsigned py = 0; py < 8; py++, src += 16, o += 512)
			for (unsigned px = 0; px < 8; px++)
				o[px] = src[px * 2];
#endif
	}
}

static void m7_upload_cell(unsigned cell)
{
	unsigned ch = Memory.VRAM[cell * 2];
	m7_shown[cell] = (uint8)ch;
	uint8 *d = (uint8 *)image(vram->m7 >> 6, 1024 / 64, GS_PSM_8, (int)(cell & 127) * 8, (int)(cell >> 7) * 8, 8, 8, 64);
#ifdef _MIPS_ARCH_R5900
	const uint8 *src = Memory.VRAM + (ch << 7);
	for (unsigned py = 0; py < 8; py += 2, src += 32, d += 16)
		mmi_m7_2rows(src, d);
#else
	const uint8 *src = Memory.VRAM + 1 + (ch << 7);
	for (unsigned py = 0; py < 8; py++, src += 16, d += 8)
		for (unsigned px = 0; px < 8; px++)
			d[px] = src[px * 2];
#endif
}

static __attribute__((noinline)) void m7_update(void)
{
	if (m7_valid && !S9xGSMode7AnyDirty)
		return;

	/* Which cells to send again: the written ones, and - only if any
	 * character data was written - every cell showing such a character.
	 * Nothing here walks the whole map unless it has to: the written
	 * cells come as a list while there are not too many of them. */
	const bool listed = S9xGSMode7Count <= S9X_GS_MODE7_LIST;
	static uint16 list[2048];
	unsigned count = 0;
	bool all = !m7_valid;
	ps2_gs_stats.m7_updates++;

	if (!all)
	{
		bool chars = false;
		for (unsigned c = 0; c < 256; c++)
			if (S9xGSMode7Char[c])
			{
				chars = true;
				break;
			}
		if (chars)
		{
			ps2_gs_stats.m7_scans++;
			if (S9xGSMode7Char[0])
				m7_tile0_valid = false;
			for (unsigned cell = 0; cell < 0x4000 && !all; cell++)
				if (S9xGSMode7Char[Memory.VRAM[cell * 2]] || S9xGSMode7Cell[cell])
				{
					if (count < sizeof(list) / sizeof(list[0]))
						list[count++] = (uint16)cell;
					else
						all = true;
				}
		}
		else if (listed)
		{
			for (unsigned i = 0; i < S9xGSMode7Count; i++)
			{
				unsigned cell = S9xGSMode7List[i];
				if (Memory.VRAM[cell * 2] != m7_shown[cell])
					list[count++] = (uint16)cell; /* (the list is the larger) */
			}
		}
		else
		{
			for (unsigned cell = 0; cell < 0x4000 && !all; cell++)
				if (S9xGSMode7Cell[cell] && Memory.VRAM[cell * 2] != m7_shown[cell])
				{
					if (count < sizeof(list) / sizeof(list[0]))
						list[count++] = (uint16)cell;
					else
						all = true;
				}
		}
	}

	if (all)
	{
		for (unsigned cy = 0; cy < 128; cy++)
		{
			m7_upload_half_row(cy, 0);
			m7_upload_half_row(cy, 64);
		}
		m7_tile0_valid = false;
		ps2_gs_stats.uploads += 256;
	}
	else
	{
		for (unsigned i = 0; i < count; i++)
			m7_upload_cell(list[i]);
		ps2_gs_stats.uploads += count;
	}

	if (!m7_tile0_valid)
	{
		/* Character 0 on its own, for "repeat character 0 outside the
		 * map": the unused corner of the 8bpp atlas. */
		uint8 *d = (uint8 *)image(vram->atlas8 >> 6, 512 / 64, GS_PSM_8, 0, 0, 8, 8, 64);
		const uint8 *src = Memory.VRAM + 1;
		for (unsigned py = 0; py < 8; py++, src += 16, d += 8)
			for (unsigned px = 0; px < 8; px++)
				d[px] = src[px * 2];
		m7_tile0_valid = true;
	}

	if (listed)
		for (unsigned i = 0; i < S9xGSMode7Count; i++)
			S9xGSMode7Cell[S9xGSMode7List[i]] = 0;
	else
		memset(S9xGSMode7Cell, 0, sizeof(S9xGSMode7Cell));
	S9xGSMode7Count = 0;
	memset(S9xGSMode7Char, 0, sizeof(S9xGSMode7Char));
	S9xGSMode7AnyDirty = 0;
	m7_valid = true;
	u64 *p = ad(1);
	AD(p, 0, GS_REG_TEXFLUSH);
}

/* ---- band state ----------------------------------------------------- */

static bool band_active = false;  /* inside a GS band */
static bool band_hires = false;   /* Mode 5/6 or PseudoHires on this band */
static int band_xscale = 1;       /* 2 for Normal2x1 bands in a 512-wide frame */
static bool frame_double_width = false;
static bool screen_sub = false;   /* drawing the sub screen */
static bool sub_drawn = false;    /* this band has a sub screen */
static bool in_obj = false;       /* between OBJ begin and end */
static int z_test = -1;           /* ZTST the stream is set to */
static bool frame_has_gs = false;
static bool frame_open = false;

/* Sprite tiles are collected and emitted in reverse: the core draws them
 * first-wins (a depth trick the GS cannot do: test one value, write
 * another); drawn last-wins in reverse order, with no depth test, the
 * same sprite ends up on top carrying its own priority.
 * Packed into a single 16-byte quadword (down from 48 bytes) so 4 sprite
 * tiles fit in one 64-byte R5900 D-cache line. */
struct alignas(16) TileRec
{
	int16 u0, v0, x0, y0;
	int16 du, dv, dx;
	uint8 z;
	uint8 flags; /* bits 0..3: 4bpp palette 0..15, bit 4: clip_black, bit 5: alpha_80 */
};
static_assert(sizeof(TileRec) == 16, "TileRec must be 16 bytes");
#define OBJ_MAX 8192
static TileRec *obj_recs;
static unsigned obj_count;

/* Software bands of a frame that also has GS bands: uploaded at the end. */
static struct
{
	uint16 y0, y1;
} sw_bands[240];
static unsigned sw_band_count;

#define ZTST_ALWAYS 1
#define ZTST_GREATER 3

static void set_ztest(int method)
{
	if (z_test == method)
		return;
	z_test = method;
	u64 *p = ad(1);
	/* alpha test: texels with alpha 0 (transparent colour) are dropped */
	AD(p, GS_SET_TEST(1, 6, 0, 0, 0, 0, 1, method), GS_REG_TEST);
}

static inline u64 xyz(int x, int y, unsigned z)
{
	return GS_SET_XYZ((x + 2048) << 4, (y + 2048) << 4, z);
}

static inline unsigned rgb8(unsigned c15)
{
	return ((c15 & 31) << 3) | (((c15 >> 5) & 31) << 11) | (((c15 >> 10) & 31) << 19);
}

/* A flat rectangle (the stream must not be inside a tile run). */
/* The fixed colour ($2132) of each scanline of the band being collected.
 * Games write it every few lines for gradients; each write used to end
 * the band (F-Zero: 20 of 41 bands a frame). S9xGSFixedColourWrite notes
 * the old colour for the lines up to the write instead, and the two
 * places that use the colour draw it in runs. fixed_filled: lines below
 * it are noted. */
int ps2_gs_defer = 1, ps2_gs_crc = 0, ps2_gs_dump = 0;
static uint16 fixed_line[SNES_HEIGHT_EXTENDED + 1];
static int fixed_filled = 0;

static inline uint16 fixed_now(void)
{
	return BUILD_PIXEL(IPPU.XB[PPU.FixedColourRed], IPPU.XB[PPU.FixedColourGreen], IPPU.XB[PPU.FixedColourBlue]);
}

static void fixed_fill(int upto) /* exclusive */
{
	if (upto > SNES_HEIGHT_EXTENDED + 1)
		upto = SNES_HEIGHT_EXTENDED + 1;
	uint16 c = fixed_now();
	for (int y = fixed_filled; y < upto; y++)
		fixed_line[y] = c;
	if (upto > fixed_filled)
		fixed_filled = upto;
}

static void flat_rect(int x0, int y0, int x1, int y1, unsigned z, unsigned rgb, unsigned alpha, int abe);

/* Lines y0..y1-1 in the fixed colour, one rectangle per run, across [x0, x1). */
static void fixed_rects_span(int x0, int x1, int y0, int y1, unsigned alpha, int abe)
{
	for (int y = y0; y < y1;)
	{
		int e = y + 1;
		while (e < y1 && fixed_line[e] == fixed_line[y])
			e++;
		flat_rect(x0, y, x1, e, 0, rgb8(fixed_line[y]), alpha, abe);
		y = e;
	}
}

static void fixed_rects(int y0, int y1, unsigned alpha, int abe)
{
	fixed_rects_span(0, 256 * band_xscale, y0, y1, alpha, abe);
}

static const char *unsupported(void);
void S9xComputeClipWindows(void); /* clip.cpp */

bool8 S9xGSFixedColourWrite(void)
{
	if (!enabled || !vram || !frame_open || !ps2_gs_defer || ps2_gs_compare || !IPPU.RenderThisFrame)
		return FALSE;
	/* Only while the GS draws the band this ends up in: every register
	 * that could change that ends the band itself. */
	if (unsupported())
		return FALSE;
	if (fixed_filled < (int)IPPU.PreviousLine)
		fixed_filled = IPPU.PreviousLine;
	fixed_fill(IPPU.CurrentLine);
	return TRUE;
}

/* Backdrop colour (CGRAM[0]) per scanline, mirroring fixed_line. HDMA sky
 * gradients (e.g. Yoshi's Island title: 25-37 bands/frame) only rewrite
 * CGRAM[0], which is transparent in every tile/sprite CLUT; noting the old
 * backdrop colour avoids splitting the band and re-uploading CLUTs. */
static uint16 backdrop_line[SNES_HEIGHT_EXTENDED + 1];
static int backdrop_filled = 0;

static inline uint16 backdrop_now(void)
{
	uint16 c = PPU.CGDATA[0];
	return (uint16)BUILD_PIXEL(IPPU.XB[c & 0x1f], IPPU.XB[(c >> 5) & 0x1f], IPPU.XB[(c >> 10) & 0x1f]);
}

static void backdrop_fill(int upto) /* exclusive */
{
	if (upto > SNES_HEIGHT_EXTENDED + 1)
		upto = SNES_HEIGHT_EXTENDED + 1;
	uint16 c = backdrop_now();
	for (int y = backdrop_filled; y < upto; y++)
		backdrop_line[y] = c;
	if (upto > backdrop_filled)
		backdrop_filled = upto;
}

static void backdrop_rects_span(int x0, int x1, int y0, int y1, unsigned z, unsigned alpha, int abe)
{
	for (int y = y0; y < y1;)
	{
		int e = y + 1;
		while (e < y1 && backdrop_line[e] == backdrop_line[y])
			e++;
		flat_rect(x0, y, x1, e, z, rgb8(backdrop_line[y]), alpha, abe);
		y = e;
	}
}

bool8 S9xGSBackdropWrite(void)
{
	if (!enabled || !vram || !frame_open || !ps2_gs_defer || ps2_gs_compare || !IPPU.RenderThisFrame)
		return FALSE;
	if (unsupported())
		return FALSE;
	if (backdrop_filled < (int)IPPU.PreviousLine)
		backdrop_filled = IPPU.PreviousLine;
	backdrop_fill(IPPU.CurrentLine);
	return TRUE;
}

/* The window positions ($2126-$2129) of each scanline, the same way. HDMA
 * moves a window every few lines for spotlights and shaped shading; when
 * the windows mask no layer and only decide where colour math applies
 * (F-Zero: 18 of 22 bands a frame), the band is drawn as if math applied
 * everywhere, and before the blend the "math applies" bit of the frame
 * buffer is cleared, line by line, where the colour window forbids it. */
static uint32 win_line[SNES_HEIGHT_EXTENDED + 1];
static int win_filled = 0;
static bool cw_band = false;   /* this band is drawn that way */
static uint8 cw_2130;          /* $2130 as the game set it, while the band is being drawn */

static void win_fill(int upto) /* exclusive */
{
	if (upto > SNES_HEIGHT_EXTENDED + 1)
		upto = SNES_HEIGHT_EXTENDED + 1;
	uint32 w = (uint32)PPU.Window1Left | ((uint32)PPU.Window1Right << 8) | ((uint32)PPU.Window2Left << 16) |
		   ((uint32)PPU.Window2Right << 24);
	for (int y = win_filled; y < upto; y++)
		win_line[y] = w;
	if (upto > win_filled)
		win_filled = upto;
}

/* The windows reach the picture through the colour window alone: no layer
 * is masked on either screen, and the colour window does not black out
 * the main screen. */
static bool windows_colour_only(void)
{
	return !((Memory.FillRAM[0x212e] | Memory.FillRAM[0x212f]) & 0x1f) && !(Memory.FillRAM[0x2130] & 0xc0);
}

bool8 S9xGSWindowWrite(void)
{
	if (!enabled || !vram || !frame_open || !ps2_gs_defer || ps2_gs_compare || !IPPU.RenderThisFrame)
		return FALSE;
	if (!windows_colour_only() || unsupported())
		return FALSE;
	if (win_filled < (int)IPPU.PreviousLine)
		win_filled = IPPU.PreviousLine;
	win_fill(IPPU.CurrentLine);
	return TRUE;
}

/* Is x inside the colour window of a line? (CalcWindowMask, clip.cpp) */
static inline bool cw_inside(uint32 w, int x)
{
	int l1 = w & 255, r1 = (w >> 8) & 255, l2 = (w >> 16) & 255, r2 = w >> 24;
	bool w1 = l1 <= r1 && x >= l1 && x <= r1, w2 = l2 <= r2 && x >= l2 && x <= r2;
	if (!PPU.ClipWindow1Enable[5])
		return PPU.ClipWindow2Enable[5] ? (PPU.ClipWindow2Inside[5] ? w2 : !w2) : false;
	if (!PPU.ClipWindow2Enable[5])
		return PPU.ClipWindow1Inside[5] ? w1 : !w1;
	if (!PPU.ClipWindow1Inside[5])
		w1 = !w1;
	if (!PPU.ClipWindow2Inside[5])
		w2 = !w2;
	switch (PPU.ClipWindowOverlapLogic[5])
	{
	case 0: return w1 || w2;
	case 1: return w1 && w2;
	case 2: return w1 != w2;
	default: return w1 == w2;
	}
}

static void flat_rect(int x0, int y0, int x1, int y1, unsigned z, unsigned rgb, unsigned alpha, int abe);

/* Clear the "math applies" bit where the colour window forbids math. */
static __attribute__((noinline)) void cw_mask(void)
{
	const bool forbid_inside = (cw_2130 & 0x30) == 0x20; /* else: outside */
	int fbp = (band_hires ? vram->sub : vram->target) >> 11;
	int sc_x0 = band_hires ? 256 : 0;
	int sc_x1 = band_hires ? 511 : (256 * band_xscale - 1);
	u64 *p = ad(5);
	AD(p, GS_SET_FRAME(fbp, 512 / 64, GS_PSM_16, 0x00FFFFFF), GS_REG_FRAME); /* alpha only */
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_XYOFFSET((2048 - (band_hires ? 256 : 0)) << 4, 2048 << 4), GS_REG_XYOFFSET);
	AD(p, GS_SET_SCISSOR(sc_x0, sc_x1, GFX.StartY, GFX.EndY), GS_REG_SCISSOR);
	AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
	z_test = -1;

	for (int y = GFX.StartY; y <= (int)GFX.EndY;)
	{
		uint32 w = win_line[y];
		int e = y + 1;
		while (e <= (int)GFX.EndY && win_line[e] == w)
			e++;

		/* The line falls into at most five stretches, at the windows'
		 * edges. */
		int edge[6] = { 0, (int)(w & 255), (int)((w >> 8) & 255) + 1, (int)((w >> 16) & 255), (int)(w >> 24) + 1, 256 };
		for (int i = 1; i < 5; i++)
			for (int j = i + 1; j < 5; j++)
				if (edge[j] < edge[i])
				{
					int t = edge[i];
					edge[i] = edge[j];
					edge[j] = t;
				}
		int from = -1;
		for (int i = 0; i < 5; i++)
		{
			bool forbid = edge[i] < edge[i + 1] && cw_inside(w, edge[i]) == forbid_inside;
			if (forbid && from < 0)
				from = edge[i];
			if (from >= 0 && (!forbid && edge[i] < edge[i + 1]))
			{
				flat_rect(from * band_xscale, y, edge[i] * band_xscale, e, 0, 0, 0, 0);
				from = -1;
			}
		}
		if (from >= 0)
			flat_rect(from * band_xscale, y, 256 * band_xscale, e, 0, 0, 0, 0);
		y = e;
	}

	p = ad(2);
	AD(p, GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET);
	AD(p, GS_SET_FRAME(fbp, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
}

static void flat_rect(int x0, int y0, int x1, int y1, unsigned z, unsigned rgb, unsigned alpha, int abe)
{
	stream_rgbaq = ~0ull;
	stream_prim_sprite = false;
	stream_prim_flat = false;
	u64 *p = ad(4);
	AD(p, GS_SET_PRIM(6, 0, 0, 0, abe, 0, 0, 0, 0), GS_REG_PRIM);
	AD(p, (u64)rgb | ((u64)alpha << 24) | ((u64)0x3f800000 << 32), GS_REG_RGBAQ);
	AD(p, xyz(x0, y0, z), GS_REG_XYZ2);
	AD(p, xyz(x1, y1, z), GS_REG_XYZ2);
}

/* Fast untextured sprite emitter for Mosaic blocks (stays in REGLIST). */
static inline void mosaic_rect_emit(int x0, int y0, int x1, int y1, unsigned z, unsigned rgb, unsigned alpha)
{
	if (!stream_prim_flat)
	{
		stream_invalidate_state();
		u64 *p = ad(1);
		AD(p, GS_SET_PRIM(6, 0, 0, 0, 0, 0, 0, 0, 0), GS_REG_PRIM);
		stream_prim_flat = true;
	}
	if (!run_tag)
	{
		direct_ensure(1 + FLAT_QW * 32);
		run_tag = sp;
		run_nreg = FLAT_REGS;
		sp[1] = (u64)GIF_REG_RGBAQ | ((u64)GIF_REG_XYZ2 << 4) | ((u64)GIF_REG_RGBAQ << 8) |
			((u64)GIF_REG_XYZ2 << 12);
		sp += 2;
		run_count = 0;
	}
	u64 rgbaq = (u64)rgb | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);
	sq_pair(sp + 0, rgbaq, xyz(x0, y0, z));
	sq_pair(sp + 2, rgbaq, xyz(x1, y1, z));
	sp += FLAT_REGS;
	if (++run_count == 0x7FFF || sp > send_limit)
		run_close();
}

/* Start drawing a screen (sub or main) of the current band: target,
 * scissor, cleared depth. */
void S9xGSScreen(bool8 sub)
{
	if (!band_active)
		return;
	screen_sub = sub;
	if (sub)
		sub_drawn = true;

	/* In hi-res bands (Mode 5/6 or PseudoHires), Sub renders into x = 0..255
	 * of vram->sub and Main renders into x = 256..511 of vram->sub (via
	 * XYOFFSET), each with its own half of the 512-wide Z buffer, then
	 * S9xGSBandEnd composes and interleaves them into vram->target. */
	int fbp = (sub || band_hires) ? (vram->sub >> 11) : (vram->target >> 11);
	int x_shift = (band_hires && !sub) ? 256 : 0;
	int sc_x0 = x_shift;
	int sc_x1 = x_shift + 256 * band_xscale - 1;

	stream_invalidate_state();
	u64 *p = ad(14);
	AD(p, GS_SET_FRAME(fbp, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 0), GS_REG_ZBUF);
	AD(p, GS_SET_XYOFFSET((2048 - x_shift) << 4, 2048 << 4), GS_REG_XYOFFSET);
	AD(p, GS_SET_SCISSOR(sc_x0, sc_x1, GFX.StartY, GFX.EndY), GS_REG_SCISSOR);
	AD(p, GS_SET_PRMODECONT(1), GS_REG_PRMODECONT);
	AD(p, GS_SET_COLCLAMP(1), GS_REG_COLCLAMP);
	AD(p, GS_SET_DTHE(0), GS_REG_DTHE);
	AD(p, GS_SET_FBA(0), GS_REG_FBA);
	AD(p, GS_SET_PABE(0), GS_REG_PABE);
	AD(p, GS_SET_TEXA(0, 0, 0x80), GS_REG_TEXA);
	AD(p, GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1);
	AD(p, GS_SET_CLAMP(1, 1, 0, 0, 0, 0), GS_REG_CLAMP);
	AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, 0, GS_REG_TEXFLUSH);
	z_test = -1;

	/* Depth 0 everywhere. In standard width, the sub screen starts as the
	 * fixed colour with alpha clear ("not a sub-screen pixel"); in hi-res,
	 * even columns show Sub's backdrop (CGRAM colour 0 or ForcedBackdrop)
	 * directly when no sub layer drew. */
	if (sub)
	{
		if (band_hires)
		{
			if (Settings.ForcedBackdrop)
				flat_rect(0, GFX.StartY, 256, GFX.EndY + 1, 0, rgb8(Settings.ForcedBackdrop), 0, 0);
			else
				backdrop_rects_span(0, 256, GFX.StartY, GFX.EndY + 1, 0, 0, 0);
		}
		else
			fixed_rects(GFX.StartY, GFX.EndY + 1, 0, 0);
	}
	else
		flat_rect(0, GFX.StartY, 256 * band_xscale, GFX.EndY + 1, 0, 0, 0, 0);
}

void S9xGSOBJBegin(void)
{
	if (band_active)
	{
		in_obj = true;
		obj_count = 0;
	}
}

static __attribute__((noinline)) void tile_emit_setup(u64 tex0, u64 rgbaq)
{
	if (stream_prim_flat)
	{
		reglist_close();
		stream_prim_flat = false;
	}
	if (tex0 != stream_tex0 || rgbaq != stream_rgbaq || !stream_prim_sprite)
	{
		unsigned n = (tex0 != stream_tex0) + (rgbaq != stream_rgbaq) + (!stream_prim_sprite);
		u64 *p = ad(n);
		if (!stream_prim_sprite)
		{
			/* VU1 emits PACKED 4-reg sprites (UV, XYZ2, UV, XYZ2) with PRIM
			 * already set once per run via A+D. */
			AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
			stream_prim_sprite = true;
		}
		if (tex0 != stream_tex0)
		{
			AD(p, tex0, GS_REG_TEX0);
			stream_tex0 = tex0;
		}
		if (rgbaq != stream_rgbaq)
		{
			AD(p, rgbaq, GS_REG_RGBAQ);
			stream_rgbaq = rgbaq;
		}
	}
	if (!vu1_tag || vu1_prog != VU1_PC_TILES)
		vu1_open();
	vu1_tile_tex0 = tex0;
	vu1_tile_rgbaq = rgbaq;
}

static inline void tile_emit_vu1(u64 tex0, u64 rgbaq, int u0_p, int v0_p, int x0, int y0,
                                 int du, int dv, int dx, unsigned z)
{
	if (__builtin_expect(((tex0 ^ vu1_tile_tex0) | (rgbaq ^ vu1_tile_rgbaq)) != 0ull, 0))
		tile_emit_setup(tex0, rgbaq);
	u64 lo = (u64)(u16)u0_p | ((u64)(u16)v0_p << 16) | ((u64)(u16)x0 << 32) | ((u64)(u16)y0 << 48);
	u64 hi = (u64)(u16)du | ((u64)(u16)dv << 16) | ((u64)(u16)dx << 32) | ((u64)(u16)z << 48);
	sq_pair(sp, lo, hi);
	sp += 2;
	if (__builtin_expect(++vu1_count == VU1_BATCH_MAX, 0))
		vu1_close();
}

static __attribute__((noinline)) void flush_obj_recs(void)
{
	if (!obj_count)
		return;
	set_ztest(ZTST_ALWAYS);
	const u64 base_tex0 = atlas[1].tex0;
	const int clut0 = vram->clut[0] >> 6;
	unsigned last_flags = 0x100u;
	u64 tex0 = 0, rgbaq = 0;
	for (unsigned i = obj_count; i-- > 0;)
	{
		const TileRec &t = obj_recs[i];
		if (t.flags != last_flags)
		{
			last_flags = t.flags;
			int cbp = clut0 + (t.flags & 15);
			unsigned c = (t.flags & 0x10) ? 0 : 0x808080;
			unsigned alpha = (t.flags & 0x20) ? 0x80 : 0x40;
			tex0 = base_tex0 | ((u64)cbp << 37);
			rgbaq = (u64)c | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);
		}
		tile_emit_vu1(tex0, rgbaq, t.u0, t.v0, t.x0, t.y0, t.du, t.dv, t.dx, t.z);
	}
	run_close();
}

void S9xGSOBJEnd(void)
{
	if (!band_active || !in_obj)
		return;
	in_obj = false;
	flush_obj_recs();
}

#ifdef _MIPS_ARCH_R5900
/* Direct GS sprite batcher: replaces DrawOBJS's per-tile indirect function
 * pointer calls (*DrawTile / *DrawClippedTile) and hoists single-window
 * clipping, 4bpp atlas coordinates, and tile-cache pointers out of the loop. */
bool8 S9xGSDrawOBJS(int D)
{
	if (!band_active)
		return FALSE;

	BG.InterlaceLine = S9xInterlaceField() ? 8 : 0;
	GFX.Z1 = 2;
	obj_count = 0;
	in_obj = false;

	const unsigned clip_count = GFX.Clip[4].Count;
	if (clip_count == 0)
		return TRUE;

	const Atlas &a = atlas[1];
	uint8 * __restrict__ const buf = BG.Buffer;
	uint8 * __restrict__ const buffered = BG.Buffered;
	uint8 * __restrict__ const valid = a.valid;
	const uint32 tile_addr_base = BG.TileAddress;
	const uint32 name_sel = BG.NameSelect;
	const int xs = band_xscale;
	const bool sub = screen_sub;
	const bool en_math = BG.EnableMath;
	const int sprite_limit = (Settings.MaxSpriteTilesPerLine == 128) ? 128 : 32;

	auto push_obj_tile = [&](uint32 Tile, int x0_snes, int sp_px, int w, int y, int line, uint8 z, uint8 flags)
		__attribute__((always_inline)) {
		uint32 TileAddr = (tile_addr_base + ((Tile & 0x3ff) << 5) + ((Tile & 0x100) ? name_sel : 0)) & 0xffff;
		uint32 n = TileAddr >> 5;
		uint8 bf = buffered[n];
		if (__builtin_expect(!bf, 0))
		{
			bf = S9xConvertTile4(&buf[n << 6], TileAddr, Tile & 0x3ff);
			buffered[n] = bf;
		}
		if (bf == BLANK_TILE)
			return;
		if (__builtin_expect(!valid[n], 0))
			tile_upload(a, n, &buf[n << 6]);

		unsigned q = (n + (n >> 6) + 1) >> 6;
		unsigned r = n - (q << 6) + q;
		int tx = (int)(8 + (r << 3));
		int ty = (int)(8 + (q << 3));
		int u0_p, du;
		if (Tile & H_FLIP)
		{
			u0_p = tx + 7 - sp_px;
			du = -w;
		}
		else
		{
			u0_p = tx + sp_px;
			du = w;
		}

		ps2_gs_stats.tiles++;
		if (obj_count < OBJ_MAX)
		{
			TileRec &t = obj_recs[obj_count++];
			t.u0 = (int16)u0_p;
			t.v0 = (int16)(ty + line);
			t.x0 = (int16)(x0_snes * xs);
			t.y0 = (int16)y;
			t.du = (int16)du;
			t.dv = 1;
			t.dx = (int16)(w * xs);
			t.z = z;
			t.flags = flags;
		}
	};

	if (__builtin_expect(clip_count == 1, 1))
	{
		const int c_left = (int)GFX.Clip[4].Left[0];
		const int c_right = (int)GFX.Clip[4].Right[0];
		const int dm = GFX.Clip[4].DrawMode[0];
		if (!dm || c_left >= c_right)
			return TRUE;
		const uint8 clip_flag = !(dm & 1) ? 0x10 : 0;
		const bool clip_allows_math = en_math && (dm & 2) != 0;

		/* Fast path: when no sprite/tile overflow occurs in this band and
		 * OAM priority is standard FirstSprite rotation, walk sprites once
		 * back-to-front and emit multi-scanline (up to 8px tall) GS sprites
		 * directly without buffering 8x1 strips in obj_recs[]. */
		bool fast_direct = !IPPU.InterlaceOBJ &&
		                   (!PPU.OAMPriorityRotation || !(PPU.OAMFlip & PPU.OAMAddr & 1));
		if (fast_direct && GFX.OBJLines[GFX.EndY].RTOFlags != 0)
		{
			for (uint32 Y = GFX.StartY; Y <= GFX.EndY; Y++)
			{
				if (GFX.OBJLines[Y].Tiles < 0 || GFX.OBJLines[Y].OBJ[sprite_limit - 1].Sprite >= 0)
				{
					fast_direct = false;
					break;
				}
			}
		}

		if (__builtin_expect(fast_direct, 1))
		{
			struct GsVisObj { uint8 s, w, h, vp; int16 x; };
			static GsVisObj vis_objs[128];
			static unsigned vis_count = 0;
			static uint32 vis_gen = 0;

			if (vis_gen != S9xGSObjGen)
			{
				static const uint8 obj_sh[8] = { 8, 8, 8, 16, 16, 32, 32, 32 };
				static const uint8 obj_lh[8] = { 16, 32, 64, 32, 64, 64, 64, 32 };
				const unsigned sz_idx = PPU.OBJSizeSelect & 7u;
				const uint8 SmallHeight = obj_sh[sz_idx];
				const uint8 LargeHeight = obj_lh[sz_idx];
				const uint8 FirstSprite = PPU.FirstSprite;
				uint8 S = (FirstSprite - 1) & 0x7f;
				unsigned vc = 0;
				for (int cnt = 0; cnt < 128; cnt++, S = (S - 1) & 0x7f)
				{
					const int w_spr = GFX.OBJWidths[S];
					const int X_raw = PPU.OBJ[S].HPos;
					if (X_raw == -256 || X_raw <= -w_spr || X_raw >= 256)
						continue;
					vis_objs[vc].s = S;
					vis_objs[vc].w = (uint8)w_spr;
					vis_objs[vc].h = PPU.OBJ[S].Size ? LargeHeight : SmallHeight;
					vis_objs[vc].vp = (uint8)(PPU.OBJ[S].VPos & 0xff);
					vis_objs[vc].x = (int16)X_raw;
					vc++;
				}
				vis_count = vc;
				vis_gen = S9xGSObjGen;
			}

			const u64 base_tex0 = a.tex0;
			const int clut0 = vram->clut[0] >> 6;
			const unsigned rgb_c = !(dm & 1) ? 0u : 0x808080u;
			const int band_y0 = (int)GFX.StartY;
			const int band_y1 = (int)GFX.EndY;
			bool emitted_any = false;

			for (unsigned vi = 0; vi < vis_count; vi++)
			{
				const int X_raw = vis_objs[vi].x;
				const int w_spr = vis_objs[vi].w;
				if (X_raw >= c_right || X_raw + w_spr <= c_left)
					continue;

				const int h_spr = vis_objs[vi].h;
				const int vp = vis_objs[vi].vp;
				const uint8 S = vis_objs[vi].s;
				int seg_y0[2], seg_y1[2], seg_l0[2], nseg = 0;
				if (vp + h_spr <= 256)
				{
					int y0 = (vp > band_y0) ? vp : band_y0;
					int y1 = (vp + h_spr - 1 < band_y1) ? (vp + h_spr - 1) : band_y1;
					if (y0 <= y1)
					{
						seg_y0[0] = y0; seg_y1[0] = y1; seg_l0[0] = y0 - vp;
						nseg = 1;
					}
				}
				else
				{
					if (vp <= band_y1)
					{
						int y0 = (vp > band_y0) ? vp : band_y0;
						if (y0 <= band_y1)
						{
							seg_y0[nseg] = y0; seg_y1[nseg] = band_y1; seg_l0[nseg] = y0 - vp;
							nseg++;
						}
					}
					int wrap_end = vp + h_spr - 257;
					if (band_y0 <= wrap_end)
					{
						int y1 = (wrap_end < band_y1) ? wrap_end : band_y1;
						if (band_y0 <= y1)
						{
							seg_y0[nseg] = band_y0; seg_y1[nseg] = y1; seg_l0[nseg] = 256 - vp + band_y0;
							nseg++;
						}
					}
				}
				if (!nseg)
					continue;

				if (!emitted_any)
				{
					set_ztest(ZTST_ALWAYS);
					emitted_any = true;
				}

				const uint8 pal = PPU.OBJ[S].Palette;
				const uint8 z = (uint8)(D + PPU.OBJ[S].Priority * 4);
				const bool vflip = PPU.OBJ[S].VFlip != 0;
				const bool hflip = PPU.OBJ[S].HFlip != 0;
				const int cbp = clut0 + (8 + (pal & 7));
				const u64 tex0 = base_tex0 | ((u64)cbp << 37);
				const unsigned alpha = (sub || (clip_allows_math && (pal & 4))) ? 0x80u : 0x40u;
				const u64 rgbaq = (u64)rgb_c | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);
				const int name_hi = PPU.OBJ[S].Name & 0x100;
				const int name_row0 = PPU.OBJ[S].Name & 0xf0;
				const int tile_x0 = hflip ? ((PPU.OBJ[S].Name + (w_spr >> 3) - 1) & 0x0f) : (PPU.OBJ[S].Name & 0x0f);
				const int tile_inc = hflip ? -1 : 1;
				const uint32 name_off = name_hi ? name_sel : 0u;

				for (int sg = 0; sg < nseg; sg++)
				{
					int y = seg_y0[sg];
					const int y_end = seg_y1[sg];
					int line = seg_l0[sg];
					while (y <= y_end)
					{
						const int l_in_tile = line & 7;
						int dy = 8 - l_in_tile;
						if (y + dy - 1 > y_end)
							dy = y_end - y + 1;
						const int eff_line = vflip ? (line ^ (w_spr - 1)) : line;
						const int base_tile = (((eff_line << 1) + name_row0) & 0xf0) | name_hi;
						int TileX = tile_x0;
						int X = X_raw;
						const int X_end = X_raw + w_spr;
						for (; X < X_end; TileX = (TileX + tile_inc) & 0x0f, X += 8)
						{
							if (X >= c_right)
								break;
							if (X + 8 <= c_left)
								continue;
							const int x0 = (X < c_left) ? c_left : X;
							const int x1 = (X + 8 > c_right) ? c_right : (X + 8);
							const int sp_px = x0 - X;
							const int w = x1 - x0;
							const uint32 Tile = (uint32)(base_tile | TileX);
							const uint32 TileAddr = (tile_addr_base + (Tile << 5) + name_off) & 0xffff;
							const uint32 n = TileAddr >> 5;
							uint8 bf = buffered[n];
							if (__builtin_expect(!bf, 0))
							{
								bf = S9xConvertTile4(&buf[n << 6], TileAddr, Tile);
								buffered[n] = bf;
							}
							if (bf == BLANK_TILE)
								continue;
							if (__builtin_expect(!valid[n], 0))
								tile_upload(a, n, &buf[n << 6]);
							const unsigned q = (n + (n >> 6) + 1) >> 6;
							const unsigned r = n - (q << 6) + q;
							const int tx = (int)(8 + (r << 3));
							const int ty = (int)(8 + (q << 3));
							int u0_p, du, v0_p, dv;
							if (hflip)
							{
								u0_p = tx + 7 - sp_px;
								du = -w;
							}
							else
							{
								u0_p = tx + sp_px;
								du = w;
							}
							if (vflip)
							{
								v0_p = ty + 7 - l_in_tile;
								dv = -dy;
							}
							else
							{
								v0_p = ty + l_in_tile;
								dv = dy;
							}
							ps2_gs_stats.tiles++;
							tile_emit_vu1(tex0, rgbaq, u0_p, v0_p, x0 * xs, y, du, dv, (x1 - x0) * xs, z);
						}
						y += dy;
						line += dy;
					}
				}
			}
			if (emitted_any)
				run_close();
			return TRUE;
		}

		for (uint32 Y = GFX.StartY; Y <= GFX.EndY; Y++)
		{
			int I = 0;
			int tiles = GFX.OBJLines[Y].Tiles;
			for (int S = GFX.OBJLines[Y].OBJ[I].Sprite; S >= 0 && I < sprite_limit; S = GFX.OBJLines[Y].OBJ[++I].Sprite)
			{
				tiles += GFX.OBJVisibleTiles[S];
				if (tiles <= 0)
					continue;

				const uint8 pal = PPU.OBJ[S].Palette;
				int BaseTile = (((GFX.OBJLines[Y].OBJ[I].Line << 1) + (PPU.OBJ[S].Name & 0xf0)) & 0xf0) |
					       (PPU.OBJ[S].Name & 0x100) | (pal << 10);
				int TileX = PPU.OBJ[S].Name & 0x0f;
				int line = GFX.OBJLines[Y].OBJ[I].Line & 7;
				int TileInc = 1;
				if (PPU.OBJ[S].HFlip)
				{
					TileX = (TileX + (GFX.OBJWidths[S] >> 3) - 1) & 0x0f;
					BaseTile |= H_FLIP;
					TileInc = -1;
				}
				uint8 z = (uint8)(D + PPU.OBJ[S].Priority * 4);
				uint8 flags = (uint8)((8u + (pal & 7u)) | clip_flag |
						      ((sub || (clip_allows_math && (pal & 4))) ? 0x20 : 0));

				int X = PPU.OBJ[S].HPos;
				if (X == -256)
					X = 256;
				int X_end = PPU.OBJ[S].HPos + GFX.OBJWidths[S];
				for (int t = tiles; X <= 256 && X < X_end; TileX = (TileX + TileInc) & 0x0f, X += 8)
				{
					if (X < -7 || --t < 0 || X == 256)
						continue;
					int x0 = X < c_left ? c_left : X;
					int x1 = (X + 8) > c_right ? c_right : (X + 8);
					if (x0 < x1)
						push_obj_tile((uint32)(BaseTile | TileX), x0, x0 - X, x1 - x0, (int)Y, line, z, flags);
				}
			}
		}
	}
	else
	{
		for (uint32 Y = GFX.StartY; Y <= GFX.EndY; Y++)
		{
			int I = 0;
			int tiles = GFX.OBJLines[Y].Tiles;
			for (int S = GFX.OBJLines[Y].OBJ[I].Sprite; S >= 0 && I < sprite_limit; S = GFX.OBJLines[Y].OBJ[++I].Sprite)
			{
				tiles += GFX.OBJVisibleTiles[S];
				if (tiles <= 0)
					continue;

				const uint8 pal = PPU.OBJ[S].Palette;
				int BaseTile = (((GFX.OBJLines[Y].OBJ[I].Line << 1) + (PPU.OBJ[S].Name & 0xf0)) & 0xf0) |
					       (PPU.OBJ[S].Name & 0x100) | (pal << 10);
				int TileX = PPU.OBJ[S].Name & 0x0f;
				int line = GFX.OBJLines[Y].OBJ[I].Line & 7;
				int TileInc = 1;
				if (PPU.OBJ[S].HFlip)
				{
					TileX = (TileX + (GFX.OBJWidths[S] >> 3) - 1) & 0x0f;
					BaseTile |= H_FLIP;
					TileInc = -1;
				}
				uint8 z = (uint8)(D + PPU.OBJ[S].Priority * 4);
				int DrawMode = 3;
				uint8 flags = 0;
				unsigned clip = 0;
				int next_clip = -1000;
				int X = PPU.OBJ[S].HPos;
				if (X == -256)
					X = 256;
				int X_end = PPU.OBJ[S].HPos + GFX.OBJWidths[S];
				for (int t = tiles; X <= 256 && X < X_end; TileX = (TileX + TileInc) & 0x0f, X += 8)
				{
					if (X < -7 || --t < 0 || X == 256)
						continue;
					for (int x = X; x < X + 8;)
					{
						if (x >= next_clip)
						{
							for (; clip < clip_count && (int)GFX.Clip[4].Left[clip] <= x; clip++)
								;
							if (clip == 0 || x >= (int)GFX.Clip[4].Right[clip - 1])
							{
								DrawMode = 0;
								next_clip = (clip < clip_count) ? (int)GFX.Clip[4].Left[clip] : 1000;
							}
							else
							{
								DrawMode = GFX.Clip[4].DrawMode[clip - 1];
								next_clip = (int)GFX.Clip[4].Right[clip - 1];
								bool math = en_math && (pal & 4) && (DrawMode & 2);
								flags = (uint8)((8u + (pal & 7u)) | (!(DrawMode & 1) ? 0x10 : 0) |
										((sub || math) ? 0x20 : 0));
							}
						}
						int w = (next_clip <= X + 8) ? (next_clip - x) : (X + 8 - x);
						if (DrawMode)
							push_obj_tile((uint32)(BaseTile | TileX), x, x - X, w, (int)Y, line, z, flags);
						x += w;
					}
				}
			}
		}
	}

	flush_obj_recs();
	return TRUE;
}

/* Direct GS background row batcher for standard/pseudo-hires Modes 0/1/3:
 * eliminates 1,000+ indirect (DrawTile / DrawClippedTile) calls per frame
 * and hoists ZTEST, RGBAQ, atlas metadata, and tile-size branches. */
extern struct SLineData LineData[240];

bool8 S9xGSDrawBackground(int bg, uint8 Zh, uint8 Zl)
{
	if (!band_active || PPU.BGMode == 5 || PPU.BGMode == 6 || IPPU.Interlace)
		return FALSE;

	BG.TileAddress = PPU.BG[bg].NameBase << 1;
	const unsigned clip_count = GFX.Clip[bg].Count;
	if (clip_count == 0)
		return TRUE;

	uint16 *SC0 = (uint16 *)&Memory.VRAM[PPU.BG[bg].SCBase << 1];
	uint16 *SC1 = (PPU.BG[bg].SCSize & 1) ? SC0 + 1024 : SC0;
	if (SC1 >= (uint16 *)(Memory.VRAM + 0x10000))
		SC1 -= 0x8000;
	uint16 *SC2 = (PPU.BG[bg].SCSize & 2) ? SC1 + 1024 : SC0;
	if (SC2 >= (uint16 *)(Memory.VRAM + 0x10000))
		SC2 -= 0x8000;
	uint16 *SC3 = (PPU.BG[bg].SCSize & 1) ? SC2 + 1024 : SC2;
	if (SC3 >= (uint16 *)(Memory.VRAM + 0x10000))
		SC3 -= 0x8000;

	const bool tile_h8 = (BG.TileSizeH == 8);
	const bool tile_v16 = (BG.TileSizeV == 16);
	const uint32 OffsetMask = tile_h8 ? 0x1ffu : 0x3ffu;
	const int OffsetShift = tile_v16 ? 4 : 3;

	const uint32 tile_shift = BG.TileShift;
	const uint32 tile_addr_base = BG.TileAddress;
	const Atlas &a = atlas[tile_shift - 4];
	const u64 base_tex0 = a.tex0;
	uint8 * __restrict__ const buf = BG.Buffer;
	uint8 * __restrict__ const buffered = BG.Buffered;
	uint8 * __restrict__ const valid = a.valid;
	const int xs = band_xscale;
	const unsigned pal_shift = BG.PaletteShift;
	const unsigned pal_mask = BG.PaletteMask;
	const unsigned start_pal = BG.StartPalette;
	const bool dc_mode = BG.DirectColourMode;
	const int clut0 = vram->clut[0] >> 6;
	const int clut1 = vram->clut[1] >> 6;
	const int clut20 = vram->clut[2] >> 6;
	const int clut21 = vram->clut[3] >> 6;

	set_ztest(ZTST_GREATER);

	u64 *lsp = NULL;
	unsigned lcnt = 0;
	u64 ltex0 = 0;
	uint32 tiles_emitted = 0;

	auto emit_bg_tile = [&](uint32 Tile, int x0_snes, int sp_px, int w, int y, int line, int dy, u64 rgbaq)
		__attribute__((always_inline)) {
		uint32 TileAddr = (tile_addr_base + ((Tile & 0x3ff) << tile_shift)) & 0xffff;
		uint32 n = TileAddr >> tile_shift;
		uint8 bf = buffered[n];
		if (__builtin_expect(!bf, 0))
		{
			if (tile_shift == 5)
				bf = S9xConvertTile4(&buf[n << 6], TileAddr, Tile & 0x3ff);
			else if (tile_shift == 4)
				bf = S9xConvertTile2(&buf[n << 6], TileAddr, Tile & 0x3ff);
			else
				bf = BG.ConvertTile(&buf[n << 6], TileAddr, Tile & 0x3ff);
			buffered[n] = bf;
		}
		if (bf == BLANK_TILE)
			return;
		if (__builtin_expect(!valid[n], 0))
		{
			sp = lsp; vu1_count = lcnt;
			tile_upload(a, n, &buf[n << 6]);
			lsp = sp; lcnt = vu1_count; ltex0 = ~0ull;
		}

		int tx, ty;
		tile_xy(a, n, tx, ty);
		int hflip = (Tile & H_FLIP) != 0;
		int vflip = (Tile & V_FLIP) != 0;
		int u0_p = hflip ? (tx + 7 - sp_px) : (tx + sp_px);
		int du = hflip ? -w : w;
		int v0_p = vflip ? (ty + 7 - line) : (ty + line);
		int dv = vflip ? -dy : dy;

		int cbp;
		if (tile_shift == 5)
		{
			unsigned base = ((Tile >> pal_shift) & pal_mask) + start_pal;
			cbp = clut0 + ((base >> 4) & 15);
		}
		else if (tile_shift == 4)
		{
			unsigned base = ((Tile >> pal_shift) & pal_mask) + start_pal;
			cbp = ((base & 0x40) ? clut21 : clut20) + ((base >> 2) & 15);
		}
		else
		{
			cbp = dc_mode ? (vram->clut_dc[(Tile >> 10) & 7] >> 6) : clut1;
		}

		u64 tex0 = base_tex0 | ((u64)cbp << 37);
		if (__builtin_expect(tex0 != ltex0, 0))
		{
			sp = lsp; vu1_count = lcnt;
			tile_emit_setup(tex0, rgbaq);
			lsp = sp; lcnt = vu1_count; ltex0 = tex0;
		}
		unsigned z = (Tile & 0x2000) ? Zh : Zl;
		tiles_emitted++;
		int x0_gs = x0_snes * xs;
		int dx_gs = w * xs;
		u64 lo = (u64)(u16)u0_p | ((u64)(u16)v0_p << 16) | ((u64)(u16)x0_gs << 32) | ((u64)(u16)y << 48);
		u64 hi = (u64)(u16)du | ((u64)(u16)dv << 16) | ((u64)(u16)dx_gs << 32) | ((u64)(u16)z << 48);
		sq_pair(lsp, lo, hi);
		lsp += 2;
		if (__builtin_expect(++lcnt == VU1_BATCH_MAX, 0))
		{
			sp = lsp; vu1_count = lcnt;
			vu1_close();
			lsp = sp; lcnt = 0; ltex0 = ~0ull;
		}
	};

	#define GS_TILE_PLUS(t, x) (((t) & 0xfc00u) | (((t) + (x)) & 0x3ffu))

	for (unsigned clip = 0; clip < clip_count; clip++)
	{
		GFX.ClipColors = !(GFX.Clip[bg].DrawMode[clip] & 1);
		bool math = BG.EnableMath && (GFX.Clip[bg].DrawMode[clip] & 2);
		unsigned rgb = GFX.ClipColors ? 0 : 0x808080;
		unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
		const u64 rgbaq = (u64)rgb | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);

		lsp = sp;
		lcnt = vu1_count;
		ltex0 = (vu1_tag && vu1_prog == VU1_PC_TILES && vu1_tile_rgbaq == rgbaq) ? vu1_tile_tex0 : ~0ull;

		uint32 Lines;
		for (uint32 Y = GFX.StartY; Y <= GFX.EndY; Y += Lines)
		{
			uint32 VOffset = LineData[Y].BG[bg].VOffset;
			uint32 HOffset = LineData[Y].BG[bg].HOffset;
			int line = (int)((Y + VOffset) & 7);

			for (Lines = 1; Lines < GFX.LinesPerTile - (uint32)line; Lines++)
			{
				if ((VOffset != LineData[Y + Lines].BG[bg].VOffset) ||
				    (HOffset != LineData[Y + Lines].BG[bg].HOffset))
					break;
			}
			if (Y + Lines > GFX.EndY)
				Lines = GFX.EndY - Y + 1;

			uint32 t1 = ((VOffset + Y) & 8) ? 16 : 0;
			uint32 t2 = t1 ^ 16;
			uint32 TilemapRow = (VOffset + Y) >> OffsetShift;
			BG.InterlaceLine = ((VOffset + Y) & 1) << 3;

			uint16 *b1 = (TilemapRow & 0x20) ? SC2 : SC0;
			uint16 *b2 = (TilemapRow & 0x20) ? SC3 : SC1;
			b1 += (TilemapRow & 0x1f) << 5;
			b2 += (TilemapRow & 0x1f) << 5;

			uint32 Left = GFX.Clip[bg].Left[clip];
			uint32 Right = GFX.Clip[bg].Right[clip];
			uint32 Width = Right - Left;
			if (!Width)
				continue;

			uint32 HPos = (HOffset + Left) & OffsetMask;
			uint32 HTile = HPos >> 3;
			int cur_x = (int)Left;
			uint16 *t;

			if (tile_h8)
			{
				t = (HTile > 31) ? (b2 + (HTile & 0x1f)) : (b1 + HTile);
				uint32 l = HPos & 7;
				while (Width > 0)
				{
					uint32 w = 8 - l;
					if (w > Width)
						w = Width;
					uint32 Tile = READ_WORD(t);
					if (tile_v16)
						Tile = GS_TILE_PLUS(Tile, (Tile & V_FLIP) ? t2 : t1);
					emit_bg_tile(Tile, cur_x, (int)l, (int)w, (int)Y, line, (int)Lines, rgbaq);
					t++;
					if (HTile == 31)
						t = b2;
					else if (HTile == 63)
						t = b1;
					HTile++;
					cur_x += (int)w;
					Width -= w;
					l = 0;
				}
			}
			else
			{
				t = (HTile > 63) ? (b2 + ((HTile >> 1) & 0x1f)) : (b1 + (HTile >> 1));
				uint32 l = HPos & 7;
				while (Width > 0)
				{
					uint32 w = 8 - l;
					if (w > Width)
						w = Width;
					uint32 Tile = READ_WORD(t);
					if (tile_v16)
						Tile = GS_TILE_PLUS(Tile, (Tile & V_FLIP) ? t2 : t1);
					Tile = GS_TILE_PLUS(Tile, (Tile & H_FLIP) ? (1u - (HTile & 1u)) : (HTile & 1u));
					emit_bg_tile(Tile, cur_x, (int)l, (int)w, (int)Y, line, (int)Lines, rgbaq);
					t += HTile & 1;
					if (HTile == 63)
						t = b2;
					else if (HTile == 127)
						t = b1;
					HTile++;
					cur_x += (int)w;
					Width -= w;
					l = 0;
				}
			}
		}
		sp = lsp;
		vu1_count = lcnt;
	}
	ps2_gs_stats.tiles += tiles_emitted;

	#undef GS_TILE_PLUS
	return TRUE;
}

/* Cold 4bpp tile converter for S9xGSDrawBackgroundOffset so GCC keeps the
 * hot tile loop free of call-clobber spills. */
static __attribute__((noinline, cold)) uint8 bg_offset_convert4(uint8 *buf, uint8 *buffered, uint32 n, uint32 tile_id)
{
	uint8 bf = S9xConvertTile4(&buf[n << 6], n << 5, tile_id);
	buffered[n] = bf;
	return bf;
}

/* General (16x16 / 2bpp / 8bpp / non-standard palette) Mode 2/4 OPT fallback. */
static __attribute__((noinline)) bool8 draw_bg_offset_general(int bg, uint8 Zh, uint8 Zl, int VOffOff,
							      uint16 *BPS0, uint16 *BPS1, uint16 *BPS2, uint16 *BPS3,
							      uint16 *SC0, uint16 *SC1, uint16 *SC2, uint16 *SC3)
{
	const unsigned clip_count = GFX.Clip[bg].Count;
	const bool tile_h8 = (BG.TileSizeH == 8);
	const bool tile_v16 = (BG.TileSizeV == 16);
	const uint32 OffsetMask = tile_h8 ? 0x1ffu : 0x3ffu;
	const int OffsetShift = tile_v16 ? 4 : 3;
	const bool off_h8 = (BG.OffsetSizeH == 8);
	const uint32 Offset2Mask = (BG.OffsetSizeH == 16) ? 0x3ffu : 0x1ffu;
	const int Offset2Shift = (BG.OffsetSizeV == 16) ? 4 : 3;
	const uint32 OffsetEnableMask = 0x2000u << bg;

	const uint32 tile_shift = BG.TileShift;
	const uint32 tile_addr_base = BG.TileAddress;
	const Atlas &a = atlas[tile_shift - 4];
	const u64 base_tex0 = a.tex0;
	uint8 * __restrict__ const buf = BG.Buffer;
	uint8 * __restrict__ const buffered = BG.Buffered;
	uint8 * __restrict__ const valid = a.valid;
	const int xs = band_xscale;
	const unsigned pal_shift = BG.PaletteShift;
	const unsigned pal_mask = BG.PaletteMask;
	const unsigned start_pal = BG.StartPalette;
	const bool dc_mode = BG.DirectColourMode;
	const int clut0 = vram->clut[0] >> 6;
	const int clut1 = vram->clut[1] >> 6;
	const int clut20 = vram->clut[2] >> 6;
	const int clut21 = vram->clut[3] >> 6;

	#define GS_TILE_PLUS(t, x) (((t) & 0xfc00u) | (((t) + (x)) & 0x3ffu))

	for (unsigned clip = 0; clip < clip_count; clip++)
	{
		GFX.ClipColors = !(GFX.Clip[bg].DrawMode[clip] & 1);
		bool math = BG.EnableMath && (GFX.Clip[bg].DrawMode[clip] & 2);
		unsigned rgb = GFX.ClipColors ? 0 : 0x808080;
		unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
		const u64 rgbaq = (u64)rgb | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);

		const uint32 clip_left = GFX.Clip[bg].Left[clip];
		const uint32 clip_right = GFX.Clip[bg].Right[clip];
		if (clip_left >= clip_right)
			continue;

		for (uint32 Y0 = GFX.StartY; Y0 <= GFX.EndY; )
		{
			uint32 VOff = LineData[Y0].BG[2].VOffset - 1u;
			uint32 HOff = LineData[Y0].BG[2].HOffset;
			uint32 HOffsetRow = VOff >> Offset2Shift;
			uint32 VOffsetRow = (VOff + (uint32)VOffOff) >> Offset2Shift;
			uint32 HScroll = LineData[Y0].BG[bg].HOffset;
			uint32 VScroll = LineData[Y0].BG[bg].VOffset;

			uint32 Y1 = Y0;
			while (Y1 < GFX.EndY)
			{
				uint32 yn = Y1 + 1u;
				uint32 vn = LineData[yn].BG[2].VOffset - 1u;
				if ((vn >> Offset2Shift) != HOffsetRow ||
				    ((vn + (uint32)VOffOff) >> Offset2Shift) != VOffsetRow ||
				    LineData[yn].BG[2].HOffset != HOff ||
				    LineData[yn].BG[bg].HOffset != HScroll ||
				    LineData[yn].BG[bg].VOffset != VScroll)
					break;
				Y1 = yn;
			}

			uint16 *s1 = (HOffsetRow & 0x20) ? BPS2 : BPS0;
			uint16 *s2 = (HOffsetRow & 0x20) ? BPS3 : BPS1;
			s1 += (HOffsetRow & 0x1f) << 5;
			s2 += (HOffsetRow & 0x1f) << 5;
			uint16 *sv = ((VOffsetRow & 0x20) ? BPS2 : BPS0) + ((VOffsetRow & 0x1f) << 5);
			int32 VOffsetOffset = (int32)(sv - s1);

			uint32 Left = clip_left;
			uint32 Width = clip_right - clip_left;
			bool left_edge = (Left < (8u - (HScroll & 7u)));

			while (Left < clip_right)
			{
				uint32 VOffset, HOffset;
				if (left_edge)
				{
					VOffset = VScroll;
					HOffset = HScroll;
					left_edge = false;
				}
				else
				{
					uint32 HOffTile = ((HOff + Left - 1u) & Offset2Mask) >> 3;
					uint16 *s;
					if (off_h8)
						s = (HOffTile > 31) ? (s2 + (HOffTile & 0x1f)) : (s1 + HOffTile);
					else
						s = (HOffTile > 63) ? (s2 + ((HOffTile >> 1) & 0x1f)) : (s1 + (HOffTile >> 1));

					uint16 HCellOffset = READ_WORD(s);
					uint16 VCellOffset;
					if (VOffOff)
						VCellOffset = READ_WORD(s + VOffsetOffset);
					else
					{
						if (HCellOffset & 0x8000)
						{
							VCellOffset = HCellOffset;
							HCellOffset = 0;
						}
						else
							VCellOffset = 0;
					}

					VOffset = (VCellOffset & OffsetEnableMask) ? (uint32)(VCellOffset + 1u) : VScroll;
					HOffset = (HCellOffset & OffsetEnableMask) ? ((HCellOffset & ~7u) | (HScroll & 7u)) : HScroll;
				}

				uint32 HPos = (HOffset + Left) & OffsetMask;
				uint32 HTile = HPos >> 3;
				uint32 l = HPos & 7u;
				uint32 w = 8u - l;
				if (w > Width)
					w = Width;

				for (uint32 y = Y0; y <= Y1; )
				{
					int line = (int)((y + VOffset) & 7u);
					uint32 dy = 8u - (uint32)line;
					if (y + dy - 1u > Y1)
						dy = Y1 - y + 1u;

					uint32 t1 = ((VOffset + y) & 8u) ? 16u : 0u;
					uint32 t2 = t1 ^ 16u;
					uint32 TilemapRow = (VOffset + y) >> OffsetShift;
					uint16 *b1 = (TilemapRow & 0x20) ? SC2 : SC0;
					uint16 *b2 = (TilemapRow & 0x20) ? SC3 : SC1;
					b1 += (TilemapRow & 0x1f) << 5;
					b2 += (TilemapRow & 0x1f) << 5;
					uint16 *t;
					if (tile_h8)
						t = (HTile > 31) ? (b2 + (HTile & 0x1f)) : (b1 + HTile);
					else
						t = (HTile > 63) ? (b2 + ((HTile >> 1) & 0x1f)) : (b1 + (HTile >> 1));

					uint32 Tile = READ_WORD(t);
					if (tile_v16)
						Tile = GS_TILE_PLUS(Tile, (Tile & V_FLIP) ? t2 : t1);
					if (!tile_h8)
						Tile = GS_TILE_PLUS(Tile, (Tile & H_FLIP) ? (1u - (HTile & 1u)) : (HTile & 1u));

					uint32 TileAddr = (tile_addr_base + ((Tile & 0x3ff) << tile_shift)) & 0xffff;
					uint32 n = TileAddr >> tile_shift;
					uint8 bf = buffered[n];
					if (__builtin_expect(!bf, 0))
					{
						if (tile_shift == 5)
							bf = S9xConvertTile4(&buf[n << 6], TileAddr, Tile & 0x3ff);
						else if (tile_shift == 4)
							bf = S9xConvertTile2(&buf[n << 6], TileAddr, Tile & 0x3ff);
						else
							bf = BG.ConvertTile(&buf[n << 6], TileAddr, Tile & 0x3ff);
						buffered[n] = bf;
					}
					if (bf != BLANK_TILE)
					{
						if (__builtin_expect(!valid[n], 0))
							tile_upload(a, n, &buf[n << 6]);

						int tx, ty;
						tile_xy(a, n, tx, ty);
						int u0_p, du, v0_p, dv;
						if (Tile & H_FLIP)
						{
							u0_p = tx + 7 - (int)l;
							du = -(int)w;
						}
						else
						{
							u0_p = tx + (int)l;
							du = (int)w;
						}
						if (Tile & V_FLIP)
						{
							v0_p = ty + 7 - line;
							dv = -(int)dy;
						}
						else
						{
							v0_p = ty + line;
							dv = (int)dy;
						}

						int cbp;
						if (tile_shift == 5)
						{
							unsigned base = ((Tile >> pal_shift) & pal_mask) + start_pal;
							cbp = clut0 + ((base >> 4) & 15);
						}
						else if (tile_shift == 4)
						{
							unsigned base = ((Tile >> pal_shift) & pal_mask) + start_pal;
							cbp = ((base & 0x40) ? clut21 : clut20) + ((base >> 2) & 15);
						}
						else
						{
							cbp = dc_mode ? (vram->clut_dc[(Tile >> 10) & 7] >> 6) : clut1;
						}

						u64 tex0 = base_tex0 | ((u64)cbp << 37);
						unsigned z = (Tile & 0x2000) ? Zh : Zl;
						ps2_gs_stats.tiles++;
						tile_emit_vu1(tex0, rgbaq, u0_p, v0_p, (int)Left * xs, (int)y, du, dv, (int)w * xs, z);
					}
					y += dy;
				}

				Left += w;
				Width -= w;
			}
			Y0 = Y1 + 1u;
		}
	}

	#undef GS_TILE_PLUS
	return TRUE;
}

/* Direct GS offset-per-tile (Mode 2 / Mode 4) batcher: merges consecutive
 * scanlines with identical OPT/scroll rows and emits full 8-line-tall tiles
 * per column instead of 8x1 strips (Star Fox: ~19,900 -> ~2,500 tiles/frame).
 * Specializes 4bpp 8x8 (all Mode 2 BGs, e.g. Star Fox BG0/BG1) into a tight,
 * spill-free loop with row-major VRAM scans whenever V-OPT is inactive. */
struct OptCol
{
	uint16 htile;
	uint16 voff;
	uint16 x0_gs;
	uint16 x1_gs;
	uint8 l;
	uint8 w;
};

/* Separated noinline helper for per-column V-OPT (e.g. Star Fox BG1 rolling
 * horizon) so GCC keeps atlas/buffered/valid/clut0/rgbaq in registers instead
 * of spilling them to the stack on every tile. */
static __attribute__((noinline)) void draw_bg_offset_vopt_cols(
	const OptCol * __restrict__ cols, int ncols, uint32 Y0, uint32 Y1,
	const uint16 *SC0, const uint16 *SC1, const uint16 *SC2, const uint16 *SC3,
	uint32 tile_base_idx, u64 rgbaq, uint8 Zh, uint8 Zl)
{
	const Atlas &a = atlas[1]; /* 4bpp: cols == 63 */
	const u64 base_tex0 = a.tex0;
	uint8 * __restrict__ const buf = BG.Buffer;
	uint8 * __restrict__ const buffered = BG.Buffered;
	uint8 * __restrict__ const valid = a.valid;
	const int clut0 = vram->clut[0] >> 6;
	uint32 tiles_emitted = 0;

	u64 *lsp = sp;
	unsigned lcnt = vu1_count;
	u64 ltex0 = (vu1_tag && vu1_prog == VU1_PC_TILES && vu1_tile_rgbaq == rgbaq) ? vu1_tile_tex0 : ~0ull;

	for (int ci = 0; ci < ncols; ci++)
	{
		const OptCol &col = cols[ci];
		uint32 ht = col.htile;
		const uint16 *sc_lo = (ht > 31u) ? (SC1 + (ht & 0x1fu)) : (SC0 + ht);
		const uint16 *sc_hi = (ht > 31u) ? (SC3 + (ht & 0x1fu)) : (SC2 + ht);
		uint32 VOffset = col.voff;
		int x0_gs = col.x0_gs;
		int dx_gs = col.x1_gs - x0_gs;
		int l = col.l;
		int w = col.w;

		for (uint32 y = Y0; y <= Y1; )
		{
			int line = (int)((y + VOffset) & 7u);
			uint32 dy = 8u - (uint32)line;
			if (y + dy - 1u > Y1)
				dy = Y1 - y + 1u;

			uint32 TilemapRow = (VOffset + y) >> 3;
			const uint16 *base = (TilemapRow & 0x20u) ? sc_hi : sc_lo;
			uint32 Tile = base[(TilemapRow & 0x1fu) << 5];

			uint32 n = (tile_base_idx + (Tile & 0x3ffu)) & 0x7ffu;
			uint8 bf = buffered[n];
			if (__builtin_expect(!bf, 0))
				bf = bg_offset_convert4(buf, buffered, n, Tile & 0x3ffu);
			if (bf != BLANK_TILE)
			{
				if (__builtin_expect(!valid[n], 0))
				{
					sp = lsp; vu1_count = lcnt;
					tile_upload(a, n, &buf[n << 6]);
					lsp = sp; lcnt = vu1_count; ltex0 = ~0ull;
				}

				unsigned q = (n + (n >> 6) + 1u) >> 6;
				unsigned r = n - (q << 6) + q;
				int tx = (int)(8u + (r << 3));
				int ty = (int)(8u + (q << 3));
				int hflip = (Tile & H_FLIP) != 0;
				int vflip = (Tile & V_FLIP) != 0;
				int u0_p = hflip ? (tx + 7 - l) : (tx + l);
				int du = hflip ? -w : w;
				int v0_p = vflip ? (ty + 7 - line) : (ty + line);
				int dv = vflip ? -(int)dy : (int)dy;

				int cbp = clut0 + ((int)(Tile >> 10) & 7);
				u64 tex0 = base_tex0 | ((u64)cbp << 37);
				if (__builtin_expect(tex0 != ltex0, 0))
				{
					sp = lsp; vu1_count = lcnt;
					tile_emit_setup(tex0, rgbaq);
					lsp = sp; lcnt = vu1_count; ltex0 = tex0;
				}
				unsigned z = (Tile & 0x2000u) ? Zh : Zl;
				tiles_emitted++;
				u64 lo = (u64)(u16)u0_p | ((u64)(u16)v0_p << 16) | ((u64)(u16)x0_gs << 32) | ((u64)(u16)y << 48);
				u64 hi = (u64)(u16)du | ((u64)(u16)dv << 16) | ((u64)(u16)dx_gs << 32) | ((u64)(u16)z << 48);
				sq_pair(lsp, lo, hi);
				lsp += 2;
				if (__builtin_expect(++lcnt == VU1_BATCH_MAX, 0))
				{
					sp = lsp; vu1_count = lcnt;
					vu1_close();
					lsp = sp; lcnt = 0; ltex0 = ~0ull;
				}
			}
			y += dy;
		}
	}
	sp = lsp;
	vu1_count = lcnt;
	ps2_gs_stats.tiles += tiles_emitted;
}

/* Separated noinline helper for row-major Mode 2 OPT without per-column V-OPT
 * (e.g. Star Fox BG0 3D viewport) with register-cached VU1 emitter state. */
static __attribute__((noinline)) void draw_bg_offset_flat_rows(
	const OptCol * __restrict__ cols, int ncols, uint32 Y0, uint32 Y1, uint32 VScroll,
	const uint16 *SC0, const uint16 *SC1, const uint16 *SC2, const uint16 *SC3,
	uint32 tile_base_idx, u64 rgbaq, uint8 Zh, uint8 Zl)
{
	const Atlas &a = atlas[1]; /* 4bpp: cols == 63 */
	const u64 base_tex0 = a.tex0;
	uint8 * __restrict__ const buf = BG.Buffer;
	uint8 * __restrict__ const buffered = BG.Buffered;
	uint8 * __restrict__ const valid = a.valid;
	const int clut0 = vram->clut[0] >> 6;
	uint32 tiles_emitted = 0;

	u64 *lsp = sp;
	unsigned lcnt = vu1_count;
	u64 ltex0 = (vu1_tag && vu1_prog == VU1_PC_TILES && vu1_tile_rgbaq == rgbaq) ? vu1_tile_tex0 : ~0ull;

	for (uint32 y = Y0; y <= Y1; )
	{
		int line = (int)((y + VScroll) & 7u);
		uint32 dy = 8u - (uint32)line;
		if (y + dy - 1u > Y1)
			dy = Y1 - y + 1u;

		uint32 TilemapRow = (VScroll + y) >> 3;
		uint32 row_off = (TilemapRow & 0x1fu) << 5;
		const uint16 *b1 = ((TilemapRow & 0x20u) ? SC2 : SC0) + row_off;
		const uint16 *b2 = ((TilemapRow & 0x20u) ? SC3 : SC1) + row_off;

		for (int ci = 0; ci < ncols; ci++)
		{
			const OptCol &col = cols[ci];
			uint32 ht = col.htile;
			uint32 Tile = (ht > 31u) ? b2[ht & 0x1fu] : b1[ht];

			uint32 n = (tile_base_idx + (Tile & 0x3ffu)) & 0x7ffu;
			uint8 bf = buffered[n];
			if (__builtin_expect(!bf, 0))
				bf = bg_offset_convert4(buf, buffered, n, Tile & 0x3ffu);
			if (bf != BLANK_TILE)
			{
				if (__builtin_expect(!valid[n], 0))
				{
					sp = lsp; vu1_count = lcnt;
					tile_upload(a, n, &buf[n << 6]);
					lsp = sp; lcnt = vu1_count; ltex0 = ~0ull;
				}

				unsigned q = (n + (n >> 6) + 1u) >> 6;
				unsigned r = n - (q << 6) + q;
				int tx = (int)(8u + (r << 3));
				int ty = (int)(8u + (q << 3));
				int l = col.l;
				int w = col.w;
				int hflip = (Tile & H_FLIP) != 0;
				int vflip = (Tile & V_FLIP) != 0;
				int u0_p = hflip ? (tx + 7 - l) : (tx + l);
				int du = hflip ? -w : w;
				int v0_p = vflip ? (ty + 7 - line) : (ty + line);
				int dv = vflip ? -(int)dy : (int)dy;

				int cbp = clut0 + ((int)(Tile >> 10) & 7);
				u64 tex0 = base_tex0 | ((u64)cbp << 37);
				if (__builtin_expect(tex0 != ltex0, 0))
				{
					sp = lsp; vu1_count = lcnt;
					tile_emit_setup(tex0, rgbaq);
					lsp = sp; lcnt = vu1_count; ltex0 = tex0;
				}
				unsigned z = (Tile & 0x2000u) ? Zh : Zl;
				int x0_gs = col.x0_gs;
				int dx_gs = col.x1_gs - x0_gs;
				tiles_emitted++;
				u64 lo = (u64)(u16)u0_p | ((u64)(u16)v0_p << 16) | ((u64)(u16)x0_gs << 32) | ((u64)(u16)y << 48);
				u64 hi = (u64)(u16)du | ((u64)(u16)dv << 16) | ((u64)(u16)dx_gs << 32) | ((u64)(u16)z << 48);
				sq_pair(lsp, lo, hi);
				lsp += 2;
				if (__builtin_expect(++lcnt == VU1_BATCH_MAX, 0))
				{
					sp = lsp; vu1_count = lcnt;
					vu1_close();
					lsp = sp; lcnt = 0; ltex0 = ~0ull;
				}
			}
		}
		y += dy;
	}
	sp = lsp;
	vu1_count = lcnt;
	ps2_gs_stats.tiles += tiles_emitted;
}

bool8 S9xGSDrawBackgroundOffset(int bg, uint8 Zh, uint8 Zl, int VOffOff)
{
	if (!band_active || PPU.BGMode == 5 || PPU.BGMode == 6 || IPPU.Interlace)
		return FALSE;

	BG.TileAddress = PPU.BG[bg].NameBase << 1;
	const unsigned clip_count = GFX.Clip[bg].Count;
	if (clip_count == 0)
		return TRUE;

	uint16 *BPS0 = (uint16 *)&Memory.VRAM[PPU.BG[2].SCBase << 1];
	uint16 *BPS1 = (PPU.BG[2].SCSize & 1) ? BPS0 + 1024 : BPS0;
	if (BPS1 >= (uint16 *)(Memory.VRAM + 0x10000))
		BPS1 -= 0x8000;
	uint16 *BPS2 = (PPU.BG[2].SCSize & 2) ? BPS1 + 1024 : BPS0;
	if (BPS2 >= (uint16 *)(Memory.VRAM + 0x10000))
		BPS2 -= 0x8000;
	uint16 *BPS3 = (PPU.BG[2].SCSize & 1) ? BPS2 + 1024 : BPS2;
	if (BPS3 >= (uint16 *)(Memory.VRAM + 0x10000))
		BPS3 -= 0x8000;

	uint16 *SC0 = (uint16 *)&Memory.VRAM[PPU.BG[bg].SCBase << 1];
	uint16 *SC1 = (PPU.BG[bg].SCSize & 1) ? SC0 + 1024 : SC0;
	if (SC1 >= (uint16 *)(Memory.VRAM + 0x10000))
		SC1 -= 0x8000;
	uint16 *SC2 = (PPU.BG[bg].SCSize & 2) ? SC1 + 1024 : SC0;
	if (SC2 >= (uint16 *)(Memory.VRAM + 0x10000))
		SC2 -= 0x8000;
	uint16 *SC3 = (PPU.BG[bg].SCSize & 1) ? SC2 + 1024 : SC2;
	if (SC3 >= (uint16 *)(Memory.VRAM + 0x10000))
		SC3 -= 0x8000;

	set_ztest(ZTST_GREATER);

	if (__builtin_expect(BG.TileSizeH != 8 || BG.TileSizeV != 8 || BG.TileShift != 5 ||
			     BG.PaletteShift != 6 || BG.PaletteMask != 0x70 || BG.StartPalette != 0, 0))
		return draw_bg_offset_general(bg, Zh, Zl, VOffOff, BPS0, BPS1, BPS2, BPS3, SC0, SC1, SC2, SC3);

	const bool off_h8 = (BG.OffsetSizeH == 8);
	const uint32 Offset2Mask = (BG.OffsetSizeH == 16) ? 0x3ffu : 0x1ffu;
	const int Offset2Shift = (BG.OffsetSizeV == 16) ? 4 : 3;
	const uint32 OffsetEnableMask = 0x2000u << bg;

	const uint32 tile_base_idx = BG.TileAddress >> 5;
	const int xs = band_xscale;

	OptCol cols[36];

	for (unsigned clip = 0; clip < clip_count; clip++)
	{
		GFX.ClipColors = !(GFX.Clip[bg].DrawMode[clip] & 1);
		bool math = BG.EnableMath && (GFX.Clip[bg].DrawMode[clip] & 2);
		unsigned rgb = GFX.ClipColors ? 0 : 0x808080;
		unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
		const u64 rgbaq = (u64)rgb | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);

		const uint32 clip_left = GFX.Clip[bg].Left[clip];
		const uint32 clip_right = GFX.Clip[bg].Right[clip];
		if (clip_left >= clip_right)
			continue;

		for (uint32 Y0 = GFX.StartY; Y0 <= GFX.EndY; )
		{
			uint32 VOff = LineData[Y0].BG[2].VOffset - 1u;
			uint32 HOff = LineData[Y0].BG[2].HOffset;
			uint32 HOffsetRow = VOff >> Offset2Shift;
			uint32 VOffsetRow = (VOff + (uint32)VOffOff) >> Offset2Shift;
			uint32 HScroll = LineData[Y0].BG[bg].HOffset;
			uint32 VScroll = LineData[Y0].BG[bg].VOffset;

			uint32 Y1 = Y0;
			while (Y1 < GFX.EndY)
			{
				uint32 yn = Y1 + 1u;
				uint32 vn = LineData[yn].BG[2].VOffset - 1u;
				if ((vn >> Offset2Shift) != HOffsetRow ||
				    ((vn + (uint32)VOffOff) >> Offset2Shift) != VOffsetRow ||
				    LineData[yn].BG[2].HOffset != HOff ||
				    LineData[yn].BG[bg].HOffset != HScroll ||
				    LineData[yn].BG[bg].VOffset != VScroll)
					break;
				Y1 = yn;
			}

			uint16 *s1 = (HOffsetRow & 0x20) ? BPS2 : BPS0;
			uint16 *s2 = (HOffsetRow & 0x20) ? BPS3 : BPS1;
			s1 += (HOffsetRow & 0x1f) << 5;
			s2 += (HOffsetRow & 0x1f) << 5;
			uint16 *sv = ((VOffsetRow & 0x20) ? BPS2 : BPS0) + ((VOffsetRow & 0x1f) << 5);
			int32 VOffsetOffset = (int32)(sv - s1);

			uint32 Left = clip_left;
			uint32 Width = clip_right - clip_left;
			bool left_edge = (Left < (8u - (HScroll & 7u)));
			int ncols = 0;
			bool any_vopt = false;

			while (Left < clip_right)
			{
				uint32 VOffset, HOffset;
				if (left_edge)
				{
					VOffset = VScroll;
					HOffset = HScroll;
					left_edge = false;
				}
				else
				{
					uint32 HOffTile = ((HOff + Left - 1u) & Offset2Mask) >> 3;
					uint16 *s;
					if (off_h8)
						s = (HOffTile > 31) ? (s2 + (HOffTile & 0x1f)) : (s1 + HOffTile);
					else
						s = (HOffTile > 63) ? (s2 + ((HOffTile >> 1) & 0x1f)) : (s1 + (HOffTile >> 1));

					uint16 HCellOffset = READ_WORD(s);
					uint16 VCellOffset;
					if (VOffOff)
						VCellOffset = READ_WORD(s + VOffsetOffset);
					else
					{
						if (HCellOffset & 0x8000)
						{
							VCellOffset = HCellOffset;
							HCellOffset = 0;
						}
						else
							VCellOffset = 0;
					}

					if (VCellOffset & OffsetEnableMask)
					{
						VOffset = (uint32)(VCellOffset + 1u);
						if (VOffset != VScroll)
							any_vopt = true;
					}
					else
						VOffset = VScroll;
					HOffset = (HCellOffset & OffsetEnableMask) ? ((HCellOffset & ~7u) | (HScroll & 7u)) : HScroll;
				}

				uint32 HPos = (HOffset + Left) & 0x1ffu;
				uint32 l = HPos & 7u;
				uint32 w = 8u - l;
				if (w > Width)
					w = Width;

				OptCol &col = cols[ncols++];
				col.htile = (uint16)(HPos >> 3);
				col.voff = (uint16)VOffset;
				col.x0_gs = (uint16)((int)Left * xs);
				col.x1_gs = (uint16)(((int)Left + (int)w) * xs);
				col.l = (uint8)l;
				col.w = (uint8)w;

				Left += w;
				Width -= w;
			}

			if (!any_vopt)
			{
				/* All columns share VScroll (e.g. Star Fox BG0 viewport): scan row-major! */
				draw_bg_offset_flat_rows(cols, ncols, Y0, Y1, VScroll, SC0, SC1, SC2, SC3,
				                         tile_base_idx, rgbaq, Zh, Zl);
			}
			else
			{
				/* Per-column V-OPT (e.g. Star Fox BG1 rolling horizon) */
				draw_bg_offset_vopt_cols(cols, ncols, Y0, Y1, SC0, SC1, SC2, SC3,
				                         tile_base_idx, rgbaq, Zh, Zl);
			}
			Y0 = Y1 + 1u;
		}
	}

	return TRUE;
}
#endif

static inline int tile_cbp(uint32 Tile)
{
	unsigned base = ((Tile >> BG.PaletteShift) & BG.PaletteMask) + BG.StartPalette;
	if (BG.TileShift == 5)
		return (vram->clut[0] >> 6) + ((base >> 4) & 15);
	if (BG.TileShift == 6)
		return BG.DirectColourMode ? (vram->clut_dc[(Tile >> 10) & 7] >> 6) : (vram->clut[1] >> 6);
	return (vram->clut[2 + ((base >> 6) & 1)] >> 6) + ((base >> 2) & 15);
}

/* Mode 5 / Mode 6 BG tile: 16 hi-res pixels across two adjacent 8x8 tiles
 * (even columns -> Sub, odd columns -> Main), sampled directly out of the
 * normal 2bpp/4bpp atlas with du/dx = +-2.0 texels per pixel. */
static void draw_tile_hires_bg(uint32 Tile, uint32 Offset, uint32 StartPixel, uint32 Width, uint32 StartLine,
			       uint32 LineCount, bool math)
{
	uint32 pos = Offset + StartPixel * 2;
	int y = (int)(pos >> 9);
	int x_base = (int)((pos & 511) >> 1);
	int line = (int)(StartLine >> 3);

	int cbp = tile_cbp(Tile);
	const Atlas &a = atlas[BG.TileShift - 4];
	u64 tex0 = a.tex0 | ((u64)cbp << 37);
	unsigned c = GFX.ClipColors ? 0 : 0x808080;
	unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
	u64 rgbaq = (u64)c | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);

	uint8 *cache_buf = (BG.TileShift == 5) ? IPPU.TileCache[TILE_4BIT] : IPPU.TileCache[TILE_2BIT];
	uint8 *cache_flg = (BG.TileShift == 5) ? IPPU.TileCached[TILE_4BIT] : IPPU.TileCached[TILE_2BIT];

	set_ztest(ZTST_GREATER);
	for (int half = 0; half < 2; half++)
	{
		int a0 = half ? ((int)StartPixel > 4 ? (int)StartPixel : 4) : (int)StartPixel;
		int b0 = half ? (int)(StartPixel + Width)
			      : ((int)(StartPixel + Width) < 4 ? (int)(StartPixel + Width) : 4);
		if (a0 >= b0)
			continue;

		int sp_local = a0 - (half ? 4 : 0);
		int w_local = b0 - a0;
		int x_out = x_base + (a0 - (int)StartPixel);
		uint32 t_sub = ((Tile & 0x3ff) + ((Tile & H_FLIP) ? (1 - half) : half)) & 0x3ff;
		uint32 sub_addr = (BG.TileAddress + (t_sub << BG.TileShift)) & 0xffff;
		uint32 n = sub_addr >> BG.TileShift;
		uint8 *pix = &cache_buf[n << 6];
		if (!cache_flg[n])
			cache_flg[n] = (BG.TileShift == 5) ? S9xConvertTile4(pix, sub_addr, t_sub)
							   : S9xConvertTile2(pix, sub_addr, t_sub);
		if (cache_flg[n] == BLANK_TILE)
			continue;
		if (!a.valid[n])
			tile_upload(a, n, pix);

		int tx, ty;
		tile_xy(a, n, tx, ty);
		int u0_p, du, v0_p, dv;
		if (Tile & H_FLIP)
		{
			u0_p = tx + (screen_sub ? 7 : 6) - sp_local * 2;
			du = -w_local * 2;
		}
		else
		{
			u0_p = tx + sp_local * 2 + (screen_sub ? 0 : 1);
			du = w_local * 2;
		}
		if (Tile & V_FLIP)
		{
			v0_p = ty + 7 - line;
			dv = -(int)LineCount;
		}
		else
		{
			v0_p = ty + line;
			dv = (int)LineCount;
		}

		ps2_gs_stats.tiles++;
		tile_emit_vu1(tex0, rgbaq, u0_p, v0_p, x_out, y, du, dv, w_local, GFX.Z2);
	}
}

/* The tile functions the core calls in place of its own. */
static void draw_tile(uint32 Tile, uint32 Offset, uint32 StartPixel, uint32 Width, uint32 StartLine, uint32 LineCount,
		      bool math)
{
	if (!in_obj && (PPU.BGMode == 5 || PPU.BGMode == 6))
	{
		draw_tile_hires_bg(Tile, Offset, StartPixel, Width, StartLine, LineCount, math);
		return;
	}

	/* Same lookup as TileImpl::CachedTile. */
	uint32 TileAddr = BG.TileAddress + ((Tile & 0x3ff) << BG.TileShift);
	if (Tile & 0x100)
		TileAddr += BG.NameSelect;
	TileAddr &= 0xffff;
	uint32 n = TileAddr >> BG.TileShift;
	uint8 *pix = &BG.Buffer[n << 6];
	if (!BG.Buffered[n])
		BG.Buffered[n] = BG.ConvertTile(pix, TileAddr, Tile & 0x3ff);
	if (BG.Buffered[n] == BLANK_TILE)
		return;

	const Atlas &a = atlas[BG.TileShift - 4];
	if (!a.valid[n])
		tile_upload(a, n, pix);

	/* Position: Offset + StartPixel * PixWidth is always inside the row
	 * [y*512 .. y*512 + 511] even when an unclipped X starts at -7. */
	uint32 pix_w = IPPU.DoubleWidthPixels ? 2u : 1u;
	uint32 pos = Offset + StartPixel * pix_w;
	int y = (int)(pos >> 9);
	int x_snes = IPPU.DoubleWidthPixels ? (int)((pos & 511) >> 1) : (int)(pos & 511);
	int x0 = x_snes * band_xscale;
	int x1 = (x_snes + (int)Width) * band_xscale;
	int line = (int)(StartLine >> 3);

	/* Texel range, 12.4 fixed with the usual half-texel bias; flips run
	 * the coordinates backwards. */
	int tx, ty;
	tile_xy(a, n, tx, ty);
	int u0_p, du, v0_p, dv;
	if (Tile & H_FLIP)
	{
		u0_p = tx + 7 - (int)StartPixel;
		du = -(int)Width;
	}
	else
	{
		u0_p = tx + (int)StartPixel;
		du = (int)Width;
	}
	if (Tile & V_FLIP)
	{
		v0_p = ty + 7 - line;
		dv = -(int)LineCount;
	}
	else
	{
		v0_p = ty + line;
		dv = (int)LineCount;
	}

	ps2_gs_stats.tiles++;
	if (in_obj)
	{
		if (obj_count < OBJ_MAX)
		{
			unsigned base = ((Tile >> BG.PaletteShift) & BG.PaletteMask) + BG.StartPalette;
			uint8 flags = (uint8)(((base >> 4) & 15) | (GFX.ClipColors ? 0x10 : 0) | ((screen_sub || math) ? 0x20 : 0));
			TileRec &t = obj_recs[obj_count++];
			t.u0 = (int16)u0_p;
			t.v0 = (int16)v0_p;
			t.x0 = (int16)x0;
			t.y0 = (int16)y;
			t.du = (int16)du;
			t.dv = (int16)dv;
			t.dx = (int16)(x1 - x0);
			t.z = (uint8)GFX.Z2;
			t.flags = flags;
		}
		return;
	}
	int cbp = tile_cbp(Tile);
	u64 tex0 = a.tex0 | ((u64)cbp << 37);
	unsigned c = GFX.ClipColors ? 0 : 0x808080;
	unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
	u64 rgbaq = (u64)c | ((u64)alpha << 24) | ((u64)0x3f800000 << 32);
	set_ztest(ZTST_GREATER);
	tile_emit_vu1(tex0, rgbaq, u0_p, v0_p, x0, y, du, dv, x1 - x0, GFX.Z2);
}

/* Mosaic pixel block (DrawMosaicPixel16): parameter order is
 * (Tile, Offset, StartLine, StartPixel, Width, LineCount). */
static void draw_mosaic_pixel(uint32 Tile, uint32 Offset, uint32 StartLine, uint32 StartPixel, uint32 Width,
			      uint32 LineCount, bool math)
{
	uint32 TileAddr = BG.TileAddress + ((Tile & 0x3ff) << BG.TileShift);
	if (Tile & 0x100)
		TileAddr += BG.NameSelect;
	TileAddr &= 0xffff;
	uint32 n = TileAddr >> BG.TileShift;
	uint8 *pix;
	if (Tile & H_FLIP)
	{
		pix = &BG.BufferFlip[n << 6];
		if (!BG.BufferedFlip[n])
			BG.BufferedFlip[n] = BG.ConvertTileFlip(pix, TileAddr, Tile & 0x3ff);
		if (BG.BufferedFlip[n] == BLANK_TILE)
			return;
	}
	else
	{
		pix = &BG.Buffer[n << 6];
		if (!BG.Buffered[n])
			BG.Buffered[n] = BG.ConvertTile(pix, TileAddr, Tile & 0x3ff);
		if (BG.Buffered[n] == BLANK_TILE)
			return;
	}

	uint32 sx = (Tile & H_FLIP) ? (7 - StartPixel) : StartPixel;
	uint8 c_idx = pix[((Tile & V_FLIP) ? (56 - StartLine) : StartLine) + sx];
	if (!c_idx)
		return;

	uint16 c15;
	if (GFX.ClipColors)
		c15 = 0;
	else if (BG.DirectColourMode)
		c15 = DirectColourMaps[(Tile >> 10) & 7][c_idx];
	else
	{
		unsigned base = ((Tile >> BG.PaletteShift) & BG.PaletteMask) + BG.StartPalette;
		c15 = IPPU.ScreenColors[base + c_idx];
	}

	int y = (int)(Offset >> 9);
	int x_snes = IPPU.DoubleWidthPixels ? (int)((Offset & 511) >> 1) : (int)(Offset & 511);
	int x0 = x_snes * band_xscale;
	int x1 = (x_snes + (int)Width) * band_xscale;
	unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
	ps2_gs_stats.tiles++;
	set_ztest(ZTST_GREATER);
	mosaic_rect_emit(x0, y, x1, y + (int)LineCount, GFX.Z2, rgb8(c15), alpha);
}

static void gs_tile_nomath(uint32 Tile, uint32 Offset, uint32 StartLine, uint32 LineCount)
{
	draw_tile(Tile, Offset, 0, 8, StartLine, LineCount, false);
}
static void gs_tile_math(uint32 Tile, uint32 Offset, uint32 StartLine, uint32 LineCount)
{
	draw_tile(Tile, Offset, 0, 8, StartLine, LineCount, true);
}
static void gs_clipped_nomath(uint32 Tile, uint32 Offset, uint32 StartPixel, uint32 Width, uint32 StartLine,
			      uint32 LineCount)
{
	draw_tile(Tile, Offset, StartPixel, Width, StartLine, LineCount, false);
}
static void gs_clipped_math(uint32 Tile, uint32 Offset, uint32 StartPixel, uint32 Width, uint32 StartLine,
			    uint32 LineCount)
{
	draw_tile(Tile, Offset, StartPixel, Width, StartLine, LineCount, true);
}
static void gs_mosaic_nomath(uint32 Tile, uint32 Offset, uint32 StartLine, uint32 StartPixel, uint32 Width,
			     uint32 LineCount)
{
	draw_mosaic_pixel(Tile, Offset, StartLine, StartPixel, Width, LineCount, false);
}
static void gs_mosaic_math(uint32 Tile, uint32 Offset, uint32 StartLine, uint32 StartPixel, uint32 Width,
			   uint32 LineCount)
{
	draw_mosaic_pixel(Tile, Offset, StartLine, StartPixel, Width, LineCount, true);
}

/* Mode 7, BG1. One strip per scanline and per piece of it: inside the
 * map, and (repeat mode 3) outside it, where character 0 repeats. */
#define M7_LIMIT (1024 << 8) /* map size in the 8.8 fixed point the PPU uses */

static inline u64 st(float s, float t)
{
	union { float f; u32 u; } a, b;
	a.f = s;
	b.f = t;
	return (u64)a.u | ((u64)b.u << 32);
}

/* The part [i0, i1) of [0, n) where c0 + d * i lies in [0, M7_LIMIT).
 * Uses 32-bit hardware division (|M7_LIMIT - c0 + d| < 9e7 << INT32_MAX),
 * avoiding ~120-cycle software __divdi3 calls on R5900. */
static void m7_inside(int c0, int d, int n, int &i0, int &i1)
{
	if (d == 0)
	{
		if (c0 < 0 || c0 >= M7_LIMIT)
			i1 = i0; /* empty */
		return;
	}
	int lo, hi;
	if (d > 0)
	{
		lo = c0 >= 0 ? 0 : (-c0 + d - 1) / d;
		hi = c0 >= M7_LIMIT ? 0 : (M7_LIMIT - c0 + d - 1) / d;
	}
	else
	{
		int nd = -d;
		lo = c0 < M7_LIMIT ? 0 : (c0 - M7_LIMIT) / nd + 1;
		hi = c0 < 0 ? 0 : c0 / nd + 1;
	}
	if (lo > i0)
		i0 = lo > n ? n : lo;
	if (hi < i1)
		i1 = hi < 0 ? 0 : hi;
	if (i1 < i0)
		i1 = i0;
}

static inline void m7_strip_st64(int x0, int x1, int y, unsigned z, u64 st0, u64 st1)
{
	/* Triangle strip: XYZ3 for vertices 0 & 1 (no kick, starts a fresh
	 * strip cleanly without re-emitting PRIM), XYZ2 for vertices 2 & 3. */
	if (!run_tag)
	{
		direct_ensure(1 + M7_QW * 16);
		run_tag = sp;
		run_nreg = M7_REGS;
		sp[1] = (u64)GIF_REG_ST | ((u64)GIF_REG_XYZ3 << 4) | ((u64)GIF_REG_ST << 8) | ((u64)GIF_REG_XYZ3 << 12) |
			((u64)GIF_REG_ST << 16) | ((u64)GIF_REG_XYZ2 << 20) | ((u64)GIF_REG_ST << 24) |
			((u64)GIF_REG_XYZ2 << 28);
		sp += 2;
		run_count = 0;
	}
	sq_pair(sp + 0, st0, xyz(x0, y, z));
	sq_pair(sp + 2, st1, xyz(x1, y, z));
	sq_pair(sp + 4, st0, xyz(x0, y + 1, z));
	sq_pair(sp + 6, st1, xyz(x1, y + 1, z));
	sp += M7_REGS;
	if (++run_count == 0x7FFF || sp > send_limit)
		run_close();
}

static inline void m7_strip(int x0, int x1, int y, unsigned z, float s0, float t0, float s1, float t1)
{
	m7_strip_st64(x0, x1, y, z, st(s0, t0), st(s1, t1));
}

#ifdef _MIPS_ARCH_R5900
/* Mode 7 scanline strip emitter via VU1 (32 B / 2 QWs per strip instead of
 * 64 B / 4 QWs): VU1 computes ST scaling, (x+2048)<<4, (y+2048)<<4, (y+2049)<<4
 * and XGKICKs an 8-reg PACKED triangle strip to GS Path 1 in parallel. */
static inline void m7_strip_vu1(int x0, int x1, int y, unsigned z, int sx0, int ty0, int sx1, int ty1, unsigned prog)
{
	if (__builtin_expect(!vu1_tag || vu1_prog != prog, 0))
		vu1_open_batch(prog, VU1_M7_MAX * 2u);
	u64 lo0 = (u64)(u32)x0 | ((u64)(u32)x1 << 32);
	u64 hi0 = (u64)(u32)y | ((u64)(u32)z << 32);
	u64 lo1 = (u64)(u32)sx0 | ((u64)(u32)ty0 << 32);
	u64 hi1 = (u64)(u32)sx1 | ((u64)(u32)ty1 << 32);
	sq_pair(sp + 0, lo0, hi0);
	sq_pair(sp + 2, lo1, hi1);
	sp += 4;
	if (__builtin_expect(++vu1_count == VU1_M7_MAX, 0))
		vu1_close();
}
#endif

struct M7OutStrip
{
	int16 x0, x1, y, pad;
	int sx0, ty0, sx1, ty1;
};
static M7OutStrip m7_out_strips[480];

static void s9x_gs_mode7_pass(uint32 Left, uint32 Right, unsigned z, bool8 math, int cbp)
{
	if (!band_active || Right <= Left)
		return;
	set_ztest(ZTST_GREATER);

	unsigned c = GFX.ClipColors ? 0 : 0x808080;
	unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
	const int repeat = PPU.Mode7Repeat;
	const int n = (int)(Right - Left);
	const int xs = band_xscale;
	int n_out = 0;

	/* Map texture; coordinates wrap (they are kept inside the map by hand
	 * in the other repeat modes). Q = 1. Set PRIM once for all strips. */
	stream_invalidate_state();
	u64 *p = ad(4);
	AD(p, GS_SET_TEX0(vram->m7 >> 6, 1024 / 64, GS_PSM_8, 10, 10, 1, 0, cbp, GS_PSM_16, 0, 0, 1),
	   GS_REG_TEX0);
	AD(p, GS_SET_CLAMP(0, 0, 0, 0, 0, 0), GS_REG_CLAMP);
	AD(p, (u64)c | ((u64)alpha << 24) | ((u64)0x3f800000 << 32), GS_REG_RGBAQ);
	AD(p, GS_SET_PRIM(4, 0, 1, 0, 0, 0, 0, 0, 0), GS_REG_PRIM); /* triangle strip, textured, ST */

	struct SLineMatrixData *l = &LineMatrixData[GFX.StartY];
	for (uint32 Line = GFX.StartY; Line <= GFX.EndY; Line++, l++)
	{
		/* The software renderer's arithmetic (tileimpl.h), up to the
		 * coordinates of the first pixel and the step per pixel. */
		int32 HOffset = ((int32)l->M7HOFS << 19) >> 19;
		int32 VOffset = ((int32)l->M7VOFS << 19) >> 19;
		int32 CentreX = ((int32)l->CentreX << 19) >> 19;
		int32 CentreY = ((int32)l->CentreY << 19) >> 19;

		int starty = PPU.Mode7VFlip ? 255 - (int)(Line + 1) : (int)(Line + 1);
		int yy = VOffset - CentreY;
		yy = (yy & 0x2000) ? (yy | ~0x3ff) : (yy & 0x3ff);

		int BB = ((l->MatrixB * starty) & ~63) + ((l->MatrixB * yy) & ~63) + (CentreX << 8);
		int DD = ((l->MatrixD * starty) & ~63) + ((l->MatrixD * yy) & ~63) + (CentreY << 8);

		int startx, aa, cc;
		if (PPU.Mode7HFlip)
		{
			startx = (int)Right - 1;
			aa = -l->MatrixA;
			cc = -l->MatrixC;
		}
		else
		{
			startx = (int)Left;
			aa = l->MatrixA;
			cc = l->MatrixC;
		}

		int xx = HOffset - CentreX;
		xx = (xx & 0x2000) ? (xx | ~0x3ff) : (xx & 0x3ff);
		int X0 = l->MatrixA * startx + ((l->MatrixA * xx) & ~63) + BB;
		int Y0 = l->MatrixC * startx + ((l->MatrixC * xx) & ~63) + DD;

#ifndef _MIPS_ARCH_R5900
		/* Pixel i of the span reads the texel at floor((X0 + aa * i) / 256).
		 * Half a 1/256 step is added so interpolation error cannot pull an
		 * exact value under its texel boundary. */
		const float scale = 1.0f / (float)M7_LIMIT;
		#define M7_S(i) (((float)(X0 + aa * (i)) + 0.5f - xbase) * scale)
		#define M7_T(i) (((float)(Y0 + cc * (i)) + 0.5f - ybase) * scale)
#endif

		if (!repeat)
		{
			/* Wrapping: bring the span near the origin (texture
			 * coordinates lose precision far from it). */
			int xmin = aa < 0 ? X0 + aa * n : X0, ymin = cc < 0 ? Y0 + cc * n : Y0;
#ifdef _MIPS_ARCH_R5900
			int xb = (xmin >> 18) << 18, yb = (ymin >> 18) << 18;
			m7_strip_vu1((int)Left * xs, (int)Right * xs, (int)Line, z,
				     ((X0 - xb) << 1) + 1, ((Y0 - yb) << 1) + 1,
				     ((X0 + aa * n - xb) << 1) + 1, ((Y0 + cc * n - yb) << 1) + 1, VU1_PC_M7_MAP);
#else
			float xbase = (float)((xmin >> 18) << 18), ybase = (float)((ymin >> 18) << 18);
			m7_strip((int)Left * xs, (int)Right * xs, (int)Line, z, M7_S(0), M7_T(0), M7_S(n), M7_T(n));
#endif
			continue;
		}

#ifndef _MIPS_ARCH_R5900
		const float xbase = 0, ybase = 0;
#endif
		int i0 = 0, i1 = n;
		m7_inside(X0, aa, n, i0, i1);
		m7_inside(Y0, cc, n, i0, i1);
		if (i1 > i0)
		{
#ifdef _MIPS_ARCH_R5900
			m7_strip_vu1(((int)Left + i0) * xs, ((int)Left + i1) * xs, (int)Line, z,
				     ((X0 + aa * i0) << 1) + 1, ((Y0 + cc * i0) << 1) + 1,
				     ((X0 + aa * i1) << 1) + 1, ((Y0 + cc * i1) << 1) + 1, VU1_PC_M7_MAP);
#else
			m7_strip(((int)Left + i0) * xs, ((int)Left + i1) * xs, (int)Line, z, M7_S(i0), M7_T(i0), M7_S(i1), M7_T(i1));
#endif
		}
		if (repeat == 3 && (i0 > 0 || i1 < n))
		{
			/* Defer disjoint outside-map character-0 strips so all
			 * 224 inside-map scanlines emit as one continuous REGLIST
			 * and all outside-map strips emit as one second REGLIST
			 * (eliminating up to 446 TEX0/CLAMP state switches/frame). */
			for (int part = 0; part < 2; part++)
			{
				int a = part ? i1 : 0, b = part ? n : i0;
				if (i1 == i0)
					a = 0, b = part ? 0 : n; /* nothing inside: one piece */
				if (b <= a)
					continue;
				int xa = X0 + aa * a, ya = Y0 + cc * a;
				int xmin = aa < 0 ? xa + aa * (b - a) : xa, ymin = cc < 0 ? ya + cc * (b - a) : ya;
				int xb = (xmin >> 11) << 11, yb = (ymin >> 11) << 11; /* whole characters */
				if (n_out < 480)
				{
					M7OutStrip &os = m7_out_strips[n_out++];
					os.x0 = (int16)(((int)Left + a) * xs);
					os.x1 = (int16)(((int)Left + b) * xs);
					os.y = (int16)Line;
					os.sx0 = ((xa - xb) << 1) + 1;
					os.ty0 = ((ya - yb) << 1) + 1;
					os.sx1 = ((xa + aa * (b - a) - xb) << 1) + 1;
					os.ty1 = ((ya + cc * (b - a) - yb) << 1) + 1;
				}
			}
		}
		#undef M7_S
		#undef M7_T
	}

	if (n_out > 0)
	{
		p = ad(2);
		AD(p, GS_SET_TEX0(vram->atlas8 >> 6, 512 / 64, GS_PSM_8, 9, 8, 1, 0, cbp, GS_PSM_16, 0, 0, 1),
		   GS_REG_TEX0);
		AD(p, GS_SET_CLAMP(3, 3, 7, 0, 7, 0), GS_REG_CLAMP);
		for (int i = 0; i < n_out; i++)
		{
			const M7OutStrip &os = m7_out_strips[i];
#ifdef _MIPS_ARCH_R5900
			m7_strip_vu1(os.x0, os.x1, os.y, z, os.sx0, os.ty0, os.sx1, os.ty1, VU1_PC_M7_CH0);
#else
			m7_strip(os.x0, os.x1, os.y, z,
				 (float)os.sx0 * (0.5f / (512.0f * 256.0f)),
				 (float)os.ty0 * (0.5f / (256.0f * 256.0f)),
				 (float)os.sx1 * (0.5f / (512.0f * 256.0f)),
				 (float)os.ty1 * (0.5f / (256.0f * 256.0f)));
#endif
		}
	}

	/* Back to what the tile sprites expect. */
	p = ad(1);
	AD(p, GS_SET_CLAMP(1, 1, 0, 0, 0, 0), GS_REG_CLAMP);
}

/* Mode 7 Mosaic (BG1 and EXTBG BG2): matches TileImpl::DrawTileMosaic. */
static void s9x_gs_mode7_mosaic(int bg, uint32 Left, uint32 Right, int D, bool8 math)
{
	if (!band_active || Right <= Left)
		return;

	int HMosaic = 1, VMosaic = 1, MosaicStart = 0;
	int32 MLeft = (int32)Left, MRight = (int32)Right;
	int StartY = (int)GFX.StartY;

	if (PPU.BGMosaic[0] && PPU.Mosaic > 1)
	{
		VMosaic = PPU.Mosaic;
		MosaicStart = (int)(((uint32)GFX.StartY - PPU.MosaicStart) % (uint32)VMosaic);
		StartY -= MosaicStart;
		if (StartY < 0)
		{
			MosaicStart += StartY;
			StartY = 0;
		}
	}
	if (PPU.BGMosaic[bg] && PPU.Mosaic > 1)
	{
		HMosaic = PPU.Mosaic;
		MLeft -= MLeft % HMosaic;
		MRight += HMosaic - 1;
		MRight -= MRight % HMosaic;
	}

	const uint16 *pal = GFX.ClipColors
				    ? BlackColourMap
				    : ((bg == 0 && (Memory.FillRAM[0x2130] & 1)) ? DirectColourMaps[0] : IPPU.ScreenColors);
	const uint8 mask = (bg == 1) ? 0x7f : 0xff;
	const unsigned alpha = (screen_sub || math) ? 0x80 : 0x40;
	const uint8 *VRAM1 = Memory.VRAM + 1;
	set_ztest(ZTST_GREATER);

	struct SLineMatrixData *l = &LineMatrixData[StartY];
	for (int Line = StartY; Line <= (int)GFX.EndY; Line += VMosaic, l += VMosaic)
	{
		int cur_vm = VMosaic;
		if (Line + cur_vm > (int)GFX.EndY + 1)
			cur_vm = (int)GFX.EndY - Line + 1;

		int32 HOffset = ((int32)l->M7HOFS << 19) >> 19;
		int32 VOffset = ((int32)l->M7VOFS << 19) >> 19;
		int32 CentreX = ((int32)l->CentreX << 19) >> 19;
		int32 CentreY = ((int32)l->CentreY << 19) >> 19;

		int starty = PPU.Mode7VFlip ? 255 - (Line + 1) : (Line + 1);
		int yy = VOffset - CentreY;
		yy = (yy & 0x2000) ? (yy | ~0x3ff) : (yy & 0x3ff);

		int BB = ((l->MatrixB * starty) & ~63) + ((l->MatrixB * yy) & ~63) + (CentreX << 8);
		int DD = ((l->MatrixD * starty) & ~63) + ((l->MatrixD * yy) & ~63) + (CentreY << 8);

		int startx, aa, cc;
		if (PPU.Mode7HFlip)
		{
			startx = MRight - 1;
			aa = -l->MatrixA;
			cc = -l->MatrixC;
		}
		else
		{
			startx = MLeft;
			aa = l->MatrixA;
			cc = l->MatrixC;
		}

		int xx = HOffset - CentreX;
		xx = (xx & 0x2000) ? (xx | ~0x3ff) : (xx & 0x3ff);
		int AA = l->MatrixA * startx + ((l->MatrixA * xx) & ~63);
		int CC = l->MatrixC * startx + ((l->MatrixC * xx) & ~63);

		uint8 ctr = 1;
		int y0 = Line + MosaicStart;
		int y1 = Line + cur_vm;
		for (int32 x = MLeft; x < MRight; x++, AA += aa, CC += cc)
		{
			if (--ctr)
				continue;
			ctr = (uint8)HMosaic;

			uint8 b;
			if (!PPU.Mode7Repeat)
			{
				int X = ((AA + BB) >> 8) & 0x3ff;
				int Y = ((CC + DD) >> 8) & 0x3ff;
				const uint8 *TileData = VRAM1 + (Memory.VRAM[((Y & ~7) << 5) + ((X >> 2) & ~1)] << 7);
				b = *(TileData + ((Y & 7) << 4) + ((X & 7) << 1));
			}
			else
			{
				int X = (AA + BB) >> 8;
				int Y = (CC + DD) >> 8;
				if (((X | Y) & ~0x3ff) == 0)
				{
					const uint8 *TileData = VRAM1 + (Memory.VRAM[((Y & ~7) << 5) + ((X >> 2) & ~1)] << 7);
					b = *(TileData + ((Y & 7) << 4) + ((X & 7) << 1));
				}
				else if (PPU.Mode7Repeat == 3)
					b = *(VRAM1 + ((Y & 7) << 4) + ((X & 7) << 1));
				else
					continue;
			}

			uint8 Pix = b & mask;
			if (Pix && y0 < y1)
			{
				int x0 = x < (int32)Left ? (int)Left : (int)x;
				int x1 = (x + HMosaic > (int32)Right) ? (int)Right : (int)(x + HMosaic);
				if (x0 < x1)
				{
					unsigned z = (bg == 1) ? (unsigned)(D + ((b & 0x80) ? 11 : 3)) : (unsigned)(D + 7);
					mosaic_rect_emit(x0 * band_xscale, y0, x1 * band_xscale, y1, z, rgb8(pal[Pix]), alpha);
				}
			}
		}
		MosaicStart = 0;
	}
}

void S9xGSMode7(uint32 Left, uint32 Right, int D, bool8 math)
{
	if (PPU.Mosaic > 1 && PPU.BGMosaic[0])
	{
		s9x_gs_mode7_mosaic(0, Left, Right, D, math);
		return;
	}
	int cbp = (Memory.FillRAM[0x2130] & 1) ? (vram->clut_dc[0] >> 6) : (vram->clut[1] >> 6);
	s9x_gs_mode7_pass(Left, Right, (unsigned)(D + 7), math, cbp);
}

static void s9x_gs_mode7_bg2(uint32 Left, uint32 Right, int D, bool8 math)
{
	if (PPU.Mosaic > 1 && (PPU.BGMosaic[0] || PPU.BGMosaic[1]))
	{
		s9x_gs_mode7_mosaic(1, Left, Right, D, math);
		return;
	}
	s9x_gs_mode7_pass(Left, Right, (unsigned)(D + 3), math, vram->clut_extbg[0] >> 6);
	s9x_gs_mode7_pass(Left, Right, (unsigned)(D + 11), math, vram->clut_extbg[1] >> 6);
}

static void gs_mode7_nomath(uint32 Left, uint32 Right, int D)
{
	S9xGSMode7(Left, Right, D, FALSE);
}
static void gs_mode7_math(uint32 Left, uint32 Right, int D)
{
	S9xGSMode7(Left, Right, D, TRUE);
}
static void gs_mode7_bg2_nomath(uint32 Left, uint32 Right, int D)
{
	s9x_gs_mode7_bg2(Left, Right, D, FALSE);
}
static void gs_mode7_bg2_math(uint32 Left, uint32 Right, int D)
{
	s9x_gs_mode7_bg2(Left, Right, D, TRUE);
}

/* Backdrop: depth 1, colour 0, wherever no layer drew. */
static void backdrop(uint32 Left, uint32 Right, bool math)
{
	if (screen_sub)
		return; /* sub screen's backdrop was already filled in S9xGSScreen */
	set_ztest(ZTST_GREATER);
	if (Settings.ForcedBackdrop || GFX.ClipColors)
	{
		unsigned c = Settings.ForcedBackdrop ? rgb8(Settings.ForcedBackdrop) : 0;
		flat_rect((int)Left * band_xscale, GFX.StartY, (int)Right * band_xscale, GFX.EndY + 1, 1, c,
			  math ? 0x80 : 0x40, 0);
	}
	else
		backdrop_rects_span((int)Left * band_xscale, (int)Right * band_xscale, GFX.StartY, GFX.EndY + 1, 1,
				    math ? 0x80 : 0x40, 0);
}
static void gs_backdrop_nomath(uint32, uint32 Left, uint32 Right)
{
	backdrop(Left, Right, false);
}
static void gs_backdrop_math(uint32, uint32 Left, uint32 Right)
{
	backdrop(Left, Right, true);
}

void S9xGSSelectRenderers(void)
{
	if (!band_active)
		return;
	GFX.DrawTileNomath = gs_tile_nomath;
	GFX.DrawTileMath = gs_tile_math;
	GFX.DrawClippedTileNomath = gs_clipped_nomath;
	GFX.DrawClippedTileMath = gs_clipped_math;
	GFX.DrawMosaicPixelNomath = gs_mosaic_nomath;
	GFX.DrawMosaicPixelMath = gs_mosaic_math;
	GFX.DrawBackdropNomath = gs_backdrop_nomath;
	GFX.DrawBackdropMath = gs_backdrop_math;
	GFX.DrawMode7BG1Nomath = gs_mode7_nomath;
	GFX.DrawMode7BG1Math = gs_mode7_math;
	GFX.DrawMode7BG2Nomath = gs_mode7_bg2_nomath;
	GFX.DrawMode7BG2Math = gs_mode7_bg2_math;
}

/* ---- bands ---------------------------------------------------------- */

/* Can the GS draw a band in the current PPU state? */
static const char *unsupported(void)
{
	if (PPU.BGMode == 7 && vram->m7 <= 0)
		return "mode 7 (no GS memory for the map)";
	if (IPPU.DoubleHeightPixels || IPPU.Interlace)
		return "interlace";
	bool hires = PPU.BGMode == 5 || PPU.BGMode == 6 || IPPU.PseudoHires;
	bool math = (Memory.FillRAM[0x2130] & 0x30) != 0x30 && (Memory.FillRAM[0x2131] & 0x3f);
	if (hires && math && (Memory.FillRAM[0x2130] & 2) && (Memory.FillRAM[0x2130] & 0xc0))
		return "hi-res sub math with colour clip";
	if (GFX.PPL != 512)
		return "pitch";
	return NULL;
}

/* Stretch previously rendered 256-wide GS scanlines 0..upto_y-1 in
 * vram->target across 0..511 when a frame switches to hi-res mid-frame. */
static __attribute__((noinline)) void stretch_target_to_512(int upto_y)
{
	if (upto_y <= 0)
		return;
	stream_invalidate_state();
	u64 *p = ad(13);
	AD(p, 0, GS_REG_TEXFLUSH);
	AD(p, GS_SET_FRAME(vram->sub >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET);
	AD(p, GS_SET_SCISSOR(0, 255, 0, upto_y - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEXA(0, 0, 0x80), GS_REG_TEXA);
	AD(p, GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1);
	AD(p, GS_SET_TEX0(vram->target >> 6, 512 / 64, GS_PSM_16, 9, 9, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0);
	AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
	AD(p, GS_SET_UV(8, 8), GS_REG_UV);
	AD(p, xyz(0, 0, 0), GS_REG_XYZ2);
	AD(p, GS_SET_UV(256 * 16 + 8, upto_y * 16 + 8), GS_REG_UV);
	AD(p, xyz(256, upto_y, 0), GS_REG_XYZ2);

	p = ad(9);
	AD(p, 0, GS_REG_TEXFLUSH);
	AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
	AD(p, GS_SET_SCISSOR(0, 511, 0, upto_y - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEX0(vram->sub >> 6, 512 / 64, GS_PSM_16, 9, 8, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0);
	AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
	AD(p, GS_SET_UV(8, 8), GS_REG_UV);
	AD(p, xyz(0, 0, 0), GS_REG_XYZ2);
	AD(p, GS_SET_UV(256 * 16 + 8, upto_y * 16 + 8), GS_REG_UV);
	AD(p, xyz(512, upto_y, 0), GS_REG_XYZ2);
	z_test = -1;
}

bool8 S9xGSBandBegin(void)
{
	PS2_STAGE("gs: band");
	if (!enabled || !vram || !frame_open)
		return FALSE;
	if (!frame_double_width && IPPU.DoubleWidthPixels)
	{
		if (frame_has_gs && GFX.StartY > 0)
			stretch_target_to_512((int)GFX.StartY);
		frame_double_width = true;
	}
	const char *why = unsupported();
	if (why)
	{
		ps2_gs_stats.sw_reason = why;
		return FALSE;
	}
	/* The band's remaining lines have the colour of now. */
	if (fixed_filled < (int)GFX.StartY)
		fixed_filled = GFX.StartY;
	fixed_fill(GFX.EndY + 1);
	if (backdrop_filled < (int)GFX.StartY)
		backdrop_filled = GFX.StartY;
	backdrop_fill(GFX.EndY + 1);
	if (win_filled < (int)GFX.StartY)
		win_filled = GFX.StartY;
	win_fill(GFX.EndY + 1);
	/* A colour window that forbids math on one side, and nothing else
	 * done with the windows: draw the band without it (the core then has
	 * nothing to clip) and apply it at the end, per line. */
	cw_band = false;
	if (ps2_gs_defer && !ps2_gs_compare && windows_colour_only() &&
	    ((Memory.FillRAM[0x2130] & 0x30) == 0x10 || (Memory.FillRAM[0x2130] & 0x30) == 0x20) &&
	    (Memory.FillRAM[0x2131] & 0x3f))
	{
		cw_band = true;
		cw_2130 = Memory.FillRAM[0x2130];
		Memory.FillRAM[0x2130] &= ~0x30;
		S9xComputeClipWindows();
	}
	band_active = true;
	band_hires = PPU.BGMode == 5 || PPU.BGMode == 6 || IPPU.PseudoHires;
	band_xscale = (!band_hires && IPPU.DoubleWidthPixels) ? 2 : 1;
	sub_drawn = false;
	in_obj = false;
	frame_has_gs = true;
	ps2_gs_stats.gs_bands++;
	clut_update();
	if (PPU.BGMode == 7)
		m7_update();
	return TRUE;
}

/* Sorted colour-window edges [0..256] for line y, plus ClipColors predicate. */
static void cw_edges(uint32 w, int edge[6])
{
	edge[0] = 0;
	edge[1] = (int)(w & 255);
	edge[2] = (int)((w >> 8) & 255) + 1;
	edge[3] = (int)((w >> 16) & 255);
	edge[4] = (int)(w >> 24) + 1;
	edge[5] = 256;
	for (int i = 1; i < 5; i++)
		for (int j = i + 1; j < 5; j++)
			if (edge[j] < edge[i])
			{
				int t = edge[i];
				edge[i] = edge[j];
				edge[j] = t;
			}
}

static inline bool cw_clip_colors_at(uint8 r2130, uint32 w, int x)
{
	switch (r2130 & 0xc0)
	{
	case 0x40: return !cw_inside(w, x);
	case 0x80: return cw_inside(w, x);
	case 0xc0: return true;
	default: return false;
	}
}

static void apply_brightness_cap(int fbp, int dst_x, int w, int y0, int y1)
{
	unsigned cap = brightness_cap[63] & 0x1f;
	if (cap >= 31)
		return;
	unsigned k = 31 - cap;
	unsigned bias_rgb = (k << 3) | (k << 11) | (k << 19);
	u64 *p = ad(4);
	AD(p, GS_SET_FRAME(fbp, 512 / 64, GS_PSM_16, 0x80000000), GS_REG_FRAME);
	AD(p, GS_SET_SCISSOR(dst_x, dst_x + w - 1, y0, y1 - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEST(0, 0, 0, 0, 1, 1, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, GS_SET_ALPHA(0, 2, 2, 1, 0x80), GS_REG_ALPHA);
	flat_rect(dst_x, y0, dst_x + w, y1, 0, bias_rgb, 0x80, 1);
	p = ad(1);
	AD(p, GS_SET_ALPHA(1, 0, 2, 2, 0x80), GS_REG_ALPHA);
	flat_rect(dst_x, y0, dst_x + w, y1, 0, bias_rgb, 0x80, 1);
}

/* Blend one horizontal span [x0, x1) (in 0..256 logical coordinates, scaled
 * by xs and placed at dst_x_off) of target buffer fbp. When tex_shift1 is
 * true, the sub-screen texture is sampled shifted right by +1 pixel
 * (u=0 at x=0, u=0..255 at x=1..256) for hi-res even columns. */
static void band_math_span(int fbp, int dst_x_off, int xs, int x0, int x1, int y0, int y1, bool span_half,
			   bool subtract, bool use_sub, bool use_tex, int tex_tbp, bool tex_shift1)
{
	if (x0 >= x1)
		return;
	u64 full = subtract ? GS_SET_ALPHA(1, 0, 2, 2, 0x80) : GS_SET_ALPHA(0, 2, 2, 1, 0x80);
	u64 halved = subtract ? GS_SET_ALPHA(1, 0, 2, 2, 0x40) : GS_SET_ALPHA(0, 1, 2, 1, 0x40);
	int dx0 = dst_x_off + x0 * xs, dx1 = dst_x_off + x1 * xs;

	u64 *p = ad(3);
	AD(p, GS_SET_FRAME(fbp, 512 / 64, GS_PSM_16, 0x80000000), GS_REG_FRAME); /* keep alpha */
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_SCISSOR(dx0, dx1 - 1, y0, y1 - 1), GS_REG_SCISSOR);
	z_test = -1;

	if (!use_tex)
	{
		p = ad(2);
		AD(p, GS_SET_TEST(0, 0, 0, 0, 1, 1, 1, ZTST_ALWAYS), GS_REG_TEST);
		AD(p, (span_half && !use_sub) ? halved : full, GS_REG_ALPHA);
		fixed_rects_span(dx0, dx1, y0, y1, 0x80, 1);
		return;
	}

	stream_invalidate_state();
	p = ad(3);
	AD(p, GS_SET_TEXA(0, 0, 0x80), GS_REG_TEXA);
	AD(p, GS_SET_TEX0(tex_tbp, 512 / 64, GS_PSM_16, 9, 8, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0);
	AD(p, 0, GS_REG_TEXFLUSH);
	for (int pass = 0; pass < (span_half ? 2 : 1); pass++)
	{
		p = ad(3);
		if (!span_half)
			AD(p, GS_SET_TEST(0, 0, 0, 0, 1, 1, 1, ZTST_ALWAYS), GS_REG_TEST);
		else if (pass == 0) /* sub-screen pixels: alpha >= 0x80 */
			AD(p, GS_SET_TEST(1, 5, 0x80, 0, 1, 1, 1, ZTST_ALWAYS), GS_REG_TEST);
		else /* fixed colour: alpha < 0x80 */
			AD(p, GS_SET_TEST(1, 2, 0x80, 0, 1, 1, 1, ZTST_ALWAYS), GS_REG_TEST);
		AD(p, (span_half && pass == 0) ? halved : full, GS_REG_ALPHA);
		AD(p, GS_SET_PRIM(6, 0, 1, 0, 1, 0, 1, 0, 0), GS_REG_PRIM);

		if (!tex_shift1)
		{
			p = ad(4);
			AD(p, GS_SET_UV(x0 * xs * 16 + 8, y0 * 16 + 8), GS_REG_UV);
			AD(p, xyz(dx0, y0, 0), GS_REG_XYZ2);
			AD(p, GS_SET_UV(x1 * xs * 16 + 8, y1 * 16 + 8), GS_REG_UV);
			AD(p, xyz(dx1, y1, 0), GS_REG_XYZ2);
		}
		else
		{
			if (x0 == 0)
			{
				p = ad(4);
				AD(p, GS_SET_UV(8, y0 * 16 + 8), GS_REG_UV);
				AD(p, xyz(dst_x_off, y0, 0), GS_REG_XYZ2);
				AD(p, GS_SET_UV(16 + 8, y1 * 16 + 8), GS_REG_UV);
				AD(p, xyz(dst_x_off + 1, y1, 0), GS_REG_XYZ2);
			}
			int sx0 = x0 < 1 ? 1 : x0;
			if (sx0 < x1)
			{
				p = ad(4);
				AD(p, GS_SET_UV((sx0 - 1) * 16 + 8, y0 * 16 + 8), GS_REG_UV);
				AD(p, xyz(dst_x_off + sx0, y0, 0), GS_REG_XYZ2);
				AD(p, GS_SET_UV((x1 - 1) * 16 + 8, y1 * 16 + 8), GS_REG_UV);
				AD(p, xyz(dst_x_off + x1, y1, 0), GS_REG_XYZ2);
			}
		}
	}
}

/* Colour math for a standard (non-hires or Normal2x1) band. */
static __attribute__((noinline)) void band_math(void)
{
	uint8 r2130 = Memory.FillRAM[0x2130], r2131 = Memory.FillRAM[0x2131];
	if ((r2130 & 0x30) == 0x30 || !(r2131 & 0x3f))
		return;
	bool subtract = (r2131 & 0x80) != 0, half = (r2131 & 0x40) != 0, use_sub = (r2130 & 2) != 0;
	int y0 = GFX.StartY, y1 = GFX.EndY + 1;
	int fbp = vram->target >> 11;
	int xs = band_xscale;

	if (!half || !(r2130 & 0xc0))
	{
		band_math_span(fbp, 0, xs, 0, 256, y0, y1, half, subtract, use_sub, sub_drawn, vram->sub >> 6, false);
	}
	else if ((r2130 & 0xc0) == 0xc0)
	{
		/* ClipColors everywhere: halving is suppressed across the band. */
		band_math_span(fbp, 0, xs, 0, 256, y0, y1, false, subtract, use_sub, sub_drawn, vram->sub >> 6, false);
	}
	else
	{
		/* Split [0, 256) by the colour window: ClipColors spans use full
		 * math, unclipped spans use halved math. */
		int edge[6];
		cw_edges(win_line[y0], edge);
		for (int i = 0; i < 5;)
		{
			if (edge[i] >= edge[i + 1])
			{
				i++;
				continue;
			}
			bool clip_col = cw_clip_colors_at(r2130, win_line[y0], edge[i]);
			int j = i + 1;
			while (j < 5 && (edge[j] >= edge[j + 1] || cw_clip_colors_at(r2130, win_line[y0], edge[j]) == clip_col))
				j++;
			band_math_span(fbp, 0, xs, edge[i], edge[j], y0, y1, clip_col ? false : true, subtract, use_sub,
				       sub_drawn, vram->sub >> 6, false);
			i = j;
		}
	}

	if (!subtract && (!half || use_sub) && IPPU.MaxBrightness != 0xf)
		apply_brightness_cap(fbp, 0, 256 * xs, y0, y1);
}

static void hires_mask_ensure(void)
{
	if (hires_mask_valid)
		return;
	uint16 m[64];
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 8; x++)
			m[y * 8 + x] = (x & 1) ? 0x8000 : 0x0000;
	memcpy(image(vram->hires_mask >> 6, 1, GS_PSM_16, 0, 0, 8, 8, 128), m, 128);
	u64 *p = ad(1);
	AD(p, 0, GS_REG_TEXFLUSH);
	stream_tex0 = ~0ull;
	hires_mask_valid = true;
}

static void gs_copy_rect(int dst_fbp, u32 fbm, int dx0, int dx1, int src_tbp, int sx0, int sx1, int y0, int y1,
			 int date, int datm, int texa_ta0 = 0x00)
{
	stream_invalidate_state();
	u64 *p = ad(12);
	AD(p, GS_SET_FRAME(dst_fbp, 512 / 64, GS_PSM_16, fbm), GS_REG_FRAME);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_SCISSOR(dx0, dx1 - 1, y0, y1 - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEXA(texa_ta0, 0, 0x80), GS_REG_TEXA);
	AD(p, GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1);
	AD(p, GS_SET_TEX0(src_tbp, 512 / 64, GS_PSM_16, 9, 9, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0);
	AD(p, GS_SET_TEST(0, 0, 0, 0, date, datm, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
	AD(p, GS_SET_UV(sx0 * 16 + 8, y0 * 16 + 8), GS_REG_UV);
	AD(p, xyz(dx0, y0, 0), GS_REG_XYZ2);
	AD(p, GS_SET_UV(sx1 * 16 + 8, y1 * 16 + 8), GS_REG_UV);
	AD(p, xyz(dx1, y1, 0), GS_REG_XYZ2);
	z_test = -1;
}

/* Interleave 256-wide Even (sub[0..256]) and 256-wide Odd (sub[256..512])
 * into 512-wide vram->target, optionally running hi-res colour math first. */
static __attribute__((noinline)) void hires_compose(void)
{
	int y0 = GFX.StartY, y1 = GFX.EndY + 1;
	uint8 r2130 = Memory.FillRAM[0x2130], r2131 = Memory.FillRAM[0x2131];
	bool do_math = (r2130 & 0x30) != 0x30 && (r2131 & 0x3f);
	bool subtract = (r2131 & 0x80) != 0, half = (r2131 & 0x40) != 0, use_sub = (r2130 & 2) != 0;

	hires_mask_ensure();
	u64 *p = ad(2);
	AD(p, GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET);
	AD(p, 0, GS_REG_TEXFLUSH);

	if (!do_math && !(r2130 & 0xc0))
	{
		/* Fast 3-sprite interleave straight from vram->sub to vram->target. */
		gs_copy_rect(vram->target >> 11, 0, 0, 512, vram->sub >> 6, 0, 256, y0, y1, 0, 0);
	}
	else if (!do_math)
	{
		/* ClipColors without colour math: zero shifted ClipColors spans in
		 * Even (target[0..256]), copy back to sub[0..256], then interleave. */
		gs_copy_rect(vram->target >> 11, 0, 0, 256, vram->sub >> 6, 0, 256, y0, y1, 0, 0);
		int edge[6];
		cw_edges(win_line[y0], edge);
		p = ad(3);
		AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
		AD(p, GS_SET_SCISSOR(0, 255, y0, y1 - 1), GS_REG_SCISSOR);
		AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
		for (int i = 0; i < 5; i++)
		{
			if (edge[i] < edge[i + 1] && cw_clip_colors_at(r2130, win_line[y0], edge[i]))
			{
				int sx0 = (edge[i] == 0) ? 0 : (edge[i] + 1);
				int sx1 = (edge[i + 1] + 1 > 256) ? 256 : (edge[i + 1] + 1);
				if (sx0 < sx1)
					flat_rect(sx0, y0, sx1, y1, 0, 0, 0, 0);
			}
		}
		p = ad(1);
		AD(p, 0, GS_REG_TEXFLUSH);
		gs_copy_rect(vram->sub >> 11, 0, 0, 256, vram->target >> 6, 0, 256, y0, y1, 0, 0);
		p = ad(1);
		AD(p, 0, GS_REG_TEXFLUSH);
		gs_copy_rect(vram->target >> 11, 0, 0, 512, vram->sub >> 6, 0, 256, y0, y1, 0, 0);
	}
	else
	{
		/* Full hi-res colour math in 256-wide space (Even in target[0..256],
		 * Odd in target[256..512]) before interleaving to 512px. */
		gs_copy_rect(vram->target >> 11, 0, 0, 256, vram->sub >> 6, 0, 256, y0, y1, 0, 0);
		if (r2130 & 0xc0)
		{
			int edge[6];
			cw_edges(win_line[y0], edge);
			p = ad(3);
			AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
			AD(p, GS_SET_SCISSOR(0, 255, y0, y1 - 1), GS_REG_SCISSOR);
			AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
			for (int i = 0; i < 5; i++)
			{
				if (edge[i] < edge[i + 1] && cw_clip_colors_at(r2130, win_line[y0], edge[i]))
				{
					int sx0 = (edge[i] == 0) ? 0 : (edge[i] + 1);
					int sx1 = (edge[i + 1] + 1 > 256) ? 256 : (edge[i + 1] + 1);
					if (sx0 < sx1)
						flat_rect(sx0, y0, sx1, y1, 0, 0, 0, 0);
				}
			}
		}
		/* Even[k].alpha = Main[max(0, k-1)].math */
		gs_copy_rect(vram->target >> 11, 0x00FFFFFF, 0, 1, vram->sub >> 6, 256, 257, y0, y1, 0, 0);
		gs_copy_rect(vram->target >> 11, 0x00FFFFFF, 1, 256, vram->sub >> 6, 256, 511, y0, y1, 0, 0);
		/* Odd = Main */
		gs_copy_rect(vram->target >> 11, 0, 256, 512, vram->sub >> 6, 256, 512, y0, y1, 0, 0);

		/* Replace Sub's backdrop pixels (alpha == 0) in sub[0..256] with
		 * FixedColour while preserving Sub.sd in alpha. */
		p = ad(4);
		AD(p, GS_SET_FRAME(vram->sub >> 11, 512 / 64, GS_PSM_16, use_sub ? 0x80000000 : 0), GS_REG_FRAME);
		AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
		AD(p, GS_SET_SCISSOR(0, 255, y0, y1 - 1), GS_REG_SCISSOR);
		AD(p, GS_SET_TEST(0, 0, 0, 0, use_sub ? 1 : 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
		fixed_rects_span(0, 256, y0, y1, 0, 0);
		p = ad(1);
		AD(p, 0, GS_REG_TEXFLUSH);

		/* Blend Odd (target[256..512]) against Sub_fixed (sub[0..256]). */
		if (!half || !(r2130 & 0xc0))
			band_math_span(vram->target >> 11, 256, 1, 0, 256, y0, y1, half, subtract, use_sub, use_sub,
				       vram->sub >> 6, false);
		else if ((r2130 & 0xc0) == 0xc0)
			band_math_span(vram->target >> 11, 256, 1, 0, 256, y0, y1, false, subtract, use_sub, use_sub,
				       vram->sub >> 6, false);
		else
		{
			int edge[6];
			cw_edges(win_line[y0], edge);
			for (int i = 0; i < 5; i++)
				if (edge[i] < edge[i + 1])
				{
					bool cc = cw_clip_colors_at(r2130, win_line[y0], edge[i]);
					band_math_span(vram->target >> 11, 256, 1, edge[i], edge[i + 1], y0, y1,
						       cc ? false : true, subtract, use_sub, use_sub, vram->sub >> 6, false);
				}
		}
		if (!subtract && (!half || use_sub) && IPPU.MaxBrightness != 0xf)
			apply_brightness_cap(vram->target >> 11, 256, 256, y0, y1);

		/* Blend Even (target[0..256]). */
		if (!use_sub)
		{
			if (!half || !(r2130 & 0xc0))
				band_math_span(vram->target >> 11, 0, 1, 0, 256, y0, y1, half, subtract, false, false, 0,
					       false);
			else if ((r2130 & 0xc0) == 0xc0)
				band_math_span(vram->target >> 11, 0, 1, 0, 256, y0, y1, false, subtract, false, false, 0,
					       false);
			else
			{
				int edge[6];
				cw_edges(win_line[y0], edge);
				for (int i = 0; i < 5; i++)
					if (edge[i] < edge[i + 1])
					{
						bool cc = cw_clip_colors_at(r2130, win_line[y0], edge[i]);
						int sx0 = (edge[i] == 0) ? 0 : (edge[i] + 1);
						int sx1 = (edge[i + 1] + 1 > 256) ? 256 : (edge[i + 1] + 1);
						band_math_span(vram->target >> 11, 0, 1, sx0, sx1, y0, y1,
							       cc ? false : true, subtract, false, false, 0, false);
					}
			}
		}
		else
		{
			/* Build MSub in sub[0..256]: Main[m] where Sub[m].sd == 1,
			 * FixedColour where Sub[m].sd == 0. */
			gs_copy_rect(vram->sub >> 11, 0x80000000, 0, 256, vram->sub >> 6, 256, 512, y0, y1, 1, 1);
			p = ad(1);
			AD(p, 0, GS_REG_TEXFLUSH);
			band_math_span(vram->target >> 11, 0, 1, 0, 256, y0, y1, half, subtract, true, true,
				       vram->sub >> 6, true);
			if (!subtract && IPPU.MaxBrightness != 0xf)
				apply_brightness_cap(vram->target >> 11, 0, 256, y0, y1);
		}

		/* Copy finished Even + Odd back to sub[0..512], then stretch Even
		 * across target[0..512] for the final odd-column interleave below. */
		p = ad(1);
		AD(p, 0, GS_REG_TEXFLUSH);
		gs_copy_rect(vram->sub >> 11, 0, 0, 512, vram->target >> 6, 0, 512, y0, y1, 0, 0);
		p = ad(1);
		AD(p, 0, GS_REG_TEXFLUSH);
		gs_copy_rect(vram->target >> 11, 0, 0, 512, vram->sub >> 6, 0, 256, y0, y1, 0, 0);
	}

	/* Odd-column alpha mask on target[0..512], then overwrite odd columns
	 * with sub[256..512] using DATE=1, DATM=1. */
	stream_invalidate_state();
	p = ad(12);
	AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0x00FFFFFF), GS_REG_FRAME);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_SCISSOR(0, 511, y0, y1 - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEXA(0x00, 0, 0x80), GS_REG_TEXA);
	AD(p, GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1);
	AD(p, GS_SET_CLAMP(0, 0, 0, 0, 0, 0), GS_REG_CLAMP);
	AD(p, GS_SET_TEX0(vram->hires_mask >> 6, 1, GS_PSM_16, 3, 3, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0);
	AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
	AD(p, GS_SET_UV(8, 8), GS_REG_UV);
	AD(p, xyz(0, y0, 0), GS_REG_XYZ2);
	AD(p, GS_SET_UV(512 * 16 + 8, (y1 - y0) * 16 + 8), GS_REG_UV);
	AD(p, xyz(512, y1, 0), GS_REG_XYZ2);

	p = ad(1);
	AD(p, GS_SET_CLAMP(1, 1, 0, 0, 0, 0), GS_REG_CLAMP);
	gs_copy_rect(vram->target >> 11, 0, 0, 512, vram->sub >> 6, 256, 512, y0, y1, 1, 1);
	p = ad(1);
	AD(p, GS_SET_TEXA(0, 0, 0x80), GS_REG_TEXA);
}

void S9xGSBandEnd(void)
{
	if (cw_band)
	{
		Memory.FillRAM[0x2130] = cw_2130;
		PPU.RecomputeClipWindows = TRUE;
	}
	if (!band_active)
	{
		cw_band = false;
		return;
	}
	run_close();
	if (cw_band)
		cw_mask();
	cw_band = false;
	if (band_hires)
		hires_compose();
	else
		band_math();
	band_active = false;
	band_hires = false;
	band_xscale = 1;
}

/* Forced-blanking band: clear directly in GS VRAM instead of filling
 * GFX.Screen on the CPU and uploading a software band at frame end. */
bool8 S9xGSBandBlank(void)
{
	if (!enabled || !frame_open || ps2_gs_compare || GFX.DoInterlace)
		return FALSE;
	int y0 = (int)GFX.StartY, y1 = (int)GFX.EndY + 1;
	stream_invalidate_state();
	u64 *p = ad(10);
	AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET);
	AD(p, GS_SET_SCISSOR(0, 511, y0, y1 - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEST(0, 0, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, GS_SET_PRIM(6, 0, 0, 0, 0, 0, 0, 0, 0), GS_REG_PRIM);
	AD(p, GS_SET_RGBAQ(0, 0, 0, 0, 0), GS_REG_RGBAQ);
	AD(p, xyz(0, y0, 0), GS_REG_XYZ2);
	AD(p, xyz(512, y1, 0), GS_REG_XYZ2);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 0), GS_REG_ZBUF);
	frame_has_gs = true;
	ps2_gs_stats.gs_bands++;
	return TRUE;
}

/* The band was rendered by the software renderer into GFX.Screen. */
void S9xGSBandSoftware(void)
{
	if (!enabled || !frame_open)
		return;
	ps2_gs_stats.sw_bands++;
	if (sw_band_count < sizeof(sw_bands) / sizeof(sw_bands[0]))
	{
		sw_bands[sw_band_count].y0 = (uint16)GFX.StartY;
		sw_bands[sw_band_count].y1 = (uint16)GFX.EndY;
		sw_band_count++;
	}
}

/* Compare mode: the band is drawn by the software renderer first, with
 * the GS renderers out of the way. */
bool8 S9xGSCompareMode(void)
{
	return enabled && ps2_gs_compare;
}

bool8 S9xGSActive(void)
{
	return enabled;
}

void S9xGSBandPause(bool8 pause)
{
	band_active = !pause;
}

/* ---- frames --------------------------------------------------------- */

/* Core overlay text (FPS counter, core messages) is drawn into the
 * bottom strip of GFX.Screen; clear and composite only when active.
 * Profiler text is drawn directly as GS sprites (ps2_gs_overlay_text)
 * from a 4bpp font texture cached in the unused bottom of atlas4. */
#define OVERLAY_BOTTOM 56
#define FONT_ATLAS_Y 384
#define FONT_ROWS (14 * 9) /* 126 */
static bool frame_overlay = false;
static bool font_valid = false;
static bool gs_overlay_ready = false;

static void font_upload(void)
{
	/* 16-entry CLUT in an unused block of vram->clut[1] (blocks 0..3 hold
	 * the 16x16 8bpp palette; block 8 is free). */
	uint16 pal[16] = { 0 };
	pal[1] = 0x8000;                                      /* black outline */
	pal[2] = (uint16)(BUILD_PIXEL(31, 31, 0) | 0x8000);   /* yellow glyph */
	memcpy(image((vram->clut[1] >> 6) + 8, 1, GS_PSM_16, 0, 0, 8, 2, 32), pal, 32);

	/* 128 x 126 4bpp font sheet at (0, FONT_ATLAS_Y) in atlas4 (512 x 512;
	 * SNES 4bpp tiles only reach y = 271). */
	uint8 *dst = (uint8 *)image(vram->atlas4 >> 6, 512 / 64, GS_PSM_4, 0, FONT_ATLAS_Y, 128, FONT_ROWS,
				    128 * FONT_ROWS / 2);
	for (int y = 0; y < FONT_ROWS; y++)
	{
		const char *row = ps2_menu_font_row(y);
		uint8 *o = dst + y * 64;
		for (int x = 0; x < 128; x += 2)
		{
			uint8 a = row[x] == '#' ? 2 : (row[x] == '.' ? 1 : 0);
			uint8 b = row[x + 1] == '#' ? 2 : (row[x + 1] == '.' ? 1 : 0);
			o[x >> 1] = (uint8)(a | (b << 4));
		}
	}
	u64 *p = ad(1);
	AD(p, 0, GS_REG_TEXFLUSH);
	font_valid = true;
}

static bool frame_is_gs = false;

bool ps2_gs_frame_active(void)
{
	return frame_is_gs;
}

void ps2_gs_overlay_text(int x, int y, const char *s, int width, int height)
{
	if (!frame_is_gs || !vram || !s)
		return;
	if (!font_valid)
		font_upload();
	if (!gs_overlay_ready)
	{
		stream_invalidate_state();
		u64 *p = ad(10);
		AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
		AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
		AD(p, GS_SET_XYOFFSET(2048 << 4, 2048 << 4), GS_REG_XYOFFSET);
		AD(p, GS_SET_SCISSOR(0, width - 1, 0, height - 1), GS_REG_SCISSOR);
		AD(p, GS_SET_TEXA(0, 0, 0x80), GS_REG_TEXA);
		AD(p, GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1);
		AD(p, GS_SET_TEST(1, 6, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
		AD(p, GS_SET_TEX0(vram->atlas4 >> 6, 512 / 64, GS_PSM_4, 9, 9, 1, 0, (vram->clut[1] >> 6) + 8,
				  GS_PSM_16, 0, 0, 1),
		   GS_REG_TEX0);
		AD(p, (u64)0x808080 | ((u64)0x80 << 24) | ((u64)0x3f800000 << 32), GS_REG_RGBAQ);
		AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
		z_test = -1;
		gs_overlay_ready = true;
	}

	for (int i = 0; s[i]; i++)
	{
		int x0 = x + i * 8;
		if (x0 + 8 > width || y + 9 > height)
			break;
		unsigned char ch = (unsigned char)s[i];
		if (ch == ' ')
			continue;
		if (ch < 32 || ch > 32 + 14 * 16 - 1)
			ch = '?';
		int gi = ch - 32;
		int u0 = ((gi & 15) * 8) * 16 + 8;
		int v0 = (FONT_ATLAS_Y + (gi >> 4) * 9) * 16 + 8;
		if (!run_tag)
		{
			direct_ensure(1 + TILE_QW * 32);
			run_tag = sp;
			run_nreg = TILE_REGS;
			sp[1] = (u64)GIF_REG_UV | ((u64)GIF_REG_XYZ2 << 4) | ((u64)GIF_REG_UV << 8) |
				((u64)GIF_REG_XYZ2 << 12);
			sp += 2;
			run_count = 0;
		}
		sp[0] = GS_SET_UV(u0, v0);
		sp[1] = xyz(x0, y, 0);
		sp[2] = GS_SET_UV(u0 + 8 * 16, v0 + 9 * 16);
		sp[3] = xyz(x0 + 8, y + 9, 0);
		sp += TILE_REGS;
		if (++run_count == 0x7FFF || sp > send_limit)
			run_close();
	}
}

static void overlay_clear(int y0, int y1)
{
	for (int y = y0; y < y1; y++)
		memset(GFX.Screen + y * GFX.RealPPL, 0, 512 * sizeof(uint16));
}

static void upload_rows(int dbp, int y0, int y1, int width);

/* Four pixels at a time when the row is 8-byte aligned (the R5900 traps
 * on a misaligned load, and GFX.Screen comes from a std::vector). */
static inline bool row_blank(int y, int width)
{
	const uint16 *px = GFX.Screen + y * GFX.RealPPL;
	if (((unsigned)(uintptr_t)px & 7) == 0 && (width & 3) == 0)
	{
		const u64 *row = (const u64 *)px;
		for (int i = 0; i < (width >> 2); i++)
			if (row[i])
				return false;
		return true;
	}
	for (int x = 0; x < width; x++)
		if (px[x])
			return false;
	return true;
}

static void overlay_strip(int y0, int y1, int width)
{
	/* only the rows that have something on them */
	while (y0 < y1 && row_blank(y0, width))
		y0++;
	while (y1 > y0 && row_blank(y1 - 1, width))
		y1--;
	if (y0 >= y1)
		return;

	upload_rows(vram->sub >> 6, y0, y1 - 1, width);
	u64 *p = ad(13);
	AD(p, 0, GS_REG_TEXFLUSH);
	AD(p, GS_SET_FRAME(vram->target >> 11, 512 / 64, GS_PSM_16, 0), GS_REG_FRAME);
	AD(p, GS_SET_ZBUF(vram->z >> 11, GS_PSMZ_16 & 0xf, 1), GS_REG_ZBUF);
	AD(p, GS_SET_SCISSOR(0, width - 1, y0, y1 - 1), GS_REG_SCISSOR);
	AD(p, GS_SET_TEXA(0x80, 1, 0x80), GS_REG_TEXA); /* black: alpha 0 */
	AD(p, GS_SET_TEX1(1, 0, 0, 0, 0, 0, 0), GS_REG_TEX1);
	AD(p, GS_SET_TEX0(vram->sub >> 6, 512 / 64, GS_PSM_16, 9, 8, 1, 1, 0, 0, 0, 0, 0), GS_REG_TEX0);
	AD(p, GS_SET_TEST(1, 6, 0, 0, 0, 0, 1, ZTST_ALWAYS), GS_REG_TEST);
	AD(p, GS_SET_PRIM(6, 0, 1, 0, 0, 0, 1, 0, 0), GS_REG_PRIM);
	AD(p, GS_SET_UV(8, y0 * 16 + 8), GS_REG_UV);
	AD(p, xyz(0, y0, 0), GS_REG_XYZ2);
	AD(p, GS_SET_UV(width * 16 + 8, y1 * 16 + 8), GS_REG_UV);
	AD(p, xyz(width, y1, 0), GS_REG_XYZ2);
	z_test = -1;
}

void ps2_gs_frame_begin(bool overlay)
{
	static int generation = -1;
	frame_open = enabled && (vram = ps2_video_gs_vram()) != NULL;
	fixed_filled = 0;
	backdrop_filled = 0;
	win_filled = 0;
	if (frame_open && vram->generation != generation)
	{
		/* GS memory was laid out again (video mode change): all gone. */
		generation = vram->generation;
		ps2_gs_reset();
	}
	frame_has_gs = false;
	frame_double_width = IPPU.DoubleWidthPixels != 0;
	band_active = false;
	band_hires = false;
	band_xscale = 1;
	sw_band_count = 0;
	const char *reason = ps2_gs_stats.sw_reason;
	unsigned cmp_pixels = ps2_gs_stats.cmp_pixels, cmp_frames = ps2_gs_stats.cmp_frames;
	memset(&ps2_gs_stats, 0, sizeof(ps2_gs_stats));
	ps2_gs_stats.sw_reason = reason;
	ps2_gs_stats.cmp_pixels = cmp_pixels;
	ps2_gs_stats.cmp_frames = cmp_frames;
	frame_overlay = frame_open && overlay;
	gs_overlay_ready = false;
	if (frame_open)
	{
		atlas_setup();
		stream_begin();
		stream_invalidate_state();
		if (frame_overlay)
		{
			int y0 = PPU.ScreenHeight > OVERLAY_BOTTOM ? PPU.ScreenHeight - OVERLAY_BOTTOM : 0;
			overlay_clear(y0, PPU.ScreenHeight);
		}
	}
}

/* Rows y0..y1 of GFX.Screen into a 512-wide buffer. */
static void upload_rows(int dbp, int y0, int y1, int width)
{
	int w = (width + 7) & ~7;
	for (int y = y0; y <= y1;)
	{
		int rows = y1 - y + 1;
		if (rows > 8) /* 256 qwords at a time */
			rows = 8;
		uint16 *d = (uint16 *)image(dbp, 512 / 64, GS_PSM_16, 0, y, w, rows, (unsigned)(w * rows * 2));
		for (int r = 0; r < rows; r++)
			memcpy(d + r * w, GFX.Screen + (y + r) * GFX.RealPPL, (size_t)w * 2);
		y += rows;
	}
}

static void compare(int width, int height)
{
	/* The target is 512 pixels wide in GS memory: read it as such. */
	static uint16 *back = NULL;
	if (!back)
		back = (uint16 *)memalign(64, 512 * 240 * 2);
	if (!back || (width != 256 && width != 512) || height > 240)
		return;

	stream_sync_idle();
	PS2_STAGE("gs: reading the picture back");
	if (!ps2_screenshot(back, (unsigned)(vram->target >> 6), 0, 0, 512, 240, GS_PSM_16))
		return;

	unsigned diff = 0, first_x = 0, first_y = 0, sw = 0, gs = 0, rows = 0;
	unsigned min_x = (unsigned)(width - 1), max_x = 0, max_y = 0;
	for (int y = 0; y < height; y++)
	{
		const uint16 *a = GFX.Screen + y * GFX.RealPPL, *b = back + y * 512;
		unsigned row = 0;
		for (int x = 0; x < width; x++)
			if ((a[x] ^ b[x]) & 0x7FFF)
			{
				if (!diff && !row)
					first_x = x, first_y = y, sw = a[x] & 0x7FFF, gs = b[x] & 0x7FFF;
				if ((unsigned)x < min_x)
					min_x = x;
				if ((unsigned)x > max_x)
					max_x = x;
				max_y = y;
				row++;
			}
		diff += row;
		rows += row != 0;
	}
	ps2_gs_stats.cmp_pixels = diff;
	ps2_gs_stats.cmp_frames++;

	static unsigned frame = 0, reported = 0;
	frame++;
	if (diff && (reported < 40 || frame % 60 == 0))
	{
		reported++;
		char line[200];
		snprintf(line, sizeof(line),
			 "GSCMP frame %u: %u pixels differ in %u rows, box x %u-%u y %u-%u; first at %u,%u software %04x gs %04x (mode %d, w %d, %u gs bands, %u sw)",
			 frame, diff, rows, min_x, max_x, first_y, max_y, first_x, first_y, sw, gs, PPU.BGMode,
			 width, ps2_gs_stats.gs_bands, ps2_gs_stats.sw_bands);
		printf("%s\n", line);
		ps2_net_log(line);
		if (reported <= 3)
		{
			/* the row of the first difference, 12 pixels from it */
			char *o = line;
			o += sprintf(o, "GSCMP row %u from x=%u sw:", first_y, first_x & ~7u);
			for (unsigned x = first_x & ~7u; x < (first_x & ~7u) + 12 && x < (unsigned)width; x++)
				o += sprintf(o, " %04x", GFX.Screen[first_y * GFX.RealPPL + x] & 0x7FFF);
			printf("%s\n", line);
			o = line;
			o += sprintf(o, "GSCMP row %u from x=%u gs:", first_y, first_x & ~7u);
			for (unsigned x = first_x & ~7u; x < (first_x & ~7u) + 12 && x < (unsigned)width; x++)
				o += sprintf(o, " %04x", back[first_y * 512 + x]);
			printf("%s\n", line);
		}
	}
	else if (frame % 300 == 0)
	{
		char line[120];
		snprintf(line, sizeof(line), "GSCMP frame %u: identical (%u gs bands, %u sw)", frame, ps2_gs_stats.gs_bands,
			 ps2_gs_stats.sw_bands);
		printf("%s\n", line);
		ps2_net_log(line);
	}
}

/* Debug: a checksum of the picture in GS memory, for comparing two runs. */
static void picture_crc(int width, int height)
{
	static uint16 *back = NULL;
	if (!back)
		back = (uint16 *)memalign(64, 512 * 240 * 2);
	if (!back || height > 240)
		return;
	stream_sync_idle();
	if (!ps2_screenshot(back, (unsigned)(vram->target >> 6), 0, 0, 512, 240, GS_PSM_16))
		return;
	uint32 h = 2166136261u;
	for (int y = 0; y < height; y++)
		for (int x = 0; x < width; x++)
			h = (h ^ (back[y * 512 + x] & 0x7fff)) * 16777619u;
	char line[240];
	snprintf(line, sizeof(line), "GSCRC %u %08x", (unsigned)IPPU.TotalEmulatedFrames, (unsigned)h);
	printf("%s\n", line);
	ps2_net_log(line);
	if (ps2_gs_dump && (unsigned)IPPU.TotalEmulatedFrames == (unsigned)ps2_gs_dump)
	{
		/* Every pixel of this one frame, 48 to a line. */
		for (int y = 0; y < height; y++)
			for (int x = 0; x < width; x += 48)
			{
				int n = snprintf(line, sizeof(line), "GSPIX %d %d", y, x);
				for (int i = x; i < x + 48 && i < width; i++)
					n += snprintf(line + n, sizeof(line) - n, " %04x", back[y * 512 + i] & 0x7fff);
				printf("%s\n", line);
			}
	}
}

bool ps2_gs_frame_picture(int width, int height)
{
	frame_is_gs = false;
	if (!frame_open)
		return false;
	frame_open = false;
	if (!frame_has_gs || (width != 256 && width != 512) || height > 240)
		return false; /* a software frame: GFX.Screen has all of it */
	frame_is_gs = true;

	for (unsigned i = 0; i < sw_band_count; i++)
		upload_rows(vram->target >> 6, sw_bands[i].y0, sw_bands[i].y1, width);
	if (ps2_gs_compare)
		compare(width, height);
	if (ps2_gs_crc && IPPU.TotalEmulatedFrames % 10 == 0)
		picture_crc(width, height);
	return true;
}

void ps2_gs_frame_end(int width, int height)
{
	if (!frame_is_gs)
		return;
	frame_is_gs = false;
	gs_overlay_ready = false;
	run_close();
	if (frame_overlay)
	{
		int y0 = height > OVERLAY_BOTTOM ? height - OVERLAY_BOTTOM : 0;
		overlay_strip(y0, height, width);
	}

	/* The frame's last commands present it (ps2_video.cpp). */
	const void *present;
	unsigned qw = ps2_video_present_commands(&present, width, height);
	run_close();
	direct_ensure(qw);
	memcpy(sp, present, qw * 16);
	sp += qw * 2;
	/* (they leave their own drawing state behind) */
	z_test = -1;
	stream_invalidate_state();

	stream_send();
	ps2_video_present_sent();
	PS2_STAGE("gs: frame sent");
}

void ps2_gs_reset(void)
{
	memset(S9xGSTileValid2, 0, sizeof(S9xGSTileValid2));
	memset(S9xGSTileValid4, 0, sizeof(S9xGSTileValid4));
	memset(S9xGSTileValid8, 0, sizeof(S9xGSTileValid8));
	clut_valid = false;
	extbg_valid = false;
	dc_brightness = -1;
	hires_mask_valid = false;
	m7_valid = false;
	font_valid = false;
}

void ps2_gs_enable(bool on)
{
	if (on && !stream[0])
	{
		stream_phys[0] = (u64 *)memalign(64, STREAM_QW * 16);
		stream_phys[1] = (u64 *)memalign(64, STREAM_QW * 16);
		obj_recs = (TileRec *)memalign(64, OBJ_MAX * sizeof(TileRec));
		if (!stream_phys[0] || !stream_phys[1] || !obj_recs)
			on = false;
		else
		{
#ifdef _MIPS_ARCH_R5900
			/* Flush any dirty D-cache lines covering the new buffers
			 * before ever writing to them through the UCAB alias. */
			FlushCache(0);
			stream[0] = (u64 *)((u32)stream_phys[0] | 0x30000000u);
			stream[1] = (u64 *)((u32)stream_phys[1] | 0x30000000u);
#else
			stream[0] = stream_phys[0];
			stream[1] = stream_phys[1];
#endif
		}
	}
	ps2_video_set_gs_layout(on ? 1 : 0);
	enabled = on && ps2_video_gs_vram() != NULL;
	if (enabled)
		vu1_init();
	frame_open = false;
	band_active = false;
	ps2_gs_reset();
}

bool ps2_gs_enabled(void)
{
	return enabled;
}

void ps2_gs_log_stats(void)
{
	static unsigned frames = 0;
	extern int ps2_prof_enabled;
	if (++frames % 60 || !ps2_prof_enabled)
		return;
	char line[200];
	snprintf(line, sizeof(line), "GS bands %u gs %u sw (%s) | tiles %u uploads %u | %u bytes | compare: %u px differ, %u frames",
		 ps2_gs_stats.gs_bands, ps2_gs_stats.sw_bands, ps2_gs_stats.sw_reason ? ps2_gs_stats.sw_reason : "-",
		 ps2_gs_stats.tiles, ps2_gs_stats.uploads, ps2_gs_stats.bytes, ps2_gs_stats.cmp_pixels,
		 ps2_gs_stats.cmp_frames);
	printf("%s\n", line);
	ps2_net_log(line);
	snprintf(line, sizeof(line), "GS palettes %u bands changed: %u x16 %u x4 %u x256 | mode 7 updates %u (%u map scans) | %u sends",
		 ps2_gs_stats.clut_bands, ps2_gs_stats.clut4, ps2_gs_stats.clut2, ps2_gs_stats.clut8,
		 ps2_gs_stats.m7_updates, ps2_gs_stats.m7_scans, ps2_gs_stats.sends);
	printf("%s\n", line);
	ps2_net_log(line);
}
