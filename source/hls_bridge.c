#include "hls_bridge.h"
#include "provider.h"
#include "httpc.h"
#include "tsremux.h"
#include "subs.h"
#include "cache.h"
#include "plog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_VARIANTS 8
#define MAX_SEGS 4096
#define MAX_SESSIONS 3

typedef struct {
    char token[12];      // "v0", "a0"
    int kind;            // 0 video, 1 audio
    char group[48];      // audio group id for audio variants
    char *url;           // upstream media playlist URL
    char *playlist;      // rewritten playlist cache
    time_t playlist_ts;
    char **seg_urls;
    double *seg_durs;
    int nsegs;
    int seg_cap;
    int seq_first_done;
    TsTrack track;
    int init_ready;
    uint8_t *init_data;
    size_t init_len;
    uint8_t *first_frag;   // remuxed segment 0 produced while building init
    size_t first_frag_len;
    char mirrors[6][64];   // distinct upstream CDN hosts seen in the playlist
    int nmirrors;
} HlsVariant;

struct HlsSession {
    int used;
    char eid[256];
    KrussInfo info;
    char *show_slug;
    int number;
    char *master_url;
    char *master_text;
    time_t master_ts;
    HlsVariant variants[MAX_VARIANTS];
    int nvariants;
    char audio_group[48];
    int has_audio_group;
    char *sub_original_url;
    char *ass_body;
    size_t ass_len;
    time_t last_used;
};

static HlsSession g_sessions[MAX_SESSIONS];
static char g_public_base[128] = "http://127.0.0.1:8000";

void hls_bridge_init(const char *public_base_url) {
    if (public_base_url && *public_base_url)
        snprintf(g_public_base, sizeof(g_public_base), "%s", public_base_url);
}

static void variant_free(HlsVariant *v) {
    free(v->url);
    free(v->playlist);
    for (int i = 0; i < v->nsegs; i++) free(v->seg_urls[i]);
    free(v->seg_urls);
    free(v->seg_durs);
    free(v->init_data);
    free(v->first_frag);
    memset(v, 0, sizeof(*v));
}

static void session_free(HlsSession *s) {
    if (!s || !s->used) return;
    kruss_info_free(&s->info);
    free(s->show_slug);
    free(s->master_url);
    free(s->master_text);
    for (int i = 0; i < s->nvariants; i++) variant_free(&s->variants[i]);
    free(s->sub_original_url);
    free(s->ass_body);
    memset(s, 0, sizeof(*s));
}

void hls_bridge_free_all(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) session_free(&g_sessions[i]);
}

// ---------------------------------------------------------------- URL helpers
static int parse_authority(const char *url, char *scheme, size_t scap, char *host, size_t hcap) {
    scheme[0] = host[0] = '\0';
    const char *p = strstr(url, "://");
    if (!p) return -1;
    snprintf(scheme, scap, "%.*s", (int)(p - url), url);
    p += 3;
    const char *e = p;
    while (*e && *e != '/' && *e != '?' && *e != '#') e++;
    snprintf(host, hcap, "%.*s", (int)(e - p), p);
    return 0;
}

static char *resolve_url(const char *base, const char *ref) {
    if (!ref || !*ref) return str_dup("");
    if (str_starts_with(ref, "http://") || str_starts_with(ref, "https://")) return str_dup(ref);
    char scheme[16], host[256];
    if (parse_authority(base, scheme, sizeof(scheme), host, sizeof(host)) != 0) return str_dup(ref);
    char out[2048];
    if (str_starts_with(ref, "//")) {
        snprintf(out, sizeof(out), "%s:%s", scheme, ref);
        return str_dup(out);
    }
    if (ref[0] == '/') {
        snprintf(out, sizeof(out), "%s://%s%s", scheme, host, ref);
        return str_dup(out);
    }
    // Relative path: join with base directory.
    const char *q = strchr(base, '?');
    size_t blen = q ? (size_t)(q - base) : strlen(base);
    const char *last = NULL;
    for (size_t i = 0; i < blen; i++) if (base[i] == '/') last = base + i;
    if (!last) return str_dup(ref);
    size_t dir_len = (size_t)(last - base + 1);
    if (dir_len >= sizeof(out) - strlen(ref) - 1) return str_dup(ref);
    // Handle leading "./"
    while (ref[0] == '.' && ref[1] == '/') ref += 2;
    memcpy(out, base, dir_len);
    strcpy(out + dir_len, ref);
    return str_dup(out);
}

