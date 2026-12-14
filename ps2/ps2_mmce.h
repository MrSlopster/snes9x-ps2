#pragma once
/* MMCE (SD2PSX / MemCard PRO2 / PSxMemCard Gen2) helper:
 * slot presence probing and GameID virtual memory card switching via
 * mmceman.irx devctl commands. */

/* True if an MMCE device responds to PING in memory card slot 0 or 1. */
bool ps2_mmce_present(int slot);

/* Switch the MMCE device in slot (0 or 1) to the VMC for gameid and wait
 * for the card to finish swapping. No-op (returns true) if already on the
 * same slot and gameid. Returns false if no MMCE device is in that slot
 * or the command failed. */
bool ps2_mmce_set_gameid(int slot, const char *gameid);

/* Reset the MMCE device in slot (0 or 1) back to its default/boot VMC
 * and wait for it to settle. */
bool ps2_mmce_reset(int slot);

/* Reset whichever slot currently has an active GameID, if any. */
void ps2_mmce_reset_active(void);

/* True while a GameID VMC is mounted on the active slot. */
bool ps2_mmce_gameid_active(void);
int ps2_mmce_active_slot(void);
const char *ps2_mmce_active_gameid(void);
