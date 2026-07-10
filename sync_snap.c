/* sync_snap.c — snapshot extraction + diff for the sync subsystem (spec §6).
   Pure: reads the Scene read-only, writes op JSON via JsonW, no GL, no IO.
   Strict C89 (in c89check). */

#include "sync_snap.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---- internal helpers ---------------------------------------------------- */

/* NULL-safe strdup: NULL in → NULL out. */
static char *sdup(const char *s)
{
    char *d;
    size_t n;
    if (!s) return NULL;
    n = strlen(s) + 1;
    d = (char *)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

/* NULL-safe strcmp treating NULL == "". */
static int same(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    return strcmp(a, b) == 0;
}

/* Read a meta value directly from an object's meta array. */
static const char *ometa(const SceneObject *o, const char *key)
{
    sol_u32 i;
    for (i = 0; i < o->meta_count; i++) {
        if (strcmp(o->meta[i].key, key) == 0)
            return o->meta[i].value;
    }
    return NULL;
}

/* Qualification helpers. */
static int is_board(const SceneObject *o)
{
    return o->mesh_ref && strcmp(o->mesh_ref, "board") == 0;
}

static int is_card(const SceneObject *o)
{
    if (!o->mesh_ref) return 0;
    return strcmp(o->mesh_ref, "card") == 0
        || strcmp(o->mesh_ref, "picture") == 0
        || strcmp(o->mesh_ref, "folderbook") == 0;
}

/* Comparator for qsort by nid. */
static int cmp_ent(const void *a, const void *b)
{
    return strcmp(((const SnapEnt *)a)->nid, ((const SnapEnt *)b)->nid);
}

/* Fill a SnapEnt from a board SceneObject. */
static void fill_board(SnapEnt *e, const SceneObject *o)
{
    memset(e, 0, sizeof *e);
    strncpy(e->nid, o->nid ? o->nid : "", NID_LEN);
    e->nid[NID_LEN] = '\0';
    /* board_nid stays "" */
    strncpy(e->kind, "board", SNAP_KIND_CAP - 1);
    e->kind[SNAP_KIND_CAP - 1] = '\0';
    /* page stays "" — boards have no page */
    e->name      = sdup(ometa(o, "name"));
    e->workspace = sdup(ometa(o, "workspace"));
    e->pages     = sdup(ometa(o, "pages"));
    e->active_page = sdup(ometa(o, "active_page"));
    /* text/link/content/text_size/min_h stay NULL/0 */
    e->x = 0.0f; e->y = 0.0f;
    e->w = (o->mesh_param_count >= 1) ? o->mesh_params[0] : 0.0f;
    e->h = (o->mesh_param_count >= 2) ? o->mesh_params[1] : 0.0f;
}

/* Fill a SnapEnt from a card SceneObject.
   parent_nid: the board's nid (already resolved by the caller). */
static void fill_card(SnapEnt *e, const SceneObject *o, const char *parent_nid)
{
    const char *v;
    const char *page;
    memset(e, 0, sizeof *e);
    strncpy(e->nid, o->nid ? o->nid : "", NID_LEN);
    e->nid[NID_LEN] = '\0';
    strncpy(e->board_nid, parent_nid ? parent_nid : "", NID_LEN);
    e->board_nid[NID_LEN] = '\0';

    /* Determine kind string:
       KIND_NOTE  → "note"
       KIND_ALIAS → "alias"
       mesh_ref "picture"    → "picture"
       mesh_ref "folderbook" → "folderbook"
       Otherwise (plain card, KIND_PLAIN, mesh_ref "card") → "note" by convention.
       Notes are KIND_NOTE; aliased cards are KIND_ALIAS; picture/folderbook are
       identified solely by mesh_ref (they may have KIND_PLAIN). */
    if (o->kind == KIND_ALIAS) {
        strncpy(e->kind, "alias", SNAP_KIND_CAP - 1);
    } else if (o->mesh_ref && strcmp(o->mesh_ref, "picture") == 0) {
        strncpy(e->kind, "picture", SNAP_KIND_CAP - 1);
    } else if (o->mesh_ref && strcmp(o->mesh_ref, "folderbook") == 0) {
        strncpy(e->kind, "folderbook", SNAP_KIND_CAP - 1);
    } else {
        /* KIND_NOTE or KIND_PLAIN with mesh_ref "card" — treat as note */
        strncpy(e->kind, "note", SNAP_KIND_CAP - 1);
    }
    e->kind[SNAP_KIND_CAP - 1] = '\0';

    page = ometa(o, "page");
    if (!page) page = "/";
    strncpy(e->page, page, SNAP_PAGE_CAP - 1);
    e->page[SNAP_PAGE_CAP - 1] = '\0';

    e->text      = sdup(ometa(o, "text"));
    e->link      = sdup(ometa(o, "link"));
    e->workspace = sdup(ometa(o, "workspace"));
    e->content   = sdup(o->content);
    /* pages / active_page / name: never emitted for cards by payload builders */

    e->x = o->pos.x;
    e->y = o->pos.y;
    e->w = (o->mesh_param_count >= 1) ? o->mesh_params[0] : 0.0f;
    e->h = (o->mesh_param_count >= 2) ? o->mesh_params[1] : 0.0f;

    v = ometa(o, "text_size");
    e->text_size = v ? (float)atof(v) : 0.0f;
    v = ometa(o, "min_h");
    e->min_h = v ? (float)atof(v) : 0.0f;
}

/* Free all malloc'd members in a SnapEnt. Does NOT free the struct itself. */
static void ent_free_fields(SnapEnt *e)
{
    free(e->name);
    free(e->text);
    free(e->pages);
    free(e->active_page);
    free(e->link);
    free(e->content);
    free(e->workspace);
    e->name = e->text = e->pages = e->active_page =
        e->link = e->content = e->workspace = NULL;
}

/* ---- snap_take ----------------------------------------------------------- */

sol_bool snap_take(const Scene *s, Snap *out)
{
    sol_u32 i;
    int count;
    int idx;

    /* Cast away const for scene_get (it takes Scene*, not const Scene*).
       snap_take promises not to mutate the scene. */
    Scene *sm = (Scene *)s;

    /* First pass: count qualifying objects. */
    count = 0;
    for (i = 0; i < s->count; i++) {
        SceneObject *o = &s->objects[i];
        if (is_board(o)) { count++; continue; }
        if (is_card(o)) {
            /* card must have a parent that is a board */
            if (o->parent) {
                SceneObject *p = scene_get(sm, o->parent);
                if (p && is_board(p)) { count++; }
            }
        }
    }

    out->count = count;
    if (count == 0) {
        out->ents = NULL;
        return SOL_TRUE; /* legitimate empty-world case: no malloc needed */
    }
    out->ents = (SnapEnt *)malloc((size_t)count * sizeof(SnapEnt));
    if (!out->ents) {
        /* malloc failed — leave out unmodified (count set above but ents NULL).
           Return SOL_FALSE so callers skip the diff and shadow swap. */
        out->count = 0;
        return SOL_FALSE;
    }

    /* Second pass: fill. */
    idx = 0;
    for (i = 0; i < s->count; i++) {
        SceneObject *o = &s->objects[i];
        if (is_board(o)) {
            fill_board(&out->ents[idx++], o);
            continue;
        }
        if (is_card(o) && o->parent) {
            SceneObject *p = scene_get(sm, o->parent);
            if (p && is_board(p)) {
                fill_card(&out->ents[idx++], o, p->nid);
            }
        }
    }

    /* Sort by nid for merge-walk in snap_diff. */
    qsort(out->ents, (size_t)out->count, sizeof(SnapEnt), cmp_ent);
    return SOL_TRUE;
}

void snap_free(Snap *sn)
{
    int i;
    if (!sn) return;
    for (i = 0; i < sn->count; i++) ent_free_fields(&sn->ents[i]);
    free(sn->ents);
    sn->ents = NULL;
    sn->count = 0;
}

/* ---- payload builders ---------------------------------------------------- */

void snap_payload_full(JsonW *w, const SnapEnt *e)
{
    int is_board_ent = (strcmp(e->kind, "board") == 0);
    jw_obj_open(w);
    if (is_board_ent) {
        /* board fields */
        if (e->name)        { jw_key(w, "title");       jw_str(w, e->name);        }
        if (e->workspace)   { jw_key(w, "workspace");   jw_str(w, e->workspace);   }
        if (e->pages)       { jw_key(w, "pages");       jw_str(w, e->pages);       }
        if (e->active_page) { jw_key(w, "active_page"); jw_str(w, e->active_page); }
        if (e->w != 0.0f)   { jw_key(w, "w");           jw_num_double(w, e->w);    }
        if (e->h != 0.0f)   { jw_key(w, "h");           jw_num_double(w, e->h);    }
    } else {
        /* card fields */
        /* board and kind are always present for cards */
        jw_key(w, "board"); jw_str(w, e->board_nid);
        jw_key(w, "page");  jw_str(w, e->page[0] ? e->page : "/");
        jw_key(w, "kind");  jw_str(w, e->kind);
        if (e->text)        { jw_key(w, "text");        jw_str(w, e->text);        }
        if (e->text_size != 0.0f) { jw_key(w, "text_size"); jw_num_double(w, e->text_size); }
        if (e->min_h != 0.0f)    { jw_key(w, "min_h");     jw_num_double(w, e->min_h);     }
        if (e->link)        { jw_key(w, "link");        jw_str(w, e->link);        }
        if (e->content)     { jw_key(w, "content");     jw_str(w, e->content);     }
        if (e->workspace)   { jw_key(w, "workspace");   jw_str(w, e->workspace);   }
        /* always emit x/y/w/h for cards */
        jw_key(w, "x"); jw_num_double(w, e->x);
        jw_key(w, "y"); jw_num_double(w, e->y);
        jw_key(w, "w"); jw_num_double(w, e->w);
        jw_key(w, "h"); jw_num_double(w, e->h);
    }
    jw_obj_close(w);
}

int snap_payload_changed(JsonW *w, const SnapEnt *o, const SnapEnt *n)
{
    int emitted = 0;
    int is_board_ent = (strcmp(n->kind, "board") == 0);
    jw_obj_open(w);
    if (is_board_ent) {
        if (!same(o->name, n->name)) {
            jw_key(w, "title"); jw_str(w, n->name ? n->name : "");
            emitted++;
        }
        if (!same(o->workspace, n->workspace)) {
            jw_key(w, "workspace"); jw_str(w, n->workspace ? n->workspace : "");
            emitted++;
        }
        if (!same(o->pages, n->pages)) {
            jw_key(w, "pages"); jw_str(w, n->pages ? n->pages : "");
            emitted++;
        }
        if (!same(o->active_page, n->active_page)) {
            jw_key(w, "active_page"); jw_str(w, n->active_page ? n->active_page : "");
            emitted++;
        }
        if (o->w != n->w) { jw_key(w, "w"); jw_num_double(w, n->w); emitted++; }
        if (o->h != n->h) { jw_key(w, "h"); jw_num_double(w, n->h); emitted++; }
    } else {
        /* cards: board_nid and kind are identity — not expected to change,
           but if they do, emit them */
        if (!same(o->board_nid, n->board_nid)) {
            jw_key(w, "board"); jw_str(w, n->board_nid);
            emitted++;
        }
        if (strcmp(o->page, n->page) != 0) {
            jw_key(w, "page"); jw_str(w, n->page);
            emitted++;
        }
        if (strcmp(o->kind, n->kind) != 0) {
            jw_key(w, "kind"); jw_str(w, n->kind);
            emitted++;
        }
        if (!same(o->text, n->text)) {
            jw_key(w, "text"); jw_str(w, n->text ? n->text : "");
            emitted++;
        }
        if (o->text_size != n->text_size) {
            jw_key(w, "text_size"); jw_num_double(w, n->text_size);
            emitted++;
        }
        if (o->min_h != n->min_h) {
            jw_key(w, "min_h"); jw_num_double(w, n->min_h);
            emitted++;
        }
        if (!same(o->link, n->link)) {
            jw_key(w, "link"); jw_str(w, n->link ? n->link : "");
            emitted++;
        }
        if (!same(o->content, n->content)) {
            jw_key(w, "content"); jw_str(w, n->content ? n->content : "");
            emitted++;
        }
        if (!same(o->workspace, n->workspace)) {
            jw_key(w, "workspace"); jw_str(w, n->workspace ? n->workspace : "");
            emitted++;
        }
        if (o->x != n->x) { jw_key(w, "x"); jw_num_double(w, n->x); emitted++; }
        if (o->y != n->y) { jw_key(w, "y"); jw_num_double(w, n->y); emitted++; }
        if (o->w != n->w) { jw_key(w, "w"); jw_num_double(w, n->w); emitted++; }
        if (o->h != n->h) { jw_key(w, "h"); jw_num_double(w, n->h); emitted++; }
    }
    jw_obj_close(w);
    return emitted;
}

/* ---- snap_diff ----------------------------------------------------------- */

/* Grow ops->lines by doubling when needed. */
static void ops_push(SnapOps *ops, char *line)
{
    if (ops->count >= ops->cap) {
        int newcap = ops->cap ? ops->cap * 2 : 8;
        char **newlines = (char **)realloc(ops->lines,
                                           (size_t)newcap * sizeof(char *));
        if (!newlines) {
            /* realloc failed; preserve ops state and bail.
               Caller loses this line in OOM case (acceptable). */
            return;
        }
        ops->lines = newlines;
        ops->cap   = newcap;
    }
    ops->lines[ops->count++] = line;
}

/* Emit a complete journal line into ops. op is "create"/"update"/"delete".
   entity_kind is "board"/"card". payload_json is the pre-serialized payload
   object (already includes surrounding {}). */
static void emit_line(SnapOps *ops, const char *op,
                      const char *entity_kind, const char *entity_nid,
                      const char *payload_json)
{
    char client_op[NID_LEN + 1];
    JsonW w;
    char *line;
    nid_generate(client_op);
    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "client_op");   jw_str(&w, client_op);
    jw_key(&w, "entity_kind"); jw_str(&w, entity_kind);
    jw_key(&w, "entity_nid");  jw_str(&w, entity_nid);
    jw_key(&w, "op");          jw_str(&w, op);
    jw_key(&w, "payload");     jw_raw(&w, payload_json);
    jw_obj_close(&w);
    line = sdup(jw_cstr(&w));
    jw_free(&w);
    ops_push(ops, line);
}

