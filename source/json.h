// Tiny JSON DOM parser (arena-allocated) for upstream/provider responses.
#ifndef ONDEVICE_JSON_H
#define ONDEVICE_JSON_H

#include "util.h"

typedef enum {
    J_NULL = 0, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ
} JType;

typedef struct JVal {
    JType type;
    int boolean;
    double num;
    char *str;
    size_t slen;
    int count;
    struct JVal **items;   // array items or object values
    char **keys;           // object keys (same index as items), NULL for arrays
} JVal;

JVal *json_parse(Arena *a, const char *text, size_t len);

const JVal *jobj_get(const JVal *o, const char *key);
const JVal *jidx(const JVal *v, size_t i);
int jlen(const JVal *v);
const char *jstr(const JVal *v, const char *def);
long long jint(const JVal *v, long long def);
double jnum(const JVal *v, double def);
int jbool(const JVal *v, int def);
const JVal *jobj_path(const JVal *root, const char *path); // "a.b.c" or "a[0].b"
const char *jstr_path(const JVal *root, const char *path);

#endif
