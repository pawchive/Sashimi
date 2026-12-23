#include "wasabi.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ACCOUNT_ID "11111111-1111-4111-8111-111111111111"
#define PROFILE_ID "22222222-2222-4222-8222-222222222222"
#define AUDIO_SUB "ja-JP"
#define AUDIO_DUB "en-US"
#define COUNTRY "US"

static void wjkey(StrBuf *sb, const char *k) { sb_json_str(sb, k); sb_putc(sb, ':'); }
static void wjstr(StrBuf *sb, const char *k, const char *v) { wjkey(sb, k); sb_json_str(sb, v ? v : ""); }
static void wjintv(StrBuf *sb, const char *k, long long v) { wjkey(sb, k); sb_printf(sb, "%lld", v); }
static void wjboolv(StrBuf *sb, const char *k, int v) { wjkey(sb, k); sb_puts(sb, v ? "true" : "false"); }
static void jkv(StrBuf *sb, const char *k) { wjkey(sb, k); sb_putc(sb, '{'); sb_putc(sb, '}'); }

static void img_obj(StrBuf *sb, const char *url, int w, int h, const char *type) {
    sb_putc(sb, '{');
    wjintv(sb, "width", w); sb_putc(sb, ',');
    wjintv(sb, "height", h); sb_putc(sb, ',');
    wjstr(sb, "type", type); sb_putc(sb, ',');
    wjstr(sb, "source", url); sb_putc(sb, ',');
    wjstr(sb, "source_http", url);
    sb_putc(sb, '}');
}

static void img_array(StrBuf *sb, const char *url, int bw, int bh, const char *type) {
    sb_putc(sb, '[');
    for (int i = 0; i < 8; i++) {
        if (i) sb_putc(sb, ',');
        img_obj(sb, url, bw * (i + 1), bh * (i + 1), type);
    }
    sb_putc(sb, ']');
}

// Grid cards normally point at the smaller "large" cover (see wasabi_set_card_cover_xl).
static int g_card_cover_xl = 0;

void wasabi_set_card_cover_xl(int use_extra_large) {
    g_card_cover_xl = use_extra_large ? 1 : 0;
}

static const char *pick_cover(const MediaInfo *m, int hires) {
    if (!m) return "";
    const char *xl = m->cover_xl ? m->cover_xl : "";
    const char *lg = m->cover_large ? m->cover_large : "";
    if (hires) return *xl ? xl : lg;
    return *lg ? lg : xl;
}

static void append_image_map(StrBuf *sb, const MediaInfo *m, const char *image_url, int hires) {
    const char *cover = pick_cover(m, hires);
    const char *banner = (m && m->banner && m->banner[0]) ? m->banner : cover;
    const char *thumb = (image_url && *image_url) ? image_url : cover;
    sb_putc(sb, '{');
    wjkey(sb, "thumbnail"); img_array(sb, thumb, 320, 180, "thumbnail"); sb_putc(sb, ',');
    wjkey(sb, "poster_tall"); img_array(sb, cover, 210, 315, "poster_tall"); sb_putc(sb, ',');
    wjkey(sb, "poster_wide"); img_array(sb, banner, 960, 540, "poster_wide");
    sb_putc(sb, '}');
}

void wasabi_append_images(StrBuf *sb, const MediaInfo *m) {
    // Grid cards: AniList's "large" cover is about a third of the bytes of
    // "extraLarge" and large enough for a card, so rows load much faster.
    append_image_map(sb, m, NULL, g_card_cover_xl ? 1 : 0);
}

void wasabi_append_images_hi(StrBuf *sb, const MediaInfo *m) {
    // Full-resolution map for the series detail page.
    append_image_map(sb, m, NULL, 1);
}

void wasabi_append_episode_images(StrBuf *sb, const MediaInfo *m, const char *image_url) {
    append_image_map(sb, m, image_url, g_card_cover_xl ? 1 : 0);
}

static void append_date(StrBuf *sb, const MediaInfo *m) {
    int y = m ? m->start_y : 0;
    int mo = m ? m->start_m : 0;
    int d = m ? m->start_d : 0;
    if (!y) y = 2000;
    if (!mo) mo = 1;
    if (!d) d = 1;
    char buf[48];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT00:00:00Z", y, mo, d);
    sb_json_str(sb, buf);
}

static void append_string_array(StrBuf *sb, char *const *arr, int n) {
    sb_putc(sb, '[');
    for (int i = 0; i < n; i++) {
        if (i) sb_putc(sb, ',');
        sb_json_str(sb, arr[i]);
    }
    sb_putc(sb, ']');
}

