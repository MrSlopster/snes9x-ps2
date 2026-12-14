/* MMCE (SD2PSX / MemCard PRO2) devctl wrapper for mmceman.irx. */

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define NEWLIB_PORT_AWARE
extern "C" {
#include <kernel.h>
#include <delaythread.h>
#include <fileXio_rpc.h>
}

#include "ps2_iop.h"
#include "ps2_mmce.h"

/* mmceman.irx devctl command IDs (from ps2sdk / RiptOPL mmce_cmds.h). */
#define MMCE_CMD_PING       0x1
#define MMCE_CMD_GET_STATUS 0x2
#define MMCE_CMD_SET_GAMEID 0x8
#define MMCE_CMD_RESET      0x9

static int active_slot = -1;
static char active_gameid[64] = "";

static const char *mmce_dev(int slot)
{
	return slot == 0 ? "mmce0:/" : "mmce1:/";
}

static const char *mc_dev(int slot)
{
	return slot == 0 ? "mc0:/" : "mc1:/";
}

bool ps2_mmce_present(int slot)
{
	if (!ps2_iop_mmce_ok() || (slot != 0 && slot != 1))
		return false;
	return fileXioDevctl(mmce_dev(slot), MMCE_CMD_PING, NULL, 0, NULL, 0) >= 0;
}

/* Wait for an MMCE card to finish swapping its VMC after SET_GAMEID or RESET.
 * SD2PSX goes silent for ~500 ms while unmounting/remounting, then reports
 * busy (bit 0 of GET_STATUS) until ready. Firmware without GET_STATUS answers
 * PING while failing GET_STATUS; in that case we settle on mcX: directly. */
static void mmce_wait_ready(int slot)
{
	const char *dev = mmce_dev(slot);
	const char *mc = mc_dev(slot);

	/* Give the card a moment to begin the unmount/remount cycle. */
	DelayThread(250 * 1000);

	int silent_polls = 0;
	for (int i = 0; i < 40; i++) /* up to ~8 s */
	{
		int st = fileXioDevctl(dev, MMCE_CMD_GET_STATUS, NULL, 0, NULL, 0);
		if (st >= 0 && (st & 1) == 0)
			break;
		if (st >= 0)
		{
			silent_polls = 0;
		}
		else
		{
			/* Firmware without GET_STATUS: PING works, GET_STATUS fails. */
			if (fileXioDevctl(dev, MMCE_CMD_PING, NULL, 0, NULL, 0) >= 0 &&
			    fileXioDevctl(dev, MMCE_CMD_GET_STATUS, NULL, 0, NULL, 0) < 0)
			{
				DelayThread(500 * 1000);
				break;
			}
			if (++silent_polls >= 25) /* ~5 s silent */
				break;
		}
		DelayThread(200 * 1000);
	}

	/* Settle mc0:/ or mc1:/ so the next open/mkdir sees the new VMC. */
	struct stat s;
	for (int i = 0; i < 15; i++)
	{
		if (stat(mc, &s) == 0)
			break;
		DelayThread(100 * 1000);
	}
}

bool ps2_mmce_set_gameid(int slot, const char *gameid)
{
	if (!gameid || !gameid[0] || (slot != 0 && slot != 1))
		return false;
	if (active_slot == slot && strcmp(active_gameid, gameid) == 0)
		return true;
	if (!ps2_mmce_present(slot))
		return false;

	/* If a different slot had a GameID active, reset it first. */
	if (active_slot >= 0 && active_slot != slot)
		ps2_mmce_reset(active_slot);

	char buf[64];
	snprintf(buf, sizeof(buf), "%s", gameid);
	int r = fileXioDevctl(mmce_dev(slot), MMCE_CMD_SET_GAMEID, buf, strlen(buf) + 1, NULL, 0);
	if (r < 0)
	{
		printf("MMCE: SET_GAMEID '%s' on %s failed (%d)\n", buf, mmce_dev(slot), r);
		return false;
	}

	printf("MMCE: SET_GAMEID '%s' on %s ok, waiting for VMC...\n", buf, mmce_dev(slot));
	mmce_wait_ready(slot);
	active_slot = slot;
	snprintf(active_gameid, sizeof(active_gameid), "%s", buf);
	return true;
}

bool ps2_mmce_reset(int slot)
{
	if (slot != 0 && slot != 1)
		return false;
	if (!ps2_mmce_present(slot))
	{
		if (active_slot == slot)
		{
			active_slot = -1;
			active_gameid[0] = 0;
		}
		return false;
	}

	int r = fileXioDevctl(mmce_dev(slot), MMCE_CMD_RESET, NULL, 0, NULL, 0);
	if (r < 0)
	{
		printf("MMCE: RESET on %s failed (%d)\n", mmce_dev(slot), r);
		return false;
	}

	printf("MMCE: RESET on %s ok, waiting for boot VMC...\n", mmce_dev(slot));
	mmce_wait_ready(slot);
	if (active_slot == slot)
	{
		active_slot = -1;
		active_gameid[0] = 0;
	}
	return true;
}

void ps2_mmce_reset_active(void)
{
	if (active_slot >= 0)
		ps2_mmce_reset(active_slot);
}

bool ps2_mmce_gameid_active(void)
{
	return active_slot >= 0;
}

int ps2_mmce_active_slot(void)
{
	return active_slot;
}

const char *ps2_mmce_active_gameid(void)
{
	return active_gameid;
}
