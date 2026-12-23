// AniList metadata + Kickassanime (kaa.al) + Krussdomi provider client.
#ifndef ONDEVICE_PROVIDER_H
#define ONDEVICE_PROVIDER_H

#include <stddef.h>

typedef struct {
    int id;
    char *title_en;
    char *title_romaji;
    char *title_native;
    char *cover_large;
    char *cover_xl;
    char *banner;
    char *description;
    char *format;
    char *status;
    char *season;
    int episodes;
    int duration;       // minutes per episode (AniList `duration`)
    int season_year;
    int is_adult;
    int start_y, start_m, start_d;
    char *genres[8];
    int ngenres;
    char *studio;
    int prequel_id;     // AniList id of the immediately preceding TV/ONA/OVA season (0 = none)
    int sequel_id;      // AniList id of the immediately following TV/ONA/OVA season (0 = none)
} MediaInfo;

typedef struct {
    char *slug;
    char *title;
    char *title_en;
    char *title_original;
    char *watch_uri;
    char *poster;
    char *type;         // tv / movie / ova / ...
    char *status;
    int year;
    int episode_duration; // seconds
    int has_dub;
} KaaShow;

typedef struct {
    int number;
    char *slug;        // short episode hash slug
    char *title;
    char *description;
    char *image_url;   // episode thumbnail (Crunchyroll/KAA/TVDB/TVMaze)
    char *air_date;    // ISO-8601 UTC, e.g. 2026-10-05T00:00:00Z
    int duration_ms;
} KaaEpisode;

typedef struct {
    char *language;    // e.g. eng
    char *name;        // e.g. English
    char *url;
} KaaSubtitle;

typedef struct {
    char *manifest_url;
    KaaSubtitle *subs;
    int nsubs;
    char *title;
} KrussInfo;

void provider_init(void);

// ---------------------------------------------------------------- MediaInfo
void media_free(MediaInfo *m);
MediaInfo *media_copy(const MediaInfo *m);
const char *media_title(const MediaInfo *m);
const char *media_pick_title(const MediaInfo *m, int which); // 0 en, 1 romaji, 2 native

// Persistent in-memory media cache (populated by catalog/search/detail calls).
void media_cache_put(const MediaInfo *m);
MediaInfo *media_cache_get(int id); // returns a copy or NULL

// ---------------------------------------------------------------- AniList
MediaInfo *anilist_fetch(int id, int full);
int anilist_search(const char *query, int page, int per_page,
                   MediaInfo ***out_items, int *out_count, int *out_total);
int anilist_collection(const char *sort, const char *status_filter, int page, int per_page,
                       MediaInfo ***out_items, int *out_count, int *out_total);
int anilist_recommendations(int id, MediaInfo ***out_items, int *out_count);
void media_list_free(MediaInfo **items, int count);

// ---------------------------------------------------------------- KAA (kaa.al)
int kaa_resolve_slug(const MediaInfo *m, char **out_slug, double *out_score);
int kaa_fetch_show(const char *slug, KaaShow *out);
void kaa_show_free(KaaShow *s);
int kaa_fetch_episodes(const char *slug, int aid_hint, KaaEpisode **out_eps, int *out_count);
void kaa_episodes_free(KaaEpisode *eps, int count);

// Sea: episode servers -> krussdomi player URL.
int kaa_fetch_player_url(const char *show_slug, int number, const char *ep_short_slug,
                         char **out_url, char **out_server);

// Fetch the Krussdomi cat-player HTML and parse manifest + subtitle list.
int krussdomi_fetch_info(const char *player_url, KrussInfo *out);
void kruss_info_free(KrussInfo *ki);
const KaaSubtitle *kruss_pick_english(const KrussInfo *ki);

// ---------------------------------------------------------------- season grouping
// AniList stores sequel seasons as separate Media entries linked by SEQUEL/PREQUEL.
// These collapse them into one ordered franchisor chain so a show like
// "Dan Da Dan" is one series with seasons instead of several separate titles.
// Strip a title's "Season N"/"2nd Season"/"Cour N"/"Part N"/(year) suffix to a
// usable franchise key (used for cheap card dedup; malloc result).
char *strip_title_suffix_dup(const char *s);
int provider_series_root(int aid);                                // earliest season (follows prequels)
// Warm all seasons' KAA episode pages into the SD cache in parallel, so the
// client's serial per-season episode requests hit cache. Call at seasons-list time.
void provider_prefetch_series(int aid);
// Ordered season AniList ids, earliest first. On success *out_parts is malloc'd
// (free it) and *out_count is set (>=1). Returns 0 / -1. Cached per root.
int provider_series_parts(int aid, int **out_parts, int *out_count);

// ---------------------------------------------------------------- provider episode flow (cached)
typedef struct {
    char *show_slug;
    int number;
    char *ep_slug;        // full slug ep-N-hash (for episode API URL)
    char *title;
    char *description;
    char *image_url;
    char *air_date;
    int duration_ms;
} ProviderEpisode;

// Resolve AniList media -> KAA slug -> episode list (cached per aid for a few
// minutes). Fast path: applies merged metadata from the SD cache only; on a
// miss the list carries KAA titles/thumbnails and background enrichment is
// queued (idle prewarm), so the request never blocks on Crunchyroll/AniZip/TVMaze.
int provider_episodes(int aid, ProviderEpisode **out_eps, int *out_count, char **out_show_slug);
// Merge Crunchyroll/AniZip/TVMaze metadata into a ProviderEpisode list (fills the
// `emeta:<aid>` SD cache). Public so the idle prewarm can call it separately.
void provider_enrich_episodes(const MediaInfo *m, ProviderEpisode *eps, int n);
// Resolve a single episode's krussdomi player URL + manifest/subtitles.
int provider_play(int aid, int number, KrussInfo *out_info, ProviderEpisode *out_ep, char **out_show_slug);
// Resolve manifest + subtitle URL directly from a show slug + episode number (used by HLS layer).
int provider_play_by_eid(const char *eid, KrussInfo *out_info, char **out_show_slug, int *out_number);

// Single-episode metadata lookup (cached via provider_episodes + merged metadata cache).
int provider_episode_get(int aid, int number, ProviderEpisode *out);
void provider_episode_free(ProviderEpisode *ep);

// ---------------------------------------------------------------- idle prewarm + playability
// Queue a show to have its metadata caches warmed in idle time (called by the
// media cache whenever the client is shown a new show).
void provider_prewarm_enqueue(int aid);
// Warm one unit of prewarm work; returns 1 if it did anything, 0 if the queue
// is empty. Called from the server idle loop, one call per idle tick.
int provider_prewarm_step(void);
// Shows whose KAA match has zero episodes (cannot play) are remembered here.
int provider_is_unplayable(int aid);
void provider_mark_unplayable(int aid);

#endif
