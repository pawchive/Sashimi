// Small allocation, string and encoding helpers shared by the on-device bridge.
#ifndef ONDEVICE_UTIL_H
#define ONDEVICE_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <time.h>

// ---------------------------------------------------------------- arena
typedef struct ArenaBlock {
    struct ArenaBlock *next;
    size_t size;
    size_t used;
} ArenaBlock;

typedef struct {
    ArenaBlock *head;
} Arena;

void arena_init(Arena *a);
void *arena_alloc(Arena *a, size_t n);
void *arena_zalloc(Arena *a, size_t n);
char *arena_strdup(Arena *a, const char *s);
char *arena_strndup(Arena *a, const char *s, size_t n);
char *arena_printf(Arena *a, const char *fmt, ...);
void arena_free(Arena *a);

// ---------------------------------------------------------------- string buffer (heap)
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} StrBuf;

void sb_init(StrBuf *sb);
void sb_free(StrBuf *sb);
void sb_clear(StrBuf *sb);
int sb_reserve(StrBuf *sb, size_t extra);
int sb_reserve_exact(StrBuf *sb, size_t extra);
void sb_append(StrBuf *sb, const char *data, size_t len);
void sb_puts(StrBuf *sb, const char *s);
void sb_putc(StrBuf *sb, char c);
void sb_printf(StrBuf *sb, const char *fmt, ...);
void sb_json_str(StrBuf *sb, const char *s);
void sb_json_strn(StrBuf *sb, const char *s, size_t len);

// ---------------------------------------------------------------- misc helpers
char *str_dup_len(const char *s, size_t n);       // malloc
char *str_dup(const char *s);                     // malloc
char *str_trim_dup(const char *s, size_t n);      // malloc, trims whitespace/control
int str_starts_with(const char *s, const char *prefix);
int str_ends_with(const char *s, const char *suffix);
int str_ieq(const char *a, const char *b);
char *str_lower_dup(const char *s);               // malloc
int find_bytes(const char *hay, size_t hlen, const char *needle, size_t nlen);

// URL encoding (unreserved chars kept; '/' kept when keep_slash). malloc result.
char *url_encode(const char *s, int keep_slash);
char *url_decode_dup(const char *s);              // malloc
// Percent-decode in place (for query value); returns s.
char *url_decode_inplace(char *s);

char *html_unescape_dup(const char *s, size_t len); // malloc
char *clean_desc_dup(const char *s);                 // strip HTML tags + unescape + trim, malloc
char *slugify_dup(const char *s);                    // malloc

// Dice coefficient over [a-z0-9] bigrams (used to match AniList titles to KAA).
char *norm_alnum_dup(const char *s);                 // malloc
double dice_coeff(const char *a, const char *b);

char *iso8601_utc_from_epoch(time_t t);              // malloc
char *b64url_encode(const unsigned char *data, size_t len); // malloc

// Build the fake JWT the Switch client expects (header.payload.sig, HS256).
char *make_fake_jwt(const char *claims_json);        // malloc

// Simple key=value form parser: returns malloc'd value or NULL.
char *form_value_dup(const char *form, const char *key);

#endif
