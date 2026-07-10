/* syncstore.c — ~/.solarium store: machine/token/cursor/journal/arrivals/registry.
   C89 strict (ANSI stdio + platform_fs.h + nid.h only). No abort — every IO
   failure returns SOL_FALSE / -1 so sync remains optional. */

#include "syncstore.h"
#include "platform_fs.h"
#include "nid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
   Internal: path helpers
   ---------------------------------------------------------------------------
   spath builds: base + "/" + [world_id (NID_LEN=26) + "/"] + leaf
   Buffer arithmetic (SYNCSTORE_PATH_CAP = 512):
     base:     stored in st->base, at most SYNCSTORE_PATH_CAP-1 = 511 chars
     "/worlds/": 8 chars
     world_id: NID_LEN = 26 chars
     "/":      1 char
     leaf:     longest leaf we ever pass: "arrivals" = 8 chars
     NUL:      1 char
   Worst-case: 511 + 8 + 26 + 1 + 8 + 1 = 555 — would overflow 512!
   So we use a separate 1024-byte output buffer (local on every caller's stack
   — never stored). None of these paths are exposed outside syncstore.c.
   All callers declare: char path[SYNCSTORE_PATH_MAX]; with the constant below.
*/
#define SYNCSTORE_PATH_MAX 1024 /* 512 base + 512 overhead; provably safe */

/* Build base/leaf (no world) or base/worlds/id/leaf (with world) into out. */
static void spath(const SyncStore *st, char *out,
                  const char *world_id, const char *leaf)
{
    if (world_id && world_id[0]) {
        sprintf(out, "%s/worlds/%s/%s", st->base, world_id, leaf);
    } else {
        sprintf(out, "%s/%s", st->base, leaf);
    }
}

/* Ensure base/worlds and base/worlds/<id> exist (fs_mkdir is exists-ok). */
static sol_bool ensure_world_dir(const SyncStore *st, const char *world_id)
{
    char path[SYNCSTORE_PATH_MAX];
    sprintf(path, "%s/worlds", st->base);
    if (!fs_mkdir(path)) return SOL_FALSE;
    sprintf(path, "%s/worlds/%s", st->base, world_id);
    if (!fs_mkdir(path)) return SOL_FALSE;
    return SOL_TRUE;
}

/* ---------------------------------------------------------------------------
   Lines helper: load a file's text into a malloc'd char** array by splitting
   on '\n'. A final segment WITHOUT a trailing '\n' is a partial write and is
   IGNORED. Returns count (0 = empty/missing), -1 on read error (truncated).
   Caller frees with syncstore_lines_free.
   --------------------------------------------------------------------------- */
static int load_lines(const char *path, char ***out_lines)
{
    char *buf;
    long len;
    int trunc;
    int cap, n;
    char **arr;
    char *p, *start;

    *out_lines = NULL;
    buf = fs_read_file(path, 4L * 1024 * 1024, &len, &trunc);
    if (!buf) return 0; /* missing file = empty */
    if (trunc) {
        fprintf(stderr, "syncstore: file too large (>4 MB): %s\n", path);
        free(buf);
        return -1;
    }
    if (len == 0) { free(buf); return 0; }

    /* Count complete (newline-terminated) lines for initial capacity. */
    cap = 8;
    n   = 0;
    arr = (char **)malloc((size_t)cap * sizeof(char *));
    if (!arr) { free(buf); return -1; }

    p     = buf;
    start = buf;
    while (p < buf + len) {
        if (*p == '\n') {
            /* Complete line: [start, p) */
            int line_len = (int)(p - start);
            char *line;
            if (n == cap) {
                char **tmp;
                cap *= 2;
                tmp = (char **)realloc(arr, (size_t)cap * sizeof(char *));
                if (!tmp) {
                    syncstore_lines_free(arr, n);
                    free(buf);
                    return -1;
                }
                arr = tmp;
            }
            line = (char *)malloc((size_t)(line_len + 1));
            if (!line) {
                syncstore_lines_free(arr, n);
                free(buf);
                return -1;
            }
            if (line_len > 0) memcpy(line, start, (size_t)line_len);
            line[line_len] = '\0';
            arr[n++] = line;
            start = p + 1;
        }
        p++;
    }
    /* Any remaining bytes in [start, buf+len) are a partial (no '\n') — ignore. */

    free(buf);
    if (n == 0) { free(arr); *out_lines = NULL; return 0; }
    *out_lines = arr;
    return n;
}