// URL mirror helpers: the KAA/Krussdomi CDN rotates segment requests across
// several interchangeable st1.* hosts that serve identical paths. If one host
// stalls, retrying the same path on the other hosts avoids multi-second freezes.
static int url_host_is(const char *url, const char *host) {
    char scheme[16], h[256];
    if (!host || !*host) return 0;
    if (parse_authority(url, scheme, sizeof(scheme), h, sizeof(h)) != 0) return 0;
    return str_ieq(h, host);
}

static char *url_with_host(const char *url, const char *host) {
    char scheme[16], oldh[256];
    if (parse_authority(url, scheme, sizeof(scheme), oldh, sizeof(oldh)) != 0) return str_dup(url);
    const char *p = strstr(url, "://");
    if (!p) return str_dup(url);
    const char *hp = p + 3;
    const char *he = hp;
    while (*he && *he != '/' && *he != '?' && *he != '#') he++;
    StrBuf sb; sb_init(&sb);
    sb_append(&sb, url, (size_t)(hp - url));
    sb_puts(&sb, host);
    sb_puts(&sb, he);
    return sb.buf ? sb.buf : str_dup(url);
}

static void variant_add_mirror(HlsVariant *v, const char *url) {
    char scheme[16], host[256];
    if (!v || !url || v->nmirrors >= (int)(sizeof(v->mirrors) / sizeof(v->mirrors[0]))) return;
    if (parse_authority(url, scheme, sizeof(scheme), host, sizeof(host)) != 0) return;
    if (!host[0]) return;
    for (int i = 0; i < v->nmirrors; i++)
        if (str_ieq(v->mirrors[i], host)) return;
    snprintf(v->mirrors[v->nmirrors], sizeof(v->mirrors[0]), "%s", host);
    v->nmirrors++;
}

// ---------------------------------------------------------------- headers
static const char *HLS_REF = "https://krussdomi.com/";
static const char *HLS_ORIGIN = "https://krussdomi.com";

static int fetch_with_headers(const char *url, const char *referer, const char *origin,
                              long timeout, HttpResponse *r) {
    const char *hdrs[8];
    int n = 0;
    char rh[512], oh[256];
    if (referer && *referer) { snprintf(rh, sizeof(rh), "Referer: %s", referer); hdrs[n++] = rh; }
    if (origin && *origin) { snprintf(oh, sizeof(oh), "Origin: %s", origin); hdrs[n++] = oh; }
    hdrs[n++] = "Accept: */*";
    return http_request("GET", url, hdrs, n, NULL, 0, timeout, r);
}

// Fetch a segment with mirror-host failover and bounded per-attempt timeouts.
// Audio segments are tiny, so a short timeout is safe; video gets a little more.
static int fetch_variant_seg(HlsVariant *v, int idx, HttpResponse *r) {
    if (!v || idx < 0 || idx >= v->nsegs) return -1;
    const char *orig = v->seg_urls[idx];
    long first_timeout = (v->kind == 1) ? 4 : 8;
    int attempts = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int mi = -1; mi < v->nmirrors; mi++) {
            if (pass == 0 && mi >= 0) continue;       // pass 0 tries only the playlist URL
            if (pass == 1 && mi < 0) continue;        // pass 1 tries the alternate mirrors
            const char *host = mi >= 0 ? v->mirrors[mi] : NULL;
            if (host && url_host_is(orig, host)) continue;
            char *url = host ? url_with_host(orig, host) : str_dup(orig);
            if (!url || !*url) { free(url); continue; }
            attempts++;
            long tmo = (attempts >= 2) ? 12 : first_timeout;
            int rc = fetch_with_headers(url, HLS_REF, HLS_ORIGIN, tmo, r);
            if (rc == 0 && r->status == 200) {
                if (attempts > 1) plog("hls: %s seg-%d mirror ok (%s, attempt=%d)", v->token, idx, host ? host : "primary", attempts);
                free(url);
                return 0;
            }
            plog("hls: %s seg-%d fetch failed attempt=%d rc=%d status=%ld url=%s", v->token, idx, attempts, rc, r->status, url);
            http_response_free(r);
            free(url);
        }
    }
    return -1;
}

// ---------------------------------------------------------------- session
int hls_session_has_sub(HlsSession *s) {
    return s && s->sub_original_url && s->sub_original_url[0];
}

