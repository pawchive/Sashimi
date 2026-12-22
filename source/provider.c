#include "provider.h"
#include "httpc.h"
#include "cache.h"
#include "json.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *AL_BASE = "https://graphql.anilist.co";
static const char *KRUSS_HLS = "https://hls.krussdomi.com/manifest";

static const char *AL_LIST_FIELDS =
    "id title{romaji english native} coverImage{large extraLarge} bannerImage "
    "format season seasonYear episodes duration status isAdult genres "
    "startDate{year month day} studios(isMain:true){nodes{name isAnimationStudio}} "
    "nextAiringEpisode{episode airingAt}";

static const char *AL_FULL_FIELDS =
    "id title{romaji english native} description(asHtml:false) "
    "coverImage{large extraLarge} bannerImage format season seasonYear episodes duration "
    "status isAdult genres startDate{year month day} synonyms "
    "studios(isMain:true){nodes{name isAnimationStudio}} "
    "nextAiringEpisode{episode airingAt}";

void provider_init(void) {
    // curl is initialized lazily on the first request; the SD cache needs its dir.
    cache_init();
}

static int parse_cached_json(Arena *arena, const char *key, JVal **out_root) {
    char *raw = NULL; size_t rlen = 0;
    if (!cache_get(key, &raw, &rlen)) return 0;
    JVal *root = json_parse(arena, raw, rlen);
    free(raw);
    if (!root) return 0;
    *out_root = root;
    return 1;
}

// ---------------------------------------------------------------- MediaInfo
void media_free(MediaInfo *m) {
    if (!m) return;
    free(m->title_en); free(m->title_romaji); free(m->title_native);
    free(m->cover_large); free(m->cover_xl); free(m->banner);
    free(m->description); free(m->format); free(m->status); free(m->season);
    for (int i = 0; i < m->ngenres; i++) free(m->genres[i]);
    free(m->studio);
    free(m);
}

MediaInfo *media_copy(const MediaInfo *s) {
    if (!s) return NULL;
    MediaInfo *m = (MediaInfo *)calloc(1, sizeof(MediaInfo));
    if (!m) return NULL;
    m->id = s->id;
    m->title_en = s->title_en ? str_dup(s->title_en) : NULL;
    m->title_romaji = s->title_romaji ? str_dup(s->title_romaji) : NULL;
    m->title_native = s->title_native ? str_dup(s->title_native) : NULL;
    m->cover_large = s->cover_large ? str_dup(s->cover_large) : NULL;
    m->cover_xl = s->cover_xl ? str_dup(s->cover_xl) : NULL;
    m->banner = s->banner ? str_dup(s->banner) : NULL;
    m->description = str_dup(s->description ? s->description : "");
    m->format = str_dup(s->format ? s->format : "");
    m->status = str_dup(s->status ? s->status : "");
    m->season = str_dup(s->season ? s->season : "");
    m->episodes = s->episodes;
    m->duration = s->duration;
    m->season_year = s->season_year;
    m->is_adult = s->is_adult;
    m->start_y = s->start_y; m->start_m = s->start_m; m->start_d = s->start_d;
    m->ngenres = s->ngenres > 8 ? 8 : s->ngenres;
    for (int i = 0; i < m->ngenres; i++) m->genres[i] = str_dup(s->genres[i]);
    m->studio = s->studio ? str_dup(s->studio) : NULL;
    return m;
}

const char *media_pick_title(const MediaInfo *m, int which) {
    if (!m) return "";
    if (which == 0) return m->title_en && *m->title_en ? m->title_en :
                          (m->title_romaji && *m->title_romaji ? m->title_romaji : (m->title_native ? m->title_native : "Unknown"));
    if (which == 1) return m->title_romaji && *m->title_romaji ? m->title_romaji : media_pick_title(m, 0);
    return m->title_native && *m->title_native ? m->title_native : media_pick_title(m, 0);
}

const char *media_title(const MediaInfo *m) { return media_pick_title(m, 0); }

static MediaInfo *parse_media(const JVal *o) {
    if (!o || o->type != J_OBJ) return NULL;
    MediaInfo *m = (MediaInfo *)calloc(1, sizeof(MediaInfo));
    if (!m) return NULL;
    m->id = (int)jint(jobj_get(o, "id"), 0);
    const JVal *t = jobj_get(o, "title");
    m->title_en = str_dup(jstr(jobj_get(t, "english"), ""));
    m->title_romaji = str_dup(jstr(jobj_get(t, "romaji"), ""));
    m->title_native = str_dup(jstr(jobj_get(t, "native"), ""));
    const JVal *ci = jobj_get(o, "coverImage");
    m->cover_large = str_dup(jstr(jobj_get(ci, "large"), ""));
    m->cover_xl = str_dup(jstr(jobj_get(ci, "extraLarge"), ""));
    if (!m->cover_xl[0] && m->cover_large[0]) { free(m->cover_xl); m->cover_xl = str_dup(m->cover_large); }
    if (!m->cover_large[0] && m->cover_xl[0]) { free(m->cover_large); m->cover_large = str_dup(m->cover_xl); }
    m->banner = str_dup(jstr(jobj_get(o, "bannerImage"), ""));
    if (!m->banner[0] && m->cover_xl[0]) { free(m->banner); m->banner = str_dup(m->cover_xl); }
    m->description = str_dup(jstr(jobj_get(o, "description"), ""));
    m->format = str_dup(jstr(jobj_get(o, "format"), ""));
    m->status = str_dup(jstr(jobj_get(o, "status"), ""));
    m->season = str_dup(jstr(jobj_get(o, "season"), ""));
    m->episodes = (int)jint(jobj_get(o, "episodes"), 0);
    m->duration = (int)jint(jobj_get(o, "duration"), 0);
    m->season_year = (int)jint(jobj_get(o, "seasonYear"), 0);
    m->is_adult = jbool(jobj_get(o, "isAdult"), 0);
    const JVal *sd = jobj_get(o, "startDate");
    m->start_y = (int)jint(jobj_get(sd, "year"), 0);
    m->start_m = (int)jint(jobj_get(sd, "month"), 0);
    m->start_d = (int)jint(jobj_get(sd, "day"), 0);
    const JVal *gen = jobj_get(o, "genres");
    for (int i = 0; gen && i < jlen(gen) && m->ngenres < 8; i++) {
        const char *g = jstr(jidx(gen, (size_t)i), NULL);
        if (g) m->genres[m->ngenres++] = str_dup(g);
    }
    const JVal *st = jobj_get(o, "studios");
    const JVal *nodes = jobj_get(st, "nodes");
    for (int i = 0; nodes && i < jlen(nodes); i++) {
        const JVal *n = jidx(nodes, (size_t)i);
        if (jbool(jobj_get(n, "isAnimationStudio"), 0) || !m->studio) {
            const char *nm = jstr(jobj_get(n, "name"), NULL);
            if (nm) { free(m->studio); m->studio = str_dup(nm); if (jbool(jobj_get(n, "isAnimationStudio"), 0)) break; }
        }
    }
    if (!m->studio) m->studio = str_dup("");
    if (!m->episodes && m->season_year == 0) {
        // fine; caller can handle unknown metadata
    }
    return m;
}

