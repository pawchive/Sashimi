#include "json.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

typedef struct {
    Arena *a;
    const char *s;
    size_t n;
    size_t i;
    int depth;
} JP;

static void jp_ws(JP *p) {
    while (p->i < p->n) {
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') p->i++;
        else break;
    }
}

static JVal *jval_new(JP *p, JType t) {
    JVal *v = (JVal *)arena_zalloc(p->a, sizeof(JVal));
    if (v) v->type = t;
    return v;
}

static void sb_utf8_cp(StrBuf *sb, unsigned cp) {
    if (cp < 0x80) sb_putc(sb, (char)cp);
    else if (cp < 0x800) {
        sb_putc(sb, (char)(0xC0 | (cp >> 6)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(sb, (char)(0xE0 | (cp >> 12)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(sb, (char)(0xF0 | (cp >> 18)));
        sb_putc(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

static int hex4(const char *s, size_t n, size_t at, unsigned *out) {
    if (at + 4 > n) return 0;
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
        int c = s[at + k];
        int h;
        if (c >= '0' && c <= '9') h = c - '0';
        else if (c >= 'a' && c <= 'f') h = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') h = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (unsigned)h;
    }
    *out = v;
    return 1;
}

static char *jp_string(JP *p, size_t *out_len) {
    if (p->i >= p->n || p->s[p->i] != '"') return NULL;
    p->i++;
    StrBuf sb; sb_init(&sb);
    while (p->i < p->n) {
        unsigned char c = (unsigned char)p->s[p->i++];
        if (c == '"') {
            *out_len = sb.len;
            if (!sb.buf) return arena_strdup(p->a, "");
            // Copy into arena and release heap buffer.
            char *r = arena_strndup(p->a, sb.buf, sb.len);
            sb_free(&sb);
            return r;
        }
        if (c == '\\') {
            if (p->i >= p->n) break;
            char e = p->s[p->i++];
            switch (e) {
                case '"': sb_putc(&sb, '"'); break;
                case '\\': sb_putc(&sb, '\\'); break;
                case '/': sb_putc(&sb, '/'); break;
                case 'b': sb_putc(&sb, '\b'); break;
                case 'f': sb_putc(&sb, '\f'); break;
                case 'n': sb_putc(&sb, '\n'); break;
                case 'r': sb_putc(&sb, '\r'); break;
                case 't': sb_putc(&sb, '\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (hex4(p->s, p->n, p->i, &cp)) {
                        p->i += 4;
                        if (cp >= 0xD800 && cp <= 0xDBFF && p->i + 6 <= p->n &&
                            p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
                            unsigned lo = 0;
                            if (hex4(p->s, p->n, p->i + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                                p->i += 6;
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            }
                        }
                        sb_utf8_cp(&sb, cp);
                    }
                    break;
                }
                default: sb_putc(&sb, e); break;
            }
        } else {
            sb_putc(&sb, (char)c);
        }
    }
    sb_free(&sb);
    return NULL;
}

static JVal *jp_value(JP *p);

static JVal *jp_array(JP *p) {
    JVal *v = jval_new(p, J_ARR);
    if (!v) return NULL;
    p->i++; // '['
    jp_ws(p);
    if (p->i < p->n && p->s[p->i] == ']') { p->i++; return v; }
    size_t cap = 8, len = 0;
    JVal **items = (JVal **)malloc(cap * sizeof(JVal *));
    if (!items) return v;
    while (p->i < p->n) {
        JVal *it = jp_value(p);
        if (!it) break;
        if (len == cap) {
            cap *= 2;
            JVal **ni = (JVal **)realloc(items, cap * sizeof(JVal *));
            if (!ni) break;
            items = ni;
        }
        items[len++] = it;
        jp_ws(p);
        if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
        if (p->i < p->n && p->s[p->i] == ']') { p->i++; break; }
        break;
    }
    if (len) {
        v->items = (JVal **)arena_alloc(p->a, len * sizeof(JVal *));
        if (v->items) memcpy(v->items, items, len * sizeof(JVal *));
        v->count = (int)len;
    }
    free(items);
    return v;
}

static JVal *jp_object(JP *p) {
    JVal *v = jval_new(p, J_OBJ);
    if (!v) return NULL;
    p->i++; // '{'
    jp_ws(p);
    if (p->i < p->n && p->s[p->i] == '}') { p->i++; return v; }
    size_t cap = 8, len = 0;
    char **keys = (char **)malloc(cap * sizeof(char *));
    JVal **vals = (JVal **)malloc(cap * sizeof(JVal *));
    if (!keys || !vals) { free(keys); free(vals); return v; }
    while (p->i < p->n) {
        jp_ws(p);
        size_t klen = 0;
        char *key = jp_string(p, &klen);
        if (!key) break;
        jp_ws(p);
        if (p->i >= p->n || p->s[p->i] != ':') break;
        p->i++;
        JVal *val = jp_value(p);
        if (!val) break;
        if (len == cap) {
            cap *= 2;
            char **nk = (char **)realloc(keys, cap * sizeof(char *));
            JVal **nv = (JVal **)realloc(vals, cap * sizeof(JVal *));
            if (!nk || !nv) { free(nk ? nk : keys); free(nv ? nv : vals); keys = NULL; vals = NULL; break; }
            keys = nk; vals = nv;
        }
        keys[len] = key;
        vals[len] = val;
        len++;
        jp_ws(p);
        if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
        if (p->i < p->n && p->s[p->i] == '}') { p->i++; break; }
        break;
    }
    if (keys && vals && len) {
        v->keys = (char **)arena_alloc(p->a, len * sizeof(char *));
        v->items = (JVal **)arena_alloc(p->a, len * sizeof(JVal *));
        if (v->keys && v->items) {
            memcpy(v->keys, keys, len * sizeof(char *));
            memcpy(v->items, vals, len * sizeof(JVal *));
            v->count = (int)len;
        }
    }
    free(keys); free(vals);
    return v;
}

static JVal *jp_value(JP *p) {
    if (p->depth++ > 64) { p->depth--; return NULL; }
    jp_ws(p);
    JVal *v = NULL;
    if (p->i >= p->n) { p->depth--; return NULL; }
    char c = p->s[p->i];
    if (c == '{') v = jp_object(p);
    else if (c == '[') v = jp_array(p);
    else if (c == '"') {
        size_t slen = 0;
        char *s = jp_string(p, &slen);
        if (s) {
            v = jval_new(p, J_STR);
            if (v) { v->str = s; v->slen = slen; }
        }
    } else if (c == 't' && p->i + 4 <= p->n && memcmp(p->s + p->i, "true", 4) == 0) {
        p->i += 4; v = jval_new(p, J_BOOL); if (v) v->boolean = 1;
    } else if (c == 'f' && p->i + 5 <= p->n && memcmp(p->s + p->i, "false", 5) == 0) {
        p->i += 5; v = jval_new(p, J_BOOL); if (v) v->boolean = 0;
    } else if (c == 'n' && p->i + 4 <= p->n && memcmp(p->s + p->i, "null", 4) == 0) {
        p->i += 4; v = jval_new(p, J_NULL);
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = p->i;
        if (p->s[p->i] == '-') p->i++;
        while (p->i < p->n && (isdigit((unsigned char)p->s[p->i]) || p->s[p->i] == '.' ||
                               p->s[p->i] == 'e' || p->s[p->i] == 'E' ||
                               p->s[p->i] == '+' || p->s[p->i] == '-')) p->i++;
        size_t len = p->i - start;
        char tmp[64];
        if (len < sizeof(tmp)) {
            memcpy(tmp, p->s + start, len);
            tmp[len] = '\0';
            v = jval_new(p, J_NUM);
            if (v) v->num = strtod(tmp, NULL);
        } else {
            v = jval_new(p, J_NULL);
        }
    }
    p->depth--;
    return v;
}

JVal *json_parse(Arena *a, const char *text, size_t len) {
    if (!text) return NULL;
    JP p = { a, text, len, 0, 0 };
    JVal *v = jp_value(&p);
    return v;
}

const JVal *jobj_get(const JVal *o, const char *key) {
    if (!o || o->type != J_OBJ || !key) return NULL;
    for (int i = 0; i < o->count; i++) {
        if (o->keys[i] && strcmp(o->keys[i], key) == 0) return o->items[i];
    }
    return NULL;
}

const JVal *jidx(const JVal *v, size_t i) {
    if (!v || v->type != J_ARR || (int)i >= v->count) return NULL;
    return v->items[i];
}

int jlen(const JVal *v) {
    if (!v) return 0;
    if (v->type == J_ARR || v->type == J_OBJ) return v->count;
    if (v->type == J_STR) return (int)v->slen;
    return 0;
}

const char *jstr(const JVal *v, const char *def) {
    if (!v || v->type != J_STR || !v->str) return def;
    return v->str;
}

long long jint(const JVal *v, long long def) {
    if (!v) return def;
    if (v->type == J_NUM) return (long long)v->num;
    if (v->type == J_STR && v->str && *v->str) return strtoll(v->str, NULL, 10);
    return def;
}

double jnum(const JVal *v, double def) {
    if (!v) return def;
    if (v->type == J_NUM) return v->num;
    if (v->type == J_STR && v->str) return strtod(v->str, NULL);
    return def;
}

int jbool(const JVal *v, int def) {
    if (!v) return def;
    if (v->type == J_BOOL) return v->boolean;
    if (v->type == J_NUM) return v->num != 0;
    return def;
}

const JVal *jobj_path(const JVal *root, const char *path) {
    const JVal *cur = root;
    const char *p = path;
    while (cur && *p) {
        if (*p == '.') { p++; continue; }
        if (*p == '[') {
            p++;
            int idx = 0;
            while (*p >= '0' && *p <= '9') { idx = idx * 10 + (*p - '0'); p++; }
            if (*p == ']') p++;
            cur = jidx(cur, (size_t)idx);
        } else {
            const char *dot = p;
            while (*dot && *dot != '.' && *dot != '[') dot++;
            char key[128];
            size_t kl = (size_t)(dot - p);
            if (kl >= sizeof(key)) return NULL;
            memcpy(key, p, kl);
            key[kl] = '\0';
            cur = jobj_get(cur, key);
            p = dot;
        }
    }
    return cur;
}

const char *jstr_path(const JVal *root, const char *path) {
    return jstr(jobj_path(root, path), NULL);
}
