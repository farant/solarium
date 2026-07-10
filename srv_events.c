/* srv_events.c — see srv_events.h. */

#include "srv_events.h"
#include "json.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static char *xstrdup(const char *s) {
    char *d;
    if (!s) return NULL;
    d = (char *)malloc(strlen(s) + 1);
    if (d) strcpy(d, s);
    return d;
}

static void copy_capped(char *dst, size_t cap, const char *src) {
    size_t n;
    if (!src) { dst[0] = 0; return; }
    n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* Find an event by client_op, returning its id or 0 if not found.
   Called under wlock. On INSERT failure due to the partial unique index,
   we re-run this to fetch the conflicting id. */
static long find_client_op(SrvDb *db, const char *client_op) {
    sqlite3_stmt *st = NULL;
    long found = 0;
    if (sqlite3_prepare_v2(db->w, "SELECT id FROM events WHERE client_op=?",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, client_op, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) found = (long)sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return found;
}

/* Project one board event into the boards table. Caller holds wlock and an
   open transaction. Returns 0 ok. Update touches only fields present in the
   payload; delete is a tombstone (deleted=1), never a row removal — the web
   list filters on it and sync history stays intact. */
static int project_board(SrvDb *db, const char *world_id, const char *nid, const char *op,
                         const char *payload, long ts, long actor) {
    sqlite3_stmt *st = NULL;
    JsonValue *v = NULL;
    const char *title = NULL;
    int rc = SQLITE_ERROR;

    if (strcmp(op, "delete") == 0) {
        if (sqlite3_prepare_v2(db->w,
                "UPDATE boards SET deleted=1, updated_at=?, updated_by=? WHERE nid=?",
                -1, &st, NULL) != SQLITE_OK) return -1;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)actor);
        sqlite3_bind_text(st, 3, nid, -1, SQLITE_STATIC);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE ? 0 : -1;
    }

    v = json_parse(payload);
    title = json_string(json_member(v, "title"));

    if (strcmp(op, "create") == 0) {
        if (sqlite3_prepare_v2(db->w,
                "INSERT INTO boards(nid,world_id,title,deleted,updated_at,updated_by)"
                " VALUES(?,?,?,0,?,?)"
                " ON CONFLICT(nid) DO UPDATE SET title=excluded.title, deleted=0,"
                "   updated_at=excluded.updated_at, updated_by=excluded.updated_by",
                -1, &st, NULL) != SQLITE_OK) { json_free(v); return -1; }
        sqlite3_bind_text(st, 1, nid, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, world_id ? world_id : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, title ? title : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)actor);
    } else if (title) {   /* update, title present */
        if (sqlite3_prepare_v2(db->w,
                "UPDATE boards SET title=?, updated_at=?, updated_by=? WHERE nid=?",
                -1, &st, NULL) != SQLITE_OK) { json_free(v); return -1; }
        sqlite3_bind_text(st, 1, title, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
        sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
    } else {              /* update, nothing we project — bump attribution only */
        if (sqlite3_prepare_v2(db->w,
                "UPDATE boards SET updated_at=?, updated_by=? WHERE nid=?",
                -1, &st, NULL) != SQLITE_OK) { json_free(v); return -1; }
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)actor);
        sqlite3_bind_text(st, 3, nid, -1, SQLITE_STATIC);
    }
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    json_free(v);
    return rc == SQLITE_DONE ? 0 : -1;
}

/* Project one card event into the cards table. Caller holds wlock and an
   open transaction. Returns 0 ok. Create does upsert. Update runs single-field
   UPDATEs for each present field, then bumps attribution. Delete is a tombstone. */
