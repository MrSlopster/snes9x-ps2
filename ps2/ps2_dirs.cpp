/* PS2 filesystem paths.
 *
 * Modern ps2sdk's newlib port maps POSIX file calls (fopen/stat/mkdir/
 * opendir) onto iomanX, so this file uses plain POSIX APIs over PS2 device
 * paths.
 *
 * Two places matter:
 *  - the ROM base: where ROMs are looked for first - <device>/snes9x on
 *    the device the ELF came from, else USB, memory card, host;
 *  - the data base: where ps2.cfg and the per-type subdirectories live.
 *    It has to be writable, which a device that can be read is not
 *    necessarily (USB writes have been seen to fail with I/O errors on
 *    real hardware): the ROM base if a file can be written there, else
 *    mc0:/snes9x, else mc1:/snes9x.
 * Battery saves (.srm) go next to the ROM when that folder is writable,
 * otherwise into <data base>/srm.
 *
 * NOTE: direct fileXio/fio calls fail to compile here on purpose
 * (iox_stat.h errors out when included outside ps2sdk's own libcglue). */

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

extern "C" {
#include <kernel.h>
}

#include "ps2_dirs.h"
#include "ps2_config.h"
#include "ps2_mmce.h"
#include "snes9x.h"
#include "memmap.h"

static char base_dir[256];         /* active data base */
static char default_base_dir[256]; /* auto-detected data base */
static char rom_base_dir[256];     /* ROM base */
static std::string save_dir;       /* .srm folder of the loaded ROM; empty: <data base>/srm */
static bool base_writable = false;
static bool default_base_writable = false;

