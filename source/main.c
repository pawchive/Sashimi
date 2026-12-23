// kaiHEN plugin: on-device Crunchyroll -> KAA/Krussdomi bridge.
//
// Runs as a standalone Switch 2 homebrew plugin process (/kaihen/plugins/
// crunchybridge.nso). It listens on 0.0.0.0:8000 and serves both the Wasabi API
// endpoints used by the patched Crunchyroll client and the HLS/ASS media routes.
//
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <netinet/tcp.h>

#include <switch.h>
#include <kaihen/plugin.h>
#include <curl/curl.h>
#include <zlib.h>

#include "util.h"
#include "bridge.h"
#include "wasabi.h"
#include "provider.h"
#include "plog.h"
#include "sdaccess.h"
#include "httpc.h"
#include "hls_bridge.h"

u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0x2000000; // 32 MiB (HLS remux peaks on large segments)

// Plugins have no services before pluginRuntimeInitialize(). Replace libounce's
// normal app init with empty hooks, as required by kaihen/plugin.h.
void __appInit(void) {}
void __appExit(void) {}

#define PLUGIN_PORT 8000
#define LOG_PATH "/kaihen/crunchybridge.log"
#define RESULT_PATH "/kaihen/crunchybridge-probe-result.json"
#define URLS_PATH "/kaihen/crunchybridge-probe.txt"
#define MODE_PATH "/kaihen/crunchybridge-mode.txt"
// Optional kill switches, one per line or space separated (see notes/findings.md):
//   no-nodelay      leave Nagle on for client connections
//   no-single-send  send response header and body as two writes
//   no-100continue  do not send the interim 100 Continue nudge for request bodies
//   xl-cards        use AniList extraLarge covers on grid cards (larger downloads)
//   sync-log        flush every log line to SD immediately (old behaviour)
#define OPTS_PATH "/kaihen/crunchybridge-opts.txt"
#define PROBE_JSON_CAP 16384
#define RECENT_COUNT 32
#define RECENT_LEN 320
#define REQ_CAP (256 * 1024)

static FsFileSystem g_sd;
static bool g_sd_ok = false;
static Mutex g_io_lock;
static Mutex g_probe_lock;
static Mutex g_recent_lock;

static int g_listen_fd = -1;
static bool g_listen_ok = false;

static char g_mode[16] = "serve";
static char g_probe_json[PROBE_JSON_CAP];
static bool g_probe_done = false;
static bool g_curl_inited = false;

static struct {
    bool nodelay;       // TCP_NODELAY on accepted sockets
    bool single_send;  // one send() for header + (small) body
    bool nudge_100;    // interim 100 Continue when a request body is late
    bool xl_cards;     // extraLarge covers on grid cards
    bool sync_log;     // flush the log on every line
} g_opt = { true, true, true, false, false };

static char g_recent[RECENT_COUNT][RECENT_LEN];
static u32 g_recent_count = 0;
static u32 g_recent_next = 0;

static char g_req[REQ_CAP];

// Tick of the last HLS media request; used to pause idle prewarm during playback
// so a prewarm fetch never delays a segment.
static u64 g_last_hls_tick = 0;

// ---------------------------------------------------------------- SD helpers
static void sd_append_file(const char *path, const char *data, size_t len) {
    if (!g_sd_ok || !data || !len) return;
    FsFile f;
    Result rc = fsFsOpenFile(&g_sd, path,
                             FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append, &f);
    if (R_FAILED(rc)) return;
    s64 sz = 0;
    if (R_FAILED(fsFileGetSize(&f, &sz)) || sz < 0) sz = 0;
    fsFileWrite(&f, sz, data, len, FsWriteOption_Flush);
    fsFileClose(&f);
}

static void sd_replace_file(const char *path, const char *data, size_t len) {
    if (!g_sd_ok || !data) return;
    fsFsDeleteFile(&g_sd, path);
    if (R_FAILED(fsFsCreateFile(&g_sd, path, 0, 0))) return;
    // Use the same Read|Write|Append open mode as the append helper: opening with
    // FsOpenMode_Write alone creates the file but fsFileWrite does not extend it
    // (leaves 0-byte cache/state files on hardware).
    sd_append_file(path, data, len);
}

static int sd_read_file(const char *path, char *out, size_t cap) {
    if (!g_sd_ok || !cap) return -1;
    FsFile f;
    if (R_FAILED(fsFsOpenFile(&g_sd, path, FsOpenMode_Read, &f))) return -1;
    s64 sz = 0;
    if (R_FAILED(fsFileGetSize(&f, &sz)) || sz <= 0) {
        fsFileClose(&f);
        return 0;
    }
    if ((size_t)sz > cap - 1) sz = (s64)(cap - 1);
    u64 nread = 0;
    if (R_FAILED(fsFileRead(&f, 0, out, (u64)sz, 0, &nread))) nread = 0;
    fsFileClose(&f);
    out[nread] = '\0';
    return (int)nread;
}

int sd_read_text(const char *path, char *out, size_t cap) {
    return sd_read_file(path, out, cap);
}

int sd_mkdir(const char *path) {
    if (!g_sd_ok || !path) return -1;
    char parent[128];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        sd_mkdir(parent);
    }
    FsDirEntryType et;
    if (R_FAILED(fsFsGetEntryType(&g_sd, path, &et))) fsFsCreateDirectory(&g_sd, path);
    return 0;
}

int sd_write_text(const char *path, const char *data, size_t len) {
    mutexLock(&g_io_lock);
    sd_replace_file(path, data, len);
    mutexUnlock(&g_io_lock);
    return 0;
}

// ---------------------------------------------------------------- log
// Log lines are staged in memory and written to SD in batches: every SD append
// is an open + write + flush, which used to happen twice per request (REQ, RESP)
// on the request path. Non-routine lines (plog, errors, net events) still flush
// at once, so anything logged just before a hang or crash stays on the card.
#define LOGBUF_CAP 16384
#define LOGBUF_FLUSH 8192
static char g_logbuf[LOGBUF_CAP];
static size_t g_log_len = 0;

