#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

// ---------------------------------------------------------------- arena
#define ARENA_BLOCK_MIN (64 * 1024)

void arena_init(Arena *a) { a->head = NULL; }

void *arena_alloc(Arena *a, size_t n) {
    if (!a) return NULL;
    n = (n + 15u) & ~(size_t)15u;
    if (n == 0) n = 16;
    ArenaBlock *b = a->head;
    if (!b || b->used + n > b->size) {
        size_t bs = ARENA_BLOCK_MIN;
        if (n > bs) bs = n + 64;
        ArenaBlock *nb = (ArenaBlock *)malloc(sizeof(ArenaBlock) + bs);
        if (!nb) return NULL;
        nb->next = a->head;
        nb->size = bs;
        nb->used = n;
        a->head = nb;
        return (char *)(nb + 1);
    }
    void *p = (char *)(b + 1) + b->used;
    b->used += n;
    return p;
}

void *arena_zalloc(Arena *a, size_t n) {
    void *p = arena_alloc(a, n);
    if (p) memset(p, 0, n);
    return p;
}

char *arena_strdup(Arena *a, const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char *p = (char *)arena_alloc(a, n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

char *arena_strndup(Arena *a, const char *s, size_t n) {
    if (!s) s = "";
    char *p = (char *)arena_alloc(a, n + 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *arena_printf(Arena *a, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return arena_strdup(a, ""); }
    char *p = (char *)arena_alloc(a, (size_t)n + 1);
    if (p) vsnprintf(p, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return p;
}

void arena_free(Arena *a) {
    if (!a) return;
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *nx = b->next;
        free(b);
        b = nx;
    }
    a->head = NULL;
}

// ---------------------------------------------------------------- StrBuf
void sb_init(StrBuf *sb) { sb->buf = NULL; sb->len = 0; sb->cap = 0; }

void sb_free(StrBuf *sb) {
    if (!sb) return;
    free(sb->buf);
    sb->buf = NULL;
    sb->len = sb->cap = 0;
}

void sb_clear(StrBuf *sb) { sb->len = 0; if (sb->buf) sb->buf[0] = '\0'; }

int sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return 0;
    size_t need = sb->len + extra + 1;
    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < need) cap = cap + cap / 2 + 256;
    char *nb = (char *)realloc(sb->buf, cap);
    if (!nb) return -1;
    sb->buf = nb;
    sb->cap = cap;
    return 0;
}

int sb_reserve_exact(StrBuf *sb, size_t extra) {
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return 0;
    char *nb = (char *)realloc(sb->buf, need);
    if (!nb) return -1;
    sb->buf = nb;
    sb->cap = need;
    return 0;
}

void sb_append(StrBuf *sb, const char *data, size_t len) {
    if (!data || !len) return;
    if (sb_reserve(sb, len) != 0) return;
    memcpy(sb->buf + sb->len, data, len);
    sb->len += len;
    sb->buf[sb->len] = '\0';
}

void sb_puts(StrBuf *sb, const char *s) {
    if (s) sb_append(sb, s, strlen(s));
}

void sb_putc(StrBuf *sb, char c) { sb_append(sb, &c, 1); }

void sb_printf(StrBuf *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0) { va_end(ap2); return; }
    if (sb_reserve(sb, (size_t)n) != 0) { va_end(ap2); return; }
    vsnprintf(sb->buf + sb->len, (size_t)n + 1, fmt, ap2);
    sb->len += (size_t)n;
    va_end(ap2);
}

void sb_json_strn(StrBuf *sb, const char *s, size_t len) {
    sb_putc(sb, '"');
    if (!s) { sb_putc(sb, '"'); return; }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  sb_puts(sb, "\\\""); break;
            case '\\': sb_puts(sb, "\\\\"); break;
            case '\b': sb_puts(sb, "\\b"); break;
            case '\f': sb_puts(sb, "\\f"); break;
            case '\n': sb_puts(sb, "\\n"); break;
            case '\r': sb_puts(sb, "\\r"); break;
            case '\t': sb_puts(sb, "\\t"); break;
            default:
                if (c < 0x20) sb_printf(sb, "\\u%04x", c);
                else sb_putc(sb, (char)c);
        }
    }
    sb_putc(sb, '"');
}

