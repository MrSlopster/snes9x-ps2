/* Port settings: defaults, load/save as key=value text, core hookup. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snes9x.h"
#include "apu.h"

#include "ps2_config.h"
#include "ps2_dirs.h"
#include "ps2_mmce.h"
#include "ps2_video.h"
#include "ps2_prof.h"
#include "ps2_idle.h"
#include "ps2_gs.h"
#include "ps2_jit.h"
#include "ps2_smp_jit.h"

Ps2Config ps2_cfg;
int ps2_bench_frames = 0;
bool ps2_bench_mode = false;

static bool config_deferred = false;

static std::string config_path(void)
{
	return std::string(ps2_base_dir()) + "/ps2.cfg";
}

static int clamp(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

void ps2_config_defaults(void)
{
	ps2_cfg.video_mode = PS2_VIDEO_AUTO;
	ps2_cfg.filter = PS2_FILTER_SMOOTH;
	ps2_cfg.frameskip = PS2_FRAMESKIP_AUTO;
	ps2_cfg.overlay = PS2_OVERLAY_OFF;
	/* Falls back to the accurate path where the IOP module is missing. */
	ps2_cfg.sound = PS2_SOUND_FAST;
	ps2_cfg.netlog = false;
	ps2_cfg.renderer = PS2_RENDERER_GS;
	ps2_cfg.save_storage = PS2_STORAGE_AUTO;
	ps2_cfg.mmce_gameid = PS2_MMCE_GAMEID_OFF;
	ps2_cfg.gs_compare = false;
	ps2_cfg.idle_skip = true;
	ps2_cfg.dump_frames = false;
	ps2_jit_enabled = 1;
	ps2_smp_jit_enabled = 1;
	ps2_gs_defer = 1;
	ps2_cfg.netlog_host.clear();
	ps2_cfg.last_dir.clear();
	ps2_cfg.show_recent = false;
	ps2_cfg.recent_roms.clear();
	ps2_bench_frames = 0;
	ps2_bench_mode = false;
}

void ps2_config_add_recent(const std::string &path)
{
	if (path.empty())
		return;
	for (size_t i = 0; i < ps2_cfg.recent_roms.size(); )
	{
		if (ps2_cfg.recent_roms[i] == path)
			ps2_cfg.recent_roms.erase(ps2_cfg.recent_roms.begin() + i);
		else
			i++;
	}
	ps2_cfg.recent_roms.insert(ps2_cfg.recent_roms.begin(), path);
	if (ps2_cfg.recent_roms.size() > PS2_RECENT_MAX)
		ps2_cfg.recent_roms.resize(PS2_RECENT_MAX);
}

