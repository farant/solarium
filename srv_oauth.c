/* srv_oauth.c — see srv_oauth.h. OAuth 2.1 authorization server. Strict C89.
   Self-contained + domain-quarantined: no host-application vocabulary.
   Handlers arrive across Tasks 5-9; this file starts with the pure helpers. */
#include "srv_oauth.h"
#include "srv_auth.h"   /* SRV_TOKEN_CHARS, srv_token_mint/hash */
#include "srv_web.h"    /* Sb, sb_*, web_page_error (generic) */
#include "srv_sync.h"   /* srv_app_db */
#include "pkce.h"
#include "sha256.h"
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

/* ---- HTML/redirect senders (first used in h_oauth_authorize_get) --------- */

static void send_html(struct mg_connection *c, int status, const char *reason,
                      const Sb *b) {
    mg_printf(c, "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Cache-Control: no-store\r\nConnection: close\r\n"
                 "Content-Length: %lu\r\n\r\n",
              status, reason, (unsigned long)b->len);
    mg_write(c, b->buf, b->len);
}

/* An OAuth error PAGE (used only when we cannot safely redirect, e.g. an
   unvalidated redirect_uri). Reuses the generic web_page_error chrome. */
static void send_err_page(struct mg_connection *c, int status,
                          const char *reason, const char *msg) {
    Sb b;
    sb_init(&b);
    web_page_error(&b, status, msg);
    send_html(c, status, reason, &b);
    sb_free(&b);
}

static void send_redirect(struct mg_connection *c, const char *loc,
                          const char *set_cookie) {
    mg_printf(c, "HTTP/1.1 302 Found\r\nLocation: %s\r\n%s"
                 "Content-Length: 0\r\nConnection: close\r\n\r\n",
              loc, set_cookie ? set_cookie : "");
}

/* copy a query var into out (cap); out[0]=0 if absent. */
static void qvar(const struct mg_request_info *ri, const char *name,
                 char *out, size_t cap) {
    const char *q = ri->query_string ? ri->query_string : "";
    if (mg_get_var(q, strlen(q), name, out, cap) < 0) out[0] = 0;
}

/* Look up a client's redirect-uri allowlist + display name. 1 if found. */
static int client_lookup(SrvDb *db, const char *client_id,
                         char *uris, size_t uris_cap, char *name, size_t name_cap) {
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    int found = 0;
    uris[0] = 0; name[0] = 0;
    r = srv_db_ropen(db);
    if (!r) return 0;
    if (sqlite3_prepare_v2(r,
            "SELECT redirect_uris,name FROM oauth_clients WHERE client_id=?",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, client_id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *u  = (const char *)sqlite3_column_text(st, 0);
            const char *nm = (const char *)sqlite3_column_text(st, 1);
            if (u)  { strncpy(uris, u,  uris_cap - 1);  uris[uris_cap - 1] = 0; }
            if (nm) { strncpy(name, nm, name_cap - 1);  name[name_cap - 1] = 0; }
            found = 1;
        }
        sqlite3_finalize(st);
    }
    srv_db_rclose(r);
    return found;
}

/* The logged-in uid for this request's sid cookie (0 if none). If tok_out is
   non-NULL it receives the raw cookie token. */
static long oauth_session(struct mg_connection *c, SrvDb *db,
                          char tok_out[SRV_TOKEN_CHARS + 1]) {
    const char *hdr = mg_get_header(c, "Cookie");
    char tok[SRV_TOKEN_CHARS + 1];
    if (tok_out) tok_out[0] = 0;
    if (!hdr) return 0;
    if (mg_get_cookie(hdr, "sid", tok, sizeof tok) < 0) return 0;
    if (tok_out) strcpy(tok_out, tok);
    return srv_auth_session_user(db, tok);
}

