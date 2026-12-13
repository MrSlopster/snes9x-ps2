/* snesspu.irx - plays the SNES sound unit's eight voices and echo on SPU2
 * hardware (core 1, voices 0-7 + hardware echo engine), and offloads SNES
 * BRR -> SPU2 ADPCM sample transcoding onto the IOP R3000A. See snesspu.h.
 *
 * Two threads: the RPC server transcodes/uploads sample data (DMA into SPU2
 * RAM) and queues events; a 1 ms ticker applies the events whose time has
 * come. libsd must be loaded and initialised (audsrv does both). */

#include <irx.h>
#include <types.h>
#include <loadcore.h>
#include <stdio.h>
#include <sifcmd.h>
#include <sifrpc.h>
#include <sysclib.h>
#include <thbase.h>
#include <thsemap.h>
#include <libsd.h>

#include "snesspu.h"

IRX_ID("snesspu", 1, 1);

#define CORE 1 /* SPU2 core 1: the one whose output is the final mix */
#define TICK_USEC 1000
#define QUEUE_SIZE 4096 /* events, power of two */

static int rpc_buffer[(SNESSPU_UPLOAD_MAX + 64) / 4] __attribute__((aligned(64)));
static int brr_rpc_buffer[(sizeof(snesspu_upload_brr) + SNESSPU_BRR_MAX_BLOCKS * 9 + 128) / 4]
	__attribute__((aligned(64)));
static unsigned int rpc_result[4];
static unsigned int brr_rpc_result[4];
static snesspu_status st;
static u8 last_upload_head[64] __attribute__((aligned(64)));
static u8 readback_buf[64] __attribute__((aligned(64)));
static unsigned int last_upload_addr;
static int dma_sema = -1;
static SifRpcDataQueue_t rpc_queue, brr_rpc_queue;
static SifRpcServerData_t rpc_server, brr_rpc_server;

/* Event ring: written by the RPC thread, read by the ticker. */
static snesspu_event queue[QUEUE_SIZE];
static volatile unsigned int q_write, q_read;

/* Playback clock, in 32 kHz samples of emulated time. */
static volatile unsigned int newest;    /* emulated time of the last batch */
static volatile unsigned int play_pos;  /* events up to here are applied */
static volatile int clock_valid;
static volatile int stop_request;
static unsigned int last_usec, frac;

static unsigned int koff_deferred;

/* Core attribute register. libsd's sceSdSetCoreAttr(SD_CORE_NOISE_CLK)
 * subtracts where it should mask and clears the output-enable and
 * external-input bits on the way (silence on real hardware), so noise
 * clock and effect-enable fields are managed directly here. */
#define CORE_ATTR ((volatile u16 *)(0xBF90019A + (CORE << 10)))
#define ATTR_ON 0x8000
#define ATTR_UNMUTE 0x4000
#define ATTR_NOISE_CLK 0x3F00
#define ATTR_EFFECT_EN 0x0080
#define ATTR_EX_INPUT 0x0001

static unsigned int cur_noise_clk = 0;
static unsigned int cur_effect_en = 0;
static int cur_echo_delay = -1;
static int cur_echo_fb = -1;
static s16 cur_evol_l = 0;
static s16 cur_evol_r = 0;

static void sync_core_attr(void)
{
	u16 keep = *CORE_ATTR & ~(ATTR_NOISE_CLK | ATTR_EFFECT_EN);
	*CORE_ATTR = keep | ATTR_ON | ATTR_UNMUTE | ATTR_EX_INPUT |
		     ((cur_noise_clk & 0x3F) << 8) | (cur_effect_en ? ATTR_EFFECT_EN : 0);
}

static void set_noise_clock(unsigned int clk)
{
	cur_noise_clk = clk & 0x3F;
	sync_core_attr();
}