static HlsSession *session_find_or_alloc(const char *eid) {
    time_t now = time(NULL);
    HlsSession *oldest_used = NULL;
    HlsSession *free_slot = NULL;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].used && strcmp(g_sessions[i].eid, eid) == 0) {
            g_sessions[i].last_used = now;
            return &g_sessions[i];
        }
        if (g_sessions[i].used) {
            if (!oldest_used || g_sessions[i].last_used < oldest_used->last_used)
                oldest_used = &g_sessions[i];
        } else if (!free_slot) {
            free_slot = &g_sessions[i];
        }
    }
    // Prefer an unused slot; only evict the least-recently-used session when
    // all slots are full. (Previously a used slot could be selected as
    // "oldest" before a free slot, so starting episode 2 evicted episode 1's
    // session while the player was still finishing the last segment.)
    HlsSession *slot = free_slot ? free_slot : oldest_used;
    if (slot && slot->used) session_free(slot);
    return slot;
}

HlsSession *hls_get_session(const char *eid) {
    if (!eid || !*eid) return NULL;
    HlsSession *existing = NULL;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].used && strcmp(g_sessions[i].eid, eid) == 0) {
            existing = &g_sessions[i];
            break;
        }
    }
    if (existing) { existing->last_used = time(NULL); return existing; }

    KrussInfo info; memset(&info, 0, sizeof(info));
    char *show_slug = NULL; int number = 0;
    int rc = provider_play_by_eid(eid, &info, &show_slug, &number);
    if (rc != 0) {
        plog("hls: provider_play(%s) failed rc=%d", eid, rc);
        kruss_info_free(&info); free(show_slug);
        return NULL;
    }
    HlsSession *s = session_find_or_alloc(eid);
    if (!s) { kruss_info_free(&info); free(show_slug); return NULL; }
    memset(s, 0, sizeof(*s));
    s->used = 1;
    snprintf(s->eid, sizeof(s->eid), "%s", eid);
    s->info = info;
    s->show_slug = show_slug;
    s->number = number;
    s->master_url = info.manifest_url; info.manifest_url = NULL;
    s->last_used = time(NULL);
    const KaaSubtitle *sub = kruss_pick_english(&s->info);
    if (sub && sub->url) s->sub_original_url = str_dup(sub->url);
    plog("hls: session %s show=%s ep=%d manifest=%s en_sub=%d",
         eid, s->show_slug ? s->show_slug : "?", number,
         s->master_url ? s->master_url : "?", s->sub_original_url ? 1 : 0);
    return s;
}

// ---------------------------------------------------------------- attribute helpers
// Find attr="value" in an HLS attribute list; copies value into out.
static int hls_attr(const char *line, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    const char *p = line;
    while ((p = strstr(p, name)) != NULL) {
        if ((p == line || p[-1] == ',' || p[-1] == ':' || p[-1] == ' ') && p[nl] == '=') {
            const char *v = p + nl + 1;
            const char *e = NULL;
            if (*v == '"') { v++; e = strchr(v, '"'); }
            else { e = strchr(v, ','); if (!e) e = v + strlen(v); }
            if (!e) return 0;
            snprintf(out, cap, "%.*s", (int)(e - v), v);
            return 1;
        }
        p += nl;
    }
    return 0;
}

static char *replace_uri_attr(const char *line, const char *new_uri) {
    const char *p = strstr(line, "URI=\"");
    if (!p) return str_dup(line);
    const char *v = p + 5;
    const char *e = strchr(v, '"');
    if (!e) return str_dup(line);
    StrBuf sb; sb_init(&sb);
    sb_append(&sb, line, (size_t)(p - line));
    sb_puts(&sb, "URI=\"");
    sb_puts(&sb, new_uri);
    sb_putc(&sb, '"');
    sb_puts(&sb, e + 1);
    if (!sb.buf) return str_dup(line);
    return sb.buf;
}

static HlsVariant *find_variant_token(HlsSession *s, const char *token) {
    for (int i = 0; i < s->nvariants; i++)
        if (strcmp(s->variants[i].token, token) == 0) return &s->variants[i];
    return NULL;
}

static HlsVariant *variant_add(HlsSession *s, int kind, const char *url, const char *group) {
    if (s->nvariants >= MAX_VARIANTS) return NULL;
    int idx = 0;
    for (int k = 0; k < s->nvariants; k++)
        if (s->variants[k].kind == kind) idx++;
    HlsVariant *v = &s->variants[s->nvariants++];
    memset(v, 0, sizeof(*v));
    v->kind = kind;
    snprintf(v->token, sizeof(v->token), "%c%d", kind == 0 ? 'v' : 'a', idx);
    v->url = str_dup(url);
    if (group) snprintf(v->group, sizeof(v->group), "%s", group);
    return v;
}

