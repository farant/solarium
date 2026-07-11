# OAuth 2.1 Authorization Server — Design

**Date:** 2026-07-11
**Status:** Approved direction; ready for an implementation plan.
**Sub-project:** 4a of the server arc (foundation ✅ · sync ✅ · web views ✅ ·
**OAuth server (4a)** · MCP (4b)).
**Umbrella spec:** `docs/superpowers/specs/2026-07-01-server-sync-web-mcp-architecture-design.md`
(§1 auth decisions, §7 OAuth surface, §9 security).

---

## 1. Goal

Stand up a real OAuth 2.1 authorization server inside `solsrv` so that, in 4b,
claude.ai (or any MCP client) can obtain a scoped Bearer token to call `/mcp`.
Sub-project 4 was split during brainstorming into **4a (this: the OAuth server)**
and **4b (the MCP JSON-RPC surface)**; the umbrella spec already sequences them
"OAuth first, then MCP."

**Done =** the entire token dance is curl-verifiable end to end — discovery →
dynamic client registration → authorize + explicit consent → PKCE S256 token
exchange → a working scoped access token, plus refresh-token rotation — with
**no MCP surface yet**. The access-token → `(uid, scope)` resolver that 4b's
`/mcp` gate will call is built and unit-tested here; there is no protected
resource to enforce against until 4b, so enforcement is explicitly 4b's job.
This is the clean authorization-server / resource-server seam.

## 2. Settled decisions (from brainstorming + the umbrella spec)

| Decision | Choice | Consequence |
|---|---|---|
| **Decomposition** | Split: 4a = OAuth server, 4b = MCP | Each is a working, testable deliverable. 4a is verifiable by curl before any MCP tool exists. |
| **Authorization model** | **Shared-data + coarse `boards:read` / `boards:write` scopes** | Any authenticated user still sees all worlds (settled shared-data). Tokens carry a read/write scope so a read-only connector is possible. **Per-user world ACL stays deferred** and is documented as a known gap (revisit when a second real user exists). |
| **Client registration** | **Open** dynamic registration (RFC 7591), **public** clients (no secret), **PKCE S256 required** | claude.ai's connector flow requires DCR; settled by the umbrella spec. `plain` PKCE is rejected. |
| **Consent** | **Explicit consent screen** with CSRF, reusing the existing `/login` web session | The OAuth-correct security boundary: the user sees the client name + requested scopes and clicks Allow/Deny. |
| **Tokens** | **Opaque, SHA-256-hashed at rest**, no JWTs, no introspection endpoint | The resource server (4b `/mcp`) is the same binary and validates tokens by a direct hashed-lookup, so token introspection over HTTP is unnecessary. |

None of these introduce multi-tenancy; per-user world ACL is out of scope (see §10).

## 3. Reusability / domain quarantine (binding constraint)

OAuth is the piece of this arc most worth extracting — there is no C OAuth/MCP
SDK, so this core **is** the reusable artifact (aligns with the arc's recorded
reuse intent: keep `srv_auth`/`srv_db`/pure modules domain-free, quarantine
Solarium-specifics). 4a is therefore designed so the OAuth core drops into any
CivetWeb + SQLite C app unchanged.

**Reusable OAuth core — contains zero Solarium concepts (no `board`, `world`,
`card`, or scene vocabulary anywhere):**

- `pkce.c` — pure S256 verification; trivially domain-free.
- `srv_oauth.c` — the protocol surface. Treats **`scope` and `resource` as
  opaque strings**: it validates them against host-supplied policy, stores
  them, and echoes them back, but never interprets what they mean.
- The `oauth_clients` / `oauth_codes` / `oauth_tokens` tables and the
  `srv_auth.c` token mint/hash primitives — generic.

**The single seam where a host app plugs in** — a scope registry the host
supplies at boot:

```c
typedef struct { const char *scope; const char *description; } OAuthScope;
/* srv_oauth validates requested scopes against this list, renders the
   descriptions on the consent page, and advertises them in discovery's
   scopes_supported. It never knows what the strings mean. */
```

plus config for the `issuer` / base URL and the product display name shown on
the consent screen.

For Solarium, the **entire** domain-specific OAuth footprint is one declaration
in `srv_main.c`:

```c
static const OAuthScope SOLARIUM_SCOPES[] = {
    { "boards:read",  "Read your boards and cards" },
    { "boards:write", "Create and edit your boards and cards" }
};
```

