# OAuth 2.1 Authorization Server (4a) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add a real OAuth 2.1 authorization server to `solsrv` (discovery, dynamic client registration, authorize + explicit consent, PKCE-S256 token exchange with refresh rotation) that issues scoped opaque Bearer tokens — with no MCP surface yet.

**Architecture:** A new self-contained, domain-quarantined `srv_oauth.c` owns the OAuth protocol surface and its own HTML (consent/error) built from the generic `Sb` string builder; a new pure `pkce.c` does S256 verification; `srv_auth.c` grows reusable token mint/hash primitives; `srv_db.c` gains migration v3 (three OAuth tables + a `sessions.csrf` column); `srv_main.c` wires config (`--base-url`, the scope registry) and registers six routes. The OAuth core treats `scope`/`resource` as opaque strings.

**Tech Stack:** C89-pedantic, CivetWeb (thread-per-request), SQLite (WAL, one mutexed write conn + per-request read conns), hand-written `sha256`/`b64url`/`json` modules.

## Global Constraints

- **C89-pedantic** (`-std=c89 -pedantic-errors -Werror`): all declarations at the top of their block; `/* */` comments only, never `//`; no `long long`, `snprintf`, `strdup`, or VLAs. `./build.sh c89check` must stay green. Use `sprintf` into bounded buffers (as the existing server does) and the `Sb`/`JsonW` builders for growable output.
- **The IDE/LSP shows false-positive diagnostics for server files** (it lacks build.sh's `-isystem vendor` path): "undeclared function", "no member", "civetweb.h not found". `./build.sh` is the ONLY authoritative signal — never trust the LSP or the implementer report over a real build.
- **Domain quarantine (binding, from spec §3):** `srv_oauth.c` and `pkce.c` must contain **zero** Solarium concepts. A `grep -iE 'board|world|card|scene|solarium' srv_oauth.c pkce.c` must return nothing. Scopes are opaque strings validated against a host-supplied registry; the only Solarium-specific OAuth code is the `SOLARIUM_SCOPES[]` array in `srv_main.c`.
- **Refinement of spec §4/§11 (intentional):** the consent + OAuth error pages live in `srv_oauth.c` (built from the generic `Sb`/`sb_put_html` primitives and the generic `web_page_error` renderer), **not** in new `srv_web.c` OAuth renderers. This keeps the reusable OAuth core self-contained per the binding §3 constraint. `srv_web.c` is modified only for the pre-existing `/login` page's new `next` field (Task 7).
- **Security:** prepared statements only, never string-concatenated SQL; every dynamic HTML value through `sb_put_html`; every JSON value through `JsonW`; tokens/codes are opaque 32-byte base64url, stored **SHA-256-hashed** (BLOB), constant-time compared; PKCE **S256 only** (`plain` rejected); the server **never redirects to an unvalidated `redirect_uri`**; the `/login next=` value must be a local path.
- **Token parameters (verbatim):** auth code TTL **60s, single-use**; access token TTL **3600s**; refresh token TTL **30 days (2592000s), rotated on use**.
- **Never bind non-loopback in defaults; no TLS in C** (Caddy terminates). **Never commit `NOTES.stml` or `paper-picture.png`**; `*.db`/`scene.stml`/`*.glb`/`*.hdr`/`*.jpg`/`*.wav` are gitignored. Stage ONLY the files each task names.
- **Commit message bodies end with:** `Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>`.

## Interfaces (produced across tasks)

```c
/* pkce.h (Task 1) */
int  pkce_s256_verify(const char *verifier, const char *challenge);

/* srv_auth.h (Task 2) */
void srv_token_mint(char token_out[SRV_TOKEN_CHARS + 1], unsigned char hash_out[32]);
int  srv_token_hash(const char *token, unsigned char hash_out[32]); /* 0 ok, -1 wrong len */

/* srv_oauth.h (Tasks 4-9) */
typedef struct { const char *scope; const char *description; } OAuthScope;
typedef struct {
    const char       *issuer;    /* absolute base URL, no trailing slash */
    const char       *resource;  /* issuer + "/mcp" */
    const OAuthScope *scopes;
    int               nscopes;
} SrvOAuthCfg;
SrvOAuthCfg *srv_app_oauth_cfg(void *app);           /* implemented in srv_main.c */
int oauth_scope_subset   (const SrvOAuthCfg *cfg, const char *requested);
int oauth_redirect_allowed(const char *allowlist, const char *uri);
int h_oauth_meta         (struct mg_connection *c, void *app);
int h_oauth_resource     (struct mg_connection *c, void *app);
int h_oauth_register     (struct mg_connection *c, void *app);
int h_oauth_authorize_get(struct mg_connection *c, void *app);
int h_oauth_authorize_post(struct mg_connection *c, void *app);
int h_oauth_token        (struct mg_connection *c, void *app);
long srv_oauth_token_user(SrvDb *db, const char *token, char *scope_out, size_t scope_cap);
```

---

### Task 1: PKCE S256 verification (pure)

**Files:**
- Create: `pkce.h`, `pkce.c`, `pkce_test.c`
- Modify: `build.sh` (new `pkcetest` block)

**Interfaces:**
- Consumes: `sha256` (`sha256.h`), `b64url_encode`/`B64URL_ENC_MAX` (`b64.h`).
- Produces: `int pkce_s256_verify(const char *verifier, const char *challenge)` — 1 iff `base64url(sha256(verifier)) == challenge` (constant-time), else 0.

- [ ] **Step 1: Write the failing test** — create `pkce_test.c`:

```c
/* pkce_test.c — PKCE S256 verify against the RFC 7636 Appendix B vector,
   plus negatives. Built by `build.sh pkcetest` with ASan/UBSan. */
#include "pkce.h"
#include <stdio.h>

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

int main(void) {
    /* RFC 7636 Appendix B */
    const char *verifier  = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
    const char *challenge = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";

    expect(pkce_s256_verify(verifier, challenge) == 1, "RFC 7636 vector verifies");
    expect(pkce_s256_verify("Zm9vYmFyZm9vYmFyZm9vYmFyZm9vYmFyZm9vYmFyWFla", challenge) == 0,
           "wrong verifier fails");
    expect(pkce_s256_verify(verifier, verifier) == 0,
           "plain-style (challenge == verifier) is not S256");
    expect(pkce_s256_verify("short", challenge) == 0, "too-short verifier rejected");
    expect(pkce_s256_verify(verifier, "tooshort") == 0, "malformed challenge rejected");
    expect(pkce_s256_verify(0, challenge) == 0, "NULL verifier safe");
    expect(pkce_s256_verify(verifier, 0) == 0, "NULL challenge safe");

    if (g_fail) { printf("pkce_test: FAIL\n"); return 1; }
    printf("pkce_test: all ok\n");
    return 0;
}
```

- [ ] **Step 2: Add the `pkcetest` build block** — in `build.sh`, immediately after the `srvwebtest` block (the `fi` at line ~145), insert:

```sh
# Build + run the PKCE S256 verifier test under the sanitizers. Pure: no DB,
# no CivetWeb. Uses the RFC 7636 Appendix B vector.
if [ "$MODE" = "pkcetest" ]; then
    clang -std=c11 -g -O1 -fno-omit-frame-pointer \
        -fsanitize=address,undefined \
        -Wall -Wextra \
        pkce.c sha256.c b64.c pkce_test.c \
        -o pkce_test
    echo "built ./pkce_test (ASan + UBSan) — run it; sanitizers report on stderr"
    exit 0
fi
```

- [ ] **Step 3: Run the test to verify it fails**

Run: `./build.sh pkcetest`
Expected: FAIL — link error, `pkce.c` / `pkce.h` do not exist yet.

- [ ] **Step 4: Write `pkce.h`**

```c
/* pkce.h — PKCE S256 verification (RFC 7636). Pure; domain-free (reusable
   OAuth core). Depends only on sha256 + base64url. */
#ifndef PKCE_H
#define PKCE_H

/* 1 iff base64url(sha256(verifier)) equals challenge, compared in constant
   time; 0 otherwise (including NULLs and out-of-range lengths). The verifier
   must be 43..128 chars (RFC 7636 §4.1); an S256 challenge is always 43. */
int pkce_s256_verify(const char *verifier, const char *challenge);

#endif /* PKCE_H */
```

- [ ] **Step 5: Write `pkce.c`**

```c
/* pkce.c — see pkce.h. */
#include "pkce.h"
#include "sha256.h"
#include "b64.h"

#include <string.h>

int pkce_s256_verify(const char *verifier, const char *challenge) {
    unsigned char digest[32];
    char computed[B64URL_ENC_MAX(32)];   /* 45: 43 chars + NUL, rounded */
    size_t vlen;

    if (!verifier || !challenge) return 0;
    vlen = strlen(verifier);
    if (vlen < 43 || vlen > 128) return 0;
    if (strlen(challenge) != 43) return 0;

    sha256(verifier, vlen, digest);
    b64url_encode(digest, 32, computed);   /* exactly 43 chars, unpadded */
    return sha256_ct_equal(computed, challenge, 43);
}
```

- [ ] **Step 6: Run the test to verify it passes**

Run: `./build.sh pkcetest && ./pkce_test`
Expected: `pkce_test: all ok`

- [ ] **Step 7: Commit**

```bash
git add pkce.h pkce.c pkce_test.c build.sh
git commit -m "OAuth 4a: PKCE S256 verify (pure, RFC 7636 vector)

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 2: Reusable token mint/hash in `srv_auth`

**Files:**
- Modify: `srv_auth.h`, `srv_auth.c`, `srv_auth_test.c`

**Interfaces:**
- Consumes: `srv_rand_bytes`, `b64url_encode`, `sha256` (already used inside `srv_auth.c`).
- Produces: `srv_token_mint(char[44], unsigned char[32])` and `srv_token_hash(const char *, unsigned char[32])` (returns 0 on the expected 43-char length, -1 otherwise). Used by `srv_oauth.c` for codes and access/refresh tokens.

- [ ] **Step 1: Write the failing test** — in `srv_auth_test.c`, add this block just before the final `if (g_fail)` at the end of `main` (it needs `#include <string.h>`, already present):

```c
    /* reusable token mint/hash primitives (used by srv_oauth) */
    {
        char t[SRV_TOKEN_CHARS + 1];
        unsigned char h1[32], h2[32];
        srv_token_mint(t, h1);
        expect(strlen(t) == SRV_TOKEN_CHARS, "minted token is 43 chars");
        expect(srv_token_hash(t, h2) == 0 && memcmp(h1, h2, 32) == 0,
               "srv_token_hash reproduces the mint hash");
        expect(srv_token_hash("tooshort", h2) != 0, "srv_token_hash rejects wrong length");
    }
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `./build.sh srvauthtest`
Expected: FAIL — `srv_token_mint` / `srv_token_hash` undeclared.

- [ ] **Step 3: Declare the helpers** — in `srv_auth.h`, add after the `srv_auth_logout` declaration:

```c
/* Reusable opaque-token primitives (shared by sessions, device tokens, and
   the OAuth grant machinery). Mint: token_out gets 43 base64url chars + NUL,
   hash_out gets its 32-byte SHA-256 (store the hash, hand out the token).
   Hash: recompute a presented token's hash for a by-hash lookup; returns 0 on
   the expected length, -1 otherwise. */
void srv_token_mint(char token_out[SRV_TOKEN_CHARS + 1], unsigned char hash_out[32]);
int  srv_token_hash(const char *token, unsigned char hash_out[32]);
```

- [ ] **Step 4: Implement the helpers and reuse them** — in `srv_auth.c`, add near the top (after `name_ok`):

```c
void srv_token_mint(char token_out[SRV_TOKEN_CHARS + 1], unsigned char hash_out[32]) {
    unsigned char raw[32];
    srv_rand_bytes(raw, sizeof raw);
    b64url_encode(raw, sizeof raw, token_out);   /* exactly 43 chars */
    sha256(token_out, SRV_TOKEN_CHARS, hash_out);
}

int srv_token_hash(const char *token, unsigned char hash_out[32]) {
    if (!token || strlen(token) != SRV_TOKEN_CHARS) return -1;
    sha256(token, SRV_TOKEN_CHARS, hash_out);
    return 0;
}
```

Then replace the inline mint in **`srv_auth_login`**. Change the local declaration line `unsigned char salt[16], stored[32], calc[32], raw[32], th[32];` to drop `raw` → `unsigned char salt[16], stored[32], calc[32], th[32];`, and replace the three lines:

```c
    srv_rand_bytes(raw, sizeof raw);
    b64url_encode(raw, sizeof raw, token_out);       /* exactly 43 chars */
    sha256(token_out, SRV_TOKEN_CHARS, th);
```

with:

```c
    srv_token_mint(token_out, th);
```

Do the identical replacement in **`srv_auth_device_create`** (same `raw` removal from its `unsigned char salt[16], stored[32], calc[32], raw[32], th[32];` line and the same three-line → one-line swap).

- [ ] **Step 5: Run the test to verify it passes**

Run: `./build.sh srvauthtest && ./srv_auth_test`
Expected: all `ok`, including the three new lines; `srv_auth_test: ...` no FAIL. (The existing login/session/device assertions confirm the refactor preserved behavior.)

- [ ] **Step 6: Commit**

```bash
git add srv_auth.h srv_auth.c srv_auth_test.c
git commit -m "OAuth 4a: factor out reusable srv_token_mint/hash

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 3: Migration v3 — OAuth tables + `sessions.csrf`

**Files:**
- Modify: `srv_db.c` (append `MIGRATIONS[2]`), `srv_db_test.c`

**Interfaces:**
- Produces: tables `oauth_clients`, `oauth_codes`, `oauth_tokens` and a `sessions.csrf` column, available to later tasks.

- [ ] **Step 1: Write the failing test** — in `srv_db_test.c`, add after the `login_attempts` table assertion:

```c
    expect(table_exists(db.w, "oauth_clients"), "oauth_clients table");
    expect(table_exists(db.w, "oauth_codes"), "oauth_codes table");
    expect(table_exists(db.w, "oauth_tokens"), "oauth_tokens table");
    {   /* sessions.csrf column exists (migration v3) */
        sqlite3_stmt *cs = NULL;
        int have_csrf = sqlite3_prepare_v2(db.w, "SELECT csrf FROM sessions LIMIT 0",
                                           -1, &cs, NULL) == SQLITE_OK;
        sqlite3_finalize(cs);
        expect(have_csrf, "sessions.csrf column");
    }
    {   /* user_version advanced to 3 */
        sqlite3_stmt *uv = NULL;
        int ver = 0;
        if (sqlite3_prepare_v2(db.w, "PRAGMA user_version;", -1, &uv, NULL) == SQLITE_OK
            && sqlite3_step(uv) == SQLITE_ROW) ver = sqlite3_column_int(uv, 0);
        sqlite3_finalize(uv);
        expect(ver == 3, "user_version == 3");
    }
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `./build.sh srvdbtest && ./srv_db_test`
Expected: FAIL — the oauth tables / csrf column do not exist; `user_version == 2`.

- [ ] **Step 3: Append migration v3** — in `srv_db.c`, inside the `MIGRATIONS[]` array, after the v2 string (which ends with the `device_tokens` `CREATE TABLE ... last_seen ...) WITHOUT ROWID;"`), add a comma and this new element:

