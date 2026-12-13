/* Fast sound, portable half (see ps2_spu_core.h). */

#include <string.h>
#include <vector>

#include "ps2_spu_core.h"
#include "ps2_brr_adpcm.h"

SpuCoreStats spu_core_stats;

static const uint8_t *apuram;
static const SpuBackend *backend;
static std::vector<snesspu_event> queue;

/* ---- samples -------------------------------------------------------- */

struct LoadedSample
{
	uint16_t start, loop;
	uint32_t brr_hash;
	uint16_t block; /* SPU2 RAM address / 16 */
};
static std::vector<LoadedSample> loaded;
static uint32_t ram_next = SNESSPU_RAM_BASE;
static uint8_t brr_staging[SNESSPU_BRR_MAX_BLOCKS * 9];

void spu_core_forget_samples(void)
{
	loaded.clear();
	ram_next = SNESSPU_RAM_BASE;
}

/* Walk and hash the BRR blocks of a sample while optionally staging the
 * contiguous 9-byte blocks for IOP R3000A hardware-offloaded transcoding. */
static bool brr_scan(uint16_t start, uint16_t loop, uint32_t *out_hash, uint32_t *out_lead, uint32_t *out_loop,
		     bool *out_can_iop)
{
	uint32_t h = 2166136261u;
	uint16_t addr = start;
	uint32_t counts[2] = { 0, 0 };
	uint32_t total = 0;
	bool can_iop = (backend && backend->upload_brr != NULL);

	for (int pass = 0; pass < 2; pass++)
	{
		unsigned n;
		int header = 0;
		for (n = 0; n < 8192; n++)
		{
			header = apuram[addr];
			if (can_iop)
			{
				if (total < SNESSPU_BRR_MAX_BLOCKS)
				{
					uint8_t *dst = brr_staging + total * 9;
					for (int i = 0; i < 9; i++)
					{
						uint8_t b = apuram[(uint16_t)(addr + i)];
						dst[i] = b;
						h = (h ^ b) * 16777619u;
					}
				}
				else
				{
					can_iop = false;
					for (int i = 0; i < 9; i++)
						h = (h ^ apuram[(uint16_t)(addr + i)]) * 16777619u;
				}
			}
			else
			{
				for (int i = 0; i < 9; i++)
					h = (h ^ apuram[(uint16_t)(addr + i)]) * 16777619u;
			}
			total++;
			counts[pass]++;
			if (header & 1)
				break;
			addr = (uint16_t)(addr + 9);
		}
		if (n == 8192)
			return false;
		if (!(header & 2))
			break;
		addr = loop;
	}
	uint8_t dir[4] = { (uint8_t)start, (uint8_t)(start >> 8), (uint8_t)loop, (uint8_t)(loop >> 8) };
	for (int i = 0; i < 4; i++)
		h = (h ^ dir[i]) * 16777619u;
	*out_hash = h;
	*out_lead = counts[0];
	*out_loop = counts[1];
	*out_can_iop = can_iop;
	return true;
}

static uint32_t iop_reserve_size(uint32_t n_lead, uint32_t n_loop)
{
	if (n_loop == 0)
	{
		uint32_t pcm = (n_lead - 1u) * 16u;
		uint32_t blocks = pcm ? ((pcm + 27u) / 28u) : 1u;
		return (blocks * 16u + 63u) & ~63u;
	}
	uint32_t lead_pcm = n_lead * 16u;
	uint32_t L = n_loop * 16u;
	uint32_t rot = (28u - (lead_pcm % 28u)) % 28u;
	uint32_t lead_blocks = (lead_pcm + rot) / 28u;
	uint32_t reps = 1u;
	while ((L * reps) % 28u)
		reps++;
	if (L * reps > SNESSPU_BRR_MAX_BODY)
		return 0; /* too long for fixed IOP BSS buffer: use EE fallback */
	uint32_t body_blocks = (L * reps) / 28u;
	uint32_t max_copies = 96u / body_blocks;
	if (max_copies > 12u)
		max_copies = 12u;
	if (max_copies < 1u)
		max_copies = 1u;
	uint32_t max_blocks = lead_blocks + max_copies * body_blocks;
	uint32_t bytes = (max_blocks * 16u + 63u) & ~63u;
	return bytes <= SNESSPU_UPLOAD_MAX ? bytes : 0;
}