static void log_flush_locked(void) {
    size_t n = g_log_len;
    g_log_len = 0;
    if (n && g_sd_ok) sd_append_file(LOG_PATH, g_logbuf, n);
}

static void log_flush(void) {
    mutexLock(&g_io_lock);
    log_flush_locked();
    mutexUnlock(&g_io_lock);
}

static void log_emit(int immediate, const char *line, size_t n) {
    if (n > LOGBUF_CAP) n = LOGBUF_CAP;
    mutexLock(&g_io_lock);
    if (g_log_len + n > LOGBUF_CAP) log_flush_locked();
    memcpy(g_logbuf + g_log_len, line, n);
    g_log_len += n;
    if (g_opt.sync_log || immediate || g_log_len >= LOGBUF_FLUSH) log_flush_locked();
    mutexUnlock(&g_io_lock);
}

static void log_vline(int immediate, const char *fmt, va_list ap) {
    char msg[1800];
    vsnprintf(msg, sizeof(msg), fmt, ap);

    char line[2048];
    int n = snprintf(line, sizeof(line), "[%lld] %s\n",
                     (long long)time(NULL), msg);
    if (n < 0) return;
    if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
    log_emit(immediate, line, (size_t)n);
}

static void log_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vline(1, fmt, ap);
    va_end(ap);
}

// Routine request/response lines: buffered until the next flush trigger.
static void log_line_deferred(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vline(0, fmt, ap);
    va_end(ap);
}

void plog(const char *fmt, ...) {
    char msg[1600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    log_line("%s", msg);
}

// The system tick runs at 19.2 MHz on Switch 1 but 31.25 MHz on Switch 2
// (libounce: 32 ns per tick). Hardcoding 19.2 MHz here inflated every
// duration by 1.63x and made the sleep/wake watchdog treat each ordinary
// 3 s idle poll timeout (~4.9 s as measured) as a console sleep, so the
// listener and all upstream connections were torn down every 3 s of idleness.
static u64 tick_hz(void) {
    static u64 hz = 0;
    if (!hz) {
        hz = armGetSystemTickFreq();
        if (hz < 1000000ULL || hz > 1000000000ULL) hz = 31250000ULL;
    }
    return hz;
}

static u64 ticks_to_ms(u64 ticks) { return ticks * 1000ULL / tick_hz(); }

static void add_recent(const char *fmt, ...) {
    char tmp[RECENT_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    for (char *p = tmp; *p; p++) {
        if (*p == '\r' || *p == '\n') *p = ' ';
    }
    mutexLock(&g_recent_lock);
    snprintf(g_recent[g_recent_next], RECENT_LEN, "%s", tmp);
    g_recent_next = (g_recent_next + 1) % RECENT_COUNT;
    if (g_recent_count < RECENT_COUNT) g_recent_count++;
    mutexUnlock(&g_recent_lock);
}

// ---------------------------------------------------------------- JSON helpers (probe result)
// Fixed-buffer appendf (does NOT reallocate; used for the static probe/recent buffers).
static void sb_appendf_local(StrBuf *sb, const char *fmt, ...) {
    if (!sb || !sb->buf || sb->len >= sb->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t add = (size_t)n;
    if (add >= sb->cap - sb->len) add = sb->cap - sb->len - 1;
    sb->len += add;
    sb->buf[sb->len] = '\0';
}

// Fixed-buffer JSON string append (does not reallocate).
static void sb_json_str_local(StrBuf *sb, const char *s) {
    if (!sb || !sb->buf) return;
    sb_appendf_local(sb, "\"");
    if (!s) s = "";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  sb_appendf_local(sb, "\\\""); break;
            case '\\': sb_appendf_local(sb, "\\\\"); break;
            case '\b': sb_appendf_local(sb, "\\b"); break;
            case '\f': sb_appendf_local(sb, "\\f"); break;
            case '\n': sb_appendf_local(sb, "\\n"); break;
            case '\r': sb_appendf_local(sb, "\\r"); break;
            case '\t': sb_appendf_local(sb, "\\t"); break;
            default:
                if (*p < 0x20 || *p > 0x7e) sb_appendf_local(sb, "\\u%04x", *p);
                else sb_appendf_local(sb, "%c", *p);
        }
    }
    sb_appendf_local(sb, "\"");
}

// ---------------------------------------------------------------- HTTP out (probes)
typedef struct {
    char data[2048];
    size_t len;
} ProbeBuf;

typedef struct {
    CURLcode curl_code;
    long http_code;
    double total_ms;
    curl_off_t bytes;
    long ssl_verify_result;
    char error[160];
    char content_type[128];
    char preview[240];
} ProbeResult;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    ProbeBuf *b = (ProbeBuf *)userdata;
    size_t n = size * nmemb;
    if (b->len < sizeof(b->data) - 1) {
        size_t room = sizeof(b->data) - 1 - b->len;
        size_t cp = n < room ? n : room;
        memcpy(b->data + b->len, ptr, cp);
        b->len += cp;
        b->data[b->len] = '\0';
    }
    return n;
}

static void make_preview(const char *data, size_t len, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (!data || !len) return;
    size_t n = len < 160 ? len : 160;
    int nonprint = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)data[i];
        if (c < 0x20 || c > 0x7e) nonprint++;
    }
    if (nonprint > (int)(n / 5)) {
        size_t o = 0;
        o += (size_t)snprintf(out + o, cap - o, "<binary %zu bytes> hex:", len);
        size_t hn = len < 24 ? len : 24;
        for (size_t i = 0; i < hn && o + 4 < cap; i++)
            o += (size_t)snprintf(out + o, cap - o, " %02x", (unsigned char)data[i]);
        return;
    }
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)data[i];
        out[o++] = (c >= 0x20 && c <= 0x7e) ? (char)c : '.';
    }
    out[o] = '\0';
}