/* Read-or-mint this session's CSRF token (stored in sessions.csrf). */
static void session_csrf(SrvDb *db, const char *sid, char out[SRV_TOKEN_CHARS + 1]) {
    unsigned char th[32], dummy[32];
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    out[0] = 0;
    if (srv_token_hash(sid, th) != 0) return;
    r = srv_db_ropen(db);
    if (r) {
        if (sqlite3_prepare_v2(r, "SELECT csrf FROM sessions WHERE token_hash=?",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, th, 32, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char *cv = (const char *)sqlite3_column_text(st, 0);
                if (cv) { strncpy(out, cv, SRV_TOKEN_CHARS); out[SRV_TOKEN_CHARS] = 0; }
            }
            sqlite3_finalize(st);
        }
        srv_db_rclose(r);
    }
    if (out[0]) return;                       /* already had one */
    srv_token_mint(out, dummy);               /* mint + persist */
    st = NULL;
    srv_db_wlock(db);
    if (sqlite3_prepare_v2(db->w, "UPDATE sessions SET csrf=? WHERE token_hash=?",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, out, -1, SQLITE_STATIC);
        sqlite3_bind_blob(st, 2, th, 32, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    srv_db_wunlock(db);
}

/* A hidden <input> with an HTML-escaped value. */
static void hidden(Sb *b, const char *name, const char *val) {
    sb_puts(b, "<input type=\"hidden\" name=\"");
    sb_puts(b, name);
    sb_puts(b, "\" value=\"");
    sb_put_html(b, val ? val : "");
    sb_puts(b, "\">");
}

int h_oauth_authorize_get(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    SrvOAuthCfg *cfg = srv_app_oauth_cfg(app);
    const struct mg_request_info *ri = mg_get_request_info(c);
    char client_id[64], redirect_uri[512], scope[256], state[256];
    char challenge[128], method[16], resource[560];
    char uris[2048], cname[256], sid[SRV_TOKEN_CHARS + 1], csrf[SRV_TOKEN_CHARS + 1];
    long uid;
    Sb page;
    int i;

    qvar(ri, "client_id", client_id, sizeof client_id);
    qvar(ri, "redirect_uri", redirect_uri, sizeof redirect_uri);
    qvar(ri, "scope", scope, sizeof scope);
    qvar(ri, "state", state, sizeof state);
    qvar(ri, "code_challenge", challenge, sizeof challenge);
    qvar(ri, "code_challenge_method", method, sizeof method);
    qvar(ri, "resource", resource, sizeof resource);

    /* Client + redirect_uri first: a bad one means NO redirect, just a page. */
    if (!client_id[0] || !client_lookup(db, client_id, uris, sizeof uris, cname, sizeof cname)) {
        send_err_page(c, 400, "Bad Request", "Unknown client.");
        return 400;
    }
    if (!oauth_redirect_allowed(uris, redirect_uri)) {
        send_err_page(c, 400, "Bad Request", "Invalid redirect_uri.");
        return 400;
    }

    /* From here, other errors redirect back to the (validated) redirect_uri. */
    {
        char enc_state[512], loc[1200];
        const char *err = 0;
        if (strcmp(method, "S256") != 0 || !challenge[0]) err = "invalid_request";
        else if (!oauth_scope_subset(cfg, scope)) err = "invalid_scope";
        else if (resource[0] && strcmp(resource, cfg->resource) != 0) err = "invalid_target";
        if (err) {
            mg_url_encode(state, enc_state, sizeof enc_state);
            sprintf(loc, "%s?error=%s&state=%s", redirect_uri, err, enc_state);
            send_redirect(c, loc, NULL);
            return 302;
        }
    }

    /* Require a web session; else bounce through /login?next=<this URL>.
       Guard the length: ri->query_string is attacker-controlled and unbounded,
       so refuse to build an oversized self (degrade to a plain /login). */
    uid = oauth_session(c, db, sid);
    if (uid <= 0) {
        char self[2048], enc[6200], loc[6300];
        const char *q = ri->query_string ? ri->query_string : "";
        if (strlen(ri->local_uri) + strlen(q) + 2 > sizeof self) {
            send_redirect(c, "/login", NULL);
            return 302;
        }
        sprintf(self, "%s?%s", ri->local_uri, q);
        mg_url_encode(self, enc, sizeof enc);   /* worst case ~3x; enc holds 3x self */
        sprintf(loc, "/login?next=%s", enc);
        send_redirect(c, loc, NULL);
        return 302;
    }

    session_csrf(db, sid, csrf);

    /* Consent page. */
    sb_init(&page);
    sb_puts(&page, "<!doctype html><meta charset=utf-8><title>Authorize</title>"
                   "<style>body{font-family:system-ui;max-width:34rem;margin:3rem auto;padding:0 1rem}"
                   "button{font-size:1rem;padding:.5rem 1rem;margin-right:.5rem}</style>"
                   "<h1>Authorize access</h1><p><strong>");
    sb_put_html(&page, cname[0] ? cname : client_id);
    sb_puts(&page, "</strong> is requesting access to your account:</p><ul>");
    for (i = 0; i < cfg->nscopes; i++) {
        /* show only the requested scopes' descriptions */
        const char *sc = cfg->scopes[i].scope;
        if (oauth_redirect_allowed(scope, sc)   /* reuse: exact token-in-list test */) {
            sb_puts(&page, "<li>");
            sb_put_html(&page, cfg->scopes[i].description);
            sb_puts(&page, "</li>");
        }
    }
    sb_puts(&page, "</ul><form method=\"post\" action=\"/oauth/authorize\">");
    hidden(&page, "client_id", client_id);
    hidden(&page, "redirect_uri", redirect_uri);
    hidden(&page, "scope", scope);
    hidden(&page, "state", state);
    hidden(&page, "code_challenge", challenge);
    hidden(&page, "resource", resource);
    hidden(&page, "csrf", csrf);
    sb_puts(&page, "<button type=\"submit\" name=\"decision\" value=\"allow\">Allow</button>"
                   "<button type=\"submit\" name=\"decision\" value=\"deny\">Deny</button>"
                   "</form>");
    send_html(c, 200, "OK", &page);
    sb_free(&page);
    return 200;
}

int h_oauth_authorize_post(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    SrvOAuthCfg *cfg = srv_app_oauth_cfg(app);
    char body[4096];
    char client_id[64], redirect_uri[512], scope[256], state[256];
    char challenge[128], resource[560], form_csrf[128], decision[16];
    char uris[2048], cname[256], sid[SRV_TOKEN_CHARS + 1], real_csrf[SRV_TOKEN_CHARS + 1];
    char code[SRV_TOKEN_CHARS + 1], enc_state[512], loc[1200];
    unsigned char code_h[32];
    long uid, now;
    int n, ok = 0;
    sqlite3_stmt *st = NULL;

    n = read_body(c, body, (int)sizeof body);
    if (n < 0) { send_err_page(c, 413, "Payload Too Large", "Request too large."); return 413; }

    uid = oauth_session(c, db, sid);
    if (uid <= 0) { send_redirect(c, "/login", NULL); return 302; }

    if (mg_get_var(body, (size_t)n, "client_id", client_id, sizeof client_id) < 0) client_id[0] = 0;
    if (mg_get_var(body, (size_t)n, "redirect_uri", redirect_uri, sizeof redirect_uri) < 0) redirect_uri[0] = 0;
    if (mg_get_var(body, (size_t)n, "scope", scope, sizeof scope) < 0) scope[0] = 0;
    if (mg_get_var(body, (size_t)n, "state", state, sizeof state) < 0) state[0] = 0;
    if (mg_get_var(body, (size_t)n, "code_challenge", challenge, sizeof challenge) < 0) challenge[0] = 0;
    if (mg_get_var(body, (size_t)n, "resource", resource, sizeof resource) < 0) resource[0] = 0;
    if (mg_get_var(body, (size_t)n, "csrf", form_csrf, sizeof form_csrf) < 0) form_csrf[0] = 0;
    if (mg_get_var(body, (size_t)n, "decision", decision, sizeof decision) < 0) decision[0] = 0;

    /* CSRF: constant-time compare against the session's stored token. */
    session_csrf(db, sid, real_csrf);
    if (strlen(form_csrf) != SRV_TOKEN_CHARS
        || !sha256_ct_equal(form_csrf, real_csrf, SRV_TOKEN_CHARS)) {
        send_err_page(c, 403, "Forbidden", "Invalid or missing CSRF token.");
        return 403;
    }

    /* Re-validate client + redirect_uri against the DB (never trust the POST). */
    if (!client_id[0] || !client_lookup(db, client_id, uris, sizeof uris, cname, sizeof cname)
        || !oauth_redirect_allowed(uris, redirect_uri)) {
        send_err_page(c, 400, "Bad Request", "Invalid client or redirect_uri.");
        return 400;
    }
    if (!oauth_scope_subset(cfg, scope) || !challenge[0]) {
        send_err_page(c, 400, "Bad Request", "Invalid scope or challenge.");
        return 400;
    }
    if (resource[0] && strcmp(resource, cfg->resource) != 0) {
        send_err_page(c, 400, "Bad Request", "Invalid resource.");
        return 400;
    }

    mg_url_encode(state, enc_state, sizeof enc_state);

    if (strcmp(decision, "allow") != 0) {          /* Deny (or anything else) */
        sprintf(loc, "%s?error=access_denied&state=%s", redirect_uri, enc_state);
        send_redirect(c, loc, NULL);
        return 302;
    }

    /* Allow: mint + store a single-use code (hash at rest), 60s TTL. */
    srv_token_mint(code, code_h);
    now = (long)time(NULL);
    srv_db_wlock(db);
    if (sqlite3_prepare_v2(db->w,
            "INSERT INTO oauth_codes(code_hash,client_id,uid,redirect_uri,scope,"
            "code_challenge,resource,expires_at) VALUES(?,?,?,?,?,?,?,?)",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, code_h, 32, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, client_id, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)uid);
        sqlite3_bind_text(st, 4, redirect_uri, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, scope, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 6, challenge, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 7, resource, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)(now + 60));
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
    }
    srv_db_wunlock(db);
    if (!ok) { send_err_page(c, 500, "Internal Server Error", "Could not issue code."); return 500; }

    sprintf(loc, "%s?code=%s&state=%s", redirect_uri, code, enc_state);
    send_redirect(c, loc, NULL);
    return 302;
}

