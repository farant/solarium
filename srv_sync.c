/* srv_sync.c — the sync surface: device auth, world registry, push/pull
   (spec §10). JSON in via json.c, JSON out via JsonW. All handlers are
   routed from srv_main.c's ROUTES[]; the SrvApp is opaque here (srv_app_db
   accessor) so this TU never sees main's internals. */

#include "srv_sync.h"
#include "srv_auth.h"
#include "srv_events.h"
#include "json.h"

#include <civetweb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SYNC_BODY_CAP    65536
#define SYNC_OPS_MAX     100
#define SYNC_PAYLOAD_CAP 8192
#define SYNC_PULL_MAX    500

/* ---- shared helpers ----------------------------------------------------- */

static void send_json(struct mg_connection *c, int status, const char *reason,
                      const JsonW *w) {
    mg_printf(c, "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                 "Content-Length: %lu\r\nCache-Control: no-store\r\n"
                 "Connection: close\r\n\r\n",
              status, reason, (unsigned long)strlen(jw_cstr(w)));
    mg_write(c, jw_cstr(w), strlen(jw_cstr(w)));
}

static void send_json_error(struct mg_connection *c, int status,
                            const char *reason, const char *msg) {
    JsonW w;
    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "error"); jw_str(&w, msg);
    jw_obj_close(&w);
    send_json(c, status, reason, &w);
    jw_free(&w);
}

/* read up to cap bytes from the request body; caller must allocate buf[cap+1].
   Returns byte count on success (buf[n] is NUL-terminated), -1 if body > cap. */
static int read_body(struct mg_connection *c, char *buf, int cap) {
    char probe[1];
    int n = 0, r = 0;
    while (n < cap && (r = mg_read(c, buf + n, (size_t)(cap - n))) > 0) n += r;
    if (n == cap && mg_read(c, probe, 1) > 0) return -1;
    buf[n] = 0;   /* NUL-terminate; caller allocates cap+1 */
    return n;
}

/* Bearer device token -> uid (>0) + machine tag; 0 = missing/invalid */
static long bearer_device(struct mg_connection *c, SrvDb *db,
                          char machine_out[64]) {
    const char *h = mg_get_header(c, "Authorization");
    if (!h || strncmp(h, "Bearer ", 7) != 0) return 0;
    return srv_auth_device_user(db, h + 7, machine_out);
}

/* a valid nid: exactly NID_LEN chars, all in the Crockford set the app mints */
static int nid_ok(const char *s) {
    size_t n = strlen(s);
    size_t i;
    if (n != NID_LEN) return 0;
    for (i = 0; i < n; i++) {
        char ch = s[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z'))) return 0;
    }
    return 1;
}

/* ---- POST /auth/device -------------------------------------------------- */

int h_auth_device(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    char body[4097];
    char token[SRV_TOKEN_CHARS + 1];
    char tkey[64];
    JsonValue *v = NULL;
    const char *user, *pass, *machine, *name;
    long uid;
    int n;

    /* device auth shares the web login throttle (same credentials guarded) */
    srv_app_throttle_key(c, tkey, sizeof tkey);
    if (!srv_auth_throttle_ok(db, tkey)) {
        send_json_error(c, 429, "Too Many Requests", "too many attempts");
        return 429;
    }

    n = read_body(c, body, 4096);
    if (n < 0) { send_json_error(c, 413, "Payload Too Large", "body too large"); return 413; }
    v = json_parse(body);
    user    = json_string(json_member(v, "user"));
    pass    = json_string(json_member(v, "pass"));
    machine = json_string(json_member(v, "machine"));
    name    = json_string(json_member(v, "name"));
    if (!user || !pass || !machine || !nid_ok(machine)) {
        json_free(v);
        send_json_error(c, 400, "Bad Request", "user, pass, machine (nid) required");
        return 400;
    }

    uid = srv_auth_device_create(db, user, pass, machine, name ? name : "", token);
    json_free(v);
    if (uid < 0) { send_json_error(c, 500, "Internal Server Error", "auth unavailable"); return 500; }
    if (uid == 0) {
        srv_auth_throttle_fail(db, tkey);
        send_json_error(c, 403, "Forbidden", "bad credentials");
        return 403;
    }
    srv_auth_throttle_clear(db, tkey);
    srv_auth_sweep(db);   /* housekeeping rides on successful device auth */
    {
        JsonW w;
        jw_init(&w);
        jw_obj_open(&w);
        jw_key(&w, "token"); jw_str(&w, token);
        jw_obj_close(&w);
        send_json(c, 200, "OK", &w);
        jw_free(&w);
    }
    return 200;
}

/* ---- POST /worlds -------------------------------------------------------- */

int h_worlds(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    char body[4097];
    char machine[64];
    JsonValue *v = NULL;
    const char *world_id, *name;
    long uid;
    int n, ok = 0;

    uid = bearer_device(c, db, machine);
    if (uid == 0) { send_json_error(c, 401, "Unauthorized", "device token required"); return 401; }

    n = read_body(c, body, 4096);
    if (n < 0) { send_json_error(c, 413, "Payload Too Large", "body too large"); return 413; }
    v = json_parse(body);
    world_id = json_string(json_member(v, "world_id"));
    name     = json_string(json_member(v, "name"));
    if (!world_id || !nid_ok(world_id) || (name && strlen(name) > 128)) {
        json_free(v);
        send_json_error(c, 400, "Bad Request", "world_id (nid) required; name <= 128");
        return 400;
    }

    srv_db_wlock(db);
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db->w,
                "INSERT INTO worlds(world_id,name,created_by,created_at) VALUES(?,?,?,?)"
                " ON CONFLICT(world_id) DO UPDATE SET name=excluded.name",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, world_id, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, name ? name : "", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)uid);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
    }
    srv_db_wunlock(db);
    json_free(v);

    if (!ok) { send_json_error(c, 500, "Internal Server Error", "world upsert failed"); return 500; }
    {
        JsonW w;
        jw_init(&w);
        jw_obj_open(&w);
        jw_key(&w, "ok"); jw_bool(&w, 1);
        jw_obj_close(&w);
        send_json(c, 200, "OK", &w);
        jw_free(&w);
    }
    return 200;
}

