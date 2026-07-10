/* sync_snap_test.c — snapshot extraction + diff over a hand-built headless
   Scene: creates, changed-fields-only updates, deletes, the zero-ops-after-
   load invariant, and non-synced objects staying invisible. Built by
   `build.sh syncsnaptest` with ASan/UBSan. */

#include "sync_snap.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

static sol_u32 mk_board(Scene *s, const char *name) {
    Mesh none;
    vec3 p = {0, 0, 0}, sc = {1, 1, 1};
    quat q = {0, 0, 0, 1};
    sol_u32 h;
    float wh[3];
    memset(&none, 0, sizeof none);
    h = scene_add(s, 0, none, p, q, sc);
    scene_mesh_ref_set(s, h, "board");
    wh[0] = 2.0f; wh[1] = 1.2f; wh[2] = 0.05f;
    scene_mesh_params_set(s, h, wh, 3);
    scene_meta_set(s, h, "name", name);
    scene_meta_set(s, h, "workspace", "home");
    return h;
}

static sol_u32 mk_note(Scene *s, sol_u32 board, const char *text, float x, float y) {
    Mesh none;
    vec3 p = {0, 0, 0}, sc = {1, 1, 1};
    quat q = {0, 0, 0, 1};
    sol_u32 h;
    float wh[3];
    memset(&none, 0, sizeof none);
    p.x = x; p.y = y;
    h = scene_add(s, board, none, p, q, sc);
    scene_kind_set(s, h, KIND_NOTE);
    scene_mesh_ref_set(s, h, "card");
    wh[0] = 0.4f; wh[1] = 0.3f; wh[2] = 0.01f;
    scene_mesh_params_set(s, h, wh, 3);
    scene_meta_set(s, h, "text", text);
    scene_meta_set(s, h, "page", "/");
    return h;
}

int main(void) {
    Scene s;
    Snap a, b;
    SnapOps ops;
    sol_u32 board, note;

    scene_init(&s);
    board = mk_board(&s, "board");
    note  = mk_note(&s, board, "hello", 0.1f, 0.2f);

    /* a decoy the snapshot must ignore: a plain prop */
    {
        Mesh none; vec3 p = {0,0,0}, sc = {1,1,1}; quat q = {0,0,0,1};
        sol_u32 prop;
        memset(&none, 0, sizeof none);
        prop = scene_add(&s, 0, none, p, q, sc);
        scene_mesh_ref_set(&s, prop, "room");
    }

    snap_take(&s, &a);
    expect(a.count == 2, "snap sees board + card only");

    /* the zero-ops-after-load invariant */
    snap_take(&s, &b);
    snap_diff(&a, &b, &ops);
    expect(ops.count == 0, "identical snaps diff to zero ops");
    snap_ops_free(&ops);
    snap_free(&b);

    /* text edit -> exactly one update op carrying only text */
    scene_meta_set(&s, note, "text", "hello, world");
    snap_take(&s, &b);
    snap_diff(&a, &b, &ops);
    expect(ops.count == 1, "one op for a text edit");
    expect(strstr(ops.lines[0], "\"op\":\"update\"") != NULL, "it is an update");
    expect(strstr(ops.lines[0], "\"text\":\"hello, world\"") != NULL, "carries new text");
    expect(strstr(ops.lines[0], "\"x\":") == NULL, "does not carry unchanged x");
    expect(strstr(ops.lines[0], "\"client_op\":\"") != NULL, "client_op minted");
    snap_ops_free(&ops);
    snap_free(&a);
    a = b;

    /* move -> update carrying x/y only */
    {
        SceneObject *o = scene_get(&s, note);
        o->pos.x = 0.5f;
        o->pos.y = -0.1f;
    }
    snap_take(&s, &b);
    snap_diff(&a, &b, &ops);
    expect(ops.count == 1 && strstr(ops.lines[0], "\"x\":0.5") != NULL
           && strstr(ops.lines[0], "\"text\":") == NULL, "move carries x/y only");
    snap_ops_free(&ops);
    snap_free(&a);
    a = b;

    /* new card -> create with full payload incl. board + kind */
    mk_note(&s, board, "second", 0.0f, 0.0f);
    snap_take(&s, &b);
    snap_diff(&a, &b, &ops);
    expect(ops.count == 1 && strstr(ops.lines[0], "\"op\":\"create\"") != NULL
           && strstr(ops.lines[0], "\"kind\":\"note\"") != NULL
           && strstr(ops.lines[0], "\"board\":\"") != NULL, "create carries full payload");
    snap_ops_free(&ops);
    snap_free(&a);
    a = b;

    /* delete -> delete op */
    scene_remove(&s, note);
    snap_take(&s, &b);
    snap_diff(&a, &b, &ops);
    expect(ops.count == 1 && strstr(ops.lines[0], "\"op\":\"delete\"") != NULL,
           "removal diffs to delete");
    snap_ops_free(&ops);
    snap_free(&a);
    snap_free(&b);

    /* I4: empty world snap_take returns SOL_TRUE and produces zero-ops vs empty shadow */
    {
        Scene empty_s;
        Snap  ea, eb;
        SnapOps eops;
        sol_bool took;
        scene_init(&empty_s);
        ea.ents = NULL; ea.count = 0;
        took = snap_take(&empty_s, &ea);
        expect(took == SOL_TRUE, "empty-world snap_take returns SOL_TRUE");
        expect(ea.count == 0, "empty-world snap has zero entities");
        eb.ents = NULL; eb.count = 0;
        snap_take(&empty_s, &eb);
        snap_diff(&ea, &eb, &eops);
        expect(eops.count == 0, "empty->empty diff produces zero ops (no phantom deletes)");
        snap_ops_free(&eops);
        snap_free(&ea);
        snap_free(&eb);
        scene_free(&empty_s);
    }

    scene_free(&s);
    printf(g_fail ? "sync_snap_test: FAIL\n" : "sync_snap_test: all ok\n");
    return g_fail;
}
