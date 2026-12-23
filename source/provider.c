#include "provider.h"
#include "httpc.h"
#include "cache.h"
#include "json.h"
#include "util.h"
#include "sdaccess.h"
#include "plog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *AL_BASE = "https://graphql.anilist.co";
static const char *KRUSS_HLS = "https://hls.krussdomi.com/manifest";

// Prewarm queue / unplayable set are defined at the end of this file; the
// provider init path needs load_unplayable before it is defined there.
static void load_unplayable(void);

static const char *AL_LIST_FIELDS =
    "id title{romaji english native} coverImage{large extraLarge} bannerImage "
    "format season seasonYear episodes duration status isAdult genres "
    "startDate{year month day} studios(isMain:true){nodes{name isAnimationStudio}} "
    "nextAiringEpisode{episode airingAt} "
    "relations{edges{relationType node{id type format}}}";

static const char *AL_FULL_FIELDS =
    "id title{romaji english native} description(asHtml:false) "
    "coverImage{large extraLarge} bannerImage format season seasonYear episodes duration "
    "status isAdult genres startDate{year month day} synonyms "
    "studios(isMain:true){nodes{name isAnimationStudio}} "
    "nextAiringEpisode{episode airingAt} "
    "relations{edges{relationType node{id type format}}}";

void provider_init(void) {
    // curl is initialized lazily on the first request; the SD cache needs its dir.
    cache_init();
    load_unplayable();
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
    m->prequel_id = s->prequel_id;
    m->sequel_id = s->sequel_id;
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
    // Sequel seasons: AniList links continuation seasons with SEQUEL/PREQUEL
    // edges. Record only TV/ONA/OVA continuations (ignore movies/specials) so
    // the bridge can group seasons under one series instead of one title each.
    {
        const JVal *rel = jobj_get(o, "relations");
        const JVal *edges = jobj_get(rel, "edges");
        for (int i = 0; edges && i < jlen(edges); i++) {
            const JVal *e = jidx(edges, (size_t)i);
            const char *rt = jstr(jobj_get(e, "relationType"), "");
            const JVal *node = jobj_get(e, "node");
            const char *nt = jstr(jobj_get(node, "type"), "");
            const char *nf = jstr(jobj_get(node, "format"), "");
            int season_node = (strcmp(nt, "ANIME") == 0) &&
                (strcmp(nf, "TV") == 0 || strcmp(nf, "TV_SHORT") == 0 ||
                 strcmp(nf, "ONA") == 0 || strcmp(nf, "OVA") == 0);
            if (!season_node) continue;
            int nid = (int)jint(jobj_get(node, "id"), 0);
            if (nid <= 0) continue;
            if (strcmp(rt, "PREQUEL") == 0 && !m->prequel_id) m->prequel_id = nid;
            else if (strcmp(rt, "SEQUEL") == 0 && !m->sequel_id) m->sequel_id = nid;
        }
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
    // Shows that just entered the cache are the ones the client is currently
    // looking at; queue them for background metadata prewarm (see provider_prewarm_step).
    provider_prewarm_enqueue(m->id);
    // update existing
    for (int i = 0; i < MEDIA_CACHE_N; i++) {
        if (g_media_cache[i].used && g_media_cache[i].m && g_media_cache[i].m->id == m->id) {
            // Keep existing full description if new one is empty.
            if (m->description && m->description[0] && (!g_media_cache[i].m->description || !g_media_cache[i].m->description[0])) {
                media_free(g_media_cache[i].m);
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

// ---------------------------------------------------------------- season grouping
// AniList stores sequel seasons as separate Media entries linked by SEQUEL/PREQUEL
// edges; see MediaInfo.prequel_id/sequel_id. These helpers collapse the chain so
// "Dan Da Dan" is one series with ordered seasons instead of several titles.

#define SERIES_PARTS_MAX 40
#define SERIES_CHAIN_N 40
typedef struct { int root; int count; int parts[SERIES_PARTS_MAX]; } SeriesChain;
static SeriesChain g_chain[SERIES_CHAIN_N];
static int g_chain_next = 0;

int provider_series_root(int aid) {
    if (aid <= 0) return aid;
    int cur = aid;
    for (int guard = 0; guard < 20; guard++) {
        // List fetch (full=0) carries prequel/sequel relations and is already
        // cached from card browsing; a full detail fetch here would be cold.
        MediaInfo *m = anilist_fetch(cur, 0);
        if (!m || m->prequel_id <= 0) { media_free(m); return cur; }
        cur = m->prequel_id;
        media_free(m);
    }
    return cur;
}

int provider_series_parts(int aid, int **out_parts, int *out_count) {
    if (out_parts) *out_parts = NULL;
    if (out_count) *out_count = 0;
    if (aid <= 0) return -1;
    int root = provider_series_root(aid);
    for (int i = 0; i < SERIES_CHAIN_N; i++) {
        if (g_chain[i].count > 0 && g_chain[i].root == root) {
            int *cp = (int *)malloc((size_t)g_chain[i].count * sizeof(int));
            if (!cp) return -1;
            memcpy(cp, g_chain[i].parts, (size_t)g_chain[i].count * sizeof(int));
            *out_parts = cp;
            *out_count = g_chain[i].count;
            return 0;
        }
    }
    int parts[SERIES_PARTS_MAX];
    int n = 0;
    int cur = root;
    while (n < SERIES_PARTS_MAX) {
        parts[n++] = cur;
        MediaInfo *m = anilist_fetch(cur, 0);   // list fetch has relations, cached
        int next = (m && m->sequel_id > 0) ? m->sequel_id : 0;
        media_free(m);
        if (!next) break;
        cur = next;
    }
    if (n <= 0) return -1;
    SeriesChain *slot = &g_chain[g_chain_next];
    g_chain_next = (g_chain_next + 1) % SERIES_CHAIN_N;
    slot->root = root;
    slot->count = n;
    memcpy(slot->parts, parts, (size_t)n * sizeof(int));
    int *cp = (int *)malloc((size_t)n * sizeof(int));
    if (!cp) return -1;
    memcpy(cp, parts, (size_t)n * sizeof(int));
    *out_parts = cp;
    *out_count = n;
    return 0;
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
        free(eps[i].description); free(eps[i].image_url); free(eps[i].air_date);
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

    // Persisted resolution: the in-memory slug cache is lost on plugin reload,
    // which used to re-run 1-3 fsearch round-trips per show on first view.
    char skey[48];
    snprintf(skey, sizeof(skey), "kslug:%d", m->id);
    char *sraw = NULL; size_t slen = 0;
    if (cache_get(skey, &sraw, &slen) && sraw && slen > 0) {
        if (sraw[0] == '-') {           // negative result: no confident KAA match
            free(sraw);
            return -4;
        }
        slug_cache_put(m->id, sraw);
        *out_slug = sraw;               // hand ownership to the caller
        if (out_score) *out_score = 1.0;
        return 0;
    }
    free(sraw);

    char queries[3][128];
    int nq = build_kaa_queries(m, queries, 3);
    if (nq == 0) return -2;

    double best_score = 0.0;
    char best_slug[160] = "";
    int searched_ok = 0;   // at least one fsearch query returned a usable result
    Arena a; arena_init(&a);
    for (int qi = 0; qi < nq; qi++) {
        JVal *root = NULL;
        if (kaa_search_raw(queries[qi], &a, &root) != 0) continue;
        searched_ok = 1;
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
    if (best_score < 0.55 || !best_slug[0]) {
        // -4: searches succeeded but nothing matched confidently -> the show is
        //     likely absent from KAA (usable as a "cannot play" signal).
        // -3: every fsearch call failed (network/backend) -> transient, retry later.
        if (searched_ok) cache_put(skey, "-", 1, 86400);
        return searched_ok ? -4 : -3;
    }
    slug_cache_put(m->id, best_slug);
    cache_put(skey, best_slug, strlen(best_slug), 7 * 86400);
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
        const JVal *th = jobj_get(e, "thumbnail");
        const char *hq = th ? jstr(jobj_get(th, "hq"), NULL) : NULL;
        if (hq && *hq) {
            char ibuf[640];
            if (str_starts_with(hq, "http")) snprintf(ibuf, sizeof(ibuf), "%s", hq);
            else snprintf(ibuf, sizeof(ibuf), "https://kaa.al/image/thumbnail/%s.jpg", hq);
            ep->image_url = str_dup(ibuf);
        }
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

// Number of KAA episode pages for a show, from page 1's "pages" list, without
// crawling every page. Used to skip huge shows during idle prewarm.
static int kaa_episode_pages(const char *slug) {
    if (!slug || !*slug) return -1;
    Arena a; arena_init(&a);
    JVal *root = NULL;
    if (kaa_fetch_episode_page_arena(slug, 1, &a, &root) != 0) { arena_free(&a); return -1; }
    const JVal *pages = jobj_get(root, "pages");
    int np = pages ? jlen(pages) : 0;
    arena_free(&a);
    return np;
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
                    cp[k].description = g_ep_cache[i].eps[k].description ? str_dup(g_ep_cache[i].eps[k].description) : NULL;
                    cp[k].image_url = g_ep_cache[i].eps[k].image_url ? str_dup(g_ep_cache[i].eps[k].image_url) : NULL;
                    cp[k].air_date = g_ep_cache[i].eps[k].air_date ? str_dup(g_ep_cache[i].eps[k].air_date) : NULL;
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
    // Collect the remaining page starts; SD-cached pages are parsed directly,
    // the rest are fetched concurrently (one serial round-trip per page used to
    // cost ~0.4-0.9 s each, e.g. 4.4 s for a 500-episode season).
    int starts[30];
    int nstarts = 0;
    for (int pi = 1; pi < np && pi < 30; pi++) {
        const JVal *pg = jidx(pages, (size_t)pi);
        const JVal *eps = jobj_get(pg, "eps");
        int start = (int)jint(jidx(eps, 0), 0);
        if (start <= 0) continue;
        char key[256];
        snprintf(key, sizeof(key), "kep:%s:%d", slug, start);
        JVal *pr = NULL;
        if (parse_cached_json(&a, key, &pr)) {
            kaa_parse_episode_page(pr, &arr, &count, &cap);
            continue;
        }
        starts[nstarts++] = start;
    }
    for (int off = 0; off < nstarts; off += HTTP_MULTI_MAX) {
        int batch = nstarts - off;
        if (batch > HTTP_MULTI_MAX) batch = HTTP_MULTI_MAX;
        char urls[HTTP_MULTI_MAX][512];
        const char *up[HTTP_MULTI_MAX];
        HttpResponse rs[HTTP_MULTI_MAX];
        for (int i = 0; i < batch; i++) {
            snprintf(urls[i], sizeof(urls[i]),
                     "https://kaa.al/api/show/%s/episodes?ep=%d&lang=ja-JP", slug, starts[off + i]);
            up[i] = urls[i];
        }
        const char *hdrs[] = { "Accept: application/json" };
        http_get_multi(up, batch, hdrs, 1, 20, rs);
        for (int i = 0; i < batch; i++) {
            if (rs[i].ok && rs[i].status == 200 && rs[i].data && rs[i].len) {
                char key[256];
                snprintf(key, sizeof(key), "kep:%s:%d", slug, starts[off + i]);
                cache_put(key, rs[i].data, rs[i].len, 1800);
                JVal *pr = json_parse(&a, rs[i].data, rs[i].len);
                if (pr) kaa_parse_episode_page(pr, &arr, &count, &cap);
            }
            http_response_free(&rs[i]);
        }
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
            cp[k].description = arr[k].description ? str_dup(arr[k].description) : NULL;
            cp[k].image_url = arr[k].image_url ? str_dup(arr[k].image_url) : NULL;
            cp[k].air_date = arr[k].air_date ? str_dup(arr[k].air_date) : NULL;
            cp[k].duration_ms = arr[k].duration_ms;
        }
        *out_eps = cp; *out_count = count; return 0;
    }
    *out_eps = arr; *out_count = count;
    return 0;
}

// Warm every season of a franchise's KAA episode pages into the SD cache, in
// parallel, so the client's serial per-season episode requests (which it fires
// back-to-back when a detail page opens) are cache hits instead of one cold
// crawl each. Called when the seasons list is requested. Three parallel waves:
//   A) fsearch slug resolves (POST) for seasons without a persisted slug,
//   B) page-1 fetches (to learn each season's page list),
//   C) all remaining pages across all seasons.
// Already-cached items are skipped, so repeat views cost only SD reads.
#define PF_MAX_SEASONS 16
void provider_prefetch_series(int aid) {
    int *parts = NULL; int np = 0;
    if (provider_series_parts(aid, &parts, &np) != 0 || np <= 0) return;

    struct PF { int aid; MediaInfo *m; char *slug; };
    struct PF pf[PF_MAX_SEASONS];
    int npf = 0;
    for (int i = 0; i < np && npf < PF_MAX_SEASONS; i++) {
        int said = parts[i];
        if (provider_is_unplayable(said)) continue;
        MediaInfo *m = anilist_fetch(said, 0);
        if (!m) continue;
        pf[npf].aid = said; pf[npf].m = m; pf[npf].slug = NULL;
        char skey[48]; snprintf(skey, sizeof(skey), "kslug:%d", said);
        char *sraw = NULL; size_t slen = 0;
        if (cache_get(skey, &sraw, &slen) && sraw && slen > 0) {
            if (sraw[0] != '-') { pf[npf].slug = sraw; slug_cache_put(said, sraw); }
            else { free(sraw); media_free(m); continue; }   // known no-match
        }
        npf++;
    }
    free(parts);
    if (npf == 0) return;

    const char *json_hdrs[] = { "Accept: application/json", "Content-Type: application/json" };
    const char *get_hdrs[] = { "Accept: application/json" };

    // Wave A: parallel fsearch for seasons lacking a persisted slug.
    char (*fbody)[512] = malloc((size_t)npf * 512);
    int fsidx[PF_MAX_SEASONS]; int nfs = 0;
    const char *furl[PF_MAX_SEASONS]; const char *fbodies[PF_MAX_SEASONS];
    if (fbody) {
        for (int i = 0; i < npf; i++) {
            if (pf[i].slug) continue;
            char queries[3][128];
            if (build_kaa_queries(pf[i].m, queries, 3) == 0) continue;
            StrBuf b; sb_init(&b);
            sb_puts(&b, "{\"page\":1,\"query\":"); sb_json_str(&b, queries[0]); sb_putc(&b, '}');
            snprintf(fbody[nfs], 512, "%s", b.buf ? b.buf : "{}");
            sb_free(&b);
            furl[nfs] = "https://kaa.al/api/fsearch";
            fbodies[nfs] = fbody[nfs];
            fsidx[nfs] = i;
            nfs++;
        }
        for (int off = 0; off < nfs; off += HTTP_MULTI_MAX) {
            int batch = nfs - off; if (batch > HTTP_MULTI_MAX) batch = HTTP_MULTI_MAX;
            HttpResponse rs[HTTP_MULTI_MAX];
            http_multi(furl + off, fbodies + off, batch, json_hdrs, 2, 20, rs);
            for (int k = 0; k < batch; k++) {
                int i = fsidx[off + k];
                if (rs[k].ok && rs[k].status == 200 && rs[k].data && rs[k].len) {
                    Arena a; arena_init(&a);
                    JVal *root = json_parse(&a, rs[k].data, rs[k].len);
                    const JVal *res = jobj_get(root, "result");
                    double best = 0; char bestslug[160] = "";
                    for (int j = 0; res && j < jlen(res) && j < 40; j++) {
                        const JVal *c = jidx(res, (size_t)j);
                        const char *slug = jstr(jobj_get(c, "slug"), NULL);
                        if (!slug || !*slug) continue;
                        double sc = score_kaa_candidate(c, pf[i].m);
                        if (sc > best) { best = sc; snprintf(bestslug, sizeof(bestslug), "%s", slug); }
                    }
                    arena_free(&a);
                    if (best >= 0.55 && bestslug[0]) {
                        pf[i].slug = str_dup(bestslug);
                        slug_cache_put(pf[i].aid, bestslug);
                        char skey[48]; snprintf(skey, sizeof(skey), "kslug:%d", pf[i].aid);
                        cache_put(skey, bestslug, strlen(bestslug), 7 * 86400);
                    }
                }
                http_response_free(&rs[k]);
            }
        }
    }
    free(fbody);
    // Serial fallback for seasons the primary query didn't confidently resolve.
    for (int i = 0; i < npf; i++) {
        if (pf[i].slug) continue;
        char *slug = NULL;
        if (kaa_resolve_slug(pf[i].m, &slug, NULL) == 0 && slug) pf[i].slug = slug;
        else free(slug);
    }

    // Wave B: parallel page-1 fetch for resolved slugs whose page 1 isn't cached.
    char (*p1url)[512] = malloc((size_t)npf * 512);
    int p1idx[PF_MAX_SEASONS]; int np1 = 0;
    const char *p1urls[PF_MAX_SEASONS];
    if (p1url) {
        for (int i = 0; i < npf; i++) {
            if (!pf[i].slug) continue;
            char key[256]; snprintf(key, sizeof(key), "kep:%s:1", pf[i].slug);
            char *raw = NULL; size_t rlen = 0;
            if (cache_get(key, &raw, &rlen)) { free(raw); continue; }
            snprintf(p1url[np1], 512, "https://kaa.al/api/show/%s/episodes?ep=1&lang=ja-JP", pf[i].slug);
            p1urls[np1] = p1url[np1];
            p1idx[np1] = i;
            np1++;
        }
        for (int off = 0; off < np1; off += HTTP_MULTI_MAX) {
            int batch = np1 - off; if (batch > HTTP_MULTI_MAX) batch = HTTP_MULTI_MAX;
            HttpResponse rs[HTTP_MULTI_MAX];
            http_multi(p1urls + off, NULL, batch, get_hdrs, 1, 20, rs);
            for (int k = 0; k < batch; k++) {
                int i = p1idx[off + k];
                if (rs[k].ok && rs[k].status == 200 && rs[k].data && rs[k].len) {
                    char key[256]; snprintf(key, sizeof(key), "kep:%s:1", pf[i].slug);
                    cache_put(key, rs[k].data, rs[k].len, 1800);
                }
                http_response_free(&rs[k]);
            }
        }
    }
    free(p1url);

    // Wave C: all remaining pages across all seasons, in parallel batches.
    struct Need { const char *slug; int start; };
    struct Need *needs = NULL; int nn = 0, ncap = 0;
    for (int i = 0; i < npf; i++) {
        if (!pf[i].slug) continue;
        char key[256]; snprintf(key, sizeof(key), "kep:%s:1", pf[i].slug);
        char *raw = NULL; size_t rlen = 0;
        if (!cache_get(key, &raw, &rlen) || !raw) { free(raw); continue; }
        Arena a; arena_init(&a);
        JVal *root = json_parse(&a, raw, rlen);
        free(raw);
        const JVal *pages = jobj_get(root, "pages");
        int npg = pages ? jlen(pages) : 0;
        for (int pi = 1; pi < npg && pi < 30; pi++) {
            const JVal *pg = jidx(pages, (size_t)pi);
            int start = (int)jint(jidx(jobj_get(pg, "eps"), 0), 0);
            if (start <= 0) continue;
            char k2[256]; snprintf(k2, sizeof(k2), "kep:%s:%d", pf[i].slug, start);
            char *r2 = NULL; size_t l2 = 0;
            if (cache_get(k2, &r2, &l2)) { free(r2); continue; }
            if (nn == ncap) {
                int nc = ncap ? ncap * 2 : 32;
                struct Need *t = realloc(needs, (size_t)nc * sizeof(*needs));
                if (!t) break;
                needs = t; ncap = nc;
            }
            needs[nn].slug = pf[i].slug; needs[nn].start = start; nn++;
        }
        arena_free(&a);
    }
    for (int off = 0; off < nn; off += HTTP_MULTI_MAX) {
        int batch = nn - off; if (batch > HTTP_MULTI_MAX) batch = HTTP_MULTI_MAX;
        char urls[HTTP_MULTI_MAX][512]; const char *up[HTTP_MULTI_MAX];
        for (int k = 0; k < batch; k++) {
            snprintf(urls[k], sizeof(urls[k]), "https://kaa.al/api/show/%s/episodes?ep=%d&lang=ja-JP",
                     needs[off + k].slug, needs[off + k].start);
            up[k] = urls[k];
        }
        HttpResponse rs[HTTP_MULTI_MAX];
        http_multi(up, NULL, batch, get_hdrs, 1, 20, rs);
        for (int k = 0; k < batch; k++) {
            if (rs[k].ok && rs[k].status == 200 && rs[k].data && rs[k].len) {
                char key[256]; snprintf(key, sizeof(key), "kep:%s:%d", needs[off + k].slug, needs[off + k].start);
                cache_put(key, rs[k].data, rs[k].len, 1800);
            }
            http_response_free(&rs[k]);
        }
    }
    free(needs);
    for (int i = 0; i < npf; i++) { media_free(pf[i].m); free(pf[i].slug); }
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

// ---------------------------------------------------------------- episode metadata enrichment
// Merged per-episode metadata (title/description/thumbnail/air date/duration) drawn from
// Crunchyroll's public beta API (best for Crunchyroll simulcasts), AniZip/TVDB (mapped
// shows) and TVMaze (English titles/summaries fallback). KAA episode thumbnails are
// already attached by kaa_parse_episode_page(). Merged results are persisted in the SD
// cache ("emeta:<aid>") for a few hours.

typedef struct {
    char *title;
    char *description;
    char *image_url;
    char *air_date;
    char *alt_title;
    int duration_ms;
} EpsMeta;

static void meta_set_str(char **dst, const char *src) {
    if (!src || !*src) return;
    char *nd = str_dup(src);
    if (!nd) return;
    free(*dst);
    *dst = nd;
}

static void meta_trim_copy(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n && ((unsigned char)s[n - 1] <= 0x20)) s[--n] = '\0';
    char *p = s;
    while (*p && (unsigned char)*p <= 0x20) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static void meta_free_all(EpsMeta *meta, int max_num) {
    if (!meta) return;
    for (int i = 0; i <= max_num; i++) {
        free(meta[i].title); free(meta[i].description); free(meta[i].image_url);
        free(meta[i].air_date); free(meta[i].alt_title);
    }
    free(meta);
}

// Copy the part of `s` before a season suffix / trailing (year) marker.
char *strip_title_suffix_dup(const char *s) {
    if (!s) return NULL;
    char *copy = str_dup(s);
    if (!copy) return NULL;
    meta_trim_copy(copy);
    // Strip a trailing parenthetical containing digits or season/tv/ova etc.
    for (int guard = 0; guard < 3; guard++) {
        size_t n = strlen(copy);
        while (n && (copy[n - 1] == '!' || copy[n - 1] == '.' || copy[n - 1] == ' ')) copy[--n] = '\0';
        if (n < 4 || copy[n - 1] != ')') break;
        char *open = strrchr(copy, '(');
        if (!open) break;
        int interesting = 0;
        for (char *p = open; *p; p++) if (*p >= '0' && *p <= '9') interesting = 1;
        if (!interesting) break;
        *open = '\0';
        meta_trim_copy(copy);
        n = strlen(copy);
        while (n && (copy[n - 1] == '!' || copy[n - 1] == '.' || copy[n - 1] == ' ')) copy[--n] = '\0';
    }
    // Strip a season marker: " Season 3", " 3rd Season", " Final Season", " Cour 2" etc.
    char *low = str_lower_dup(copy);
    if (low) {
        const char *pats[] = { " season ", " final season", " cour ", " part " };
        int cut = -1;
        for (int pi = 0; pi < 4; pi++) {
            const char *needle = pats[pi];
            const char *hit = NULL;
            const char *scan = low;
            while ((scan = strstr(scan, needle)) != NULL) { hit = scan; scan++; }
            if (hit && hit > low + 2 && (cut < 0 || (int)(hit - low) < cut)) {
                // "part" could be legitimate words; only strip when followed by a digit.
                if (pi == 3) {
                    const char *q = hit + strlen(needle);
                    while (*q == ' ') q++;
                    if (!(*q >= '0' && *q <= '9')) continue;
                }
                cut = (int)(hit - low);
            }
        }
        // Ordinal season like " 2nd Season", " 3rd Season"
        if (cut < 0) {
            const char *scan = low;
            while ((scan = strchr(scan, ' ')) != NULL) {
                const char *q = scan + 1;
                if (*q >= '1' && *q <= '9') {
                    q++;
                    if (*q >= '0' && *q <= '9') q++;
                    if ((strncmp(q, "st season", 9) == 0) || (strncmp(q, "nd season", 9) == 0) ||
                        (strncmp(q, "rd season", 9) == 0) || (strncmp(q, "th season", 9) == 0)) {
                        if ((int)(scan - low) > 2) { cut = (int)(scan - low); break; }
                    }
                }
                scan++;
            }
        }
        if (cut > 2) {
            copy[cut] = '\0';
            meta_trim_copy(copy);
        }
        free(low);
    }
    size_t n = strlen(copy);
    while (n && (copy[n - 1] == ':' || copy[n - 1] == '-' || copy[n - 1] == '!' || copy[n - 1] == '.' || copy[n - 1] == ' '))
        copy[--n] = '\0';
    if (n < 2) { free(copy); return NULL; }
    return copy;
}

static int parse_season_hint(const char *s) {
    if (!s || !*s) return 0;
    char *low = str_lower_dup(s);
    if (!low) return 0;
    int hint = 0;
    const char *p = low;
    while (*p) {
        const char *hit = strstr(p, "season");
        if (!hit) break;
        const char *q = hit + 6;
        while (*q == ' ') q++;
        if (*q >= '1' && *q <= '9') {
            hint = atoi(q);
            break;
        }
        // "3rd season" => number precedes "season"
        const char *b = hit;
        while (b > low && b[-1] == ' ') b--;
        if (b > low) {
            const char *e = b;
            while (e > low && e[-1] >= '0' && e[-1] <= '9') e--;
            if (e < b && b - e <= 2) {
                const char *ord = (b - low >= 2) ? (b - 2) : low;
                if (b - low >= 2 && (strncmp(ord, "st", 2) == 0 || strncmp(ord, "nd", 2) == 0 ||
                                     strncmp(ord, "rd", 2) == 0 || strncmp(ord, "th", 2) == 0)) {
                    hint = atoi(e);
                    if (hint > 0) break;
                }
            }
        }
        p = hit + 6;
    }
    if (!hint) {
        // Japanese "第N期"
        const char *ji = strstr(s, "\xE7\xAC\xAC");
        while (ji) {
            const char *q = ji + 3;
            if (*q >= '0' && *q <= '9') {
                hint = atoi(q);
                break;
            }
            ji = strstr(ji + 3, "\xE7\xAC\xAC");
        }
    }
    free(low);
    return hint;
}

// ---------------------------------------------------------------- Crunchyroll beta API
#define CR_BASE "https://beta-api.crunchyroll.com"
static char g_cr_token[2048];
static time_t g_cr_token_exp = 0;

static int cr_ensure_token(void) {
    time_t now = time(NULL);
    if (g_cr_token[0] && now + 60 < g_cr_token_exp) return 0;
    const char *body =
        "grant_type=client_id&scope=offline_access"
        "&device_id=7f2b1c9a-4d3e-4a5b-8c6d-9e0f1a2b3c4d"
        "&device_type=Chrome%20on%20Windows&device_name=Switch";
    const char *hdrs[] = {
        "Authorization: Basic Y3Jfd2ViOg==",
        "Content-Type: application/x-www-form-urlencoded",
        "Accept: application/json",
    };
    HttpResponse r;
    int rc = http_request("POST", CR_BASE "/auth/v1/token", hdrs, 3, body, strlen(body), 20, &r);
    if (rc != 0 || r.status != 200) {
        plog("cr: token failed rc=%d status=%ld err=%s", rc, r.status, r.error);
        http_response_free(&r);
        return -1;
    }
    Arena a; arena_init(&a);
    JVal *root = json_parse(&a, r.data, r.len);
    const char *tok = root ? jstr(jobj_get(root, "access_token"), NULL) : NULL;
    int exp = root ? (int)jint(jobj_get(root, "expires_in"), 3600) : 3600;
    if (!tok || !*tok) {
        plog("cr: token parse failed len=%zu", r.len);
        arena_free(&a); http_response_free(&r);
        return -1;
    }
    snprintf(g_cr_token, sizeof(g_cr_token), "%s", tok);
    g_cr_token_exp = now + (exp > 120 ? exp : 120);
    plog("cr: token ok len=%zu exp=%d", strlen(g_cr_token), exp);
    arena_free(&a);
    http_response_free(&r);
    return 0;
}

static int cr_api_get(const char *path, Arena *a, JVal **out_root) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (cr_ensure_token() != 0) return -1;
        char auth[2200];
        snprintf(auth, sizeof(auth), "Authorization: Bearer %s", g_cr_token);
        const char *hdrs[] = { auth, "Accept: application/json" };
        char url[1600];
        snprintf(url, sizeof(url), "%s%s", CR_BASE, path);
        HttpResponse r;
        int rc = http_request("GET", url, hdrs, 2, NULL, 0, 20, &r);
        if (rc != 0) {
            plog("cr: GET %s curl rc=%d err=%s", path, rc, r.error);
            http_response_free(&r);
            return -1;
        }
        if (r.status == 401 && attempt == 0) {
            g_cr_token[0] = 0; g_cr_token_exp = 0;
            http_response_free(&r);
            continue;
        }
        if (r.status != 200) {
            plog("cr: GET %s status=%ld len=%zu", path, r.status, r.len);
            http_response_free(&r);
            return -1;
        }
        JVal *root = json_parse(a, r.data, r.len);
        http_response_free(&r);
        if (!root) { plog("cr: GET %s json parse failed", path); return -1; }
        *out_root = root;
        return 0;
    }
    return -1;
}

static double cr_title_sim(const char *cand_title, const MediaInfo *m) {
    if (!cand_title || !*cand_title || !m) return 0.0;
    const char *full[2] = { m->title_en, m->title_romaji };
    double best = 0.0;
    for (int i = 0; i < 2; i++) {
        if (!full[i] || !*full[i]) continue;
        double s = dice_coeff(cand_title, full[i]);
        if (s > best) best = s;
        char *base = strip_title_suffix_dup(full[i]);
        if (base) {
            s = dice_coeff(cand_title, base);
            if (s > best) best = s;
            free(base);
        }
    }
    return best;
}

static char *cr_clean_episode_title(const char *raw, int seq) {
    if (!raw) return NULL;
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (strncasecmp(p, "Episode ", 8) == 0) {
        const char *q = p + 8;
        int digits = 0;
        while (*q >= '0' && *q <= '9') { q++; digits++; }
        if (digits) {
            const char *after = q;
            while (*after == ' ') after++;
            if (*after == ':' || *after == '-' || *after == '.') {
                after++;
                while (*after == ' ') after++;
                if (*after) p = after;
            }
        }
    }
    char *copy = str_dup(p);
    if (!copy) return NULL;
    meta_trim_copy(copy);
    if (!*copy) { free(copy); return NULL; }
    (void)seq;
    return copy;
}

// Pick the best 600x338-ish thumbnail source from a Crunchyroll images object.
static char *cr_pick_thumb(const JVal *images) {
    if (!images) return NULL;
    const JVal *th = jobj_get(images, "thumbnail");
    if (!th) th = images;
    if (!th) return NULL;
    const char *best = NULL;
    int best_score = -1000000;
    for (int outer = 0; outer < jlen(th); outer++) {
        const JVal *a = jidx(th, (size_t)outer);
        if (!a) continue;
        int inner_n = (a->type == J_ARR) ? jlen(a) : 1;
        for (int inner = 0; inner < inner_n; inner++) {
            const JVal *obj = (a->type == J_ARR) ? jidx(a, (size_t)inner) : a;
            if (!obj || obj->type != J_OBJ) continue;
            const char *src = jstr(jobj_get(obj, "source"), NULL);
            if (!src || !*src) continue;
            int w = (int)jint(jobj_get(obj, "width"), 0);
            int score;
            if (w == 600) score = 100000;
            else if (w >= 480 && w <= 800) score = 50000 - (w > 600 ? w - 600 : 600 - w) * 10;
            else if (w > 0) score = 10000 - (w > 600 ? w - 600 : 600 - w);
            else score = 1;
            if (score > best_score) { best_score = score; best = src; }
        }
    }
    return best ? str_dup(best) : NULL;
}

static char *cr_date_to_iso(const char *d) {
    if (!d || !*d) return NULL;
    size_t n = strlen(d);
    if (n == 10 && d[4] == '-' && d[7] == '-') {
        char buf[32];
        snprintf(buf, sizeof(buf), "%sT00:00:00Z", d);
        return str_dup(buf);
    }
    return str_dup(d);
}

// Apply Crunchyroll episode metadata (search series, pick season, fetch episodes).
// Returns 1 if at least one episode metadata field was merged into meta[].
static int cr_apply_meta(const MediaInfo *m, int n_eps, int max_num, EpsMeta *meta) {
    if (!m || n_eps <= 0 || max_num <= 0) return 0;
    char queries[6][256];
    int nq = 0;
    const char *raw_titles[2] = { m->title_en, m->title_romaji };
    for (int ti = 0; ti < 2; ti++) {
        const char *t = raw_titles[ti];
        if (!t || !*t) continue;
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", t);
        meta_trim_copy(buf);
        if (!*buf) continue;
        int dup = 0;
        for (int i = 0; i < nq; i++) if (str_ieq(queries[i], buf)) dup = 1;
        if (!dup && nq < 6) snprintf(queries[nq++], 256, "%s", buf);
        char *base = strip_title_suffix_dup(t);
        if (base && *base) {
            dup = 0;
            for (int i = 0; i < nq; i++) if (str_ieq(queries[i], base)) dup = 1;
            if (!dup && nq < 6) snprintf(queries[nq++], 256, "%s", base);
            free(base);
        }
    }
    if (nq == 0) return 0;

    struct CrCand { char id[32]; char title[160]; double sim; };
    struct CrCand cands[48];
    int nc = 0;
    for (int qi = 0; qi < nq; qi++) {
        char *qs = url_encode(queries[qi], 0);
        if (!qs) continue;
        char path[1400];
        snprintf(path, sizeof(path), "/content/v2/discover/search?q=%s&type=series&limit=10&locale=en-US", qs);
        free(qs);
        Arena a; arena_init(&a);
        JVal *root = NULL;
        if (cr_api_get(path, &a, &root) == 0) {
            const JVal *data = jobj_get(root, "data");
            const JVal *items = NULL;
            if (data && jlen(data) > 0) items = jobj_get(jidx(data, 0), "items");
            for (int i = 0; items && i < jlen(items); i++) {
                const JVal *it = jidx(items, (size_t)i);
                const char *id = jstr(jobj_get(it, "id"), NULL);
                const char *title = jstr(jobj_get(it, "title"), NULL);
                if (!id || !*id || !title) continue;
                double sim = cr_title_sim(title, m);
                if (sim < 0.72) continue;
                int found = -1;
                for (int k = 0; k < nc; k++) if (strcmp(cands[k].id, id) == 0) { found = k; break; }
                if (found >= 0) {
                    if (sim > cands[found].sim) cands[found].sim = sim;
                } else if (nc < 48) {
                    snprintf(cands[nc].id, sizeof(cands[nc].id), "%s", id);
                    snprintf(cands[nc].title, sizeof(cands[nc].title), "%s", title);
                    cands[nc].sim = sim;
                    nc++;
                }
            }
        }
        arena_free(&a);
    }
    if (nc == 0) {
        plog("cr: aid=%d no match (queries=%d)", m->id, nq);
        return 0;
    }
    for (int i = 1; i < nc; i++) {
        struct CrCand key = cands[i];
        int j = i - 1;
        while (j >= 0 && cands[j].sim < key.sim) { cands[j + 1] = cands[j]; j--; }
        cands[j + 1] = key;
    }
    int hint = parse_season_hint(m->title_en);
    if (!hint) hint = parse_season_hint(m->title_romaji);
    int best_try = nc < 4 ? nc : 4;
    for (int ci = 0; ci < best_try; ci++) {
        if (cands[ci].sim < 0.74) break;
        Arena a; arena_init(&a);
        char path[1400];
        snprintf(path, sizeof(path), "/content/v2/cms/series/%s/seasons?locale=en-US", cands[ci].id);
        JVal *sroot = NULL;
        if (cr_api_get(path, &a, &sroot) != 0) { arena_free(&a); continue; }
        const JVal *seasons = jobj_get(sroot, "data");
        int ns = seasons ? jlen(seasons) : 0;
        if (ns <= 0) { arena_free(&a); continue; }
        int best_si = -1;
        int best_score = -1000000;
        for (int si = 0; si < ns; si++) {
            const JVal *se = jidx(seasons, (size_t)si);
            int snum = (int)jint(jobj_get(se, "season_number"), si + 1);
            int neps = (int)jint(jobj_get(se, "number_of_episodes"), 0);
            int score = 0;
            int count_match = (neps == n_eps);
            int hint_match = (hint > 0 && snum == hint);
            int year_match = 0;
            if (m->season_year > 0) {
                const JVal *tags = jobj_get(se, "season_tags");
                for (int ti = 0; tags && ti < jlen(tags); ti++) {
                    const char *tag = jstr(jidx(tags, (size_t)ti), "");
                    size_t tl = strlen(tag);
                    if (tl >= 4) {
                        int ty = atoi(tag + tl - 4);
                        if (ty >= m->season_year - 1 && ty <= m->season_year + 1) year_match = 1;
                    }
                }
            }
            if (ns == 1) score += 100000;
            if (count_match) score += 5000;
            if (m->episodes > 0 && neps == m->episodes) score += 2000;
            if (hint_match) score += 8000;
            if (year_match) score += 500;
            score += snum;
            if (score > best_score) { best_score = score; best_si = si; }
        }
        if (best_si < 0) { arena_free(&a); continue; }
        const JVal *bse = jidx(seasons, (size_t)best_si);
        const char *season_id = jstr(jobj_get(bse, "id"), NULL);
        int snum = (int)jint(jobj_get(bse, "season_number"), best_si + 1);
        int neps = (int)jint(jobj_get(bse, "number_of_episodes"), 0);
        if (!season_id || !*season_id) { arena_free(&a); continue; }
        if (ns > 1 && !(neps == n_eps) && !(hint > 0 && snum == hint)) {
            arena_free(&a);
            continue;
        }
        // Fetch the season's episodes.
        snprintf(path, sizeof(path), "/content/v2/cms/seasons/%s/episodes?locale=en-US", season_id);
        Arena ea; arena_init(&ea);
        JVal *eroot = NULL;
        if (cr_api_get(path, &ea, &eroot) != 0) { arena_free(&ea); arena_free(&a); continue; }
        const JVal *arr = jobj_get(eroot, "data");
        if (!arr && eroot->type == J_ARR) arr = eroot;
        int ne = arr ? jlen(arr) : 0;
        if (ne <= 0) { arena_free(&ea); arena_free(&a); continue; }
        // Year sanity check for multi-season candidates (guards against remakes).
        if (m->season_year > 0) {
            int any_dated = 0, year_close = 0;
            for (int i = 0; i < ne; i++) {
                const JVal *e = jidx(arr, (size_t)i);
                const char *ad = jstr(jobj_get(e, "episode_air_date"), NULL);
                if (ad && strlen(ad) >= 4) {
                    int y = atoi(ad);
                    if (y > 1900) { any_dated = 1; if (y >= m->season_year - 1 && y <= m->season_year + 1) year_close = 1; }
                }
            }
            if (any_dated && !year_close) {
                plog("cr: aid=%d candidate '%s' season %s rejected (year mismatch %d)",
                     m->id, cands[ci].title, season_id, m->season_year);
                arena_free(&ea); arena_free(&a);
                continue;
            }
        }
        int min_ep = 0;
        for (int i = 0; i < ne; i++) {
            const JVal *e = jidx(arr, (size_t)i);
            int en = (int)jint(jobj_get(e, "episode_number"), 0);
            if (en > 0 && (min_ep == 0 || en < min_ep)) min_ep = en;
        }
        int applied = 0;
        for (int i = 0; i < ne; i++) {
            const JVal *e = jidx(arr, (size_t)i);
            if (jbool(jobj_get(e, "is_clip"), 0)) continue;
            int seq = (int)jint(jobj_get(e, "sequence_number"), 0);
            if (seq <= 0) {
                int en = (int)jint(jobj_get(e, "episode_number"), 0);
                seq = en > 0 ? en - min_ep + 1 : i + 1;
            }
            if (seq <= 0 || seq > max_num) continue;
            EpsMeta *me = &meta[seq];
            char *tt = cr_clean_episode_title(jstr(jobj_get(e, "title"), NULL), seq);
            if (tt && *tt) { free(me->title); me->title = tt; applied = 1; } else free(tt);
            const char *desc = jstr(jobj_get(e, "description"), NULL);
            if (desc && *desc) { char *cd = clean_desc_dup(desc); if (cd && *cd) { free(me->description); me->description = cd; applied = 1; } else free(cd); }
            char *img = cr_pick_thumb(jobj_get(e, "images"));
            if (img && *img) { free(me->image_url); me->image_url = img; applied = 1; } else free(img);
            const char *ad = jstr(jobj_get(e, "episode_air_date"), NULL);
            if (!ad || !*ad) ad = jstr(jobj_get(e, "upload_date"), NULL);
            char *iso = cr_date_to_iso(ad);
            if (iso && *iso) { free(me->air_date); me->air_date = iso; applied = 1; } else free(iso);
            int dms = (int)jint(jobj_get(e, "duration_ms"), 0);
            if (dms > 0) { me->duration_ms = dms; applied = 1; }
        }
        plog("cr: aid=%d '%s' series=%s season=%s eps=%d applied=%d",
             m->id, m->title_en ? m->title_en : "", cands[ci].id, season_id, ne, applied);
        arena_free(&ea);
        arena_free(&a);
        if (applied) return 1;
    }
    plog("cr: aid=%d no usable season (cands=%d)", m->id, nc);
    return 0;
}

// ---------------------------------------------------------------- AniZip (TVDB) episodes
static const char *anizip_title_lookup(const JVal *t, const char *key) {
    if (!t || t->type != J_OBJ || !key) return NULL;
    const JVal *v = jobj_get(t, key);
    const char *s = v ? jstr(v, NULL) : NULL;
    return (s && *s) ? s : NULL;
}

static int anizip_apply_meta(const MediaInfo *m, int max_num, EpsMeta *meta) {
    if (!m || m->id <= 0 || max_num <= 0) return 0;
    char url[160];
    snprintf(url, sizeof(url), "https://api.ani.zip/mappings?anilist_id=%d", m->id);
    const char *hdrs[] = { "Accept: application/json" };
    HttpResponse r;
    int rc = http_request("GET", url, hdrs, 1, NULL, 0, 20, &r);
    if (rc != 0 || r.status != 200) {
        if (rc != 0 || r.status != 404) plog("az: aid=%d failed rc=%d status=%ld", m->id, rc, r.status);
        http_response_free(&r);
        return 0;
    }
    Arena a; arena_init(&a);
    JVal *root = json_parse(&a, r.data, r.len);
    http_response_free(&r);
    if (!root) { plog("az: aid=%d json parse failed", m->id); arena_free(&a); return 0; }
    const JVal *eps = jobj_get(root, "episodes");
    int applied = 0;
    for (int k = 0; eps && eps->type == J_OBJ && k < eps->count; k++) {
        const char *key = eps->keys ? eps->keys[k] : NULL;
        if (!key || !*key) continue;
        int all_digits = 1;
        for (const char *p = key; *p; p++) if (*p < '0' || *p > '9') { all_digits = 0; break; }
        if (!all_digits) continue;
        int num = atoi(key);
        if (num <= 0 || num > max_num) continue;
        const JVal *e = eps->items[k];
        if (!e || e->type != J_OBJ) continue;
        EpsMeta *me = &meta[num];
        const JVal *tv = jobj_get(e, "title");
        const char *ten = NULL, *talt = NULL;
        if (tv && tv->type == J_STR) {
            ten = jstr(tv, NULL);
        } else if (tv && tv->type == J_OBJ) {
            ten = anizip_title_lookup(tv, "en");
            if (!ten) ten = anizip_title_lookup(tv, "x-jat");
            static const char *alts[] = { "ja", "de", "fr", "es", "pt", "pt-BR", "it", "ru", "ko", "zh-Hans", "zh-Hant" };
            for (int ai = 0; ai < (int)(sizeof(alts) / sizeof(alts[0])); ai++) {
                const char *v = anizip_title_lookup(tv, alts[ai]);
                if (v && *v) { talt = v; break; }
            }
        }
        if (ten && *ten && (!me->title || !*me->title)) {
            free(me->title); me->title = str_dup(ten); applied++;
        }
        if (talt && *talt && (!me->alt_title || !*me->alt_title)) {
            free(me->alt_title); me->alt_title = str_dup(talt);
        }
        const char *ov = jstr(jobj_get(e, "overview"), NULL);
        if (ov && *ov && (!me->description || !*me->description)) {
            char *cd = clean_desc_dup(ov);
            if (cd && *cd) { free(me->description); me->description = cd; applied++; } else free(cd);
        }
        const char *img = jstr(jobj_get(e, "image"), NULL);
        if (img && *img && (!me->image_url || !*me->image_url)) {
            me->image_url = str_dup(img); applied++;
        }
        if (!me->air_date || !*me->air_date) {
            const char *ad = jstr(jobj_get(e, "airDate"), NULL);
            char *iso = cr_date_to_iso(ad);
            if (iso && *iso) { me->air_date = iso; applied++; } else free(iso);
        }
        int mins = (int)jint(jobj_get(e, "runtime"), 0);
        if (mins <= 0) mins = (int)jint(jobj_get(e, "length"), 0);
        if (mins > 0 && me->duration_ms <= 0) { me->duration_ms = mins * 60000; applied++; }
    }
    plog("az: aid=%d applied=%d", m->id, applied);
    arena_free(&a);
    return applied ? 1 : 0;
}

// ---------------------------------------------------------------- TVMaze fallback
static int tvmaze_is_anime(const JVal *show) {
    if (!show) return 0;
    const char *lang = jstr(jobj_get(show, "language"), "");
    if (strstr(lang, "Japanese")) return 1;
    const JVal *genres = jobj_get(show, "genres");
    for (int i = 0; genres && i < jlen(genres); i++) {
        const char *g = jstr(jidx(genres, (size_t)i), "");
        if (str_ieq(g, "Anime")) return 1;
    }
    return 0;
}

static int tvmaze_apply_meta(const MediaInfo *m, int n_eps, int max_num, EpsMeta *meta) {
    if (!m || max_num <= 0) return 0;
    int hint = parse_season_hint(m->title_en);
    if (!hint) hint = parse_season_hint(m->title_romaji);
    const char *queries[2] = { m->title_en, m->title_romaji };
    long show_id = 0;
    char show_name[160] = "";
    for (int qi = 0; qi < 2 && !show_id; qi++) {
        if (!queries[qi] || !*queries[qi]) continue;
        char *qs = url_encode(queries[qi], 0);
        if (!qs) continue;
        char url[1200];
        snprintf(url, sizeof(url), "https://api.tvmaze.com/search/shows?q=%s", qs);
        free(qs);
        const char *hdrs[] = { "Accept: application/json" };
        HttpResponse r;
        int rc = http_request("GET", url, hdrs, 1, NULL, 0, 20, &r);
        if (rc != 0 || r.status != 200) { http_response_free(&r); continue; }
        Arena a; arena_init(&a);
        JVal *root = json_parse(&a, r.data, r.len);
        http_response_free(&r);
        if (!root || root->type != J_ARR) { arena_free(&a); continue; }
        for (int i = 0; i < jlen(root) && i < 6 && !show_id; i++) {
            const JVal *item = jidx(root, (size_t)i);
            const JVal *show = jobj_get(item, "show");
            if (!show || show->type != J_OBJ) continue;
            if (!tvmaze_is_anime(show)) continue;
            long id = (long)jint(jobj_get(show, "id"), 0);
            if (id <= 0) continue;
            const char *prem = jstr(jobj_get(show, "premiered"), "");
            int py = (strlen(prem) >= 4) ? atoi(prem) : 0;
            if (m->season_year > 0 && py > 0 && hint == 0) {
                int diff = py - m->season_year;
                if (diff < 0) diff = -diff;
                if (diff > 1) continue;
            }
            show_id = id;
            snprintf(show_name, sizeof(show_name), "%s", jstr(jobj_get(show, "name"), ""));
        }
        arena_free(&a);
    }
    if (!show_id) { plog("tvm: aid=%d no show", m->id); return 0; }
    char url[512];
    snprintf(url, sizeof(url), "https://api.tvmaze.com/shows/%ld/episodes", show_id);
    const char *hdrs[] = { "Accept: application/json" };
    HttpResponse r;
    int rc = http_request("GET", url, hdrs, 1, NULL, 0, 20, &r);
    if (rc != 0 || r.status != 200) {
        plog("tvm: aid=%d episodes fetch failed rc=%d status=%ld", m->id, rc, r.status);
        http_response_free(&r);
        return 0;
    }
    Arena a; arena_init(&a);
    JVal *root = json_parse(&a, r.data, r.len);
    http_response_free(&r);
    if (!root || root->type != J_ARR) { arena_free(&a); return 0; }
    int n = jlen(root);
    int season_counts[64];
    memset(season_counts, 0, sizeof(season_counts));
    for (int i = 0; i < n; i++) {
        const JVal *e = jidx(root, (size_t)i);
        int sn = (int)jint(jobj_get(e, "season"), 0);
        if (sn >= 0 && sn < 64) season_counts[sn]++;
    }
    int target_season = 0;
    if (hint > 0 && hint < 64 && season_counts[hint] > 0) target_season = hint;
    else {
        int best_cnt = -1, best_diff = 1 << 30;
        for (int sn = 0; sn < 64; sn++) {
            if (!season_counts[sn]) continue;
            int diff = season_counts[sn] - n_eps;
            if (diff < 0) diff = -diff;
            if (diff < best_diff || (diff == best_diff && season_counts[sn] > best_cnt)) {
                best_diff = diff; best_cnt = season_counts[sn]; target_season = sn;
            }
        }
    }
    int applied = 0;
    for (int i = 0; i < n; i++) {
        const JVal *e = jidx(root, (size_t)i);
        int sn = (int)jint(jobj_get(e, "season"), 0);
        int num = (int)jint(jobj_get(e, "number"), 0);
        if (sn != target_season || num <= 0 || num > max_num) continue;
        EpsMeta *me = &meta[num];
        const char *name = jstr(jobj_get(e, "name"), NULL);
        if (name && *name && (!me->title || !*me->title)) {
            me->title = str_dup(name); applied++;
        }
        const char *sum = jstr(jobj_get(e, "summary"), NULL);
        if (sum && *sum && (!me->description || !*me->description)) {
            char *cd = clean_desc_dup(sum);
            if (cd && *cd) { me->description = cd; applied++; } else free(cd);
        }
        const JVal *img = jobj_get(e, "image");
        const char *isrc = img ? jstr(jobj_get(img, "original"), NULL) : NULL;
        if (!isrc) isrc = img ? jstr(jobj_get(img, "medium"), NULL) : NULL;
        if (isrc && *isrc && (!me->image_url || !*me->image_url)) {
            me->image_url = str_dup(isrc); applied++;
        }
        if (!me->air_date || !*me->air_date) {
            const char *ad = jstr(jobj_get(e, "airdate"), NULL);
            char *iso = cr_date_to_iso(ad);
            if (iso && *iso) { me->air_date = iso; applied++; } else free(iso);
        }
        int mins = (int)jint(jobj_get(e, "runtime"), 0);
        if (mins > 0 && me->duration_ms <= 0) { me->duration_ms = mins * 60000; applied++; }
    }
    plog("tvm: aid=%d show=%ld '%s' season=%d eps=%d applied=%d",
         m->id, show_id, show_name, target_season, n, applied);
    arena_free(&a);
    return applied ? 1 : 0;
}

// ---------------------------------------------------------------- merged metadata cache
static int meta_load_cache(int aid, EpsMeta *meta, int max_num, int n_eps) {
    char key[48];
    snprintf(key, sizeof(key), "emeta:%d", aid);
    char *raw = NULL; size_t rlen = 0;
    if (!cache_get(key, &raw, &rlen)) return 0;
    Arena a; arena_init(&a);
    JVal *root = json_parse(&a, raw, rlen);
    free(raw);
    if (!root || root->type != J_OBJ) { arena_free(&a); return 0; }
    int cc = (int)jint(jobj_get(root, "count"), -1);
    int mm = (int)jint(jobj_get(root, "max"), -1);
    if (cc != n_eps || mm != max_num) { arena_free(&a); return 0; }
    const JVal *eps = jobj_get(root, "eps");
    for (int k = 0; eps && eps->type == J_OBJ && k < eps->count; k++) {
        const char *key = eps->keys ? eps->keys[k] : NULL;
        if (!key) continue;
        int num = atoi(key);
        if (num <= 0 || num > max_num) continue;
        const JVal *e = eps->items[k];
        if (!e || e->type != J_OBJ) continue;
        const char *t = jstr(jobj_get(e, "t"), NULL);
        const char *d = jstr(jobj_get(e, "d"), NULL);
        const char *im = jstr(jobj_get(e, "i"), NULL);
        const char *ad = jstr(jobj_get(e, "a"), NULL);
        if (t && *t) { free(meta[num].title); meta[num].title = str_dup(t); }
        if (d && *d) { free(meta[num].description); meta[num].description = str_dup(d); }
        if (im && *im) { free(meta[num].image_url); meta[num].image_url = str_dup(im); }
        if (ad && *ad) { free(meta[num].air_date); meta[num].air_date = str_dup(ad); }
        int ms = (int)jint(jobj_get(e, "ms"), 0);
        if (ms > 0) meta[num].duration_ms = ms;
    }
    arena_free(&a);
    return 1;
}

static void meta_store_cache(int aid, const EpsMeta *meta, int max_num, int n_eps) {
    StrBuf sb; sb_init(&sb);
    sb_printf(&sb, "{\"v\":1,\"count\":%d,\"max\":%d,\"eps\":{", n_eps, max_num);
    int first = 1, any_title = 0;
    for (int num = 1; num <= max_num; num++) {
        const EpsMeta *me = &meta[num];
        int has_t = me->title && *me->title;
        int has_d = me->description && *me->description;
        int has_i = me->image_url && *me->image_url;
        int has_a = me->air_date && *me->air_date;
        if (has_t) any_title = 1;
        if (!has_t && !has_d && !has_i && !has_a && me->duration_ms <= 0) continue;
        if (!first) sb_putc(&sb, ',');
        first = 0;
        sb_printf(&sb, "\"%d\":{", num);
        int f2 = 1;
        if (has_t) { sb_puts(&sb, "\"t\":"); sb_json_str(&sb, me->title); f2 = 0; }
        if (has_d) { if (!f2) sb_putc(&sb, ','); sb_puts(&sb, "\"d\":"); sb_json_str(&sb, me->description); f2 = 0; }
        if (has_i) { if (!f2) sb_putc(&sb, ','); sb_puts(&sb, "\"i\":"); sb_json_str(&sb, me->image_url); f2 = 0; }
        if (has_a) { if (!f2) sb_putc(&sb, ','); sb_puts(&sb, "\"a\":"); sb_json_str(&sb, me->air_date); f2 = 0; }
        if (me->duration_ms > 0) { if (!f2) sb_putc(&sb, ','); sb_printf(&sb, "\"ms\":%d", me->duration_ms); }
        sb_putc(&sb, '}');
    }
    sb_puts(&sb, "}}");
    char key[48];
    snprintf(key, sizeof(key), "emeta:%d", aid);
    int ttl = any_title ? 21600 : 1800;
    if (sb.buf && sb.len) cache_put(key, sb.buf, sb.len, ttl);
    sb_free(&sb);
}

// allow_fetch=0: apply the merged-metadata SD cache only (a few ms); on a miss
// leave the KAA metadata as-is and return 0 so the caller can queue background
// enrichment instead of blocking the request on Crunchyroll/AniZip/TVMaze.
// Returns 1 when merged metadata was applied.
static int enrich_episodes_internal(const MediaInfo *m, ProviderEpisode *eps, int n, int allow_fetch) {
    if (!m || !eps || n <= 0) return 0;
    int max_num = 0;
    for (int i = 0; i < n; i++) if (eps[i].number > max_num) max_num = eps[i].number;
    if (max_num <= 0) return 0;
    EpsMeta *meta = (EpsMeta *)calloc((size_t)max_num + 1, sizeof(EpsMeta));
    if (!meta) return 0;
    for (int i = 0; i < n; i++) {
        int num = eps[i].number;
        if (num <= 0 || num > max_num) continue;
        if (eps[i].title && *eps[i].title) meta[num].title = str_dup(eps[i].title);
        if (eps[i].description && *eps[i].description) meta[num].description = str_dup(eps[i].description);
        if (eps[i].image_url && *eps[i].image_url) meta[num].image_url = str_dup(eps[i].image_url);
        if (eps[i].air_date && *eps[i].air_date) meta[num].air_date = str_dup(eps[i].air_date);
        if (eps[i].duration_ms > 0) meta[num].duration_ms = eps[i].duration_ms;
    }
    int hit = meta_load_cache(m->id, meta, max_num, n);
    if (!hit && !allow_fetch) {
        meta_free_all(meta, max_num);
        return 0;
    }
    if (!hit) {
        int cr = cr_apply_meta(m, n, max_num, meta);
        int complete = 1;
        for (int i = 0; i < n; i++) {
            int num = eps[i].number;
            if (num <= 0 || num > max_num) continue;
            EpsMeta *me = &meta[num];
            if (!me->title || !me->description || !me->image_url || !me->air_date || me->duration_ms <= 0) { complete = 0; break; }
        }
        int az = 0;
        if (!complete) {
            az = anizip_apply_meta(m, max_num, meta);
            complete = 1;
            for (int i = 0; i < n; i++) {
                int num = eps[i].number;
                if (num <= 0 || num > max_num) continue;
                EpsMeta *me = &meta[num];
                if (!me->title || !me->description || !me->image_url || !me->air_date || me->duration_ms <= 0) { complete = 0; break; }
            }
        }
        int need_tvm = 0;
        if (!complete) {
            for (int i = 0; i < n && !need_tvm; i++) {
                int num = eps[i].number;
                if (num <= 0 || num > max_num) continue;
                if (!meta[num].title && !meta[num].alt_title) need_tvm = 1;
                if (!meta[num].description) need_tvm = 1;
            }
        }
        int tvm = need_tvm ? tvmaze_apply_meta(m, n, max_num, meta) : 0;
        for (int num = 1; num <= max_num; num++) {
            if ((!meta[num].title || !*meta[num].title) && meta[num].alt_title && *meta[num].alt_title) {
                meta[num].title = meta[num].alt_title;
                meta[num].alt_title = NULL;
            }
        }
        meta_store_cache(m->id, meta, max_num, n);
        plog("epmeta: aid=%d eps=%d max=%d cr=%d az=%d tvm=%d", m->id, n, max_num, cr, az, tvm);
    }
    for (int i = 0; i < n; i++) {
        int num = eps[i].number;
        if (num <= 0 || num > max_num) continue;
        EpsMeta *me = &meta[num];
        if (me->title && *me->title) { free(eps[i].title); eps[i].title = str_dup(me->title); }
        if (me->description && *me->description) { free(eps[i].description); eps[i].description = str_dup(me->description); }
        if (me->image_url && *me->image_url) { free(eps[i].image_url); eps[i].image_url = str_dup(me->image_url); }
        if (me->air_date && *me->air_date) { free(eps[i].air_date); eps[i].air_date = str_dup(me->air_date); }
        if (me->duration_ms > 0) eps[i].duration_ms = me->duration_ms;
    }
    meta_free_all(meta, max_num);
    return 1;
}

void provider_enrich_episodes(const MediaInfo *m, ProviderEpisode *eps, int n) {
    enrich_episodes_internal(m, eps, n, 1);
}

void provider_episode_free(ProviderEpisode *ep) {
    if (!ep) return;
    free(ep->show_slug); free(ep->ep_slug); free(ep->title);
    free(ep->description); free(ep->image_url); free(ep->air_date);
    memset(ep, 0, sizeof(*ep));
}

static void copy_provider_episode(ProviderEpisode *dst, const ProviderEpisode *src) {
    memset(dst, 0, sizeof(*dst));
    dst->show_slug = src->show_slug ? str_dup(src->show_slug) : NULL;
    dst->number = src->number;
    dst->ep_slug = src->ep_slug ? str_dup(src->ep_slug) : NULL;
    dst->title = src->title ? str_dup(src->title) : NULL;
    dst->description = src->description ? str_dup(src->description) : NULL;
    dst->image_url = src->image_url ? str_dup(src->image_url) : NULL;
    dst->air_date = src->air_date ? str_dup(src->air_date) : NULL;
    dst->duration_ms = src->duration_ms;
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

// Shared by provider_episodes and provider_prewarm_step. Resolves AniList media
// -> KAA slug -> episode list and assembles ProviderEpisode[] from KAA data only
// (no Crunchyroll/AniZip/TVMaze enrichment). On success *out_m (caller-owned,
// full detail) is also set so the caller can enrich afterwards. On failure the
// returned m/slug are freed and only rc is meaningful.
static int provider_episodes_raw(int aid, MediaInfo **out_m, ProviderEpisode **out_eps,
                                 int *out_count, char **out_show_slug) {
    if (out_m) *out_m = NULL;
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
    if (rc == -4) {
        // KAA search succeeded but found no confident match -> this show has no
        // (resolvable) KAA source; mark it so feeds stop offering it.
        provider_mark_unplayable(aid);
        media_free(m);
        if (slug) free(slug);
        return -2;
    }
    if (rc != 0 || !slug) { media_free(m); if (slug) free(slug); return -2; }
    KaaEpisode *eps = NULL; int n = 0;
    if (kaa_fetch_episodes(slug, aid, &eps, &n) != 0) { free(slug); media_free(m); return -3; }
    if (n == 0) {
        // A KAA match with no episodes cannot be played; mark it so feeds stop
        // offering it (e.g. 220211 "Three-Body..." rc=-4).
        provider_mark_unplayable(aid);
        kaa_episodes_free(eps, n);
        free(slug);
        media_free(m);
        return -4;
    }
    ProviderEpisode *out = (ProviderEpisode *)calloc((size_t)n, sizeof(ProviderEpisode));
    if (!out) { kaa_episodes_free(eps, n); free(slug); media_free(m); return -5; }
    for (int i = 0; i < n; i++) {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "ep-%d-%s", eps[i].number, eps[i].slug);
        out[i].show_slug = str_dup(slug);
        out[i].number = eps[i].number;
        out[i].ep_slug = str_dup(tmp);
        out[i].title = str_dup(eps[i].title ? eps[i].title : "");
        out[i].description = eps[i].description ? str_dup(eps[i].description) : NULL;
        out[i].image_url = eps[i].image_url ? str_dup(eps[i].image_url) : NULL;
        out[i].air_date = eps[i].air_date ? str_dup(eps[i].air_date) : NULL;
        out[i].duration_ms = eps[i].duration_ms;
    }
    kaa_episodes_free(eps, n);
    if (out_m) *out_m = m; else media_free(m);
    if (out_show_slug) *out_show_slug = slug; else free(slug);
    *out_eps = out;
    *out_count = n;
    return 0;
}

int provider_episodes(int aid, ProviderEpisode **out_eps, int *out_count, char **out_show_slug) {
    MediaInfo *m = NULL;
    ProviderEpisode *eps = NULL; int n = 0; char *slug = NULL;
    int rc = provider_episodes_raw(aid, &m, &eps, &n, &slug);
    if (rc != 0) return rc;
    // Apply merged metadata from the SD cache only (a few ms). On a miss, keep
    // the KAA titles/thumbnails and queue background enrichment (idle prewarm)
    // instead of blocking this request on Crunchyroll/AniZip/TVMaze lookups —
    // those took 1-3 s per season and multiplied across merged seasons.
    if (!enrich_episodes_internal(m, eps, n, 0))
        provider_prewarm_enqueue(aid);
    media_free(m);
    if (out_show_slug) *out_show_slug = slug; else free(slug);
    *out_eps = eps;
    *out_count = n;
    return 0;
}

int provider_episode_get(int aid, int number, ProviderEpisode *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    ProviderEpisode *eps = NULL; int n = 0; char *slug = NULL;
    int rc = provider_episodes(aid, &eps, &n, &slug);
    free(slug);
    if (rc != 0) return rc;
    int idx = -1;
    for (int i = 0; i < n; i++) if (eps[i].number == number) { idx = i; break; }
    if (idx < 0) {
        for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
        free(eps);
        return -6;
    }
    copy_provider_episode(out, &eps[idx]);
    for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
    free(eps);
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
        for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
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
        for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
        free(eps); free(slug);
        return -7;
    }
    free(server);
    rc = krussdomi_fetch_info(player_url, out_info);
    free(player_url);
    if (rc != 0) {
        for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
        free(eps); free(slug);
        return -8;
    }
    if (out_ep) {
        copy_provider_episode(out_ep, &eps[idx]);
        if (out_ep->show_slug) free(out_ep->show_slug);
        out_ep->show_slug = str_dup(slug);
    }
    if (out_show_slug) *out_show_slug = slug; else free(slug);
    for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
    free(eps);
    return 0;
}

int provider_play_by_eid(const char *eid, KrussInfo *out_info, char **out_show_slug, int *out_number) {
    int aid = 0, num = 0; char cat[16] = "sub";
    if (parse_eid(eid, &aid, &num, cat, sizeof(cat)) != 0) return -1;
    if (out_number) *out_number = num;
    return provider_play(aid, num, out_info, NULL, out_show_slug);
}

// ---------------------------------------------------------------- prewarm + unplayable set
//
// When the client loads home/browse/search, every show it is looking at flows
// through media_cache_put(), which pushes the show id onto a ring (see
// provider_prewarm_enqueue). On idle ticks the single-threaded server calls
// provider_prewarm_step() to warm one show's metadata caches, so opening a show
// later does not stall on cold upstream lookups. The work is split into two
// one-show units (detail+episode list, then enrichment) and heavy shows are
// skipped so a prewarm never freezes the accept loop for long.
//
// A KAA match with zero episodes is remembered as unplayable (persisted to SD)
// so home/browse/search stop offering it (e.g. 220211).

// Episode pages are fetched in parallel now, so warming a few-hundred-episode
// show costs ~one round-trip wave. Only truly huge ongoing shows (One Piece,
// ~1200 eps / 12 pages) are left for on-demand crawling. The old 120-eps/3-page
// guard excluded Black Clover (170), Naruto (220) and Shippuden (500) — the
// shows actually watched — so they stayed cold and their detail pages stalled.
#define PREWARM_MAX_EPISODES 600
#define PREWARM_MAX_PAGES 8
#define PREWARM_QUEUE_N 256
#define NOPLAY_PATH "/kaihen/crunchybridge-noplay.txt"

static int g_pw_queue[PREWARM_QUEUE_N];
static int g_pw_head = 0;
static int g_pw_count = 0;
static int g_pw_in_progress = 0;   // suppress re-enqueue while prewarming

// In-flight prewarm state: phase 0 = none, phase 1 = episode list ready, enrich next.
static struct {
    int phase;
    MediaInfo *m;
    ProviderEpisode *eps;
    int n;
} g_pw;

static int g_noplay[256];
static int g_noplay_count = 0;

static int emeta_cached(int aid) {
    if (aid <= 0) return 0;
    char key[48];
    snprintf(key, sizeof(key), "emeta:%d", aid);
    char *raw = NULL; size_t rlen = 0;
    int hit = cache_get(key, &raw, &rlen);
    free(raw);
    return hit;
}

static void load_unplayable(void) {
    char buf[4096];
    int n = sd_read_text(NOPLAY_PATH, buf, sizeof(buf));
    if (n <= 0) return;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line && g_noplay_count < 256;
         line = strtok_r(NULL, "\n", &save)) {
        int aid = atoi(line);
        if (aid > 0) {
            int dup = 0;
            for (int i = 0; i < g_noplay_count; i++) if (g_noplay[i] == aid) { dup = 1; break; }
            if (!dup) g_noplay[g_noplay_count++] = aid;
        }
    }
    if (g_noplay_count) plog("provider: loaded %d unplayable ids", g_noplay_count);
}

void provider_mark_unplayable(int aid) {
    if (aid <= 0) return;
    for (int i = 0; i < g_noplay_count; i++) if (g_noplay[i] == aid) return;
    if (g_noplay_count >= 256) return;
    g_noplay[g_noplay_count++] = aid;
    StrBuf sb; sb_init(&sb);
    for (int i = 0; i < g_noplay_count; i++) sb_printf(&sb, "%d\n", g_noplay[i]);
    sd_write_text(NOPLAY_PATH, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
    plog("provider: marked %d unplayable", aid);
}

int provider_is_unplayable(int aid) {
    if (aid <= 0) return 0;
    for (int i = 0; i < g_noplay_count; i++) if (g_noplay[i] == aid) return 1;
    return 0;
}

void provider_prewarm_enqueue(int aid) {
    if (aid <= 0 || g_pw_in_progress) return;
    for (int i = 0; i < g_pw_count; i++) {
        if (g_pw_queue[(g_pw_head + i) % PREWARM_QUEUE_N] == aid) return;
    }
    if (g_pw_count >= PREWARM_QUEUE_N) return;
    g_pw_queue[(g_pw_head + g_pw_count) % PREWARM_QUEUE_N] = aid;
    g_pw_count++;
}

// Warm one unit of prewarm work. Returns 1 when it did something, 0 when there
// is nothing left to do.
int provider_prewarm_step(void) {
    // Phase B: enrich the episode list gathered on the previous step.
    if (g_pw.phase == 1) {
        g_pw_in_progress = 1;
        if (g_pw.m && g_pw.eps && g_pw.n > 0) {
            provider_enrich_episodes(g_pw.m, g_pw.eps, g_pw.n);
        }
        for (int i = 0; i < g_pw.n; i++) provider_episode_free(&g_pw.eps[i]);
        free(g_pw.eps);
        media_free(g_pw.m);
        memset(&g_pw, 0, sizeof(g_pw));
        g_pw_in_progress = 0;
        return 1;
    }

    // Phase A: pop the next eligible show and fetch its episode list.
    g_pw_in_progress = 1;
    while (g_pw_count > 0) {
        int aid = g_pw_queue[g_pw_head];
        g_pw_head = (g_pw_head + 1) % PREWARM_QUEUE_N;
        g_pw_count--;
        if (provider_is_unplayable(aid)) continue;
        if (emeta_cached(aid)) continue;          // already enriched this session/reboot

        // Cheap size checks before the expensive crawl.
        MediaInfo *m = anilist_fetch(aid, 1);
        if (!m) continue;
        if (m->episodes > PREWARM_MAX_EPISODES) { media_free(m); continue; }
        char *slug = NULL;
        int rs = kaa_resolve_slug(m, &slug, NULL);
        if (rs == 0 && slug && kaa_episode_pages(slug) > PREWARM_MAX_PAGES) {
            // Huge ongoing show (e.g. One Piece): leave it for on-demand crawling.
            free(slug); media_free(m); continue;
        }
        free(slug);
        media_free(m);

        // Fetch and assemble the episode list (providers_episodes_raw marks the
        // show unplayable on a zero-episode KAA match). mf/eps are caller-owned.
        MediaInfo *mf = NULL; ProviderEpisode *eps = NULL; int n = 0; char *ssl = NULL;
        int rc = provider_episodes_raw(aid, &mf, &eps, &n, &ssl);
        free(ssl);
        if (rc != 0) continue;
        g_pw.phase = 1;
        g_pw.m = mf;
        g_pw.eps = eps;
        g_pw.n = n;
        g_pw_in_progress = 0;
        return 1;
    }
    g_pw_in_progress = 0;
    return 0;
}
