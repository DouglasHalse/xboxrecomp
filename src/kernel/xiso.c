/*
 * xiso.c - read-only XDVDFS (Xbox disc) image reader. See xiso.h.
 *
 * Written from the format. Little-endian, 2048-byte sectors:
 *   - sector 32 of the game partition is the volume descriptor: the magic
 *     "MICROSOFT*XBOX*MEDIA", the root directory's sector (u32 at 0x14) and
 *     size in bytes (u32 at 0x18); the magic again at 0x7EC.
 *   - a directory is a binary search tree in a flat table. Entry: left u16,
 *     right u16 (dwords from the table start, 0 = none), start sector u32,
 *     size u32, attributes u8 (0x10 = directory), name length u8, name.
 *     Entries are 4-byte aligned; a slot whose left field is 0xFFFF is
 *     padding (an entry never crosses a sector).
 * The whole tree is indexed once at open (a disc has a few thousand files),
 * children sorted by name, so lookups and enumeration never touch the image.
 * Names from the image are data: separators, ':' and "."/".." are refused.
 */
#include "xiso.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XISO_SECTOR 2048u
#define XISO_ATTR_DIR 0x10
static const char k_magic[20] = { 'M','I','C','R','O','S','O','F','T','*',
                                  'X','B','O','X','*','M','E','D','I','A' };

/* Byte offsets of the game partition: XISO (0), rebuilt images, XGD2,
 * a redump of an original-Xbox disc (0x18300000), XGD3. */
static const uint64_t k_bases[] = {
    0x00000000ull, 0x0000FD90ull, 0x00002080ull, 0x00030600ull,
    0x0FD90000ull, 0x18300000ull, 0x1FB20000ull,
};

#if defined(_WIN32)

xiso *xiso_open(const char *path, char *why, size_t why_size)
{
    (void)path;
    if (why && why_size)
        snprintf(why, why_size, "disc images are not supported on Windows yet; use the extracted folder");
    return NULL;
}
void xiso_close(xiso *x) { (void)x; }
uint64_t xiso_partition_base(const xiso *x) { (void)x; return 0; }
int xiso_file_count(const xiso *x) { (void)x; return 0; }
int xiso_find(const xiso *x, const char *p, xiso_entry *o) { (void)x; (void)p; (void)o; return 0; }
const char *xiso_child(const xiso *x, int d, int k, xiso_entry *o) { (void)x; (void)d; (void)k; (void)o; return NULL; }
long long xiso_pread(const xiso *x, const xiso_entry *e, void *b, size_t l, uint64_t p)
{ (void)x; (void)e; (void)b; (void)l; (void)p; return -1; }
void *xiso_read_all(const xiso *x, const char *p, size_t *s) { (void)x; (void)p; (void)s; return NULL; }
const char *xiso_path(const xiso *x) { (void)x; return ""; }
int xbox_XisoMount(const char *path) { (void)path; return 0; }
xiso *xbox_XisoMounted(void) { return NULL; }
int xbox_XisoLookup(const char *h, xiso_entry *o) { (void)h; (void)o; return 0; }

#else

#include <fcntl.h>
#include <unistd.h>
#include <strings.h>
#include <sys/stat.h>
#include <pthread.h>

typedef struct {
    char    *name;
    uint64_t offset;      /* absolute byte offset in the file */
    uint64_t size;
    int      is_dir;
    int      first;       /* first child node (directories) */
    int      count;       /* number of children */
} xnode;

struct xiso {
    int      fd;
    uint64_t file_size;
    uint64_t base;
    xnode   *nodes;
    int      n, cap;
    int      files;
    char    *path;
};

static int read_at(int fd, void *buf, size_t len, uint64_t off)
{
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(fd, (char *)buf + done, len - done, (off_t)(off + done));
        if (r <= 0)
            return 0;
        done += (size_t)r;
    }
    return 1;
}

static int has_descriptor(int fd, uint64_t file_size, uint64_t base)
{
    unsigned char d[XISO_SECTOR];
    uint64_t off = base + 32ull * XISO_SECTOR;
    if (off + XISO_SECTOR > file_size || !read_at(fd, d, sizeof d, off))
        return 0;
    return memcmp(d, k_magic, 20) == 0 && memcmp(d + 0x7EC, k_magic, 20) == 0;
}