static void probe_http(const char *url, bool post, const char *post_body,
                       const char *referer, const char *user_agent,
                       const char *const *extra_headers, int n_extra,
                       ProbeResult *out) {
    memset(out, 0, sizeof(*out));
    out->total_ms = 0;
    out->content_type[0] = '\0';

    CURL *curl = curl_easy_init();
    if (!curl) {
        out->curl_code = CURLE_FAILED_INIT;
        snprintf(out->error, sizeof(out->error), "curl_easy_init failed");
        return;
    }
    ProbeBuf body;
    body.len = 0;
    body.data[0] = '\0';

    struct curl_slist *hdrs = NULL;
    if (post) hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    if (post) hdrs = curl_slist_append(hdrs, "Accept: application/json");
    if (referer && referer[0]) {
        char h[512];
        snprintf(h, sizeof(h), "Referer: %s", referer);
        hdrs = curl_slist_append(hdrs, h);
    }
    for (int i = 0; i < n_extra; i++) {
        if (extra_headers && extra_headers[i])
            hdrs = curl_slist_append(hdrs, extra_headers[i]);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    if (user_agent && user_agent[0]) curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent);
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    if (post) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body ? post_body : "");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(post_body ? post_body : ""));
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    out->curl_code = curl_easy_perform(curl);
    if (out->curl_code == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out->http_code);
        curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &out->total_ms);
        out->total_ms *= 1000.0;
        curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &out->bytes);
        curl_easy_getinfo(curl, CURLINFO_SSL_VERIFYRESULT, &out->ssl_verify_result);
        char *ct = NULL;
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
        if (ct) snprintf(out->content_type, sizeof(out->content_type), "%s", ct);
        out->error[0] = '\0';
    } else {
        snprintf(out->error, sizeof(out->error), "%s", curl_easy_strerror(out->curl_code));
    }
    make_preview(body.data, body.len, out->preview, sizeof(out->preview));

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
}

static void append_probe_result(StrBuf *sb, const ProbeResult *r) {
    sb_appendf_local(sb, "{\"ok\":%s,\"http_code\":%ld,\"curl_code\":%d,\"error\":",
                     r->curl_code == CURLE_OK ? "true" : "false", r->http_code, (int)r->curl_code);
    sb_json_str_local(sb, r->error);
    sb_appendf_local(sb, ",\"content_type\":");
    sb_json_str_local(sb, r->content_type);
    sb_appendf_local(sb, ",\"bytes\":%lld,\"ms\":%.0f,\"ssl_verify_result\":%ld,\"preview\":",
                     (long long)r->bytes, r->total_ms, r->ssl_verify_result);
    sb_json_str_local(sb, r->preview);
    sb_appendf_local(sb, "}");
}

struct UrlProbe {
    char url[768];
    char referer[256];
};

static int load_url_probes(struct UrlProbe *out, int max) {
    char raw[4096];
    int n = sd_read_file(URLS_PATH, raw, sizeof(raw));
    if (n <= 0) return 0;
    int count = 0;
    char *save = NULL;
    for (char *line = strtok_r(raw, "\n", &save); line && count < max;
         line = strtok_r(NULL, "\n", &save)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t'))
            line[--len] = '\0';
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        if (strncmp(line, "http://", 7) != 0 && strncmp(line, "https://", 8) != 0) continue;
        char *tab = strchr(line, '\t');
        char *ref = NULL;
        if (tab) { *tab = '\0'; ref = tab + 1; }
        memset(&out[count], 0, sizeof(out[count]));
        snprintf(out[count].url, sizeof(out[count].url), "%s", line);
        if (ref && *ref) snprintf(out[count].referer, sizeof(out[count].referer), "%s", ref);
        count++;
    }
    return count;
}

static const char *PROBE_CHROME_UA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

static void run_probes(const char *reason) {
    char out[PROBE_JSON_CAP];
    StrBuf sb = { out, sizeof(out), 0 };
    out[0] = '\0';

    log_line("probe start (%s)", reason);
    if (!g_curl_inited) {
        CURLcode cg = curl_global_init(CURL_GLOBAL_DEFAULT);
        log_line("curl_global_init -> %d (%s)", (int)cg, curl_easy_strerror(cg));
        g_curl_inited = true;
    }
    bool ok = false;
    {
        ProbeResult r;
        log_line("probe plain_http start");
        probe_http("http://example.com/", false, NULL, NULL, "crunchybridge-probe/1.0", NULL, 0, &r);
        log_line("probe plain_http: curl=%d http=%ld ms=%.0f bytes=%lld ctype=%s err=%s",
                 (int)r.curl_code, r.http_code, r.total_ms, (long long)r.bytes, r.content_type, r.error);
        sb_appendf_local(&sb, "{\"phase\":0,\"reason\":");
        sb_json_str_local(&sb, reason);
        sb_appendf_local(&sb, ",\"time\":%lld,\"plain_http\":", (long long)time(NULL));
        append_probe_result(&sb, &r);
    }
    {
        ProbeResult r;
        log_line("probe anilist start");
        probe_http("https://graphql.anilist.co", true,
                   "{\"query\":\"query ($id: Int) { Media(id: $id, type: ANIME) { id title { english romaji } } }\",\"variables\":{\"id\":207191}}",
                   NULL, "crunchybridge-probe/1.0", NULL, 0, &r);
        log_line("probe anilist: curl=%d http=%ld ms=%.0f bytes=%lld err=%s",
                 (int)r.curl_code, r.http_code, r.total_ms, (long long)r.bytes, r.error);
        sb_appendf_local(&sb, ",\"anilist\":");
        append_probe_result(&sb, &r);
        ok = (r.curl_code == CURLE_OK);
    }
    {
        static const char *miruro_headers[] = {
            "Accept: */*", "Accept-Language: en-US,en;q=0.9", "Origin: https://www.miruro.tv",
            "Sec-Fetch-Dest: empty", "Sec-Fetch-Mode: cors", "Sec-Fetch-Site: same-origin",
            "Priority: u=1, i",
        };
        ProbeResult r;
        log_line("probe miruro start");
        probe_http("https://www.miruro.tv/api/v1/anime?anilist_id_in=207191&limit=100",
                   false, NULL, "https://www.miruro.tv/", PROBE_CHROME_UA,
                   miruro_headers, (int)(sizeof(miruro_headers) / sizeof(miruro_headers[0])), &r);
        log_line("probe miruro: curl=%d http=%ld ms=%.0f bytes=%lld ctype=%s err=%s preview=%s",
                 (int)r.curl_code, r.http_code, r.total_ms, (long long)r.bytes,
                 r.content_type, r.error, r.preview);
        sb_appendf_local(&sb, ",\"miruro\":");
        append_probe_result(&sb, &r);
    }
    {
        struct UrlProbe urls[4];
        int nu = load_url_probes(urls, 4);
        sb_appendf_local(&sb, ",\"urls\":[");
        for (int i = 0; i < nu; i++) {
            ProbeResult r;
            log_line("probe url[%d] start", i);
            probe_http(urls[i].url, false, NULL,
                       urls[i].referer[0] ? urls[i].referer : NULL,
                       PROBE_CHROME_UA, NULL, 0, &r);
            log_line("probe url[%d]: curl=%d http=%ld ms=%.0f bytes=%lld ctype=%s err=%s preview=%s url=%s",
                     i, (int)r.curl_code, r.http_code, r.total_ms, (long long)r.bytes,
                     r.content_type, r.error, r.preview, urls[i].url);
            if (i) sb_appendf_local(&sb, ",");
            sb_appendf_local(&sb, "{\"url\":");
            sb_json_str_local(&sb, urls[i].url);
            sb_appendf_local(&sb, ",\"referer\":");
            sb_json_str_local(&sb, urls[i].referer);
            sb_appendf_local(&sb, ",\"result\":");
            append_probe_result(&sb, &r);
            sb_appendf_local(&sb, "}");
        }
        sb_appendf_local(&sb, "]");
    }
    sb_appendf_local(&sb, ",\"curl_ok\":%s,\"status\":\"done\"}", ok ? "true" : "false");

    mutexLock(&g_probe_lock);
    snprintf(g_probe_json, sizeof(g_probe_json), "%s", out);
    g_probe_done = true;
    mutexUnlock(&g_probe_lock);

    mutexLock(&g_io_lock);
    sd_replace_file(RESULT_PATH, out, strlen(out));
    mutexUnlock(&g_io_lock);
    log_line("probe done (%s), wrote %s (%zu bytes)", reason, RESULT_PATH, strlen(out));
}

