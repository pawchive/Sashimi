// HTTP route handlers for the on-device Crunchyroll -> KAA/Krussdomi bridge.
#ifndef ONDEVICE_BRIDGE_H
#define ONDEVICE_BRIDGE_H

#include "util.h"

void bridge_init(void);

// Handle one normalized request (path has prefixes /content/v2 etc. stripped).
int bridge_handle(const char *method, const char *path, const char *query,
                  const char *body, size_t body_len,
                  StrBuf *out, char *ctype, size_t ctype_cap, int *status);

// Exposed for main's debug handlers.
const char *bridge_last_error(void);

#endif
