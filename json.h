/* json.h — a small recursive-descent JSON parser producing a typed DOM. Built
   for the glTF (.glb) loader (item 6), but general. Strict C89, no deps. Sibling
   in spirit to stml.c. */
#ifndef JSON_H
#define JSON_H

#include <stddef.h>   /* size_t */
#include "sol_base.h"

typedef enum {
    JSON_NULL, JSON_BOOL, JSON_NUMBER, JSON_STRING, JSON_ARRAY, JSON_OBJECT
} JsonType;

typedef struct JsonValue  JsonValue;
typedef struct { char *key; JsonValue *value; } JsonMember;

struct JsonValue {
    JsonType type;
    union {
        sol_bool boolean;                                     /* JSON_BOOL   */
        double   number;                                      /* JSON_NUMBER (all numbers are doubles) */
        char    *string;                                      /* JSON_STRING */
        struct { JsonValue **items;   sol_u32 count; } array;   /* JSON_ARRAY  */
        struct { JsonMember *members; sol_u32 count; } object;  /* JSON_OBJECT */
    } u;
};

JsonValue *json_parse(const char *src);     /* NULL on error (see json_last_error) */
void       json_free(JsonValue *v);

/* navigation (NULL/default on type mismatch or absence) */
JsonValue  *json_member(const JsonValue *obj, const char *key);
JsonValue  *json_index (const JsonValue *arr, sol_u32 i);
sol_u32     json_count (const JsonValue *v);                 /* array/object length, else 0 */
const char *json_string(const JsonValue *v);
double      json_number(const JsonValue *v, double dflt);
sol_bool    json_bool  (const JsonValue *v, sol_bool dflt);

const char *json_last_error(void);
int         json_last_error_line(void);     /* 1-based */

/* ---- writer (JsonW) */

#define JW_DEPTH_MAX 32
typedef struct {
    char  *buf;              /* NUL-terminated, malloc'd */
    size_t len, cap;
    int    depth;
    int    count[JW_DEPTH_MAX];   /* values emitted at each open container */
} JsonW;

void        jw_init(JsonW *w);            /* aborts on OOM (house server posture) */
void        jw_free(JsonW *w);
void        jw_obj_open(JsonW *w);        /* { */
void        jw_obj_close(JsonW *w);       /* } */
void        jw_arr_open(JsonW *w);        /* [ */
void        jw_arr_close(JsonW *w);       /* ] */
void        jw_key(JsonW *w, const char *key);      /* "key": (escaped) */
void        jw_str(JsonW *w, const char *s);        /* "..." escaped */
void        jw_num_long(JsonW *w, long v);
void        jw_num_double(JsonW *w, double v);      /* %.10g */
void        jw_bool(JsonW *w, int b);               /* true/false */
void        jw_null(JsonW *w);
void        jw_raw(JsonW *w, const char *json);     /* verbatim splice (pre-validated JSON) */
const char *jw_cstr(const JsonW *w);                /* w->buf */

/* DOM -> JsonW: recursively serialize a parsed JsonValue back into a writer.
   NULL v emits "null". Used to canonicalize payload subtrees. */
void json_write_value(JsonW *w, const JsonValue *v);

#endif /* JSON_H */