/* ---- token endpoint (Task 9) -------------------------------------------- */

/* Emit the RFC 6749 token response (access + refresh) and store both hashed. */
static void issue_tokens(struct mg_connection *c, SrvDb *db, const char *client_id,
                         long uid, const char *scope, const char *resource) {
    char access[SRV_TOKEN_CHARS + 1], refresh[SRV_TOKEN_CHARS + 1];
    unsigned char ah[32], rh[32];
    long now = (long)time(NULL);
    sqlite3_stmt *st = NULL;
    JsonW w;

    srv_token_mint(access, ah);
    srv_token_mint(refresh, rh);

    srv_db_wlock(db);
    if (sqlite3_prepare_v2(db->w,
            "INSERT INTO oauth_tokens(token_hash,kind,client_id,uid,scope,resource,refresh_of,expires_at)"
            " VALUES(?, 'access', ?, ?, ?, ?, '', ?)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, ah, 32, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, client_id, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)uid);
        sqlite3_bind_text(st, 4, scope, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, resource, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)(now + 3600));
        sqlite3_step(st); sqlite3_finalize(st); st = NULL;
    }
    if (sqlite3_prepare_v2(db->w,
            "INSERT INTO oauth_tokens(token_hash,kind,client_id,uid,scope,resource,refresh_of,expires_at)"
            " VALUES(?, 'refresh', ?, ?, ?, ?, '', ?)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, rh, 32, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, client_id, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)uid);
        sqlite3_bind_text(st, 4, scope, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, resource, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 6, (sqlite3_int64)(now + 2592000));
        sqlite3_step(st); sqlite3_finalize(st);
    }
    srv_db_wunlock(db);

    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "access_token");  jw_str(&w, access);
    jw_key(&w, "token_type");    jw_str(&w, "Bearer");
    jw_key(&w, "expires_in");    jw_num_long(&w, 3600);
    jw_key(&w, "refresh_token"); jw_str(&w, refresh);
    jw_key(&w, "scope");         jw_str(&w, scope);
    jw_obj_close(&w);
    send_json(c, 200, "OK", &w);
    jw_free(&w);
}

