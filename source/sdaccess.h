#ifndef ONDEVICE_SDACCESS_H
#define ONDEVICE_SDACCESS_H
#include <stddef.h>
int sd_read_text(const char *path, char *out, size_t cap);
int sd_write_text(const char *path, const char *data, size_t len);
#endif