static void set_echo_cfg(int write_en, int edl, int efb_s8)
{
	/* Map SNES EDL (0..15 -> 0..240 ms) to SPU2 ECHO delay (0..127 -> 0..256 ms)
	 * and signed EFB (-128..127) to SPU2 ECHO feedback (0..127). */
	int delay = (edl & 0x0F) * 8;
	int fb = efb_s8 < 0 ? -efb_s8 : efb_s8;
	if (delay < 1)
		delay = 1;
	if (fb > 127)
		fb = 127;

	if (delay != cur_echo_delay || fb != cur_echo_fb)
	{
		sceSdEffectAttr eff;
		memset(&eff, 0, sizeof(eff));
		eff.core = CORE;
		eff.mode = SD_EFFECT_MODE_ECHO;
		eff.depth_L = cur_evol_l;
		eff.depth_R = cur_evol_r;
		eff.delay = delay;
		eff.feedback = fb;
		sceSdSetAddr(CORE | SD_ADDR_EEA, SNESSPU_ECHO_EEA);
		sceSdSetEffectAttr(CORE, &eff);
		cur_echo_delay = delay;
		cur_echo_fb = fb;
	}
	cur_effect_en = write_en ? 1 : 0;
	sync_core_attr();
}

static unsigned int now_usec(void)
{
	iop_sys_clock_t c;
	u32 sec, usec;
	GetSystemTime(&c);
	SysClock2USec(&c, &sec, &usec);
	return sec * 1000000u + usec;
}

static void all_off(void)
{
	int v;
	sceSdSetSwitch(CORE | SD_SWITCH_KOFF, (1 << SNESSPU_VOICES) - 1);
	for (v = 0; v < SNESSPU_VOICES; v++)
	{
		sceSdSetParam(CORE | (v << 1) | SD_VPARAM_VOLL, 0);
		sceSdSetParam(CORE | (v << 1) | SD_VPARAM_VOLR, 0);
	}
	sceSdSetSwitch(CORE | SD_SWITCH_NON, 0);
	sceSdSetSwitch(CORE | SD_SWITCH_PMON, 0);
	sceSdSetSwitch(CORE | SD_SWITCH_VMIXEL, 0);
	sceSdSetSwitch(CORE | SD_SWITCH_VMIXER, 0);
	sceSdSetParam(CORE | SD_PARAM_EVOLL, 0);
	sceSdSetParam(CORE | SD_PARAM_EVOLR, 0);
	cur_evol_l = 0;
	cur_evol_r = 0;
	cur_effect_en = 0;
	sync_core_attr();
	koff_deferred = 0;
}

static void setup_voices(void)
{
	int v;
	sceSdEffectAttr eff;

	/* Reserve top of 2 MB SPU2 RAM for Core 1 hardware echo and clear once. */
	sceSdSetAddr(CORE | SD_ADDR_EEA, SNESSPU_ECHO_EEA);
	memset(&eff, 0, sizeof(eff));
	eff.core = CORE;
	eff.mode = SD_EFFECT_MODE_ECHO | SD_EFFECT_MODE_CLEAR;
	eff.delay = 8;
	eff.feedback = 0;
	sceSdSetEffectAttr(CORE, &eff);
	cur_echo_delay = 8;
	cur_echo_fb = 0;

	/* Enable Core 1 voice wet L/R mix (MSNDEL | MSNDER = 0x0300) without
	 * disturbing Core 0 external passthrough or dry voice bits. */
	sceSdSetParam(CORE | SD_PARAM_MMIX, sceSdGetParam(CORE | SD_PARAM_MMIX) | 0x0300);

	for (v = 0; v < SNESSPU_VOICES; v++)
	{
		sceSdSetParam(CORE | (v << 1) | SD_VPARAM_ADSR1, SNESSPU_ADSR1);
		sceSdSetParam(CORE | (v << 1) | SD_VPARAM_ADSR2, SNESSPU_ADSR2);
		sceSdSetParam(CORE | (v << 1) | SD_VPARAM_PITCH, 0);
	}
	cur_noise_clk = 0;
	cur_effect_en = 0;
	sync_core_attr();
	all_off();
}

