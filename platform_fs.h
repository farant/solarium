/* platform_fs.h — the filesystem seam (P3 item 6, §1.9). The fourth
   quarantine in the house pattern: GL behind rhi_gl.c, stb behind image.c /
   font.c, and now POSIX (opendir/readdir/stat) behind platform_fs.c —
   excluded from c89check, clean C89 interface here, so a future platform
   port touches one file. Everything above this header is portable. */
#ifndef PLATFORM_FS_H
#define PLATFORM_FS_H

#include "sol_base.h"
#include <stdio.h>

typedef struct {
    char    *name;      /* entry name only, not the full path; owned by the listing */
    sol_bool is_dir;
    long     size;      /* bytes; 0 for directories */
} FsEntry;

typedef struct {
    FsEntry *entries;
    int      count;
} FsListing;

/* Scan a directory into a listing: hidden entries (leading '.') skipped,
   sorted by name so scan order is DETERMINISTIC (reconciliation and tray
   layouts must not depend on readdir's whims). SOL_FALSE if the directory
   cannot be opened. Caller frees with fs_listing_free. */
sol_bool fs_scan_dir(const char *path, FsListing *out);
void     fs_listing_free(FsListing *l);

/* Does the path exist (file or directory)? Stale-alias detection. */
sol_bool fs_exists(const char *path);

/* The user's home directory ($HOME), or "/" if unset or empty. Borrowed (do
   not free; valid while the environment is unmodified) — the Files browser's
   default starting directory. */
const char *fs_home_dir(void);

/* Is `path` a directory specifically (not just existing)? Follows symlinks,
   matching fs_scan_dir. SOL_FALSE on a file, a broken path, or any stat
   failure. Lets a bare path ref be classified. */
sol_bool fs_is_dir(const char *path);

/* Create a directory (mode 0755). Returns SOL_TRUE if it now exists (created
   or already present), SOL_FALSE on error. */
sol_bool fs_mkdir(const char *path);

/* Modification time as a plain long (seconds since the epoch) — the hot-
   reload watcher's change signal (P4 item 4). 0 = unstatable (missing, or
   racing an editor's save). */
long fs_mtime(const char *path);

/* Read a whole file (binary), heap-allocated and NUL-terminated, capped at
   `cap` bytes — a capped read is an HONEST partial: *out_truncated says so
   (the reader appends its own marker). NULL on failure. *out_len excludes
   the NUL. Either out pointer may be NULL. Caller frees. */
char *fs_read_file(const char *path, long cap, long *out_len, int *out_truncated);

/* Flush a stdio stream to disk (fflush + fsync on the fd). The sync journal's
   durability point. SOL_FALSE on failure. */
sol_bool fs_fsync_file(FILE *f);

#endif /* PLATFORM_FS_H */