// ---------------------------------------------------------------- media cache
#define MEDIA_CACHE_N 160
typedef struct {
    int used;
    MediaInfo *m;
} MediaCacheSlot;
static MediaCacheSlot g_media_cache[MEDIA_CACHE_N];
static int g_media_cache_next = 0;

void media_cache_put(const MediaInfo *m) {
    if (!m || m->id <= 0) return;
    // update existing
    for (int i = 0; i < MEDIA_CACHE_N; i++) {
        if (g_media_cache[i].used && g_media_cache[i].m && g_media_cache[i].m->id == m->id) {
            // Keep existing full description if new one is empty.
            if (m->description && m->description[0] && (!g_media_cache[i].m->description || !g_media_cache[i].m->description[0])) {
                free(g_media_cache[i].m);
                g_media_cache[i].m = media_copy(m);
            }
            return;
        }
    }
    int slot = g_media_cache_next;
    g_media_cache_next = (g_media_cache_next + 1) % MEDIA_CACHE_N;
    if (g_media_cache[slot].used) media_free(g_media_cache[slot].m);
    g_media_cache[slot].used = 1;
    g_media_cache[slot].m = media_copy(m);
}

MediaInfo *media_cache_get(int id) {
    for (int i = 0; i < MEDIA_CACHE_N; i++) {
        if (g_media_cache[i].used && g_media_cache[i].m && g_media_cache[i].m->id == id)
            return media_copy(g_media_cache[i].m);
    }
    return NULL;
}

void media_list_free(MediaInfo **items, int count) {
    if (!items) return;
    for (int i = 0; i < count; i++) media_free(items[i]);
    free(items);
}

// ---------------------------------------------------------------- AniList GraphQL
static int anilist_call(const char *query, const char *vars_json, Arena *arena, JVal **out_root) {
    // Cache by query + variables. Collection/search/recommendation responses live 10 min,
    // full detail responses 60 min; the SD cache survives app restarts and reboots.
    StrBuf key; sb_init(&key);
    sb_puts(&key, "al:");
    sb_puts(&key, query);
    sb_putc(&key, '|');
    sb_puts(&key, vars_json ? vars_json : "{}");
    int ttl = strstr(query, "description(asHtml") ? 7200 : (strstr(query, "search:$search") ? 600 : 1800);
    if (key.buf) {
        JVal *cached = NULL;
        if (parse_cached_json(arena, key.buf, &cached)) {
            sb_free(&key);
            if (jobj_get(cached, "errors")) return -1;
            *out_root = cached;
            return 0;
        }
    }
    StrBuf body; sb_init(&body);
    sb_puts(&body, "{\"query\":");
    sb_json_str(&body, query);
    if (vars_json && *vars_json) {
        sb_puts(&body, ",\"variables\":");
        sb_puts(&body, vars_json);
    }
    sb_putc(&body, '}');
    HttpResponse r;
    int rc = http_post_json(AL_BASE, "https://anilist.co/", HTTPC_CHROME_UA, body.buf ? body.buf : "", 20, &r);
    sb_free(&body);
    if (rc != 0 || r.status != 200) {
        http_response_free(&r);
        if (key.buf) sb_free(&key);
        return -1;
    }
    if (key.buf && r.data && r.len) cache_put(key.buf, r.data, r.len, ttl);
    if (key.buf) sb_free(&key);
    JVal *root = json_parse(arena, r.data, r.len);
    http_response_free(&r);
    if (!root) return -1;
    if (jobj_get(root, "errors")) return -1;
    *out_root = root;
    return 0;
}

MediaInfo *anilist_fetch(int id, int full) {
    MediaInfo *cached = media_cache_get(id);
    if (cached && !full && cached->cover_large && cached->cover_large[0] && cached->title_en)
        return cached;
    if (cached && full && cached->description && cached->description[0]) return cached;
    media_free(cached);
    Arena a; arena_init(&a);
    char q[2048];
    snprintf(q, sizeof(q),
             "query($id:Int){Media(id:$id,type:ANIME){%s}}",
             full ? AL_FULL_FIELDS : AL_LIST_FIELDS);
    char vars[64];
    snprintf(vars, sizeof(vars), "{\"id\":%d}", id);
    JVal *root = NULL;
    MediaInfo *m = NULL;
    if (anilist_call(q, vars, &a, &root) == 0) {
        const JVal *mo = jobj_path(root, "data.Media");
        if (mo && mo->type == J_OBJ) {
            m = parse_media(mo);
            if (m) media_cache_put(m);
        }
    }
    arena_free(&a);
    return m;
}