static int sample_block(uint16_t start, uint16_t loop)
{
	uint32_t hash, n_lead, n_loop;
	bool can_iop = false;
	if (!brr_scan(start, loop, &hash, &n_lead, &n_loop, &can_iop))
		return -1;
	for (size_t i = 0; i < loaded.size(); i++)
		if (loaded[i].brr_hash == hash && loaded[i].start == start && loaded[i].loop == loop)
			return loaded[i].block;

	uint32_t iop_size = can_iop ? iop_reserve_size(n_lead, n_loop) : 0;
	if (iop_size > 0)
	{
		if (ram_next + iop_size > SNESSPU_RAM_END)
		{
			spu_core_forget_samples();
			spu_core_stats.ram_resets++;
		}
		uint32_t addr = ram_next;
		ram_next += iop_size;
		backend->upload_brr(addr, iop_size, (uint16_t)n_lead, (uint16_t)n_loop, brr_staging);
		spu_core_stats.samples++;
		spu_core_stats.sample_bytes += iop_size;

		LoadedSample l = { start, loop, hash, (uint16_t)(addr / 16u) };
		loaded.push_back(l);
		return l.block;
	}

	SpuSample s;
	if (!brr_to_spu_adpcm(apuram, start, loop, s))
		return -1;

	while (s.adpcm.size() % 64)
		s.adpcm.push_back(0);
	uint32_t size = (uint32_t)s.adpcm.size();
	if (size > SNESSPU_RAM_END - SNESSPU_RAM_BASE)
		return -1;
	if (ram_next + size > SNESSPU_RAM_END)
	{
		spu_core_forget_samples();
		spu_core_stats.ram_resets++;
	}

	uint32_t addr = ram_next;
	ram_next += size;
	for (uint32_t off = 0; off < size; off += SNESSPU_UPLOAD_MAX)
	{
		uint32_t n = size - off < SNESSPU_UPLOAD_MAX ? size - off : SNESSPU_UPLOAD_MAX;
		backend->upload(addr + off, &s.adpcm[off], n);
	}
	spu_core_stats.samples++;
	spu_core_stats.sample_bytes += size;

	LoadedSample l = { start, loop, hash, (uint16_t)(addr / 16u) };
	loaded.push_back(l);
	return l.block;
}

/* ---- events --------------------------------------------------------- */

static void push(unsigned time, int type, int voice, int value)
{
	snesspu_event e;
	e.time = time;
	e.type = (unsigned char)type;
	e.voice = (unsigned char)voice;
	e.value = (unsigned short)value;
	queue.push_back(e);
	spu_core_stats.events++;
}

static struct
{
	int vol_l, vol_r, pitch;
} sent[SNESSPU_VOICES];
static int sent_mvol_l, sent_mvol_r, sent_non, sent_pmon, sent_noise;
static int sent_evol_l, sent_evol_r, sent_eon, sent_echo_cfg, sent_echo_wr;

static unsigned char noise_clock[32];

static void init_noise_clocks(void)
{
	static const unsigned short period[32] = { 0,   2048, 1536, 1280, 1024, 768, 640, 512, 384, 320, 256,
						   192, 160,  128,  96,   80,   64,  48,  40,  32,  24,  20,
						   16,  12,   10,   8,    6,    5,   4,   3,   2,   1 };
	for (int r = 1; r < 32; r++)
	{
		double want = 32000.0 / period[r], best = 1e30;
		for (int clk = 0; clk < 64; clk++)
		{
			double hz = 48000.0 * (4 + (clk & 3)) / (double)(0x20000 >> (clk >> 2));
			double ratio = hz > want ? hz / want : want / hz;
			if (ratio < best)
			{
				best = ratio;
				noise_clock[r] = (unsigned char)clk;
			}
		}
	}
	noise_clock[0] = 0;
}

void spu_core_init(const uint8_t *ram, const SpuBackend *b)
{
	apuram = ram;
	backend = b;
	loaded.reserve(256);
	queue.reserve(SNESSPU_BATCH_MAX);
	queue.clear();
	spu_core_forget_samples();
	init_noise_clocks();
	memset(&spu_core_stats, 0, sizeof(spu_core_stats));
	spu_core_reset(0);
}

void spu_core_reset(unsigned time)
{
	spu_core_forget_samples();
	for (int v = 0; v < SNESSPU_VOICES; v++)
	{
		sent[v].vol_l = sent[v].vol_r = 0;
		sent[v].pitch = -1;
	}
	sent_mvol_l = sent_mvol_r = sent_non = sent_pmon = sent_noise = -1;
	sent_evol_l = sent_evol_r = sent_eon = sent_echo_cfg = sent_echo_wr = -1;
	queue.clear();
	push(time, SNESSPU_EV_ALL_OFF, 0, 0);
}