// ---------------------------------------------------------------- master playlist
// The KAA/Krussdomi master usually carries both Japanese and English audio
// renditions. The client ignores DEFAULT=YES and tends to pick the English
// rendition when the console/app language is English, so select the one
// matching the requested episode variant ourselves: sub -> Japanese, dub -> English.
static int eid_wants_english_audio(const char *eid) {
    const char *p = eid ? eid : "";
    int dots = 0;
    for (; *p; p++) {
        if (*p == '.') {
            dots++;
            if (dots == 3) return strncmp(p + 1, "dub", 3) == 0 &&
                                  (p[4] == '.' || p[4] == '\0');
        }
    }
    return 0;
}

static int audio_line_matches_lang(const char *ln, int want_english) {
    char lang[32] = "", name[96] = "";
    hls_attr(ln, "LANGUAGE", lang, sizeof(lang));
    hls_attr(ln, "NAME", name, sizeof(name));
    if (want_english) {
        return str_ieq(lang, "eng") || str_ieq(lang, "en") ||
               str_ieq(lang, "english") || str_ieq(name, "english") ||
               str_starts_with(lang, "en-");
    }
    return str_ieq(lang, "jpn") || str_ieq(lang, "ja") ||
           str_ieq(lang, "japanese") || str_ieq(name, "japanese") ||
           str_starts_with(lang, "ja-");
}