static int parse_media_page(const JVal *root, MediaInfo ***out_items, int *out_count, int *out_total) {
    const JVal *page = jobj_path(root, "data.Page");
    if (!page) return -1;
    const JVal *media = jobj_get(page, "media");
    int n = media ? jlen(media) : 0;
    MediaInfo **arr = (MediaInfo **)calloc((size_t)(n > 0 ? n : 1), sizeof(MediaInfo *));
    if (!arr) return -1;
    int cnt = 0;
    for (int i = 0; i < n; i++) {
        MediaInfo *m = parse_media(jidx(media, (size_t)i));
        if (!m) continue;
        if (m->id > 0) media_cache_put(m);
        arr[cnt++] = m;
    }
    int total = (int)jint(jobj_path(page, "pageInfo.total"), cnt);
    *out_items = arr;
    *out_count = cnt;
    *out_total = total;
    return 0;
}

int anilist_search(const char *query, int page, int per_page,
                   MediaInfo ***out_items, int *out_count, int *out_total) {
    if (!query || !*query) return -1;
    char q[2048];
    snprintf(q, sizeof(q),
             "query($search:String,$page:Int,$perPage:Int){Page(page:$page,perPage:$perPage){"
             "pageInfo{total} media(search:$search,type:ANIME,sort:SEARCH_MATCH){%s}}}",
             AL_LIST_FIELDS);
    StrBuf vars; sb_init(&vars);
    sb_puts(&vars, "{\"search\":"); sb_json_str(&vars, query);
    sb_printf(&vars, ",\"page\":%d,\"perPage\":%d}", page, per_page);
    Arena a; arena_init(&a);
    JVal *root = NULL;
    int rc = anilist_call(q, vars.buf ? vars.buf : "{}", &a, &root);
    sb_free(&vars);
    int r = -1;
    if (rc == 0) r = parse_media_page(root, out_items, out_count, out_total);
    arena_free(&a);
    return r;
}

int anilist_collection(const char *sort, const char *status_filter, int page, int per_page,
                       MediaInfo ***out_items, int *out_count, int *out_total) {
    char q[2048];
    if (status_filter && *status_filter) {
        snprintf(q, sizeof(q),
                 "query($page:Int,$perPage:Int){Page(page:$page,perPage:$perPage){"
                 "pageInfo{total} media(type:ANIME,sort:[%s],status:%s){%s}}}",
                 sort, status_filter, AL_LIST_FIELDS);
    } else {
        snprintf(q, sizeof(q),
                 "query($page:Int,$perPage:Int){Page(page:$page,perPage:$perPage){"
                 "pageInfo{total} media(type:ANIME,sort:[%s]){%s}}}",
                 sort, AL_LIST_FIELDS);
    }
    char vars[64];
    snprintf(vars, sizeof(vars), "{\"page\":%d,\"perPage\":%d}", page, per_page);
    Arena a; arena_init(&a);
    JVal *root = NULL;
    int rc = anilist_call(q, vars, &a, &root);
    int r = -1;
    if (rc == 0) r = parse_media_page(root, out_items, out_count, out_total);
    arena_free(&a);
    return r;
}

int anilist_recommendations(int id, MediaInfo ***out_items, int *out_count) {
    char q[2048];
    snprintf(q, sizeof(q),
             "query($id:Int){Media(id:$id,type:ANIME){recommendations(sort:RATING_DESC,perPage:12){"
             "nodes{mediaRecommendation{%s}}}}}", AL_LIST_FIELDS);
    char vars[64];
    snprintf(vars, sizeof(vars), "{\"id\":%d}", id);
    Arena a; arena_init(&a);
    JVal *root = NULL;
    int rc = anilist_call(q, vars, &a, &root);
    if (rc != 0) { arena_free(&a); return -1; }
    const JVal *nodes = jobj_path(root, "data.Media.recommendations.nodes");
    int n = nodes ? jlen(nodes) : 0;
    MediaInfo **arr = (MediaInfo **)calloc((size_t)(n > 0 ? n : 1), sizeof(MediaInfo *));
    int cnt = 0;
    for (int i = 0; arr && i < n; i++) {
        const JVal *mr = jobj_path(jidx(nodes, (size_t)i), "mediaRecommendation");
        if (!mr || mr->type != J_OBJ) continue;
        MediaInfo *m = parse_media(mr);
        if (!m) continue;
        media_cache_put(m);
        arr[cnt++] = m;
    }
    arena_free(&a);
    *out_items = arr;
    *out_count = cnt;
    return arr ? 0 : -1;
}

// ---------------------------------------------------------------- KAA caches
#define SLUG_CACHE_N 128
typedef struct { int used; int aid; char *slug; } SlugCache;
static SlugCache g_slug_cache[SLUG_CACHE_N];
static int g_slug_next = 0;

static const char *slug_cache_get(int aid) {
    for (int i = 0; i < SLUG_CACHE_N; i++)
        if (g_slug_cache[i].used && g_slug_cache[i].aid == aid) return g_slug_cache[i].slug;
    return NULL;
}
static void slug_cache_put(int aid, const char *slug) {
    for (int i = 0; i < SLUG_CACHE_N; i++) {
        if (g_slug_cache[i].used && g_slug_cache[i].aid == aid) {
            if (!g_slug_cache[i].slug || strcmp(g_slug_cache[i].slug, slug) != 0) {
                free(g_slug_cache[i].slug);
                g_slug_cache[i].slug = str_dup(slug);
            }
            return;
        }
    }
    int s = g_slug_next; g_slug_next = (g_slug_next + 1) % SLUG_CACHE_N;
    free(g_slug_cache[s].slug);
    g_slug_cache[s].used = 1; g_slug_cache[s].aid = aid; g_slug_cache[s].slug = str_dup(slug);
}

