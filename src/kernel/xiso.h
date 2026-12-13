/*
 * xiso.h - read-only Xbox disc image (XDVDFS) access, so a title can run
 * straight from its .iso instead of an extracted folder.
 *
 * Accepted layouts: an XISO (the game partition is the whole file), a full
 * redump of the disc (video partition first, game partition at 0x18300000)
 * and the rebuilt / XGD2 / XGD3 offsets seen in the wild. The volume
 * descriptor's magic is checked at both ends, as the format repeats it.
 *
 * Standalone C (no kernel dependencies) so the launcher can use it too to
 * check an image before the game starts. POSIX only for now; on Windows
 * xiso_open() fails and the folder path is the way.
 */
#ifndef XBOXRECOMP_XISO_H
#define XBOXRECOMP_XISO_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xiso xiso;

typedef struct {
    uint64_t offset;    /* byte offset of the data in the image file */
    uint64_t size;      /* bytes (a directory: its entry table's size) */
    int      is_dir;
    int      node;      /* index for xiso_child(); 0 = the root */
} xiso_entry;

/* Opens and indexes an image (the whole directory tree is read once).
 * NULL if `path` is not an Xbox disc image; `why` (may be NULL) then says
 * why in a short English sentence. */
xiso *xiso_open(const char *path, char *why, size_t why_size);
void  xiso_close(xiso *x);

/* Byte offset of the game partition in the file, and the file count. */
uint64_t xiso_partition_base(const xiso *x);
int      xiso_file_count(const xiso *x);

/* Looks up a path inside the image: case-insensitive, '/' or '\\',
 * "" or "/" = the root. 1 = found, 0 = not there. */
int xiso_find(const xiso *x, const char *path, xiso_entry *out);

/* The k-th child (k from 0) of directory node `dir`, in name order:
 * its name, or NULL past the last. */
const char *xiso_child(const xiso *x, int dir, int k, xiso_entry *out);

/* Reads `len` bytes of an entry from `pos`. Returns the bytes read
 * (short at the end of the file), -1 on an I/O error. */
long long xiso_pread(const xiso *x, const xiso_entry *e, void *buf, size_t len, uint64_t pos);

/* A whole file into a malloc'd buffer (free() it). NULL if missing. */
void *xiso_read_all(const xiso *x, const char *path, size_t *size_out);

/* The image's own path (as given to xiso_open). */
const char *xiso_path(const xiso *x);

/* ---- the image the kernel serves D:\ from (kernel_path.c / kernel_file.c) */

/* Mounts `path` as the game disc when it is an image (idempotent for the
 * same path). 1 = mounted, 0 = not an image (a folder: nothing changes). */
int xbox_XisoMount(const char *path);
/* The mounted image, or NULL. */
xiso *xbox_XisoMounted(void);
/* `host_path` is "<image path>/<inside>": 1 and `out` filled when found,
 * -1 when it is inside the image but missing, 0 when not inside it. */
int xbox_XisoLookup(const char *host_path, xiso_entry *out);

#ifdef __cplusplus
}
#endif
#endif
