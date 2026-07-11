/* srv_oauth.c — see srv_oauth.h. OAuth 2.1 authorization server. Strict C89.
   Self-contained + domain-quarantined: no host-application vocabulary.
   Handlers arrive across Tasks 5-9; this file starts with the pure helpers. */
#include "srv_oauth.h"
#include "srv_auth.h"   /* SRV_TOKEN_CHARS, srv_token_mint/hash */
#include "srv_web.h"    /* Sb, sb_*, web_page_error (generic) */
#include "srv_sync.h"   /* srv_app_db */
#include "pkce.h"
#include "json.h"

#include <civetweb.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- pure helpers ------------------------------------------------------- */

int oauth_scope_subset(const SrvOAuthCfg *cfg, const char *requested) {
    const char *p = requested;
    int any = 0;
    if (!p) return 0;
    while (*p) {
        const char *sp;
        size_t seg;
        int i, ok = 0;
        while (*p == ' ') p++;
        if (!*p) break;
        sp = p;
        while (*p && *p != ' ') p++;
        seg = (size_t)(p - sp);
        for (i = 0; i < cfg->nscopes; i++) {
            if (strlen(cfg->scopes[i].scope) == seg
                && memcmp(sp, cfg->scopes[i].scope, seg) == 0) { ok = 1; break; }
        }
        if (!ok) return 0;
        any = 1;
    }
    return any;
}

int oauth_redirect_allowed(const char *allowlist, const char *uri) {
    const char *p = allowlist;
    size_t ulen;
    if (!allowlist || !uri || !uri[0]) return 0;
    ulen = strlen(uri);
    while (*p) {
        const char *sp;
        size_t seg;
        while (*p == ' ') p++;
        if (!*p) break;
        sp = p;
        while (*p && *p != ' ') p++;
        seg = (size_t)(p - sp);
        if (seg == ulen && memcmp(sp, uri, seg) == 0) return 1;
    }
    return 0;
}

/* ---- local response helpers (mirror srv_sync.c's send_json) ------------- */

static void send_json(struct mg_connection *c, int status, const char *reason,
                      JsonW *w) {
    const char *s = jw_cstr(w);
    mg_printf(c, "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                 "Cache-Control: no-store\r\nConnection: close\r\n"
                 "Content-Length: %lu\r\n\r\n",
              status, reason, (unsigned long)strlen(s));
    mg_write(c, s, strlen(s));
}

/* RFC 6749 token/registration error shape. */
static void send_json_err(struct mg_connection *c, int status, const char *reason,
                          const char *error, const char *desc) {
    JsonW w;
    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "error");             jw_str(&w, error);
    jw_key(&w, "error_description"); jw_str(&w, desc);
    jw_obj_close(&w);
    send_json(c, status, reason, &w);
    jw_free(&w);
}

/* Drain the request body into buf (cap incl. NUL). Returns length, or -1 if
   it would overflow. */
static int read_body(struct mg_connection *c, char *buf, int cap) {
    int n = 0, r;
    char probe[1];
    while (n < cap - 1 && (r = mg_read(c, buf + n, (size_t)(cap - 1 - n))) > 0) n += r;
    buf[n] = 0;
    if (n == cap - 1 && mg_read(c, probe, 1) > 0) return -1;
    return n;
}

/* ---- discovery ---------------------------------------------------------- */

int h_oauth_meta(struct mg_connection *c, void *app) {
    SrvOAuthCfg *cfg = srv_app_oauth_cfg(app);
    JsonW w;
    char url[1024];
    int i;

    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "issuer"); jw_str(&w, cfg->issuer);
    sprintf(url, "%s/oauth/authorize", cfg->issuer);
    jw_key(&w, "authorization_endpoint"); jw_str(&w, url);
    sprintf(url, "%s/oauth/token", cfg->issuer);
    jw_key(&w, "token_endpoint"); jw_str(&w, url);
    sprintf(url, "%s/oauth/register", cfg->issuer);
    jw_key(&w, "registration_endpoint"); jw_str(&w, url);
    jw_key(&w, "scopes_supported"); jw_arr_open(&w);
    for (i = 0; i < cfg->nscopes; i++) jw_str(&w, cfg->scopes[i].scope);
    jw_arr_close(&w);
    jw_key(&w, "response_types_supported"); jw_arr_open(&w);
    jw_str(&w, "code"); jw_arr_close(&w);
    jw_key(&w, "grant_types_supported"); jw_arr_open(&w);
    jw_str(&w, "authorization_code"); jw_str(&w, "refresh_token"); jw_arr_close(&w);
    jw_key(&w, "code_challenge_methods_supported"); jw_arr_open(&w);
    jw_str(&w, "S256"); jw_arr_close(&w);
    jw_key(&w, "token_endpoint_auth_methods_supported"); jw_arr_open(&w);
    jw_str(&w, "none"); jw_arr_close(&w);
    jw_obj_close(&w);
    send_json(c, 200, "OK", &w);
    jw_free(&w);
    return 200;
}