/* Can a file be created, written and closed in this folder? */
static bool dir_writable(const char *dir)
{
	std::string path = std::string(dir) + "/_s9xw.tmp";
	FILE *f = fopen(path.c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite("w", 1, 1, f) == 1;
	ok = (fclose(f) == 0) && ok;
	remove(path.c_str());
	return ok;
}

/* Index order must match enum s9x_getdirtype in fscompat.h:
 * DEFAULT, HOME, ROMFILENAME, ROM, SRAM, SNAPSHOT, SCREENSHOT, SPC,
 * CHEAT, PATCH, BIOS, LOG, SAT, LAST. */
static const char *subdir_names[] = {
	"",		/* DEFAULT_DIR */
	"",		/* HOME_DIR */
	"",		/* ROMFILENAME_DIR */
	"roms",		/* ROM_DIR */
	"srm",		/* SRAM_DIR */
	"saves",	/* SNAPSHOT_DIR */
	"shots",	/* SCREENSHOT_DIR */
	"spc",		/* SPC_DIR */
	"cheats",	/* CHEAT_DIR */
	"patch",	/* PATCH_DIR */
	"bios",		/* BIOS_DIR */
	"log",		/* LOG_DIR */
	"",		/* SAT_DIR */
};

/* The device the ELF was launched from (argv[0] "mass:/...", "mc0:/...",
 * "host:...") is the most likely home of the user's ROMs: try it first. */
static const char *boot_candidate(const char *argv0)
{
	if (!argv0)
		return NULL;
	if (strncmp(argv0, "mass", 4) == 0)
		return "mass:/snes9x";
	if (strncmp(argv0, "mmce0:", 6) == 0)
		return "mmce0:/snes9x";
	if (strncmp(argv0, "mmce1:", 6) == 0)
		return "mmce1:/snes9x";
	if (strncmp(argv0, "mc0:", 4) == 0)
		return "mc0:/snes9x";
	if (strncmp(argv0, "mc1:", 4) == 0)
		return "mc1:/snes9x";
	if (strncmp(argv0, "host", 4) == 0)
		return "host:/snes9x";
	return NULL;
}

void ps2_dirs_ensure_subdirs(const char *dir)
{
	if (!dir || !dir[0])
		return;
	mkdir(dir, 0777); /* EEXIST is not an error */
	for (int j = 0; j <= SAT_DIR; j++)
	{
		if (subdir_names[j][0])
		{
			char path[300];
			snprintf(path, sizeof(path), "%s/%s", dir, subdir_names[j]);
			mkdir(path, 0777);
		}
	}
}

void ps2_dirs_init(const char *argv0)
{
	const char *candidates[] = {
		boot_candidate(argv0), "mass:/snes9x", "mmce0:/snes9x", "mmce1:/snes9x", "mc0:/snes9x", "host:/snes9x"
	};
	const int n_candidates = sizeof(candidates) / sizeof(candidates[0]);
	int i;

	base_dir[0] = 0;

	for (i = 0; i < n_candidates; i++)
	{
		if (!candidates[i])
			continue;

		/* Avoid probing mmceX: if no MMCE card responded to PING. */
		if (strncmp(candidates[i], "mmce0:", 6) == 0 && !ps2_mmce_present(0))
			continue;
		if (strncmp(candidates[i], "mmce1:", 6) == 0 && !ps2_mmce_present(1))
			continue;

		char probe[64];
		snprintf(probe, sizeof(probe), "%s", candidates[i]);
		char *slash = strrchr(probe, '/');
		*slash = 0; /* probe the mount root */

		struct stat st;
		if (stat(probe, &st) == 0)
		{
			strcpy(base_dir, candidates[i]);
			break;
		}
	}

	if (!base_dir[0])
		strcpy(base_dir, "mc0:/snes9x");
	strcpy(rom_base_dir, base_dir);

	mkdir(base_dir, 0777); /* EEXIST is not an error */
	base_writable = dir_writable(base_dir);
	if (!base_writable)
	{
		static const char *fallback[] = { "mc0:/snes9x", "mc1:/snes9x" };
		for (i = 0; i < 2 && !base_writable; i++)
		{
			if (!strcmp(fallback[i], rom_base_dir))
				continue;
			mkdir(fallback[i], 0777);
			if (dir_writable(fallback[i]))
			{
				strcpy(base_dir, fallback[i]);
				base_writable = true;
			}
		}
	}
	strcpy(default_base_dir, base_dir);
	default_base_writable = base_writable;
	printf("ROM base: %s, data base: %s (%s)\n", rom_base_dir, base_dir, base_writable ? "writable" : "NOT writable");

	ps2_dirs_ensure_subdirs(base_dir);
}

const char *ps2_base_dir(void)
{
	return base_dir;
}

const char *ps2_default_base_dir(void)
{
	return default_base_dir;
}

bool ps2_dirs_set_storage(int mode)
{
	if (mode == PS2_STORAGE_AUTO)
	{
		strcpy(base_dir, default_base_dir);
		base_writable = default_base_writable;
		ps2_dirs_ensure_subdirs(base_dir);
		printf("storage: Auto -> %s (%s)\n", base_dir, base_writable ? "writable" : "NOT writable");
		return true;
	}

	const char *target = (mode == PS2_STORAGE_MC1) ? "mc1:/snes9x" : "mc0:/snes9x";
	mkdir(target, 0777);
	if (!dir_writable(target))
	{
		printf("storage: %s is not writable\n", target);
		return false;
	}
	strcpy(base_dir, target);
	base_writable = true;
	ps2_dirs_ensure_subdirs(base_dir);
	printf("storage: Memory Card -> %s\n", base_dir);
	return true;
}

const char *ps2_rom_base_dir(void)
{
	return rom_base_dir;
}

bool ps2_base_writable(void)
{
	return base_writable;
}

static std::string rom_folder(void)
{
	size_t slash = Memory.ROMFilename.rfind('/');
	return slash != std::string::npos ? Memory.ROMFilename.substr(0, slash) : std::string(rom_base_dir);
}

static bool sram_last_saved_valid = false;

void ps2_dirs_rom_loaded(void)
{
	ps2_sram_flush();
	sram_last_saved_valid = false;
	if (ps2_cfg.save_storage != PS2_STORAGE_AUTO)
	{
		/* Memory card storage selected: keep all writable files under <base_dir>. */
		save_dir.clear();
	}
	else
	{
		std::string folder = rom_folder();
		save_dir = dir_writable(folder.c_str()) ? folder : std::string();
	}
	printf("saves for this ROM: %s\n", ps2_save_dir());
}

const char *ps2_save_dir(void)
{
	static std::string dir;
	dir = save_dir.empty() ? std::string(base_dir) + "/srm" : save_dir;
	return dir.c_str();
}

/* Battery saves are written to "<name>.sr~" first and only then put in
 * place of "<name>.srm" (ps2_sram_save), so that a reset or power cut in
 * the middle of a write cannot leave the game with a truncated save. */
static std::string sram_spare(const std::string &path)
{
	std::string spare = path;
	spare[spare.size() - 1] = '~';
	return spare;
}

static long file_size(const std::string &path)
{
	struct stat st;
	return stat(path.c_str(), &st) == 0 ? (long)st.st_size : -1;
}

/* Of a save and its spare copy, the one to load; empty if neither is
 * there. The spare is complete before the save itself is touched, so
 * whenever it is at least as long, it is the same save or a newer one;
 * a spare cut off in mid-write is shorter. */
static std::string sram_pick(const std::string &path)
{
	long size = file_size(path), spare_size = file_size(sram_spare(path));
	if (spare_size > 0 && spare_size >= size)
		return sram_spare(path);
	return size >= 0 ? path : std::string();
}

std::string ps2_sram_load_path(void)
{
	/* Where it would be saved; failing that, a copy next to the ROM (put
	 * there from a PC, say) on a device that cannot be written; failing
	 * that, <data base>/srm, where every save went before saves moved
	 * next to the ROM. */
	std::string path = S9xGetFilename(".srm", SRAM_DIR);
	std::string candidates[3] = { path, S9xGetFilename(".srm", ROMFILENAME_DIR),
				      std::string(base_dir) + "/srm/" + S9xBasenameNoExt(Memory.ROMFilename) + ".srm" };
	for (int i = 0; i < 3; i++)
	{
		std::string found = sram_pick(candidates[i]);
		if (!found.empty())
			return found;
	}
	return path;
}

/* Bytes of battery RAM that CMemory::SaveSRAM writes; 0: none. */
static int sram_bytes(void)
{
	if ((Settings.SuperFX && Memory.ROMType < 0x15) || (Settings.SA1 && Memory.ROMType == 0x34))
		return 0;
	int size = Memory.SRAMSize ? (1 << (Memory.SRAMSize + 3)) * 128 : 0;
	if (Memory.LoROM)
		size = size < 0x70000 ? size : 0x70000;
	else if (Memory.HiROM)
		size = size < 0x40000 ? size : 0x40000;
	return size;
}

/* Write the save file and read it back: the core's own writer does not
 * report a failed write. */
static bool sram_write(const std::string &path, int size)
{
	if (!Memory.SaveSRAM(path.c_str()))
		return false;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;
	bool same = true;
	uint8 buf[1024];
	for (int pos = 0; pos < size && same; pos += (int)sizeof(buf))
	{
		int n = size - pos < (int)sizeof(buf) ? size - pos : (int)sizeof(buf);
		same = fread(buf, 1, n, f) == (size_t)n && !memcmp(buf, Memory.SRAM + pos, n);
	}
	fclose(f);
	return same;
}

bool ps2_sram_save(int *err)
{
	ps2_sram_flush();
	*err = 0;
	int size = sram_bytes();
	std::string path = S9xGetFilename(".srm", SRAM_DIR), spare = sram_spare(path);
	if (!size)
	{
		/* (no battery RAM of the cartridge's own; the core may still
		 * have a sub-cartridge's to write) */
		Memory.SaveSRAM(path.c_str());
		return true;
	}
	errno = 0;
	if (!sram_write(spare, size))
	{
		/* The save in place is untouched. */
		*err = errno;
		remove(spare.c_str());
		return false;
	}

	remove(path.c_str());
	if (rename(spare.c_str(), path.c_str()) == 0 && file_size(path) == size)
	{
		ps2_sram_mark_clean();
		return true;
	}

	/* No rename on this device: write in place. The spare stays until
	 * that has worked, and is what gets loaded if it has not. */
	errno = 0;
	if (!sram_write(path, size))
	{
		*err = errno;
		return false;
	}
	remove(spare.c_str());
	ps2_sram_mark_clean();
	return true;
}

/* ---- background SRAM autosave thread -------------------------------- */

#define SRAM_ASYNC_MAX 0x40000

static uint8 sram_snap[SRAM_ASYNC_MAX];
static uint8 sram_last_saved[SRAM_ASYNC_MAX];
static int sram_last_saved_size = 0;

static char sram_async_path[512];
static char sram_async_spare[512];
static int sram_async_size = 0;

static volatile int sram_busy = 0;
static volatile int sram_done_flag = 0;
static volatile int sram_done_err = 0;
static int sram_start_sema = -1;
static int sram_tid = -1;
static int sram_prio = 1;
static unsigned char sram_stack[16 * 1024] __attribute__((aligned(16)));

static bool sram_write_raw(const char *path, const uint8 *data, int size)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return false;
	int off = 0;
	while (off < size)
	{
		int n = write(fd, data + off, size - off);
		if (n <= 0)
		{
			close(fd);
			return false;
		}
		off += n;
	}
	if (close(fd) != 0)
		return false;

	fd = open(path, O_RDONLY, 0);
	if (fd < 0)
		return false;
	uint8 buf[1024];
	bool same = true;
	for (int pos = 0; pos < size && same; pos += (int)sizeof(buf))
	{
		int want = size - pos < (int)sizeof(buf) ? size - pos : (int)sizeof(buf);
		int got = 0;
		while (got < want)
		{
			int n = read(fd, buf + got, want - got);
			if (n <= 0)
			{
				same = false;
				break;
			}
			got += n;
		}
		if (same && memcmp(buf, data + pos, want) != 0)
			same = false;
	}
	close(fd);
	return same;
}