```c
    ,
    /* v3 — OAuth 2.1 authorization server (sub-project 4a). Auth state, not
       event-sourced. code_hash/token_hash are SHA-256 BLOBs like sessions. */
    "CREATE TABLE oauth_clients("
    "  client_id     TEXT PRIMARY KEY,"
    "  name          TEXT NOT NULL DEFAULT '',"
    "  redirect_uris TEXT NOT NULL DEFAULT '',"
    "  created_at    INTEGER NOT NULL) WITHOUT ROWID;"
    "CREATE TABLE oauth_codes("
    "  code_hash      BLOB PRIMARY KEY,"
    "  client_id      TEXT NOT NULL,"
    "  uid            INTEGER NOT NULL,"
    "  redirect_uri   TEXT NOT NULL,"
    "  scope          TEXT NOT NULL DEFAULT '',"
    "  code_challenge TEXT NOT NULL DEFAULT '',"
    "  resource       TEXT NOT NULL DEFAULT '',"
    "  expires_at     INTEGER NOT NULL) WITHOUT ROWID;"
    "CREATE TABLE oauth_tokens("
    "  token_hash BLOB PRIMARY KEY,"
    "  kind       TEXT NOT NULL,"
    "  client_id  TEXT NOT NULL,"
    "  uid        INTEGER NOT NULL,"
    "  scope      TEXT NOT NULL DEFAULT '',"
    "  resource   TEXT NOT NULL DEFAULT '',"
    "  refresh_of TEXT NOT NULL DEFAULT '',"
    "  expires_at INTEGER NOT NULL) WITHOUT ROWID;"
    "CREATE INDEX idx_oauth_tokens_kind ON oauth_tokens(kind);"
    "ALTER TABLE sessions ADD COLUMN csrf TEXT NOT NULL DEFAULT '';"
```

