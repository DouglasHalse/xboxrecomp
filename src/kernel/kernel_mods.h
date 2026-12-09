/*
 * Asset mods: whole-file overrides of the game folder.
 *
 * <mods dir>/load-order.txt lists the enabled mods, one folder name per line
 * (blank lines and lines starting with '#' are skipped); a later line wins
 * over an earlier one. Each mod folder mirrors the game folder, so
 * mods/<name>/data/x.big replaces game/data/x.big. Mods are only read.
 */
#ifndef XBOX_KERNEL_MODS_H
#define XBOX_KERNEL_MODS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_MODS_MAX 64

/* Reads <mods_dir>/load-order.txt. Returns the number of mods enabled (0 when
 * the folder or the file is missing). Calling it again starts over. */
int xbox_mods_init(const char *mods_dir);

int xbox_mods_count(void);
const char *xbox_mods_dir(void);        /* the folder given to xbox_mods_init */
const char *xbox_mods_name(int i);      /* in load order, 0 = lowest priority */

/* rel: a path relative to the game folder, '/' separators. Tries each enabled
 * mod, last first. exists() gets a candidate host path, may fix its letter case
 * in place, and returns nonzero when that file is there. On a hit the host
 * path is in out and the return value is the mod's index + 1; 0 = no mod has it. */
int xbox_mods_lookup(const char *rel, char *out, size_t out_size, int (*exists)(char *path));

#ifdef __cplusplus
}
#endif

#endif
