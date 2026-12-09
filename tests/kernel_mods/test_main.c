/* kernel_mods: load order, name checks and lookup order. */
#include "kernel_mods.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0755)
#endif

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static char root[256];

static void put(const char *rel, const char *text)
{
    char p[512];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", root, rel);
    f = fopen(p, "wb");
    if (!f) { perror(p); exit(2); }
    fputs(text, f);
    fclose(f);
}

static void dir(const char *rel)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    MKDIR(p);
}

static int file_exists(char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* Stands in for a case-insensitive lookup: the files on "disk" are lower case. */
static int lower_then_exists(char *path)
{
    char *base = strrchr(path, '/');
    for (char *p = base ? base : path; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    return file_exists(path);
}

int main(void)
{
    char out[512];
    const char *tmp = getenv("TMPDIR");
    snprintf(root, sizeof root, "%s/kernel_mods_test_%d", tmp && *tmp ? tmp : "/tmp", (int)(size_t)&out % 100000);
    MKDIR(root);
    dir("a"); dir("a/data"); dir("b"); dir("b/data");
    put("a/data/both.big", "a");
    put("a/data/only_a.big", "a");
    put("b/data/both.big", "b");
    put("b/data/upper.big", "b");
    put("load-order.txt", "# comment\r\n\r\n  a  \r\n../escape\r\nx/y\r\nb\r\n");

    CHECK(xbox_mods_init(root) == 2);
    CHECK(xbox_mods_count() == 2);
    CHECK(strcmp(xbox_mods_dir(), root) == 0);
    CHECK(strcmp(xbox_mods_name(0), "a") == 0);
    CHECK(strcmp(xbox_mods_name(1), "b") == 0);
    CHECK(xbox_mods_name(2) == NULL);

    CHECK(xbox_mods_lookup("data/both.big", out, sizeof out, file_exists) == 2);   /* later line wins */
    CHECK(strstr(out, "/b/data/both.big") != NULL);
    CHECK(xbox_mods_lookup("data/only_a.big", out, sizeof out, file_exists) == 1);
    CHECK(xbox_mods_lookup("/data/only_a.big", out, sizeof out, file_exists) == 1);
    CHECK(xbox_mods_lookup("data/none.big", out, sizeof out, file_exists) == 0);
    CHECK(xbox_mods_lookup("data/../load-order.txt", out, sizeof out, file_exists) == 0);
    CHECK(xbox_mods_lookup("data/UPPER.BIG", out, sizeof out, lower_then_exists) == 2);

    CHECK(xbox_mods_init(NULL) == 0);
    CHECK(xbox_mods_lookup("data/both.big", out, sizeof out, file_exists) == 0);
    {
        char missing[300];
        snprintf(missing, sizeof missing, "%s/nope", root);
        CHECK(xbox_mods_init(missing) == 0);
    }
    if (!fails)
        printf("kernel_mods: all checks passed\n");
    return fails != 0;
}