void sb_json_str(StrBuf *sb, const char *s) {
    sb_json_strn(sb, s ? s : "", s ? strlen(s) : 0);
}

// ---------------------------------------------------------------- misc helpers
char *str_dup_len(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *str_dup(const char *s) { return str_dup_len(s ? s : "", s ? strlen(s) : 0); }

char *str_trim_dup(const char *s, size_t n) {
    if (!s) return str_dup("");
    size_t a = 0, b = n;
    while (a < b && (unsigned char)s[a] <= 0x20) a++;
    while (b > a && (unsigned char)s[b - 1] <= 0x20) b--;
    return str_dup_len(s + a, b - a);
}

int str_starts_with(const char *s, const char *prefix) {
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
}

int str_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

int str_ieq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == *b;
}

char *str_lower_dup(const char *s) {
    if (!s) s = "";
    char *p = str_dup(s);
    if (!p) return NULL;
    for (char *q = p; *q; q++) *q = (char)tolower((unsigned char)*q);
    return p;
}

int find_bytes(const char *hay, size_t hlen, const char *needle, size_t nlen) {
    if (!hay || !needle || nlen == 0 || hlen < nlen) return -1;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0)
            return (int)i;
    }
    return -1;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

char *url_encode(const char *s, int keep_slash) {
    if (!s) s = "";
    StrBuf sb; sb_init(&sb);
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
            (keep_slash && c == '/')) {
            sb_putc(&sb, (char)c);
        } else {
            sb_putc(&sb, '%');
            sb_putc(&sb, hex[c >> 4]);
            sb_putc(&sb, hex[c & 15]);
        }
    }
    if (!sb.buf) return str_dup("");
    return sb.buf;
}

char *url_decode_inplace(char *s) {
    if (!s) return s;
    char *r = s, *w = s;
    while (*r) {
        if (*r == '%' && hexval((unsigned char)r[1]) >= 0 && hexval((unsigned char)r[2]) >= 0) {
            *w++ = (char)((hexval((unsigned char)r[1]) << 4) | hexval((unsigned char)r[2]));
            r += 3;
        } else if (*r == '+') {
            *w++ = ' ';
            r++;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
    return s;
}

char *url_decode_dup(const char *s) {
    char *p = str_dup(s ? s : "");
    if (p) url_decode_inplace(p);
    return p;
}

// Append a Unicode code point as UTF-8.
static void sb_utf8(StrBuf *sb, unsigned cp) {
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

char *html_unescape_dup(const char *s, size_t len) {
    StrBuf sb; sb_init(&sb);
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '&') { sb_putc(&sb, s[i]); continue; }
        size_t semi = i + 1;
        while (semi < len && semi - i < 12 && s[semi] != ';' && s[semi] != '&') semi++;
        if (semi >= len || s[semi] != ';') { sb_putc(&sb, '&'); continue; }
        size_t elen = semi - i - 1;
        const char *ent = s + i + 1;
        if (elen == 3 && strncmp(ent, "amp", 3) == 0) { sb_putc(&sb, '&'); i = semi; }
        else if (elen == 2 && strncmp(ent, "lt", 2) == 0) { sb_putc(&sb, '<'); i = semi; }
        else if (elen == 2 && strncmp(ent, "gt", 2) == 0) { sb_putc(&sb, '>'); i = semi; }
        else if (elen == 4 && strncmp(ent, "quot", 4) == 0) { sb_putc(&sb, '"'); i = semi; }
        else if (elen == 4 && strncmp(ent, "apos", 4) == 0) { sb_putc(&sb, '\''); i = semi; }
        else if (elen == 4 && strncmp(ent, "nbsp", 4) == 0) { sb_putc(&sb, ' '); i = semi; }
        else if (elen >= 2 && ent[0] == '#') {
            unsigned cp = 0;
            if (ent[1] == 'x' || ent[1] == 'X') {
                for (size_t k = 2; k < elen; k++) {
                    int h = hexval((unsigned char)ent[k]);
                    if (h < 0) { cp = 0; break; }
                    cp = cp * 16 + (unsigned)h;
                }
            } else {
                for (size_t k = 1; k < elen; k++) {
                    if (!isdigit((unsigned char)ent[k])) { cp = 0; break; }
                    cp = cp * 10 + (unsigned)(ent[k] - '0');
                }
            }
            if (cp) { sb_utf8(&sb, cp); i = semi; }
            else { sb_putc(&sb, '&'); }
        } else {
            sb_putc(&sb, '&');
        }
    }
    if (!sb.buf) return str_dup("");
    return sb.buf;
}

char *clean_desc_dup(const char *s) {
    if (!s) return str_dup("");
    StrBuf raw; sb_init(&raw);
    int in_tag = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '<') { in_tag = 1; continue; }
        if (*p == '>') { in_tag = 0; if (raw.len && raw.buf[raw.len - 1] != ' ') sb_putc(&raw, ' '); continue; }
        if (!in_tag) sb_putc(&raw, *p);
    }
    char *un = html_unescape_dup(raw.buf ? raw.buf : "", raw.len);
    sb_free(&raw);
    if (!un) return NULL;
    // collapse whitespace and trim
    StrBuf out; sb_init(&out);
    int sp = 0;
    for (const char *p = un; *p; p++) {
        if ((unsigned char)*p <= 0x20) { sp = 1; continue; }
        if (sp && out.len) sb_putc(&out, ' ');
        sp = 0;
        sb_putc(&out, *p);
    }
    free(un);
    if (!out.buf) return str_dup("");
    return out.buf;
}