- [ ] **Step 4: Run the test to verify it passes**

Run: `./build.sh srvdbtest && ./srv_db_test`
Expected: `srv_db_test: all ok` (new tables + csrf + `user_version == 3`; the existing "reopen (no re-migrate error)" assertion confirms idempotency).

- [ ] **Step 5: Commit**

```bash
git add srv_db.c srv_db_test.c
git commit -m "OAuth 4a: migration v3 (oauth_clients/codes/tokens + sessions.csrf)

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 4: `srv_oauth` types + pure helpers (scope subset, redirect allowlist)

**Files:**
- Create: `srv_oauth.h`, `srv_oauth.c` (scaffold + the two pure helpers only), `srv_oauth_test.c`
- Modify: `build.sh` (new `srvoauthtest` block)

**Interfaces:**
- Produces: `OAuthScope`, `SrvOAuthCfg`, `oauth_scope_subset`, `oauth_redirect_allowed`, and the `srv_app_oauth_cfg` extern (defined later in `srv_main.c`, Task 5). This task builds the two pure helpers; handlers arrive in Tasks 5-9.

- [ ] **Step 1: Write the failing test** — create `srv_oauth_test.c`:

```c
/* srv_oauth_test.c — pure OAuth helpers: scope-subset validation and
   redirect_uri allowlist matching. Built by `build.sh srvoauthtest`. */
