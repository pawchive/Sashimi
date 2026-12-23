// libcurl-backed HTTP client for the plugin's outbound requests (nn::ssl).
#ifndef ONDEVICE_HTTPC_H
#define ONDEVICE_HTTPC_H

#include <stddef.h>

typedef struct {
    int ok;                 // curl_code == 0
    long status;            // HTTP status
    int curl_code;
    char *data;             // malloc'd, NUL-terminated (may contain NULs)
    size_t len;
    char content_type[128];
    char final_url[512];
    char error[160];
    double total_ms;
} HttpResponse;

void http_global_init(void);
// Close the persistent easy handle and all pooled upstream connections.
void httpc_shutdown(void);

// headers: array of "Name: value" strings. body may be NULL.
int http_request(const char *method, const char *url,
                 const char *const *headers, int nheaders,
                 const char *body, size_t body_len,
                 long timeout_sec, HttpResponse *out);
void http_response_free(HttpResponse *r);

// Fetch up to HTTP_MULTI_MAX urls concurrently (curl multi; no threads, one
// bsd session). outs[i] corresponds to urls[i]; free each with
// http_response_free. Returns the number of successful (curl-ok) transfers.
// bodies[i] == NULL -> GET; otherwise POST with that JSON body.
#define HTTP_MULTI_MAX 12
int http_multi(const char *const *urls, const char *const *bodies, int n,
               const char *const *headers, int nheaders,
               long timeout_sec, HttpResponse *outs);
int http_get_multi(const char *const *urls, int n,
                   const char *const *headers, int nheaders,
                   long timeout_sec, HttpResponse *outs);

// Convenience wrappers. Return 0 on curl success (out->status has HTTP code).
int http_get(const char *url, const char *referer, const char *user_agent,
             long timeout_sec, HttpResponse *out);
int http_post_json(const char *url, const char *referer, const char *user_agent,
                   const char *json_body, long timeout_sec, HttpResponse *out);

extern const char *HTTPC_CHROME_UA;

#endif
