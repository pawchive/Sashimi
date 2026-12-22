#include "httpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>

const char *HTTPC_CHROME_UA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    size_t max;
    int overflow;
} WriteBuf;

static CURL *g_curl = NULL;

void httpc_shutdown(void) {
    if (g_curl) {
        curl_easy_cleanup(g_curl);
        g_curl = NULL;
    }
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    WriteBuf *b = (WriteBuf *)userdata;
    size_t n = size * nmemb;
    if (b->len + n > b->max) {
        b->overflow = 1;
        return 0; // abort transfer (too large)
    }
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 8192;
        while (cap < b->len + n + 1) cap = cap + cap / 2 + 4096;
        char *nb = (char *)realloc(b->data, cap);
        if (!nb) { b->overflow = 2; return 0; }
        b->data = nb;
        b->cap = cap;
    }
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

static void http_global_init_once(void) {
    static int done = 0;
    if (!done) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        done = 1;
    }
}

void http_global_init(void) { http_global_init_once(); }

int http_request(const char *method, const char *url,
                 const char *const *headers, int nheaders,
                 const char *body, size_t body_len,
                 long timeout_sec, HttpResponse *out) {
    http_global_init_once();
    memset(out, 0, sizeof(*out));
    if (!url || !*url) return -1;

    // Reuse one easy handle sequentially so the connection cache / TLS sessions /
    // DNS cache persist between requests (the server is single-threaded).
    if (!g_curl) g_curl = curl_easy_init();
    CURL *curl = g_curl;
    if (!curl) {
        out->curl_code = CURLE_FAILED_INIT;
        snprintf(out->error, sizeof(out->error), "curl_easy_init failed");
        return -1;
    }
    curl_easy_reset(curl);

    WriteBuf wb;
    memset(&wb, 0, sizeof(wb));
    wb.max = 32u * 1024u * 1024u;

    struct curl_slist *hdrs = NULL;
    for (int i = 0; i < nheaders; i++) {
        if (headers && headers[i] && *headers[i]) {
            // Skip a custom User-Agent here; CURLOPT_USERAGENT is used instead.
            hdrs = curl_slist_append(hdrs, headers[i]);
        }
    }

    if (!method) method = (body ? "POST" : "GET");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec > 0 ? timeout_sec : 25L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wb);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, HTTPC_CHROME_UA);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 8L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)(body ? body_len : 0));
    } else if (strcmp(method, "HEAD") == 0) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (strcmp(method, "DELETE") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
        if (body && body_len) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body_len);
        }
    } else if (strcmp(method, "PUT") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
        if (body && body_len) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body_len);
        }
    } else if (strcmp(method, "PATCH") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
        if (body && body_len) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body_len);
        }
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    CURLcode rc = curl_easy_perform(curl);
    out->curl_code = (int)rc;
    out->ok = (rc == CURLE_OK);
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out->status);
        curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &out->total_ms);
        out->total_ms *= 1000.0;
        char *ct = NULL;
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
        if (ct) snprintf(out->content_type, sizeof(out->content_type), "%s", ct);
        char *eu = NULL;
        curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eu);
        if (eu) snprintf(out->final_url, sizeof(out->final_url), "%s", eu);
    } else {
        snprintf(out->error, sizeof(out->error), "%s%s", curl_easy_strerror(rc),
                 wb.overflow == 2 ? " (out of memory)" : (wb.overflow ? " (response too large)" : ""));
    }
    if (hdrs) curl_slist_free_all(hdrs);
    // Keep the handle (and its live connection cache) for the next request.

    // Always NUL-terminate an allocated buffer (even on error, if any bytes came).
    if (wb.data) {
        out->data = wb.data;
        out->len = wb.len;
        out->data[out->len] = '\0';
    } else {
        out->data = (char *)calloc(1, 1);
        out->len = 0;
    }
    return out->ok ? 0 : -1;
}

void http_response_free(HttpResponse *r) {
    if (!r) return;
    free(r->data);
    r->data = NULL;
    r->len = 0;
}

int http_get(const char *url, const char *referer, const char *user_agent,
             long timeout_sec, HttpResponse *out) {
    const char *hdrs[8];
    int n = 0;
    char refh[512], uah[256];
    if (referer && *referer) {
        snprintf(refh, sizeof(refh), "Referer: %s", referer);
        hdrs[n++] = refh;
    }
    if (user_agent && *user_agent) {
        snprintf(uah, sizeof(uah), "User-Agent: %s", user_agent);
        hdrs[n++] = uah;
    }
    return http_request("GET", url, hdrs, n, NULL, 0, timeout_sec, out);
}

int http_post_json(const char *url, const char *referer, const char *user_agent,
                   const char *json_body, long timeout_sec, HttpResponse *out) {
    const char *hdrs[10];
    int n = 0;
    char refh[512], uah[256];
    hdrs[n++] = "Content-Type: application/json";
    hdrs[n++] = "Accept: application/json";
    if (referer && *referer) {
        snprintf(refh, sizeof(refh), "Referer: %s", referer);
        hdrs[n++] = refh;
    }
    if (user_agent && *user_agent) {
        snprintf(uah, sizeof(uah), "User-Agent: %s", user_agent);
        hdrs[n++] = uah;
    }
    return http_request("POST", url, hdrs, n, json_body ? json_body : "",
                        json_body ? strlen(json_body) : 0, timeout_sec, out);
}