static void sram_bg_thread(void *)
{
	for (;;)
	{
		WaitSema(sram_start_sema);
		int err = 0;
		bool ok = false;
		if (!sram_write_raw(sram_async_spare, sram_snap, sram_async_size))
		{
			err = EIO;
			remove(sram_async_spare);
		}
		else
		{
			remove(sram_async_path);
			struct stat st;
			if (rename(sram_async_spare, sram_async_path) == 0 &&
			    stat(sram_async_path, &st) == 0 && (int)st.st_size == sram_async_size)
			{
				ok = true;
			}
			else if (sram_write_raw(sram_async_path, sram_snap, sram_async_size))
			{
				remove(sram_async_spare);
				ok = true;
			}
			else
			{
				err = EIO;
			}
		}
		if (ok)
		{
			memcpy(sram_last_saved, sram_snap, sram_async_size);
			sram_last_saved_size = sram_async_size;
			sram_last_saved_valid = true;
		}
		sram_done_err = ok ? 0 : err;
		sram_done_flag = 1;
		sram_busy = 0;
	}
}

static bool sram_bg_init(void)
{
	if (sram_tid >= 0)
		return true;
	ee_thread_status_t st;
	if (ReferThreadStatus(GetThreadId(), &st) >= 0)
		sram_prio = st.current_priority;
	ee_sema_t sem;
	memset(&sem, 0, sizeof(sem));
	sem.init_count = 0;
	sem.max_count = 1;
	sram_start_sema = CreateSema(&sem);
	if (sram_start_sema < 0)
		return false;
	extern void *_gp;
	ee_thread_t th;
	memset(&th, 0, sizeof(th));
	th.func = (void *)sram_bg_thread;
	th.stack = sram_stack;
	th.stack_size = sizeof(sram_stack);
	th.gp_reg = &_gp;
	th.initial_priority = sram_prio;
	sram_tid = CreateThread(&th);
	if (sram_tid < 0)
		return false;
	StartThread(sram_tid, NULL);
	return true;
}