// ---------------------------------------------------------------- series / season
void wasabi_series_object(StrBuf *sb, const MediaInfo *m) {
    const char *title = media_title(m);
    char *slug = slugify_dup(title);
    char *desc = clean_desc_dup(m ? m->description : "");
    char sid[32]; snprintf(sid, sizeof(sid), "%d", m ? m->id : 0);
    int is_mature = m ? m->is_adult : 0;
    const char *studio = (m && m->studio) ? m->studio : "";
    sb_putc(sb, '{');
    wjstr(sb, "id", sid); sb_putc(sb, ',');
    wjstr(sb, "channel_id", "crunchyroll"); sb_putc(sb, ',');
    wjstr(sb, "title", title); sb_putc(sb, ',');
    wjstr(sb, "slug_title", slug); sb_putc(sb, ',');
    wjstr(sb, "description", desc); sb_putc(sb, ',');
    wjstr(sb, "promo_title", ""); sb_putc(sb, ',');
    wjstr(sb, "promo_description", ""); sb_putc(sb, ',');
    wjstr(sb, "type", "series"); sb_putc(sb, ',');
    wjstr(sb, "slug", slug); sb_putc(sb, ',');
    wjkey(sb, "images"); wasabi_append_images(sb, m); sb_putc(sb, ',');
    wjkey(sb, "series_metadata");
    sb_putc(sb, '{');
    wjstr(sb, "extended_description", desc); sb_putc(sb, ',');
    wjintv(sb, "episode_count", m ? m->episodes : 0); sb_putc(sb, ',');
    wjintv(sb, "season_count", 1); sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjkey(sb, "maturity_ratings"); sb_puts(sb, "[\"14\"]"); sb_putc(sb, ',');
    wjkey(sb, "content_descriptors"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjboolv(sb, "is_mature", is_mature); sb_putc(sb, ',');
    wjboolv(sb, "mature_blocked", 0); sb_putc(sb, ',');
    wjboolv(sb, "is_subbed", 1); sb_putc(sb, ',');
    wjboolv(sb, "is_dubbed", 0); sb_putc(sb, ',');
    wjkey(sb, "tenant_categories"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjstr(sb, "director", ""); sb_putc(sb, ',');
    wjstr(sb, "studio", studio); sb_putc(sb, ',');
    wjkey(sb, "awards"); sb_puts(sb, "[]");
    sb_putc(sb, '}'); sb_putc(sb, ',');
    wjkey(sb, "last_public"); append_date(sb, m); sb_putc(sb, ',');
    char lrk[64]; snprintf(lrk, sizeof(lrk), "/cms/v2/en-US/series/%s", sid);
    wjstr(sb, "linked_resource_key", lrk); sb_putc(sb, ',');
    wjstr(sb, "recent_audio_locale", AUDIO_SUB); sb_putc(sb, ',');
    wjstr(sb, "recent_variant", "");
    sb_putc(sb, '}');
    free(slug); free(desc);
}

void wasabi_series_info_v2(StrBuf *sb, const MediaInfo *m) {
    const char *title = media_title(m);
    char *desc = clean_desc_dup(m ? m->description : "");
    char sid[32]; snprintf(sid, sizeof(sid), "%d", m ? m->id : 0);
    sb_putc(sb, '{');
    wjstr(sb, "id", sid); sb_putc(sb, ',');
    wjstr(sb, "title", title); sb_putc(sb, ',');
    wjstr(sb, "description", desc); sb_putc(sb, ',');
    wjkey(sb, "keywords");
    if (m) append_string_array(sb, m->genres, m->ngenres); else sb_puts(sb, "[]");
    sb_putc(sb, ',');
    wjboolv(sb, "is_mature", m ? m->is_adult : 0); sb_putc(sb, ',');
    wjboolv(sb, "is_subbed", 1); sb_putc(sb, ',');
    wjboolv(sb, "is_dubbed", 0); sb_putc(sb, ',');
    wjkey(sb, "maturity_ratings"); sb_puts(sb, "[\"14\"]"); sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjkey(sb, "images"); wasabi_append_images_hi(sb, m); sb_putc(sb, ',');
    wjkey(sb, "audio_locales"); sb_puts(sb, "[\"" AUDIO_SUB "\"]"); sb_putc(sb, ',');
    wjkey(sb, "subtitle_locales"); sb_puts(sb, "[\"en-US\"]"); sb_putc(sb, ',');
    wjstr(sb, "content_provider", "crunchyroll"); sb_putc(sb, ',');
    wjkey(sb, "content_descriptors"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    // NOTE: this client displays episode_count under Seasons and season_count under Episodes.
    wjintv(sb, "episode_count", 1); sb_putc(sb, ',');
    wjintv(sb, "season_count", m ? m->episodes : 0); sb_putc(sb, ',');
    wjkey(sb, "season_tags"); sb_puts(sb, "[]");
    sb_putc(sb, '}');
    free(desc);
}

void wasabi_season_object_at(StrBuf *sb, const MediaInfo *m, int series_aid, int season_number) {
    const char *title = media_title(m);
    char *slug = slugify_dup(title);
    char *desc = clean_desc_dup(m ? m->description : "");
    char sid[32], seid[40], sdnum[16];
    snprintf(sid, sizeof(sid), "%d", series_aid);
    snprintf(seid, sizeof(seid), "%d.%d", series_aid, season_number);
    snprintf(sdnum, sizeof(sdnum), "%d", season_number);
    int is_mature = m ? m->is_adult : 0;
    int finished = m && m->status && strcmp(m->status, "FINISHED") == 0;
    int simul = m && m->status && strcmp(m->status, "RELEASING") == 0;
    sb_putc(sb, '{');
    wjstr(sb, "id", seid); sb_putc(sb, ',');
    wjstr(sb, "channel_id", "crunchyroll"); sb_putc(sb, ',');
    wjstr(sb, "title", title); sb_putc(sb, ',');
    wjstr(sb, "slug_title", slug); sb_putc(sb, ',');
    wjstr(sb, "series_id", sid); sb_putc(sb, ',');
    wjintv(sb, "season_number", season_number); sb_putc(sb, ',');
    wjintv(sb, "number_of_episodes", m ? m->episodes : 0); sb_putc(sb, ',');
    wjboolv(sb, "is_complete", finished); sb_putc(sb, ',');
    wjstr(sb, "description", desc); sb_putc(sb, ',');
    wjkey(sb, "images"); wasabi_append_images(sb, m); sb_putc(sb, ',');
    wjboolv(sb, "is_mature", is_mature); sb_putc(sb, ',');
    wjboolv(sb, "mature_blocked", 0); sb_putc(sb, ',');
    wjboolv(sb, "is_subbed", 1); sb_putc(sb, ',');
    wjboolv(sb, "is_dubbed", 0); sb_putc(sb, ',');
    wjboolv(sb, "is_simulcast", simul); sb_putc(sb, ',');
    wjstr(sb, "seo_title", title); sb_putc(sb, ',');
    wjstr(sb, "seo_description", desc); sb_putc(sb, ',');
    wjstr(sb, "audio_locale", AUDIO_SUB); sb_putc(sb, ',');
    wjkey(sb, "maturity_ratings"); sb_puts(sb, "[\"14\"]"); sb_putc(sb, ',');
    wjkey(sb, "content_descriptors"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjkey(sb, "versions"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjkey(sb, "subtitle_locales"); sb_puts(sb, "[\"en-US\"]"); sb_putc(sb, ',');
    wjintv(sb, "season_sequence_number", season_number); sb_putc(sb, ',');
    wjkey(sb, "keywords");
    if (m) append_string_array(sb, m->genres, m->ngenres); else sb_puts(sb, "[]");
    sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjstr(sb, "season_display_number", sdnum); sb_putc(sb, ',');
    wjkey(sb, "audio_locales"); sb_puts(sb, "[\"" AUDIO_SUB "\"]"); sb_putc(sb, ',');
    wjkey(sb, "season_tags"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjstr(sb, "availability_notes", ""); sb_putc(sb, ',');
    wjstr(sb, "identifier", seid);
    sb_putc(sb, '}');
    free(slug); free(desc);
}

void wasabi_season_object(StrBuf *sb, const MediaInfo *m) {
    wasabi_season_object_at(sb, m, m ? m->id : 0, 1);
}

// ---------------------------------------------------------------- episodes
static void build_episode_eids(int aid, int number, const char *provider,
                               const char *category, const char *ep_slug,
                               char *eid, size_t ecap) {
    if (!provider || !*provider) provider = "kaa";
    if (!category || !*category) category = "sub";
    if (!ep_slug || !*ep_slug) ep_slug = "kaa";
    snprintf(eid, ecap, "%d.%d.%s.%s.%s", aid, number, provider, category, ep_slug);
}

static void append_episode_versions(StrBuf *sb, int aid, int number, const char *provider, const char *ep_slug) {
    char sub_eid[256], dub_eid[256];
    snprintf(sub_eid, sizeof(sub_eid), "%d.%d.%s.sub.%s", aid, number, provider, ep_slug);
    snprintf(dub_eid, sizeof(dub_eid), "%d.%d.%s.dub.%s", aid, number, provider, ep_slug);
    sb_putc(sb, '[');
    sb_putc(sb, '{');
    wjstr(sb, "guid", sub_eid); sb_putc(sb, ',');
    wjstr(sb, "audio_locale", AUDIO_SUB); sb_putc(sb, ',');
    wjstr(sb, "media_guid", sub_eid); sb_putc(sb, ',');
    wjboolv(sb, "original", 1); sb_putc(sb, ',');
    wjstr(sb, "variant", ""); sb_putc(sb, ',');
    wjboolv(sb, "is_premium_only", 0);
    sb_putc(sb, '}'); sb_putc(sb, ',');
    sb_putc(sb, '{');
    wjstr(sb, "guid", dub_eid); sb_putc(sb, ',');
    wjstr(sb, "audio_locale", AUDIO_DUB); sb_putc(sb, ',');
    wjstr(sb, "media_guid", dub_eid); sb_putc(sb, ',');
    wjboolv(sb, "original", 0); sb_putc(sb, ',');
    wjstr(sb, "variant", ""); sb_putc(sb, ',');
    wjboolv(sb, "is_premium_only", 0);
    sb_putc(sb, '}');
    sb_putc(sb, ']');
}

void wasabi_episode_panel_metadata_season(StrBuf *sb, const MediaInfo *series_m, int season_aid,
                                          const ProviderEpisode *ep, const char *provider,
                                          const char *category, const char *ep_slug,
                                          int season_number) {
    if (!provider || !*provider) provider = "kaa";
    if (!category || !*category) category = "sub";
    if (!ep_slug || !*ep_slug) ep_slug = "kaa";
    if (season_number < 1) season_number = 1;
    int number = (ep && ep->number > 0) ? ep->number : 1;
    int series_aid = series_m ? series_m->id : season_aid;
    char eid[256], sid[32], seid[40], snum[16];
    build_episode_eids(season_aid, number, provider, category, ep_slug, eid, sizeof(eid));
    snprintf(sid, sizeof(sid), "%d", series_aid);
    snprintf(seid, sizeof(seid), "%d.%d", series_aid, season_number);
    snprintf(snum, sizeof(snum), "%d", season_number);
    const char *stitle = media_title(series_m);
    char *stitle_slug = slugify_dup(stitle);
    int duration_ms = (ep && ep->duration_ms > 0) ? ep->duration_ms : 0;
    int dms = duration_ms > 0 ? duration_ms : ((series_m && series_m->duration) ? series_m->duration * 60000 : 24 * 60000);
    const char *audio = (strcmp(category, "dub") == 0) ? AUDIO_DUB : AUDIO_SUB;
    const char *air = (ep && ep->air_date) ? ep->air_date : "";
    sb_putc(sb, '{');
    wjstr(sb, "series_id", sid); sb_putc(sb, ',');
    wjstr(sb, "series_title", stitle); sb_putc(sb, ',');
    wjstr(sb, "series_slug_title", stitle_slug); sb_putc(sb, ',');
    wjstr(sb, "season_id", seid); sb_putc(sb, ',');
    wjstr(sb, "season_title", stitle); sb_putc(sb, ',');
    wjstr(sb, "season_slug_title", stitle_slug); sb_putc(sb, ',');
    wjintv(sb, "season_number", season_number); sb_putc(sb, ',');
    wjstr(sb, "season_display_number", snum); sb_putc(sb, ',');
    wjintv(sb, "sequence_number", number); sb_putc(sb, ',');
    wjintv(sb, "episode_number", number); sb_putc(sb, ',');
    char numbuf[24]; snprintf(numbuf, sizeof(numbuf), "%d", number);
    wjstr(sb, "episode", numbuf); sb_putc(sb, ',');
    wjintv(sb, "duration_ms", dms); sb_putc(sb, ',');
    wjkey(sb, "upload_date");
    if (air && *air) sb_json_str(sb, air); else append_date(sb, series_m);
    sb_putc(sb, ',');
    wjstr(sb, "episode_air_date", air); sb_putc(sb, ',');
    wjstr(sb, "eligible_region", COUNTRY); sb_putc(sb, ',');
    wjstr(sb, "availability_starts", ""); sb_putc(sb, ',');
    wjstr(sb, "availability_ends", ""); sb_putc(sb, ',');
    wjboolv(sb, "is_premium_only", 0); sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjkey(sb, "maturity_ratings"); sb_puts(sb, "[\"14\"]"); sb_putc(sb, ',');
    wjkey(sb, "content_descriptors"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjboolv(sb, "is_mature", series_m ? series_m->is_adult : 0); sb_putc(sb, ',');
    wjboolv(sb, "mature_blocked", 0); sb_putc(sb, ',');
    wjkey(sb, "available_date"); append_date(sb, series_m); sb_putc(sb, ',');
    wjstr(sb, "premium_date", ""); sb_putc(sb, ',');
    wjkey(sb, "free_available_date"); append_date(sb, series_m); sb_putc(sb, ',');
    wjstr(sb, "premium_available_date", ""); sb_putc(sb, ',');
    wjboolv(sb, "is_subbed", 1); sb_putc(sb, ',');
    wjboolv(sb, "is_dubbed", 1); sb_putc(sb, ',');
    wjboolv(sb, "available_offline", 0); sb_putc(sb, ',');
    wjkey(sb, "tenant_categories"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjkey(sb, "versions"); append_episode_versions(sb, season_aid, number, provider, ep_slug); sb_putc(sb, ',');
    wjstr(sb, "audio_locale", audio); sb_putc(sb, ',');
    wjkey(sb, "subtitle_locales"); sb_puts(sb, "[\"en-US\"]"); sb_putc(sb, ',');
    wjstr(sb, "id", eid); sb_putc(sb, ',');
    wjstr(sb, "mediaId", eid);
    sb_putc(sb, '}');
    free(stitle_slug);
}

void wasabi_episode_panel_metadata(StrBuf *sb, const MediaInfo *m, const ProviderEpisode *ep,
                                   const char *provider, const char *category, const char *ep_slug) {
    wasabi_episode_panel_metadata_season(sb, m, m ? m->id : 0, ep, provider, category, ep_slug, 1);
}

void wasabi_episode_object_season(StrBuf *sb, const MediaInfo *series_m, int season_aid,
                                  const ProviderEpisode *ep, const char *provider,
                                  const char *category, const char *ep_slug,
                                  int season_number) {
    if (!provider || !*provider) provider = "kaa";
    if (!category || !*category) category = "sub";
    if (!ep_slug || !*ep_slug) ep_slug = "kaa";
    if (season_number < 1) season_number = 1;
    int number = (ep && ep->number > 0) ? ep->number : 1;
    int series_aid = series_m ? series_m->id : season_aid;
    char tbuf[48];
    const char *title = (ep && ep->title && *ep->title) ? ep->title : NULL;
    if (!title) { snprintf(tbuf, sizeof(tbuf), "Episode %d", number); title = tbuf; }
    const char *desc_src = (ep && ep->description && *ep->description) ? ep->description :
                           (series_m ? series_m->description : "");
    const char *air = (ep && ep->air_date) ? ep->air_date : "";
    const char *image_url = (ep && ep->image_url && *ep->image_url) ? ep->image_url : NULL;
    int duration_ms = (ep && ep->duration_ms > 0) ? ep->duration_ms : 0;
    const char *stitle = media_title(series_m);
    char eid[256], sid[32], seid[40], snum[16];
    build_episode_eids(season_aid, number, provider, category, ep_slug, eid, sizeof(eid));
    snprintf(sid, sizeof(sid), "%d", series_aid);
    snprintf(seid, sizeof(seid), "%d.%d", series_aid, season_number);
    snprintf(snum, sizeof(snum), "%d", season_number);
    char *stitle_slug = slugify_dup(stitle);
    char *etitle_slug = slugify_dup(title);
    char *desc = clean_desc_dup(desc_src);
    int dms = duration_ms > 0 ? duration_ms : ((series_m && series_m->duration) ? series_m->duration * 60000 : 24 * 60000);
    const char *audio = (strcmp(category, "dub") == 0) ? AUDIO_DUB : AUDIO_SUB;
    char streams_link[300];
    snprintf(streams_link, sizeof(streams_link), "/streams/%s", eid);
    char numbuf[24]; snprintf(numbuf, sizeof(numbuf), "%d", number);
    char lrk[320]; snprintf(lrk, sizeof(lrk), "/cms/v2/en-US/episodes/%s", eid);
    sb_putc(sb, '{');
    wjstr(sb, "id", eid); sb_putc(sb, ',');
    wjstr(sb, "media_type", "episode"); sb_putc(sb, ',');
    wjkey(sb, "season_tags"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjstr(sb, "seo_description", desc); sb_putc(sb, ',');
    wjstr(sb, "availability_ends", ""); sb_putc(sb, ',');
    wjstr(sb, "availability_starts", ""); sb_putc(sb, ',');
    wjintv(sb, "duration_ms", dms); sb_putc(sb, ',');
    wjintv(sb, "episode_number", number); sb_putc(sb, ',');
    wjstr(sb, "availability_notes", ""); sb_putc(sb, ',');
    wjkey(sb, "maturity_ratings"); sb_puts(sb, "[\"14\"]"); sb_putc(sb, ',');
    wjkey(sb, "content_descriptors"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjstr(sb, "season_id", seid); sb_putc(sb, ',');
    wjstr(sb, "season_slug_title", stitle_slug); sb_putc(sb, ',');
    wjintv(sb, "season_number", season_number); sb_putc(sb, ',');
    wjstr(sb, "season_display_number", snum); sb_putc(sb, ',');
    wjstr(sb, "seo_title", title); sb_putc(sb, ',');
    wjstr(sb, "slug_title", etitle_slug); sb_putc(sb, ',');
    wjstr(sb, "eligible_region", COUNTRY); sb_putc(sb, ',');
    wjboolv(sb, "is_mature", series_m ? series_m->is_adult : 0); sb_putc(sb, ',');
    wjstr(sb, "next_episode_title", ""); sb_putc(sb, ',');
    wjkey(sb, "images"); wasabi_append_episode_images(sb, series_m, image_url); sb_putc(sb, ',');
    wjstr(sb, "series_id", sid); sb_putc(sb, ',');
    wjstr(sb, "title", title); sb_putc(sb, ',');
    wjstr(sb, "episode_title", title); sb_putc(sb, ',');
    wjstr(sb, "episodeTitle", title); sb_putc(sb, ',');
    wjstr(sb, "streams_link", streams_link); sb_putc(sb, ',');
    wjstr(sb, "season_title", stitle); sb_putc(sb, ',');
    wjkey(sb, "available_date"); append_date(sb, series_m); sb_putc(sb, ',');
    wjkey(sb, "free_available_date"); append_date(sb, series_m); sb_putc(sb, ',');
    wjboolv(sb, "is_premium_only", 0); sb_putc(sb, ',');
    wjstr(sb, "listing_id", sid); sb_putc(sb, ',');
    wjstr(sb, "premium_date", ""); sb_putc(sb, ',');
    wjintv(sb, "sequence_number", number); sb_putc(sb, ',');
    wjboolv(sb, "available_offline", 0); sb_putc(sb, ',');
    wjboolv(sb, "is_subbed", 1); sb_putc(sb, ',');
    wjstr(sb, "series_title", stitle); sb_putc(sb, ',');
    wjstr(sb, "slug", etitle_slug); sb_putc(sb, ',');
    wjboolv(sb, "is_clip", 0); sb_putc(sb, ',');
    wjkey(sb, "subtitle_locales"); sb_puts(sb, "[\"en-US\"]"); sb_putc(sb, ',');
    wjkey(sb, "ad_breaks"); sb_puts(sb, "[]"); sb_putc(sb, ',');
    wjboolv(sb, "closed_captions_available", 0); sb_putc(sb, ',');
    wjstr(sb, "identifier", eid); sb_putc(sb, ',');
    wjstr(sb, "premium_available_date", ""); sb_putc(sb, ',');
    wjboolv(sb, "hd_flag", 1); sb_putc(sb, ',');
    wjboolv(sb, "is_dubbed", 1); sb_putc(sb, ',');
    wjboolv(sb, "mature_blocked", 0); sb_putc(sb, ',');
    wjkey(sb, "upload_date");
    if (air && *air) sb_json_str(sb, air); else append_date(sb, series_m);
    sb_putc(sb, ',');
    wjstr(sb, "next_episode_id", ""); sb_putc(sb, ',');
    wjstr(sb, "series_slug_title", stitle_slug); sb_putc(sb, ',');
    wjkey(sb, "versions"); append_episode_versions(sb, season_aid, number, provider, ep_slug); sb_putc(sb, ',');
    wjstr(sb, "audio_locale", audio); sb_putc(sb, ',');
    wjstr(sb, "episode", numbuf); sb_putc(sb, ',');
    wjstr(sb, "episode_air_date", air); sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjstr(sb, "production_episode_id", eid); sb_putc(sb, ',');
    wjstr(sb, "channel_id", "crunchyroll"); sb_putc(sb, ',');
    wjkey(sb, "skippable_segments"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjstr(sb, "next_media_id", ""); sb_putc(sb, ',');
    wjstr(sb, "description", desc); sb_putc(sb, ',');
    wjstr(sb, "promo_title", ""); sb_putc(sb, ',');
    wjstr(sb, "promo_description", ""); sb_putc(sb, ',');
    wjstr(sb, "linked_resource_key", lrk); sb_putc(sb, ',');
    wjstr(sb, "type", "episode"); sb_putc(sb, ',');
    wjkey(sb, "last_public"); append_date(sb, series_m); sb_putc(sb, ',');
    wjkey(sb, "episode_metadata");
    wasabi_episode_panel_metadata_season(sb, series_m, season_aid, ep, provider, category, ep_slug, season_number);
    sb_putc(sb, '}');
    free(stitle_slug); free(etitle_slug); free(desc);
}

void wasabi_episode_object(StrBuf *sb, const MediaInfo *m, const ProviderEpisode *ep,
                           const char *provider, const char *category, const char *ep_slug) {
    wasabi_episode_object_season(sb, m, m ? m->id : 0, ep, provider, category, ep_slug, 1);
}

void wasabi_episode_item(StrBuf *sb, const MediaInfo *m, const ProviderEpisode *ep,
                         const char *provider, const char *category, const char *ep_slug) {
    int number = (ep && ep->number > 0) ? ep->number : 1;
    char eid[256], lrk[320];
    build_episode_eids(m ? m->id : 0, number, provider, category, ep_slug, eid, sizeof(eid));
    snprintf(lrk, sizeof(lrk), "/cms/v2/en-US/episodes/%s", eid);
    char tbuf[48];
    const char *etitle = (ep && ep->title && *ep->title) ? ep->title : NULL;
    if (!etitle) { snprintf(tbuf, sizeof(tbuf), "Episode %d", number); etitle = tbuf; }
    const char *image_url = (ep && ep->image_url && *ep->image_url) ? ep->image_url : NULL;
    sb_putc(sb, '{');
    wjstr(sb, "id", eid); sb_putc(sb, ',');
    wjstr(sb, "title", etitle); sb_putc(sb, ',');
    wjstr(sb, "type", "episode"); sb_putc(sb, ',');
    wjstr(sb, "linked_resource_key", lrk); sb_putc(sb, ',');
    wjkey(sb, "images"); wasabi_append_episode_images(sb, m, image_url); sb_putc(sb, ',');
    wjkey(sb, "episode_metadata");
    wasabi_episode_panel_metadata(sb, m, ep, provider, category, ep_slug);
    sb_putc(sb, ',');
    wjkey(sb, "__links__"); sb_puts(sb, "{}");
    sb_putc(sb, '}');
}

static void synthetic_provider_episode(ProviderEpisode *ep, int number, const MediaInfo *m) {
    memset(ep, 0, sizeof(*ep));
    ep->number = number;
    ep->duration_ms = (m && m->duration) ? m->duration * 60000 : 0;
    char *t = (char *)malloc(32);
    if (t) snprintf(t, 32, "Episode %d", number);
    ep->title = t;
}

void wasabi_series_panel_episode_meta(StrBuf *sb, const MediaInfo *m) {
    ProviderEpisode ep;
    synthetic_provider_episode(&ep, 1, m);
    wasabi_episode_panel_metadata(sb, m, &ep, "kaa", "sub", "kaa-1");
    free(ep.title);
}

void wasabi_browse_object_series(StrBuf *sb, const MediaInfo *m) {
    wasabi_series_object(sb, m);
}

void wasabi_browse_object_episode(StrBuf *sb, const MediaInfo *m, int number) {
    ProviderEpisode ep;
    synthetic_provider_episode(&ep, number, m);
    wasabi_episode_object(sb, m, &ep, "kaa", "sub", "kaa-1");
    free(ep.title);
}

// ---------------------------------------------------------------- containers
void wasabi_list_response(StrBuf *sb, const char *items_json_array) {
    // items_json_array is a full JSON array string (e.g. "[]" or "[{...}]")
    // We only support pre-built arrays here for small cases; callers can build lists manually.
    sb_puts(sb, "{\"total\":0,\"data\":");
    sb_puts(sb, items_json_array ? items_json_array : "[]");
    sb_puts(sb, ",\"meta\":{}}");
}
void wasabi_empty_list(StrBuf *sb) { sb_puts(sb, "{\"total\":0,\"data\":[],\"meta\":{}}"); }

void wasabi_search_response(StrBuf *sb, const char *group_type, const char *items_json_array, int total) {
    StrBuf group; sb_init(&group);
    sb_puts(&group, "{\"type\":"); sb_json_str(&group, group_type);
    sb_puts(&group, ",\"count\":"); sb_printf(&group, "%d", total);
    sb_puts(&group, ",\"items\":"); sb_puts(&group, items_json_array ? items_json_array : "[]");
    sb_putc(&group, '}');
    sb_puts(sb, "{\"total\":"); sb_printf(sb, "%d", total);
    sb_puts(sb, ",\"data\":["); sb_append(sb, group.buf, group.len); sb_puts(sb, "],");
    sb_puts(sb, "\"meta\":{\"versions_considered\":false},");
    sb_puts(sb, "\"__class__\":\"search\",\"__href__\":\"\",\"__resource_key__\":\"\",\"__links__\":{},\"__actions__\":[],");
    sb_puts(sb, "\"items\":[{\"__class__\":\"search_result\",\"__href__\":\"\",\"__resource_key__\":\"\",\"__links__\":{},\"__actions__\":[],\"type\":");
    sb_json_str(sb, group_type);
    sb_printf(sb, ",\"total\":%d,\"items\":", total);
    sb_puts(sb, items_json_array ? items_json_array : "[]");
    sb_puts(sb, "}]}");
    sb_free(&group);
}

static void fox_props(StrBuf *sb, const MediaInfo *m, const char *title, const char *desc,
                      const char *content_id, const char *analytics_id, const char *link,
                      const char *cover, const char *banner, int hero_mode) {
    sb_putc(sb, '{');
    wjstr(sb, "description", desc); sb_putc(sb, ',');
    wjstr(sb, "title", title); sb_putc(sb, ',');
    wjstr(sb, "contentId", content_id); sb_putc(sb, ',');
    wjstr(sb, "analyticsId", analytics_id); sb_putc(sb, ',');
    wjstr(sb, "musicConcertId", ""); sb_putc(sb, ',');
    wjstr(sb, "genre", ""); sb_putc(sb, ',');
    wjstr(sb, "wideImage", banner); sb_putc(sb, ',');
    wjstr(sb, "tallImage", cover); sb_putc(sb, ',');
    wjstr(sb, "wideLiveImage", ""); sb_putc(sb, ',');
    wjstr(sb, "tallLiveImage", ""); sb_putc(sb, ',');
    wjstr(sb, "logoImage", ""); sb_putc(sb, ',');
    wjstr(sb, "image", cover); sb_putc(sb, ',');
    wjstr(sb, "desktopSmallImage", hero_mode ? banner : cover); sb_putc(sb, ',');
    wjstr(sb, "desktopLargeImage", hero_mode ? banner : cover); sb_putc(sb, ',');
    wjstr(sb, "mobileSmallImage", cover); sb_putc(sb, ',');
    wjstr(sb, "mobileLargeImage", cover); sb_putc(sb, ',');
    wjstr(sb, "impressionTracker", ""); sb_putc(sb, ',');
    wjstr(sb, "link", link); sb_putc(sb, ',');
    wjstr(sb, "ctaText", ""); sb_putc(sb, ',');
    wjstr(sb, "ctaLink", ""); sb_putc(sb, ',');
    wjstr(sb, "artistId", ""); sb_putc(sb, ',');
    wjstr(sb, "musicVideoId", ""); sb_putc(sb, ',');
    wjstr(sb, "accessLink", ""); sb_putc(sb, ',');
    wjboolv(sb, "isNew", 0); sb_putc(sb, ',');
    wjboolv(sb, "newWindow", 0); sb_putc(sb, ',');
    wjboolv(sb, "new", 0);
    sb_putc(sb, '}');
    (void)m;
}

void wasabi_home_foxhound(StrBuf *sb, const MediaInfo *hero,
                          const char *const *section_titles,
                          const char *const *section_ids,
                          const char *const *section_analytics, int nsections) {
    sb_puts(sb, "{\"id\":\"home\",\"type\":\"container\",\"parentId\":\"\",\"props\":");
    fox_props(sb, NULL, "Home", "", "home", "Home", "", "", "", 0);
    sb_puts(sb, ",\"children\":[");
    int first = 1;
    if (hero) {
        const char *cover = (hero->cover_xl && hero->cover_xl[0]) ? hero->cover_xl : (hero->cover_large ? hero->cover_large : "");
        const char *banner = (hero->banner && hero->banner[0]) ? hero->banner : cover;
        char *desc = clean_desc_dup(hero->description ? hero->description : "");
        char sid[32], hid[40], analytics[48];
        snprintf(sid, sizeof(sid), "%d", hero->id);
        snprintf(hid, sizeof(hid), "hero:%d", hero->id);
        snprintf(analytics, sizeof(analytics), "hero_%d", hero->id);
        sb_puts(sb, "{\"id\":"); sb_json_str(sb, hid);
        sb_puts(sb, ",\"type\":\"HeroMediaCard\",\"parentId\":\"home\",\"props\":");
        fox_props(sb, hero, media_title(hero), desc, sid, analytics, "", cover, banner, 1);
        sb_puts(sb, ",\"children\":[]}");
        free(desc);
        first = 0;
    }
    for (int i = 0; i < nsections; i++) {
        if (!first) sb_putc(sb, ',');
        first = 0;
        char nid[128], link[128];
        snprintf(nid, sizeof(nid), "collection:%s", section_ids[i]);
        snprintf(link, sizeof(link), "/f/v1/collections/%s", section_ids[i]);
        sb_puts(sb, "{\"id\":"); sb_json_str(sb, nid);
        sb_puts(sb, ",\"type\":\"PersonalizedCollection\",\"parentId\":\"home\",\"props\":");
        fox_props(sb, NULL, section_titles[i], "", section_ids[i], section_analytics[i], link, "", "", 0);
        sb_puts(sb, ",\"children\":[]}");
    }
    sb_puts(sb, "]}");
}

void wasabi_fox_collection_content(StrBuf *sb, MediaInfo **medias, int count) {
    sb_puts(sb, "{\"recommendations\":[");
    for (int i = 0; i < count; i++) {
        if (i) sb_putc(sb, ',');
        char sid[32]; snprintf(sid, sizeof(sid), "%d", medias[i]->id);
        sb_putc(sb, '{');
        wjstr(sb, "contentItemId", sid); sb_putc(sb, ',');
        wjstr(sb, "contentItemInstanceId", ""); sb_putc(sb, ',');
        wjintv(sb, "contentSourceId", 0); sb_putc(sb, ',');
        wjstr(sb, "campaignId", ""); sb_putc(sb, ',');
        wjstr(sb, "campaignType", ""); sb_putc(sb, ',');
        wjstr(sb, "seriesId", sid);
        sb_putc(sb, '}');
    }
    sb_puts(sb, "]}");
}

// ---------------------------------------------------------------- auth / misc
#define FUN_USER "{\"is_fun_login\":false,\"migration_status\":\"no_conflict\",\"watch_data_status\":\"not_migrated\"}"

void wasabi_token_response(StrBuf *sb, int anonymous) {
    char *jwt = NULL;
    if (anonymous) {
        StrBuf claims; sb_init(&claims);
        sb_puts(&claims, "{\"country\":\"" COUNTRY "\",\"scope\":\"offline_access\",\"benefits\":[],\"fun_user\":" FUN_USER "}");
        jwt = make_fake_jwt(claims.buf ? claims.buf : "{}");
        sb_free(&claims);
        sb_putc(sb, '{');
        wjstr(sb, "access_token", jwt ? jwt : ""); sb_putc(sb, ',');
        wjintv(sb, "expires_in", 3600); sb_putc(sb, ',');
        wjstr(sb, "token_type", "Bearer"); sb_putc(sb, ',');
        wjstr(sb, "scope", "offline_access"); sb_putc(sb, ',');
        wjstr(sb, "country", COUNTRY); sb_putc(sb, ',');
        wjkey(sb, "fun_user"); sb_puts(sb, FUN_USER);
        sb_putc(sb, '}');
    } else {
        StrBuf claims; sb_init(&claims);
        sb_puts(&claims, "{\"account_id\":\"" ACCOUNT_ID "\",\"profile_id\":\"" PROFILE_ID "\",");
        sb_puts(&claims, "\"country\":\"" COUNTRY "\",\"scope\":\"offline_access\",\"token_type\":\"Bearer\",");
        sb_puts(&claims, "\"maturity_rating\":\"M3\",\"preferred_content_audio_language\":\"" AUDIO_SUB "\",");
        sb_puts(&claims, "\"preferred_content_subtitle_language\":\"en-US\",");
        sb_puts(&claims, "\"benefits\":[\"cr_premium\",\"cr_premium_plus\",\"no_ads\",\"offline_viewing\"],");
        sb_puts(&claims, "\"etp_user_id\":\"" PROFILE_ID "\",\"external_id\":\"" ACCOUNT_ID "\",\"fun_user\":" FUN_USER "}");
        jwt = make_fake_jwt(claims.buf ? claims.buf : "{}");
        sb_free(&claims);
        sb_putc(sb, '{');
        wjstr(sb, "access_token", jwt ? jwt : ""); sb_putc(sb, ',');
        wjstr(sb, "refresh_token", "miruro-refresh-token"); sb_putc(sb, ',');
        wjintv(sb, "expires_in", 3600); sb_putc(sb, ',');
        wjstr(sb, "token_type", "Bearer"); sb_putc(sb, ',');
        wjstr(sb, "scope", "offline_access"); sb_putc(sb, ',');
        wjstr(sb, "country", COUNTRY); sb_putc(sb, ',');
        wjstr(sb, "exchange_token", "miruro-exchange"); sb_putc(sb, ',');
        wjstr(sb, "account_id", ACCOUNT_ID); sb_putc(sb, ',');
        wjstr(sb, "profile_id", PROFILE_ID); sb_putc(sb, ',');
        wjkey(sb, "fun_user"); sb_puts(sb, FUN_USER);
        sb_putc(sb, '}');
    }
    free(jwt);
}

void wasabi_login_code(StrBuf *sb) {
    sb_puts(sb, "{\"user_code\":\"MIRURO-0000\",\"device_code\":\"miruro-device-code\",\"expires_in\":\"300\"}");
}

void wasabi_account_me(StrBuf *sb) {
    sb_putc(sb, '{');
    wjstr(sb, "account_id", ACCOUNT_ID); sb_putc(sb, ',');
    wjstr(sb, "external_id", ACCOUNT_ID); sb_putc(sb, ',');
    wjstr(sb, "created", "2020-01-01T00:00:00Z"); sb_putc(sb, ',');
    wjstr(sb, "email", "miruro@local"); sb_putc(sb, ',');
    wjstr(sb, "username", "Miruro"); sb_putc(sb, ',');
    wjstr(sb, "preferred_content_audio_language", AUDIO_SUB); sb_putc(sb, ',');
    wjstr(sb, "preferred_content_subtitle_language", "en-US"); sb_putc(sb, ',');
    wjstr(sb, "maturity_rating", "M3"); sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}");
    sb_putc(sb, '}');
}

void wasabi_account_profile(StrBuf *sb) {
    sb_putc(sb, '{');
    wjstr(sb, "maturity_rating", "M3"); sb_putc(sb, ',');
    wjkey(sb, "extended_maturity_rating"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjstr(sb, "email", "miruro@local"); sb_putc(sb, ',');
    wjstr(sb, "username", "Miruro"); sb_putc(sb, ',');
    wjstr(sb, "preferred_content_audio_language", AUDIO_SUB); sb_putc(sb, ',');
    wjstr(sb, "preferred_content_subtitle_language", "en-US");
    sb_putc(sb, '}');
}

void wasabi_benefits(StrBuf *sb) {
    sb_puts(sb, "{\"items\":[{\"__class__\":\"benefit\",\"benefit\":\"cr_premium\"},"
                "{\"__class__\":\"benefit\",\"benefit\":\"cr_premium_plus\"},"
                "{\"__class__\":\"benefit\",\"benefit\":\"no_ads\"},"
                "{\"__class__\":\"benefit\",\"benefit\":\"offline_viewing\"}]}");
}
void wasabi_subscription(StrBuf *sb) {
    sb_puts(sb, "{\"next_renewal_date\":\"2030-01-01T00:00:00Z\",\"cycle_duration\":\"P1M\",\"currency_code\":\"USD\"}");
}
void wasabi_subscription_products(StrBuf *sb) {
    sb_puts(sb, "{\"code\":\"premium\",\"items\":[{\"__class__\":\"subscription_product\",\"active_free_trial\":false,\"amount\":\"0\",\"source\":\"cr_premium.1_month\"}]}");
}
void wasabi_base_plan_info(StrBuf *sb) {
    sb_puts(sb, "{\"currency_code\":\"USD\",\"amount\":\"0\",\"free_trial_duration\":\"\"}");
}
void wasabi_signing_policies(StrBuf *sb) {
    sb_puts(sb, "{\"cms\":{\"bucket\":\"/US\",\"policy\":\"eyJzdGF0ZW1lbnQiOlt7InJlc291cmNlIjoiY3JuOiovY21zL3YyLyoifV19\","
                "\"signature\":\"bWlydXJvLWJyaWRnZS1zaWduYXR1cmU\",\"key_pair_id\":\"MIRUROBRIDGE\","
                "\"expires\":\"2030-01-01T00:00:00Z\"}}");
}
void wasabi_playback_session(StrBuf *sb) {
    sb_puts(sb, "{\"renewSeconds\":300,\"noNetworkRetryIntervalSeconds\":30,\"noNetworkTimeoutSeconds\":3600,"
                "\"maximumPauseSeconds\":3600,\"sessionExpirationSeconds\":86400}");
}

void wasabi_streams_response(StrBuf *sb, const char *url, const char *audio_locale,
                             const char *token, const char *eid, const char *sub_url) {
    sb_putc(sb, '{');
    wjstr(sb, "url", url); sb_putc(sb, ',');
    wjstr(sb, "audioLocale", audio_locale); sb_putc(sb, ',');
    wjstr(sb, "token", token); sb_putc(sb, ',');
    wjstr(sb, "bifs", ""); sb_putc(sb, ',');
    wjkey(sb, "versions");
    sb_putc(sb, '[');
    sb_putc(sb, '{');
    wjstr(sb, "guid", eid); sb_putc(sb, ',');
    wjstr(sb, "audio_locale", audio_locale); sb_putc(sb, ',');
    wjstr(sb, "media_guid", eid); sb_putc(sb, ',');
    wjboolv(sb, "original", 1); sb_putc(sb, ',');
    wjstr(sb, "variant", ""); sb_putc(sb, ',');
    wjboolv(sb, "is_premium_only", 0);
    sb_putc(sb, '}');
    sb_putc(sb, ']');
    if (sub_url && *sub_url) {
        sb_putc(sb, ',');
        wjkey(sb, "subtitles");
        sb_puts(sb, "{\"en-US\":{\"language\":\"en-US\",\"url\":");
        sb_json_str(sb, sub_url);
        sb_puts(sb, ",\"format\":\"ass\"}}");
    } else {
        sb_putc(sb, ',');
        wjkey(sb, "subtitles"); sb_puts(sb, "{}");
    }
    sb_putc(sb, ',');
    wjkey(sb, "captions"); sb_puts(sb, "{}"); sb_putc(sb, ',');
    wjkey(sb, "hardSubs"); sb_puts(sb, "{}");
    sb_putc(sb, '}');
}

void wasabi_playhead(StrBuf *sb, const char *content_id, int playhead, int fully_watched) {
    char *now = iso8601_utc_from_epoch(time(NULL));
    sb_putc(sb, '{');
    wjstr(sb, "content_id", content_id); sb_putc(sb, ',');
    wjintv(sb, "playhead", playhead); sb_putc(sb, ',');
    wjboolv(sb, "fully_watched", fully_watched); sb_putc(sb, ',');
    wjstr(sb, "last_modified", now ? now : "");
    sb_putc(sb, '}');
    free(now);
}

void wasabi_skippable_segments(StrBuf *sb) {
    sb_puts(sb, "{\"intro\":{},\"credits\":{},\"preview\":{},\"recap\":{}}");
}
