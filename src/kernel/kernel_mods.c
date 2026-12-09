/* Asset mods: whole-file overrides of the game folder (kernel_mods.h). */
#include "kernel_mods.h"

#include <stdio.h>
#include <string.h>

static char s_dir[512];
static char s_names[XBOX_MODS_MAX][128];
static int s_count;

/* A mod name is one folder inside the mods dir: no separators, no "..". */
static int name_ok(const char *s)
{
    return *s && !strchr(s, '/') && !strchr(s, '\\') && !strstr(s, "..");
}

int xbox_mods_init(const char *mods_dir)
{
    char path[640], line[256];
    FILE *f;

    s_count = 0;
    snprintf(s_dir, sizeof s_dir, "%s", mods_dir ? mods_dir : "");
    if (!s_dir[0])
        return 0;
    snprintf(path, sizeof path, "%s/load-order.txt", s_dir);
    if (!(f = fopen(path, "r")))
        return 0;
    while (s_count < XBOX_MODS_MAX && fgets(line, sizeof line, f)) {
        char *s = line, *e;
        while (*s == ' ' || *s == '\t')
            s++;
        e = s + strlen(s);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
            *--e = '\0';
        if (*s == '#' || !name_ok(s) || (size_t)(e - s) >= sizeof s_names[0])
            continue;
        snprintf(s_names[s_count++], sizeof s_names[0], "%s", s);
    }
    fclose(f);
    return s_count;
}

int xbox_mods_count(void)
{
    return s_count;
}

const char *xbox_mods_dir(void)
{
    return s_dir;
}

const char *xbox_mods_name(int i)
{
    return i >= 0 && i < s_count ? s_names[i] : NULL;
}

int xbox_mods_lookup(const char *rel, char *out, size_t out_size, int (*exists)(char *path))
{
    int i;
    if (!s_count || !rel || !*rel || strstr(rel, ".."))
        return 0;
    while (*rel == '/')
        rel++;
    for (i = s_count - 1; i >= 0; i--) {
        if ((size_t)snprintf(out, out_size, "%s/%s/%s", s_dir, s_names[i], rel) >= out_size)
            continue;
        if (exists(out))
            return i + 1;
    }
    return 0;
}
