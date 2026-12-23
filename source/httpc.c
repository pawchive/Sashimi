#include "httpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

// Concurrent requests via the curl multi interface: still one thread and one
// bsd session, just several sockets in flight. Used for KAA episode pages and
// fsearch resolves, which otherwise cost one serial round-trip each.
// bodies[i] == NULL -> GET; otherwise POST with that body.
int http_multi(const char *const *urls, const char *const *bodies, int n,
               const char *const *headers, int nheaders,
               long timeout_sec, HttpResponse *outs) {
    http_global_init_once();
    if (!urls || !outs || n <= 0) return 0;
    if (n > HTTP_MULTI_MAX) n = HTTP_MULTI_MAX;
    for (int i = 0; i < n; i++) memset(&outs[i], 0, sizeof(outs[i]));

    CURLM *m = curl_multi_init();
    if (!m) return 0;
    // Keep the socket/TLS footprint modest on the console.
    curl_multi_setopt(m, CURLMOPT_MAX_TOTAL_CONNECTIONS, 8L);

    CURL *eh[HTTP_MULTI_MAX];
    WriteBuf wb[HTTP_MULTI_MAX];
    struct curl_slist *hdrs = NULL;
    for (int i = 0; i < nheaders; i++) {
        if (headers && headers[i] && *headers[i])
            hdrs = curl_slist_append(hdrs, headers[i]);
    }
    int added = 0;
    for (int i = 0; i < n; i++) {
        eh[i] = NULL;
        memset(&wb[i], 0, sizeof(wb[i]));
        wb[i].max = 8u * 1024u * 1024u;
        if (!urls[i] || !*urls[i]) continue;
        CURL *e = curl_easy_init();
        if (!e) continue;
        eh[i] = e;
        curl_easy_setopt(e, CURLOPT_URL, urls[i]);
        curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(e, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT, 8L);
        curl_easy_setopt(e, CURLOPT_TIMEOUT, timeout_sec > 0 ? timeout_sec : 25L);
        curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, &wb[i]);
        curl_easy_setopt(e, CURLOPT_USERAGENT, HTTPC_CHROME_UA);
        curl_easy_setopt(e, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 2L);
        if (hdrs) curl_easy_setopt(e, CURLOPT_HTTPHEADER, hdrs);
        if (bodies && bodies[i]) {
            // POSTFIELDS does not copy; the caller's body must stay valid for
            // the (synchronous) duration of this call.
            curl_easy_setopt(e, CURLOPT_POST, 1L);
            curl_easy_setopt(e, CURLOPT_POSTFIELDS, bodies[i]);
            curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE, (long)strlen(bodies[i]));
        } else {
            curl_easy_setopt(e, CURLOPT_HTTPGET, 1L);
        }
        curl_easy_setopt(e, CURLOPT_PRIVATE, (void *)(uintptr_t)i);
        if (curl_multi_add_handle(m, e) == CURLM_OK) added++;
    }

    int still_running = 0;
    if (added) {
        curl_multi_perform(m, &still_running);
        time_t deadline = time(NULL) + (timeout_sec > 0 ? timeout_sec : 25L) + 5;
        while (still_running) {
            int numfds = 0;
            CURLMcode mc = curl_multi_wait(m, NULL, 0, 200, &numfds);
            if (mc != CURLM_OK) {
                // No usable wait primitive: drive perform() with a short sleep.
                struct timespec ts = { 0, 20 * 1000 * 1000 };
                nanosleep(&ts, NULL);
            }
            mc = curl_multi_perform(m, &still_running);
            if (mc != CURLM_OK) break;
            if (time(NULL) > deadline) break;   // per-handle TIMEOUTs also bound this
        }
    }

    // Drain completion messages; PRIVATE carries the request index.
    CURLMsg *q;
    int left = 0;
    while ((q = curl_multi_info_read(m, &left)) != NULL) {
        if (q->msg != CURLMSG_DONE) continue;
        void *priv = NULL;
        curl_easy_getinfo(q->easy_handle, CURLINFO_PRIVATE, &priv);
        int idx = (int)(uintptr_t)priv;
        if (idx < 0 || idx >= n) continue;
        outs[idx].curl_code = (int)q->data.result;
        outs[idx].ok = (q->data.result == CURLE_OK);
        if (q->data.result != CURLE_OK)
            snprintf(outs[idx].error, sizeof(outs[idx].error), "%s",
                     curl_easy_strerror(q->data.result));
    }

    int okc = 0;
    for (int i = 0; i < n; i++) {
        if (!eh[i]) continue;
        curl_multi_remove_handle(m, eh[i]);
        curl_easy_getinfo(eh[i], CURLINFO_RESPONSE_CODE, &outs[i].status);
        double tms = 0;
        curl_easy_getinfo(eh[i], CURLINFO_TOTAL_TIME, &tms);
        outs[i].total_ms = tms * 1000.0;
        char *ct = NULL;
        curl_easy_getinfo(eh[i], CURLINFO_CONTENT_TYPE, &ct);
        if (ct) snprintf(outs[i].content_type, sizeof(outs[i].content_type), "%s", ct);
        if (outs[i].ok && wb[i].overflow) {
            outs[i].ok = 0;
            snprintf(outs[i].error, sizeof(outs[i].error), "response too large");
        }
        if (outs[i].ok) okc++;
        if (wb[i].data) {
            outs[i].data = wb[i].data;
            outs[i].len = wb[i].len;
            outs[i].data[outs[i].len] = '\0';
        } else {
            outs[i].data = (char *)calloc(1, 1);
            outs[i].len = 0;
        }
        curl_easy_cleanup(eh[i]);
    }
    if (hdrs) curl_slist_free_all(hdrs);
    curl_multi_cleanup(m);
    return okc;
}

int http_get_multi(const char *const *urls, int n,
                   const char *const *headers, int nheaders,
                   long timeout_sec, HttpResponse *outs) {
    return http_multi(urls, NULL, n, headers, nheaders, timeout_sec, outs);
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