char *slugify_dup(const char *s) {
    StrBuf sb; sb_init(&sb);
    int prev_dash = 1;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (isalnum(*p)) {
            sb_putc(&sb, (char)tolower(*p));
            prev_dash = 0;
        } else if (!prev_dash) {
            sb_putc(&sb, '-');
            prev_dash = 1;
        }
    }
    while (sb.len && sb.buf[sb.len - 1] == '-') sb.buf[--sb.len] = '\0';
    if (!sb.len) { sb_free(&sb); return str_dup("title"); }
    return sb.buf;
}

char *norm_alnum_dup(const char *s) {
    StrBuf sb; sb_init(&sb);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) sb_putc(&sb, (char)*p);
        else if (*p >= 'A' && *p <= 'Z') sb_putc(&sb, (char)(*p - 'A' + 'a'));
        else if (*p >= 0x80) {
            // Skip non-ASCII title characters for matching.
        }
    }
    if (!sb.buf) return str_dup("");
    return sb.buf;
}

double dice_coeff(const char *a, const char *b) {
    char *na = norm_alnum_dup(a);
    char *nb = norm_alnum_dup(b);
    if (!na || !nb) { free(na); free(nb); return 0.0; }
    size_t la = strlen(na), lb = strlen(nb);
    if (strcmp(na, nb) == 0) { free(na); free(nb); return 1.0; }
    if (la < 2 || lb < 2) { free(na); free(nb); return 0.0; }
    // Count bigrams of na.
    int hits = 0;
    unsigned char used[4096];
    if (la - 1 > sizeof(used)) { free(na); free(nb); return 0.0; }
    memset(used, 0, la - 1);
    for (size_t i = 0; i + 1 < lb; i++) {
        for (size_t j = 0; j + 1 < la; j++) {
            if (!used[j] && na[j] == nb[i] && na[j + 1] == nb[i + 1]) {
                used[j] = 1;
                hits++;
                break;
            }
        }
    }
    free(na); free(nb);
    return (2.0 * hits) / (double)(la + lb - 2);
}

char *iso8601_utc_from_epoch(time_t t) {
    struct tm tm;
    gmtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return str_dup(buf);
}