static int build_master(HlsSession *s) {
    time_t now = time(NULL);
    if (s->master_text && now - s->master_ts < 300) return 0;

    char mkey[512];
    snprintf(mkey, sizeof(mkey), "hlsm:%.490s", s->master_url);
    char *text = NULL;
    size_t len = 0;
    if (!cache_get(mkey, &text, &len)) {
        HttpResponse r;
        if (fetch_with_headers(s->master_url, HLS_REF, HLS_ORIGIN, 25, &r) != 0 || r.status != 200) {
            plog("hls: master fetch failed status=%ld rc=%d url=%s", r.status, r.curl_code, s->master_url);
            http_response_free(&r);
            return -1;
        }
        text = r.data; len = r.len; r.data = NULL;
        http_response_free(&r);
        if (!text) return -1;
        cache_put(mkey, text, len, 600);
    }
    // Reset variants (tokens are deterministic).
    for (int i = 0; i < s->nvariants; i++) variant_free(&s->variants[i]);
    s->nvariants = 0;
    s->has_audio_group = 0;
    s->audio_group[0] = '\0';

    StrBuf out; sb_init(&out);
    sb_puts(&out, "#EXTM3U\n");
    size_t pos = 0;
    // We need to know audio group before rewriting STREAM-INF; scan media lines first.
    int audio_idx = 0;
    int temp_pos = 0;
    // Build a list of lines
    typedef struct { char *line; size_t len; } Line;
    Line *lines = NULL; int nlines = 0, lcap = 0;
    while (pos <= len) {
        size_t e = pos;
        while (e < len && text[e] != '\n' && text[e] != '\r') e++;
        size_t ll = e - pos;
        if (nlines == lcap) {
            lcap = lcap ? lcap * 2 : 64;
            lines = (Line *)realloc(lines, (size_t)lcap * sizeof(Line));
        }
        lines[nlines].line = str_dup_len(text + pos, ll);
        lines[nlines].len = ll;
        nlines++;
        if (e >= len) break;
        if (text[e] == '\r' && e + 1 < len && text[e + 1] == '\n') pos = e + 2;
        else pos = e + 1;
    }
    int have_audio = 0;
    char audio_group_id[48] = "";
    int want_english = eid_wants_english_audio(s->eid);
    int chosen_audio = -1, first_audio = -1;
    for (int i = 0; i < nlines; i++) {
        const char *ln = lines[i].line;
        if (!str_starts_with(ln, "#EXT-X-MEDIA:")) continue;
        char typ[32] = "", uri[1024] = "";
        hls_attr(ln, "TYPE", typ, sizeof(typ));
        if (!str_ieq(typ, "AUDIO")) continue;
        if (!hls_attr(ln, "URI", uri, sizeof(uri)) || !uri[0]) continue;
        if (first_audio < 0) first_audio = i;
        if (chosen_audio < 0 && audio_line_matches_lang(ln, want_english)) chosen_audio = i;
    }
    if (chosen_audio < 0) chosen_audio = first_audio;

    // Also expose only ONE video variant. KAA variants are not segment-aligned
    // (the same segment index has different timestamps in 1080p/720p/360p), so
    // adaptive switching makes video jump / speed up and drift out of sync with
    // audio. Pick the highest-resolution variant (tie-break: bandwidth).
    int chosen_video = -1;
    long best_pixels = -1, best_bw = -1;
    for (int i = 0; i < nlines; i++) {
        const char *ln = lines[i].line;
        if (!str_starts_with(ln, "#EXT-X-STREAM-INF:")) continue;
        int j = i + 1;
        while (j < nlines && (!lines[j].line[0] || lines[j].line[0] == '#')) j++;
        if (j >= nlines) break;
        char res[64] = "";
        long bw = 0, pixels = 0;
        hls_attr(ln, "BANDWIDTH", res, sizeof(res));
        if (res[0]) bw = atol(res);
        if (hls_attr(ln, "RESOLUTION", res, sizeof(res))) {
            long w = 0, h = 0;
            if (sscanf(res, "%ldx%ld", &w, &h) == 2 && w > 0 && h > 0) pixels = w * h;
        }
        if (pixels > best_pixels || (pixels == best_pixels && bw > best_bw)) {
            best_pixels = pixels; best_bw = bw; chosen_video = i;
        }
        i = j;
    }
    for (int i = 0; i < nlines; i++) {
        const char *ln = lines[i].line;
        if (str_starts_with(ln, "#EXT-X-MEDIA:")) {
            char typ[32] = "";
            hls_attr(ln, "TYPE", typ, sizeof(typ));
            if (str_ieq(typ, "AUDIO")) {
                if (i != chosen_audio) continue; // keep only the selected language
                char uri[1024] = "";
                char grp[48] = "";
                if (hls_attr(ln, "GROUP-ID", grp, sizeof(grp))) {
                    if (!have_audio) snprintf(s->audio_group, sizeof(s->audio_group), "%s", grp);
                    hls_attr(ln, "URI", uri, sizeof(uri));
                    if (uri[0]) {
                        char *abs = resolve_url(s->master_url, uri);
                        HlsVariant *v = variant_add(s, 1, abs, grp);
                        free(abs);
                        if (v) {
                            if (!have_audio) {
                                snprintf(audio_group_id, sizeof(audio_group_id), "%s", grp);
                                s->has_audio_group = 1;
                                have_audio = 1;
                            }
                            char local[512];
                            snprintf(local, sizeof(local), "%s/hls/%s/a/%s.m3u8",
                                     g_public_base, s->eid, v->token);
                            char aug[2048];
                            snprintf(aug, sizeof(aug), "%s%s%s", ln,
                                     strstr(ln, "DEFAULT=") ? "" : ",DEFAULT=YES",
                                     strstr(ln, "AUTOSELECT=") ? "" : ",AUTOSELECT=YES");
                            char *newline = replace_uri_attr(aug, local);
                            sb_puts(&out, newline);
                            sb_putc(&out, '\n');
                            free(newline);
                            (void)audio_idx;
                            continue;
                        }
                    }
                }
            }
            // Drop non-audio renditions (e.g. subtitles).
            continue;
        }
        if (str_starts_with(ln, "#EXT-X-STREAM-INF:")) {
            // next URI line belongs to this stream
            int j = i + 1;
            while (j < nlines && (!lines[j].line[0] || lines[j].line[0] == '#')) j++;
            if (j >= nlines) break;
            if (i != chosen_video) { i = j; continue; }
            char *abs = resolve_url(s->master_url, lines[j].line);
            HlsVariant *v = variant_add(s, 0, abs, audio_group_id);
            free(abs);
            if (v) {
                // Ensure AUDIO attribute references existing group
                if (s->has_audio_group && !strstr(ln, "AUDIO=")) {
                    sb_printf(&out, "%s,AUDIO=\"%s\"\n", ln, audio_group_id);
                } else {
                    sb_printf(&out, "%s\n", ln);
                }
                char local[512];
                snprintf(local, sizeof(local), "%s/hls/%s/v/%s.m3u8",
                         g_public_base, s->eid, v->token);
                sb_printf(&out, "%s\n", local);
            }
            i = j;
            continue;
        }
        if (str_starts_with(ln, "#EXT-X-MEDIA:")) continue;
        // Keep global tags (#EXTM3U, #EXT-X-VERSION, #EXT-X-INDEPENDENT-SEGMENTS) once.
        if (str_starts_with(ln, "#EXTM3U")) continue;
        if (str_starts_with(ln, "#EXT-X-VERSION")) {
            if (s->nvariants == 0) sb_printf(&out, "%s\n", ln);
            continue;
        }
        if (str_starts_with(ln, "#EXT-X-INDEPENDENT-SEGMENTS")) {
            sb_printf(&out, "%s\n", ln);
            continue;
        }
        if (ln[0] == '#' || !ln[0]) continue;
        // Stray URI lines should be consumed above.
    }
    for (int i = 0; i < nlines; i++) free(lines[i].line);
    free(lines);
    free(text);

    // Ensure version tag present at top (Electra likes version >= 3).
    if (!strstr(out.buf ? out.buf : "", "#EXT-X-VERSION")) {
        // insert after #EXTM3U
        const char *rest = out.buf ? out.buf + 7 : "";
        StrBuf fixed; sb_init(&fixed);
        sb_puts(&fixed, "#EXTM3U\n#EXT-X-VERSION:7\n");
        if (*rest == '\n') rest++;
        sb_puts(&fixed, rest);
        sb_free(&out);
        out = fixed;
    }
    if (!out.buf) return -1;
    free(s->master_text);
    s->master_text = out.buf;
    s->master_ts = now;
    plog("hls: master rewritten (%d variants, audio_group=%s)\n%s",
         s->nvariants, s->has_audio_group ? s->audio_group : "-", s->master_text);
    return 0;
}

