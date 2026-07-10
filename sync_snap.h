/* sync_snap.h — the synced-entity subset of a Scene as flat records, the
   diff between two snapshots as ready-to-journal op lines, and the shared
   record->payload serializer (spec §6). Pure: reads the Scene, never writes
   it; no GL, no IO. */
#ifndef SYNC_SNAP_H
#define SYNC_SNAP_H
#include "scene.h"
#include "json.h"
#include "nid.h"

#define SNAP_KIND_CAP 12
#define SNAP_PAGE_CAP 97       /* PAGE_SLUG_CAP + NUL */

typedef struct {
    char  nid[NID_LEN + 1];
    char  board_nid[NID_LEN + 1];   /* "" for boards */
    char  kind[SNAP_KIND_CAP];      /* board|note|picture|folderbook|alias */
    char  page[SNAP_PAGE_CAP];
    char *name, *text, *pages, *active_page, *link, *content, *workspace; /* malloc'd or NULL */
    float x, y, w, h;               /* cards: pos.x/pos.y + params[0/1];
                                       boards: w/h only (x=y=0) */
    float text_size, min_h;
} SnapEnt;

typedef struct { SnapEnt *ents; int count; } Snap;

typedef struct { char **lines; int count; int cap; } SnapOps;

sol_bool snap_take(const Scene *s, Snap *out); /* sorted by nid; SOL_FALSE on malloc failure (caller must NOT diff/swap shadow) */
void snap_free(Snap *sn);
/* diff old->new: emits complete journal lines (op JSON objects, spec §10
   push format, client_op minted per line via nid_generate). */
void snap_diff(const Snap *o, const Snap *n, SnapOps *ops);
void snap_ops_free(SnapOps *ops);
/* payload builders (shared by diff and by tests) */
void snap_payload_full(JsonW *w, const SnapEnt *e);                       /* create */
int  snap_payload_changed(JsonW *w, const SnapEnt *o, const SnapEnt *n); /* update; 0 = identical */
#endif /* SYNC_SNAP_H */
