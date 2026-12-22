#include "cache.h"
#include "sdaccess.h"
#include "plog.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CACHE_DIR "/kaihen/cache"
#define CACHE_MAX 512 * 1024
static char g_cache_io[CACHE_MAX + 64];
static int g_cache_ready = 0;

static uint64_t fnv1a(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void cache_path(const char *key, char *out, size_t cap) {
    snprintf(out, cap, CACHE_DIR "/%016llx.bin", (unsigned long long)fnv1a(key));
}

void cache_init(void) {
    if (g_cache_ready) return;
    // Best-effort directory creation via a probe write failure is fine; sd_write_text
    // needs the directory to exist, so expose mkdir through a helper path:
    // sd_write_text on a file in CACHE_DIR creates only the file; call an mkdir through
    // sd_read_text hack is not available, so use fsFsCreateDirectory via sdaccess.
    extern int sd_mkdir(const char *path);
    sd_mkdir(CACHE_DIR);
    g_cache_ready = 1;
    plog("cache: ready at %s", CACHE_DIR);
}

int cache_get(const char *key, char **out, size_t *out_len) {
    if (!out || !out_len) return 0;
    *out = NULL; *out_len = 0;
    if (!key || !*key) return 0;
    if (!g_cache_ready) cache_init();
    char path[128]; cache_path(key, path, sizeof(path));
    int n = sd_read_text(path, g_cache_io, sizeof(g_cache_io));
    if (n < 16) return 0;
    uint64_t expiry = 0, magic = 0;
    memcpy(&expiry, g_cache_io, 8);
    memcpy(&magic, g_cache_io + 8, 8);
    if (magic != 0x4b41484343414348ULL) return 0;
    if ((uint64_t)time(NULL) >= expiry) return 0;
    size_t plen = (size_t)n - 16;
    char *buf = (char *)malloc(plen + 1);
    if (!buf) return 0;
    memcpy(buf, g_cache_io + 16, plen);
    buf[plen] = '\0';
    *out = buf; *out_len = plen;
    return 1;
}

void cache_put(const char *key, const char *data, size_t len, int ttl_sec) {
    if (!key || !*key || !data || !len || len > CACHE_MAX) return;
    if (!g_cache_ready) cache_init();
    char path[128]; cache_path(key, path, sizeof(path));
    uint64_t expiry = (uint64_t)time(NULL) + (uint64_t)(ttl_sec > 0 ? ttl_sec : 600);
    uint64_t magic = 0x4b41484343414348ULL;
    memcpy(g_cache_io, &expiry, 8);
    memcpy(g_cache_io + 8, &magic, 8);
    memcpy(g_cache_io + 16, data, len);
    sd_write_text(path, g_cache_io, len + 16);
}
