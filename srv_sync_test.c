/* srv_sync_test.c — the sync_op_valid rules. (Append idempotency and world
   scoping are covered at the events layer in srv_events_test; HTTP-level
   behavior by srv_test.sh — this binary owns the pure validation rules.)
   Built by `build.sh srvsynctest` with ASan/UBSan. */

#include "srv_sync.h"
#include "json.h"

#include <stdio.h>
#include <string.h>

/* linker stubs: srv_sync.o references srv_main.c's two hooks; the handlers
   are never called here, but the symbols must resolve. */
SrvDb *srv_app_db(void *app) { return (SrvDb *)app; }
void srv_app_throttle_key(struct mg_connection *c, char *out, size_t cap) {
    (void)c;
    if (cap) out[0] = 0;
}

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

static int valid(const char *json) {
    JsonValue *v = json_parse(json);
    int r = sync_op_valid(v);
    json_free(v);
    return r;
}

int main(void) {
    expect(valid("{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\","
                 "\"entity_kind\":\"board\","
                 "\"entity_nid\":\"01BRDAAAAAAAAAAAAAAAAAAAAA\","
                 "\"op\":\"create\",\"payload\":{\"title\":\"x\"}}"),
           "well-formed op valid");
    expect(!valid("{\"entity_kind\":\"board\",\"entity_nid\":\"01BRDAAAAAAAAAAAAAAAAAAAAA\","
                  "\"op\":\"create\",\"payload\":{}}"),
           "missing client_op invalid");
    expect(!valid("{\"client_op\":\"short\",\"entity_kind\":\"board\","
                  "\"entity_nid\":\"01BRDAAAAAAAAAAAAAAAAAAAAA\",\"op\":\"create\",\"payload\":{}}"),
           "short client_op invalid");
    expect(!valid("{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\",\"entity_kind\":\"gizmo\","
                  "\"entity_nid\":\"01BRDAAAAAAAAAAAAAAAAAAAAA\",\"op\":\"create\",\"payload\":{}}"),
           "unknown kind invalid");
    expect(!valid("{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\",\"entity_kind\":\"board\","
                  "\"entity_nid\":\"01BRDAAAAAAAAAAAAAAAAAAAAA\",\"op\":\"upsert\",\"payload\":{}}"),
           "unknown op invalid");
    expect(!valid("{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\",\"entity_kind\":\"board\","
                  "\"entity_nid\":\"01BRDAAAAAAAAAAAAAAAAAAAAA\",\"op\":\"create\"}"),
           "missing payload invalid");
    expect(!valid("[1,2,3]"), "non-object invalid");
    expect(!valid(NULL == NULL ? "null" : ""), "null invalid");

    /* oversized payload: build > SYNC_PAYLOAD_CAP (8192) of text */
    {
        static char big[9500];
        static char op[9800];
        int i;
        for (i = 0; i < 9000; i++) big[i] = 'a';
        big[9000] = 0;
        sprintf(op, "{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\","
                    "\"entity_kind\":\"card\",\"entity_nid\":\"01CRDAAAAAAAAAAAAAAAAAAAAA\","
                    "\"op\":\"update\",\"payload\":{\"text\":\"%s\"}}", big);
        expect(!valid(op), "oversized payload invalid");
    }

    /* 12-deep nested payload: exceeds SYNC_PAYLOAD_DEPTH_MAX (8) */
    {
        static char deep[512];
        int i, pos = 0;
        pos += sprintf(deep + pos, "{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\","
                                   "\"entity_kind\":\"card\",\"entity_nid\":\"01CRDAAAAAAAAAAAAAAAAAAAAA\","
                                   "\"op\":\"update\",\"payload\":");
        for (i = 0; i < 12; i++) pos += sprintf(deep + pos, "{\"a\":");
        pos += sprintf(deep + pos, "1");
        for (i = 0; i < 12; i++) pos += sprintf(deep + pos, "}");
        pos += sprintf(deep + pos, "}");
        deep[pos] = 0;
        expect(!valid(deep), "12-deep nested payload invalid");
    }

    /* 3-deep nested payload: well under SYNC_PAYLOAD_DEPTH_MAX (8) */
    {
        expect(valid("{\"client_op\":\"01OPAAAAAAAAAAAAAAAAAAAAAA\","
                     "\"entity_kind\":\"card\",\"entity_nid\":\"01CRDAAAAAAAAAAAAAAAAAAAAA\","
                     "\"op\":\"update\",\"payload\":{\"a\":{\"b\":{\"c\":1}}}}"),
               "3-deep nested payload valid");
    }

    printf(g_fail ? "srv_sync_test: FAIL\n" : "srv_sync_test: all ok\n");
    return g_fail;
}