#include "srv_oauth.h"
#include <stdio.h>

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
```

- [ ] **Step 2: Add the `srvoauthtest` build block** — in `build.sh`, after the new `pkcetest` block, insert:

```sh
# Build + run the OAuth layer test under the sanitizers. srv_oauth.c pulls in
# civetweb.h (mg_* in handlers) so we link civetweb.o like srvsynctest, even
# though this test exercises only the pure helpers.
if [ "$MODE" = "srvoauthtest" ]; then
    vendor_objs
    clang -std=c11 -g -O1 -fno-omit-frame-pointer \
        -fsanitize=address,undefined \
        -Wall -Wextra -isystem vendor \
        srv_oauth.c srv_db.c srv_auth.c srv_web.c srv_rand.c \
        sha256.c b64.c json.c nid.c pkce.c srv_oauth_test.c \
        vendor/sqlite3.o vendor/civetweb.o \
        -lpthread -lm \
        -o srv_oauth_test
    echo "built ./srv_oauth_test (ASan + UBSan) — run it; sanitizers report on stderr"
    exit 0
fi
```

- [ ] **Step 3: Run the test to verify it fails**

Run: `./build.sh srvoauthtest`
Expected: FAIL — `srv_oauth.h` / `srv_oauth.c` do not exist yet.

- [ ] **Step 4: Write `srv_oauth.h`**

```c
/* srv_oauth.h — OAuth 2.1 authorization server (sub-project 4a). The core is
   domain-quarantined: it treats scope/resource as opaque strings and is
   application-agnostic (no host-domain vocabulary). A host app supplies a
   scope registry + issuer via SrvOAuthCfg. Handlers register in srv_main.c's
   ROUTES[]; SrvApp is opaque here, reached through srv_app_db /
   srv_app_oauth_cfg (like srv_sync). */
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
```

- [ ] **Step 5: Write `srv_oauth.c` scaffold + the two pure helpers**

```c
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
```

- [ ] **Step 6: Run the test to verify it passes**

Run: `./build.sh srvoauthtest && ./srv_oauth_test`
Expected: `srv_oauth_test: all ok`

- [ ] **Step 7: Commit**

```bash
git add srv_oauth.h srv_oauth.c srv_oauth_test.c build.sh
git commit -m "OAuth 4a: srv_oauth types + pure scope/redirect helpers

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 5: Config wiring + discovery endpoints

**Files:**
- Modify: `srv_main.c` (SrvApp gains OAuth cfg; `--base-url`/`SOLARIUM_BASE_URL`; `SOLARIUM_SCOPES[]`; `srv_app_oauth_cfg`; two routes), `srv_oauth.c` (local senders + discovery handlers), `build.sh` (add `srv_oauth.c` + `pkce.c` to the server build and to c89check), `srv_test.sh` (discovery checks)

**Interfaces:**
- Consumes: `SrvOAuthCfg`, `h_oauth_meta`, `h_oauth_resource`.
- Produces: `srv_app_oauth_cfg`; a booting server that serves both discovery docs.

- [ ] **Step 1: Write the failing integration checks** — in `srv_test.sh`, after the `PASS login + seeded boards` block (before `# --- web: board detail page ---`), add:

```sh
# --- oauth: discovery ---
meta=$(curl -fsS $BASE/.well-known/oauth-authorization-server)
echo "$meta" | grep -q '"issuer"' || fail "AS metadata has issuer"
echo "$meta" | grep -q '"authorization_endpoint"' || fail "AS metadata authorization_endpoint"
echo "$meta" | grep -q '"token_endpoint"' || fail "AS metadata token_endpoint"
echo "$meta" | grep -q '"registration_endpoint"' || fail "AS metadata registration_endpoint"
echo "$meta" | grep -q 'S256' || fail "AS metadata advertises S256"
echo "$meta" | grep -q 'boards:read' || fail "AS metadata advertises scopes"
res=$(curl -fsS $BASE/.well-known/oauth-protected-resource)
echo "$res" | grep -q '"resource"' || fail "PR metadata has resource"
echo "$res" | grep -q '/mcp' || fail "PR metadata resource points at /mcp"
echo "PASS oauth discovery"
```

- [ ] **Step 2: Run the gauntlet to verify it fails**

Run: `./srv_test.sh`
Expected: FAIL at "AS metadata has issuer" (routes 404 today).

- [ ] **Step 3: Add `srv_oauth.c` + `pkce.c` to the server build and c89check** — in `build.sh`:
  - Server build (line ~26-27): add `srv_oauth.c` after `srv_sync.c`, and `pkce.c` after `nid.c`:

```sh
        srv_main.c srv_db.c srv_events.c srv_auth.c srv_web.c srv_sync.c srv_oauth.c srv_rand.c srv_net.c \
        sha256.c b64.c json.c nid.c pkce.c \
```

  - c89check (line ~157): append `srv_oauth.c pkce.c` to the end of the source list (before the closing newline), so it reads `... srv_main.c srv_web.c sha256.c b64.c srv_oauth.c pkce.c`.