static int project_card(SrvDb *db, const char *world_id, const char *nid, const char *op,
                        const char *payload, long ts, long actor) {
    sqlite3_stmt *st = NULL;
    JsonValue *v = NULL;
    int rc = SQLITE_ERROR;

    if (strcmp(op, "delete") == 0) {
        if (sqlite3_prepare_v2(db->w,
                "UPDATE cards SET deleted=1, updated_at=?, updated_by=? WHERE nid=?",
                -1, &st, NULL) != SQLITE_OK) return -1;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)actor);
        sqlite3_bind_text(st, 3, nid, -1, SQLITE_STATIC);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        return rc == SQLITE_DONE ? 0 : -1;
    }

    v = json_parse(payload);

    if (strcmp(op, "create") == 0) {
        const char *board_nid = json_string(json_member(v, "board"));
        const char *page = json_string(json_member(v, "page"));
        const char *kind = json_string(json_member(v, "kind"));
        const char *text = json_string(json_member(v, "text"));
        double x = json_number(json_member(v, "x"), 0.0);
        double y = json_number(json_member(v, "y"), 0.0);
        double w = json_number(json_member(v, "w"), 0.0);
        double h = json_number(json_member(v, "h"), 0.0);

        if (sqlite3_prepare_v2(db->w,
                "INSERT INTO cards(nid,world_id,board_nid,page,kind,text,x,y,w,h,"
                "  deleted,updated_at,updated_by)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,0,?,?)"
                " ON CONFLICT(nid) DO UPDATE SET world_id=excluded.world_id,"
                "   board_nid=excluded.board_nid, page=excluded.page,"
                "   kind=excluded.kind, text=excluded.text, x=excluded.x,"
                "   y=excluded.y, w=excluded.w, h=excluded.h, deleted=0,"
                "   updated_at=excluded.updated_at, updated_by=excluded.updated_by",
                -1, &st, NULL) != SQLITE_OK) { json_free(v); return -1; }
        sqlite3_bind_text(st, 1, nid, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, world_id ? world_id : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, board_nid ? board_nid : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, page ? page : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 5, kind ? kind : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, text ? text : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(st, 7, x);
        sqlite3_bind_double(st, 8, y);
        sqlite3_bind_double(st, 9, w);
        sqlite3_bind_double(st, 10, h);
        sqlite3_bind_int64(st, 11, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 12, (sqlite3_int64)actor);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        json_free(v);
        return rc == SQLITE_DONE ? 0 : -1;
    }

    /* update: run single-field UPDATEs for present fields */
    if (strcmp(op, "update") == 0) {
        const char *text_val = json_string(json_member(v, "text"));
        const char *page_val = json_string(json_member(v, "page"));
        const char *kind_val = json_string(json_member(v, "kind"));
        const char *board_val = json_string(json_member(v, "board"));
        JsonValue *xv = json_member(v, "x");
        JsonValue *yv = json_member(v, "y");
        JsonValue *wv = json_member(v, "w");
        JsonValue *hv = json_member(v, "h");

        if (text_val) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET text=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, text_val, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (page_val) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET page=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, page_val, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (kind_val) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET kind=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, kind_val, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (board_val) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET board_nid=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, board_val, -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (xv && xv->type != JSON_NULL) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET x=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_double(st, 1, json_number(xv, 0.0));
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (yv && yv->type != JSON_NULL) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET y=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_double(st, 1, json_number(yv, 0.0));
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (wv && wv->type != JSON_NULL) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET w=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_double(st, 1, json_number(wv, 0.0));
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        if (hv && hv->type != JSON_NULL) {
            if (sqlite3_prepare_v2(db->w,
                    "UPDATE cards SET h=?, updated_at=?, updated_by=? WHERE nid=?",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_double(st, 1, json_number(hv, 0.0));
                sqlite3_bind_int64(st, 2, (sqlite3_int64)ts);
                sqlite3_bind_int64(st, 3, (sqlite3_int64)actor);
                sqlite3_bind_text(st, 4, nid, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
        }
        /* Always bump attribution */
        if (sqlite3_prepare_v2(db->w,
                "UPDATE cards SET updated_at=?, updated_by=? WHERE nid=?",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)actor);
            sqlite3_bind_text(st, 3, nid, -1, SQLITE_STATIC);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
        json_free(v);
        return 0;
    }

    json_free(v);
    return -1;
}

int srv_events_append(SrvDb *db, const SrvEventIn *in, long *out_id) {
    sqlite3_stmt *st = NULL;
    long ts;
    long new_id = 0;
    int ok = 0;

    ts = in->ts ? in->ts : (long)time(NULL);

    /* Idempotency pre-check: if client_op is non-empty, check if it's already recorded. */
    if (in->client_op && in->client_op[0]) {
        srv_db_wlock(db);
        new_id = find_client_op(db, in->client_op);
        srv_db_wunlock(db);
        if (new_id) { *out_id = new_id; return 0; }
    }

    srv_db_wlock(db);
    if (srv_db_exec(db, "BEGIN IMMEDIATE;") != 0) { srv_db_wunlock(db); return -1; }

    if (sqlite3_prepare_v2(db->w,
            "INSERT INTO events(ts,actor_id,origin_device,world_id,client_op,"
            "entity_kind,entity_nid,op,payload)"
            " VALUES(?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)ts);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)in->actor_id);
        sqlite3_bind_text(st, 3, in->origin_device ? in->origin_device : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, in->world_id ? in->world_id : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, in->client_op ? in->client_op : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 6, in->entity_kind, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 7, in->entity_nid, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 8, in->op, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 9, in->payload ? in->payload : "{}", -1, SQLITE_STATIC);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        /* Capture the event id immediately after the insert succeeds, before projection
           tables are touched — a future rowid-projected table can't clobber it. */
        if (ok) new_id = (long)sqlite3_last_insert_rowid(db->w);
        /* If INSERT failed due to partial unique index on client_op, try to find it. */
        if (!ok && in->client_op && in->client_op[0]) {
            long existing = find_client_op(db, in->client_op);
            if (existing) {
                /* another writer won the client_op race: their event (and its
                   projection) is already committed — abandon ours entirely */
                srv_db_exec(db, "ROLLBACK;");
                *out_id = existing;
                srv_db_wunlock(db);
                return 0;
            }
        }
    }

    if (ok && new_id > 0) {
        if (strcmp(in->entity_kind, "board") == 0) {
            ok = project_board(db, in->world_id, in->entity_nid, in->op,
                               in->payload ? in->payload : "{}", ts, in->actor_id) == 0;
        } else if (strcmp(in->entity_kind, "card") == 0) {
            ok = project_card(db, in->world_id, in->entity_nid, in->op,
                              in->payload ? in->payload : "{}", ts, in->actor_id) == 0;
        }
    }

    if (ok) {
        ok = srv_db_exec(db, "COMMIT;") == 0;
    }
    if (!ok) srv_db_exec(db, "ROLLBACK;");
    if (ok) *out_id = new_id;
    srv_db_wunlock(db);
    return ok ? 0 : -1;
}

int srv_events_after(SrvDb *db, const char *world_id, long cursor, int max,
                     SrvEventOut **out, int *count) {
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    SrvEventOut *evs;
    int n = 0;

    *out = NULL;
    *count = 0;
    if (max <= 0) return 0;

    r = srv_db_ropen(db);
    if (!r) return -1;

    evs = (SrvEventOut *)calloc((size_t)max, sizeof *evs);
    if (!evs) { srv_db_rclose(r); return -1; }

    if (sqlite3_prepare_v2(r,
            "SELECT id,ts,actor_id,origin_device,world_id,client_op,entity_kind,entity_nid,op,payload"
            " FROM events WHERE id > ?2 AND (?1 = '' OR world_id = ?1) ORDER BY id LIMIT ?3",
            -1, &st, NULL) != SQLITE_OK) {
        free(evs);
        srv_db_rclose(r);
        return -1;
    }
    sqlite3_bind_text(st, 1, world_id ? world_id : "", -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)cursor);
    sqlite3_bind_int(st, 3, max);

    while (n < max && sqlite3_step(st) == SQLITE_ROW) {
        SrvEventOut *e = &evs[n];
        e->id       = (long)sqlite3_column_int64(st, 0);
        e->ts       = (long)sqlite3_column_int64(st, 1);
        e->actor_id = (long)sqlite3_column_int64(st, 2);
        copy_capped(e->origin_device, sizeof e->origin_device,
                    (const char *)sqlite3_column_text(st, 3));
        copy_capped(e->world_id, sizeof e->world_id,
                    (const char *)sqlite3_column_text(st, 4));
        copy_capped(e->client_op, sizeof e->client_op,
                    (const char *)sqlite3_column_text(st, 5));
        copy_capped(e->entity_kind, sizeof e->entity_kind,
                    (const char *)sqlite3_column_text(st, 6));
        copy_capped(e->entity_nid, sizeof e->entity_nid,
                    (const char *)sqlite3_column_text(st, 7));
        copy_capped(e->op, sizeof e->op,
                    (const char *)sqlite3_column_text(st, 8));
        e->payload = xstrdup((const char *)sqlite3_column_text(st, 9));
        if (!e->payload) break;
        n++;
    }
    sqlite3_finalize(st);
    srv_db_rclose(r);

    *out = evs;
    *count = n;
    return 0;
}

void srv_events_free(SrvEventOut *evs, int count) {
    int i;
    if (!evs) return;
    for (i = 0; i < count; i++) free(evs[i].payload);
    free(evs);
}