// ---------------------------------------------------------------- HTTP in
static int set_blocking(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
}

// Bounded wait on a client socket so a connection left half-open when the
// console sleeps (or a suspended client that stops reading a large response)
// can never wedge the single-threaded server forever.
static int wait_fd_ready(int fd, short events, int timeout_ms) {
    struct pollfd p;
    p.fd = fd;
    p.events = events;
    p.revents = 0;
    for (;;) {
        int r = poll(&p, 1, timeout_ms);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        if (p.revents & (events | POLLERR | POLLHUP | POLLNVAL)) {
            if (p.revents & events) return 0;
            return -1;
        }
        return -1;
    }
}

// Does the request's header block advertise gzip in Accept-Encoding?
static int request_accepts_gzip(const char *req, size_t header_len) {
    const char *p = req;
    const char *end = req + header_len;
    while (p < end) {
        if (strncasecmp(p, "Accept-Encoding:", 16) == 0) {
            const char *nl = strstr(p, "\r\n");
            const char *vend = nl && nl < end ? nl : end;
            for (const char *q = p + 16; q + 4 <= vend; q++) {
                if (strncasecmp(q, "gzip", 4) == 0) return 1;
            }
            return 0;
        }
        const char *nl = strstr(p, "\r\n");
        if (!nl || nl >= end) break;
        p = nl + 2;
    }
    return 0;
}

static int send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        if (wait_fd_ready(fd, POLLOUT, 5000) != 0) return -1;
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

// Responses up to this size go out in one send() so a small body never waits
// behind its own header for an ack. Larger bodies are sent as header + body.
#define SINGLE_SEND_MAX (256 * 1024)

// Sends the response and returns how long the send took (ms). *send_ok (if
// given) is 0 when the client went away before the response was written.
// When gzip_ok (client sent Accept-Encoding: gzip) and the body is large, the
// body is gzip-compressed: the Wasabi JSON is highly repetitive (image URLs and
// field names repeat per episode), so a multi-MB episode list compresses ~10x,
// cutting both transfer time and the client's download/parse cost. libcurl
// transparently decompresses when it advertised gzip.
static u64 send_response_bin(int fd, int code, const char *reason,
                             const char *ctype, const char *body, size_t len,
                             int gzip_ok, int *send_ok) {
    u64 t0 = svcGetSystemTick();
    int ok = 0;
    const char *out_body = body;
    size_t out_len = len;
    char *gz = NULL;
    int gzipped = 0;
    if (gzip_ok && len >= 1024) {
        uLongf bound = compressBound((uLong)len) + 64;
        gz = (char *)malloc((size_t)bound);
        if (gz) {
            // windowBits 15+16 selects the gzip container (RFC 1952) that
            // Content-Encoding: gzip requires; plain compress2() emits zlib
            // format, which libcurl would not decode.
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            zs.next_in = (Bytef *)body;
            zs.avail_in = (uInt)len;
            zs.next_out = (Bytef *)gz;
            zs.avail_out = (uInt)bound;
            int zrc = deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
            if (zrc == Z_OK) {
                zrc = deflate(&zs, Z_FINISH);
                uLongf glen = zs.total_out;
                deflateEnd(&zs);
                if (zrc == Z_STREAM_END && glen < len) {
                    out_body = gz; out_len = (size_t)glen; gzipped = 1;
                } else {
                    free(gz); gz = NULL;
                }
            } else {
                free(gz); gz = NULL;
            }
        }
    }
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %lu\r\n"
                     "%s"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     code, reason, ctype ? ctype : "application/json",
                     (unsigned long)out_len,
                     gzipped ? "Content-Encoding: gzip\r\n" : "");
    if (n <= 0) {
        free(gz);
        if (send_ok) *send_ok = 0;
        return 0;
    }
    if (out_len && g_opt.single_send && out_len <= SINGLE_SEND_MAX) {
        char *both = (char *)malloc((size_t)n + out_len);
        if (both) {
            memcpy(both, hdr, (size_t)n);
            memcpy(both + n, out_body, out_len);
            ok = send_all(fd, both, (size_t)n + out_len) == 0;
            free(both);
        } else {
            ok = send_all(fd, hdr, (size_t)n) == 0 && send_all(fd, out_body, out_len) == 0;
        }
    } else {
        ok = send_all(fd, hdr, (size_t)n) == 0;
        if (ok && out_len) ok = send_all(fd, out_body, out_len) == 0;
    }
    free(gz);
    if (send_ok) *send_ok = ok;
    return ticks_to_ms(svcGetSystemTick() - t0);
}