static int grant_auth_code(struct mg_connection *c, SrvDb *db, const char *body, int n) {
    char code[128], redirect_uri[512], client_id[64], verifier[256];
    char st_client[64], st_redirect[512], st_scope[256], st_challenge[128], st_resource[560];
    unsigned char code_h[32];
    long uid = 0, exp = 0;
    int found = 0;
    sqlite3_stmt *st = NULL;

    if (mg_get_var(body, (size_t)n, "code", code, sizeof code) < 0) code[0] = 0;
    if (mg_get_var(body, (size_t)n, "redirect_uri", redirect_uri, sizeof redirect_uri) < 0) redirect_uri[0] = 0;
    if (mg_get_var(body, (size_t)n, "client_id", client_id, sizeof client_id) < 0) client_id[0] = 0;
    if (mg_get_var(body, (size_t)n, "code_verifier", verifier, sizeof verifier) < 0) verifier[0] = 0;

    if (srv_token_hash(code, code_h) != 0) {
        send_json_err(c, 400, "Bad Request", "invalid_grant", "bad code");
        return 400;
    }
    /* SELECT then DELETE under one write lock: single-use, race-free. */
    srv_db_wlock(db);
    if (sqlite3_prepare_v2(db->w,
            "SELECT client_id,uid,redirect_uri,scope,code_challenge,resource,expires_at"
            " FROM oauth_codes WHERE code_hash=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, code_h, 32, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            strncpy(st_client,    (const char *)sqlite3_column_text(st, 0), sizeof st_client - 1);    st_client[sizeof st_client - 1] = 0;
            uid = (long)sqlite3_column_int64(st, 1);
            strncpy(st_redirect,  (const char *)sqlite3_column_text(st, 2), sizeof st_redirect - 1);  st_redirect[sizeof st_redirect - 1] = 0;
            strncpy(st_scope,     (const char *)sqlite3_column_text(st, 3), sizeof st_scope - 1);     st_scope[sizeof st_scope - 1] = 0;
            strncpy(st_challenge, (const char *)sqlite3_column_text(st, 4), sizeof st_challenge - 1); st_challenge[sizeof st_challenge - 1] = 0;
            strncpy(st_resource,  (const char *)sqlite3_column_text(st, 5), sizeof st_resource - 1);  st_resource[sizeof st_resource - 1] = 0;
            exp = (long)sqlite3_column_int64(st, 6);
            found = 1;
        }
        sqlite3_finalize(st); st = NULL;
    }
    if (found) {   /* spend it regardless of later validation */
        if (sqlite3_prepare_v2(db->w, "DELETE FROM oauth_codes WHERE code_hash=?", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, code_h, 32, SQLITE_STATIC);
            sqlite3_step(st); sqlite3_finalize(st);
        }
    }
    srv_db_wunlock(db);

    if (!found || exp <= (long)time(NULL)) {
        send_json_err(c, 400, "Bad Request", "invalid_grant", "unknown or expired code");
        return 400;
    }
    if (strcmp(client_id, st_client) != 0 || strcmp(redirect_uri, st_redirect) != 0) {
        send_json_err(c, 400, "Bad Request", "invalid_grant", "client/redirect mismatch");
        return 400;
    }
    if (!pkce_s256_verify(verifier, st_challenge)) {
        send_json_err(c, 400, "Bad Request", "invalid_grant", "PKCE verification failed");
        return 400;
    }
    issue_tokens(c, db, st_client, uid, st_scope, st_resource);
    return 200;
}

