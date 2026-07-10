/* json_test.c — headless checks for the JSON parser: glTF-flavored navigation,
   numbers, escapes incl. \u, and an error case. Built by `build.sh jsontest`. */

#include "json.h"

#include <stdio.h>
#include <string.h>

static int g_fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", (msg)); g_fails++; } } while (0)

static int streq(const char *a, const char *b) { return a && b && strcmp(a, b) == 0; }

static int jw_check(const char *want, JsonW *w, const char *name) {
    if (strcmp(jw_cstr(w), want) != 0) {
        printf("FAIL %s\n  got  %s\n  want %s\n", name, jw_cstr(w), want);
        return 0;
    }
    printf("ok   %s\n", name);
    return 1;
}

static int test_writer(void) {
    JsonW w;
    int ok = 1;

    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "a"); jw_num_long(&w, 42);
    jw_key(&w, "b"); jw_str(&w, "hi \"there\"\n");
    jw_key(&w, "c"); jw_arr_open(&w);
    jw_num_double(&w, 1.5); jw_bool(&w, 1); jw_null(&w);
    jw_arr_close(&w);
    jw_obj_close(&w);
    ok &= jw_check("{\"a\":42,\"b\":\"hi \\\"there\\\"\\n\",\"c\":[1.5,true,null]}",
                   &w, "writer basic");
    jw_free(&w);

    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "raw"); jw_raw(&w, "{\"x\":1}");
    jw_key(&w, "after"); jw_num_long(&w, 2);
    jw_obj_close(&w);
    ok &= jw_check("{\"raw\":{\"x\":1},\"after\":2}", &w, "writer raw splice");
    jw_free(&w);

    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "a"); jw_arr_open(&w); jw_num_long(&w, 1); jw_arr_close(&w);
    jw_key(&w, "b"); jw_null(&w);
    jw_obj_close(&w);
    ok &= jw_check("{\"a\":[1],\"b\":null}", &w, "writer nested-mid");
    jw_free(&w);

    jw_init(&w);
    jw_str(&w, "ctl:\x01 tab:\t back:\\");
    ok &= jw_check("\"ctl:\\u0001 tab:\\t back:\\\\\"", &w, "writer escapes");
    jw_free(&w);

    /* what the writer emits, the parser must accept (roundtrip) */
    jw_init(&w);
    jw_obj_open(&w);
    jw_key(&w, "n"); jw_num_double(&w, -0.25);
    jw_key(&w, "s"); jw_str(&w, "solarium");
    jw_obj_close(&w);
    {
        JsonValue *v = json_parse(jw_cstr(&w));
        if (!v || json_number(json_member(v, "n"), 0) != -0.25
               || strcmp(json_string(json_member(v, "s")), "solarium") != 0) {
            printf("FAIL writer->parser roundtrip\n");
            ok = 0;
        } else printf("ok   writer->parser roundtrip\n");
        json_free(v);
    }
    jw_free(&w);

    /* json_write_value: parse a nested doc, emit via write_value, re-parse */
    {
        const char *nested = "{\"a\":1,\"b\":[true,null,\"hi\"],\"c\":{\"d\":-2.5}}";
        JsonValue *src = json_parse(nested);
        JsonValue *dst;
        jw_init(&w);
        json_write_value(&w, src);
        dst = json_parse(jw_cstr(&w));
        if (!dst
            || json_number(json_member(dst, "a"), 0) != 1.0
            || json_count(json_member(dst, "b")) != 3
            || !json_bool(json_index(json_member(dst, "b"), 0), SOL_FALSE)
            || json_index(json_member(dst, "b"), 1)->type != JSON_NULL
            || strcmp(json_string(json_index(json_member(dst, "b"), 2)), "hi") != 0
            || json_number(json_member(json_member(dst, "c"), "d"), 0) != -2.5) {
            printf("FAIL json_write_value roundtrip\n");
            ok = 0;
        } else printf("ok   json_write_value roundtrip\n");
        json_free(src);
        json_free(dst);
        jw_free(&w);
    }

    return ok;
}

int main(void) {
    static const char *src =
        "{\n"
        "  \"asset\": {\"version\": \"2.0\"},\n"
        "  \"meshes\": [ {\"primitives\": [ {\"attributes\": {\"POSITION\": 2}, \"indices\": 3} ]} ],\n"
        "  \"scale\": -1.5e3,\n"
        "  \"flag\": true,\n"
        "  \"empty\": [],\n"
        "  \"name\": \"a\\nb\\u0041\"\n"          /* newline, then 'A' from \\u0041 */
        "}";
    JsonValue *root, *meshes, *prim, *attrs;

    root = json_parse(src);
    if (!root) {
        printf("FAIL parse: line %d: %s\n", json_last_error_line(), json_last_error());
        return 1;
    }

    CHECK(streq(json_string(json_member(json_member(root, "asset"), "version")), "2.0"),
          "asset.version == \"2.0\"");

    meshes = json_member(root, "meshes");
    CHECK(json_count(meshes) == 1, "meshes has 1 entry");

    prim  = json_index(json_member(json_index(meshes, 0), "primitives"), 0);
    attrs = json_member(prim, "attributes");
    CHECK(json_number(json_member(attrs, "POSITION"), -1.0) == 2.0, "attributes.POSITION == 2");
    CHECK(json_number(json_member(prim, "indices"), -1.0) == 3.0, "indices == 3");

    CHECK(json_number(json_member(root, "scale"), 0.0) == -1500.0, "scale == -1.5e3");
    CHECK(json_bool(json_member(root, "flag"), SOL_FALSE) == SOL_TRUE, "flag == true");
    CHECK(json_count(json_member(root, "empty")) == 0, "empty array length 0");
    CHECK(streq(json_string(json_member(root, "name")), "a\nbA"), "escapes + \\u0041 -> \"a\\nbA\"");

    /* absent keys / type mismatches return NULL/default, not crash */
    CHECK(json_member(root, "nope") == NULL, "absent key -> NULL");
    CHECK(json_number(json_member(root, "name"), 7.0) == 7.0, "string-as-number -> default");

    json_free(root);

    {   /* malformed input must be rejected */
        JsonValue *bad = json_parse("{\"a\": }");
        CHECK(bad == NULL, "malformed object rejected");
        if (bad) json_free(bad);
        printf("error path: line %d: %s\n", json_last_error_line(), json_last_error());
    }

    if (!test_writer()) return 1;

    if (g_fails) { printf("json_test: %d FAILURE(S)\n", g_fails); return 1; }
    printf("json_test: OK\n");
    return 0;
}
