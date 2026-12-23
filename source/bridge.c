#include "bridge.h"
#include "provider.h"
#include "hls_bridge.h"
#include "wasabi.h"
#include "store.h"
#include "plog.h"
#include "json.h"
#include "lang_assets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static char g_last_error[256] = "";
const char *bridge_last_error(void) { return g_last_error; }

void bridge_init(void) {
    provider_init();
    hls_bridge_init("http://127.0.0.1:8000");
    store_init();
    plog("bridge: initialized (on-device KAA/Krussdomi backend)");
}

// ---------------------------------------------------------------- small helpers
static char *query_get_dup(const char *query, const char *key) {
    if (!query || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char *v = str_dup_len(p + klen + 1, seg - klen - 1);
            if (v) url_decode_inplace(v);
            return v;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

static int query_get_int(const char *query, const char *key, int def) {
    char *v = query_get_dup(query, key);
    if (!v) return def;
    int n = atoi(v);
    free(v);
    return n;
}

static int is_digits(const char *s) {
    if (!s || !*s) return 0;
    for (; *s; s++) if (*s < '0' || *s > '9') return 0;
    return 1;
}

static int parse_aid(const char *s) {
    if (!s) return -1;
    while (*s == ' ' || *s == '\t') s++;
    if (!is_digits(s)) {
        // accept leading digits before '.'
        int v = 0, got = 0;
        for (; *s >= '0' && *s <= '9'; s++) { v = v * 10 + (*s - '0'); got = 1; }
        return got ? v : -1;
    }
    return atoi(s);
}

// Parse "aid.number.provider.category.slug" (slug may contain dots).
static int parse_eid_parts(const char *eid, int *aid, int *number, char *provider, size_t pcap,
                           char *category, size_t ccap, char *slug, size_t scap) {
    if (!eid) return -1;
    const char *p = eid;
    const char *d1 = strchr(p, '.'); if (!d1) return -1;
    const char *d2 = strchr(d1 + 1, '.'); if (!d2) return -1;
    const char *d3 = strchr(d2 + 1, '.'); if (!d3) return -1;
    const char *d4 = strchr(d3 + 1, '.'); if (!d4) return -1;
    *aid = atoi(p);
    *number = atoi(d1 + 1);
    if (provider) snprintf(provider, pcap, "%.*s", (int)(d3 - (d2 + 1)), d2 + 1);
    if (category) snprintf(category, ccap, "%.*s", (int)(d4 - (d3 + 1)), d3 + 1);
    if (slug) snprintf(slug, scap, "%s", d4 + 1);
    return (*aid > 0 && *number > 0) ? 0 : -1;
}

static void free_provider_eps(ProviderEpisode *eps, int n) {
    if (!eps) return;
    for (int i = 0; i < n; i++) provider_episode_free(&eps[i]);
    free(eps);
}

static void make_synth_ep(ProviderEpisode *ep, int number, const char *title) {
    memset(ep, 0, sizeof(*ep));
    ep->number = number > 0 ? number : 1;
    if (title) ep->title = str_dup(title);
}

static void list_response_from_items(StrBuf *out, const char *items, size_t items_len, int total) {
    sb_printf(out, "{\"total\":%d,\"data\":[", total);
    if (items && items_len) sb_append(out, items, items_len);
    sb_puts(out, "],\"meta\":{}}");
}

static MediaInfo *get_media(int aid, int full) {
    MediaInfo *m = media_cache_get(aid);
    if (m && full && (!m->description || !m->description[0])) {
        MediaInfo *mf = anilist_fetch(aid, 1);
        if (mf) { media_free(m); return mf; }
    }
    if (m && !full) return m;
    if (!m) m = anilist_fetch(aid, full ? 1 : 0);
    return m;
}

// ---------------------------------------------------------------- auth / static
static int handle_auth_static(const char *path, const char *query, const char *body,
                              StrBuf *out, char *ctype, size_t ctype_cap, int *status) {
    if (strcmp(path, "/auth/v1/token") == 0 || strcmp(path, "/token") == 0) {
        char *grant = form_value_dup(body ? body : "", "grant_type");
        int anonymous = (grant && strcmp(grant, "client_id") == 0);
        if (!grant && strcmp(path, "/token") == 0) anonymous = 0;
        wasabi_token_response(out, anonymous);
        free(grant);
        return 0;
    }
    if (strcmp(path, "/device/code") == 0 || strcmp(path, "/auth/v1/device/code") == 0) {
        wasabi_login_code(out);
        return 0;
    }
    if (strcmp(path, "/device/token") == 0 || strcmp(path, "/auth/v1/device/token") == 0) {
        wasabi_token_response(out, 0);
        return 0;
    }
    if (strcmp(path, "/accounts/v1/me") == 0) {
        wasabi_account_me(out);
        return 0;
    }
    if (strcmp(path, "/accounts/v1/me/profile") == 0 ||
        strcmp(path, "/accounts/v1/me/profiles") == 0 ||
        strcmp(path, "/accounts/v1/profiles") == 0) {
        wasabi_account_profile(out);
        return 0;
    }
    if (strcmp(path, "/index/v2") == 0 || strcmp(path, "/index/v2/") == 0) {
        wasabi_signing_policies(out);
        return 0;
    }
    if (strcmp(path, "/config_delta") == 0 || str_starts_with(path, "/config-delta")) {
        sb_puts(out, "{}");
        return 0;
    }
    if (str_starts_with(path, "/config/i18n/v3/")) {
        const char *last = strrchr(path, '/');
        if (last) {
            size_t len = 0;
            const char *asset = lang_asset(last + 1, &len);
            if (asset) { sb_append(out, asset, len); return 0; }
        }
        sb_puts(out, "{}");
        return 0;
    }
    if (strcmp(path, "/tenant_categories") == 0) {
        sb_puts(out, "{\"total\":0,\"items\":[]}");
        return 0;
    }
    if (strcmp(path, "/f/v1/hoion/json") == 0) {
        sb_puts(out, "{}");
        return 0;
    }
    if (strcmp(path, "/csm/access") == 0) {
        wasabi_playback_session(out);
        return 0;
    }
    if (strcmp(path, "/v1/license/omaV3") == 0 || strcmp(path, "/v1/download/license/omaV3") == 0) {
        snprintf(ctype, ctype_cap, "application/octet-stream");
        return 0;
    }
    if (strcmp(path, "/individualization/") == 0) {
        const char *sid = "";
        char session[128] = "";
        if (body) {
            const char *s = strstr(body, "<sessionID>");
            const char *e = strstr(body, "</sessionID>");
            if (s && e && e > s + 11) {
                size_t n = (size_t)(e - (s + 11));
                if (n >= sizeof(session)) n = sizeof(session) - 1;
                memcpy(session, s + 11, n); session[n] = 0;
                sid = session;
            }
        }
        sb_printf(out, "<hello><version>1.0</version><serverID>miruro-ri</serverID><sessionID>%s</sessionID></hello>", sid);
        snprintf(ctype, ctype_cap, "application/xml");
        return 0;
    }
    if (str_starts_with(path, "/skip-events/production/")) {
        wasabi_skippable_segments(out);
        return 0;
    }
    (void)query;
    return 1; // not handled
}

// ---------------------------------------------------------------- catalog
// Seasons shown for a merged series. Known-unplayable seasons (no KAA source)
// are omitted so the client never sees an empty episodes list for them — an
// empty list is a client crash (data abort 0x38, missing episode map entry).
// If every season is unplayable, keep the full chain so the series still opens
// (its episodes fall back to the crash-safe "Coming Soon" row).
// *out_parts is malloc'd (free it). Returns the count, 0 on failure.
static int series_visible_parts(int aid, int **out_parts) {
    *out_parts = NULL;
    int *parts = NULL; int n = 0;
    if (provider_series_parts(aid, &parts, &n) != 0 || n <= 0) return 0;
    int *vis = (int *)malloc((size_t)n * sizeof(int));
    if (!vis) { free(parts); return 0; }
    int vn = 0;
    for (int i = 0; i < n; i++) {
        if (!provider_is_unplayable(parts[i])) vis[vn++] = parts[i];
    }
    if (vn == 0) {
        free(vis);
        *out_parts = parts;
        return n;
    }
    free(parts);
    *out_parts = vis;
    return vn;
}

// Given a merged series' season id "root.seq" (seq optional), resolve the AniList
// Media id of that season (the id used for its episodes/playback). Uses the same
// visible-seasons list the seasons endpoint emits, so numbering always matches.
static int season_aid_for(int root, int seq) {
    int *parts = NULL;
    int n = series_visible_parts(root, &parts);
    if (n <= 0) return root;
    int aid = (seq >= 1 && seq <= n) ? parts[seq - 1] : parts[0];
    free(parts);
    return aid;
}

// Resolve a season's AniList Media id to (franchise root id, 1-based season number
// within the visible seasons).
static void series_root_seq(int aid, int *root_out, int *seq_out) {
    int *parts = NULL;
    int n = series_visible_parts(aid, &parts);
    int root = aid, seq = 1;
    if (n > 0) {
        root = provider_series_root(aid);
        for (int i = 0; i < n; i++) if (parts[i] == aid) { seq = i + 1; break; }
    }
    free(parts);
    if (root_out) *root_out = root;
    if (seq_out) *seq_out = seq;
}

// A sequel season is hidden behind its franchise root's card — unless the root
// is known-unplayable (e.g. Blue Box S1 is Netflix-only), in which case the
// playable sequel represents the franchise instead of disappearing entirely.
static int media_hidden_sequel(const MediaInfo *m) {
    return m && m->prequel_id && !provider_is_unplayable(m->prequel_id);
}

static int handle_cms(const char *path, const char *query, StrBuf *out, int *status, int first_ns,
                      char segs[][300]) {
    // find first known CMS kind segment
    int kind_idx = -1;
    for (int i = first_ns; i < 12 && segs[i][0]; i++) {
        if (strcmp(segs[i], "series") == 0 || strcmp(segs[i], "seasons") == 0 ||
            strcmp(segs[i], "episodes") == 0 || strcmp(segs[i], "movies") == 0 ||
            strcmp(segs[i], "movie_listings") == 0 || strcmp(segs[i], "objects") == 0) {
            kind_idx = i; break;
        }
    }
    if (kind_idx < 0) { wasabi_empty_list(out); return 0; }
    const char *kind = segs[kind_idx];
    if (strcmp(kind, "objects") == 0 && segs[kind_idx + 1][0]) {
        char *ids = url_decode_dup(segs[kind_idx + 1]);
        StrBuf items; sb_init(&items);
        int count = 0;
        char *save = NULL;
        for (char *tok = strtok_r(ids, ",", &save); tok && count < 50; tok = strtok_r(NULL, ",", &save)) {
            while (*tok == ' ') tok++;
            int aid = 0, num = 0; char prov[32], cat[16], slug[160];
            prov[0] = cat[0] = slug[0] = 0;
            int is_ep = (parse_eid_parts(tok, &aid, &num, prov, sizeof(prov), cat, sizeof(cat), slug, sizeof(slug)) == 0);
            if (!is_ep) aid = parse_aid(tok);
            MediaInfo *m = aid > 0 ? get_media(aid, 0) : NULL;
            if (!m) continue;
            // Omit shows with no playable episodes (no KAA videos) from card
            // objects too, and fold sequel seasons behind their first season.
            if (!is_ep && (provider_is_unplayable(aid) || media_hidden_sequel(m))) { media_free(m); continue; }
            if (count) sb_putc(&items, ',');
            if (is_ep) {
                ProviderEpisode pe;
                if (provider_episode_get(aid, num, &pe) != 0) make_synth_ep(&pe, num, NULL);
                wasabi_episode_item(&items, m, &pe, prov, cat, slug);
                provider_episode_free(&pe);
            } else wasabi_series_object(&items, m);
            count++;
            media_free(m);
        }
        free(ids);
        sb_puts(out, "{\"items\":[");
        if (items.len) sb_append(out, items.buf, items.len);
        sb_puts(out, "]}");
        sb_free(&items);
        return 0;
    }
    if (strcmp(kind, "series") == 0 && segs[kind_idx + 1][0]) {
        int aid = parse_aid(segs[kind_idx + 1]);
        // Check whether this is the /seasons sub-route.
        int wants_seasons = 0;
        for (int j = kind_idx + 2; j < 12 && segs[j][0]; j++)
            if (strcmp(segs[j], "seasons") == 0) wants_seasons = 1;
        if (aid <= 0) { wasabi_empty_list(out); return 0; }
        int root = provider_series_root(aid);
        if (wants_seasons) {
            // One season object per visible franchise season (earliest first);
            // known-unplayable seasons are omitted (see series_visible_parts).
            int *parts = NULL;
            int np = series_visible_parts(aid, &parts);
            StrBuf arr; sb_init(&arr);
            int cnt = 0;
            for (int i = 0; i < np && i < 24; i++) {
                MediaInfo *sm = get_media(parts[i], 0);
                if (!sm) continue;
                if (cnt) sb_putc(&arr, ',');
                wasabi_season_object_at(&arr, sm, root, i + 1);
                cnt++;
                media_free(sm);
            }
            free(parts);
            if (cnt == 0) { sb_free(&arr); wasabi_empty_list(out); return 0; }
            // The client fetches every season's episodes back-to-back right after
            // this; warm them all in parallel now so those requests hit cache.
            provider_prefetch_series(aid);
            list_response_from_items(out, arr.buf, arr.len, cnt);
            sb_free(&arr);
            return 0;
        }
        // Series info uses the franchise root's detail.
        MediaInfo *m = get_media(root, 1);
        if (!m) { wasabi_empty_list(out); return 0; }
        sb_puts(out, "{\"data\":[");
        wasabi_series_info_v2(out, m);
        sb_puts(out, "]}");
        media_free(m);
        // This is the first request when a show opens; up_next and seasons fire
        // right after. Warm the whole franchise now (parallel) so those resolve
        // from cache instead of each doing a cold crawl on first open. Cached
        // repeat opens cost only SD reads.
        provider_prefetch_series(aid);
        return 0;
    }
    if (strcmp(kind, "seasons") == 0 && segs[kind_idx + 1][0]) {
        // Season id is "{root}.{seq}"; map it to that season's AniList Media.
        const char *sid = segs[kind_idx + 1];
        int root = atoi(sid);
        const char *dot = strchr(sid, '.');
        int seq = (dot && dot[1]) ? atoi(dot + 1) : 1;
        if (seq < 1) seq = 1;
        int season_aid = (root > 0) ? season_aid_for(root, seq) : 0;
        if (season_aid <= 0) season_aid = root;
        MediaInfo *rm = get_media(root, 0);
        if (!rm) { wasabi_empty_list(out); return 0; }
        ProviderEpisode *eps = NULL; int n = 0; char *show = NULL;
        int rc = provider_episodes(season_aid, &eps, &n, &show);
        free(show);
        StrBuf items; sb_init(&items);
        int cnt = 0;
        if (rc == 0 && n > 0) {
            for (int i = 0; i < n && i < 300; i++) {
                if (cnt) sb_putc(&items, ',');
                wasabi_episode_object_season(&items, rm, season_aid, &eps[i], "kaa", "sub", "kaa", seq);
                cnt++;
            }
            free_provider_eps(eps, n);
            n = 0;
            eps = NULL;
        }
        if (cnt == 0) {
            // An EMPTY episodes list crashes the client for any season (data
            // abort 0x38, missing episode map entry — confirmed on-device with
            // Blue Box S1). Always keep one crash-safe "Coming Soon" row.
            // Known-unplayable seasons are normally omitted from the seasons
            // list entirely (series_visible_parts), so this row rarely shows.
            ProviderEpisode pe;
            make_synth_ep(&pe, 1, "Coming Soon");
            wasabi_episode_object_season(&items, rm, season_aid, &pe, "kaa", "sub", "kaa-1", seq);
            provider_episode_free(&pe);
            cnt = 1;
        }
        list_response_from_items(out, items.buf, items.len, cnt);
        sb_free(&items);
        media_free(rm);
        return 0;
    }
    if (strcmp(kind, "episodes") == 0 && segs[kind_idx + 1][0]) {
        int aid, num; char prov[32], cat[16], slug[160];
        if (parse_eid_parts(segs[kind_idx + 1], &aid, &num, prov, sizeof(prov), cat, sizeof(cat), slug, sizeof(slug)) != 0) {
            wasabi_empty_list(out); return 0;
        }
        int root = aid, seq = 1;
        series_root_seq(aid, &root, &seq);
        MediaInfo *rm = get_media(root, 0);
        if (!rm) { wasabi_empty_list(out); return 0; }
        StrBuf item; sb_init(&item);
        ProviderEpisode pe;
        if (provider_episode_get(aid, num, &pe) != 0) make_synth_ep(&pe, num, NULL);
        wasabi_episode_object_season(&item, rm, aid, &pe, prov, cat, "kaa", seq);
        provider_episode_free(&pe);
        list_response_from_items(out, item.buf, item.len, 1);
        sb_free(&item);
        media_free(rm);
        return 0;
    }
    if (strcmp(kind, "movies") == 0 || strcmp(kind, "movie_listings") == 0) {
        wasabi_empty_list(out);
        return 0;
    }
    wasabi_empty_list(out);
    (void)path; (void)query; (void)status;
    return 0;
}

// Build a browse/search items array from media list. Sequel seasons (AniList
// PREQUEL edge present) are skipped: the franchise's first season owns the card.
static void build_media_items(StrBuf *items, MediaInfo **medias, int count, int as_episode) {
    int first = 1;
    for (int i = 0; i < count; i++) {
        MediaInfo *m = medias[i];
        if (!m) continue;
        if (m->status && (strcmp(m->status, "NOT_YET_RELEASED") == 0 || strcmp(m->status, "CANCELLED") == 0))
            continue;
        if (media_hidden_sequel(m))
            continue;
        if (provider_is_unplayable(m->id))
            continue;
        if (!first) sb_putc(items, ',');
        first = 0;
        if (as_episode) wasabi_browse_object_episode(items, m, 1);
        else wasabi_browse_object_series(items, m);
    }
}

// ---------------------------------------------------------------- discover
static int handle_discover(const char *query, StrBuf *out, int ns, char segs[][300]) {
    if (strcmp(segs[1], "browse") == 0) {
        int n = query_get_int(query, "n", 20);
        int start = query_get_int(query, "start", 0);
        if (n < 1) n = 20; if (n > 50) n = 50;
        if (start < 0) start = 0;
        int page = start / n + 1;
        char *sort_by = query_get_dup(query, "sort_by");
        char *mtype = query_get_dup(query, "type");
        const char *sort = "POPULARITY_DESC";
        const char *status_filter = NULL;
        if (sort_by && (str_ieq(sort_by, "newly_added") || str_ieq(sort_by, "newest") || str_ieq(sort_by, "recent"))) {
            sort = "START_DATE_DESC"; status_filter = "RELEASING";
        } else if (sort_by && (str_ieq(sort_by, "trending") || str_ieq(sort_by, "score"))) {
            sort = "TRENDING_DESC";
        } else if (sort_by && str_ieq(sort_by, "popular")) {
            sort = "POPULARITY_DESC";
        }
        MediaInfo **items = NULL; int count = 0, total = 0;
        if (anilist_collection(sort, status_filter, page, n, &items, &count, &total) != 0) {
            wasabi_empty_list(out);
        } else {
            StrBuf arr; sb_init(&arr);
            build_media_items(&arr, items, count, mtype && str_ieq(mtype, "episode"));
            list_response_from_items(out, arr.buf, arr.len, total);
            sb_free(&arr);
            media_list_free(items, count);
        }
        free(sort_by); free(mtype);
        return 0;
    }
    if (strcmp(segs[1], "search") == 0) {
        char *q = query_get_dup(query, "q");
        if (!q) q = query_get_dup(query, "query");
        int n = query_get_int(query, "n", 20);
        if (n < 1) n = 20; if (n > 50) n = 50;
        char *stype = query_get_dup(query, "type");
        const char *group_type = "top_results";
        int as_ep = 0;
        int only_movies = 0;
        if (stype) {
            if (str_ieq(stype, "episode") || str_ieq(stype, "episodes")) { group_type = "episode"; as_ep = 1; }
            else if (str_ieq(stype, "movie") || str_ieq(stype, "movies") || str_ieq(stype, "movie_listing")) { group_type = "movie_listing"; only_movies = 1; }
            else if (str_ieq(stype, "series") || str_ieq(stype, "tv") || str_ieq(stype, "ona") || str_ieq(stype, "ova")) group_type = "series";
        }
        if (!q || !*q) {
            wasabi_search_response(out, group_type, "[]", 0);
        } else {
            MediaInfo **items = NULL; int count = 0, total = 0;
            if (anilist_search(q, 1, n, &items, &count, &total) != 0) {
                wasabi_search_response(out, group_type, "[]", 0);
            } else {
                StrBuf arr; sb_init(&arr);
                sb_putc(&arr, '[');
                int first = 1;
                for (int i = 0; i < count; i++) {
                    MediaInfo *m = items[i];
                    if (!m) continue;
                    if (m->status && (strcmp(m->status, "NOT_YET_RELEASED") == 0 || strcmp(m->status, "CANCELLED") == 0)) continue;
                    if (media_hidden_sequel(m)) continue;
                    if (only_movies && !(m->format && strcmp(m->format, "MOVIE") == 0)) continue;
                    if (provider_is_unplayable(m->id)) continue;
                    if (!first) sb_putc(&arr, ',');
                    first = 0;
                    if (as_ep) wasabi_browse_object_episode(&arr, m, 1);
                    else wasabi_browse_object_series(&arr, m);
                }
                sb_putc(&arr, ']');
                wasabi_search_response(out, group_type, arr.buf ? arr.buf : "[]", total);
                sb_free(&arr);
                media_list_free(items, count);
            }
        }
        free(q); free(stype);
        return 0;
    }
    if ((ns == 3 && strcmp(segs[1], "similar_to") == 0) ||
        (ns == 4 && strcmp(segs[2], "similar_to") == 0)) {
        const char *sid = (ns == 3) ? segs[2] : segs[3];
        int aid = parse_aid(sid);
        MediaInfo **items = NULL; int count = 0;
        if (aid <= 0 || anilist_recommendations(aid, &items, &count) != 0) {
            wasabi_empty_list(out);
        } else {
            StrBuf arr; sb_init(&arr);
            build_media_items(&arr, items, count, 0);
            int cnt = 0;
            for (int i = 0; i < count; i++) if (items[i]) cnt++;
            // The details screen loads these recommended shows next; queue them
            // for background prewarm so opening one resolves from cache.
            for (int i = 0; i < count; i++)
                if (items[i]) provider_prewarm_enqueue(items[i]->id);
            // The app opens the TOP recommendation right away (before idle
            // prewarm can run), so warm it synchronously: its parallel prefetch
            // (~1 s) replaces the app's serial cold up_next+seasons load (~2 s).
            for (int i = 0; i < count; i++) {
                if (items[i] && !provider_is_unplayable(items[i]->id)) {
                    provider_prefetch_series(items[i]->id);
                    break;
                }
            }
            list_response_from_items(out, arr.buf, arr.len, cnt);
            sb_free(&arr);
            media_list_free(items, count);
        }
        return 0;
    }
    if (strcmp(segs[1], "up_next") == 0) {
        const char *account = segs[2];
        int episode_form = 0, series_form = 0, account_wide = 0;
        int aid = -1, req_num = 0;
        int a2, num2; char prov2[32], cat2[16], slug2[160];
        if (parse_eid_parts(account, &a2, &num2, prov2, sizeof(prov2), cat2, sizeof(cat2), slug2, sizeof(slug2)) == 0) {
            episode_form = 1; aid = a2; req_num = num2;
        } else if (is_digits(account)) {
            series_form = 1; aid = atoi(account);
        } else if (strchr(account, '.') != NULL) {
            series_form = 1; aid = parse_aid(account);
        } else {
            account_wide = 1;
        }
        MediaInfo *m = NULL; ProviderEpisode *eps = NULL; int n = 0; char *show = NULL;
        int target_num = 0, playhead = 0, never_watched = 1, fully = 0;
        int provider_ok = 0;
        if (account_wide) {
            // account-wide: first playhead row
            if (store_playhead_count() > 0) {
                const PlayheadRow *r = store_playhead_at(0);
                if (r && parse_eid_parts(r->content_id, &a2, &num2, prov2, sizeof(prov2), cat2, sizeof(cat2), slug2, sizeof(slug2)) == 0) {
                    aid = a2;
                    target_num = num2; playhead = r->playhead; fully = r->fully_watched; never_watched = 0;
                }
            }
        }
        if (aid > 0) {
            m = get_media(aid, 0);
            if (m && provider_episodes(aid, &eps, &n, &show) == 0 && n > 0) provider_ok = 1;
        }
        free(show);
        if (aid > 0 && m && provider_ok) {
            if (episode_form) {
                // /discover/up_next/{episode_id} is the "what plays after this episode"
                // lookup (Up Next overlay / auto-play). Always advance to the next
                // episode; returning the current one made the player loop it.
                int idx = -1;
                for (int i = 0; i < n; i++) if (eps[i].number == req_num) { idx = i; break; }
                if (idx >= 0 && idx + 1 < n) {
                    target_num = eps[idx + 1].number;
                } else if (idx < 0) {
                    target_num = eps[0].number;
                } else {
                    target_num = 0; // last episode: nothing up next
                }
                playhead = 0; fully = 0; never_watched = 1;
            } else if (series_form) {
                // /discover/up_next/{series_id}: resume the in-progress episode, or
                // advance if that episode has finished. The client posts playhead=N
                // with fully_watched=false even at the end, so treat playhead near the
                // episode duration as finished.
                const PlayheadRow *row = NULL;
                for (int i = 0; i < store_playhead_count(); i++) {
                    const PlayheadRow *r = store_playhead_at(i);
                    int ra, rn; char rp[32], rc[16], rs[160];
                    if (r && parse_eid_parts(r->content_id, &ra, &rn, rp, sizeof(rp), rc, sizeof(rc), rs, sizeof(rs)) == 0 && ra == aid) {
                        row = r; break;
                    }
                }
                if (row) {
                    int ra, watched_num; char rp[32], rc[16], rs[160];
                    if (parse_eid_parts(row->content_id, &ra, &watched_num, rp, sizeof(rp), rc, sizeof(rc), rs, sizeof(rs)) == 0) {
                        int idx = -1;
                        for (int i = 0; i < n; i++) if (eps[i].number == watched_num) { idx = i; break; }
                        playhead = row->playhead; fully = row->fully_watched;
                        int completed = fully;
                        if (!completed && idx >= 0 && playhead > 0 && eps[idx].duration_ms > 0 &&
                            (int64_t)playhead * 1000 >= (int64_t)eps[idx].duration_ms * 98 / 100)
                            completed = 1;
                        if (idx >= 0 && !completed && playhead > 0) {
                            target_num = watched_num; never_watched = 0;
                        } else {
                            int next_idx = (idx >= 0) ? idx + 1 : 0;
                            if (next_idx < n) {
                                target_num = eps[next_idx].number;
                                never_watched = 1; fully = 0; playhead = 0;
                            } else {
                                target_num = 0; // finished last episode
                            }
                        }
                    }
                } else {
                    target_num = eps[0].number; never_watched = 1; fully = 0; playhead = 0;
                }
            } else if (!account_wide) {
                target_num = eps[0].number; never_watched = 1; fully = 0; playhead = 0;
            }
            if (target_num > 0) {
                char eid[256];
                snprintf(eid, sizeof(eid), "%d.%d.kaa.sub.kaa", aid, target_num);
                char sid[32], seid[40];
                snprintf(sid, sizeof(sid), "%d", aid);
                snprintf(seid, sizeof(seid), "%d.1", aid);
                sb_puts(out, "{\"total\":1,\"data\":[{");
                sb_printf(out, "\"playhead\":%d,\"fully_watched\":%s,\"never_watched\":%s,\"completion_status\":%s,\"panel\":",
                          playhead, fully ? "true" : "false", never_watched ? "true" : "false", fully ? "true" : "false");
                const ProviderEpisode *tep = NULL;
                for (int i = 0; i < n; i++) if (eps[i].number == target_num) { tep = &eps[i]; break; }
                ProviderEpisode synth;
                if (!tep) { make_synth_ep(&synth, target_num, NULL); tep = &synth; }
                StrBuf panel; sb_init(&panel);
                wasabi_episode_object(&panel, m, tep, "kaa", "sub", "kaa");
                sb_append(out, panel.buf, panel.len);
                sb_free(&panel);
                if (tep == &synth) provider_episode_free(&synth);
                sb_puts(out, ",\"media_type\":\"episode\",\"series_id\":"); sb_json_str(out, sid);
                sb_puts(out, ",\"season_id\":"); sb_json_str(out, seid);
                sb_puts(out, ",\"id\":"); sb_json_str(out, eid);
                sb_puts(out, ",\"listing_id\":"); sb_json_str(out, sid);
                sb_puts(out, ",\"shortcut\":false,\"is_new\":false}],\"meta\":{\"versions_considered\":false,\"marathon_interrupt\":false,\"alternate_panel\":{}},\"episode_image_path\":\"\"}");
            } else {
                sb_puts(out, "{\"total\":0,\"data\":[],\"meta\":{\"versions_considered\":false,\"marathon_interrupt\":false,\"alternate_panel\":{}},\"episode_image_path\":\"\"}");
            }
        } else {
            sb_puts(out, "{\"total\":0,\"data\":[],\"meta\":{\"versions_considered\":false,\"marathon_interrupt\":false,\"alternate_panel\":{}},\"episode_image_path\":\"\"}");
        }
        if (eps) free_provider_eps(eps, n);
        if (m) media_free(m);
        return 0;
    }
    if (strcmp(segs[1], "previous_episode") == 0) {
        wasabi_empty_list(out);
        return 0;
    }
    if ((ns == 3 && strcmp(segs[2], "history") == 0) || (strcmp(segs[1], "history") == 0)) {
        StrBuf items; sb_init(&items);
        int cnt = 0;
        for (int i = 0; i < store_playhead_count() && cnt < 30; i++) {
            const PlayheadRow *r = store_playhead_at(i);
            if (!r) continue;
            int aid, num; char prov[32], cat[16], slug[160];
            if (parse_eid_parts(r->content_id, &aid, &num, prov, sizeof(prov), cat, sizeof(cat), slug, sizeof(slug)) != 0) continue;
            MediaInfo *m = get_media(aid, 0);
            if (cnt) sb_putc(&items, ',');
            char sid[32]; snprintf(sid, sizeof(sid), "%d", aid);
            sb_puts(&items, "{\"id\":"); sb_json_str(&items, r->content_id);
            sb_puts(&items, ",\"date_played\":"); sb_json_str(&items, r->last_modified);
            sb_puts(&items, ",\"parent_id\":"); sb_json_str(&items, sid);
            sb_puts(&items, ",\"parent_type\":\"series\",");
            sb_printf(&items, "\"playhead\":%d,\"fully_watched\":%s,\"panel\":",
                      r->playhead, r->fully_watched ? "true" : "false");
            if (m) {
                ProviderEpisode pe;
                if (provider_episode_get(aid, num, &pe) != 0) make_synth_ep(&pe, num, NULL);
                wasabi_episode_object(&items, m, &pe, prov, cat, slug);
                provider_episode_free(&pe);
            } else sb_puts(&items, "{}");
            sb_putc(&items, '}');
            if (m) media_free(m);
            cnt++;
        }
        list_response_from_items(out, items.buf, items.len, cnt);
        sb_free(&items);
        return 0;
    }
    if ((ns == 3 && strcmp(segs[2], "watchlist") == 0) || (strcmp(segs[1], "watchlist") == 0)) {
        StrBuf items; sb_init(&items);
        int cnt = 0;
        for (int i = 0; i < store_watchlist_count(); i++) {
            const WatchlistRow *r = store_watchlist_at(i);
            if (!r) continue;
            int aid = parse_aid(r->series_id);
            MediaInfo *m = aid > 0 ? get_media(aid, 0) : NULL;
            if (!m) continue;
            if (cnt) sb_putc(&items, ',');
            sb_puts(&items, "{\"id\":"); sb_json_str(&items, r->series_id);
            sb_printf(&items, ",\"is_favorite\":%s,\"date_added\":", r->is_favorite ? "true" : "false");
            char da[48]; snprintf(da, sizeof(da), "%s", r->date_added);
            if (da[0] && strchr(da, 'Z') && !strchr(da, '.')) {
                size_t l = strlen(da);
                if (l + 4 < sizeof(da)) { da[l - 1] = '.'; da[l] = '0'; da[l + 1] = '0'; da[l + 2] = '0'; da[l + 3] = 'Z'; da[l + 4] = 0; }
            }
            sb_json_str(&items, da);
            sb_puts(&items, ",\"never_watched\":true,\"fully_watched\":false,\"completion_status\":false,\"playhead\":0,\"panel\":");
            StrBuf panel; sb_init(&panel);
            wasabi_series_object(&panel, m);
            if (panel.len && panel.buf[panel.len - 1] == '}') {
                panel.len--; panel.buf[panel.len] = 0;
                sb_puts(&panel, ",\"episode_metadata\":");
                wasabi_series_panel_episode_meta(&panel, m);
                sb_putc(&panel, '}');
            }
            sb_append(&items, panel.buf, panel.len);
            sb_free(&panel);
            sb_putc(&items, '}');
            media_free(m);
            cnt++;
        }
        list_response_from_items(out, items.buf, items.len, cnt);
        sb_free(&items);
        return 0;
    }
    (void)ns;
    wasabi_empty_list(out);
    return 0;
}

// ---------------------------------------------------------------- home feed
// Home sections. "Newly Added" was removed: it surfaced shows KAA has not
// indexed yet (unplayable) and is the origin of most first-open confusion.
// Those shows remain reachable via Browse/Search.
static const char *SEC_IDS[2] = { "trending", "popular" };
static const char *SEC_TITLES[2] = { "Trending Now", "Popular" };
static const char *SEC_ANALYTICS[2] = { "Home_Trending", "Home_Popular" };

static int handle_home(const char *path, StrBuf *out) {
    if (strcmp(path, "/f/v1/home") == 0) {
        MediaInfo **items = NULL; int count = 0, total = 0;
        MediaInfo *hero = NULL;
        if (anilist_collection("TRENDING_DESC", NULL, 1, 12, &items, &count, &total) == 0) {
            for (int i = 0; i < count; i++) {
                MediaInfo *m = items[i];
                if (!m) continue;
                if (m->status && strcmp(m->status, "NOT_YET_RELEASED") == 0) continue;
                if (media_hidden_sequel(m)) continue;
                if (provider_is_unplayable(m->id)) continue;
                hero = m; break;
            }
        }
        wasabi_home_foxhound(out, hero, SEC_TITLES, SEC_IDS, SEC_ANALYTICS, 2);
        if (items) media_list_free(items, count);
        return 0;
    }
    if (str_starts_with(path, "/f/v1/collections/") || str_starts_with(path, "/f/v1/collection/")) {
        const char *cid = strrchr(path, '/');
        cid = cid ? cid + 1 : "trending";
        const char *sort = "TRENDING_DESC"; const char *st = NULL; int per = 20;
        if (strcmp(cid, "popular") == 0) sort = "POPULARITY_DESC";
        else if (strcmp(cid, "recent") == 0 || strcmp(cid, "newly_added") == 0) { sb_puts(out, "{\"recommendations\":[]}"); return 0; }
        else if (strcmp(cid, "upcoming") == 0) { sb_puts(out, "{\"recommendations\":[]}"); return 0; }
        MediaInfo **items = NULL; int count = 0, total = 0;
        if (anilist_collection(sort, st, 1, per, &items, &count, &total) != 0) {
            sb_puts(out, "{\"recommendations\":[]}");
        } else {
            // filter out unreleased/cancelled items without double-freeing pointers
            int w = 0;
            for (int i = 0; i < count; i++) {
                MediaInfo *m = items[i];
                if (m && m->status && (strcmp(m->status, "NOT_YET_RELEASED") == 0 || strcmp(m->status, "CANCELLED") == 0)) {
                    media_free(m);
                    continue;
                }
                if (m && media_hidden_sequel(m)) {
                    media_free(m);
                    continue;
                }
                if (m && provider_is_unplayable(m->id)) {
                    media_free(m);
                    continue;
                }
                items[w++] = m;
            }
            for (int i = w; i < count; i++) items[i] = NULL; // slots may alias survivors
            wasabi_fox_collection_content(out, items, w);
            media_list_free(items, count);
        }
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------- playback / sessions
static int handle_play_route(const char *eid, StrBuf *out, char *ctype, size_t ctype_cap, int *status) {
    HlsSession *s = hls_get_session(eid);
    if (!s) {
        snprintf(g_last_error, sizeof(g_last_error), "hls_get_session(%s) failed", eid);
        *status = 502;
        sb_puts(out, "{\"error\":\"stream unavailable\"}");
        return -1;
    }
    char url[512], sub_url[512];
    snprintf(url, sizeof(url), "http://127.0.0.1:8000/hls/%s/master.m3u8", eid);
    if (hls_session_has_sub(s)) snprintf(sub_url, sizeof(sub_url), "http://127.0.0.1:8000/hls/%s/sub.ass", eid);
    else sub_url[0] = 0;
    int aid, num; char prov[32], cat[16], slug[160];
    parse_eid_parts(eid, &aid, &num, prov, sizeof(prov), cat, sizeof(cat), slug, sizeof(slug));
    const char *audio = (strcmp(cat, "dub") == 0) ? "en-US" : "ja-JP";
    char token[320];
    snprintf(token, sizeof(token), "sess-%lld-%s", (long long)time(NULL) * 1000LL, eid);
    wasabi_streams_response(out, url, audio, token, eid, sub_url[0] ? sub_url : NULL);
    snprintf(ctype, ctype_cap, "application/json");
    *status = 200;
    return 0;
}

static void save_playhead_from_json_obj(const JVal *it) {
    if (!it || it->type != J_OBJ) return;
    const char *cid = jstr(jobj_get(it, "content_id"), NULL);
    if (!cid || !*cid) return;
    int ph = (int)jint(jobj_get(it, "playhead"), 0);
    int fw = jbool(jobj_get(it, "fully_watched"), 0);
    store_set_playhead(cid, ph, fw);
    plog("store: set playhead %s=%d fw=%d (json)", cid, ph, fw);
}

static int try_parse_playheads_json(const char *body, size_t body_len) {
    if (!body || !body_len) return 0;
    Arena a; arena_init(&a);
    JVal *root = json_parse(&a, body, body_len);
    int parsed = 0;
    if (root) {
        if (root->type == J_ARR) {
            for (int i = 0; i < root->count; i++) {
                save_playhead_from_json_obj(jidx(root, (size_t)i));
                parsed++;
            }
        } else if (root->type == J_OBJ) {
            const JVal *data = jobj_get(root, "data");
            if (data && data->type == J_ARR) {
                for (int i = 0; i < data->count; i++) {
                    save_playhead_from_json_obj(jidx(data, (size_t)i));
                    parsed++;
                }
            } else if (jobj_get(root, "content_id")) {
                save_playhead_from_json_obj(root);
                parsed++;
            }
        }
    }
    arena_free(&a);
    return parsed;
}

static int try_parse_playheads_form(const char *body) {
    if (!body || !*body) return 0;
    char *cid = form_value_dup(body, "content_id");
    if (!cid) cid = form_value_dup(body, "id");
    if (!cid || !*cid) { free(cid); return 0; }
    char *ph = form_value_dup(body, "playhead");
    char *fw = form_value_dup(body, "fully_watched");
    int pv = ph ? atoi(ph) : 0;
    int fv = fw ? atoi(fw) : 0;
    store_set_playhead(cid, pv, fv);
    plog("store: set playhead %s=%d fw=%d (form)", cid, pv, fv);
    free(cid); free(ph); free(fw);
    return 1;
}

static int try_parse_watchlist_json(const char *body, size_t body_len) {
    if (!body || !body_len) return 0;
    Arena a; arena_init(&a);
    JVal *root = json_parse(&a, body, body_len);
    int parsed = 0;
    if (root && root->type == J_OBJ) {
        const char *v = jstr(jobj_get(root, "content_id"), NULL);
        if (!v) v = jstr(jobj_get(root, "series_id"), NULL);
        if (!v) v = jstr(jobj_get(root, "id"), NULL);
        if (v && *v) { store_watchlist_add(v); plog("store: watchlist add %s (json)", v); parsed = 1; }
    }
    arena_free(&a);
    return parsed;
}

static int try_parse_watchlist_form(const char *body) {
    if (!body || !*body) return 0;
    char *v = form_value_dup(body, "content_id");
    if (!v) v = form_value_dup(body, "series_id");
    if (!v) v = form_value_dup(body, "id");
    int ok = v && *v;
    if (ok) { store_watchlist_add(v); plog("store: watchlist add %s (form)", v); }
    free(v);
    return ok ? 1 : 0;
}

static int handle_store_routes(const char *method, int ns, char segs[][300], const char *query,
                               const char *body, size_t body_len, StrBuf *out, int *status) {
    // /{account}/playheads[/batch]
    if (ns >= 2 && strcmp(segs[1], "playheads") == 0) {
        if (strcmp(method, "GET") == 0) {
            StrBuf items; sb_init(&items);
            for (int i = 0; i < store_playhead_count(); i++) {
                const PlayheadRow *r = store_playhead_at(i);
                if (!r) continue;
                if (i) sb_putc(&items, ',');
                wasabi_playhead(&items, r->content_id, r->playhead, r->fully_watched);
            }
            list_response_from_items(out, items.buf, items.len, store_playhead_count());
            sb_free(&items);
            return 0;
        }
        if (strcmp(method, "POST") == 0) {
            const char *parse_body = body ? body : "";
            size_t parse_len = body_len ? body_len : strlen(parse_body);
            if (!try_parse_playheads_json(parse_body, parse_len)) {
                char *copy = str_dup_len(parse_body, parse_len);
                if (copy) { try_parse_playheads_form(copy); free(copy); }
            }
            sb_puts(out, "{}");
            return 0;
        }
    }
    if (ns >= 2 && strcmp(segs[1], "watch-history") == 0) {
        if (strcmp(method, "DELETE") == 0) { sb_puts(out, "{}"); return 0; }
        if (ns >= 3 && strcmp(segs[2], "series") == 0) { sb_puts(out, "{}"); return 0; }
        // GET -> same as discover history (call helper by faking segs)
        char tmp[3][300]; snprintf(tmp[0], sizeof(tmp[0]), "discover"); snprintf(tmp[1], sizeof(tmp[1]), "history"); tmp[2][0] = 0;
        char (*arr)[300] = tmp;
        return handle_discover(query, out, 3, arr);
    }
    if (ns >= 2 && strcmp(segs[1], "watchlist") == 0) {
        if (strcmp(method, "GET") == 0) {
            char tmp[3][300]; snprintf(tmp[0], sizeof(tmp[0]), "discover"); snprintf(tmp[1], sizeof(tmp[1]), "watchlist"); tmp[2][0] = 0;
            return handle_discover(query, out, 3, tmp);
        }
        const char *sid = NULL;
        if (ns >= 3 && segs[2][0]) sid = segs[2];
        if (strcmp(method, "POST") == 0) {
            if (sid) store_watchlist_add(sid);
            else {
                const char *parse_body = body ? body : "";
                size_t parse_len = body_len ? body_len : strlen(parse_body);
                if (!try_parse_watchlist_json(parse_body, parse_len)) {
                    char *copy = str_dup_len(parse_body, parse_len);
                    if (copy) { try_parse_watchlist_form(copy); free(copy); }
                }
            }
            sb_puts(out, "{}");
            return 0;
        }
        if (strcmp(method, "DELETE") == 0) {
            if (sid) store_watchlist_remove(sid);
            else {
                char *q = query_get_dup(query, "content_id");
                if (q) store_watchlist_remove(q);
                free(q);
                Arena a; arena_init(&a);
                JVal *root = json_parse(&a, body ? body : "", body_len);
                if (root) {
                    const char *v = jstr(jobj_get(root, "content_id"), NULL);
                    if (!v) v = jstr(jobj_get(root, "series_id"), NULL);
                    if (v) store_watchlist_remove(v);
                }
                arena_free(&a);
            }
            sb_puts(out, "{}");
            return 0;
        }
    }
    return 1;
}

// ---------------------------------------------------------------- diagnostics
static int p1_resolve(const char *query, StrBuf *out) {
    int aid = query_get_int(query, "aid", 207191);
    MediaInfo *m = anilist_fetch(aid, 1);
    if (!m) { snprintf(g_last_error, sizeof(g_last_error), "anilist_fetch(%d) failed", aid); return -1; }
    char *slug = NULL; double score = 0;
    int rc = kaa_resolve_slug(m, &slug, &score);
    sb_printf(out, "{\"aid\":%d,\"title_en\":", aid); sb_json_str(out, m->title_en ? m->title_en : "");
    sb_puts(out, ",\"title_romaji\":"); sb_json_str(out, m->title_romaji ? m->title_romaji : "");
    sb_printf(out, ",\"format\":\"%s\",\"episodes\":%d,\"season_year\":%d,\"kaa_rc\":%d,",
              m->format ? m->format : "", m->episodes, m->season_year, rc);
    sb_puts(out, "\"kaa_slug\":"); sb_json_str(out, slug ? slug : "");
    sb_printf(out, ",\"kaa_score\":%.3f", score);
    if (rc == 0 && slug) {
        KaaShow sh;
        if (kaa_fetch_show(slug, &sh) == 0) {
            sb_puts(out, ",\"show\":{\"title\":"); sb_json_str(out, sh.title ? sh.title : "");
            sb_puts(out, ",\"title_en\":"); sb_json_str(out, sh.title_en ? sh.title_en : "");
            sb_printf(out, ",\"type\":\"%s\",\"year\":%d,\"episode_duration\":%d,\"has_dub\":%d}",
                      sh.type ? sh.type : "", sh.year, sh.episode_duration, sh.has_dub);
            kaa_show_free(&sh);
        }
        KaaEpisode *eps = NULL; int n = 0;
        if (kaa_fetch_episodes(slug, aid, &eps, &n) == 0) {
            sb_printf(out, ",\"episode_count\":%d,\"first_eps\":[", n);
            for (int i = 0; i < n && i < 3; i++) {
                if (i) sb_putc(out, ',');
                sb_printf(out, "{\"n\":%d,\"slug\":", eps[i].number); sb_json_str(out, eps[i].slug ? eps[i].slug : "");
                sb_puts(out, ",\"title\":"); sb_json_str(out, eps[i].title ? eps[i].title : "");
                sb_putc(out, '}');
            }
            sb_puts(out, "],\"last_ep\":");
            if (n > 0) sb_printf(out, "%d", eps[n - 1].number); else sb_puts(out, "null");
            kaa_episodes_free(eps, n);
        }
    }
    if (slug) free(slug);
    media_free(m);
    return 0;
}

static int p1_episode(const char *query, StrBuf *out) {
    int aid = query_get_int(query, "aid", 207191);
    int ep = query_get_int(query, "ep", 1);
    KrussInfo ki; ProviderEpisode pe; char *show_slug = NULL;
    int rc = provider_play(aid, ep, &ki, &pe, &show_slug);
    sb_printf(out, "{\"aid\":%d,\"ep\":%d,\"rc\":%d", aid, ep, rc);
    if (rc != 0) { sb_puts(out, "}"); snprintf(g_last_error, sizeof(g_last_error), "provider_play(%d,%d) rc=%d", aid, ep, rc); return 0; }
    sb_puts(out, ",\"show_slug\":"); sb_json_str(out, show_slug ? show_slug : "");
    sb_puts(out, ",\"ep_slug\":"); sb_json_str(out, pe.ep_slug ? pe.ep_slug : "");
    sb_puts(out, ",\"title\":"); sb_json_str(out, pe.title ? pe.title : "");
    sb_puts(out, ",\"manifest\":"); sb_json_str(out, ki.manifest_url ? ki.manifest_url : "");
    sb_puts(out, ",\"subs\":[");
    for (int i = 0; i < ki.nsubs; i++) {
        if (i) sb_putc(out, ',');
        sb_puts(out, "{\"language\":"); sb_json_str(out, ki.subs[i].language ? ki.subs[i].language : "");
        sb_puts(out, ",\"name\":"); sb_json_str(out, ki.subs[i].name ? ki.subs[i].name : "");
        sb_puts(out, ",\"url\":"); sb_json_str(out, ki.subs[i].url ? ki.subs[i].url : "");
        sb_putc(out, '}');
    }
    sb_puts(out, "]}");
    kruss_info_free(&ki);
    free(pe.show_slug); free(pe.ep_slug); free(pe.title); free(show_slug);
    return 0;
}

static int p1_play(const char *query, StrBuf *out) {
    int aid = query_get_int(query, "aid", 207191);
    int ep = query_get_int(query, "ep", 1);
    char eid[128];
    snprintf(eid, sizeof(eid), "%d.%d.kaa.sub.kaa-%d", aid, ep, ep);
    HlsSession *s = hls_get_session(eid);
    if (!s) { snprintf(g_last_error, sizeof(g_last_error), "hls_get_session(%s) failed", eid); return -1; }
    sb_puts(out, "{\"eid\":"); sb_json_str(out, eid);
    sb_printf(out, ",\"has_sub\":%d", hls_session_has_sub(s));
    sb_printf(out, ",\"master\":\"http://127.0.0.1:8000/hls/%s/master.m3u8\"", eid);
    sb_printf(out, ",\"ass\":\"http://127.0.0.1:8000/hls/%s/sub.ass\"", eid);
    sb_puts(out, "}");
    return 0;
}

static int handle_hls(const char *path, StrBuf *out, char *ctype, size_t ctype_cap, int *status) {
    const char *p = path + 5;
    const char *slash = strchr(p, '/');
    if (!slash) { *status = 404; return -1; }
    char eid[256];
    size_t elen = (size_t)(slash - p);
    if (elen >= sizeof(eid)) elen = sizeof(eid) - 1;
    memcpy(eid, p, elen); eid[elen] = '\0';
    const char *rest = slash + 1;
    HlsSession *s = hls_get_session(eid);
    if (!s) { *status = 502; return -1; }
    return hls_handle(s, rest, out, ctype, ctype_cap, status);
}

// ---------------------------------------------------------------- main dispatch
int bridge_handle(const char *method, const char *path, const char *query,
                  const char *body, size_t body_len,
                  StrBuf *out, char *ctype, size_t ctype_cap, int *status) {
    if (!method) method = "GET";
    snprintf(ctype, ctype_cap, "application/json");
    *status = 200;
    g_last_error[0] = '\0';

    // Parse path segments.
    char segs[12][300];
    memset(segs, 0, sizeof(segs));
    int ns = 0;
    {
        const char *p = path;
        while (*p && ns < 12) {
            while (*p == '/') p++;
            if (!*p) break;
            const char *e = p;
            while (*e && *e != '/') e++;
            size_t l = (size_t)(e - p);
            if (l >= 300) l = 299;
            memcpy(segs[ns], p, l); segs[ns][l] = 0;
            ns++;
            p = e;
        }
    }

    // Diagnostics
    if (strcmp(path, "/p1/resolve") == 0) return p1_resolve(query, out);
    if (strcmp(path, "/p1/episode") == 0) return p1_episode(query, out);
    if (strcmp(path, "/p1/play") == 0) return p1_play(query, out);
    if (str_starts_with(path, "/hls/")) return handle_hls(path, out, ctype, ctype_cap, status);

    // Auth/static
    if (handle_auth_static(path, query, body, out, ctype, ctype_cap, status) == 0) return 0;

    // CMS routes (with optional bucket prefixes)
    if (ns >= 1 && strcmp(segs[0], "cms") == 0) {
        return handle_cms(path, query, out, status, 1, segs);
    }
    // Home feed
    if (handle_home(path, out) == 0) return 0;

    // Discovery routes
    if (ns >= 2 && strcmp(segs[0], "discover") == 0) {
        return handle_discover(query, out, ns, segs);
    }

    // Playback: /v1/{eid}/console/switch/play or /{account}/console/switch/play
    if (ns >= 4 && strcmp(segs[ns - 1], "play") == 0 && strcmp(segs[ns - 2], "switch") == 0 &&
        strcmp(segs[ns - 3], "console") == 0) {
        const char *eid = NULL;
        if (strcmp(segs[0], "v1") == 0 && ns >= 5) eid = segs[1];
        else if (ns >= 4) eid = segs[0];
        if (eid) return handle_play_route(eid, out, ctype, ctype_cap, status);
    }
    if (ns >= 4 && strstr(path, "/console/switch/download")) {
        *status = 501;
        sb_puts(out, "{\"error\":\"downloads not supported\"}");
        return 0;
    }
    if (ns == 2 && strcmp(segs[0], "streams") == 0) {
        return handle_play_route(segs[1], out, ctype, ctype_cap, status);
    }
    // Session keep-alive: /token/{a}/{b}/... or /v1/token/{a}/{b}/...
    if ((ns >= 3 && strcmp(segs[0], "token") == 0) ||
        (ns >= 4 && strcmp(segs[0], "v1") == 0 && strcmp(segs[1], "token") == 0)) {
        const char *tok_eid = (strcmp(segs[0], "v1") == 0) ? segs[2] : segs[1];
        char *ph = query_get_dup(query, "playhead");
        if (ph) {
            int pv = atoi(ph);
            if (pv > 0 && tok_eid && *tok_eid) store_set_playhead(tok_eid, pv, 0);
            free(ph);
        }
        wasabi_playback_session(out);
        return 0;
    }
    // Subscriptions / products
    if (ns >= 2 && strcmp(segs[0], "subscriptions") == 0) {
        if (ns == 2) wasabi_subscription(out);
        else if (strcmp(segs[2], "benefits") == 0) wasabi_benefits(out);
        else if (strcmp(segs[2], "products") == 0) wasabi_subscription_products(out);
        else sb_puts(out, "{\"is_eligible\":false}");
        return 0;
    }
    if (ns == 2 && strcmp(segs[0], "products") == 0) {
        wasabi_base_plan_info(out);
        return 0;
    }
    // Playheads / watchlist / watch-history
    if (ns >= 2) {
        int rc = handle_store_routes(method, ns, segs, query, body, body_len, out, status);
        if (rc == 0) return 0;
    }
    // Legacy non-/v1 play path /accounts? handled above by generic x/console/switch/play

    // Catch-all: benign {} so the client can keep going.
    sb_puts(out, "{}");
    return 0;
}