char *b64url_encode(const unsigned char *data, size_t len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    StrBuf sb; sb_init(&sb);
    size_t i = 0;
    while (i + 2 < len) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8) | data[i + 2];
        sb_putc(&sb, tbl[(v >> 18) & 63]);
        sb_putc(&sb, tbl[(v >> 12) & 63]);
        sb_putc(&sb, tbl[(v >> 6) & 63]);
        sb_putc(&sb, tbl[v & 63]);
        i += 3;
    }
    if (i + 1 == len) {
        unsigned v = (unsigned)data[i] << 16;
        sb_putc(&sb, tbl[(v >> 18) & 63]);
        sb_putc(&sb, tbl[(v >> 12) & 63]);
    } else if (i + 2 == len) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8);
        sb_putc(&sb, tbl[(v >> 18) & 63]);
        sb_putc(&sb, tbl[(v >> 12) & 63]);
        sb_putc(&sb, tbl[(v >> 6) & 63]);
    }
    if (!sb.buf) return str_dup("");
    return sb.buf;
}

// Minimal SHA-256 for the fake JWT signature (not security-critical).
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
static uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256(const unsigned char *data, size_t len, unsigned char out[32]) {
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                     0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    size_t total = ((len + 9 + 63) / 64) * 64;
    unsigned char *buf = (unsigned char *)calloc(1, total);
    if (!buf) return;
    memcpy(buf, data, len);
    buf[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) buf[total - 1 - i] = (unsigned char)(bits >> (8 * i));
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[off + i*4] << 24) | ((uint32_t)buf[off + i*4 + 1] << 16) |
                   ((uint32_t)buf[off + i*4 + 2] << 8) | buf[off + i*4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i-15],7) ^ rotr32(w[i-15],18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr32(w[i-2],17) ^ rotr32(w[i-2],19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr32(e,6) ^ rotr32(e,11) ^ rotr32(e,25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
            uint32_t S0 = rotr32(a,2) ^ rotr32(a,13) ^ rotr32(a,22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(buf);
    for (int i = 0; i < 8; i++) {
        out[i*4] = (unsigned char)(h[i] >> 24);
        out[i*4+1] = (unsigned char)(h[i] >> 16);
        out[i*4+2] = (unsigned char)(h[i] >> 8);
        out[i*4+3] = (unsigned char)(h[i]);
    }
}

char *make_fake_jwt(const char *claims_json) {
    const char *hdr = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";
    char *h64 = b64url_encode((const unsigned char *)hdr, strlen(hdr));
    char *p64 = b64url_encode((const unsigned char *)claims_json, strlen(claims_json));
    if (!h64 || !p64) { free(h64); free(p64); return str_dup("x.y.z"); }
    StrBuf seg; sb_init(&seg);
    sb_puts(&seg, h64); sb_putc(&seg, '.'); sb_puts(&seg, p64);
    unsigned char mac[32];
    const char *key = "miruro-bridge-secret";
    // HMAC-SHA256
    unsigned char kpad[64];
    memset(kpad, 0, sizeof(kpad));
    memcpy(kpad, key, strlen(key));
    unsigned char ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = kpad[i] ^ 0x36; opad[i] = kpad[i] ^ 0x5c; }
    size_t slen = seg.len;
    unsigned char *inner = (unsigned char *)malloc(64 + slen);
    unsigned char ih[32], oh[32];
    if (inner) {
        memcpy(inner, ipad, 64); memcpy(inner + 64, seg.buf, slen);
        sha256(inner, 64 + slen, ih);
        free(inner);
        unsigned char outer[96];
        memcpy(outer, opad, 64); memcpy(outer + 64, ih, 32);
        sha256(outer, 96, oh);
        memcpy(mac, oh, 32);
    } else memset(mac, 0, sizeof(mac));
    char *s64 = b64url_encode(mac, 32);
    StrBuf out; sb_init(&out);
    sb_puts(&out, seg.buf); sb_putc(&out, '.'); sb_puts(&out, s64 ? s64 : "");
    free(h64); free(p64); free(s64); sb_free(&seg);
    if (!out.buf) return str_dup("x.y.z");
    return out.buf;
}

char *form_value_dup(const char *form, const char *key) {
    if (!form || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = form;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char *v = str_dup_len(p + klen + 1, seg_len - klen - 1);
            if (v) url_decode_inplace(v);
            return v;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}
