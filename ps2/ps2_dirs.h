#pragma once
/* PS2 filesystem paths for Snes9x: base dir selection (boot device, then
 * USB -> MC0 -> host),
 * snes9x subdirectory creation, and first-ROM discovery. */

/* argv0: the ELF path the loader passed (may be NULL). */
void ps2_dirs_init(const char *argv0);
/* Where ps2.cfg and the data subdirectories are: a writable place (see
 * ps2_dirs.cpp), which may be the memory card when the boot device cannot
 * be written. */
const char *ps2_base_dir(void);
const char *ps2_default_base_dir(void);
bool ps2_base_writable(void);
/* Switch writable storage target (PS2_STORAGE_AUTO / MC0 / MC1).
 * Returns false if the requested memory card is missing or not writable. */
bool ps2_dirs_set_storage(int mode);
/* Ensure base dir and all Snes9x subdirectories exist on dir. */
void ps2_dirs_ensure_subdirs(const char *dir);
/* Where ROMs are looked for first (<device the ELF came from>/snes9x). */
const char *ps2_rom_base_dir(void);

/* After a ROM is loaded: decide where its battery save goes - next to
 * the ROM if that folder can be written, else <base>/srm. */
void ps2_dirs_rom_loaded(void);
const char *ps2_save_dir(void);
#ifdef __cplusplus
#include <string>
/* The .srm to load: the save location, else a copy next to the ROM. */
std::string ps2_sram_load_path(void);
#endif
/* Write the battery save; the old one stays valid until the new one is
 * complete. False (with errno in *err) if it could not be written. */
bool ps2_sram_save(int *err);
/* Asynchronous battery save for S9xAutoSaveSRAM(): snapshots SRAM and writes
 * on a background EE thread so USB/MC I/O never stalls emulation. */
void ps2_sram_mark_clean(void);
bool ps2_sram_save_async(void);
/* Yield to the background saver when active; returns 1 once a save finishes
 * (with *err == 0 on success, else errno), 0 otherwise. */
int ps2_sram_poll(int *err);
/* Wait for any in-flight background SRAM save to finish. */
void ps2_sram_flush(void);

/* Search the roms dir for a loadable ROM in priority order; NULL when none. */
const char *ps2_find_rom(void);