/* returns 1 if world_id is registered in the worlds table */
static int world_known(SrvDb *db, const char *world_id) {
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    int found = 0;
    r = srv_db_ropen(db);
    if (!r) return 0;
    if (sqlite3_prepare_v2(r,
            "SELECT 1 FROM worlds WHERE world_id=? LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, world_id, -1, SQLITE_STATIC);
        found = (sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
    }
    srv_db_rclose(r);
    return found;
}

/* ---- op validation (exported for srv_sync_test) -------------------------- */

#define SYNC_PAYLOAD_DEPTH_MAX 8

/* Deepest nesting in a payload subtree. Bounded so json_write_value can
   never reach JsonW's depth abort (JW_DEPTH_MAX) on hostile input. */
static int payload_depth(const JsonValue *v) {
    sol_u32 i;
    int d, m = 0;
    if (!v) return 0;
    if (v->type == JSON_ARRAY) {
        for (i = 0; i < v->u.array.count; i++) {
            d = payload_depth(v->u.array.items[i]);
            if (d > m) m = d;
        }
        return m + 1;
    }
    if (v->type == JSON_OBJECT) {
        for (i = 0; i < v->u.object.count; i++) {
            d = payload_depth(v->u.object.members[i].value);
            if (d > m) m = d;
        }
        return m + 1;
    }
    return 0;
}

int sync_op_valid(const JsonValue *op) {
    const char *client_op, *kind, *nid, *o;
    const JsonValue *payload;
    if (!op || op->type != JSON_OBJECT) return 0;
    client_op = json_string(json_member(op, "client_op"));
    kind      = json_string(json_member(op, "entity_kind"));
    nid       = json_string(json_member(op, "entity_nid"));
    o         = json_string(json_member(op, "op"));
    payload   = json_member(op, "payload");
    if (!client_op || !nid_ok(client_op)) return 0;
    if (!nid || !nid_ok(nid)) return 0;
    if (!kind || (strcmp(kind, "board") != 0 && strcmp(kind, "card") != 0)) return 0;
    if (!o || (strcmp(o, "create") != 0 && strcmp(o, "update") != 0
            && strcmp(o, "delete") != 0)) return 0;
    if (!payload || payload->type != JSON_OBJECT) return 0;
    /* payload size cap: bound the text field (the only unbounded one) and
       member count instead of re-serializing. The caps bound the dominant
       fields rather than the serialized total; a payload can legally exceed
       8192 serialized bytes by bounded amounts — deliberate (re-serializing
       to measure would double the work). */
    if (json_count(payload) > 64) return 0;
    if (payload_depth(payload) > SYNC_PAYLOAD_DEPTH_MAX) return 0;
    {
        const char *text = json_string(json_member(payload, "text"));
        if (text && strlen(text) > SYNC_PAYLOAD_CAP) return 0;
        text = json_string(json_member(payload, "title"));
        if (text && strlen(text) > 1024) return 0;
    }
    return 1;
}

/* ---- POST /sync/push ----------------------------------------------------- */

int h_sync_push(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    char machine[64];
    char *body;
    JsonValue *v = NULL;
    const JsonValue *ops;
    const char *world_id;
    long uid, last_id = 0;
    sol_u32 i, nops;
    int n;

    uid = bearer_device(c, db, machine);
    if (uid == 0) { send_json_error(c, 401, "Unauthorized", "device token required"); return 401; }

    body = (char *)malloc(SYNC_BODY_CAP + 1);
    if (!body) { send_json_error(c, 500, "Internal Server Error", "oom"); return 500; }
    n = read_body(c, body, SYNC_BODY_CAP);
    if (n < 0) { free(body); send_json_error(c, 413, "Payload Too Large", "body too large"); return 413; }

    v = json_parse(body);
    free(body);
    world_id = json_string(json_member(v, "world_id"));
    ops      = json_member(v, "ops");
    if (!world_id || !nid_ok(world_id) || !ops || ops->type != JSON_ARRAY
        || json_count(ops) > SYNC_OPS_MAX) {
        json_free(v);
        send_json_error(c, 400, "Bad Request", "world_id + ops[<=100] required");
        return 400;
    }
    if (!world_known(db, world_id)) {
        json_free(v);
        send_json_error(c, 400, "Bad Request", "unknown world");
        return 400;
    }

    nops = json_count(ops);
    /* validate ALL before appending ANY (all-or-nothing per request) */
    for (i = 0; i < nops; i++) {
        if (!sync_op_valid(json_index((JsonValue *)ops, i))) {
            json_free(v);
            send_json_error(c, 400, "Bad Request", "invalid op in batch");
            return 400;
        }
    }

    for (i = 0; i < nops; i++) {
        const JsonValue *op = json_index((JsonValue *)ops, i);
        SrvEventIn ev;
        JsonW pw;
        long id = 0;
        memset(&ev, 0, sizeof ev);
        ev.actor_id      = uid;
        ev.origin_device = machine;
        ev.world_id      = world_id;
        ev.client_op     = json_string(json_member(op, "client_op"));
        ev.entity_kind   = json_string(json_member(op, "entity_kind"));
        ev.entity_nid    = json_string(json_member(op, "entity_nid"));
        ev.op            = json_string(json_member(op, "op"));
        /* re-serialize the payload subtree via the writer so the stored text
           is exactly one canonical JSON object */
        jw_init(&pw);
        json_write_value(&pw, json_member(op, "payload"));
        ev.payload = jw_cstr(&pw);
        if (srv_events_append(db, &ev, &id) != 0) {
            jw_free(&pw);
            json_free(v);
            send_json_error(c, 500, "Internal Server Error", "append failed");
            return 500;
        }
        jw_free(&pw);
        if (id > last_id) last_id = id;
    }
    json_free(v);

    {
        JsonW w;
        jw_init(&w);
        jw_obj_open(&w);
        jw_key(&w, "cursor"); jw_num_long(&w, last_id);
        jw_obj_close(&w);
        send_json(c, 200, "OK", &w);
        jw_free(&w);
    }
    return 200;
}

/* ---- GET /sync/pull ------------------------------------------------------ */

int h_sync_pull(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    const struct mg_request_info *ri = mg_get_request_info(c);
    char machine[64], world[NID_LEN + 8], after_s[24];
    SrvEventOut *evs = NULL;
    long uid, after = 0, cursor;
    int count = 0, i;

    uid = bearer_device(c, db, machine);
    if (uid == 0) { send_json_error(c, 401, "Unauthorized", "device token required"); return 401; }

    world[0] = 0; after_s[0] = 0;
    if (ri->query_string) {
        if (mg_get_var(ri->query_string, strlen(ri->query_string), "world",
                       world, sizeof world) < 0) world[0] = 0;
        if (mg_get_var(ri->query_string, strlen(ri->query_string), "after",
                       after_s, sizeof after_s) >= 0) after = atol(after_s);
    }
    if (after < 0) after = 0;
    if (!nid_ok(world)) {
        send_json_error(c, 400, "Bad Request", "world (nid) required");
        return 400;
    }
    if (!world_known(db, world)) {
        send_json_error(c, 400, "Bad Request", "unknown world");
        return 400;
    }

    if (srv_events_after(db, world, after, SYNC_PULL_MAX, &evs, &count) != 0) {
        send_json_error(c, 500, "Internal Server Error", "query failed");
        return 500;
    }
    cursor = count > 0 ? evs[count - 1].id : after;

    {
        JsonW w;
        jw_init(&w);
        jw_obj_open(&w);
        jw_key(&w, "cursor"); jw_num_long(&w, cursor);
        jw_key(&w, "events"); jw_arr_open(&w);
        for (i = 0; i < count; i++) {
            jw_obj_open(&w);
            jw_key(&w, "id");          jw_num_long(&w, evs[i].id);
            jw_key(&w, "ts");          jw_num_long(&w, evs[i].ts);
            jw_key(&w, "actor");       jw_num_long(&w, evs[i].actor_id);
            jw_key(&w, "origin");      jw_str(&w, evs[i].origin_device);
            jw_key(&w, "entity_kind"); jw_str(&w, evs[i].entity_kind);
            jw_key(&w, "entity_nid");  jw_str(&w, evs[i].entity_nid);
            jw_key(&w, "op");          jw_str(&w, evs[i].op);
            jw_key(&w, "payload");     if (evs[i].payload && evs[i].payload[0]) jw_raw(&w, evs[i].payload); else jw_raw(&w, "{}");
            jw_obj_close(&w);
        }
        jw_arr_close(&w);
        jw_obj_close(&w);
        send_json(c, 200, "OK", &w);
        jw_free(&w);
    }
    srv_events_free(evs, count);
    return 200;
}
