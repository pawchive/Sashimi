// Wasabi (Crunchyroll Switch client) JSON response builders (ported from bridge/wasabi.py).
#ifndef ONDEVICE_WASABI_H
#define ONDEVICE_WASABI_H

#include "util.h"
#include "provider.h"

void wasabi_append_images(StrBuf *sb, const MediaInfo *m);
// Same map with the extraLarge cover (series detail page).
void wasabi_append_images_hi(StrBuf *sb, const MediaInfo *m);
// 0 = AniList "large" covers on grid cards (default), 1 = "extraLarge".
void wasabi_set_card_cover_xl(int use_extra_large);
void wasabi_series_object(StrBuf *sb, const MediaInfo *m);
void wasabi_series_info_v2(StrBuf *sb, const MediaInfo *m);
void wasabi_season_object(StrBuf *sb, const MediaInfo *m);
void wasabi_append_episode_images(StrBuf *sb, const MediaInfo *m, const char *image_url);
void wasabi_episode_object(StrBuf *sb, const MediaInfo *m, const ProviderEpisode *ep,
                           const char *provider, const char *category, const char *ep_slug);
void wasabi_episode_item(StrBuf *sb, const MediaInfo *m, const ProviderEpisode *ep,
                         const char *provider, const char *category, const char *ep_slug);
void wasabi_episode_panel_metadata(StrBuf *sb, const MediaInfo *m, const ProviderEpisode *ep,
                                   const char *provider, const char *category, const char *ep_slug);
void wasabi_series_panel_episode_meta(StrBuf *sb, const MediaInfo *m);

void wasabi_list_response(StrBuf *sb, const char *items_json_array);
void wasabi_empty_list(StrBuf *sb);
void wasabi_search_response(StrBuf *sb, const char *group_type, const char *items_json_array, int total);
void wasabi_browse_object_series(StrBuf *sb, const MediaInfo *m);
void wasabi_browse_object_episode(StrBuf *sb, const MediaInfo *m, int number);

void wasabi_home_foxhound(StrBuf *sb, const MediaInfo *hero,
                          const char *const *section_titles,
                          const char *const *section_ids,
                          const char *const *section_analytics, int nsections);
void wasabi_fox_collection_content(StrBuf *sb, MediaInfo **medias, int count);

void wasabi_token_response(StrBuf *sb, int anonymous);
void wasabi_login_code(StrBuf *sb);
void wasabi_account_me(StrBuf *sb);
void wasabi_account_profile(StrBuf *sb);
void wasabi_benefits(StrBuf *sb);
void wasabi_subscription(StrBuf *sb);
void wasabi_subscription_products(StrBuf *sb);
void wasabi_base_plan_info(StrBuf *sb);
void wasabi_signing_policies(StrBuf *sb);
void wasabi_playback_session(StrBuf *sb);
void wasabi_streams_response(StrBuf *sb, const char *url, const char *audio_locale,
                             const char *token, const char *eid,
                             const char *sub_url);
void wasabi_playhead(StrBuf *sb, const char *content_id, int playhead, int fully_watched);
void wasabi_skippable_segments(StrBuf *sb);

#endif