static int hls_handle_master(HlsSession *s, StrBuf *out, char *ctype, size_t ctype_cap, int *status) {
    if (build_master(s) != 0) { *status = 502; return -1; }
    sb_puts(out, s->master_text);
    snprintf(ctype, ctype_cap, "application/vnd.apple.mpegurl");
    *status = 200;
    return 0;
}

// ---------------------------------------------------------------- variant playlist
static int parse_variant_playlist(HlsSession *s, HlsVariant *v) {
    time_t now = time(NULL);
    if (v->playlist && now - v->playlist_ts < 120) return 0;
    char vkey[512];
    snprintf(vkey, sizeof(vkey), "hlsv:%.490s", v->url);
    char *text = NULL;
    size_t len = 0;
    if (!cache_get(vkey, &text, &len)) {
        HttpResponse r;
        if (fetch_with_headers(v->url, HLS_REF, HLS_ORIGIN, 25, &r) != 0 || r.status != 200) {
            plog("hls: variant fetch failed token=%s status=%ld rc=%d url=%s",
                 v->token, r.status, r.curl_code, v->url);
            http_response_free(&r);
            return -1;
        }
        text = r.data; len = r.len; r.data = NULL;
        http_response_free(&r);
        if (!text) return -1;
        cache_put(vkey, text, len, 600);
    }
    // Clear old segment list.
    for (int i = 0; i < v->nsegs; i++) free(v->seg_urls[i]);
    free(v->seg_urls); free(v->seg_durs);
    v->seg_urls = NULL; v->seg_durs = NULL; v->nsegs = 0; v->seg_cap = 0;
    v->nmirrors = 0;

    double pending_dur = 0.0;
    double max_dur = 0.0;
    size_t pos = 0;
    while (pos <= len) {
        size_t e = pos;
        while (e < len && text[e] != '\n' && text[e] != '\r') e++;
        char *line = str_dup_len(text + pos, e - pos);
        if (line[0] == '#') {
            if (str_starts_with(line, "#EXTINF:")) {
                pending_dur = atof(line + 8);
            }
        } else if (line[0]) {
            if (v->nsegs == v->seg_cap) {
                int nc = v->seg_cap ? v->seg_cap * 2 : 256;
                if (nc > MAX_SEGS) nc = MAX_SEGS;
                if (v->nsegs >= nc) { free(line); break; }
                char **nu = (char **)realloc(v->seg_urls, (size_t)nc * sizeof(char *));
                double *nd = (double *)realloc(v->seg_durs, (size_t)nc * sizeof(double));
                if (!nu || !nd) { free(line); break; }
                v->seg_urls = nu; v->seg_durs = nd; v->seg_cap = nc;
            }
            char *abs = resolve_url(v->url, line);
            v->seg_urls[v->nsegs] = abs;
            variant_add_mirror(v, abs);
            if (pending_dur <= 0) pending_dur = 6.0;
            v->seg_durs[v->nsegs] = pending_dur;
            if (pending_dur > max_dur) max_dur = pending_dur;
            v->nsegs++;
            pending_dur = 0.0;
        }
        free(line);
        if (e >= len) break;
        if (text[e] == '\r' && e + 1 < len && text[e + 1] == '\n') pos = e + 2;
        else pos = e + 1;
    }
    free(text);
    if (v->nsegs == 0) return -1;

    StrBuf pl; sb_init(&pl);
    sb_puts(&pl, "#EXTM3U\n#EXT-X-VERSION:7\n");
    sb_printf(&pl, "#EXT-X-TARGETDURATION:%d\n", (int)(max_dur + 0.999));
    sb_puts(&pl, "#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:VOD\n");
    sb_printf(&pl, "#EXT-X-MAP:URI=\"%s/hls/%s/%s/init.mp4\"\n",
              g_public_base, s->eid, v->token);
    for (int i = 0; i < v->nsegs; i++) {
        sb_printf(&pl, "#EXTINF:%.6f,\n", v->seg_durs[i]);
        sb_printf(&pl, "%s/hls/%s/%s/seg-%d.m4s\n", g_public_base, s->eid, v->token, i);
    }
    sb_puts(&pl, "#EXT-X-ENDLIST\n");
    free(v->playlist);
    v->playlist = pl.buf;
    v->playlist_ts = now;
    plog("hls: variant %s rewritten (%d segs, first=%s)", v->token, v->nsegs,
         v->nsegs ? v->seg_urls[0] : "-");
    return 0;
}