static const char *status_reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

static void snapshot_probe(char *out, size_t cap, bool *done) {
    mutexLock(&g_probe_lock);
    snprintf(out, cap, "%s", g_probe_json);
    if (done) *done = g_probe_done;
    mutexUnlock(&g_probe_lock);
}

static void build_recent_json(char *out, size_t cap) {
    StrBuf sb = { out, cap, 0 };
    sb_appendf_local(&sb, "{\"count\":%u,\"requests\":[", g_recent_count);
    mutexLock(&g_recent_lock);
    u32 start = (g_recent_count < RECENT_COUNT) ? 0 : g_recent_next;
    for (u32 i = 0; i < g_recent_count; i++) {
        u32 idx = (start + i) % RECENT_COUNT;
        if (i) sb_appendf_local(&sb, ",");
        sb_json_str_local(&sb, g_recent[idx]);
    }
    mutexUnlock(&g_recent_lock);
    sb_appendf_local(&sb, "]}");
}

static void handle_request(int fd, const char *peer_ip) {
    u64 tick0 = svcGetSystemTick();
    size_t len = 0;
    g_req[0] = '\0';
    char *hdr_end = NULL;
    while (len < REQ_CAP - 1) {
        if (wait_fd_ready(fd, POLLIN, 5000) != 0) break;
        ssize_t n = recv(fd, g_req + len, REQ_CAP - 1 - len, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            break;
        }
        len += (size_t)n;
        g_req[len] = '\0';
        hdr_end = strstr(g_req, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) {
        if (len > 0) log_line("http: incomplete request/timeout (%zu bytes)", len);
        return;
    }

    size_t header_len = (size_t)(hdr_end - g_req) + 4;
    u64 tick_hdr = svcGetSystemTick();
    u64 body_waited_ms = 0;
    int nudged = 0;
    // Read body according to Content-Length (bounded by REQ_CAP).
    size_t content_len = 0;
    {
        const char *cl = NULL;
        const char *p = g_req;
        while (p < g_req + header_len) {
            if (strncasecmp(p, "Content-Length:", 15) == 0) { cl = p + 15; break; }
            const char *nl = strstr(p, "\r\n");
            if (!nl) break;
            p = nl + 2;
        }
        if (cl) content_len = (size_t)strtoul(cl, NULL, 10);
    }
    if (content_len > 0) {
        if (header_len + content_len > REQ_CAP - 1) content_len = REQ_CAP - 1 - header_len;
        if (len < header_len + content_len) {
            // Headers arrived without the body. The client (libcurl) writes some
            // POST bodies as a second segment and holds it in Nagle until the
            // headers are acknowledged. Give it a short grace period in case the
            // body is already in flight, then answer with an interim 100 Continue
            // so our stack sends that acknowledgement now (libcurl ignores an
            // unsolicited 1xx). Verified: every late body was released this way.
            static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
            if (wait_fd_ready(fd, POLLIN, 8) != 0 && g_opt.nudge_100) {
                if (send_all(fd, cont, sizeof(cont) - 1) == 0) nudged = 1;
            }
        }
        while (len < header_len + content_len) {
            if (wait_fd_ready(fd, POLLIN, 5000) != 0) break;
            ssize_t n = recv(fd, g_req + len, header_len + content_len - len, 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                break;
            }
            len += (size_t)n;
            g_req[len] = '\0';
        }
        body_waited_ms = ticks_to_ms(svcGetSystemTick() - tick_hdr);
    }
    const char *body = g_req + header_len;
    size_t body_len = len > header_len ? len - header_len : 0;

    char method[16] = {0};
    char target[2048] = {0};
    sscanf(g_req, "%15s %2047s", method, target);
    if (!method[0]) return;
    for (char *p = target; *p; p++) {
        if (*p == '\r' || *p == '\n') { *p = '\0'; break; }
    }

    char path[2048];
    snprintf(path, sizeof(path), "%s", target);
    char *query = strchr(path, '?');
    if (query) { *query = '\0'; query++; }
    else query = path + strlen(path);

    if (str_starts_with(path, "/hls/")) g_last_hls_tick = svcGetSystemTick();

    // Log truncated target.
    char logt[380];
    snprintf(logt, sizeof(logt), "%s", target);
    if (strlen(logt) >= sizeof(logt) - 1) logt[sizeof(logt) - 4] = '.';
    log_line_deferred("REQ %s %s %s", peer_ip, method, logt);
    if (body_waited_ms >= 25) {
        // Request bodies that arrive after their headers: the wait is spent
        // on the loopback path, not in the bridge.
        log_line("http: request body waited %llu ms after headers (len=%zu%s)",
                 (unsigned long long)body_waited_ms, content_len, nudged ? ", nudged" : "");
    }
    add_recent("%s %s %s", peer_ip, method, logt);

    // Built-in probe/debug routes.
    if (strcmp(path, "/health") == 0) {
        char body_out[512];
        int bn = snprintf(body_out, sizeof(body_out),
                 "{\"ok\":true,\"service\":\"crunchybridge-plugin\",\"phase\":1,"
                 "\"listening\":%s,\"probe_done\":%s,\"port\":%d}",
                 g_listen_ok ? "true" : "false",
                 g_probe_done ? "true" : "false", PLUGIN_PORT);
        send_response_bin(fd, 200, "OK", "application/json", body_out, (size_t)bn, 0, NULL);
        return;
    }
    if (strcmp(path, "/probe") == 0) {
        char probe_copy[PROBE_JSON_CAP];
        snapshot_probe(probe_copy, sizeof(probe_copy), NULL);
        send_response_bin(fd, 200, "OK", "application/json", probe_copy, strlen(probe_copy), 0, NULL);
        return;
    }
    if (strcmp(path, "/probe/run") == 0) {
        run_probes("manual");
        char probe_copy[PROBE_JSON_CAP];
        snapshot_probe(probe_copy, sizeof(probe_copy), NULL);
        send_response_bin(fd, 200, "OK", "application/json", probe_copy, strlen(probe_copy), 0, NULL);
        return;
    }
    if (strcmp(path, "/debug/recent") == 0) {
        char recent[16384];
        build_recent_json(recent, sizeof(recent));
        send_response_bin(fd, 200, "OK", "application/json", recent, strlen(recent), 0, NULL);
        return;
    }

    // Strip the client's /content/v1|v2, /subs/v1|v2 prefixes.
    const char *norm_path = path;
    static const char *prefixes[] = { "/content/v2", "/content/v1", "/subs/v2", "/subs/v1" };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t pl = strlen(prefixes[i]);
        if (strncmp(path, prefixes[i], pl) == 0 && (path[pl] == '/' || path[pl] == '\0')) {
            norm_path = path[pl] ? path + pl : "/";
            break;
        }
    }

    StrBuf out; sb_init(&out);
    char ctype[96] = "application/json";
    int status = 200;
    int rc = bridge_handle(method, norm_path, query, body, body_len,
                           &out, ctype, sizeof(ctype), &status);
    if (rc != 0) {
        if (status == 200) status = 502;
        sb_clear(&out);
        sb_puts(&out, "{\"error\":\"bridge failure\"}");
        snprintf(ctype, sizeof(ctype), "application/json");
    }
    size_t out_len = out.len;
    const char *out_data = out.buf ? out.buf : "";
    u64 ms = ticks_to_ms(svcGetSystemTick() - tick0);
    int send_ok = 1;
    int gzip_ok = request_accepts_gzip(g_req, header_len);
    u64 send_ms = send_response_bin(fd, status, status_reason(status), ctype, out_data, out_len, gzip_ok, &send_ok);
    // ms = time spent serving the request, send = time spent writing the
    // response to the client. A large send value means the client or the
    // loopback path is delaying the response, not the bridge.
    if (status == 200 && strlen(norm_path) <= 48) {
        // Keep a short preview in the log for non-media API requests.
        char prev[160];
        size_t pn = out_len < 120 ? out_len : 120;
        size_t o = 0;
        for (size_t i = 0; i < pn && o + 1 < sizeof(prev); i++) {
            unsigned char c = (unsigned char)out_data[i];
            prev[o++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
        }
        prev[o] = '\0';
        log_line_deferred("RESP %d len=%zu ct=%s ms=%llu send=%llu%s%s body=%s", status, out_len, ctype,
                          (unsigned long long)ms, (unsigned long long)send_ms,
                          (gzip_ok && out_len >= 1024) ? " gz" : "",
                          send_ok ? "" : " sendfail", prev);
    } else {
        log_line_deferred("RESP %d len=%zu ct=%s ms=%llu send=%llu%s%s", status, out_len, ctype,
                          (unsigned long long)ms, (unsigned long long)send_ms,
                          (gzip_ok && out_len >= 1024) ? " gz" : "",
                          send_ok ? "" : " sendfail");
    }
    if (!send_ok) log_line("http: response send failed (status=%d len=%zu)", status, out_len);
    sb_free(&out);
}

static void load_mode(void) {
    char raw[64];
    if (sd_read_file(MODE_PATH, raw, sizeof(raw)) <= 0) return;
    char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    int n = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && n < (int)sizeof(g_mode) - 1) {
        char c = *p++;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        g_mode[n++] = c;
    }
    g_mode[n] = '\0';
    if (strcmp(g_mode, "none") && strcmp(g_mode, "init") && strcmp(g_mode, "init1") &&
        strcmp(g_mode, "bsd_s") && strcmp(g_mode, "listen") && strcmp(g_mode, "serve")) {
        snprintf(g_mode, sizeof(g_mode), "serve");
    }
}

