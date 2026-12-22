// Tiny persistent SD cache (TTL) for upstream JSON/HTML responses.
#ifndef ONDEVICE_CACHE_H
#define ONDEVICE_CACHE_H

#include <stddef.h>

void cache_init(void);
// Returns 1 on hit (malloc'd *out, *out_len), 0 on miss.
int cache_get(const char *key, char **out, size_t *out_len);
void cache_put(const char *key, const char *data, size_t len, int ttl_sec);

#endif