static void apply_due(void)
{
	unsigned int kon = 0, koff = koff_deferred;
	koff_deferred = 0;

	while (q_read != q_write)
	{
		const snesspu_event *e = &queue[q_read & (QUEUE_SIZE - 1)];
		int v = e->voice & (SNESSPU_VOICES - 1);
		unsigned int bit = 1u << v;

		if ((int)(e->time - play_pos) > 0)
			break;

		switch (e->type)
		{
		case SNESSPU_EV_KON:
			sceSdSetAddr(CORE | (v << 1) | SD_VADDR_SSA, (unsigned int)e->value * 16);
			st.key_ons++;
			kon |= bit;
			koff &= ~bit;
			break;
		case SNESSPU_EV_KOFF:
			if (kon & bit)
				koff_deferred |= bit;
			else
				koff |= bit;
			break;
		case SNESSPU_EV_VOLL:
			sceSdSetParam(CORE | (v << 1) | SD_VPARAM_VOLL, e->value);
			break;
		case SNESSPU_EV_VOLR:
			sceSdSetParam(CORE | (v << 1) | SD_VPARAM_VOLR, e->value);
			break;
		case SNESSPU_EV_PITCH:
			sceSdSetParam(CORE | (v << 1) | SD_VPARAM_PITCH, e->value);
			break;
		case SNESSPU_EV_MVOLL:
			sceSdSetParam(CORE | SD_PARAM_MVOLL, e->value);
			break;
		case SNESSPU_EV_MVOLR:
			sceSdSetParam(CORE | SD_PARAM_MVOLR, e->value);
			break;
		case SNESSPU_EV_NON:
			sceSdSetSwitch(CORE | SD_SWITCH_NON, e->value & 0xFF);
			break;
		case SNESSPU_EV_PMON:
			sceSdSetSwitch(CORE | SD_SWITCH_PMON, e->value & 0xFE);
			break;
		case SNESSPU_EV_NOISE:
			set_noise_clock(e->value);
			break;
		case SNESSPU_EV_ALL_OFF:
			all_off();
			kon = koff = 0;
			break;
		case SNESSPU_EV_EVOLL:
			cur_evol_l = (s16)e->value;
			sceSdSetParam(CORE | SD_PARAM_EVOLL, e->value);
			break;
		case SNESSPU_EV_EVOLR:
			cur_evol_r = (s16)e->value;
			sceSdSetParam(CORE | SD_PARAM_EVOLR, e->value);
			break;
		case SNESSPU_EV_EON:
			sceSdSetSwitch(CORE | SD_SWITCH_VMIXEL, e->value & 0xFF);
			sceSdSetSwitch(CORE | SD_SWITCH_VMIXER, e->value & 0xFF);
			break;
		case SNESSPU_EV_ECHO_CFG:
			set_echo_cfg(e->voice != 0, (e->value >> 8) & 0x0F, (s8)(e->value & 0xFF));
			break;
		}
		q_read++;
		st.events_applied++;
	}

	if (koff)
		sceSdSetSwitch(CORE | SD_SWITCH_KOFF, koff);
	if (kon)
		sceSdSetSwitch(CORE | SD_SWITCH_KON, kon);
}

static void ticker(void *arg)
{
	(void)arg;
	last_usec = now_usec();
	for (;;)
	{
		unsigned int t, dt, adv;

		DelayThread(TICK_USEC);

		if (stop_request)
		{
			q_read = q_write;
			clock_valid = 0;
			all_off();
			sceSdSetParam(CORE | SD_PARAM_MVOLL, 0x3FFF);
			sceSdSetParam(CORE | SD_PARAM_MVOLR, 0x3FFF);
			stop_request = 0;
		}

		t = now_usec();
		dt = t - last_usec;
		last_usec = t;
		if (!clock_valid)
			continue;
		if (dt > 100000)
			dt = 100000;

		frac += dt * 32;
		adv = frac / 1000;
		frac -= adv * 1000;
		if ((int)(newest - (play_pos + adv)) < 0)
			adv = (int)(newest - play_pos) > 0 ? newest - play_pos : 0;
		play_pos += adv;

		apply_due();
	}
}

