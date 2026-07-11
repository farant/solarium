/* srv_oauth.c — see srv_oauth.h. OAuth 2.1 authorization server. Strict C89.
   Self-contained + domain-quarantined: no board/world/card/scene vocabulary.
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