// Parse kill switches from /kaihen/crunchybridge-opts.txt (optional file).
static void load_opts(void) {
    char raw[512];
    int n = sd_read_file(OPTS_PATH, raw, sizeof(raw));
    if (n <= 0) return;
    char opts[512];
    snprintf(opts, sizeof(opts), "%s", raw);
    int changed = 0;
    char *save = NULL;
    for (char *tok = strtok_r(opts, " \t\r\n", &save); tok; tok = strtok_r(NULL, " \t\r\n", &save)) {
        for (char *p = tok; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        if (strcmp(tok, "no-nodelay") == 0) { g_opt.nodelay = false; changed = 1; }
        else if (strcmp(tok, "no-single-send") == 0) { g_opt.single_send = false; changed = 1; }
        else if (strcmp(tok, "no-100continue") == 0) { g_opt.nudge_100 = false; changed = 1; }
        else if (strcmp(tok, "xl-cards") == 0) { g_opt.xl_cards = true; changed = 1; }
        else if (strcmp(tok, "sync-log") == 0) { g_opt.sync_log = true; changed = 1; }
    }
    wasabi_set_card_cover_xl(g_opt.xl_cards);
    if (changed) {
        log_line("opts: nodelay=%d single_send=%d nudge100=%d xl_cards=%d sync_log=%d",
                 g_opt.nodelay ? 1 : 0, g_opt.single_send ? 1 : 0, g_opt.nudge_100 ? 1 : 0,
                 g_opt.xl_cards ? 1 : 0, g_opt.sync_log ? 1 : 0);
    }
}

// ---------------------------------------------------------------- startup
static void fs_init_storage(void) {
    Result rc = fsInitialize();
    if (R_FAILED(rc)) return;
    rc = fsOpenSdCardFileSystem(&g_sd);
    if (R_FAILED(rc)) return;
    g_sd_ok = true;

    FsDirEntryType et = FsDirEntryType_File;
    if (R_FAILED(fsFsGetEntryType(&g_sd, "/kaihen", &et))) fsFsCreateDirectory(&g_sd, "/kaihen");
    fsFsDeleteFile(&g_sd, LOG_PATH);
    fsFsCreateFile(&g_sd, LOG_PATH, 0, 0);
}

static bool net_init_server(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_line("socket() failed errno=%d", errno);
        return false;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PLUGIN_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_line("bind(:%d) failed errno=%d", PLUGIN_PORT, errno);
        close(fd);
        return false;
    }
    if (listen(fd, 16) < 0) {
        log_line("listen() failed errno=%d", errno);
        close(fd);
        return false;
    }
    set_blocking(fd);
    g_listen_fd = fd;
    return true;
}

