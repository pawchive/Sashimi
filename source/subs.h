// Provider WebVTT -> ASS/SSA conversion for the Switch client's libass softsub renderer.
#ifndef ONDEVICE_SUBS_H
#define ONDEVICE_SUBS_H

#include <stddef.h>

// Returns malloc'd NUL-terminated ASS script (caller frees), or NULL on OOM.
char *vtt_to_ass(const char *vtt, size_t len);

// Returns true if the buffer looks like an ASS/SSA script already.
int looks_like_ass(const char *data, size_t len);

#endif