static void take_events(const snesspu_batch *b, const snesspu_event *ev)
{
	unsigned int i, count = b->count;
	int err;

	if (count > SNESSPU_BATCH_MAX)
		count = SNESSPU_BATCH_MAX;
	for (i = 0; i < count; i++)
	{
		if (q_write - q_read >= QUEUE_SIZE)
		{
			st.events_dropped += count - i;
			break;
		}
		st.events_in++;
		queue[q_write & (QUEUE_SIZE - 1)] = ev[i];
		q_write++;
	}

	newest = b->now;
	err = (int)((b->now - SNESSPU_DELAY) - play_pos);
	if (!clock_valid || err > SNESSPU_DELAY || err < -2 * SNESSPU_DELAY)
	{
		play_pos = b->now - SNESSPU_DELAY;
		clock_valid = 1;
	}
	else
		play_pos += err / 8;
}

static int upload(const snesspu_upload *u, u8 *data)
{
	int rc;
	if (u->size == 0 || u->size > SNESSPU_UPLOAD_MAX || (u->size & 63) || (u->addr & 63) ||
	    u->addr < SNESSPU_RAM_BASE || u->addr + u->size > SNESSPU_RAM_END)
		return -1;
	WaitSema(dma_sema);
	rc = sceSdVoiceTrans(0, SD_TRANS_WRITE | SD_TRANS_MODE_DMA, data, (u32 *)u->addr, u->size);
	if (rc >= 0)
	{
		sceSdVoiceTransStatus(0, 1);
		memcpy(last_upload_head, data, 64);
		last_upload_addr = u->addr;
	}
	SignalSema(dma_sema);
	return rc < 0 ? -2 : 0;
}

/* ---- IOP R3000A BRR -> SPU2 ADPCM Hardware Offload ------------------ */

#define SPU_BLOCK_SAMPLES 28
#define SPU_BLOCK_BYTES 16
#define SPU_FLAG_END 0x01
#define SPU_FLAG_REPEAT 0x02
#define SPU_FLAG_START 0x04
#define LOOP_COPY_BUDGET 96
#define LOOP_MAX_COPIES 12

static const int spu_f0[5] = { 0, 60, 115, 98, 122 };
static const int spu_f1[5] = { 0, 0, -52, -55, -60 };

static s16 iop_pcm_lead[SNESSPU_BRR_MAX_BLOCKS * 16 + SPU_BLOCK_SAMPLES];
static s16 iop_pcm_loop[SNESSPU_BRR_MAX_BLOCKS * 16];
static s16 iop_pcm_body[SNESSPU_BRR_MAX_BODY];
static u8 iop_adpcm_out[SNESSPU_UPLOAD_MAX] __attribute__((aligned(64)));
static int copy_s1[LOOP_MAX_COPIES], copy_s2[LOOP_MAX_COPIES];
static u8 copy_buf[LOOP_COPY_BUDGET * SPU_BLOCK_BYTES];

static int iop_clamp16(int s)
{
	return s < -32768 ? -32768 : (s > 32767 ? 32767 : s);
}

static void iop_brr_decode_block(const u8 *blk, int *p1_io, int *p2_io, s16 *out)
{
	int header = blk[0];
	int shift = header >> 4;
	int filter = header & 0x0C;
	int p1 = *p1_io, p2 = *p2_io;
	int i;

	for (i = 0; i < 16; i++)
	{
		int byte = blk[1 + (i >> 1)];
		int nyb = (i & 1) ? (byte & 0x0F) : (byte >> 4);
		int s = (nyb ^ 8) - 8;
		int q1, q2;

		s = (s << shift) >> 1;
		if (shift >= 0xD)
			s = (s >> 25) << 11;

		q1 = p1;
		q2 = p2 >> 1;
		if (filter >= 8)
		{
			s += q1;
			s -= q2;
			if (filter == 8)
			{
				s += q2 >> 4;
				s += (q1 * -3) >> 6;
			}
			else
			{
				s += (q1 * -13) >> 7;
				s += (q2 * 3) >> 4;
			}
		}
		else if (filter)
		{
			s += q1 >> 1;
			s += (-q1) >> 5;
		}

		s = iop_clamp16(s);
		s = (s16)(s * 2);
		out[i] = (s16)s;
		p2 = p1;
		p1 = s;
	}
	*p1_io = p1;
	*p2_io = p2;
}