static int grant_refresh(struct mg_connection *c, SrvDb *db, const char *body, int n) {
    char refresh[128], client_id[64];
    char st_client[64], st_scope[256], st_resource[560];
    unsigned char rh[32];
    long uid = 0, exp = 0;
    int found = 0, spent = 0;
    sqlite3_stmt *st = NULL;

    if (mg_get_var(body, (size_t)n, "refresh_token", refresh, sizeof refresh) < 0) refresh[0] = 0;
    if (mg_get_var(body, (size_t)n, "client_id", client_id, sizeof client_id) < 0) client_id[0] = 0;

    if (srv_token_hash(refresh, rh) != 0) {
        send_json_err(c, 400, "Bad Request", "invalid_grant", "bad refresh token");
        return 400;
    }
    srv_db_wlock(db);
    if (sqlite3_prepare_v2(db->w,
            "SELECT client_id,uid,scope,resource,expires_at FROM oauth_tokens"
            " WHERE token_hash=? AND kind='refresh'", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, rh, 32, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            strncpy(st_client,   (const char *)sqlite3_column_text(st, 0), sizeof st_client - 1);   st_client[sizeof st_client - 1] = 0;
            uid = (long)sqlite3_column_int64(st, 1);
            strncpy(st_scope,    (const char *)sqlite3_column_text(st, 2), sizeof st_scope - 1);    st_scope[sizeof st_scope - 1] = 0;
            strncpy(st_resource, (const char *)sqlite3_column_text(st, 3), sizeof st_resource - 1); st_resource[sizeof st_resource - 1] = 0;
            exp = (long)sqlite3_column_int64(st, 4);
            found = 1;
        }
        sqlite3_finalize(st); st = NULL;
    }
    if (found) {   /* rotate: delete the presented refresh token */
        if (sqlite3_prepare_v2(db->w, "DELETE FROM oauth_tokens WHERE token_hash=?", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_blob(st, 1, rh, 32, SQLITE_STATIC);
            spent = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
    }
    srv_db_wunlock(db);

    if (!found || !spent || exp <= (long)time(NULL) || strcmp(client_id, st_client) != 0) {
        send_json_err(c, 400, "Bad Request", "invalid_grant", "invalid refresh token");
        return 400;
    }
    issue_tokens(c, db, st_client, uid, st_scope, st_resource);
    return 200;
}

int h_oauth_token(struct mg_connection *c, void *app) {
    SrvDb *db = srv_app_db(app);
    char body[4096], grant[48];
    int n;

    n = read_body(c, body, (int)sizeof body);
    if (n < 0) { send_json_err(c, 413, "Payload Too Large", "invalid_request", "body too large"); return 413; }
    if (mg_get_var(body, (size_t)n, "grant_type", grant, sizeof grant) < 0) grant[0] = 0;

    if (strcmp(grant, "authorization_code") == 0) return grant_auth_code(c, db, body, n);
    if (strcmp(grant, "refresh_token") == 0)      return grant_refresh(c, db, body, n);
    send_json_err(c, 400, "Bad Request", "unsupported_grant_type", "unsupported grant_type");
    return 400;
}

/* ---- resource-server hook (for 4b) -------------------------------------- */

long srv_oauth_token_user(SrvDb *db, const char *token,
                          char *scope_out, size_t scope_cap) {
    unsigned char th[32];
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    long uid = 0, exp = 0;

    if (scope_out && scope_cap) scope_out[0] = 0;
    if (srv_token_hash(token, th) != 0) return 0;
    r = srv_db_ropen(db);
    if (!r) return 0;
    if (sqlite3_prepare_v2(r,
            "SELECT uid,scope,expires_at FROM oauth_tokens WHERE token_hash=? AND kind='access'",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_blob(st, 1, th, 32, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            uid = (long)sqlite3_column_int64(st, 0);
            if (scope_out && scope_cap) {
                const char *sc = (const char *)sqlite3_column_text(st, 1);
                strncpy(scope_out, sc ? sc : "", scope_cap - 1);
                scope_out[scope_cap - 1] = 0;
            }
            exp = (long)sqlite3_column_int64(st, 2);
        }
        sqlite3_finalize(st);
    }
    srv_db_rclose(r);
    if (uid && exp <= (long)time(NULL)) return 0;
    return uid;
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