static inline int spu_pitch(int pitch)
{
	return (pitch * 2 + 1) / 3;
}

static inline int spu_volume(int vol_env)
{
	return (vol_env >> 4) & 0x7FFF;
}

static void send_voice(unsigned time, int voice, int vol_l, int vol_r, int pitch)
{
	int l = spu_volume(vol_l), r = spu_volume(vol_r), p = spu_pitch(pitch);
	if (p != sent[voice].pitch)
		push(time, SNESSPU_EV_PITCH, voice, sent[voice].pitch = p);
	if (l != sent[voice].vol_l)
		push(time, SNESSPU_EV_VOLL, voice, sent[voice].vol_l = l);
	if (r != sent[voice].vol_r)
		push(time, SNESSPU_EV_VOLR, voice, sent[voice].vol_r = r);
}

void spu_core_key_on(unsigned time, int voice, unsigned start, unsigned loop)
{
	spu_core_stats.key_ons++;
	int block = sample_block((uint16_t)start, (uint16_t)loop);
	if (block < 0)
	{
		spu_core_stats.bad_samples++;
		push(time, SNESSPU_EV_KOFF, voice, 0);
		return;
	}
	push(time, SNESSPU_EV_KON, voice, block);
}

void spu_core_key_off(unsigned time, int voice)
{
	push(time, SNESSPU_EV_KOFF, voice, 0);
}

void spu_core_voice(unsigned time, int voice, int vol_l, int vol_r, int pitch)
{
	send_voice(time, voice, vol_l, vol_r, pitch);
}

void spu_core_global(unsigned time, int mvol_l, int mvol_r, int flg, int non, int pmon)
{
	bool mute = (flg & 0x40) != 0;
	int l = mute ? 0 : (mvol_l * 0x80) & 0x7FFF;
	int r = mute ? 0 : (mvol_r * 0x80) & 0x7FFF;
	int noise = noise_clock[flg & 0x1F];
	if (l != sent_mvol_l)
		push(time, SNESSPU_EV_MVOLL, 0, sent_mvol_l = l);
	if (r != sent_mvol_r)
		push(time, SNESSPU_EV_MVOLR, 0, sent_mvol_r = r);
	if (noise != sent_noise)
		push(time, SNESSPU_EV_NOISE, 0, sent_noise = noise);
	if (non != sent_non)
		push(time, SNESSPU_EV_NON, 0, sent_non = non);
	if (pmon != sent_pmon)
		push(time, SNESSPU_EV_PMON, 0, sent_pmon = pmon);
}

void spu_core_echo(unsigned time, int evol_l, int evol_r, int efb, int edl, int eon, int flg_ec)
{
	bool mute = (flg_ec & 0x40) != 0;
	/* EON only gates dry voice input to the echo buffer (VMIXEL/VMIXER);
	 * toggling ATTR_EFFECT_EN or hard-zeroing EVOL when EON==0 chops the
	 * live echo tail and causes loud pops on real SPU2 hardware (e.g. DKC). */
	bool write_en = ((flg_ec & 0x20) == 0) && !mute;
	/* SPU2 EVOLL/EVOLR are 16-bit signed (bit 15 is sign, not sweep mode). */
	int el = mute ? 0 : (uint16_t)(int16_t)(evol_l * 0x80);
	int er = mute ? 0 : (uint16_t)(int16_t)(evol_r * 0x80);
	int cfg = ((edl & 0x0F) << 8) | ((uint8_t)efb);
	int wr = write_en ? 1 : 0;

	if (eon != sent_eon)
		push(time, SNESSPU_EV_EON, 0, sent_eon = eon);
	if (cfg != sent_echo_cfg || wr != sent_echo_wr)
	{
		sent_echo_cfg = cfg;
		sent_echo_wr = wr;
		push(time, SNESSPU_EV_ECHO_CFG, wr, cfg);
	}
	if (el != sent_evol_l)
		push(time, SNESSPU_EV_EVOLL, 0, sent_evol_l = el);
	if (er != sent_evol_r)
		push(time, SNESSPU_EV_EVOLR, 0, sent_evol_r = er);
}

void spu_core_flush(unsigned now)
{
	size_t off = 0;
	do
	{
		size_t n = queue.size() - off;
		if (n > SNESSPU_BATCH_MAX)
			n = SNESSPU_BATCH_MAX;
		backend->events(n ? &queue[off] : NULL, (unsigned)n, now);
		off += n;
	} while (off < queue.size());
	queue.clear();
}