static int iop_guess_shift(const s16 *in, int filter, int s1, int s2)
{
	int max_res = 0, i, shift;
	for (i = 0; i < SPU_BLOCK_SAMPLES; i++)
	{
		int pred = (s1 * spu_f0[filter] + s2 * spu_f1[filter] + 32) >> 6;
		int res = in[i] - pred;
		if (res < 0)
			res = -res;
		if (res > max_res)
			max_res = res;
		s2 = s1;
		s1 = in[i];
	}
	shift = 12;
	while (shift > 0 && (max_res >> (12 - shift)) > 7)
		shift--;
	return shift;
}

static void iop_encode_block(const s16 *in, int filter, int shift, int s1, int s2, u8 *blk, int *out_s1,
			     int *out_s2, unsigned int *out_err_hi, unsigned int *out_err_lo)
{
	unsigned int err_hi = 0, err_lo = 0;
	int step = 1 << (12 - shift);
	int i;
	memset(blk, 0, SPU_BLOCK_BYTES);
	blk[0] = (u8)((filter << 4) | shift);
	for (i = 0; i < SPU_BLOCK_SAMPLES; i++)
	{
		int pred = (s1 * spu_f0[filter] + s2 * spu_f1[filter] + 32) >> 6;
		int res = in[i] - pred;
		int ares = res < 0 ? -res : res;
		int mag = (ares + (step >> 1)) >> (12 - shift);
		int code = res >= 0 ? mag : -mag;
		int s, d;
		unsigned int ad, sq;
		if (code > 7)
			code = 7;
		if (code < -8)
			code = -8;
		s = iop_clamp16(pred + code * step);
		d = in[i] - s;
		ad = (unsigned int)(d < 0 ? -d : d);
		sq = ad * ad;
		err_lo += sq;
		if (err_lo < sq)
			err_hi++;
		blk[2 + (i >> 1)] |= (u8)((code & 0x0F) << ((i & 1) ? 4 : 0));
		s2 = s1;
		s1 = s;
	}
	*out_s1 = s1;
	*out_s2 = s2;
	*out_err_hi = err_hi;
	*out_err_lo = err_lo;
}

static void iop_encode_blocks(const s16 *pcm, unsigned int count, int *s1_io, int *s2_io, u8 *dst, int pcm_first_block)
{
	int s1 = *s1_io, s2 = *s2_io;
	unsigned int b;
	for (b = 0; b < count; b++)
	{
		const s16 *in = pcm + b * SPU_BLOCK_SAMPLES;
		u8 best[SPU_BLOCK_BYTES], trial[SPU_BLOCK_BYTES];
		unsigned int best_hi = 0xFFFFFFFFu, best_lo = 0xFFFFFFFFu;
		int best_s1 = 0, best_s2 = 0;
		int filters = (pcm_first_block && b == 0) ? 1 : 5;
		int f;
		memset(best, 0, sizeof(best));
		for (f = 0; f < filters && (best_hi | best_lo); f++)
		{
			int guess = iop_guess_shift(in, f, s1, s2);
			int shift;
			for (shift = guess; shift >= 0 && shift >= guess - 1; shift--)
			{
				int o1, o2;
				unsigned int e_hi, e_lo;
				iop_encode_block(in, f, shift, s1, s2, trial, &o1, &o2, &e_hi, &e_lo);
				if (e_hi < best_hi || (e_hi == best_hi && e_lo < best_lo))
				{
					best_hi = e_hi;
					best_lo = e_lo;
					best_s1 = o1;
					best_s2 = o2;
					memcpy(best, trial, SPU_BLOCK_BYTES);
				}
			}
		}
		memcpy(dst + b * SPU_BLOCK_BYTES, best, SPU_BLOCK_BYTES);
		s1 = best_s1;
		s2 = best_s2;
	}
	*s1_io = s1;
	*s2_io = s2;
}

