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

/* read up to cap bytes; returns length, or -1 if the body exceeds cap */
static int read_body(struct mg_connection *c, char *buf, int cap) {
    char probe[1];
    int n = 0, r = 0;
    while (n < cap && (r = mg_read(c, buf + n, (size_t)(cap - n))) > 0) n += r;
    if (n == cap && mg_read(c, probe, 1) > 0) return -1;
    buf[n < cap ? n : cap - 1] = 0;   /* NUL for json_parse; body is text */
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
    char body[4096];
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

    n = read_body(c, body, (int)sizeof body);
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
    char body[4096];
    char machine[64];
    JsonValue *v = NULL;
    const char *world_id, *name;
    long uid;
    int n, ok = 0;

    uid = bearer_device(c, db, machine);
    if (uid == 0) { send_json_error(c, 401, "Unauthorized", "device token required"); return 401; }

    n = read_body(c, body, (int)sizeof body);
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

/* ---- Task 5 stubs ------------------------------------------------------- */

int h_sync_push(struct mg_connection *c, void *app) {
    (void)app;
    send_json_error(c, 501, "Not Implemented", "not yet");
    return 501;
}

int h_sync_pull(struct mg_connection *c, void *app) {
    (void)app;
    send_json_error(c, 501, "Not Implemented", "not yet");
    return 501;
}