void ps2_sram_mark_clean(void)
{
	int size = sram_bytes();
	if (size > 0 && size <= SRAM_ASYNC_MAX)
	{
		memcpy(sram_last_saved, Memory.SRAM, size);
		sram_last_saved_size = size;
		sram_last_saved_valid = true;
	}
	else
	{
		sram_last_saved_valid = false;
	}
}

bool ps2_sram_save_async(void)
{
	int size = sram_bytes();
	if (size <= 0 || size > SRAM_ASYNC_MAX || (Multi.cartType && Multi.sramSizeB))
	{
		int err;
		ps2_sram_save(&err);
		return false;
	}
	if (sram_last_saved_valid && sram_last_saved_size == size &&
	    memcmp(Memory.SRAM, sram_last_saved, size) == 0)
		return false;
	if (sram_busy)
	{
		/* Retry once the in-flight USB/MC write completes. */
		CPU.SRAMModified = TRUE;
		CPU.AutoSaveTimer = Settings.AutoSaveDelay;
		return false;
	}
	if (!sram_bg_init())
	{
		int err;
		ps2_sram_save(&err);
		return false;
	}
	std::string path = S9xGetFilename(".srm", SRAM_DIR), spare = sram_spare(path);
	if (path.size() >= sizeof(sram_async_path) || spare.size() >= sizeof(sram_async_spare))
	{
		int err;
		ps2_sram_save(&err);
		return false;
	}
	memcpy(sram_snap, Memory.SRAM, size);
	sram_async_size = size;
	strcpy(sram_async_path, path.c_str());
	strcpy(sram_async_spare, spare.c_str());
	sram_done_flag = 0;
	sram_busy = 1;
	SignalSema(sram_start_sema);
	RotateThreadReadyQueue(sram_prio);
	return true;
}