static int upload_brr(const snesspu_upload_brr *u, const u8 *brr)
{
	unsigned int total_brr = (unsigned int)u->n_lead + (unsigned int)u->n_loop;
	int p1 = 0, p2 = 0, s1 = 0, s2 = 0;
	unsigned int lead_len, out_bytes, dma_bytes, i;
	snesspu_upload up;

	if (u->n_lead == 0 || total_brr > SNESSPU_BRR_MAX_BLOCKS ||
	    u->max_size == 0 || u->max_size > SNESSPU_UPLOAD_MAX || (u->max_size & 63) || (u->addr & 63) ||
	    u->addr < SNESSPU_RAM_BASE || u->addr + u->max_size > SNESSPU_RAM_END)
		return -1;

	for (i = 0; i < u->n_lead; i++)
		iop_brr_decode_block(brr + i * 9, &p1, &p2, iop_pcm_lead + i * 16);

	if (u->n_loop == 0)
	{
		unsigned int blocks;
		lead_len = (u->n_lead - 1u) * 16u;
		if (lead_len == 0)
		{
			memset(iop_pcm_lead, 0, SPU_BLOCK_SAMPLES * sizeof(s16));
			lead_len = SPU_BLOCK_SAMPLES;
		}
		else
		{
			while (lead_len % SPU_BLOCK_SAMPLES)
				iop_pcm_lead[lead_len++] = 0;
		}
		blocks = lead_len / SPU_BLOCK_SAMPLES;
		out_bytes = blocks * SPU_BLOCK_BYTES;
		if (out_bytes > u->max_size)
			return -3;
		iop_encode_blocks(iop_pcm_lead, blocks, &s1, &s2, iop_adpcm_out, 0);
		iop_adpcm_out[out_bytes - SPU_BLOCK_BYTES + 1] = SPU_FLAG_END;
	}
	else
	{
		unsigned int L = (unsigned int)u->n_loop * 16u;
		unsigned int rot, reps = 1, body_len, body_blocks, lead_blocks;
		unsigned int max_copies, num_copies = 0, loop_start_block = 0, total_blocks;
		int cycle_from = -1;
		const u8 *loop_brr = brr + (unsigned int)u->n_lead * 9u;

		for (i = 0; i < u->n_loop; i++)
			iop_brr_decode_block(loop_brr + i * 9, &p1, &p2, iop_pcm_loop + i * 16);

		lead_len = (unsigned int)u->n_lead * 16u;
		rot = (SPU_BLOCK_SAMPLES - (lead_len % SPU_BLOCK_SAMPLES)) % SPU_BLOCK_SAMPLES;
		for (i = 0; i < rot; i++)
			iop_pcm_lead[lead_len++] = iop_pcm_loop[i % L];
		lead_blocks = lead_len / SPU_BLOCK_SAMPLES;

		while ((L * reps) % SPU_BLOCK_SAMPLES)
			reps++;
		body_len = L * reps;
		if (body_len > SNESSPU_BRR_MAX_BODY)
			return -4;
		for (i = 0; i < body_len; i++)
			iop_pcm_body[i] = iop_pcm_loop[(rot + i) % L];
		body_blocks = body_len / SPU_BLOCK_SAMPLES;

		if (lead_blocks * SPU_BLOCK_BYTES > u->max_size)
			return -3;
		iop_encode_blocks(iop_pcm_lead, lead_blocks, &s1, &s2, iop_adpcm_out, 0);
		out_bytes = lead_blocks * SPU_BLOCK_BYTES;

		max_copies = LOOP_COPY_BUDGET / body_blocks;
		if (max_copies > LOOP_MAX_COPIES)
			max_copies = LOOP_MAX_COPIES;
		if (max_copies < 1)
			max_copies = 1;

		for (;;)
		{
			unsigned int j;
			for (j = 0; j < num_copies; j++)
				if (copy_s1[j] == s1 && copy_s2[j] == s2)
					cycle_from = (int)j;
			if (cycle_from >= 0 || num_copies >= max_copies)
				break;
			copy_s1[num_copies] = s1;
			copy_s2[num_copies] = s2;
			iop_encode_blocks(iop_pcm_body, body_blocks, &s1, &s2,
					  copy_buf + num_copies * body_blocks * SPU_BLOCK_BYTES, 0);
			num_copies++;
		}

		if (cycle_from < 0)
		{
			num_copies = 1;
			cycle_from = 0;
			iop_encode_blocks(iop_pcm_body, body_blocks, &s1, &s2, copy_buf, 1);
		}

		if (out_bytes + num_copies * body_blocks * SPU_BLOCK_BYTES > u->max_size)
			return -3;

		for (i = 0; i < num_copies; i++)
		{
			unsigned int cbytes = body_blocks * SPU_BLOCK_BYTES;
			if ((int)i == cycle_from)
				loop_start_block = out_bytes / SPU_BLOCK_BYTES;
			memcpy(iop_adpcm_out + out_bytes, copy_buf + i * cbytes, cbytes);
			out_bytes += cbytes;
		}

		total_blocks = out_bytes / SPU_BLOCK_BYTES;
		for (i = loop_start_block; i < total_blocks; i++)
			iop_adpcm_out[i * SPU_BLOCK_BYTES + 1] = SPU_FLAG_REPEAT;
		iop_adpcm_out[loop_start_block * SPU_BLOCK_BYTES + 1] |= SPU_FLAG_START;
		iop_adpcm_out[(total_blocks - 1u) * SPU_BLOCK_BYTES + 1] |= SPU_FLAG_END;
	}

	dma_bytes = (out_bytes + 63u) & ~63u;
	if (dma_bytes > out_bytes)
		memset(iop_adpcm_out + out_bytes, 0, dma_bytes - out_bytes);

	up.addr = u->addr;
	up.size = dma_bytes;
	return upload(&up, iop_adpcm_out);
}

