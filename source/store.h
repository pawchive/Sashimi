// SD-backed playheads / watchlist persistence for the on-device bridge.
#ifndef ONDEVICE_STORE_H
#define ONDEVICE_STORE_H

typedef struct {
    char series_id[64];
    char date_added[32];
    int is_favorite;
} WatchlistRow;

typedef struct {
    char content_id[256];
    int playhead;
    int fully_watched;
    char last_modified[32];
} PlayheadRow;

void store_init(void);

int store_set_playhead(const char *content_id, int playhead, int fully_watched);
int store_get_playhead(const char *content_id, int *playhead, int *fully_watched);
int store_playhead_count(void);
const PlayheadRow *store_playhead_at(int index); // sorted by last_modified desc

int store_watchlist_add(const char *series_id);
int store_watchlist_remove(const char *series_id);
int store_watchlist_count(void);
const WatchlistRow *store_watchlist_at(int index);

#endif
