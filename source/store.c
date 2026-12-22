#include "store.h"
#include "sdaccess.h"
#include "util.h"
#include "plog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WL_PATH "/kaihen/crunchybridge-watchlist.tsv"
#define PH_PATH "/kaihen/crunchybridge-playheads.tsv"
#define MAX_WL 256
#define MAX_PH 512

static WatchlistRow g_wl[MAX_WL];
static int g_wl_count = 0;
static PlayheadRow g_ph[MAX_PH];
static int g_ph_count = 0;

static void now_iso(char *out, size_t cap) {
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void save_wl(void) {
    StrBuf sb; sb_init(&sb);
    for (int i = 0; i < g_wl_count; i++) {
        sb_printf(&sb, "%s\t%s\t%d\n", g_wl[i].series_id, g_wl[i].date_added, g_wl[i].is_favorite);
    }
    sd_write_text(WL_PATH, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
}

static void save_ph(void) {
    StrBuf sb; sb_init(&sb);
    for (int i = 0; i < g_ph_count; i++) {
        sb_printf(&sb, "%s\t%d\t%d\t%s\n", g_ph[i].content_id, g_ph[i].playhead,
                  g_ph[i].fully_watched, g_ph[i].last_modified);
    }
    sd_write_text(PH_PATH, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
}

void store_init(void) {
    g_wl_count = 0; g_ph_count = 0;
    char *buf = (char *)malloc(65536);
    if (!buf) return;
    int n = sd_read_text(WL_PATH, buf, 65536);
    if (n > 0) {
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line && g_wl_count < MAX_WL;
             line = strtok_r(NULL, "\n", &save)) {
            char *t1 = strchr(line, '\t'); if (!t1) continue;
            char *t2 = strchr(t1 + 1, '\t');
            *t1 = 0;
            if (t2) { *t2 = 0; }
            WatchlistRow *r = &g_wl[g_wl_count];
            memset(r, 0, sizeof(*r));
            snprintf(r->series_id, sizeof(r->series_id), "%s", line);
            snprintf(r->date_added, sizeof(r->date_added), "%s", t1 + 1);
            r->is_favorite = t2 ? atoi(t2 + 1) : 0;
            g_wl_count++;
        }
    }
    n = sd_read_text(PH_PATH, buf, 65536);
    if (n > 0) {
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line && g_ph_count < MAX_PH;
             line = strtok_r(NULL, "\n", &save)) {
            char *t1 = strchr(line, '\t'); if (!t1) continue;
            char *t2 = strchr(t1 + 1, '\t'); if (!t2) continue;
            char *t3 = strchr(t2 + 1, '\t');
            *t1 = 0; *t2 = 0; if (t3) *t3 = 0;
            PlayheadRow *r = &g_ph[g_ph_count];
            memset(r, 0, sizeof(*r));
            snprintf(r->content_id, sizeof(r->content_id), "%s", line);
            r->playhead = atoi(t1 + 1);
            r->fully_watched = atoi(t2 + 1);
            snprintf(r->last_modified, sizeof(r->last_modified), "%s", t3 ? t3 + 1 : "");
            g_ph_count++;
        }
    }
    free(buf);
    plog("store: loaded %d watchlist, %d playheads", g_wl_count, g_ph_count);
}

int store_set_playhead(const char *content_id, int playhead, int fully_watched) {
    if (!content_id || !*content_id) return -1;
    char now[32]; now_iso(now, sizeof(now));
    for (int i = 0; i < g_ph_count; i++) {
        if (strcmp(g_ph[i].content_id, content_id) == 0) {
            PlayheadRow row = g_ph[i];
            row.playhead = playhead;
            row.fully_watched = fully_watched ? 1 : 0;
            snprintf(row.last_modified, sizeof(row.last_modified), "%s", now);
            // Move the most recently updated episode to the front (history is newest-first).
            for (int k = i; k > 0; k--) g_ph[k] = g_ph[k - 1];
            g_ph[0] = row;
            save_ph();
            return 0;
        }
    }
    if (g_ph_count >= MAX_PH) {
        // drop oldest (last, since array is kept sorted newest-first)
        g_ph_count = MAX_PH - 1;
    }
    // shift right
    for (int i = g_ph_count; i > 0; i--) g_ph[i] = g_ph[i - 1];
    memset(&g_ph[0], 0, sizeof(g_ph[0]));
    snprintf(g_ph[0].content_id, sizeof(g_ph[0].content_id), "%s", content_id);
    g_ph[0].playhead = playhead;
    g_ph[0].fully_watched = fully_watched ? 1 : 0;
    snprintf(g_ph[0].last_modified, sizeof(g_ph[0].last_modified), "%s", now);
    g_ph_count++;
    save_ph();
    return 0;
}

int store_get_playhead(const char *content_id, int *playhead, int *fully_watched) {
    for (int i = 0; i < g_ph_count; i++) {
        if (strcmp(g_ph[i].content_id, content_id) == 0) {
            if (playhead) *playhead = g_ph[i].playhead;
            if (fully_watched) *fully_watched = g_ph[i].fully_watched;
            return 0;
        }
    }
    return -1;
}

int store_playhead_count(void) { return g_ph_count; }
const PlayheadRow *store_playhead_at(int index) {
    if (index < 0 || index >= g_ph_count) return NULL;
    return &g_ph[index];
}

int store_watchlist_add(const char *series_id) {
    if (!series_id || !*series_id) return -1;
    for (int i = 0; i < g_wl_count; i++)
        if (strcmp(g_wl[i].series_id, series_id) == 0) return 0;
    if (g_wl_count >= MAX_WL) g_wl_count = MAX_WL - 1;
    for (int i = g_wl_count; i > 0; i--) g_wl[i] = g_wl[i - 1];
    memset(&g_wl[0], 0, sizeof(g_wl[0]));
    snprintf(g_wl[0].series_id, sizeof(g_wl[0].series_id), "%s", series_id);
    now_iso(g_wl[0].date_added, sizeof(g_wl[0].date_added));
    g_wl[0].is_favorite = 0;
    g_wl_count++;
    save_wl();
    return 0;
}

int store_watchlist_remove(const char *series_id) {
    for (int i = 0; i < g_wl_count; i++) {
        if (strcmp(g_wl[i].series_id, series_id) == 0) {
            for (int k = i; k + 1 < g_wl_count; k++) g_wl[k] = g_wl[k + 1];
            g_wl_count--;
            save_wl();
            return 0;
        }
    }
    return -1;
}

int store_watchlist_count(void) { return g_wl_count; }
const WatchlistRow *store_watchlist_at(int index) {
    if (index < 0 || index >= g_wl_count) return NULL;
    return &g_wl[index];
}