int ps2_sram_poll(int *err)
{
	if (sram_busy)
		RotateThreadReadyQueue(sram_prio);
	if (sram_done_flag)
	{
		sram_done_flag = 0;
		if (err)
			*err = sram_done_err;
		return 1;
	}
	return 0;
}

void ps2_sram_flush(void)
{
	while (sram_busy)
		RotateThreadReadyQueue(sram_prio);
}

static const char *rom_exts[] = { ".sfc", ".smc", ".zip", ".jma", ".bin", ".fig", ".swc", NULL };

static int has_ext(const char *name, const char *ext)
{
	size_t ln = strlen(name);
	size_t le = strlen(ext);
	return ln > le && strcasecmp(name + ln - le, ext) == 0;
}

const char *ps2_find_rom(void)
{
	static char found[300];
	std::string roms = std::string(rom_base_dir) + "/roms";

	DIR *d = opendir(roms.c_str());
	if (!d)
	{
		printf("roms dir not found under %s\n", rom_base_dir);
		return NULL;
	}

	/* Priority: one pass per extension, first hit wins. */
	for (int e = 0; rom_exts[e]; e++)
	{
		struct dirent *ent;
		while ((ent = readdir(d)) != NULL)
		{
			if (has_ext(ent->d_name, rom_exts[e]))
			{
				snprintf(found, sizeof(found), "%s/%s", roms.c_str(), ent->d_name);
				closedir(d);
				return found;
			}
		}
		rewinddir(d);
	}

	closedir(d);
	return NULL;
}

/* ===== snes9x port hooks ===== */

/* 1.63: S9xGetDirectory / S9xGetFilenameInc are std::string (fscompat.h);
 * both S9xGetFilename overloads live in fscompat.cpp. */
std::string S9xGetDirectory(enum s9x_getdirtype t)
{
	if (t == ROMFILENAME_DIR)
	{
		/* Memory.ROMFilename is a std::string in 1.63. */
		size_t slash = Memory.ROMFilename.rfind('/');
		if (slash != std::string::npos)
			return Memory.ROMFilename.substr(0, slash);
		return rom_base_dir;
	}

	if (t == SRAM_DIR)
		return ps2_save_dir();

	if (subdir_names[t][0])
		return std::string(base_dir) + "/" + subdir_names[t];

	return base_dir;
}

std::string S9xGetFilenameInc(std::string ext, enum s9x_getdirtype t)
{
	std::string base = S9xGetFilename(ext, t);
	const char *p = base.c_str();

	/* Insert ".<i>" before the existing extension. */
	char dirpart[384], extpart[128];
	dirpart[0] = 0;
	extpart[0] = 0;
	strncpy(dirpart, p, sizeof(dirpart) - 1);
	dirpart[sizeof(dirpart) - 1] = 0;
	char *dot = strrchr(dirpart, '.');
	if (dot)
	{
		strcpy(extpart, dot);
		*dot = 0;
	}

	for (int i = 0; i < 1000; i++)
	{
		char candidate[512];
		snprintf(candidate, sizeof(candidate), "%s.%d%s", dirpart, i, extpart);
		struct stat st;
		if (stat(candidate, &st) != 0)
			return std::string(candidate);
	}

	return std::string(p);
}

/* Snapshot streams: plain FILE streams via the core's Stream classes
 * (mirrors unix/unix.cpp; 1.63 snapshots are uncompressed). */
bool8 S9xOpenSnapshotFile(const char *filename, bool8 read_only, STREAM *file)
{
	if (read_only)
	{
		if ((*file = OPEN_STREAM(filename, "rb")))
			return true;
	}
	else
	{
		if ((*file = OPEN_STREAM(filename, "wb")))
			return true;
	}

	fprintf(stderr, "Couldn't open snapshot file: %s\n", filename);
	return false;
}

void S9xCloseSnapshotFile(STREAM file)
{
	CLOSE_STREAM(file);
}