bool ps2_config_set_kv(const char *key, const char *val)
{
	int n = atoi(val);
	if (!strcmp(key, "video_mode"))
		ps2_cfg.video_mode = clamp(n, 0, PS2_VIDEO_MODE_COUNT - 1);
	else if (!strcmp(key, "filter"))
		ps2_cfg.filter = clamp(n, 0, PS2_FILTER_COUNT - 1);
	else if (!strcmp(key, "frameskip"))
		ps2_cfg.frameskip = clamp(n, PS2_FRAMESKIP_AUTO, 4);
	else if (!strcmp(key, "show_fps")) /* 0 off, 1 FPS, 2 profiler, 3 +PMC */
		ps2_cfg.overlay = clamp(n, 0, PS2_OVERLAY_COUNT - 1);
	else if (!strcmp(key, "sound"))
		ps2_cfg.sound = (n >= 0 && n < PS2_SOUND_COUNT) ? n : PS2_SOUND_ACCURATE;
	else if (!strcmp(key, "renderer"))
		ps2_cfg.renderer = (n >= 0 && n < PS2_RENDERER_COUNT) ? n : PS2_RENDERER_SOFTWARE;
	else if (!strcmp(key, "save_storage"))
		ps2_cfg.save_storage = clamp(n, 0, PS2_STORAGE_COUNT - 1);
	else if (!strcmp(key, "mmce_gameid"))
		ps2_cfg.mmce_gameid = clamp(n, 0, PS2_MMCE_GAMEID_COUNT - 1);
	else if (!strcmp(key, "gs_compare"))
		ps2_cfg.gs_compare = n != 0;
	else if (!strcmp(key, "gs_defer"))
		ps2_gs_defer = n != 0;
	else if (!strcmp(key, "gs_crc"))
		ps2_gs_crc = n != 0;
	else if (!strcmp(key, "gs_dump"))
		ps2_gs_dump = n;
	else if (!strcmp(key, "psamp_all"))
		ps2_prof_sample_all = n != 0;
	else if (!strcmp(key, "dump_frames"))
		ps2_cfg.dump_frames = n != 0;
	else if (!strcmp(key, "idle_skip"))
		ps2_cfg.idle_skip = n != 0;
	else if (!strcmp(key, "jit"))
		ps2_jit_enabled = n != 0;
	else if (!strcmp(key, "smp_jit"))
		ps2_smp_jit_enabled = n != 0;
	else if (!strcmp(key, "bench_frames"))
		ps2_bench_frames = n > 0 ? n : 0;
	else if (!strcmp(key, "bench"))
		ps2_bench_mode = n != 0;
	else if (!strcmp(key, "netlog"))
		ps2_cfg.netlog = n != 0;
	else if (!strcmp(key, "netlog_host"))
		ps2_cfg.netlog_host = val;
	else if (!strcmp(key, "last_dir"))
		ps2_cfg.last_dir = val;
	else if (!strcmp(key, "show_recent"))
		ps2_cfg.show_recent = n != 0;
	else if (!strcmp(key, "recent_rom"))
	{
		if (val[0] && ps2_cfg.recent_roms.size() < PS2_RECENT_MAX)
		{
			bool dup = false;
			for (size_t i = 0; i < ps2_cfg.recent_roms.size(); i++)
				if (ps2_cfg.recent_roms[i] == val)
					dup = true;
			if (!dup)
				ps2_cfg.recent_roms.push_back(val);
		}
	}
	else
		return false;
	return true;
}

static bool load_config_file(const std::string &path)
{
	FILE *f = fopen(path.c_str(), "r");
	if (!f)
		return false;

	char line[512];
	while (fgets(line, sizeof(line), f))
	{
		line[strcspn(line, "\r\n")] = 0;
		char *eq = strchr(line, '=');
		if (!eq || line[0] == '#')
			continue;
		*eq = 0;
		ps2_config_set_kv(line, eq + 1);
	}
	fclose(f);
	printf("config: loaded %s\n", path.c_str());
	return true;
}

static bool write_config_file(const std::string &path)
{
	FILE *f = fopen(path.c_str(), "w");
	if (!f)
		return false;

	fprintf(f, "# Snes9x PS2 settings\n");
	fprintf(f, "video_mode=%d\n", ps2_cfg.video_mode);
	fprintf(f, "filter=%d\n", ps2_cfg.filter);
	fprintf(f, "frameskip=%d\n", ps2_cfg.frameskip);
	fprintf(f, "show_fps=%d\n", ps2_cfg.overlay);
	fprintf(f, "sound=%d\n", ps2_cfg.sound);
	fprintf(f, "renderer=%d\n", ps2_cfg.renderer);
	fprintf(f, "save_storage=%d\n", ps2_cfg.save_storage);
	fprintf(f, "mmce_gameid=%d\n", ps2_cfg.mmce_gameid);
	fprintf(f, "gs_defer=%d\n", ps2_gs_defer ? 1 : 0);
	fprintf(f, "jit=%d\n", ps2_jit_enabled ? 1 : 0);
	fprintf(f, "smp_jit=%d\n", ps2_smp_jit_enabled ? 1 : 0);
	fprintf(f, "idle_skip=%d\n", ps2_cfg.idle_skip ? 1 : 0);
	fprintf(f, "netlog=%d\n", ps2_cfg.netlog ? 1 : 0);
	fprintf(f, "netlog_host=%s\n", ps2_cfg.netlog_host.c_str());
	fprintf(f, "last_dir=%s\n", ps2_cfg.last_dir.c_str());
	fprintf(f, "show_recent=%d\n", ps2_cfg.show_recent ? 1 : 0);
	for (size_t i = 0; i < ps2_cfg.recent_roms.size(); i++)
		fprintf(f, "recent_rom=%s\n", ps2_cfg.recent_roms[i].c_str());
	/* Debug switches, set by hand: kept if they were there. */
	if (ps2_cfg.gs_compare)
		fprintf(f, "gs_compare=1\n");
	if (ps2_cfg.dump_frames)
		fprintf(f, "dump_frames=1\n");
	if (ps2_prof_sample_all)
		fprintf(f, "psamp_all=1\n");
	fclose(f);
	return true;
}