**Review checkpoint:** a grep of `srv_oauth.c` / `pkce.c` for `board`, `world`,
`card`, `scene`, or `solarium` must return nothing. This is a hard gate on the
whole-branch review.

## 4. Architecture

The umbrella §4 folded OAuth into `srv_auth.c`; 4a refines that. `srv_auth.c` is
already 378 lines of user/session/device-token primitives, and OAuth adds six
endpoints plus a grant state machine plus PKCE. Splitting keeps each module
focused, and matches the `srv_sync.c` seam pattern (opaque `SrvApp` reached via
accessors, handlers registered in `srv_main.c`'s `ROUTES[]`).

| TU | Job |
|---|---|
| `srv_oauth.c` / `.h` (new) | discovery docs, `/oauth/register`, `/oauth/authorize` (GET consent + POST allow/deny), `/oauth/token`; the grant state machine; the exported `srv_oauth_token_user` resolver for 4b |
| `pkce.c` / `.h` (new, pure) | `pkce_s256_verify(verifier, challenge)` = constant-time `base64url(sha256(verifier)) == challenge` |
| `srv_auth.c` / `.h` (extend) | factor out a reusable opaque-token mint + SHA-256-hash helper (already done internally for sessions/devices) so `srv_oauth.c` reuses it for access/refresh tokens |
| `srv_web.c` / `.h` (extend) | pure renderers: the consent page and a generic OAuth error page |
| `srv_db.c` (extend) | migration v3 (§5) |
| `srv_main.c` (extend) | register the six routes; add `--base-url` config; add `next=` support to `/login`; declare `SOLARIUM_SCOPES[]` and pass the OAuth config to `srv_oauth` |

`srv_oauth.c` reaches `SrvApp` opaquely through the existing accessor pattern
(`srv_app_db`, `srv_app_throttle_key`); it links no GL and joins the c89check
list like every other `srv_*.c`.

## 5. Data model — migration v3

Three new tables (auth state, **not** event-sourced, per umbrella §5), plus one
column on `sessions` for CSRF.

```sql
oauth_clients(client_id     TEXT PRIMARY KEY,  -- random, public client
              name          TEXT,
              redirect_uris TEXT,              -- space-separated allowlist
              created_at    INTEGER);

oauth_codes(code_hash      TEXT PRIMARY KEY,   -- SHA-256 of the auth code
            client_id      TEXT,
            uid            INTEGER,
            redirect_uri   TEXT,
            scope          TEXT,
            code_challenge TEXT,               -- S256 challenge (opaque)
            resource       TEXT,               -- RFC 8707 audience (opaque)
            expires_at     INTEGER);           -- 60s; row deleted on use

oauth_tokens(token_hash TEXT PRIMARY KEY,      -- SHA-256 of access OR refresh
             kind       TEXT,                  -- 'access' | 'refresh'
             client_id  TEXT,
             uid        INTEGER,
             scope      TEXT,
             resource   TEXT,
             refresh_of TEXT,                  -- refresh lineage (nullable)
             expires_at INTEGER);
```

`sessions` gains `csrf TEXT` (a random per-session token minted at login).

Access-token validation for 4b is a single indexed lookup on `token_hash` →
`(uid, scope, expires_at)`, mirroring `srv_auth_session_user`.

## 6. Endpoint flow

Six handlers. The seam is preserved: `srv_oauth.c` runs SQL and business logic;
pure whole-page renderers in `srv_web.c` emit escaped HTML for the consent and
error pages; every dynamic value passes through `sb_put_html`; every JSON
response is built with `JsonW`.

### 6.1 Discovery (2 GET endpoints, public, no auth)

- `GET /.well-known/oauth-authorization-server` (RFC 8414) → JSON:
  `issuer`, `authorization_endpoint`, `token_endpoint`, `registration_endpoint`,
  `scopes_supported` (from the host registry), `response_types_supported:
  ["code"]`, `grant_types_supported: ["authorization_code","refresh_token"]`,
  `code_challenge_methods_supported: ["S256"]`,
  `token_endpoint_auth_methods_supported: ["none"]`.
- `GET /.well-known/oauth-protected-resource` (RFC 9728) → JSON:
  `resource` (the MCP URL, derived from base URL), `authorization_servers:
  [issuer]`. This is the pointer 4b's `/mcp` 401 hands back.

All absolute URLs are built from the configured base URL (§7).

### 6.2 `POST /oauth/register` (RFC 7591, open)

Body JSON `{redirect_uris:[...], client_name}`. Validate `redirect_uris` is a
non-empty array of absolute URIs. Mint a random `client_id`, store name +
redirect-uri allowlist + `created_at`. Return `{client_id, client_id_issued_at,
redirect_uris, token_endpoint_auth_method:"none", grant_types:
["authorization_code","refresh_token"]}`. No `client_secret` (public client).

### 6.3 `GET /oauth/authorize`

Query params: `response_type=code`, `client_id`, `redirect_uri`, `scope`,
`state`, `code_challenge`, `code_challenge_method=S256`, `resource`.

1. **Validate**: client exists; `redirect_uri` is an exact match in its
   allowlist; `response_type=code`; `code_challenge_method=S256`;
   `code_challenge` present; every requested scope ∈ the registry.
   - A missing/unknown `client_id` or a `redirect_uri` **not** in the
     allowlist → render the **OAuth error page** (HTTP 400). The server must
     **never redirect to an unvalidated `redirect_uri`.**
   - Other validation failures (bad scope, unsupported `response_type`/method) →
     redirect back to the validated `redirect_uri` with
     `?error=<code>&error_description=...&state=<state>` (RFC 6749 §4.1.2.1).
2. **Auth**: `req_user()`. If there is no web session → `302` to
   `/login?next=<url-encoded full authorize URL>`. After a successful login,
   `/login` redirects to `next` (§7).
3. **Render consent page**: client name + each requested scope's description
   from the registry, `[Allow]` / `[Deny]` buttons, a hidden **CSRF** field
   (§6.5), and the authorize request parameters carried through as hidden fields.

### 6.4 `POST /oauth/authorize` (the Allow / Deny submit)

Validate the web session and the **CSRF** token. Re-validate the request
parameters exactly as in §6.3 (never trust the round-tripped hidden fields
alone: re-check the client and redirect_uri against the DB).

- **Allow**: mint a random auth code; store `code_hash + client_id + uid +
  redirect_uri + scope + code_challenge + resource + expires_at(now+60s)`.
  Redirect to `redirect_uri?code=<code>&state=<state>`.
- **Deny**: redirect to `redirect_uri?error=access_denied&state=<state>`.

### 6.5 `POST /oauth/token`

`Content-Type: application/x-www-form-urlencoded`. Failures return the RFC 6749
JSON error shape `{error, error_description}` with the right status (400 invalid
request/grant, 401 invalid client).

- `grant_type=authorization_code`: params `code`, `redirect_uri`, `client_id`,
  `code_verifier`.
  1. Look up `sha256(code)`; if absent or `expires_at` past → `invalid_grant`.
  2. **Delete the code row now (single-use)** — even on subsequent failure it is
     spent.
  3. `redirect_uri` and `client_id` must match the stored values.
  4. `pkce_s256_verify(code_verifier, stored code_challenge)` must pass.
  5. Issue an **access token (TTL 3600s)** and a **refresh token (TTL 30d)**,
     both stored SHA-256-hashed with the granted scope + resource. Return
     `{access_token, token_type:"Bearer", expires_in:3600, refresh_token,
     scope}`.
- `grant_type=refresh_token`: params `refresh_token`, `client_id`.
  1. Validate the refresh token (exists, `kind='refresh'`, unexpired,
     `client_id` matches).
  2. **Rotate**: delete the old refresh token, issue a fresh access + refresh
     pair with the same scope/resource. Return the same response shape.
  - A presented refresh token that is absent (e.g. already rotated) →
    `invalid_grant`.

### 6.6 CSRF

The consent POST is the first mutating web form in the app. `sessions` gains a
random `csrf` token minted at login; the consent form renders it as a hidden
field; the POST handler constant-time compares it. This establishes the CSRF
pattern the umbrella §7 anticipated for future POST forms.

## 7. Config additions

- **`--base-url <url>`** (and matching `SOLARIUM_BASE_URL` env fallback), default
  `http://127.0.0.1:<port>`. Behind Caddy the C server sees only loopback and
  cannot infer its public origin, so the issuer, discovery endpoint URLs, and
  the protected-resource `resource` value must come from configuration. Stored on
  `SrvApp`.
- **`/login` gains `next=`**: `h_login_get` and `h_login_post` accept an optional
  `next` parameter and redirect there on success instead of the hardcoded
  `/boards`. `next` is validated to be a **local path** — it must begin with a
  single `/` and not `//` (open-redirect guard); anything else falls back to
  `/boards`.

## 8. Security posture (extends umbrella §9)

- **PKCE S256 mandatory**; `plain` and a missing challenge are rejected.
- **Auth codes**: single-use, 60s TTL, bound to client + redirect_uri + PKCE
  challenge + scope + resource.
- **redirect_uri**: exact-match allowlist per client; the server never redirects
  to an unvalidated URI (unknown client / bad redirect → error page, not
  redirect).
- **`next=` open-redirect guard**: local-path-only as above.
- **Tokens**: opaque 32-byte base64url, stored SHA-256-hashed, constant-time
  compared; access short-lived, refresh rotated on use.
- **Scopes**: opaque to the core, validated against the host registry; a request
  for an unregistered scope is rejected.
- **CSRF** on the consent POST; the session cookie stays `HttpOnly` +
  `SameSite=Lax` (+ `Secure` under `-s`).
- Prepared statements only; bounded request bodies + the existing CivetWeb
  timeouts; the login throttle already guards `/login`, which the authorize flow
  reuses.

## 9. Testing

### 9.1 Unit — pure suites under ASan/UBSan

- **`pkce_test`**: `pkce_s256_verify` against the **RFC 7636 published test
  vector** (verifier `dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk` →
  challenge `E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM`); a wrong verifier
  fails; a `plain`-style non-hashed match is rejected. The fixed vector doubles
  as the pair `srv_test.sh` uses, so the integration script needs no shell
  crypto.
- **`srv_oauth_test`**: scope-subset validation (requested ⊆ registry passes,
  an unregistered scope fails); `redirect_uri` allowlist matching (exact match
  passes, near-miss fails); consent-page rendering escapes the client name and
  scope descriptions (XSS guard, same discipline as web views).

### 9.2 Integration — `srv_test.sh` (real curl against a booted server)

The full dance, extending the existing gauntlet:

- Both discovery docs return 200 with the expected JSON fields (issuer, the
  three endpoints, `S256`, the two scopes).
- `POST /oauth/register` → 200; capture `client_id`.
- `GET /oauth/authorize` with **no session** → 302 to `/login?next=...`.
- Log in (existing flow), then `GET /oauth/authorize` → 200 consent page
  containing the client name and both scope descriptions.
- Extract the CSRF token from the consent HTML; `POST /oauth/authorize` (Allow)
  → 302 to `redirect_uri?code=...`; capture the code.
- `POST /oauth/token` (authorization_code, with the RFC 7636 `code_verifier`) →
  200; capture `access_token` + `refresh_token`; assert the granted `scope`.
- **`POST /oauth/token` with a wrong `code_verifier` → 400** (PKCE failure).
- **Reusing the same code → 400** (single-use).
- `POST /oauth/token` (refresh_token) → 200 new pair; the **old refresh token
  now fails** (rotation).
- Unknown `client_id` and a bad `redirect_uri` → error page (not a redirect).

### 9.3 Gauntlet

`build.sh` gains `srv_oauth.c` + `pkce.c` (server build + c89check list) and
`pkce_test` + `srv_oauth_test` (test list). c89check + the existing twin-lint run
in every gauntlet.

## 10. Non-goals (explicit)

- The **MCP surface** (`initialize` / `tools/list` / `tools/call`, `POST /mcp`,
  Origin validation, SSE) → **4b**. 4a issues tokens and exports the resolver;
  4b enforces them.
- **Per-user world ACL** — deferred; documented gap (any authenticated user
  reads any world). Revisit when a second real user exists.
- `--mcp-stdio` local transport → an MCP concern, 4b or later.
- JWTs; a token-introspection endpoint; a token-revocation endpoint (RFC 7009) —
  refresh rotation covers the main case; whole-device logout stays a later
  concern.
- "Remember this client" / consent-skipping — every authorize shows consent.
- TLS in C (Caddy terminates); multi-tenancy; Argon2 (PBKDF2 remains the interim
  KDF).

## 11. Files touched

- **New:** `srv_oauth.c` / `srv_oauth.h`, `pkce.c` / `pkce.h`, `pkce_test.c`,
  `srv_oauth_test.c`.
- **Modify:** `srv_db.c` (migration v3 + `sessions.csrf`); `srv_auth.c` /
  `srv_auth.h` (factor out reusable token mint/hash); `srv_web.c` / `srv_web.h`
  (consent + OAuth error pages); `srv_main.c` (six routes, `--base-url`,
  `/login next=`, `SOLARIUM_SCOPES[]`, OAuth config wiring); `srv_test.sh`
  (integration checks); `build.sh` (two TUs + two test binaries).

No change to `srv_events.c` projections; the OAuth tables are ordinary auth
state.