int h_oauth_resource(struct mg_connection *c, void *app) {
    SrvOAuthCfg *cfg = srv_app_oauth_cfg(app);
    JsonW w;
    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "resource"); jw_str(&w, cfg->resource);
    jw_key(&w, "authorization_servers"); jw_arr_open(&w);
    jw_str(&w, cfg->issuer); jw_arr_close(&w);
    jw_obj_close(&w);
    send_json(c, 200, "OK", &w);
    jw_free(&w);
    return 200;
}

/* ---- registration (RFC 7591) -------------------------------------------- */

int h_oauth_register(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    char body[4096];
    char client_id[SRV_TOKEN_CHARS + 1];
    unsigned char dummy[32];
    JsonValue *v, *arr;
    const char *name;
    Sb uris;
    sol_u32 i, cnt;
    long now;
    int n, ok = 0;
    sqlite3_stmt *st = NULL;

    n = read_body(c, body, (int)sizeof body);
    if (n < 0) { send_json_err(c, 413, "Payload Too Large", "invalid_request", "body too large"); return 413; }
    v = json_parse(body);
    if (!v) { send_json_err(c, 400, "Bad Request", "invalid_request", "invalid JSON"); return 400; }

    arr = json_member(v, "redirect_uris");
    if (!arr || arr->type != JSON_ARRAY || json_count(arr) == 0) {
        json_free(v);
        send_json_err(c, 400, "Bad Request", "invalid_redirect_uri", "redirect_uris required");
        return 400;
    }
    cnt = json_count(arr);
    if (cnt > 8) {
        json_free(v);
        send_json_err(c, 400, "Bad Request", "invalid_redirect_uri", "too many redirect_uris");
        return 400;
    }
    sb_init(&uris);
    for (i = 0; i < cnt; i++) {
        const char *u = json_string(json_index(arr, i));
        if (!u || (strncmp(u, "http://", 7) != 0 && strncmp(u, "https://", 8) != 0)
            || strlen(u) > 400) {
            sb_free(&uris); json_free(v);
            send_json_err(c, 400, "Bad Request", "invalid_redirect_uri",
                          "redirect_uri must be an absolute http(s) URL");
            return 400;
        }
        if (i) sb_puts(&uris, " ");
        sb_puts(&uris, u);
    }
    name = json_string(json_member(v, "client_name"));

    srv_token_mint(client_id, dummy);   /* client_id is public; hash unused */
    now = (long)time(NULL);

    srv_db_wlock(db);
    if (sqlite3_prepare_v2(db->w,
            "INSERT INTO oauth_clients(client_id,name,redirect_uris,created_at)"
            " VALUES(?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, client_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, name ? name : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, uris.buf, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)now);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    srv_db_wunlock(db);

    if (!ok) {
        sb_free(&uris); json_free(v);
        send_json_err(c, 500, "Internal Server Error", "server_error", "client store failed");
        return 500;
    }
    {
        JsonW w;
        jw_init(&w);
        jw_obj_open(&w);
        jw_key(&w, "client_id"); jw_str(&w, client_id);
        jw_key(&w, "client_id_issued_at"); jw_num_long(&w, now);
        jw_key(&w, "redirect_uris"); jw_arr_open(&w);
        for (i = 0; i < cnt; i++) jw_str(&w, json_string(json_index(arr, i)));
        jw_arr_close(&w);
        jw_key(&w, "token_endpoint_auth_method"); jw_str(&w, "none");
        jw_key(&w, "grant_types"); jw_arr_open(&w);
        jw_str(&w, "authorization_code"); jw_str(&w, "refresh_token"); jw_arr_close(&w);
        jw_obj_close(&w);
        send_json(c, 201, "Created", &w);
        jw_free(&w);
    }
    sb_free(&uris); json_free(v);
    return 201;
}