#define EP_CACHE_N 12
typedef struct {
    int used;
    int aid;
    KaaEpisode *eps;
    int count;
    time_t ts;
} EpCache;
static EpCache g_ep_cache[EP_CACHE_N];
static int g_ep_next = 0;

void kaa_show_free(KaaShow *s) {
    if (!s) return;
    free(s->slug); free(s->title); free(s->title_en); free(s->title_original);
    free(s->watch_uri); free(s->poster); free(s->type); free(s->status);
    memset(s, 0, sizeof(*s));
}

void kaa_episodes_free(KaaEpisode *eps, int count) {
    if (!eps) return;
    for (int i = 0; i < count; i++) {
        free(eps[i].slug); free(eps[i].title);
    }
    free(eps);
}

// ---------------------------------------------------------------- KAA search / resolve
static int kaa_search_raw(const char *query, Arena *arena, JVal **out_root) {
    StrBuf key; sb_init(&key);
    sb_puts(&key, "kfs:"); sb_puts(&key, query ? query : "");
    if (key.buf && parse_cached_json(arena, key.buf, out_root)) { sb_free(&key); return 0; }
    StrBuf body; sb_init(&body);
    sb_puts(&body, "{\"page\":1,\"query\":");
    sb_json_str(&body, query ? query : "");
    sb_puts(&body, "}");
    const char *hdrs[] = { "Accept: application/json", "Content-Type: application/json" };
    HttpResponse r;
    int rc = http_request("POST", "https://kaa.al/api/fsearch", hdrs, 2,
                          body.buf ? body.buf : "{}", body.len, 20, &r);
    sb_free(&body);
    if (rc != 0 || r.status != 200) { http_response_free(&r); if (key.buf) sb_free(&key); return -1; }
    if (key.buf && r.data && r.len) cache_put(key.buf, r.data, r.len, 86400);
    if (key.buf) sb_free(&key);
    JVal *root = json_parse(arena, r.data, r.len);
    http_response_free(&r);
    if (!root) return -1;
    *out_root = root;
    return 0;
}

static int is_ascii_printable(const char *s) {
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p >= 0x80) return 0;
    return 1;
}

// Build up to `max` ASCII search queries from en/romaji/native titles.
// KAA's fsearch is exact-ish about punctuation, so try the raw titles first and
// add a cleaned/truncated fallback for long titles.
static int build_kaa_queries(const MediaInfo *m, char queries[][128], int max) {
    int n = 0;
    const char *titles[3] = { m->title_en, m->title_romaji, m->title_native };
    for (int ti = 0; ti < 3 && n < max; ti++) {
        const char *t = titles[ti];
        if (!t || !*t || !is_ascii_printable(t)) continue;
        // trim
        while (*t && (unsigned char)*t <= 0x20) t++;
        size_t len = strlen(t);
        while (len && (unsigned char)t[len - 1] <= 0x20) len--;
        while (len && t[len - 1] == '.' && len > 3) len--; // trailing period often hurts
        if (len < 3) continue;
        char cand[128];
        if (len > sizeof(cand) - 1) len = sizeof(cand) - 1;
        memcpy(cand, t, len); cand[len] = '\0';
        int dup = 0;
        for (int i = 0; i < n; i++) if (str_ieq(queries[i], cand)) dup = 1;
        if (!dup) snprintf(queries[n++], 128, "%s", cand);
    }
    // Fallback: cleaned title truncated to the first 3 words.
    if (n < max) {
        const char *t = (m->title_en && *m->title_en && is_ascii_printable(m->title_en)) ? m->title_en : m->title_romaji;
        if (t && is_ascii_printable(t)) {
            char clean[160]; int o = 0, last_sp = 1;
            for (const char *p = t; *p && o < (int)sizeof(clean) - 1; p++) {
                unsigned char c = (unsigned char)*p;
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                    clean[o++] = (char)c; last_sp = 0;
                } else if (!last_sp) { clean[o++] = ' '; last_sp = 1; }
            }
            while (o > 0 && clean[o - 1] == ' ') o--;
            clean[o] = '\0';
            char *wp[32]; int words = 0; char *save = NULL;
            for (char *tok = strtok_r(clean, " ", &save); tok && words < 32; tok = strtok_r(NULL, " ", &save))
                wp[words++] = tok;
            if (words > 0) {
                char cand[128];
                snprintf(cand, sizeof(cand), "%.40s %.40s %.40s",
                         wp[0], words > 1 ? wp[1] : "", words > 2 ? wp[2] : "");
                // strip trailing spaces
                size_t cl = strlen(cand);
                while (cl && cand[cl - 1] == ' ') cand[--cl] = '\0';
                int dup = 0;
                for (int i = 0; i < n; i++) if (str_ieq(queries[i], cand)) dup = 1;
                if (!dup && n < max) snprintf(queries[n++], 128, "%s", cand);
            }
        }
    }
    return n;
}