// Recreate the listening socket (and, if the BSD service itself was torn down
// across console sleep/wake, the libnx socket driver). Called on listener poll
// errors / POLLNVAL / bad accept fds.
static void reopen_listener(const char *why) {
    log_line("net: reopening listener (%s, errno=%d)", why, errno);
    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    g_listen_ok = false;
    httpc_shutdown();
    for (int attempt = 0; attempt < 6; attempt++) {
        g_listen_ok = net_init_server();
        if (g_listen_ok) {
            log_line("net: listener restored on :%d", PLUGIN_PORT);
            return;
        }
        if (attempt == 1) {
            log_line("net: listener recreate failed; resetting socket stack");
            socketExit();
            SocketInitConfig cfg = *socketGetDefaultInitConfig();
            cfg.num_bsd_sessions = 1;
            Result rc = socketInitialize(&cfg);
            log_line("net: socketInitialize -> 0x%x", (unsigned)rc);
        }
        svcSleepThread(500000000LL);
    }
    log_line("net: listener recreate failed after retries");
}

static int listener_alive(void) {
    if (g_listen_fd < 0) return 0;
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    if (getsockname(g_listen_fd, (struct sockaddr *)&sa, &sl) != 0) return 0;
    return 1;
}

#define CRUNCHYROLL_TITLE_ID 0x0100C090153B4000ULL

static bool g_pm_ready = false;

// 1 = Crunchyroll is the running application, 0 = no/other app, -1 = pm query failed.
static int app_is_crunchyroll(u64 *out_pid, u64 *out_title) {
    if (out_pid) *out_pid = 0;
    if (out_title) *out_title = 0;
    if (!g_pm_ready) return -1;
    u64 pid = 0, title = 0;
    Result rc = pmdmntGetApplicationProcessId(&pid);
    if (R_FAILED(rc) || !pid) return 0;
    rc = pmdmntGetProgramId(&title, pid);
    if (R_FAILED(rc)) return -1;
    if (out_pid) *out_pid = pid;
    if (out_title) *out_title = title;
    return title == CRUNCHYROLL_TITLE_ID ? 1 : 0;
}

