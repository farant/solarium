/* srv_oauth_test.c — pure OAuth helpers: scope-subset validation and
   redirect_uri allowlist matching. Built by `build.sh srvoauthtest`.
   Linker stubs for srv_main.c accessors (srv_oauth.c handlers call them
   but this test binary only exercises the pure helpers, never a handler). */
#include "srv_oauth.h"
#include "srv_sync.h"
#include <stdio.h>
#include <string.h>
#include <civetweb.h>

/* Stubs: the handlers in srv_oauth.c reference these, but this test binary
   never calls a handler — the linker just needs the symbols resolved. */
SrvDb *srv_app_db(void *app) { (void)app; return NULL; }
SrvOAuthCfg *srv_app_oauth_cfg(void *app) { (void)app; return NULL; }
void srv_app_throttle_key(struct mg_connection *c, char *out, size_t cap) {
    (void)c;
    if (out && cap) { strncpy(out, "test", cap - 1); out[cap - 1] = 0; }
}

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

int main(void) {
    static const OAuthScope scopes[] = {
        { "boards:read",  "Read your boards and cards" },
        { "boards:write", "Create and edit your boards and cards" }
    };
    SrvOAuthCfg cfg;
    cfg.issuer = "http://127.0.0.1:8080";
    cfg.resource = "http://127.0.0.1:8080/mcp";
    cfg.scopes = scopes;
    cfg.nscopes = 2;

    expect(oauth_scope_subset(&cfg, "boards:read") == 1, "single registered scope");
    expect(oauth_scope_subset(&cfg, "boards:read boards:write") == 1, "two registered scopes");
    expect(oauth_scope_subset(&cfg, "boards:write boards:read") == 1, "order irrelevant");
    expect(oauth_scope_subset(&cfg, "boards:read admin") == 0, "one unregistered scope fails");
    expect(oauth_scope_subset(&cfg, "boards:reader") == 0, "prefix is not a match");
    expect(oauth_scope_subset(&cfg, "") == 0, "empty scope rejected");
    expect(oauth_scope_subset(&cfg, "   ") == 0, "whitespace-only rejected");

    expect(oauth_redirect_allowed("https://a.com/cb https://b.com/cb", "https://b.com/cb") == 1,
           "exact match in allowlist");
    expect(oauth_redirect_allowed("https://a.com/cb", "https://a.com/cb/") == 0,
           "trailing slash is not a match");
    expect(oauth_redirect_allowed("https://a.com/cb", "https://a.com") == 0,
           "prefix is not a match");
    expect(oauth_redirect_allowed("", "https://a.com/cb") == 0, "empty allowlist");

    if (g_fail) { printf("srv_oauth_test: FAIL\n"); return 1; }
    printf("srv_oauth_test: all ok\n");
    return 0;
}