- [ ] **Step 4: Add the `send_json` helper + the two discovery handlers** — in `srv_oauth.c`, after the pure helpers. Introduce ONLY `send_json` here; the other senders (`send_json_err`, `send_html`, `send_err_page`, `send_redirect`) are introduced in Tasks 6-7 where they are first used, so `c89check`'s `-Werror -Wunused-function` stays green at every step:

```c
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
```

These handlers use `send_json` only. Do NOT add the other senders here — an unused `static` function fails `c89check` (`-Werror`). They arrive with their first caller in Tasks 6-7.

- [ ] **Step 5: Wire config + routes in `srv_main.c`**
  - Add the include near the others: `#include "srv_oauth.h"`.
  - Extend `SrvApp` (currently `SrvDb db; int secure_cookies;`) with an OAuth config and its backing strings:

```c
struct SrvApp {
    SrvDb db;
    int   secure_cookies;   /* -s: append "; Secure" (production, behind Caddy) */
    char  base_url[512];    /* issuer / public origin (spec §7) */
    char  mcp_url[560];     /* base_url + "/mcp" */
    SrvOAuthCfg oauth;
};
```

  - Declare the host scope registry and the accessor, near the other `srv_app_*` accessors (after `srv_app_throttle_key`):

```c
/* The ONLY Solarium-specific OAuth code: the scope registry. */
static const OAuthScope SOLARIUM_SCOPES[] = {
    { "boards:read",  "Read your boards and cards" },
    { "boards:write", "Create and edit your boards and cards" }
};

SrvOAuthCfg *srv_app_oauth_cfg(void *app) { return &((SrvApp *)app)->oauth; }
```

  - In `main`, add a `--base-url` flag and a `SOLARIUM_BASE_URL` env fallback, then populate the cfg. Add to the arg loop (beside the other `else if`s):

```c
        else if (strcmp(argv[i], "--base-url") == 0 && i + 1 < argc) baseurl = argv[++i];
```

  Declare `const char *baseurl = NULL;` with the other locals, and update the `usage` string to mention `[--base-url url]`. After the port is resolved (after the `PORT` env block, before `srv_db_open`), add:

```c
    if (!baseurl) baseurl = getenv("SOLARIUM_BASE_URL");
    if (baseurl)                    copy_capped(app.base_url, sizeof app.base_url, baseurl);
    else if (strchr(port, ':'))     sprintf(app.base_url, "http://%s", port);          /* host:port */
    else                            sprintf(app.base_url, "http://127.0.0.1:%s", port); /* bare port */
    sprintf(app.mcp_url, "%s/mcp", app.base_url);
    app.oauth.issuer   = app.base_url;
    app.oauth.resource = app.mcp_url;
    app.oauth.scopes   = SOLARIUM_SCOPES;
    app.oauth.nscopes  = (int)(sizeof SOLARIUM_SCOPES / sizeof SOLARIUM_SCOPES[0]);
```

  - Register the two discovery routes in `ROUTES[]`:

```c
    { "GET",  "/.well-known/oauth-authorization-server", h_oauth_meta     },
    { "GET",  "/.well-known/oauth-protected-resource",   h_oauth_resource },
```

- [ ] **Step 6: Run the gauntlet to verify it passes**

Run: `./srv_test.sh`
Expected: `PASS oauth discovery` and `ALL PASS`. Then `./build.sh c89check` → `c89check: PASS`.

- [ ] **Step 7: Commit**

