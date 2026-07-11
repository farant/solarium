/* srv_oauth.c — see srv_oauth.h. OAuth 2.1 authorization server. Strict C89.
   Self-contained + domain-quarantined: no host-application vocabulary.
   Handlers arrive across Tasks 5-9; this file starts with the pure helpers. */
#include "srv_oauth.h"
#include "srv_auth.h"   /* SRV_TOKEN_CHARS, srv_token_mint/hash */
#include "srv_web.h"    /* Sb, sb_*, web_page_error (generic) */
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