/* Write lines[] to a tmp file then rename onto path (atomic-ish). */
static sol_bool rewrite_lines(const char *path, char **lines, int n)
{
    char tmp[SYNCSTORE_PATH_MAX];
    FILE *f;
    int i;
    sprintf(tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) return SOL_FALSE;
    for (i = 0; i < n; i++) {
        if (fputs(lines[i], f) == EOF || fputc('\n', f) == EOF) {
            fclose(f);
            remove(tmp);
            return SOL_FALSE;
        }
    }
    if (fclose(f) != 0) { remove(tmp); return SOL_FALSE; }
    if (rename(tmp, path) != 0) { remove(tmp); return SOL_FALSE; }
    return SOL_TRUE;
}

/* ---------------------------------------------------------------------------
   Public API
   --------------------------------------------------------------------------- */

sol_bool syncstore_init(SyncStore *st, const char *base_dir)
{
    int i;
    /* Copy base_dir into st->base, bounded. */
    for (i = 0; i < SYNCSTORE_PATH_CAP - 1 && base_dir[i]; i++)
        st->base[i] = base_dir[i];
    st->base[i] = '\0';
    return fs_mkdir(st->base);
}

/* --- machine --- */

sol_bool syncstore_machine(SyncStore *st, char out[NID_LEN + 1])
{
    char path[SYNCSTORE_PATH_MAX];
    char *buf;
    long len;
    int trunc;
    FILE *f;

    spath(st, path, NULL, "machine");
    buf = fs_read_file(path, 64, &len, &trunc);
    if (buf) {
        /* Trim trailing whitespace. */
        while (len > 0 &&
               (buf[len-1] == '\n' || buf[len-1] == '\r' || buf[len-1] == ' '))
            buf[--len] = '\0';
        if (len == NID_LEN) {
            memcpy(out, buf, (size_t)(NID_LEN + 1));
            free(buf);
            return SOL_TRUE;
        }
        free(buf);
    }
    /* Mint a new machine id and persist it. */
    nid_generate(out);
    f = fopen(path, "wb");
    if (!f) return SOL_FALSE;
    if (fputs(out, f) == EOF || fputc('\n', f) == EOF) {
        fclose(f);
        return SOL_FALSE;
    }
    if (!fs_fsync_file(f)) { fclose(f); return SOL_FALSE; }
    fclose(f);
    return SOL_TRUE;
}

/* --- token --- */

sol_bool syncstore_token_save(SyncStore *st, const char *url, const char *token)
{
    char path[SYNCSTORE_PATH_MAX];
    FILE *f;
    spath(st, path, NULL, "token");
    f = fopen(path, "wb");
    if (!f) return SOL_FALSE;
    if (fputs(url,   f) == EOF || fputc('\n', f) == EOF ||
        fputs(token, f) == EOF || fputc('\n', f) == EOF) {
        fclose(f);
        return SOL_FALSE;
    }
    fclose(f);
    return SOL_TRUE;
}

sol_bool syncstore_token_load(SyncStore *st, char *url, size_t ucap,
                              char *token, size_t tcap)
{
    char path[SYNCSTORE_PATH_MAX];
    char *buf;
    long len;
    int trunc;
    char *nl;
    size_t url_len, tok_len;

    spath(st, path, NULL, "token");
    buf = fs_read_file(path, 512, &len, &trunc);
    if (!buf) return SOL_FALSE;

    nl = (char *)memchr(buf, '\n', (size_t)len);
    if (!nl) { free(buf); return SOL_FALSE; }

    url_len = (size_t)(nl - buf);
    if (url_len == 0) { free(buf); return SOL_FALSE; }
    if (url_len >= ucap) url_len = ucap - 1;
    memcpy(url, buf, url_len);
    url[url_len] = '\0';

    /* Token: from after first '\n' to next '\n' or end. */
    {
        char *tok_start = nl + 1;
        char *tok_end;
        size_t remaining = (size_t)(buf + len - tok_start);
        tok_end = (char *)memchr(tok_start, '\n', remaining);
        tok_len = tok_end ? (size_t)(tok_end - tok_start) : remaining;
        if (tok_len == 0) { free(buf); return SOL_FALSE; }
        if (tok_len >= tcap) tok_len = tcap - 1;
        memcpy(token, tok_start, tok_len);
        token[tok_len] = '\0';
    }

    free(buf);
    return SOL_TRUE;
}