```bash
git add srv_main.c srv_oauth.c build.sh srv_test.sh
git commit -m "OAuth 4a: config wiring (--base-url, scope registry) + discovery

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 6: Dynamic client registration (`POST /oauth/register`)

**Files:**
- Modify: `srv_oauth.c` (a `read_body` helper + `h_oauth_register`), `srv_main.c` (route), `srv_test.sh`

**Interfaces:**
- Consumes: `srv_token_mint`, `json_parse`/`json_member`/`json_index`/`json_string`/`json_count`, `JsonW`.
- Produces: a stored `oauth_clients` row + a `client_id` in the JSON response; later tasks look clients up.

- [ ] **Step 1: Write the failing integration checks** — in `srv_test.sh`, right after the `PASS oauth discovery` line, add:

```sh
# --- oauth: dynamic client registration ---
reg='{"redirect_uris":["https://claude.ai/api/mcp/auth_callback"],"client_name":"itest client"}'
CID=$(curl -fsS -X POST -d "$reg" $BASE/oauth/register | sed -n 's/.*"client_id":"\([^"]*\)".*/\1/p')
[ ${#CID} = 43 ] || fail "register returns a 43-char client_id, got '$CID'"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -d '{"client_name":"no uris"}' $BASE/oauth/register)
[ "$code" = "400" ] || fail "register without redirect_uris should 400, got $code"
echo "PASS oauth register"
```

- [ ] **Step 2: Run the gauntlet to verify it fails**

Run: `./srv_test.sh`
Expected: FAIL — `/oauth/register` 404s.

- [ ] **Step 3: Add `send_json_err` + a `read_body` helper + `h_oauth_register`** — in `srv_oauth.c`, add the JSON error sender (first used here) and `read_body` after `send_json`, then the handler:

```c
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
```

- [ ] **Step 4: Register the route** — in `srv_main.c` `ROUTES[]`, add:

```c
    { "POST", "/oauth/register", h_oauth_register },
```

- [ ] **Step 5: Run the gauntlet to verify it passes**

Run: `./srv_test.sh`
Expected: `PASS oauth register` and `ALL PASS`.

- [ ] **Step 6: Commit**

```bash
git add srv_oauth.c srv_main.c srv_test.sh
git commit -m "OAuth 4a: dynamic client registration (RFC 7591)

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 7: Authorize (GET) — validation, `/login next=`, CSRF mint, consent page

**Files:**
- Modify: `srv_oauth.c` (`h_oauth_authorize_get` + helpers), `srv_main.c` (route + `/login next=`), `srv_web.c`/`srv_web.h` (`web_page_login` gains a `next` field), `srv_web_test.c` (update calls + assert), `srv_test.sh`

**Interfaces:**
- Consumes: `oauth_scope_subset`, `oauth_redirect_allowed`, `srv_auth_session_user`, `srv_token_mint`/`srv_token_hash`.
- Produces: an HTML consent page carrying the request params + a CSRF token; unauthenticated requests bounce through `/login?next=`.

- [ ] **Step 1: Write the failing checks**
  - `srv_web_test.c`: update the two existing `web_page_login(&s, NULL);` / `web_page_login(&s, "Bad username or password.");` calls to pass a third arg — `web_page_login(&s, NULL, "/oauth/authorize?x=1");` for the first, `web_page_login(&s, "Bad username or password.", NULL);` for the second — and after the first, add:

```c
    expect(strstr(s.buf, "name=\"next\"") != NULL, "login form carries next field");
    expect(strstr(s.buf, "/oauth/authorize?x=1") != NULL, "next value present");
```

  - `srv_test.sh`: append right after the `PASS oauth register` line (reuses `$JAR` from the login block and `$CID` from register; the whole oauth run sits between the `PASS login + seeded boards` block and `# --- web: board detail page ---`, so the session is still live):

```sh
# --- oauth: authorize (consent) ---
AUTHQ="response_type=code&client_id=$CID&redirect_uri=https%3A%2F%2Fclaude.ai%2Fapi%2Fmcp%2Fauth_callback&scope=boards%3Aread%20boards%3Awrite&state=xyz&code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM&code_challenge_method=S256"
code=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/oauth/authorize?$AUTHQ")
[ "$code" = "302" ] || fail "unauth authorize should 302 to login, got $code"
page=$(curl -fsS -b "$JAR" "$BASE/oauth/authorize?$AUTHQ")
echo "$page" | grep -q 'itest client' || fail "consent page shows client name"
echo "$page" | grep -q 'Read your boards' || fail "consent page shows scope description"
echo "$page" | grep -q 'name="csrf"' || fail "consent page has a csrf field"
code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" "$BASE/oauth/authorize?response_type=code&client_id=$CID&redirect_uri=https%3A%2F%2Fevil.example%2Fcb&scope=boards%3Aread&code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM&code_challenge_method=S256")
[ "$code" = "400" ] || fail "bad redirect_uri should 400 (no open redirect), got $code"
echo "PASS oauth authorize (consent)"
```

- [ ] **Step 2: Run to verify failure**

Run: `./build.sh srvwebtest` (fails: `web_page_login` arity) then `./srv_test.sh` (fails: authorize 404/302 wrong).

- [ ] **Step 3: Add `next` to the login page** — in `srv_web.h`, change the declaration to:

```c
void web_page_login(Sb *out, const char *err_msg, const char *next);
```

In `srv_web.c`, in `web_page_login`, add a hidden field inside the `<form ... action="/login">` (only when `next` is non-empty). After the form open tag emit:

```c
    if (next && next[0]) {
        sb_puts(out, "<input type=\"hidden\" name=\"next\" value=\"");
        sb_put_html(out, next);
        sb_puts(out, "\">");
    }
```

- [ ] **Step 4: Support `next` in `/login`** — in `srv_main.c`:
  - Add a local-path guard near the top helpers:

```c
/* A safe post-login redirect target: a local absolute path only (no scheme,
   no protocol-relative "//host"). Prevents open redirects. */
static int is_local_path(const char *s) {
    return s && s[0] == '/' && s[1] != '/';
}
```

  - In `h_login_get`, read `next` from the query string and pass it through:

```c
static int h_login_get(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    const struct mg_request_info *ri = mg_get_request_info(c);
    char next[1024];
    Sb b;
    if (req_user(c, app, NULL) > 0) { send_redirect(c, "/boards", NULL); return 302; }
    if (!ri->query_string
        || mg_get_var(ri->query_string, strlen(ri->query_string), "next", next, sizeof next) < 0)
        next[0] = 0;
    sb_init(&b);
    web_page_login(&b, NULL, is_local_path(next) ? next : NULL);
    send_page(c, 200, "OK", &b, NULL);
    sb_free(&b);
    return 200;
}
```

  - In `h_login_post`: after `mg_get_var(... "pass" ...)`, read `next`; on the error re-render pass it back; on success redirect to it when local. Add `char next[1024];` to the locals, and after the pass var:

```c
    if (mg_get_var(body, (size_t)n, "next", next, sizeof next) < 0) next[0] = 0;
```

  Change the bad-credentials re-render `web_page_login(&b, "Bad username or password.");` to `web_page_login(&b, "Bad username or password.", is_local_path(next) ? next : NULL);`, the throttle re-render `web_page_login(&b, "Too many attempts. Try again later.");` to `web_page_login(&b, "Too many attempts. Try again later.", is_local_path(next) ? next : NULL);`, and the success line `send_redirect(c, "/boards", cookie);` to:

```c
    send_redirect(c, is_local_path(next) ? next : "/boards", cookie);
```

- [ ] **Step 5: Implement `h_oauth_authorize_get`** — in `srv_oauth.c`, add the HTML/redirect senders (first used here), then the helpers + the handler:

```c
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
```

Note the scope-description loop reuses `oauth_redirect_allowed(scope, sc)` purely as an "exact token in a space-separated list" test — the requested `scope` string is the list, each registry scope `sc` is the needle. This avoids a second identical splitter.

- [ ] **Step 6: Register the route** — in `srv_main.c` `ROUTES[]`:

```c
    { "GET",  "/oauth/authorize", h_oauth_authorize_get },
```

- [ ] **Step 7: Run to verify passing**

Run: `./build.sh srvwebtest && ./srv_web_test` (all ok) then `./srv_test.sh` (`PASS oauth authorize (consent)`, `ALL PASS`) then `./build.sh c89check`.

- [ ] **Step 8: Commit**

```bash
git add srv_oauth.c srv_main.c srv_web.c srv_web.h srv_web_test.c srv_test.sh
git commit -m "OAuth 4a: authorize GET (validation, /login next=, CSRF, consent)

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 8: Authorize (POST) — Allow/Deny, CSRF check, code mint

**Files:**
- Modify: `srv_oauth.c` (`h_oauth_authorize_post`), `srv_main.c` (route), `srv_test.sh`

**Interfaces:**
- Consumes: the consent form fields, `srv_token_mint`/`srv_token_hash`, `oauth_redirect_allowed`, `client_lookup`, `oauth_session`, `session_csrf`.
- Produces: an `oauth_codes` row + a `?code=` redirect (or `?error=access_denied`), consumed by Task 9.

- [ ] **Step 1: Write the failing checks** — in `srv_test.sh`, after `PASS oauth authorize (consent)`:

```sh
# --- oauth: authorize POST (issue code) ---
# grab the csrf token from the consent page
CSRF=$(curl -fsS -b "$JAR" "$BASE/oauth/authorize?$AUTHQ" | sed -n 's/.*name="csrf" value="\([^"]*\)".*/\1/p')
[ ${#CSRF} = 43 ] || fail "extracted csrf token, got '$CSRF'"
# Allow -> 302 with ?code=
LOC=$(curl -s -o /dev/null -D - -b "$JAR" \
    --data-urlencode "client_id=$CID" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "scope=boards:read boards:write" \
    --data-urlencode "state=xyz" \
    --data-urlencode "code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM" \
    --data-urlencode "resource=$BASE/mcp" \
    --data-urlencode "csrf=$CSRF" \
    --data-urlencode "decision=allow" \
    $BASE/oauth/authorize | tr -d '\r')
echo "$LOC" | grep -q 'Location: https://claude.ai/api/mcp/auth_callback?code=' || fail "allow issues a code redirect"
echo "$LOC" | grep -q 'state=xyz' || fail "code redirect echoes state"
CODE=$(echo "$LOC" | sed -n 's#.*[?&]code=\([^&]*\).*#\1#p')
[ ${#CODE} = 43 ] || fail "extracted auth code, got '$CODE'"
# a wrong csrf is rejected
code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" \
    --data-urlencode "client_id=$CID" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "scope=boards:read" \
    --data-urlencode "code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM" \
    --data-urlencode "csrf=wrongwrongwrongwrongwrongwrongwrongwrongwro" \
    --data-urlencode "decision=allow" \
    $BASE/oauth/authorize)
[ "$code" = "403" ] || fail "wrong csrf should 403, got $code"
echo "PASS oauth authorize (code)"
```

(The `CODE` shell var is used in Task 9's checks; keep these blocks contiguous so it stays in scope.)

- [ ] **Step 2: Run to verify failure**

Run: `./srv_test.sh`
Expected: FAIL — POST `/oauth/authorize` 404s.

- [ ] **Step 3: Implement `h_oauth_authorize_post`** — in `srv_oauth.c`:

```c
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
```

`sha256_ct_equal` needs `#include "sha256.h"` — add it to `srv_oauth.c`'s includes (beside `pkce.h`).

- [ ] **Step 4: Register the route** — in `srv_main.c` `ROUTES[]`:

```c
    { "POST", "/oauth/authorize", h_oauth_authorize_post },
```

- [ ] **Step 5: Run to verify passing**

Run: `./srv_test.sh` (`PASS oauth authorize (code)`, `ALL PASS`) then `./build.sh c89check`.

- [ ] **Step 6: Commit**

```bash
git add srv_oauth.c srv_main.c srv_test.sh
git commit -m "OAuth 4a: authorize POST (consent decision, CSRF, code mint)

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

### Task 9: Token endpoint + resolver + full-flow hardening

**Files:**
- Modify: `srv_oauth.c` (`h_oauth_token`, `srv_oauth_token_user`), `srv_main.c` (route), `srv_test.sh` (full flow + edge cases)

**Interfaces:**
- Consumes: `oauth_codes`/`oauth_tokens` rows, `pkce_s256_verify`, `srv_token_mint`/`srv_token_hash`.
- Produces: access + refresh tokens (JSON), rotation, and `srv_oauth_token_user` (the 4b resource-server hook).

- [ ] **Step 1: Write the failing checks** — in `srv_test.sh`, after `PASS oauth authorize (code)`:

```sh
# --- oauth: token exchange + rotation ---
VERIFIER="dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"
TOK=$(curl -fsS -X POST \
    --data-urlencode "grant_type=authorization_code" \
    --data-urlencode "code=$CODE" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "client_id=$CID" \
    --data-urlencode "code_verifier=$VERIFIER" \
    $BASE/oauth/token)
echo "$TOK" | grep -q '"token_type":"Bearer"' || fail "token response is Bearer"
echo "$TOK" | grep -q '"boards:read boards:write"' || fail "token echoes granted scope"
AT=$(echo "$TOK" | sed -n 's/.*"access_token":"\([^"]*\)".*/\1/p')
RT=$(echo "$TOK" | sed -n 's/.*"refresh_token":"\([^"]*\)".*/\1/p')
[ ${#AT} = 43 ] && [ ${#RT} = 43 ] || fail "access+refresh tokens present"
# reusing a spent code fails
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST \
    --data-urlencode "grant_type=authorization_code" --data-urlencode "code=$CODE" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "client_id=$CID" --data-urlencode "code_verifier=$VERIFIER" \
    $BASE/oauth/token)
[ "$code" = "400" ] || fail "spent code should 400, got $code"
# refresh rotation: new tokens, old refresh dies
TOK2=$(curl -fsS -X POST --data-urlencode "grant_type=refresh_token" \
    --data-urlencode "refresh_token=$RT" --data-urlencode "client_id=$CID" $BASE/oauth/token)
RT2=$(echo "$TOK2" | sed -n 's/.*"refresh_token":"\([^"]*\)".*/\1/p')
[ ${#RT2} = 43 ] && [ "$RT2" != "$RT" ] || fail "refresh rotated to a new token"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-urlencode "grant_type=refresh_token" \
    --data-urlencode "refresh_token=$RT" --data-urlencode "client_id=$CID" $BASE/oauth/token)
[ "$code" = "400" ] || fail "old refresh token should be dead after rotation, got $code"
echo "PASS oauth token exchange + rotation"

# a fresh code with a WRONG verifier fails PKCE
CSRF=$(curl -fsS -b "$JAR" "$BASE/oauth/authorize?$AUTHQ" | sed -n 's/.*name="csrf" value="\([^"]*\)".*/\1/p')
LOC=$(curl -s -o /dev/null -D - -b "$JAR" \
    --data-urlencode "client_id=$CID" --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "scope=boards:read" --data-urlencode "code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM" \
    --data-urlencode "resource=$BASE/mcp" --data-urlencode "csrf=$CSRF" --data-urlencode "decision=allow" \
    $BASE/oauth/authorize | tr -d '\r')
CODE2=$(echo "$LOC" | sed -n 's#.*[?&]code=\([^&]*\).*#\1#p')
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-urlencode "grant_type=authorization_code" \
    --data-urlencode "code=$CODE2" --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "client_id=$CID" --data-urlencode "code_verifier=wrongVERIFIERwrongVERIFIERwrongVERIFIERwro" \
    $BASE/oauth/token)
[ "$code" = "400" ] || fail "wrong PKCE verifier should 400, got $code"
echo "PASS oauth PKCE enforcement"
```

- [ ] **Step 2: Run to verify failure**

Run: `./srv_test.sh`
Expected: FAIL — `/oauth/token` 404s.

- [ ] **Step 3: Implement the token endpoint + resolver** — in `srv_oauth.c`:

```c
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
```

- [ ] **Step 4: Register the route** — in `srv_main.c` `ROUTES[]`:

```c
    { "POST", "/oauth/token", h_oauth_token },
```

- [ ] **Step 5: Run the full gauntlet**

Run: `./srv_test.sh`
Expected: `PASS oauth token exchange + rotation`, `PASS oauth PKCE enforcement`, `ALL PASS`.
Then: `./build.sh c89check` → `c89check: PASS`; `./build.sh srvoauthtest && ./srv_oauth_test` → `all ok`; `./build.sh server` → builds `./solsrv`.

- [ ] **Step 6: Quarantine check** — confirm the OAuth core names no domain concept:

Run: `grep -niE 'board|world|card|scene|solarium' srv_oauth.c pkce.c`
Expected: no output (empty). If anything matches, it is a defect — fix before committing.

- [ ] **Step 7: Commit**

```bash
git add srv_oauth.c srv_main.c srv_test.sh
git commit -m "OAuth 4a: token endpoint (code exchange, refresh rotation) + resolver

Co-Authored-By: Claude Opus 4.8 <noreply@anthropic.com>"
```

---

## Self-Review

**Spec coverage** (against `2026-07-11-oauth-server-design.md`):
- §2 decisions — split (this plan is 4a only) ✅; shared-data + `boards:read`/`boards:write` scopes (Task 5 registry, Task 4 validation) ✅; open PKCE-S256 DCR (Task 6, Task 1) ✅; explicit consent + CSRF (Tasks 7-8) ✅; opaque hashed tokens, no JWT/introspection (Tasks 2, 8, 9) ✅.
- §3 quarantine — Global Constraint + Task 9 Step 6 grep gate ✅.
- §4 architecture — `srv_oauth.c`/`pkce.c` new, `srv_auth` token factor-out, config wiring ✅ (with the documented §4/§11 refinement: consent/error HTML lives in `srv_oauth.c`, not `srv_web.c`).
- §5 migration v3 — Task 3 (three tables + `sessions.csrf`) ✅.
- §6 endpoint flow — discovery (Task 5), register (6), authorize GET (7), authorize POST (8), token (9), CSRF (7-8) ✅.
- §7 config — `--base-url`/`SOLARIUM_BASE_URL` + `/login next=` (Task 5, Task 7) ✅.
- §8 security — PKCE S256 only, single-use 60s codes, redirect allowlist + no unvalidated redirect, `next` local-path guard, hashed/constant-time tokens, CSRF ✅.
- §9 testing — `pkce_test` (RFC 7636), `srv_oauth_test` (pure helpers), `srv_test.sh` full dance incl. wrong-verifier/reuse/rotation/bad-redirect ✅. (The consent-page XSS escaping named in §9.1 is covered by `sb_put_html` on every value + the existing `srv_web_test` escaping suite; the OAuth-specific escaping is exercised implicitly — an explicit XSS unit assertion is not added because the consent renderer lives in `srv_oauth.c` where there is no pure render entry point; the `sb_put_html` discipline is enforced by Global Constraints and review.)
- §10 non-goals — no `/mcp`, no ACL, no stdio, no JWT/revocation: none built ✅.
- §11 files — all touched files appear across tasks ✅.

**Placeholder scan:** no TBD/TODO; every code step shows complete code; commands have expected output.

**Type consistency:** `srv_token_mint`/`srv_token_hash`, `oauth_scope_subset`/`oauth_redirect_allowed`, `SrvOAuthCfg`/`OAuthScope`, the six `h_oauth_*` handlers, `srv_oauth_token_user`, and `web_page_login(Sb*,const char*,const char*)` are used identically wherever they appear. `read_body`/`qvar`/`client_lookup`/`oauth_session`/`session_csrf`/`issue_tokens` are defined once in `srv_oauth.c` and reused within it.

**One gap accepted deliberately:** §9.1's explicit consent-page XSS unit test — see the §9 note above; the escaping guarantee is preserved by construction + the existing web escaping suite. Flag for the whole-branch review to confirm.
