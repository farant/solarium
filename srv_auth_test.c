/* srv_auth_test.c — password roundtrip, session mint/validate/expire/logout,
   per-IP throttle. Uses the _iters variant with a small count so the test
   stays fast; production uses SRV_PBKDF2_ITERS. Built by `build.sh
   srvauthtest` with ASan/UBSan. */

#include "srv_auth.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DBF "srv_auth_test.db"
#define FAST_ITERS 1000u

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

int main(void) {
    SrvDb db;
    char tok[SRV_TOKEN_CHARS + 1], tok2[SRV_TOKEN_CHARS + 1];
    long uid;
    int i;

    unlink(DBF); unlink(DBF "-wal"); unlink(DBF "-shm");
    if (srv_db_open(&db, DBF) != 0) { printf("FAIL: open\n"); return 1; }

    expect(srv_auth_user_create_iters(&db, "fran", "hunter2boogaloo", FAST_ITERS) == 0,
           "create user");
    expect(srv_auth_user_create_iters(&db, "fran", "whatever12", FAST_ITERS) != 0,
           "duplicate name rejected");
    expect(srv_auth_user_create_iters(&db, "Fran!", "whatever12", FAST_ITERS) != 0,
           "bad name rejected");
    expect(srv_auth_user_create_iters(&db, "shorty", "short", FAST_ITERS) != 0,
           "short password rejected");

    uid = srv_auth_login(&db, "fran", "hunter2boogaloo", tok);
    expect(uid > 0, "login good");
    expect(strlen(tok) == SRV_TOKEN_CHARS, "token is 43 chars");
    expect(srv_auth_session_user(&db, tok) == uid, "session validates");

    expect(srv_auth_login(&db, "fran", "wrongwrong", tok2) == 0, "login bad pass");
    expect(srv_auth_login(&db, "nobody", "hunter2boogaloo", tok2) == 0, "login bad user");

    /* two sessions coexist */
    expect(srv_auth_login(&db, "fran", "hunter2boogaloo", tok2) == uid, "second login");
    expect(srv_auth_session_user(&db, tok2) == uid, "second session validates");

    srv_auth_logout(&db, tok);
    expect(srv_auth_session_user(&db, tok) == 0, "logged-out token dead");
    expect(srv_auth_session_user(&db, tok2) == uid, "other session survives");

    expect(srv_auth_session_user(&db, "notatoken") == 0, "garbage token rejected");

    /* expiry: back-date a session directly and check it dies */
    srv_db_wlock(&db);
    srv_db_exec(&db, "UPDATE sessions SET expires_at = 1;");
    srv_db_wunlock(&db);
    expect(srv_auth_session_user(&db, tok2) == 0, "expired session rejected");

    /* throttle: 10 fails trip it; clear resets */
    expect(srv_auth_throttle_ok(&db, "10.0.0.1"), "fresh ip allowed");
    for (i = 0; i < 10; i++) srv_auth_throttle_fail(&db, "10.0.0.1");
    expect(!srv_auth_throttle_ok(&db, "10.0.0.1"), "10 fails trip the throttle");
    expect(srv_auth_throttle_ok(&db, "10.0.0.2"), "other ip unaffected");
    srv_auth_throttle_clear(&db, "10.0.0.1");
    expect(srv_auth_throttle_ok(&db, "10.0.0.1"), "clear resets");

    /* v2: device tokens */
    {
        char dtok[SRV_TOKEN_CHARS + 1], dtok2[SRV_TOKEN_CHARS + 1];
        char machine[64];
        long duid;

        duid = srv_auth_device_create(&db, "fran", "hunter2boogaloo",
                                      "01MACHINEAAAAAAAAAAAAAAAAA", "laptop", dtok);
        expect(duid > 0, "device create");
        expect(strlen(dtok) == SRV_TOKEN_CHARS, "device token 43 chars");
        expect(srv_auth_device_user(&db, dtok, machine) == duid, "device token validates");
        expect(strcmp(machine, "01MACHINEAAAAAAAAAAAAAAAAA") == 0, "machine tag round-trips");
        expect(srv_auth_device_create(&db, "fran", "wrongwrong",
                                      "01MACHINEAAAAAAAAAAAAAAAAA", "laptop", dtok2) == 0,
               "device create bad pass");
        expect(srv_auth_device_user(&db, "notatoken", machine) == 0, "garbage device token");

        /* sessions and device tokens are separate spaces: a session token
           must not validate as a device token */
        expect(srv_auth_device_user(&db, tok2, machine) == 0, "session token is not a device token");
    }

    /* v2: sweep removes expired sessions and lapsed throttle rows */
    {
        srv_db_wlock(&db);
        srv_db_exec(&db, "UPDATE sessions SET expires_at = 1;");
        srv_db_exec(&db, "INSERT INTO login_attempts(ip,fails,window_start)"
                         " VALUES('10.9.9.9', 3, 1);");
        srv_db_wunlock(&db);
        srv_auth_sweep(&db);
        {
            sqlite3 *r = srv_db_ropen(&db);
            sqlite3_stmt *st = NULL;
            int nsess = -1, nthr = -1;
            sqlite3_prepare_v2(r, "SELECT COUNT(*) FROM sessions", -1, &st, NULL);
            if (sqlite3_step(st) == SQLITE_ROW) nsess = sqlite3_column_int(st, 0);
            sqlite3_finalize(st); st = NULL;
            sqlite3_prepare_v2(r, "SELECT COUNT(*) FROM login_attempts WHERE ip='10.9.9.9'",
                               -1, &st, NULL);
            if (sqlite3_step(st) == SQLITE_ROW) nthr = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
            srv_db_rclose(r);
            expect(nsess == 0, "sweep drops expired sessions");
            expect(nthr == 0, "sweep drops lapsed throttle rows");
        }
    }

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

    srv_db_close(&db);
    unlink(DBF); unlink(DBF "-wal"); unlink(DBF "-shm");
    if (g_fail) { printf("srv_auth_test: FAIL\n"); return 1; }
    printf("srv_auth_test: all ok\n");
    return 0;
}