void syncstore_token_clear(SyncStore *st)
{
    char path[SYNCSTORE_PATH_MAX];
    spath(st, path, NULL, "token");
    remove(path);
}

/* --- cursor --- */

long syncstore_cursor_load(SyncStore *st, const char *world_id)
{
    char path[SYNCSTORE_PATH_MAX];
    char *buf;
    long val;
    spath(st, path, world_id, "cursor");
    buf = fs_read_file(path, 64, NULL, NULL);
    if (!buf) return 0;
    val = atol(buf);
    free(buf);
    return val;
}

sol_bool syncstore_cursor_save(SyncStore *st, const char *world_id, long cursor)
{
    char path[SYNCSTORE_PATH_MAX];
    FILE *f;
    if (!ensure_world_dir(st, world_id)) return SOL_FALSE;
    spath(st, path, world_id, "cursor");
    f = fopen(path, "wb");
    if (!f) return SOL_FALSE;
    if (fprintf(f, "%ld\n", cursor) < 0) { fclose(f); return SOL_FALSE; }
    if (!fs_fsync_file(f)) { fclose(f); return SOL_FALSE; }
    fclose(f);
    return SOL_TRUE;
}

/* --- journal --- */

sol_bool syncstore_journal_append(SyncStore *st, const char *world_id,
                                  const char *line)
{
    char path[SYNCSTORE_PATH_MAX];
    FILE *f;
    if (!ensure_world_dir(st, world_id)) return SOL_FALSE;
    spath(st, path, world_id, "journal");
    f = fopen(path, "ab");
    if (!f) return SOL_FALSE;
    if (fputs(line, f) == EOF || fputc('\n', f) == EOF) {
        fclose(f);
        return SOL_FALSE;
    }
    if (!fs_fsync_file(f)) { fclose(f); return SOL_FALSE; }
    fclose(f);
    return SOL_TRUE;
}

int syncstore_journal_load(SyncStore *st, const char *world_id,
                           char ***out_lines)
{
    char path[SYNCSTORE_PATH_MAX];
    spath(st, path, world_id, "journal");
    return load_lines(path, out_lines);
}

sol_bool syncstore_journal_truncate(SyncStore *st, const char *world_id,
                                    int n_acked)
{
    char path[SYNCSTORE_PATH_MAX];
    char **lines;
    int n;
    sol_bool ok;

    spath(st, path, world_id, "journal");
    n = load_lines(path, &lines);
    if (n < 0) return SOL_FALSE;
    if (n_acked <= 0 || n_acked > n) {
        syncstore_lines_free(lines, n);
        /* caller acked more lines than exist (protocol bug) — succeed as a no-op rather than corrupt */
        return SOL_TRUE;
    }
    ok = rewrite_lines(path, lines + n_acked, n - n_acked);
    syncstore_lines_free(lines, n);
    return ok;
}

sol_bool syncstore_journal_clear(SyncStore *st, const char *world_id)
{
    char path[SYNCSTORE_PATH_MAX];
    spath(st, path, world_id, "journal");
    if (remove(path) != 0 && fs_exists(path)) return SOL_FALSE;
    return SOL_TRUE;
}

/* --- arrivals --- */

sol_bool syncstore_arrivals_append(SyncStore *st, const char *world_id,
                                   const char *line)
{
    char path[SYNCSTORE_PATH_MAX];
    FILE *f;
    if (!ensure_world_dir(st, world_id)) return SOL_FALSE;
    spath(st, path, world_id, "arrivals");
    f = fopen(path, "ab");
    if (!f) return SOL_FALSE;
    if (fputs(line, f) == EOF || fputc('\n', f) == EOF) {
        fclose(f);
        return SOL_FALSE;
    }
    if (!fs_fsync_file(f)) { fclose(f); return SOL_FALSE; }
    fclose(f);
    return SOL_TRUE;
}

int syncstore_arrivals_load(SyncStore *st, const char *world_id,
                            char ***out_lines)
{
    char path[SYNCSTORE_PATH_MAX];
    spath(st, path, world_id, "arrivals");
    return load_lines(path, out_lines);
}

