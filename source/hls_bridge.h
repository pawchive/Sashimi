// On-device HLS proxy/remuxer + ASS subtitle serving for one playback session.
#ifndef ONDEVICE_HLS_BRIDGE_H
#define ONDEVICE_HLS_BRIDGE_H

#include "util.h"

typedef struct HlsSession HlsSession;

void hls_bridge_init(const char *public_base_url);

// Get/create the playback session for an episode id (resolves KAA -> krussdomi).
HlsSession *hls_get_session(const char *eid);
void hls_bridge_free_all(void);
int hls_session_has_sub(HlsSession *s);

// Route a path under /hls/{eid}/. `rest` examples: "master.m3u8", "v/v0.m3u8",
// "a/a0.m3u8", "v0/init.mp4", "v0/seg-12.m4s", "sub.ass".
// Appends body to `out`, writes content type and status. Returns 0 if handled.
int hls_handle(HlsSession *s, const char *rest, StrBuf *out,
               char *ctype, size_t ctype_cap, int *status);

#endif
