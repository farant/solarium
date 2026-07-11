/* srv_main.c — solsrv entry point: flags, CivetWeb boot, the route table and
   HTTP handlers, and (Task 9) the admin CLI. Strict C89; binds loopback only —
   Caddy fronts it in production (spec §8). One catch-all CivetWeb handler
   ("**") dispatches through ROUTES[] so all routing lives in one table. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include <civetweb.h>

#include "srv_db.h"
#include "srv_events.h"
#include "srv_auth.h"
#include "srv_web.h"
#include "srv_sync.h"
#include "srv_net.h"
#include "srv_oauth.h"
#include "nid.h"

struct SrvApp {
    SrvDb db;
    int   secure_cookies;   /* -s: append "; Secure" (production, behind Caddy) */
    char  base_url[512];    /* issuer / public origin (spec §7) */
    char  mcp_url[560];     /* base_url + "/mcp" */
    SrvOAuthCfg oauth;
};

static volatile sig_atomic_t g_stop = 0;
static void on_stop(int sig) { (void)sig; g_stop = 1; }

static void copy_capped(char *dst, size_t cap, const char *src) {
    size_t n;
    if (!src) { dst[0] = 0; return; }
    n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* The throttle key for this request: normally the TCP peer, but when the
   peer is loopback (i.e. Caddy is fronting us) trust the LAST hop of
   X-Forwarded-For — the entry Caddy itself appended. Never trust XFF from
   a non-loopback peer. */
static void throttle_key(struct mg_connection *c, char *out, size_t cap) {
    const struct mg_request_info *ri = mg_get_request_info(c);
    const char *xff;
    const char *p;
    copy_capped(out, cap, ri->remote_addr);
    if (strcmp(ri->remote_addr, "127.0.0.1") != 0
        && strcmp(ri->remote_addr, "::1") != 0) return;
    xff = mg_get_header(c, "X-Forwarded-For");
    if (!xff || !xff[0]) return;
    p = strrchr(xff, ',');           /* last hop = appended by our proxy */
    p = p ? p + 1 : xff;
    while (*p == ' ' || *p == '\t') p++;
    if (*p) copy_capped(out, cap, p);
}

/* ---- srv_sync.h accessors ----------------------------------------------- */

/* srv_app_db: lets srv_sync.c reach the db without seeing SrvApp's layout. */
SrvDb *srv_app_db(void *app) { return &((SrvApp *)app)->db; }

/* srv_app_throttle_key: exports the loopback-XFF keying rule to srv_sync.c. */
void srv_app_throttle_key(struct mg_connection *c, char *out, size_t cap) {
    throttle_key(c, out, cap);
}

/* The ONLY Solarium-specific OAuth code: the scope registry. */
static const OAuthScope SOLARIUM_SCOPES[] = {
    { "boards:read",  "Read your boards and cards" },
    { "boards:write", "Create and edit your boards and cards" }
};

SrvOAuthCfg *srv_app_oauth_cfg(void *app) { return &((SrvApp *)app)->oauth; }

/* A safe post-login redirect target: a local absolute path only (no scheme,
   no protocol-relative "//host"). Prevents open redirects. */
static int is_local_path(const char *s) {
    return s && s[0] == '/' && s[1] != '/';
}

/* ---- response helpers --------------------------------------------------- */

/* extra_hdr: NULL or one or more full "Name: value\r\n" lines. */
static void send_page(struct mg_connection *c, int status, const char *reason,
                      const Sb *body, const char *extra_hdr) {
    mg_printf(c, "HTTP/1.1 %d %s\r\n"
                 "Content-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %lu\r\n"
                 "Cache-Control: no-store\r\n"
                 "%s"
                 "Connection: close\r\n\r\n",
              status, reason, (unsigned long)body->len,
              extra_hdr ? extra_hdr : "");
    mg_write(c, body->buf, body->len);
}

static void send_redirect(struct mg_connection *c, const char *loc,
                          const char *set_cookie) {
    mg_printf(c, "HTTP/1.1 302 Found\r\n"
                 "Location: %s\r\n"
                 "%s"
                 "Content-Length: 0\r\nConnection: close\r\n\r\n",
              loc, set_cookie ? set_cookie : "");
}

static void send_error_page(struct mg_connection *c, int status,
                            const char *reason, const char *msg) {
    Sb b;
    sb_init(&b);
    web_page_error(&b, status, msg);
    send_page(c, status, reason, &b, NULL);
    sb_free(&b);
}

/* The request's session user id (0 if none). If token_out is non-NULL it
   receives the raw cookie token (valid or not) — logout wants it either way. */
static long req_user(struct mg_connection *c, SrvApp *app,
                     char token_out[SRV_TOKEN_CHARS + 1]) {
    const char *hdr = mg_get_header(c, "Cookie");
    char tok[SRV_TOKEN_CHARS + 1];
    if (token_out) token_out[0] = 0;
    if (!hdr) return 0;
    if (mg_get_cookie(hdr, "sid", tok, sizeof tok) < 0) return 0;
    if (token_out) strcpy(token_out, tok);
    return srv_auth_session_user(&app->db, tok);
}

/* ---- handlers ----------------------------------------------------------- */

static int h_health(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    (void)app;
    mg_printf(c, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                 "Content-Length: 3\r\nConnection: close\r\n\r\nok\n");
    return 200;
}

static int h_root(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    (void)app;
    send_redirect(c, "/boards", NULL);
    return 302;
}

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

static int h_login_post(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    char body[4096], probe[1], user[64], pass[256];
    char next[1024];
    char token[SRV_TOKEN_CHARS + 1];
    char cookie[256];
    char tkey[64];
    Sb b;
    int n = 0, r = 0;
    long uid;

    throttle_key(c, tkey, sizeof tkey);

    if (!srv_auth_throttle_ok(&app->db, tkey)) {
        sb_init(&b);
        web_page_login(&b, "Too many attempts. Try again later.", NULL);
        send_page(c, 429, "Too Many Requests", &b, NULL);
        sb_free(&b);
        return 429;
    }

    while (n < (int)sizeof body
           && (r = mg_read(c, body + n, sizeof body - (size_t)n)) > 0) n += r;
    if (n == (int)sizeof body && mg_read(c, probe, 1) > 0) {
        send_error_page(c, 413, "Payload Too Large", "Request too large.");
        return 413;
    }

    if (mg_get_var(body, (size_t)n, "user", user, sizeof user) < 0) user[0] = 0;
    if (mg_get_var(body, (size_t)n, "pass", pass, sizeof pass) < 0) pass[0] = 0;
    if (mg_get_var(body, (size_t)n, "next", next, sizeof next) < 0) next[0] = 0;

    uid = srv_auth_login(&app->db, user, pass, token);
    if (uid < 0) {
        send_error_page(c, 500, "Internal Server Error", "Login unavailable.");
        return 500;
    }
    if (uid == 0) {
        srv_auth_throttle_fail(&app->db, tkey);
        sb_init(&b);
        web_page_login(&b, "Bad username or password.", is_local_path(next) ? next : NULL);
        send_page(c, 403, "Forbidden", &b, NULL);
        sb_free(&b);
        return 403;
    }
    srv_auth_throttle_clear(&app->db, tkey);

    sprintf(cookie, "Set-Cookie: sid=%s; Path=/; HttpOnly; SameSite=Lax; Max-Age=2592000%s\r\n",
            token, app->secure_cookies ? "; Secure" : "");
    send_redirect(c, is_local_path(next) ? next : "/boards", cookie);
    return 302;
}

static int h_logout_post(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    char tok[SRV_TOKEN_CHARS + 1];
    if (req_user(c, app, tok) > 0) srv_auth_logout(&app->db, tok);
    send_redirect(c, "/login", "Set-Cookie: sid=; Path=/; HttpOnly; Max-Age=0\r\n");
    return 302;
}

static int h_boards_get(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    WebBoardRow *rows;
    Sb b;
    int n = 0;

    if (req_user(c, app, NULL) == 0) {
        send_redirect(c, "/login", NULL);
        return 302;
    }

    r = srv_db_ropen(&app->db);
    if (!r) {
        send_error_page(c, 500, "Internal Server Error", "Database unavailable.");
        return 500;
    }
    rows = (WebBoardRow *)calloc(256, sizeof *rows);
    if (!rows) {
        srv_db_rclose(r);
        send_error_page(c, 500, "Internal Server Error", "Out of memory.");
        return 500;
    }

    if (sqlite3_prepare_v2(r,
            "SELECT b.nid, b.title, b.updated_at,"
            " COALESCE(w.name,''), COALESCE(u.name,'')"
            " FROM boards b"
            " LEFT JOIN worlds w ON w.world_id=b.world_id AND b.world_id<>''"
            " LEFT JOIN users  u ON u.id=b.updated_by AND b.updated_by<>0"
            " WHERE b.deleted=0"
            " ORDER BY b.updated_at DESC, b.nid LIMIT 256", -1, &st, NULL) == SQLITE_OK) {
        while (n < 256 && sqlite3_step(st) == SQLITE_ROW) {
            copy_capped(rows[n].nid, sizeof rows[n].nid,
                        (const char *)sqlite3_column_text(st, 0));
            copy_capped(rows[n].title, sizeof rows[n].title,
                        (const char *)sqlite3_column_text(st, 1));
            rows[n].updated_at = (long)sqlite3_column_int64(st, 2);
            copy_capped(rows[n].world, sizeof rows[n].world,
                        (const char *)sqlite3_column_text(st, 3));
            copy_capped(rows[n].by, sizeof rows[n].by,
                        (const char *)sqlite3_column_text(st, 4));
            n++;
        }
        sqlite3_finalize(st);
    }
    srv_db_rclose(r);

    sb_init(&b);
    web_page_boards(&b, rows, n, (long)time(NULL));
    send_page(c, 200, "OK", &b, NULL);
    sb_free(&b);
    free(rows);
    return 200;
}

static int h_board_get(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    const struct mg_request_info *ri = mg_get_request_info(c);
    const char *nid = ri->local_uri + 8;   /* past "/boards/" */
    sqlite3 *r;
    sqlite3_stmt *st = NULL;
    WebBoardRow board;
    WebCardRow *cards;
    Sb b;
    int n = 0, truncated = 0, found = 0, i;
    long now = (long)time(NULL);

    if (req_user(c, app, NULL) == 0) {
        send_redirect(c, "/login", NULL);
        return 302;
    }

    r = srv_db_ropen(&app->db);
    if (!r) {
        send_error_page(c, 500, "Internal Server Error", "Database unavailable.");
        return 500;
    }

    memset(&board, 0, sizeof board);
    copy_capped(board.nid, sizeof board.nid, nid);
    if (sqlite3_prepare_v2(r,
            "SELECT b.title, COALESCE(w.name,''), b.updated_at, COALESCE(u.name,'')"
            " FROM boards b"
            " LEFT JOIN worlds w ON w.world_id=b.world_id AND b.world_id<>''"
            " LEFT JOIN users  u ON u.id=b.updated_by AND b.updated_by<>0"
            " WHERE b.nid=?1 AND b.deleted=0", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, nid, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            found = 1;
            copy_capped(board.title, sizeof board.title,
                        (const char *)sqlite3_column_text(st, 0));
            copy_capped(board.world, sizeof board.world,
                        (const char *)sqlite3_column_text(st, 1));
            board.updated_at = (long)sqlite3_column_int64(st, 2);
            copy_capped(board.by, sizeof board.by,
                        (const char *)sqlite3_column_text(st, 3));
        }
        sqlite3_finalize(st);
    }
    if (!found) {
        srv_db_rclose(r);
        send_error_page(c, 404, "Not Found", "No such board.");
        return 404;
    }

    cards = (WebCardRow *)calloc(2000, sizeof *cards);
    if (!cards) {
        srv_db_rclose(r);
        send_error_page(c, 500, "Internal Server Error", "Out of memory.");
        return 500;
    }
    st = NULL;
    if (sqlite3_prepare_v2(r,
            "SELECT c.nid, c.page, c.kind, c.text, c.updated_at, COALESCE(u.name,'')"
            " FROM cards c"
            " LEFT JOIN users u ON u.id=c.updated_by AND c.updated_by<>0"
            " WHERE c.board_nid=?1 AND c.deleted=0"
            " ORDER BY c.page, c.y DESC, c.x ASC LIMIT 2001", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, nid, -1, SQLITE_STATIC);
        while (n < 2000 && sqlite3_step(st) == SQLITE_ROW) {
            const char *txt = (const char *)sqlite3_column_text(st, 3);
            size_t tlen = txt ? strlen(txt) : 0;
            copy_capped(cards[n].nid, sizeof cards[n].nid,
                        (const char *)sqlite3_column_text(st, 0));
            copy_capped(cards[n].page, sizeof cards[n].page,
                        (const char *)sqlite3_column_text(st, 1));
            copy_capped(cards[n].kind, sizeof cards[n].kind,
                        (const char *)sqlite3_column_text(st, 2));
            cards[n].text = (char *)malloc(tlen + 1);
            if (cards[n].text) {
                memcpy(cards[n].text, txt ? txt : "", tlen);
                cards[n].text[tlen] = 0;
            }
            cards[n].updated_at = (long)sqlite3_column_int64(st, 4);
            copy_capped(cards[n].by, sizeof cards[n].by,
                        (const char *)sqlite3_column_text(st, 5));
            n++;
        }
        if (n == 2000 && sqlite3_step(st) == SQLITE_ROW) truncated = 1;
        sqlite3_finalize(st);
    }
    srv_db_rclose(r);

    sb_init(&b);
    web_page_board(&b, &board, cards, n, truncated, now);
    send_page(c, 200, "OK", &b, NULL);
    sb_free(&b);
    for (i = 0; i < n; i++) free(cards[i].text);
    free(cards);
    return 200;
}

/* ---- route table (spec §4: method + path -> handler) -------------------- */

typedef struct Route {
    const char *method;
    const char *path;
    int (*fn)(struct mg_connection *c, void *app);
} Route;

static const Route ROUTES[] = {
    { "GET",  "/health", h_health      },
    { "GET",  "/",       h_root        },
    { "GET",  "/login",  h_login_get   },
    { "POST", "/login",  h_login_post  },
    { "POST", "/logout",      h_logout_post  },
    { "GET",  "/boards",      h_boards_get   },
    { "POST", "/auth/device", h_auth_device  },
    { "POST", "/worlds",      h_worlds       },
    { "POST", "/sync/push",   h_sync_push    },
    { "GET",  "/sync/pull",   h_sync_pull    },
    { "GET",  "/.well-known/oauth-authorization-server", h_oauth_meta     },
    { "GET",  "/.well-known/oauth-protected-resource",   h_oauth_resource },
    { "POST", "/oauth/register",   h_oauth_register      },
    { "GET",  "/oauth/authorize",  h_oauth_authorize_get },
    { "POST", "/oauth/authorize",  h_oauth_authorize_post },
    { "POST", "/oauth/token",      h_oauth_token }
};

static int route_all(struct mg_connection *c, void *ud) {
    SrvApp *app = (SrvApp *)ud;
    const struct mg_request_info *ri = mg_get_request_info(c);
    int i;
    int n = (int)(sizeof ROUTES / sizeof ROUTES[0]);

    for (i = 0; i < n; i++) {
        if (strcmp(ri->request_method, ROUTES[i].method) == 0
            && strcmp(ri->local_uri, ROUTES[i].path) == 0) {
            return ROUTES[i].fn(c, app);
        }
    }
    if (strcmp(ri->request_method, "GET") == 0
        && strncmp(ri->local_uri, "/boards/", 8) == 0) {
        return h_board_get(c, app);
    }
    send_error_page(c, 404, "Not Found", "No such page.");
    return 404;
}

/* ---- entry -------------------------------------------------------------- */

int main(int argc, char **argv) {
    static SrvApp app;              /* zero-initialized, process-lifetime */
    const char *port = "127.0.0.1:8080";
    const char *dbpath = "solsrv.db";
    const char *adduser = NULL;
    const char *baseurl = NULL;
    int seed = 0;
    struct mg_callbacks cbs;
    struct mg_context *ctx;
    const char *opts[8];
    int i, n = 0;

    int p_given = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) { port = argv[++i]; p_given = 1; }
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) dbpath = argv[++i];
        else if (strcmp(argv[i], "-s") == 0) app.secure_cookies = 1;
        else if (strcmp(argv[i], "--adduser") == 0 && i + 1 < argc) adduser = argv[++i];
        else if (strcmp(argv[i], "--seed") == 0) seed = 1;
        else if (strcmp(argv[i], "--base-url") == 0 && i + 1 < argc) baseurl = argv[++i];
        else {
            fprintf(stderr, "usage: solsrv [-p host:port] [-d dbfile] [-s]"
                            " [--adduser name] [--seed] [--base-url url]\n"
                            "  -p wins over the PORT env var wins over the "
                            "127.0.0.1:8080 default.\n"
                            "  PORT may be a bare port (bound on loopback) or a "
                            "full host:port.\n");
            return 2;
        }
    }

    /* PORT env var: a fallback when -p is absent. A bare number binds on
       loopback (never a non-loopback default); a value with a ':' is used
       verbatim so container platforms that inject host:port also work. */
    if (!p_given) {
        const char *env = getenv("PORT");
        if (env && env[0]) {
            if (strchr(env, ':')) {
                port = env;
            } else {
                static char envport[128];
                sprintf(envport, "127.0.0.1:%.100s", env);
                port = envport;
            }
        }
    }

    if (adduser) {
        char pw[256];
        size_t l;
        if (srv_db_open(&app.db, dbpath) != 0) return 1;
        if (!fgets(pw, sizeof pw, stdin)) {
            fprintf(stderr, "solsrv: --adduser reads the password from stdin\n");
            srv_db_close(&app.db);
            return 2;
        }
        l = strlen(pw);
        while (l > 0 && (pw[l - 1] == '\n' || pw[l - 1] == '\r')) pw[--l] = 0;
        if (srv_auth_user_create(&app.db, adduser, pw) != 0) {
            fprintf(stderr, "solsrv: adduser failed"
                    " (name [a-z0-9_-]{1,32}, unique; password >= 8 chars)\n");
            srv_db_close(&app.db);
            return 1;
        }
        printf("user '%s' created\n", adduser);
        srv_db_close(&app.db);
        return 0;
    }

    if (seed) {
        static const char *TITLES[2] = { "Welcome to Solarium", "Reading list" };
        char nidbuf[NID_LEN + 1];
        char board0[NID_LEN + 1];
        char payload[128];
        SrvEventIn ev;
        sqlite3 *r;
        sqlite3_stmt *st = NULL;
        long id;
        int existing = 0, k;

        if (srv_db_open(&app.db, dbpath) != 0) return 1;
        r = srv_db_ropen(&app.db);
        if (r) {
            if (sqlite3_prepare_v2(r, "SELECT COUNT(*) FROM boards", -1, &st, NULL) == SQLITE_OK
                && sqlite3_step(st) == SQLITE_ROW) {
                existing = sqlite3_column_int(st, 0);
            }
            sqlite3_finalize(st);
            srv_db_rclose(r);
        }
        if (existing > 0) {
            fprintf(stderr, "solsrv: boards exist, refusing to seed\n");
            srv_db_close(&app.db);
            return 1;
        }
        for (k = 0; k < 2; k++) {
            nid_generate(nidbuf);
            if (k == 0) strcpy(board0, nidbuf);
            memset(&ev, 0, sizeof ev);
            ev.actor_id = 0;                 /* system */
            ev.origin_device = "seed";
            ev.world_id = "";
            ev.client_op = "";
            ev.entity_kind = "board";
            ev.entity_nid = nidbuf;
            ev.op = "create";
            /* static titles — nothing to JSON-escape */
            sprintf(payload, "{\"title\":\"%s\"}", TITLES[k]);
            ev.payload = payload;
            if (srv_events_append(&app.db, &ev, &id) != 0) {
                fprintf(stderr, "solsrv: seed append failed\n");
                srv_db_close(&app.db);
                return 1;
            }
        }
        {
            static const char *CARDTEXT[2] = { "first card text", "second card text" };
            static const char *CARDY[2]    = { "0.5", "0.2" };
            char cnid[NID_LEN + 1];
            char cpayload[256];
            int j;
            for (j = 0; j < 2; j++) {
                nid_generate(cnid);
                memset(&ev, 0, sizeof ev);
                ev.actor_id = 0;
                ev.origin_device = "seed";
                ev.world_id = "";
                ev.client_op = "";
                ev.entity_kind = "card";
                ev.entity_nid = cnid;
                ev.op = "create";
                sprintf(cpayload,
                    "{\"board\":\"%s\",\"page\":\"/\",\"kind\":\"note\","
                    "\"text\":\"%s\",\"x\":0.1,\"y\":%s,\"w\":0.3,\"h\":0.2}",
                    board0, CARDTEXT[j], CARDY[j]);
                ev.payload = cpayload;
                if (srv_events_append(&app.db, &ev, &id) != 0) {
                    fprintf(stderr, "solsrv: seed card append failed\n");
                    srv_db_close(&app.db);
                    return 1;
                }
            }
        }
        printf("seeded 2 boards, 2 cards\n");
        printf("card board %s\n", board0);
        srv_db_close(&app.db);
        return 0;
    }

    /* Refuse to start if the port is already served — otherwise macOS's
       SO_REUSEADDR (set by CivetWeb) lets solsrv co-bind and requests split
       across both servers. Fail loudly instead. */
    if (srv_port_in_use(port)) {
        fprintf(stderr,
                "solsrv: %s is already in use — another server is listening there.\n"
                "Refusing to start (the port would otherwise be silently shared).\n"
                "Choose another: -p host:port, or set the PORT env var.\n", port);
        return 1;
    }

    if (!baseurl) baseurl = getenv("SOLARIUM_BASE_URL");
    if (baseurl)                    copy_capped(app.base_url, sizeof app.base_url, baseurl);
    else if (strchr(port, ':'))     sprintf(app.base_url, "http://%s", port);          /* host:port */
    else                            sprintf(app.base_url, "http://127.0.0.1:%s", port); /* bare port */
    sprintf(app.mcp_url, "%s/mcp", app.base_url);
    app.oauth.issuer   = app.base_url;
    app.oauth.resource = app.mcp_url;
    app.oauth.scopes   = SOLARIUM_SCOPES;
    app.oauth.nscopes  = (int)(sizeof SOLARIUM_SCOPES / sizeof SOLARIUM_SCOPES[0]);

    if (srv_db_open(&app.db, dbpath) != 0) return 1;
    srv_auth_sweep(&app.db);   /* drop expired sessions + stale throttle rows */

    opts[n++] = "listening_ports";    opts[n++] = port;
    opts[n++] = "num_threads";        opts[n++] = "8";
    opts[n++] = "request_timeout_ms"; opts[n++] = "10000";
    opts[n] = NULL;

    mg_init_library(0);
    memset(&cbs, 0, sizeof cbs);
    ctx = mg_start(&cbs, NULL, opts);
    if (!ctx) {
        fprintf(stderr, "solsrv: mg_start failed on %s\n", port);
        srv_db_close(&app.db);
        return 1;
    }
    mg_set_request_handler(ctx, "**", route_all, &app);

    signal(SIGINT, on_stop);
    signal(SIGTERM, on_stop);
    printf("solsrv listening on %s (db %s)\n", port, dbpath);
    while (!g_stop) sleep(1);

    mg_stop(ctx);
    mg_exit_library();
    srv_db_close(&app.db);
    return 0;
}