void snap_diff(const Snap *o, const Snap *n, SnapOps *ops)
{
    int oi = 0, ni = 0;
    ops->lines = NULL;
    ops->count = 0;
    ops->cap   = 0;

    while (oi < o->count || ni < n->count) {
        int cmp;
        if (oi >= o->count)      cmp = 1;
        else if (ni >= n->count) cmp = -1;
        else                     cmp = strcmp(o->ents[oi].nid, n->ents[ni].nid);

        if (cmp < 0) {
            /* present in old only → delete */
            const SnapEnt *oe = &o->ents[oi];
            const char *ek = (strcmp(oe->kind, "board") == 0) ? "board" : "card";
            emit_line(ops, "delete", ek, oe->nid, "{}");
            oi++;
        } else if (cmp > 0) {
            /* present in new only → create */
            const SnapEnt *ne = &n->ents[ni];
            const char *ek = (strcmp(ne->kind, "board") == 0) ? "board" : "card";
            JsonW pw;
            jw_init(&pw);
            snap_payload_full(&pw, ne);
            emit_line(ops, "create", ek, ne->nid, jw_cstr(&pw));
            jw_free(&pw);
            ni++;
        } else {
            /* present in both → maybe update */
            const SnapEnt *oe = &o->ents[oi];
            const SnapEnt *ne = &n->ents[ni];
            const char *ek = (strcmp(ne->kind, "board") == 0) ? "board" : "card";
            JsonW pw;
            int changed;
            jw_init(&pw);
            changed = snap_payload_changed(&pw, oe, ne);
            if (changed > 0) {
                emit_line(ops, "update", ek, ne->nid, jw_cstr(&pw));
            }
            jw_free(&pw);
            oi++;
            ni++;
        }
    }
}

void snap_ops_free(SnapOps *ops)
{
    int i;
    if (!ops) return;
    for (i = 0; i < ops->count; i++) free(ops->lines[i]);
    free(ops->lines);
    ops->lines = NULL;
    ops->count = 0;
    ops->cap   = 0;
}
