// Single-track MPEG-TS -> fragmented MP4 (init + moof/mdat) remuxer for Electra.
#ifndef ONDEVICE_TSREMUX_H
#define ONDEVICE_TSREMUX_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int kind;              // 0 = video (H.264), 1 = audio (AAC ADTS)
    int pid;
    int stream_type;
    uint32_t timescale;    // 90000 for video, sample rate for audio
    int width, height;
    int sample_rate, channels, aot;
    uint8_t sps[256]; int sps_len;
    uint8_t pps[64];  int pps_len;
    uint8_t asc[2];   int asc_len;
    int64_t origin_ticks;  // first PTS (90 kHz) of the first segment
    int origin_set;
    uint32_t seq;          // next moof sequence number
} TsTrack;

// Parse a TS segment and initialise track metadata + origin from it.
// want_kind: 0 = video, 1 = audio.
// Returns 0 on success.
int ts_track_init_from_segment(TsTrack *t, int want_kind,
                               const uint8_t *ts, size_t len);

// Build the shared init.mp4 (ftyp+moov). Returns malloc'd buffer or NULL.
uint8_t *ts_build_init(const TsTrack *t, size_t *out_len);

// Convert one TS segment into a single moof+mdat fragment. Returns malloc'd buffer or NULL.
// t->seq is incremented by one for each moof emitted.
uint8_t *ts_remux_segment(TsTrack *t, const uint8_t *ts, size_t len, size_t *out_len);
// Same as ts_remux_segment but takes ownership of `ts` (malloc'd) and frees it
// before allocating the output fragment, reducing peak heap usage on the console.
uint8_t *ts_remux_segment_owned(TsTrack *t, uint8_t *ts, size_t len, size_t *out_len);

// Extract avc1.PPCCLL / mp4a.40.X codec strings from a TS segment (for master CODECS if missing).
// Returns 0 on success; strings written to out (e.g. "avc1.640028" and/or "mp4a.40.2").
int ts_codec_strings(const uint8_t *ts, size_t len, char *vcodec, size_t vcap,
                     char *acodec, size_t acap);

#endif