static int add_node(xiso *x)
{
    if (x->n == x->cap) {
        int nc = x->cap ? x->cap * 2 : 1024;
        xnode *nn;
        if (nc > 4 * 1024 * 1024)
            return -1;
        nn = (xnode *)realloc(x->nodes, (size_t)nc * sizeof *nn);
        if (!nn)
            return -1;
        x->nodes = nn;
        x->cap = nc;
    }
    memset(&x->nodes[x->n], 0, sizeof x->nodes[0]);
    return x->n++;
}

static int safe_name(const char *s, int n)
{
    int i;
    if (n <= 0 || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'))
        return 0;
    for (i = 0; i < n; i++)
        if (s[i] == '/' || s[i] == '\\' || s[i] == ':' || s[i] == '\0')
            return 0;
    return 1;
}

static const xiso *s_sort_ctx;
static int cmp_nodes(const void *a, const void *b)
{
    return strcasecmp(s_sort_ctx->nodes[*(const int *)a].name,
                      s_sort_ctx->nodes[*(const int *)b].name);
}

/* Reads directory node `d`'s table and appends its children (sorted). */
static int index_dir(xiso *x, int d, char *why, size_t why_size)
{
    uint64_t size = x->nodes[d].size, off = x->nodes[d].offset;
    unsigned char *t, *seen;
    int *stack, sp = 0, first = x->n, i, cnt, *order;
    size_t slots;

    x->nodes[d].first = first;
    x->nodes[d].count = 0;
    if (size == 0)
        return 1;
    if (size > 64u * 1024 * 1024 || off + size > x->file_size) {
        snprintf(why, why_size, "a directory table lies outside the image (truncated file?)");
        return 0;
    }
    slots = (size_t)(size / 4) + 1;
    t = (unsigned char *)malloc((size_t)size);
    seen = (unsigned char *)calloc(slots, 1);
    stack = (int *)malloc(slots * sizeof *stack);
    if (!t || !seen || !stack || !read_at(x->fd, t, (size_t)size, off)) {
        free(t); free(seen); free(stack);
        snprintf(why, why_size, "the image could not be read");
        return 0;
    }
    stack[sp++] = 0;
    while (sp > 0) {
        size_t e = (size_t)stack[--sp] * 4;
        unsigned left, right, nlen, attr;
        uint32_t sector, fsize;
        int k;
        if (e / 4 >= slots || seen[e / 4] || e + 14 > size)
            continue;
        seen[e / 4] = 1;
        left = t[e] | (t[e + 1] << 8);
        right = t[e + 2] | (t[e + 3] << 8);
        if (left == 0xFFFF)
            continue;                       /* padding */
        sector = (uint32_t)t[e + 4] | ((uint32_t)t[e + 5] << 8) |
                 ((uint32_t)t[e + 6] << 16) | ((uint32_t)t[e + 7] << 24);
        fsize = (uint32_t)t[e + 8] | ((uint32_t)t[e + 9] << 8) |
                ((uint32_t)t[e + 10] << 16) | ((uint32_t)t[e + 11] << 24);
        attr = t[e + 12];
        nlen = t[e + 13];
        if (e + 14 + nlen > size || !safe_name((const char *)t + e + 14, (int)nlen))
            continue;
        if ((k = add_node(x)) < 0) {
            free(t); free(seen); free(stack);
            snprintf(why, why_size, "too many files in the image");
            return 0;
        }
        x->nodes[k].name = (char *)malloc(nlen + 1);
        if (!x->nodes[k].name) {
            free(t); free(seen); free(stack);
            return 0;
        }
        memcpy(x->nodes[k].name, t + e + 14, nlen);
        x->nodes[k].name[nlen] = 0;
        x->nodes[k].offset = x->base + (uint64_t)sector * XISO_SECTOR;
        x->nodes[k].size = fsize;
        x->nodes[k].is_dir = (attr & XISO_ATTR_DIR) != 0;
        if (!x->nodes[k].is_dir)
            x->files++;
        if (left && sp < (int)slots)
            stack[sp++] = (int)left;
        if (right && sp < (int)slots)
            stack[sp++] = (int)right;
    }
    free(t); free(seen); free(stack);

    /* Sort this directory's children by name (they are contiguous). */
    cnt = x->n - first;
    x->nodes[d].count = cnt;
    if (cnt > 1) {
        xnode *tmp = (xnode *)malloc((size_t)cnt * sizeof *tmp);
        order = (int *)malloc((size_t)cnt * sizeof *order);
        if (!tmp || !order) {
            free(tmp); free(order);
            return 0;
        }
        for (i = 0; i < cnt; i++)
            order[i] = first + i;
        s_sort_ctx = x;
        qsort(order, (size_t)cnt, sizeof *order, cmp_nodes);
        for (i = 0; i < cnt; i++)
            tmp[i] = x->nodes[order[i]];
        memcpy(&x->nodes[first], tmp, (size_t)cnt * sizeof *tmp);
        free(tmp); free(order);
    }
    return 1;
}

xiso *xiso_open(const char *path, char *why, size_t why_size)
{
    char dummy[8];
    struct stat st;
    xiso *x;
    unsigned char d[XISO_SECTOR];
    size_t i;
    int r, k;

    if (!why) { why = dummy; why_size = sizeof dummy; }
    why[0] = 0;
    if (!path || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(why, why_size, "not a file");
        return NULL;
    }
    x = (xiso *)calloc(1, sizeof *x);
    if (!x)
        return NULL;
    x->fd = open(path, O_RDONLY);
    if (x->fd < 0) {
        snprintf(why, why_size, "the file could not be opened");
        free(x);
        return NULL;
    }
    x->file_size = (uint64_t)st.st_size;
    for (i = 0; i < sizeof k_bases / sizeof k_bases[0]; i++)
        if (has_descriptor(x->fd, x->file_size, k_bases[i]))
            break;
    if (i == sizeof k_bases / sizeof k_bases[0]) {
        snprintf(why, why_size, "not an Xbox disc image (no XDVDFS volume descriptor)");
        xiso_close(x);
        return NULL;
    }
    x->base = k_bases[i];
    read_at(x->fd, d, sizeof d, x->base + 32ull * XISO_SECTOR);
    if ((k = add_node(x)) != 0) {
        xiso_close(x);
        return NULL;
    }
    x->nodes[0].name = strdup("");
    x->nodes[0].is_dir = 1;
    x->nodes[0].offset = x->base + (uint64_t)(d[0x14] | (d[0x15] << 8) | (d[0x16] << 16) |
                                              ((uint32_t)d[0x17] << 24)) * XISO_SECTOR;
    x->nodes[0].size = (uint32_t)(d[0x18] | (d[0x19] << 8) | (d[0x1A] << 16) |
                                  ((uint32_t)d[0x1B] << 24));
    if (x->nodes[0].size == 0) {
        snprintf(why, why_size, "the image has an empty root directory");
        xiso_close(x);
        return NULL;
    }
    /* Breadth first: every directory node gets its children appended. */
    for (k = 0; k < x->n; k++) {
        if (!x->nodes[k].is_dir)
            continue;
        r = index_dir(x, k, why, why_size);
        if (!r) {
            if (!why[0])
                snprintf(why, why_size, "the image's directory tree is damaged");
            xiso_close(x);
            return NULL;
        }
    }
    x->path = strdup(path);
    return x;
}

void xiso_close(xiso *x)
{
    int i;
    if (!x)
        return;
    if (x->fd >= 0)
        close(x->fd);
    for (i = 0; i < x->n; i++)
        free(x->nodes[i].name);
    free(x->nodes);
    free(x->path);
    free(x);
}

uint64_t xiso_partition_base(const xiso *x) { return x ? x->base : 0; }
int xiso_file_count(const xiso *x) { return x ? x->files : 0; }
const char *xiso_path(const xiso *x) { return x && x->path ? x->path : ""; }

static void fill(const xiso *x, int k, xiso_entry *out)
{
    if (!out)
        return;
    out->offset = x->nodes[k].offset;
    out->size = x->nodes[k].size;
    out->is_dir = x->nodes[k].is_dir;
    out->node = k;
}

int xiso_find(const xiso *x, const char *path, xiso_entry *out)
{
    int cur = 0;
    const char *p = path ? path : "";
    if (!x)
        return 0;
    for (;;) {
        const char *s;
        size_t len;
        int i, found = -1;
        while (*p == '/' || *p == '\\')
            p++;
        if (!*p)
            break;
        for (s = p; *s && *s != '/' && *s != '\\'; s++)
            ;
        len = (size_t)(s - p);
        if (!x->nodes[cur].is_dir)
            return 0;
        for (i = 0; i < x->nodes[cur].count; i++) {
            const char *nm = x->nodes[x->nodes[cur].first + i].name;
            if (strlen(nm) == len && strncasecmp(nm, p, len) == 0) {
                found = x->nodes[cur].first + i;
                break;
            }
        }
        if (found < 0)
            return 0;
        cur = found;
        p = s;
    }
    fill(x, cur, out);
    return 1;
}

const char *xiso_child(const xiso *x, int dir, int k, xiso_entry *out)
{
    int n;
    if (!x || dir < 0 || dir >= x->n || !x->nodes[dir].is_dir || k < 0 || k >= x->nodes[dir].count)
        return NULL;
    n = x->nodes[dir].first + k;
    fill(x, n, out);
    return x->nodes[n].name;
}

long long xiso_pread(const xiso *x, const xiso_entry *e, void *buf, size_t len, uint64_t pos)
{
    size_t done = 0;
    if (!x || !e || e->is_dir)
        return -1;
    if (pos >= e->size)
        return 0;
    if (len > e->size - pos)
        len = (size_t)(e->size - pos);
    while (done < len) {
        ssize_t r = pread(x->fd, (char *)buf + done, len - done, (off_t)(e->offset + pos + done));
        if (r < 0)
            return done ? (long long)done : -1;
        if (r == 0)
            break;                          /* a trimmed image ends early */
        done += (size_t)r;
    }
    return (long long)done;
}

void *xiso_read_all(const xiso *x, const char *path, size_t *size_out)
{
    xiso_entry e;
    void *buf;
    if (!xiso_find(x, path, &e) || e.is_dir || e.size > 512u * 1024 * 1024)
        return NULL;
    buf = malloc(e.size ? (size_t)e.size : 1);
    if (!buf)
        return NULL;
    if (xiso_pread(x, &e, buf, (size_t)e.size, 0) != (long long)e.size) {
        free(buf);
        return NULL;
    }
    if (size_out)
        *size_out = (size_t)e.size;
    return buf;
}

/* ---- the mounted game disc ---------------------------------------------- */

static xiso *s_mount;
static pthread_mutex_t s_mount_lock = PTHREAD_MUTEX_INITIALIZER;

int xbox_XisoMount(const char *path)
{
    char why[160];
    xiso *x;
    int ok;
    pthread_mutex_lock(&s_mount_lock);
    if (s_mount && path && strcmp(s_mount->path, path) == 0) {
        pthread_mutex_unlock(&s_mount_lock);
        return 1;
    }
    x = xiso_open(path, why, sizeof why);
    if (x) {
        xiso_close(s_mount);
        s_mount = x;
        fprintf(stderr, "[XISO] game disc: %s (partition at 0x%llX, %d files)\n", path,
                (unsigned long long)x->base, x->files);
    }
    ok = x != NULL;
    pthread_mutex_unlock(&s_mount_lock);
    return ok;
}

xiso *xbox_XisoMounted(void)
{
    return s_mount;
}

int xbox_XisoLookup(const char *host_path, xiso_entry *out)
{
    size_t l;
    if (!s_mount || !host_path)
        return 0;
    l = strlen(s_mount->path);
    if (strncmp(host_path, s_mount->path, l) != 0 || (host_path[l] && host_path[l] != '/'))
        return 0;
    return xiso_find(s_mount, host_path + l, out) ? 1 : -1;
}

#endif /* !_WIN32 */
