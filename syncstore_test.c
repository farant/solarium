/* syncstore_test.c — the ~/.solarium store against a scratch base dir:
   machine mint/idempotence, token roundtrip, cursor, journal append/load/
   truncate durability semantics, arrivals rewrite, registry duplicate
   detection. Built by `build.sh syncstoretest` with ASan/UBSan. */

#include "syncstore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE "syncstore_test_dir"

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

int main(void) {
    SyncStore st;
    char m1[NID_LEN + 1], m2[NID_LEN + 1];
    char url[SYNCSTORE_URL_CAP], tok[64], prev[SYNCSTORE_PATH_CAP];
    char **lines = NULL;
    int n;

    system("rm -rf " BASE);

    expect(syncstore_init(&st, BASE), "init creates base dir");

    expect(syncstore_machine(&st, m1), "machine mints");
    expect(strlen(m1) == NID_LEN, "machine is a nid");
    expect(syncstore_machine(&st, m2) && strcmp(m1, m2) == 0, "machine stable across reads");

    expect(!syncstore_token_load(&st, url, sizeof url, tok, sizeof tok), "no token = signed out");
    expect(syncstore_token_save(&st, "http://127.0.0.1:8080", "TOKTOKTOK"), "token saves");
    expect(syncstore_token_load(&st, url, sizeof url, tok, sizeof tok)
           && strcmp(url, "http://127.0.0.1:8080") == 0
           && strcmp(tok, "TOKTOKTOK") == 0, "token roundtrips");
    syncstore_token_clear(&st);
    expect(!syncstore_token_load(&st, url, sizeof url, tok, sizeof tok), "clear signs out");

    expect(syncstore_cursor_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA") == 0, "cursor default 0");
    expect(syncstore_cursor_save(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", 42), "cursor saves");
    expect(syncstore_cursor_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA") == 42, "cursor roundtrips");

    expect(syncstore_journal_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines) == 0, "journal empty");
    expect(syncstore_journal_append(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "{\"op\":1}"), "append 1");
    expect(syncstore_journal_append(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "{\"op\":2}"), "append 2");
    expect(syncstore_journal_append(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "{\"op\":3}"), "append 3");
    n = syncstore_journal_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines);
    expect(n == 3 && strcmp(lines[0], "{\"op\":1}") == 0
                  && strcmp(lines[2], "{\"op\":3}") == 0, "journal loads 3 in order");
    syncstore_lines_free(lines, n);
    expect(syncstore_journal_truncate(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", 2), "truncate first 2");
    n = syncstore_journal_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines);
    expect(n == 1 && strcmp(lines[0], "{\"op\":3}") == 0, "tail survives truncate");
    syncstore_lines_free(lines, n);
    expect(syncstore_journal_clear(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA"), "journal clear");
    expect(syncstore_journal_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines) == 0, "cleared = empty");

    /* a partial trailing line (no newline) is ignored on load */
    {
        char path[SYNCSTORE_PATH_CAP + 64];
        FILE *f;
        sprintf(path, "%s/worlds/%s/journal", BASE, "01WAAAAAAAAAAAAAAAAAAAAAAA");
        f = fopen(path, "ab");
        fputs("{\"op\":4}\n{\"op\":5-CUT", f);
        fclose(f);
        n = syncstore_journal_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines);
        expect(n == 1 && strcmp(lines[0], "{\"op\":4}") == 0, "partial trailing line ignored");
        syncstore_lines_free(lines, n);
        syncstore_journal_clear(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA");
    }

    expect(syncstore_arrivals_append(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "{\"ev\":1}"), "arrival 1");
    expect(syncstore_arrivals_append(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "{\"ev\":2}"), "arrival 2");
    {
        char *keep[1];
        n = syncstore_arrivals_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines);
        expect(n == 2, "arrivals load 2");
        keep[0] = lines[1];
        expect(syncstore_arrivals_rewrite(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", keep, 1),
               "arrivals rewrite keeps 1");
        syncstore_lines_free(lines, n);
        n = syncstore_arrivals_load(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", &lines);
        expect(n == 1 && strcmp(lines[0], "{\"ev\":2}") == 0, "rewrite kept the right one");
        syncstore_lines_free(lines, n);
    }

    expect(syncstore_registry_note(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "/tmp/a/scene.stml",
                                   prev, sizeof prev) && prev[0] == 0,
           "registry first note, no prev");
    expect(syncstore_registry_note(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "/tmp/a/scene.stml",
                                   prev, sizeof prev) && strcmp(prev, "/tmp/a/scene.stml") == 0,
           "registry same path");
    expect(syncstore_registry_note(&st, "01WAAAAAAAAAAAAAAAAAAAAAAA", "/tmp/B/scene.stml",
                                   prev, sizeof prev) && strcmp(prev, "/tmp/a/scene.stml") == 0,
           "registry detects a different path (duplicate world)");

    system("rm -rf " BASE);
    printf(g_fail ? "syncstore_test: FAIL\n" : "syncstore_test: all ok\n");
    return g_fail;
}
