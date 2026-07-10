/* syncstore.h — the app's out-of-tree sync state under one base dir
   (production: <home>/.solarium; tests pass a scratch dir). Files:
     machine                    one nid
     token                      two lines: base URL, device token
     worlds/<id>/journal        one JSON op per line, append-only, fsync'd
     worlds/<id>/cursor         one long
     worlds/<id>/arrivals       one raw event JSON per line
     registry                   lines "world_id<space>path" (fork detection)
   All fns SOL_FALSE/-1 on IO failure; never abort (sync is optional). */
#ifndef SYNCSTORE_H
#define SYNCSTORE_H
#include "sol_base.h"
#include "nid.h"
#include <stddef.h>

#define SYNCSTORE_PATH_CAP 512
#define SYNCSTORE_URL_CAP  256

typedef struct { char base[SYNCSTORE_PATH_CAP]; } SyncStore;

sol_bool syncstore_init(SyncStore *st, const char *base_dir);   /* mkdir base */
sol_bool syncstore_machine(SyncStore *st, char out[NID_LEN + 1]); /* read or mint+write */

sol_bool syncstore_token_save(SyncStore *st, const char *url, const char *token);
sol_bool syncstore_token_load(SyncStore *st, char *url, size_t ucap,
                              char *token, size_t tcap);        /* SOL_FALSE = signed out */
void     syncstore_token_clear(SyncStore *st);

long     syncstore_cursor_load(SyncStore *st, const char *world_id);   /* 0 if none */
sol_bool syncstore_cursor_save(SyncStore *st, const char *world_id, long cursor);

sol_bool syncstore_journal_append(SyncStore *st, const char *world_id,
                                  const char *line);            /* + fsync */
int      syncstore_journal_load(SyncStore *st, const char *world_id,
                                char ***out_lines);             /* malloc'd; -1 on error, 0 = empty */
sol_bool syncstore_journal_truncate(SyncStore *st, const char *world_id,
                                    int n_acked);               /* drop the FIRST n lines */
sol_bool syncstore_journal_clear(SyncStore *st, const char *world_id);   /* Fork world */

sol_bool syncstore_arrivals_append(SyncStore *st, const char *world_id, const char *line);
int      syncstore_arrivals_load(SyncStore *st, const char *world_id, char ***out_lines);
sol_bool syncstore_arrivals_rewrite(SyncStore *st, const char *world_id,
                                    char **lines, int n);       /* atomic-ish: tmp+rename */

void     syncstore_lines_free(char **lines, int n);

/* registry: remember which path last opened world_id. Returns SOL_TRUE and
   fills prev (may be "") when the note succeeded; if prev is a DIFFERENT
   non-empty path than `path`, the caller has detected a same-machine
   duplicate (prompt Fork-vs-same, spec §2). */
sol_bool syncstore_registry_note(SyncStore *st, const char *world_id,
                                 const char *path, char *prev, size_t pcap);
#endif /* SYNCSTORE_H */