static double score_kaa_candidate(const JVal *cand, const MediaInfo *m) {
    const char *ten = jstr(jobj_get(cand, "title_en"), "");
    const char *tjp = jstr(jobj_get(cand, "title"), "");
    const char *titles[2] = { m->title_en, m->title_romaji };
    double base = 0.0;
    for (int i = 0; i < 2; i++) {
        const char *t = titles[i];
        if (!t || !*t || !is_ascii_printable(t)) continue;
        double a = dice_coeff(t, ten);
        double b = dice_coeff(t, tjp);
        if (a > base) base = a;
        if (b > base) base = b;
    }
    int ky = (int)jint(jobj_get(cand, "year"), 0);
    double year_mult = 1.0;
    if (m->season_year && ky) {
        int diff = m->season_year - ky; if (diff < 0) diff = -diff;
        if (diff == 0) year_mult = 1.2;
        else if (diff == 1) year_mult = 0.8;
        else year_mult = 0.5;
    }
    const char *kt = jstr(jobj_get(cand, "type"), "");
    const char *af = m->format ? m->format : "";
    double type_mult = 1.0;
    if (strcmp(af, "MOVIE") == 0 && !str_ieq(kt, "movie")) type_mult = 0.25;
    else if (strcmp(af, "MOVIE") != 0 && str_ieq(kt, "movie")) type_mult = 0.25;
    else if ((strcmp(af, "OVA") == 0 || strcmp(af, "ONA") == 0 || strcmp(af, "SPECIAL") == 0) && str_ieq(kt, "tv")) type_mult = 0.5;
    else if (strcmp(af, "TV") == 0 && (str_ieq(kt, "ova") || str_ieq(kt, "special"))) type_mult = 0.5;
    double s = base * year_mult;
    if (s > 1.0) s = 1.0;
    return s * type_mult;
}

int kaa_resolve_slug(const MediaInfo *m, char **out_slug, double *out_score) {
    if (!m || !out_slug) return -1;
    const char *cached = slug_cache_get(m->id);
    if (cached) { *out_slug = str_dup(cached); if (out_score) *out_score = 1.0; return 0; }

    char queries[3][128];
    int nq = build_kaa_queries(m, queries, 3);
    if (nq == 0) return -2;

    double best_score = 0.0;
    char best_slug[160] = "";
    Arena a; arena_init(&a);
    for (int qi = 0; qi < nq; qi++) {
        JVal *root = NULL;
        if (kaa_search_raw(queries[qi], &a, &root) != 0) continue;
        const JVal *res = jobj_get(root, "result");
        for (int i = 0; res && i < jlen(res) && i < 40; i++) {
            const JVal *c = jidx(res, (size_t)i);
            const char *slug = jstr(jobj_get(c, "slug"), NULL);
            if (!slug || !*slug) continue;
            double sc = score_kaa_candidate(c, m);
            if (sc > best_score) {
                best_score = sc;
                snprintf(best_slug, sizeof(best_slug), "%s", slug);
            }
        }
    }
    arena_free(&a);
    if (best_score < 0.55 || !best_slug[0]) return -3;
    slug_cache_put(m->id, best_slug);
    *out_slug = str_dup(best_slug);
    if (out_score) *out_score = best_score;
    return 0;
}

// ---------------------------------------------------------------- KAA show / episodes
int kaa_fetch_show(const char *slug, KaaShow *out) {
    memset(out, 0, sizeof(*out));
    if (!slug || !*slug) return -1;
    StrBuf key; sb_init(&key);
    sb_puts(&key, "kshow:"); sb_puts(&key, slug);
    Arena a; arena_init(&a);
    JVal *root = NULL;
    if (!(key.buf && parse_cached_json(&a, key.buf, &root))) {
        char url[512];
        snprintf(url, sizeof(url), "https://kaa.al/api/show/%s", slug);
        const char *hdrs[] = { "Accept: application/json" };
        HttpResponse r;
        if (http_request("GET", url, hdrs, 1, NULL, 0, 20, &r) != 0 || r.status != 200) {
            http_response_free(&r); sb_free(&key); arena_free(&a); return -1;
        }
        if (key.buf && r.data && r.len) cache_put(key.buf, r.data, r.len, 7200);
        root = json_parse(&a, r.data, r.len);
        http_response_free(&r);
    }
    sb_free(&key);
    if (!root || root->type != J_OBJ) { arena_free(&a); return -1; }
    out->slug = str_dup(slug);
    out->title = str_dup(jstr(jobj_get(root, "title"), ""));
    out->title_en = str_dup(jstr(jobj_get(root, "title_en"), ""));
    out->title_original = str_dup(jstr(jobj_get(root, "title_original"), ""));
    out->watch_uri = str_dup(jstr(jobj_get(root, "watch_uri"), ""));
    out->poster = str_dup(jstr(jobj_get(root, "poster"), ""));
    out->type = str_dup(jstr(jobj_get(root, "type"), ""));
    out->status = str_dup(jstr(jobj_get(root, "status"), ""));
    out->year = (int)jint(jobj_get(root, "year"), 0);
    out->episode_duration = (int)jint(jobj_get(root, "episode_duration"), 0);
    const JVal *loc = jobj_get(root, "locales");
    for (int i = 0; loc && i < jlen(loc); i++) {
        const char *l = jstr(jidx(loc, (size_t)i), "");
        if (str_ieq(l, "en-US")) out->has_dub = 1;
    }
    arena_free(&a);
    return 0;
}