static void fill_status(void)
{
	int v;
	st.play_pos = play_pos;
	st.newest = newest;
	st.mvol = ((unsigned int)sceSdGetParam(CORE | SD_PARAM_MVOLL) << 16) | (sceSdGetParam(CORE | SD_PARAM_MVOLR) & 0xFFFF);
	st.core_attr = *CORE_ATTR;
	for (v = 0; v < 8; v++)
		st.envx[v] = sceSdGetParam(CORE | (v << 1) | SD_VPARAM_ENVX);
	st.nax[0] = sceSdGetAddr(CORE | (0 << 1) | SD_VADDR_NAX);
	st.nax[1] = sceSdGetAddr(CORE | (1 << 1) | SD_VADDR_NAX);
	st.endx = sceSdGetSwitch(CORE | SD_SWITCH_ENDX);

	if (last_upload_addr)
	{
		WaitSema(dma_sema);
		memset(readback_buf, 0xEE, 64);
		if (sceSdVoiceTrans(0, SD_TRANS_READ | SD_TRANS_MODE_DMA, readback_buf, (u32 *)last_upload_addr, 64) < 0)
			st.readback = 3;
		else
		{
			sceSdVoiceTransStatus(0, 1);
			st.readback = memcmp(readback_buf, last_upload_head, 64) ? 2 : 1;
		}
		SignalSema(dma_sema);
	}
}