int main(void) {
    Handle ready = INVALID_HANDLE;
    Result rc = pluginRuntimeInitialize(&ready);
    if (R_FAILED(rc)) return rc;

    mutexInit(&g_io_lock);
    mutexInit(&g_probe_lock);
    mutexInit(&g_recent_lock);
    snprintf(g_probe_json, sizeof(g_probe_json), "{\"status\":\"not_run\",\"hint\":\"GET /probe/run\"}");

    fs_init_storage();
    log_line("crunchybridge plugin phase1 starting (heap=%zu, sd=%s, tick=%lluHz)",
             (size_t)__nx_heap_size, g_sd_ok ? "ok" : "unavailable", (unsigned long long)tick_hz());

    load_mode();
    log_line("mode=%s", g_mode);
    load_opts();

    if (strcmp(g_mode, "none") == 0) {
        rc = svcSignalEvent(ready);
        log_line("plugin ready signalled -> 0x%x (network disabled)", (unsigned)rc);
        while (1) svcSleepThread(1000000000LL);
        return 0;
    }

    Result sock_rc;
    if (strcmp(g_mode, "init") == 0) {
        sock_rc = socketInitializeDefault();
        log_line("socketInitializeDefault -> 0x%x", (unsigned)sock_rc);
    } else if (strcmp(g_mode, "bsd_s") == 0) {
        SocketInitConfig cfg = *socketGetDefaultInitConfig();
        cfg.num_bsd_sessions = 1;
        cfg.bsd_service_type = BsdServiceType_System;
        sock_rc = socketInitialize(&cfg);
        log_line("socketInitialize(bsd:s, sessions=1) -> 0x%x", (unsigned)sock_rc);
    } else {
        SocketInitConfig cfg = *socketGetDefaultInitConfig();
        cfg.num_bsd_sessions = 1;
        sock_rc = socketInitialize(&cfg);
        log_line("socketInitialize(bsd:u, sessions=1) -> 0x%x", (unsigned)sock_rc);
    }

    if (strcmp(g_mode, "init") == 0 || strcmp(g_mode, "init1") == 0 || strcmp(g_mode, "bsd_s") == 0) {
        rc = svcSignalEvent(ready);
        log_line("plugin ready signalled -> 0x%x (mode=%s, no listener)", (unsigned)rc, g_mode);
        while (1) svcSleepThread(1000000000LL);
        return 0;
    }

    g_listen_ok = net_init_server();
    log_line("http server :%d -> %s", PLUGIN_PORT, g_listen_ok ? "listening on 0.0.0.0" : "FAILED");
    bridge_init();

    rc = svcSignalEvent(ready);
    log_line("plugin ready signalled -> 0x%x", (unsigned)rc);

    if (strcmp(g_mode, "listen") == 0) {
        log_line("mode=listen: holding listening socket without accept loop");
        while (1) svcSleepThread(1000000000LL);
        return 0;
    }

    Result pm_rc = pmdmntInitialize();
    g_pm_ready = R_SUCCEEDED(pm_rc);
    log_line("pmdmntInitialize -> 0x%x (app watch %s)", (unsigned)pm_rc,
             g_pm_ready ? "on" : "off");

    const u64 ticks_per_ms = tick_hz() / 1000ULL;
    u64 last_activity = svcGetSystemTick();
    bool upstream_closed = false;
    bool quiet_idle = false;
    bool app_logged = false;

    while (1) {
        if (!g_listen_ok) {
            reopen_listener("listener down");
            if (!g_listen_ok) continue;
            quiet_idle = false;
            upstream_closed = false;
        }
        u64 now = svcGetSystemTick();
        u64 idle_ms = (now - last_activity) / ticks_per_ms;
        int timeout_ms;
        if (quiet_idle) {
            // Short watchdog while awake (negligible power); the console
            // suspends this process during sleep, so this does not wake the
            // system from sleep. Needed because Horizon's bsd service silently
            // drops the listening socket across a sleep/wake cycle and poll on
            // the dead fd never returns an error.
            timeout_ms = 2000;
        } else if (idle_ms >= 30000) {
            timeout_ms = 30000;
        } else {
            timeout_ms = 3000;
        }

        struct pollfd pfd;
        pfd.fd = g_listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        time_t wall_before = time(NULL);
        u64 tick_before = svcGetSystemTick();
        int pr = poll(&pfd, 1, timeout_ms);
        u64 tick_after = svcGetSystemTick();
        u64 loop_ms = (tick_after - tick_before) / ticks_per_ms;
        time_t wall_after = time(NULL);
        long wall_ms = (long)(wall_after - wall_before) * 1000L;
        int slept = 0;
        if (timeout_ms > 0) {
            if (loop_ms > (u64)timeout_ms + 1500ULL) slept = 1;
            if (wall_ms > (long)loop_ms + 1500L) slept = 1;
        }
        if (slept) {
            log_line("net: sleep/wake detected (loop=%llums wall=%ldms) -> reopening listener",
                     (unsigned long long)loop_ms, wall_ms);
            reopen_listener("sleep/wake");
            quiet_idle = false;
            upstream_closed = false;
            app_logged = false;
            last_activity = svcGetSystemTick();
            continue;
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            log_line("net: listener poll failed errno=%d", errno);
            reopen_listener("poll failed");
            continue;
        }
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) &&
            !(pfd.revents & POLLIN)) {
            log_line("net: listener poll revents=%x", (unsigned)pfd.revents);
            reopen_listener("poll revents");
            continue;
        }
        if (pr == 0) {
            // Idle tick: let buffered log lines reach the SD card.
            log_flush();
            if (!listener_alive()) {
                log_line("net: listener disappeared during idle -> reopening");
                reopen_listener("listener missing");
                continue;
            }
            now = svcGetSystemTick();
            idle_ms = (now - last_activity) / ticks_per_ms;
            if (!upstream_closed && idle_ms >= 10000) {
                httpc_shutdown();
                upstream_closed = true;
                log_line("idle: no requests for %llums, closed upstream connections",
                         (unsigned long long)idle_ms);
            }
            if (!quiet_idle) {
                if (g_pm_ready) {
                    u64 pid = 0, title = 0;
                    int st = app_is_crunchyroll(&pid, &title);
                    if (st == 1) {
                        if (!app_logged) {
                            app_logged = true;
                            log_line("idle: app running (pid=%llu title=%016llx)",
                                     (unsigned long long)pid, (unsigned long long)title);
                        }
                        if (idle_ms >= 30000) {
                            quiet_idle = true;
                            log_line("idle: no requests for %llums (app running title=%016llx) -> quiet idle",
                                     (unsigned long long)idle_ms, (unsigned long long)title);
                        } else if (idle_ms >= 2000 &&
                                   ticks_to_ms(svcGetSystemTick() - g_last_hls_tick) >= 20000) {
                            // Warm one show's metadata while the app sits idle,
                            // so opening it later resolves from cache instead of
                            // stalling on cold upstream lookups. The app sends
                            // keepalive requests every few seconds, which reset
                            // the idle timer, so this must fire on the first
                            // 3 s poll tick (idle_ms ~3 s), not at 4 s+. Paused
                            // while playback is serving HLS segments. Re-arms the
                            // upstream idle-close timer because a prewarm requests.
                            if (provider_prewarm_step()) upstream_closed = false;
                        }
                    } else if (st == 0) {
                        httpc_shutdown();
                        upstream_closed = true;
                        hls_bridge_free_all();
                        quiet_idle = true;
                        log_line("idle: app not running (pid=%llu title=%016llx) -> deep idle",
                                 (unsigned long long)pid, (unsigned long long)title);
                    } else {
                        g_pm_ready = false;
                        log_line("idle: pm app query failed -> app watch off");
                    }
                } else if (idle_ms >= 30000) {
                    quiet_idle = true;
                    log_line("idle: no requests for %llums -> quiet idle",
                             (unsigned long long)idle_ms);
                }
            }
            continue;
        }

        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(g_listen_fd, (struct sockaddr *)&peer, &plen);
        if (fd < 0) {
            int e = errno;
            if (e == EINTR || e == EAGAIN || e == EWOULDBLOCK || e == ECONNABORTED) continue;
            log_line("net: accept failed errno=%d", e);
            reopen_listener("accept failed");
            continue;
        }
        // Any request wakes the server and starts a fresh activity window.
        quiet_idle = false;
        upstream_closed = false;
        app_logged = false;
        last_activity = svcGetSystemTick();
        set_blocking(fd);
        // Send response segments as they are written instead of coalescing
        // behind an acknowledgement; on a loopback connection that ack can be
        // delayed by well over 100 ms.
        if (g_opt.nodelay) {
            int one = 1;
            if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
                static bool nodelay_warned = false;
                if (!nodelay_warned) {
                    nodelay_warned = true;
                    log_line("net: TCP_NODELAY failed errno=%d (continuing without it)", errno);
                }
            }
        }
        char ip[32] = "?";
        char *ipstr = inet_ntoa(peer.sin_addr);
        if (ipstr) snprintf(ip, sizeof(ip), "%s", ipstr);
        handle_request(fd, ip);
        close(fd);
        last_activity = svcGetSystemTick();
    }
    while (1) svcSleepThread(1000000000LL);
    return 0;
}