static int kaa_parse_episode_page(const JVal *root, KaaEpisode **arr, int *count, int *cap) {
    const JVal *result = jobj_get(root, "result");
    for (int i = 0; result && i < jlen(result); i++) {
        const JVal *e = jidx(result, (size_t)i);
        if (!e || e->type != J_OBJ) continue;
        int num = (int)jint(jobj_get(e, "episode_number"), 0);
        const char *slug = jstr(jobj_get(e, "slug"), "");
        if (num <= 0 || !*slug) continue;
        if (*count == *cap) {
            int nc = *cap ? *cap * 2 : 32;
            KaaEpisode *na = (KaaEpisode *)realloc(*arr, (size_t)nc * sizeof(KaaEpisode));
            if (!na) return -1;
            *arr = na; *cap = nc;
        }
        KaaEpisode *ep = &(*arr)[(*count)++];
        memset(ep, 0, sizeof(*ep));
        ep->number = num;
        ep->slug = str_dup(slug);
        ep->title = str_dup(jstr(jobj_get(e, "title"), ""));
        ep->duration_ms = (int)jint(jobj_get(e, "duration_ms"), 0);
    }
    return 0;
}

static int kaa_fetch_episode_page_arena(const char *slug, int ep, Arena *a, JVal **out) {
    char key[256];
    snprintf(key, sizeof(key), "kep:%s:%d", slug, ep);
    if (parse_cached_json(a, key, out)) return 0;
    char url[512];
    snprintf(url, sizeof(url), "https://kaa.al/api/show/%s/episodes?ep=%d&lang=ja-JP", slug, ep);
    const char *hdrs[] = { "Accept: application/json" };
    HttpResponse r;
    if (http_request("GET", url, hdrs, 1, NULL, 0, 20, &r) != 0 || r.status != 200) {
        http_response_free(&r); return -1;
    }
    if (r.data && r.len) cache_put(key, r.data, r.len, 1800);
    JVal *root = json_parse(a, r.data, r.len);
    http_response_free(&r);
    if (!root) return -1;
    *out = root;
    return 0;
}

int kaa_fetch_episodes(const char *slug, int aid_hint, KaaEpisode **out_eps, int *out_count) {
    if (!slug || !*slug) return -1;
    time_t now = time(NULL);
    if (aid_hint > 0) {
        for (int i = 0; i < EP_CACHE_N; i++) {
            if (g_ep_cache[i].used && g_ep_cache[i].aid == aid_hint && now - g_ep_cache[i].ts < 300) {
                int n = g_ep_cache[i].count;
                KaaEpisode *cp = (KaaEpisode *)calloc((size_t)(n > 0 ? n : 1), sizeof(KaaEpisode));
                if (!cp) return -1;
                for (int k = 0; k < n; k++) {
                    cp[k].number = g_ep_cache[i].eps[k].number;
                    cp[k].slug = str_dup(g_ep_cache[i].eps[k].slug);
                    cp[k].title = str_dup(g_ep_cache[i].eps[k].title);
                    cp[k].duration_ms = g_ep_cache[i].eps[k].duration_ms;
                }
                *out_eps = cp; *out_count = n; return 0;
            }
        }
    }
    Arena a; arena_init(&a);
    JVal *root = NULL;
    if (kaa_fetch_episode_page_arena(slug, 1, &a, &root) != 0) { arena_free(&a); return -1; }
    KaaEpisode *arr = NULL; int count = 0, cap = 0;
    kaa_parse_episode_page(root, &arr, &count, &cap);
    const JVal *pages = jobj_get(root, "pages");
    int np = pages ? jlen(pages) : 0;
    for (int pi = 1; pi < np && pi < 30; pi++) {
        const JVal *pg = jidx(pages, (size_t)pi);
        const JVal *eps = jobj_get(pg, "eps");
        int start = (int)jint(jidx(eps, 0), 0);
        if (start <= 0) continue;
        JVal *pr = NULL;
        if (kaa_fetch_episode_page_arena(slug, start, &a, &pr) != 0) continue;
        kaa_parse_episode_page(pr, &arr, &count, &cap);
    }
    arena_free(&a);
    // Sort by number (simple insertion sort; lists can be ~1000)
    for (int i = 1; i < count; i++) {
        KaaEpisode key = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j].number > key.number) { arr[j + 1] = arr[j]; j--; }
        arr[j + 1] = key;
    }
    if (aid_hint > 0) {
        int slot = g_ep_next; g_ep_next = (g_ep_next + 1) % EP_CACHE_N;
        if (g_ep_cache[slot].used) kaa_episodes_free(g_ep_cache[slot].eps, g_ep_cache[slot].count);
        g_ep_cache[slot].used = 1; g_ep_cache[slot].aid = aid_hint;
        g_ep_cache[slot].eps = arr; g_ep_cache[slot].count = count; g_ep_cache[slot].ts = now;
        // return a copy
        KaaEpisode *cp = (KaaEpisode *)calloc((size_t)(count > 0 ? count : 1), sizeof(KaaEpisode));
        for (int k = 0; k < count; k++) {
            cp[k].number = arr[k].number;
            cp[k].slug = str_dup(arr[k].slug);
            cp[k].title = str_dup(arr[k].title);
            cp[k].duration_ms = arr[k].duration_ms;
        }
        *out_eps = cp; *out_count = count; return 0;
    }
    *out_eps = arr; *out_count = count;
    return 0;
}

