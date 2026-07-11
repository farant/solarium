/* srv_oauth.h — OAuth 2.1 authorization server (sub-project 4a). The core is
   domain-quarantined: it treats scope/resource as opaque strings and is
   application-agnostic (no host-domain vocabulary). A host app supplies a scope registry + issuer via
   SrvOAuthCfg. Handlers register in srv_main.c's ROUTES[]; SrvApp is opaque
   here, reached through srv_app_db / srv_app_oauth_cfg (like srv_sync). */
#ifndef SRV_OAUTH_H
#define SRV_OAUTH_H

#include "srv_db.h"
#include <stddef.h>

struct mg_connection;

/* Host-supplied scope: the core validates requested scopes against this list,
   shows the description on the consent page, and advertises the scope name in
   discovery. It never interprets what a scope means. */
typedef struct { const char *scope; const char *description; } OAuthScope;

typedef struct {
    const char       *issuer;    /* absolute base URL, no trailing slash */
    const char       *resource;  /* protected-resource id, issuer + "/mcp" */
    const OAuthScope *scopes;
    int               nscopes;
} SrvOAuthCfg;

/* Implemented in srv_main.c (like srv_app_db): the host's OAuth config. */
SrvOAuthCfg *srv_app_oauth_cfg(void *app);

/* Pure helpers (exported for srv_oauth_test). */
/* 1 iff requested is non-empty and every space-separated scope is in cfg. */
int oauth_scope_subset(const SrvOAuthCfg *cfg, const char *requested);
/* 1 iff uri exactly matches one space-separated entry of allowlist. */
int oauth_redirect_allowed(const char *allowlist, const char *uri);

/* Handlers (Tasks 5-9), registered in srv_main.c ROUTES[]. */
int h_oauth_meta          (struct mg_connection *c, void *app);
int h_oauth_resource      (struct mg_connection *c, void *app);
int h_oauth_register      (struct mg_connection *c, void *app);
int h_oauth_authorize_get (struct mg_connection *c, void *app);
int h_oauth_authorize_post(struct mg_connection *c, void *app);
int h_oauth_token         (struct mg_connection *c, void *app);

/* Resource-server hook for 4b: resolve a presented access token to its user +
   granted scope. Returns uid (>0) for a valid unexpired access token and
   copies scope into scope_out (scope_cap bytes); 0 otherwise. */
long srv_oauth_token_user(SrvDb *db, const char *token,
                          char *scope_out, size_t scope_cap);

#endif /* SRV_OAUTH_H */