// ---------------------------------------------------------------- init / segments
static int ensure_init(HlsSession *s, HlsVariant *v) {
    if (v->init_ready) return 0;
    if (v->nsegs == 0 && parse_variant_playlist(s, v) != 0) return -1;
    HttpResponse r;
    if (fetch_variant_seg(v, 0, &r) != 0) {
        plog("hls: seg0 fetch failed token=%s url=%s", v->token, v->seg_urls[0]);
        return -1;
    }
    int rc = ts_track_init_from_segment(&v->track, v->kind, (const uint8_t *)r.data, r.len);
    if (rc != 0) {
        http_response_free(&r);
        plog("hls: ts_track_init failed token=%s kind=%d", v->token, v->kind);
        return -1;
    }
    v->init_data = ts_build_init(&v->track, &v->init_len);
    if (!v->init_data) { http_response_free(&r); return -1; }
    // Also remux segment 0 now (while we already have its TS bytes) so the player's
    // immediate seg-0.m4s request does not re-download/re-convert it.
    if (v->seq_first_done == 0) {
        size_t fg_len = 0;
        uint8_t *fg = ts_remux_segment_owned(&v->track, (uint8_t *)r.data, r.len, &fg_len);
        r.data = NULL;
        if (fg && fg_len) { v->first_frag = fg; v->first_frag_len = fg_len; v->seq_first_done = 1; }
        else free(fg);
    }
    http_response_free(&r);
    v->init_ready = 1;
    plog("hls: init %s kind=%d ts=%u %dx%d sr=%d ch=%d sps=%d pps=%d origin=%lld",
         v->token, v->track.kind, v->track.timescale, v->track.width, v->track.height,
         v->track.sample_rate, v->track.channels, v->track.sps_len, v->track.pps_len,
         (long long)v->track.origin_ticks);
    return 0;
}

static int remux_segment(HlsSession *s, HlsVariant *v, int index, StrBuf *out) {
    if (index < 0) return -1;
    if (v->nsegs == 0 && parse_variant_playlist(s, v) != 0) return -1;
    if (index >= v->nsegs) return -1;
    if (ensure_init(s, v) != 0) return -1;
    if (index == 0 && v->first_frag && v->first_frag_len) {
        plog("hls: %s seg-0 served from init cache (%zu bytes)", v->token, v->first_frag_len);
        out->buf = (char *)v->first_frag;
        out->len = v->first_frag_len;
        out->cap = v->first_frag_len + 1;
        v->first_frag = NULL;
        v->first_frag_len = 0;
        return 0;
    }
    HttpResponse r;
    if (fetch_variant_seg(v, index, &r) != 0) {
        plog("hls: seg fetch failed token=%s idx=%d url=%s", v->token, index, v->seg_urls[index]);
        return -1;
    }
    size_t on = 0;
    uint8_t *outb = ts_remux_segment_owned(&v->track, (uint8_t *)r.data, r.len, &on);
    r.data = NULL; // owned/freed by ts_remux_segment_owned
    http_response_free(&r);
    if (!outb || !on) { free(outb); return -1; }
    // Transfer ownership to out (HLS responses are built into a fresh StrBuf).
    free(out->buf);
    out->buf = (char *)outb;
    out->len = on;
    out->cap = on + 1;
    return 0;
}