// ---------------------------------------------------------------- KAA episode servers + Krussdomi HTML
static char *extract_query_param(const char *url, const char *key) {
    if (!url || !key) return NULL;
    size_t klen = strlen(key);
    const char *q = strchr(url, '?');
    if (!q) return NULL;
    const char *p = q + 1;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *e = v;
            while (*e && *e != '&' && *e != '#' && *e != ' ') e++;
            return str_dup_len(v, (size_t)(e - v));
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

int kaa_fetch_player_url(const char *show_slug, int number, const char *ep_short_slug,
                         char **out_url, char **out_server) {
    if (out_url) *out_url = NULL;
    if (out_server) *out_server = NULL;
    if (!show_slug || !ep_short_slug) return -1;
    char key[512];
    snprintf(key, sizeof(key), "kepi:%s:%d:%s", show_slug, number, ep_short_slug);
    Arena a; arena_init(&a);
    JVal *root = NULL;
    if (!parse_cached_json(&a, key, &root)) {
        char url[640];
        snprintf(url, sizeof(url), "https://kaa.al/api/show/%s/episode/ep-%d-%s",
                 show_slug, number, ep_short_slug);
        const char *hdrs[] = { "Accept: application/json" };
        HttpResponse r;
        if (http_request("GET", url, hdrs, 1, NULL, 0, 20, &r) != 0 || r.status != 200) {
            http_response_free(&r); arena_free(&a); return -1;
        }
        if (r.data && r.len) cache_put(key, r.data, r.len, 3600);
        root = json_parse(&a, r.data, r.len);
        http_response_free(&r);
    }
    if (!root) { arena_free(&a); return -1; }
    const JVal *servers = jobj_get(root, "servers");
    int found = 0;
    for (int i = 0; servers && i < jlen(servers); i++) {
        const JVal *s = jidx(servers, (size_t)i);
        const char *src = jstr(jobj_get(s, "src"), "");
        if (!*src) continue;
        char *id = extract_query_param(src, "id");
        if (!id) { free(id); continue; }
        free(id);
        if (out_url) *out_url = str_dup(src);
        if (out_server) *out_server = str_dup(jstr(jobj_get(s, "name"), "KAA"));
        found = 1;
        break;
    }
    arena_free(&a);
    return found ? 0 : -1;
}

void kruss_info_free(KrussInfo *ki) {
    if (!ki) return;
    free(ki->manifest_url);
    for (int i = 0; i < ki->nsubs; i++) {
        free(ki->subs[i].language); free(ki->subs[i].name); free(ki->subs[i].url);
    }
    free(ki->subs);
    free(ki->title);
    memset(ki, 0, sizeof(*ki));
}

static const char *astro_str(const JVal *v) {
    if (!v) return NULL;
    if (v->type == J_STR) return v->str;
    if (v->type == J_ARR) return jstr(jidx(v, 1), NULL);
    return NULL;
}

int krussdomi_fetch_info(const char *player_url, KrussInfo *out) {
    memset(out, 0, sizeof(*out));
    if (!player_url || !*player_url) return -1;
    // Normalize protocol-relative URLs.
    char url[1024];
    if (str_starts_with(player_url, "//")) snprintf(url, sizeof(url), "https:%s", player_url);
    else snprintf(url, sizeof(url), "%s", player_url);

    char key[512];
    snprintf(key, sizeof(key), "kruss:%.450s", url);
    char *html = NULL; size_t hlen = 0;
    if (!cache_get(key, &html, &hlen)) {
        const char *hdrs[] = { "Referer: https://kaa.al/", "Accept: text/html,application/xhtml+xml" };
        HttpResponse r;
        if (http_request("GET", url, hdrs, 2, NULL, 0, 25, &r) != 0 || r.status != 200) {
            http_response_free(&r); return -1;
        }
        html = r.data; hlen = r.len; r.data = NULL;
        http_response_free(&r);
        if (!html) return -1;
        cache_put(key, html, hlen, 3600);
    }
    // Find props="..." attribute.
    const char *p = NULL;
    for (size_t i = 0; i + 7 < hlen; i++) {
        if (strncmp(html + i, "props=\"", 7) == 0) { p = html + i + 7; break; }
    }
    if (!p) { free(html); return -2; }
    const char *pe = strchr(p, '"');
    if (!pe) { free(html); return -2; }
    char *unesc = html_unescape_dup(p, (size_t)(pe - p));
    free(html);
    if (!unesc) return -2;

    Arena a; arena_init(&a);
    JVal *props = json_parse(&a, unesc, strlen(unesc));
    free(unesc);
    if (!props || props->type != J_OBJ) { arena_free(&a); return -3; }

    const char *man = astro_str(jobj_get(props, "manifest"));
    if (man && *man) {
        if (str_starts_with(man, "//")) {
            char tmp[1024]; snprintf(tmp, sizeof(tmp), "https:%s", man);
            out->manifest_url = str_dup(tmp);
        } else out->manifest_url = str_dup(man);
    } else {
        char *id = extract_query_param(url, "id");
        if (id) {
            char tmp[512];
            snprintf(tmp, sizeof(tmp), "%s/%s/master.m3u8", KRUSS_HLS, id);
            out->manifest_url = str_dup(tmp);
            free(id);
        }
    }
    const char *ti = astro_str(jobj_get(props, "title"));
    if (ti) out->title = str_dup(ti); else out->title = str_dup("");

    const JVal *subs = jobj_get(props, "subtitles");
    const JVal *inner = subs ? jidx(subs, 1) : NULL;
    if (inner && inner->type == J_ARR) {
        int n = jlen(inner);
        out->subs = (KaaSubtitle *)calloc((size_t)(n > 0 ? n : 1), sizeof(KaaSubtitle));
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            const JVal *ent = jidx(inner, (size_t)i);
            const JVal *obj = (ent && ent->type == J_ARR) ? jidx(ent, 1) : ent;
            if (!obj || obj->type != J_OBJ) continue;
            const char *lang = astro_str(jobj_get(obj, "language"));
            const char *name = astro_str(jobj_get(obj, "name"));
            const char *src = astro_str(jobj_get(obj, "src"));
            if (!src || !*src) continue;
            out->subs[cnt].language = str_dup(lang ? lang : "");
            out->subs[cnt].name = str_dup(name ? name : "");
            out->subs[cnt].url = str_dup(src);
            cnt++;
        }
        out->nsubs = cnt;
    }
    arena_free(&a);
    if (!out->manifest_url) return -4;
    return 0;
}