sol_bool syncstore_arrivals_rewrite(SyncStore *st, const char *world_id,
                                    char **lines, int n)
{
    char path[SYNCSTORE_PATH_MAX];
    spath(st, path, world_id, "arrivals");
    return rewrite_lines(path, lines, n);
}

/* --- lines free --- */

void syncstore_lines_free(char **lines, int n)
{
    int i;
    if (!lines) return;
    for (i = 0; i < n; i++) free(lines[i]);
    free(lines);
}

/* --- registry --- */

/* Parse a registry line "world_id<space>path" — set *id_out and *path_out
   to point into line (NUL-terminated by caller). Returns SOL_FALSE if
   malformed. */
static sol_bool parse_reg_line(char *line,
                               char **id_out, char **path_out)
{
    char *sp = strchr(line, ' ');
    if (!sp) return SOL_FALSE;
    *sp = '\0';
    *id_out   = line;
    *path_out = sp + 1;
    return SOL_TRUE;
}

sol_bool syncstore_registry_note(SyncStore *st, const char *world_id,
                                 const char *path, char *prev, size_t pcap)
{
    char reg_path[SYNCSTORE_PATH_MAX];
    char **lines;
    int n, i;
    sol_bool found;
    char *old_path;
    /* For rewrite: build a new lines array of same size (+1 if not found). */
    char **new_lines;
    int new_n;
    char new_line[SYNCSTORE_PATH_MAX + NID_LEN + 2]; /* "id path\0" */
    sol_bool ok;

    prev[0] = '\0';
    if (strlen(path) > SYNCSTORE_PATH_MAX - 1) return SOL_FALSE;
    spath(st, reg_path, NULL, "registry");

    n = load_lines(reg_path, &lines);
    if (n < 0) return SOL_FALSE;

    found    = SOL_FALSE;
    old_path = NULL;

    for (i = 0; i < n; i++) {
        char *lid, *lpath;
        if (!parse_reg_line(lines[i], &lid, &lpath)) continue;
        if (strcmp(lid, world_id) == 0) {
            /* Save old path for prev output. */
            if (lpath[0]) {
                size_t plen = strlen(lpath);
                if (plen >= pcap) plen = pcap - 1;
                memcpy(prev, lpath, plen);
                prev[plen] = '\0';
                old_path = lpath;
            }
            found = SOL_TRUE;
            /* Replace this line's path with the new one. */
            /* (We'll rebuild it below via new_line.) */
            /* Temporarily restore the space we clobbered so the buffer stays
               consistent; we'll overwrite the whole thing. */
            lpath[-1] = ' '; /* restore */
        } else {
            /* Restore the NUL-clobbered space so the line is printable. */
            lpath[-1] = ' ';
        }
    }
    (void)old_path; /* used via prev[] copy */

    /* Build new lines array. */
    sprintf(new_line, "%s %s", world_id, path);

    new_n    = found ? n : n + 1;
    new_lines = (char **)malloc((size_t)(new_n) * sizeof(char *));
    if (!new_lines) {
        syncstore_lines_free(lines, n);
        return SOL_FALSE;
    }

    {
        int dst = 0;
        sol_bool placed = SOL_FALSE;
        for (i = 0; i < n; i++) {
            char *lid, *lpath_dummy;
            /* Re-parse to find our world. */
            char *sp2 = strchr(lines[i], ' ');
            if (sp2) { *sp2 = '\0'; lid = lines[i]; lpath_dummy = sp2 + 1; }
            else { lid = lines[i]; lpath_dummy = lines[i] + strlen(lines[i]); }
            (void)lpath_dummy;

            if (strcmp(lid, world_id) == 0 && !placed) {
                new_lines[dst++] = new_line;
                placed = SOL_TRUE;
            } else {
                /* Restore space if we clobbered it. */
                if (sp2) *sp2 = ' ';
                new_lines[dst++] = lines[i];
            }
        }
        if (!placed) {
            new_lines[dst++] = new_line;
        }
        new_n = dst;
    }

    ok = rewrite_lines(reg_path, new_lines, new_n);

    free(new_lines);
    syncstore_lines_free(lines, n);
    return ok;
}