// ---------------------------------------------------------------- subtitles
static int build_ass(HlsSession *s) {
    if (s->ass_body) return 0;
    if (!s->sub_original_url) return -1;
    char key[512];
    snprintf(key, sizeof(key), "subtxt:%.480s", s->sub_original_url);
    char *text = NULL; size_t tlen = 0;
    if (!cache_get(key, &text, &tlen)) {
        HttpResponse r;
        if (fetch_with_headers(s->sub_original_url, HLS_REF, HLS_ORIGIN, 25, &r) != 0 || r.status != 200) {
            plog("hls: sub fetch failed status=%ld rc=%d url=%s", r.status, r.curl_code, s->sub_original_url);
            http_response_free(&r);
            return -1;
        }
        text = r.data; tlen = r.len; r.data = NULL;
        http_response_free(&r);
        if (!text) return -1;
        cache_put(key, text, tlen, 3600);
    }
    char *ass = NULL;
    if (looks_like_ass(text, tlen)) {
        ass = str_dup_len(text, tlen);
    } else {
        ass = vtt_to_ass(text, tlen);
    }
    free(text);
    if (!ass) return -1;
    s->ass_body = ass;
    s->ass_len = strlen(ass);
    plog("hls: ASS for %s built (%zu bytes, source=%s)", s->eid, s->ass_len, s->sub_original_url);
    return 0;
}

// ---------------------------------------------------------------- route dispatch
int hls_handle(HlsSession *s, const char *rest, StrBuf *out,
               char *ctype, size_t ctype_cap, int *status) {
    if (!s || !rest) { *status = 404; return -1; }
    if (strcmp(rest, "master.m3u8") == 0) {
        return hls_handle_master(s, out, ctype, ctype_cap, status);
    }
    if (strcmp(rest, "sub.ass") == 0) {
        if (build_ass(s) != 0) { *status = 404; return -1; }
        sb_append(out, s->ass_body, s->ass_len);
        snprintf(ctype, ctype_cap, "text/x-ssa; charset=utf-8");
        *status = 200;
        return 0;
    }
    if (str_starts_with(rest, "v/") || str_starts_with(rest, "a/")) {
        int kind = rest[0] == 'v' ? 0 : 1;
        const char *file = rest + 2;
        char tok[16];
        size_t tl = 0;
        while (file[tl] && file[tl] != '.' && tl < sizeof(tok) - 1) { tok[tl] = file[tl]; tl++; }
        tok[tl] = '\0';
        if (strcmp(file + tl, ".m3u8") != 0) { *status = 404; return -1; }
        HlsVariant *v = find_variant_token(s, tok);
        if (!v || v->kind != kind) { *status = 404; return -1; }
        if (parse_variant_playlist(s, v) != 0) { *status = 502; return -1; }
        sb_puts(out, v->playlist);
        snprintf(ctype, ctype_cap, "application/vnd.apple.mpegurl");
        *status = 200;
        return 0;
    }
    // {token}/init.mp4 or {token}/seg-N.m4s
    const char *slash = strchr(rest, '/');
    if (slash) {
        char tok[16];
        size_t tl = (size_t)(slash - rest);
        if (tl >= sizeof(tok)) tl = sizeof(tok) - 1;
        memcpy(tok, rest, tl); tok[tl] = '\0';
        const char *file = slash + 1;
        HlsVariant *v = find_variant_token(s, tok);
        if (!v) { *status = 404; return -1; }
        if (strcmp(file, "init.mp4") == 0) {
            if (ensure_init(s, v) != 0) { *status = 502; return -1; }
            sb_append(out, (const char *)v->init_data, v->init_len);
            snprintf(ctype, ctype_cap, "video/mp4");
            *status = 200;
            return 0;
        }
        if (str_starts_with(file, "seg-")) {
            int idx = atoi(file + 4);
            if (remux_segment(s, v, idx, out) != 0) { *status = 502; return -1; }
            snprintf(ctype, ctype_cap, "video/mp4");
            *status = 200;
            return 0;
        }
    }
    *status = 404;
    return -1;
}