const KaaSubtitle *kruss_pick_english(const KrussInfo *ki) {
    if (!ki) return NULL;
    for (int i = 0; i < ki->nsubs; i++) {
        const char *lang = ki->subs[i].language;
        const char *name = ki->subs[i].name;
        if (str_ieq(lang, "eng") || str_ieq(lang, "en") || str_ieq(lang, "english") ||
            str_ieq(name, "english"))
            return &ki->subs[i];
    }
    return NULL;
}

// ---------------------------------------------------------------- provider episode flow
static int parse_eid(const char *eid, int *aid, int *num, char *category, size_t cap) {
    if (!eid) return -1;
    const char *d1 = strchr(eid, '.');
    if (!d1) return -1;
    *aid = atoi(eid);
    *num = atoi(d1 + 1);
    const char *d2 = strchr(d1 + 1, '.');
    if (!d2) return -1;
    const char *d3 = strchr(d2 + 1, '.');
    if (!d3) return -1;
    const char *d4 = strchr(d3 + 1, '.');
    if (!d4) return -1;
    snprintf(category, cap, "%.*s", (int)(d4 - (d3 + 1)), d3 + 1);
    if (*aid <= 0 || *num <= 0) return -1;
    return 0;
}

int provider_episodes(int aid, ProviderEpisode **out_eps, int *out_count, char **out_show_slug) {
    if (out_show_slug) *out_show_slug = NULL;
    MediaInfo *m = anilist_fetch(aid, 0);
    if (!m) return -1;
    char *slug = NULL;
    int rc = kaa_resolve_slug(m, &slug, NULL);
    // If only a minimal fallback media entry exists, try full detail.
    if (rc != 0) {
        MediaInfo *mf = anilist_fetch(aid, 1);
        if (mf) {
            media_free(m);
            m = mf;
            rc = kaa_resolve_slug(m, &slug, NULL);
        }
    }
    media_free(m);
    if (rc != 0 || !slug) return -2;
    KaaEpisode *eps = NULL; int n = 0;
    if (kaa_fetch_episodes(slug, aid, &eps, &n) != 0) { free(slug); return -3; }
    if (n == 0) { kaa_episodes_free(eps, n); free(slug); return -4; }
    ProviderEpisode *out = (ProviderEpisode *)calloc((size_t)n, sizeof(ProviderEpisode));
    if (!out) { kaa_episodes_free(eps, n); free(slug); return -5; }
    for (int i = 0; i < n; i++) {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "ep-%d-%s", eps[i].number, eps[i].slug);
        out[i].show_slug = str_dup(slug);
        out[i].number = eps[i].number;
        out[i].ep_slug = str_dup(tmp);
        out[i].title = str_dup(eps[i].title);
        out[i].duration_ms = eps[i].duration_ms;
    }
    kaa_episodes_free(eps, n);
    if (out_show_slug) *out_show_slug = slug; else free(slug);
    *out_eps = out; *out_count = n;
    return 0;
}

int provider_play(int aid, int number, KrussInfo *out_info, ProviderEpisode *out_ep, char **out_show_slug) {
    memset(out_info, 0, sizeof(*out_info));
    if (out_ep) memset(out_ep, 0, sizeof(*out_ep));
    if (out_show_slug) *out_show_slug = NULL;
    ProviderEpisode *eps = NULL; int n = 0; char *slug = NULL;
    int rc = provider_episodes(aid, &eps, &n, &slug);
    if (rc != 0) return rc;
    int idx = -1;
    for (int i = 0; i < n; i++) if (eps[i].number == number) { idx = i; break; }
    if (idx < 0) {
        for (int i = 0; i < n; i++) { free(eps[i].show_slug); free(eps[i].ep_slug); free(eps[i].title); }
        free(eps); free(slug);
        return -6;
    }
    // Extract short hash slug from ep_slug "ep-<num>-<hash>".
    const char *full = eps[idx].ep_slug;
    const char *dash1 = strchr(full, '-');
    const char *short_slug = dash1 ? strchr(dash1 + 1, '-') : NULL;
    if (short_slug) short_slug++; else short_slug = full;
    char *player_url = NULL, *server = NULL;
    rc = kaa_fetch_player_url(slug, number, short_slug, &player_url, &server);
    if (rc != 0) {
        for (int i = 0; i < n; i++) { free(eps[i].show_slug); free(eps[i].ep_slug); free(eps[i].title); }
        free(eps); free(slug);
        return -7;
    }
    free(server);
    rc = krussdomi_fetch_info(player_url, out_info);
    free(player_url);
    if (rc != 0) {
        for (int i = 0; i < n; i++) { free(eps[i].show_slug); free(eps[i].ep_slug); free(eps[i].title); }
        free(eps); free(slug);
        return -8;
    }
    if (out_ep) {
        out_ep->show_slug = str_dup(slug);
        out_ep->number = eps[idx].number;
        out_ep->ep_slug = str_dup(eps[idx].ep_slug);
        out_ep->title = str_dup(eps[idx].title);
        out_ep->duration_ms = eps[idx].duration_ms;
    }
    if (out_show_slug) *out_show_slug = slug; else free(slug);
    for (int i = 0; i < n; i++) { free(eps[i].show_slug); free(eps[i].ep_slug); free(eps[i].title); }
    free(eps);
    return 0;
}

int provider_play_by_eid(const char *eid, KrussInfo *out_info, char **out_show_slug, int *out_number) {
    int aid = 0, num = 0; char cat[16] = "sub";
    if (parse_eid(eid, &aid, &num, cat, sizeof(cat)) != 0) return -1;
    if (out_number) *out_number = num;
    return provider_play(aid, num, out_info, NULL, out_show_slug);
}