void ps2_config_load(void)
{
	ps2_config_defaults();
	config_deferred = false;

	std::string loaded_from;
	std::string def_path = std::string(ps2_default_base_dir()) + "/ps2.cfg";
	if (load_config_file(def_path))
		loaded_from = def_path;
	else if (load_config_file("mc0:/snes9x/ps2.cfg"))
		loaded_from = "mc0:/snes9x/ps2.cfg";
	else if (load_config_file("mc1:/snes9x/ps2.cfg"))
		loaded_from = "mc1:/snes9x/ps2.cfg";
	else
		return;

	if (ps2_cfg.save_storage != PS2_STORAGE_AUTO)
	{
		int slot = (ps2_cfg.save_storage == PS2_STORAGE_MC1) ? 1 : 0;
		if (ps2_cfg.mmce_gameid == PS2_MMCE_GAMEID_APP)
			ps2_mmce_set_gameid(slot, "SNES9X");

		if (ps2_dirs_set_storage(ps2_cfg.save_storage))
		{
			std::string active_path = config_path();
			if (active_path != loaded_from)
			{
				/* Authoritative config lives on the selected memory card. */
				int keep_storage = ps2_cfg.save_storage;
				int keep_gid = ps2_cfg.mmce_gameid;
				if (load_config_file(active_path))
				{
					/* Preserve the requested MC target if the MC copy predates it. */
					if (ps2_cfg.save_storage == PS2_STORAGE_AUTO)
						ps2_cfg.save_storage = keep_storage;
					if (keep_gid == PS2_MMCE_GAMEID_APP && ps2_cfg.mmce_gameid == PS2_MMCE_GAMEID_OFF)
						ps2_cfg.mmce_gameid = keep_gid;
				}
			}
		}
		else
		{
			printf("config: requested MC slot unavailable, staying on %s\n", ps2_base_dir());
		}
	}
}

bool ps2_config_save(void)
{
	/* While a per-ROM MMCE VMC is mounted, mcX: does not hold the boot
	 * ps2.cfg; defer the write until the boot VMC is restored. */
	if (ps2_cfg.mmce_gameid == PS2_MMCE_GAMEID_PER_ROM && ps2_mmce_gameid_active())
	{
		config_deferred = true;
		return true;
	}

	std::string active = config_path();
	if (!write_config_file(active))
	{
		printf("config: cannot write %s\n", active.c_str());
		return false;
	}
	config_deferred = false;

	/* Keep a bootstrap copy on the default boot device when saving to MC so
	 * the next cold boot immediately redirects to the selected MC / App VMC. */
	if (ps2_cfg.save_storage != PS2_STORAGE_AUTO)
	{
		std::string def_path = std::string(ps2_default_base_dir()) + "/ps2.cfg";
		if (def_path != active)
			write_config_file(def_path);
	}
	return true;
}

void ps2_config_flush_deferred(void)
{
	if (config_deferred)
		ps2_config_save();
}

void ps2_config_apply_core(void)
{
	/* S9xSyncSpeed renders 1 of every SkipFrames frames (unix semantics);
	 * "skip N" therefore means SkipFrames = N + 1. */
	Settings.SkipFrames = ps2_cfg.frameskip == PS2_FRAMESKIP_AUTO
				      ? AUTO_FRAMERATE
				      : (uint32)(ps2_cfg.frameskip + 1);
	/* Profiler mode shows its own fps line; the core counter would also
	 * draw into the frame and spoil the A/B frame fingerprints. */
	Settings.DisplayFrameRate = ps2_cfg.overlay == PS2_OVERLAY_FPS ? TRUE : FALSE;
	ps2_prof_enabled = ps2_cfg.overlay >= PS2_OVERLAY_PROFILER;
	ps2_prof_pmc = ps2_cfg.overlay == PS2_OVERLAY_PROFILER_PMC;
	/* Only the accurate path produces samples (and paces by them). */
	Settings.Mute = ps2_cfg.sound == PS2_SOUND_ACCURATE ? FALSE : TRUE;
	ps2_idle_enabled = ps2_cfg.idle_skip ? 1 : 0;
}
