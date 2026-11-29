#ifndef SNESSPU_H
#define SNESSPU_H
/* Protocol between the emulator (EE) and snesspu.irx (IOP), which plays
 * the SNES voices and echo on SPU2 hardware (Core 1) ("fast sound"). Plain C,
 * shared by both sides and by the host simulator (tools/oracle). All values
 * little-endian, as both CPUs are.
 *
 * The EE sends raw 9-byte SNES BRR blocks (transcoded to SPU2 ADPCM on the
 * IOP R3000A asynchronously) or pre-encoded ADPCM chunks, plus a stream of
 * timestamped voice and echo register events. Event times are in SNES output
 * samples (32 kHz) of emulated time; the IOP plays them back against real
 * time, a fixed delay behind the newest event batch. */

#define SNESSPU_RPC_ID 0x534E5350     /* 'SNSP' */
#define SNESSPU_RPC_BRR_ID 0x534E5342 /* 'SNSB' - low-priority async BRR worker */

enum
{
	SNESSPU_CMD_INIT = 1,   /* in: none.                        out: u32 version */
	SNESSPU_CMD_UPLOAD,     /* in: snesspu_upload + ADPCM.      out: u32 0 / error */
	SNESSPU_CMD_EVENTS,     /* in: snesspu_batch + events.      out: none */
	SNESSPU_CMD_STOP,       /* in: none. All voices/echo off.   out: none */
	SNESSPU_CMD_STATUS,     /* in: none.                        out: snesspu_status */
	SNESSPU_CMD_UPLOAD_BRR  /* in: snesspu_upload_brr + BRR.    out: none (async) */
};

/* Diagnostics. */
typedef struct
{
	unsigned int uploads_ok, uploads_failed;
	int last_upload_error;
	unsigned int readback;      /* last upload read back from SPU2 RAM: 1 same, 2 differs, 3 read failed, 0 none yet */
	unsigned int events_in, events_applied, events_dropped;
	unsigned int key_ons;
	unsigned int play_pos, newest;
	unsigned int mvol;          /* MVOLL << 16 | MVOLR, as read from the chip */
	unsigned int core_attr;
	unsigned short envx[8];     /* voice envelope levels, from the chip */
	unsigned int nax[2];        /* current address of voices 0 and 1 */
	unsigned int endx;
} snesspu_status;

#define SNESSPU_VERSION 2

/* SPU2 RAM used for samples (byte addresses; the first part of the RAM is
 * the chip's own capture/audsrv area). Sample starts are passed as 16-byte
 * block numbers in 16 bits, hence the 1 MB limit; the upper 1 MB (ending at
 * 0x1FFFFF) holds SPU2 Core 1's hardware echo/reverb work area. */
#define SNESSPU_RAM_BASE 0x6000
#define SNESSPU_RAM_END 0x100000
#define SNESSPU_ECHO_EEA 0x1FFFFF

#define SNESSPU_VOICES 8
#define SNESSPU_UPLOAD_MAX 0x4000     /* ADPCM bytes per UPLOAD, multiple of 64 */
#define SNESSPU_BRR_MAX_BLOCKS 728    /* max 9-byte BRR blocks per IOP transcode (6552 B) */
#define SNESSPU_BRR_MAX_BODY 4096     /* max unrolled loop PCM samples on IOP */
#define SNESSPU_BATCH_MAX 1024        /* events per EVENTS */

/* How far behind the newest batch the IOP plays, in 32 kHz samples. The
 * EE emulates a frame in a burst, so this has to cover a frame (533
 * samples) plus scheduling slack. */
#define SNESSPU_DELAY 1100

enum
{
	SNESSPU_EV_KON = 1, /* value: sample start, 16-byte block number */
	SNESSPU_EV_KOFF,
	SNESSPU_EV_VOLL,    /* value: SPU2 voice volume, 15-bit signed */
	SNESSPU_EV_VOLR,
	SNESSPU_EV_PITCH,   /* value: SPU2 pitch (0x1000 = 48 kHz) */
	SNESSPU_EV_MVOLL,   /* value: SPU2 master volume, 15-bit signed */
	SNESSPU_EV_MVOLR,
	SNESSPU_EV_NON,     /* value: voice mask playing noise */
	SNESSPU_EV_PMON,    /* value: voice mask pitch-modulated by the voice below */
	SNESSPU_EV_NOISE,   /* value: SPU2 noise clock (6 bits) */
	SNESSPU_EV_ALL_OFF, /* every voice + echo silenced at once */
	SNESSPU_EV_EVOLL,   /* value: SPU2 echo return volume L, 15-bit signed */
	SNESSPU_EV_EVOLR,   /* value: SPU2 echo return volume R, 15-bit signed */
	SNESSPU_EV_EON,     /* value: voice mask routed into hardware echo */
	SNESSPU_EV_ECHO_CFG /* voice: write_enable (0/1), value: (edl << 8) | (u8)efb */
};

typedef struct
{
	unsigned int time; /* 32 kHz samples, wraps */
	unsigned char type;
	unsigned char voice;
	unsigned short value;
} snesspu_event;

typedef struct
{
	unsigned int count;
	unsigned int now; /* emulated time when the batch was sent */
} snesspu_batch;

typedef struct
{
	unsigned int addr; /* SPU2 RAM byte address, multiple of 64 */
	unsigned int size; /* bytes, <= SNESSPU_UPLOAD_MAX */
} snesspu_upload;

typedef struct
{
	unsigned int addr;     /* SPU2 RAM byte address, multiple of 64 */
	unsigned int max_size; /* reserved SPU2 RAM bytes, multiple of 64, <= SNESSPU_UPLOAD_MAX */
	unsigned short n_lead; /* 9-byte lead-in BRR blocks (>= 1) */
	unsigned short n_loop; /* 9-byte loop BRR blocks (0 if one-shot) */
} snesspu_upload_brr;

/* Hardware envelope: full level at once, held; key-off releases linearly
 * in about 10 ms (the SNES takes 8). The envelope proper is applied by
 * the EE through the voice volumes. */
#define SNESSPU_ADSR1 0x00FF
#define SNESSPU_ADSR2 0x1FC8

#endif