static void *brr_rpc_command(int fno, void *buffer, int length)
{
	(void)length;
	brr_rpc_result[0] = 0;
	if (fno == SNESSPU_CMD_UPLOAD_BRR)
	{
		int res = upload_brr((const snesspu_upload_brr *)buffer, (const u8 *)buffer + sizeof(snesspu_upload_brr));
		if (res)
		{
			st.uploads_failed++;
			st.last_upload_error = res;
		}
		else
			st.uploads_ok++;
		brr_rpc_result[0] = (unsigned int)res;
	}
	return brr_rpc_result;
}

static void *rpc_command(int fno, void *buffer, int length)
{
	(void)length;
	rpc_result[0] = 0;
	switch (fno)
	{
	case SNESSPU_CMD_INIT:
		stop_request = 1;
		while (stop_request)
			DelayThread(TICK_USEC);
		memset(&st, 0, sizeof(st));
		last_upload_addr = 0;
		setup_voices();
		rpc_result[0] = SNESSPU_VERSION;
		break;
	case SNESSPU_CMD_UPLOAD:
	{
		int res = upload((const snesspu_upload *)buffer, (u8 *)buffer + sizeof(snesspu_upload));
		if (res)
		{
			st.uploads_failed++;
			st.last_upload_error = res;
		}
		else
			st.uploads_ok++;
		rpc_result[0] = (unsigned int)res;
		break;
	}
	case SNESSPU_CMD_UPLOAD_BRR:
	{
		int res = upload_brr((const snesspu_upload_brr *)buffer, (const u8 *)buffer + sizeof(snesspu_upload_brr));
		if (res)
		{
			st.uploads_failed++;
			st.last_upload_error = res;
		}
		else
			st.uploads_ok++;
		rpc_result[0] = (unsigned int)res;
		break;
	}
	case SNESSPU_CMD_STATUS:
		fill_status();
		return &st;
	case SNESSPU_CMD_EVENTS:
		take_events((const snesspu_batch *)buffer, (const snesspu_event *)((u8 *)buffer + sizeof(snesspu_batch)));
		break;
	case SNESSPU_CMD_STOP:
		stop_request = 1;
		while (stop_request)
			DelayThread(TICK_USEC);
		break;
	}
	return rpc_result;
}

static void rpc_thread(void *arg)
{
	(void)arg;
	sceSifInitRpc(0);
	sceSifSetRpcQueue(&rpc_queue, GetThreadId());
	sceSifRegisterRpc(&rpc_server, SNESSPU_RPC_ID, rpc_command, rpc_buffer, NULL, NULL, &rpc_queue);
	sceSifRpcLoop(&rpc_queue);
}

static void brr_rpc_thread(void *arg)
{
	(void)arg;
	sceSifInitRpc(0);
	sceSifSetRpcQueue(&brr_rpc_queue, GetThreadId());
	sceSifRegisterRpc(&brr_rpc_server, SNESSPU_RPC_BRR_ID, brr_rpc_command, brr_rpc_buffer, NULL, NULL, &brr_rpc_queue);
	sceSifRpcLoop(&brr_rpc_queue);
}

static int start_thread(void (*entry)(void *), int priority)
{
	iop_thread_t t;
	int id;
	t.attr = TH_C;
	t.option = 0;
	t.thread = entry;
	t.stacksize = 0x1000;
	t.priority = priority;
	id = CreateThread(&t);
	if (id < 0)
		return id;
	StartThread(id, NULL);
	return id;
}

int _start(int argc, char *argv[])
{
	iop_sema_t sem;
	(void)argc;
	(void)argv;
	sem.attr = 0;
	sem.option = 0;
	sem.initial = 1;
	sem.max = 1;
	dma_sema = CreateSema(&sem);
	if (dma_sema < 0)
		return MODULE_NO_RESIDENT_END;
	if (start_thread(ticker, 30) < 0 || start_thread(rpc_thread, 40) < 0 || start_thread(brr_rpc_thread, 48) < 0)
		return MODULE_NO_RESIDENT_END;
	return MODULE_RESIDENT_END;
}
