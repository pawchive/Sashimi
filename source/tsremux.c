#include "tsremux.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TS_PKT 188

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// ---------------------------------------------------------------- box writer
static void put8(StrBuf *b, uint8_t v) { sb_putc(b, (char)v); }
static void put16(StrBuf *b, uint16_t v) { put8(b, (uint8_t)(v >> 8)); put8(b, (uint8_t)v); }
static void put24(StrBuf *b, uint32_t v) { put8(b, (uint8_t)(v >> 16)); put8(b, (uint8_t)(v >> 8)); put8(b, (uint8_t)v); }
static void put32(StrBuf *b, uint32_t v) { put16(b, (uint16_t)(v >> 16)); put16(b, (uint16_t)v); }
static void put64(StrBuf *b, uint64_t v) { put32(b, (uint32_t)(v >> 32)); put32(b, (uint32_t)v); }
static void put_zero(StrBuf *b, size_t n) { for (size_t i = 0; i < n; i++) put8(b, 0); }
static void put_bytes(StrBuf *b, const void *p, size_t n) { sb_append(b, (const char *)p, n); }

static size_t box_open(StrBuf *b, const char *type) {
    size_t start = b->len;
    put32(b, 0);
    put_bytes(b, type, 4);
    return start;
}
static void box_close(StrBuf *b, size_t start) {
    uint32_t sz = (uint32_t)(b->len - start);
    if (!b->buf || start + 4 > b->len) return;
    b->buf[start] = (char)(sz >> 24);
    b->buf[start + 1] = (char)(sz >> 16);
    b->buf[start + 2] = (char)(sz >> 8);
    b->buf[start + 3] = (char)sz;
}
static size_t fullbox_open(StrBuf *b, const char *type, uint8_t ver, uint32_t flags) {
    size_t s = box_open(b, type);
    put8(b, ver);
    put24(b, flags);
    return s;
}

// ---------------------------------------------------------------- TS parsing
typedef struct {
    int pmt_pid;
    int video_pid, video_type;
    int audio_pid, audio_type;
    int has_video, has_audio;
} TsPmt;

static void parse_pat_pmt(const uint8_t *d, size_t len, TsPmt *pmt, int *pmt_found) {
    memset(pmt, 0, sizeof(*pmt));
    pmt->pmt_pid = -1;
    *pmt_found = 0;
    size_t limit = len - (len % TS_PKT);
    for (size_t i = 0; i + TS_PKT <= limit; i += TS_PKT) {
        if (d[i] != 0x47) break;
        int pid = ((d[i + 1] & 0x1f) << 8) | d[i + 2];
        int pusi = (d[i + 1] >> 6) & 1;
        int afc = (d[i + 3] >> 4) & 3;
        size_t off = i + 4;
        if (afc & 2) {
            uint8_t alen = d[off];
            off += 1 + alen;
        }
        if (!(afc & 1) || !pusi || off + 1 >= i + TS_PKT) continue;
        size_t ptr = d[off];
        const uint8_t *sec = d + off + 1 + ptr;
        size_t slen = (size_t)(i + TS_PKT - (off + 1 + ptr));
        if (slen < 8) continue;
        if (pid == 0 && sec[0] == 0x00) {
            int sec_len = ((sec[1] & 0x0f) << 8) | sec[2];
            int end = sec_len - 4 + 3;
            if (end > (int)slen) end = (int)slen;
            for (int j = 8; j + 4 <= end; j += 4) {
                int prog = (sec[j] << 8) | sec[j + 1];
                int ppid = ((sec[j + 2] & 0x1f) << 8) | sec[j + 3];
                if (prog != 0) { pmt->pmt_pid = ppid; break; }
            }
        } else if (pmt->pmt_pid >= 0 && pid == pmt->pmt_pid && sec[0] == 0x02) {
            int sec_len = ((sec[1] & 0x0f) << 8) | sec[2];
            int pil = ((sec[10] & 0x0f) << 8) | sec[11];
            int j = 12 + pil;
            int end = sec_len - 4 + 3;
            if (end > (int)slen) end = (int)slen;
            while (j + 5 <= end) {
                int st = sec[j];
                int ep = ((sec[j + 1] & 0x1f) << 8) | sec[j + 2];
                int esl = ((sec[j + 3] & 0x0f) << 8) | sec[j + 4];
                if ((st == 0x01 || st == 0x02 || st == 0x1b || st == 0x24) && !pmt->has_video) {
                    pmt->video_pid = ep; pmt->video_type = st; pmt->has_video = 1;
                } else if ((st == 0x03 || st == 0x04 || st == 0x0f || st == 0x11 || st == 0x81) && !pmt->has_audio) {
                    pmt->audio_pid = ep; pmt->audio_type = st; pmt->has_audio = 1;
                }
                j += 5 + esl;
            }
            if (pmt->has_video || pmt->has_audio) { *pmt_found = 1; return; }
        }
    }
}

static int64_t ts33(const uint8_t *b) {
    int64_t hi = ((b[0] >> 1) & 7);
    return (hi << 30) | ((int64_t)b[1] << 22) |
           (((int64_t)(b[2] >> 1) & 0x7f) << 15) |
           ((int64_t)b[3] << 7) | (b[4] >> 1);
}

typedef struct {
    uint8_t *data;
    size_t len, cap;
    int64_t pts, dts;
    int has_pts;
} Pes;

static void pes_append(Pes *p, const uint8_t *d, size_t n) {
    if (!n) return;
    if (p->len + n > p->cap) {
        size_t cap = p->cap ? p->cap : 4096;
        while (cap < p->len + n) cap = cap * 2 + 1024;
        uint8_t *nd = (uint8_t *)realloc(p->data, cap);
        if (!nd) return;
        p->data = nd; p->cap = cap;
    }
    memcpy(p->data + p->len, d, n);
    p->len += n;
}

// Iterate TS packets for `pid`, extracting complete PES packets.
// Callback receives each complete PES (payload = ES bytes, pts/dts 90kHz).
typedef void (*PesFn)(void *ud, const uint8_t *es, size_t len, int64_t pts, int64_t dts, int has_pts);

static void ts_walk_pes(const uint8_t *d, size_t len, int pid, PesFn fn, void *ud) {
    Pes cur;
    memset(&cur, 0, sizeof(cur));
    size_t limit = len - (len % TS_PKT);
    for (size_t i = 0; i + TS_PKT <= limit; i += TS_PKT) {
        if (d[i] != 0x47) break;
        int p = ((d[i + 1] & 0x1f) << 8) | d[i + 2];
        if (p != pid) continue;
        int pusi = (d[i + 1] >> 6) & 1;
        int afc = (d[i + 3] >> 4) & 3;
        size_t off = i + 4;
        if (afc & 2) {
            uint8_t alen = d[off];
            off += 1 + alen;
        }
        if (!(afc & 1) || off >= i + TS_PKT) continue;
        const uint8_t *pay = d + off;
        size_t pay_len = (size_t)(i + TS_PKT - off);
        if (pusi) {
            if (cur.has_pts || cur.len) {
                if (cur.len) fn(ud, cur.data, cur.len, cur.pts, cur.dts, cur.has_pts);
            }
            cur.len = 0; cur.has_pts = 0; cur.pts = 0; cur.dts = 0;
            if (pay_len < 9 || pay[0] != 0x00 || pay[1] != 0x00 || pay[2] != 0x01) continue;
            int flags = (pay[7] >> 6) & 3;
            int hlen = pay[8];
            size_t es_off = 9 + (size_t)hlen;
            if (es_off > pay_len) es_off = pay_len;
            if (flags == 2 || flags == 3) {
                if (9 + 5 <= pay_len) {
                    cur.pts = ts33(pay + 9);
                    cur.has_pts = 1;
                }
                if (flags == 3 && 14 + 5 <= pay_len) cur.dts = ts33(pay + 14);
                else cur.dts = cur.pts;
            }
            pes_append(&cur, pay + es_off, pay_len - es_off);
        } else if (cur.len || cur.has_pts) {
            pes_append(&cur, pay, pay_len);
        }
    }
    if (cur.len) fn(ud, cur.data, cur.len, cur.pts, cur.dts, cur.has_pts);
    free(cur.data);
}

// ---------------------------------------------------------------- NAL / SPS helpers
static int find_start_code(const uint8_t *d, size_t len, size_t from, size_t *sc_pos, size_t *sc_len) {
    for (size_t i = from; i + 3 <= len; i++) {
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) { *sc_pos = i; *sc_len = 3; return 1; }
            if (i + 4 <= len && d[i + 2] == 0 && d[i + 3] == 1) { *sc_pos = i; *sc_len = 4; return 1; }
        }
    }
    return 0;
}

// Bit reader for SPS RBSP.
typedef struct { const uint8_t *d; size_t len; size_t bit; } BR;
static int br_u(BR *r, int n, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        if (r->bit >= r->len * 8) return 0;
        size_t byte = r->bit / 8;
        int sh = 7 - (int)(r->bit % 8);
        v = (v << 1) | ((r->d[byte] >> sh) & 1);
        r->bit++;
    }
    *out = v;
    return 1;
}
static int br_ue(BR *r, uint32_t *out) {
    int zeros = 0;
    uint32_t b = 0;
    while (1) {
        if (!br_u(r, 1, &b)) return 0;
        if (b) break;
        zeros++;
        if (zeros > 31) return 0;
    }
    uint32_t rest = 0;
    if (zeros && !br_u(r, zeros, &rest)) return 0;
    *out = ((1u << zeros) - 1u) + rest;
    return 1;
}

static void parse_sps_dims(const uint8_t *sps, size_t len, int *w, int *h) {
    // Remove emulation prevention bytes (first 3 bytes are profile/compat/level, the rest RBSP).
    uint8_t rbsp[512];
    size_t n = 0;
    for (size_t i = 0; i < len && n < sizeof(rbsp); i++) {
        if (i >= 2 && i + 2 < len && sps[i] == 3 && sps[i - 1] == 0 && sps[i - 2] == 0 && sps[i + 1] <= 3) {
            continue;
        }
        rbsp[n++] = sps[i];
    }
    if (n < 4) return;
    BR r = { rbsp + 1, n - 1, 0 }; // skip NAL header byte
    uint32_t profile = 0, compat = 0, level = 0, v = 0;
    if (!br_u(&r, 8, &profile) || !br_u(&r, 8, &compat) || !br_u(&r, 8, &level)) return;
    if (!br_ue(&r, &v)) return; // sps id
    uint32_t chroma_format = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        if (!br_ue(&r, &chroma_format)) return;
        if (chroma_format == 3) { if (!br_u(&r, 1, &v)) return; }
        if (!br_ue(&r, &v) || !br_ue(&r, &v) || !br_u(&r, 1, &v)) return;
        if (v) {
            // scaling lists
            int cnt = (chroma_format != 3) ? 8 : 12;
            for (int i = 0; i < cnt; i++) {
                if (!br_u(&r, 1, &v)) return;
                if (v) {
                    uint32_t size = (i < 6) ? 16 : 64;
                    uint32_t last = 8, next = 8;
                    for (uint32_t j = 0; j < size; j++) {
                        if (next != 0) { if (!br_ue(&r, &v)) return; next = (last + (int)v + 256) % 256; }
                        last = (next == 0) ? last : (uint32_t)(int)next;
                    }
                }
            }
        }
    }
    if (!br_ue(&r, &v)) return; // log2_max_frame_num_minus4
    uint32_t poc_type = 0;
    if (!br_ue(&r, &poc_type)) return;
    if (poc_type == 0) {
        if (!br_ue(&r, &v)) return;
    } else if (poc_type == 1) {
        if (!br_u(&r, 1, &v)) return;
        if (!br_ue(&r, &v) || !br_ue(&r, &v)) return;
        uint32_t n2 = 0;
        if (!br_ue(&r, &n2)) return;
        for (uint32_t i = 0; i < n2; i++) { if (!br_ue(&r, &v)) return; }
    }
    if (!br_ue(&r, &v)) return; // max_num_ref_frames
    if (!br_u(&r, 1, &v)) return; // gaps
    uint32_t wmbs = 0, hmbs = 0, frame_mbs_only = 0;
    if (!br_ue(&r, &wmbs) || !br_ue(&r, &hmbs)) return;
    if (!br_u(&r, 1, &frame_mbs_only)) return;
    if (!frame_mbs_only) { if (!br_u(&r, 1, &v)) return; }
    if (!br_u(&r, 1, &v)) return; // direct_8x8
    uint32_t crop_flag = 0, cl = 0, cr = 0, ct = 0, cb = 0;
    if (!br_u(&r, 1, &crop_flag)) return;
    if (crop_flag) {
        if (!br_ue(&r, &cl) || !br_ue(&r, &cr) || !br_ue(&r, &ct) || !br_ue(&r, &cb)) return;
    }
    int crop_x = 1, crop_y = 2 - (int)frame_mbs_only;
    if (chroma_format == 1) { crop_x = 2; crop_y = 2 * (2 - (int)frame_mbs_only); }
    else if (chroma_format == 2) { crop_x = 2; crop_y = 1 * (2 - (int)frame_mbs_only); }
    else if (chroma_format == 3) { crop_x = 1; crop_y = 1 * (2 - (int)frame_mbs_only); }
    int width = ((int)wmbs + 1) * 16 - ((int)cl + (int)cr) * crop_x;
    int height = (2 - (int)frame_mbs_only) * ((int)hmbs + 1) * 16 - ((int)ct + (int)cb) * crop_y;
    if (width > 0 && width <= 8192) *w = width;
    if (height > 0 && height <= 8192) *h = height;
}

// ---------------------------------------------------------------- init parsing
typedef struct {
    uint8_t *es; // only first ~256KB of elementary stream
    size_t len, cap;
    int64_t first_pts;
    int64_t first_dts;
    int has_pts;
    int pes_count;
} InitCollect;

static void init_collect_cb(void *ud, const uint8_t *es, size_t len, int64_t pts, int64_t dts, int has_pts) {
    InitCollect *c = (InitCollect *)ud;
    if (!c->has_pts && has_pts) { c->first_pts = pts; c->first_dts = dts; c->has_pts = 1; }
    c->pes_count++;
    if (c->len >= 512 * 1024) return;
    size_t add = len;
    if (c->len + add > 512 * 1024) add = 512 * 1024 - c->len;
    if (c->len + add > c->cap) {
        size_t cap = c->cap ? c->cap : 65536;
        while (cap < c->len + add) cap *= 2;
        uint8_t *nd = (uint8_t *)realloc(c->es, cap);
        if (!nd) return;
        c->es = nd; c->cap = cap;
    }
    memcpy(c->es + c->len, es, add);
    c->len += add;
}

static int find_nal(const uint8_t *es, size_t len, int want_type, uint8_t *out, int out_cap, int *out_len) {
    size_t sc_pos, sc_len, pos = 0;
    while (find_start_code(es, len, pos, &sc_pos, &sc_len)) {
        size_t nal_start = sc_pos + sc_len;
        size_t next_sc = len, next_scl = 0;
        if (!find_start_code(es, len, nal_start, &next_sc, &next_scl)) next_sc = len;
        size_t nal_len = next_sc - nal_start;
        while (nal_len > 0 && es[nal_start + nal_len - 1] == 0) nal_len--;
        if (nal_len > 0 && (es[nal_start] & 0x1f) == want_type) {
            if ((int)nal_len > out_cap) nal_len = (size_t)out_cap;
            memcpy(out, es + nal_start, nal_len);
            *out_len = (int)nal_len;
            return 1;
        }
        pos = next_sc;
        (void)next_scl;
    }
    return 0;
}

static int parse_adts_header(const uint8_t *p, size_t avail, int *frame_len, int *header_len,
                             int *sample_rate, int *channels, int *aot) {
    static const int sr_tbl[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                    16000, 12000, 11025, 8000, 7350, 0, 0, 0 };
    if (avail < 7 || p[0] != 0xff || (p[1] & 0xf6) != 0xf0) return 0;
    int prot = p[1] & 1;
    int prof = ((p[2] >> 6) & 3) + 1;
    int sfi = (p[2] >> 2) & 0x0f;
    if (sfi >= 13) return 0;
    int ch = ((p[2] & 1) << 2) | ((p[3] >> 6) & 3);
    int flen = ((p[3] & 3) << 11) | (p[4] << 3) | (p[5] >> 5);
    int hlen = prot ? 7 : 9;
    if (flen < hlen || (size_t)flen > avail) return 0;
    *frame_len = flen;
    *header_len = hlen;
    *sample_rate = sr_tbl[sfi];
    *channels = ch;
    *aot = prof;
    return 1;
}

int ts_track_init_from_segment(TsTrack *t, int want_kind, const uint8_t *ts, size_t len) {
    memset(t, 0, sizeof(*t));
    TsPmt pmt; int found = 0;
    parse_pat_pmt(ts, len, &pmt, &found);
    if (!found) return -1;
    if (want_kind == 0) {
        if (!pmt.has_video) return -1;
        t->kind = 0; t->pid = pmt.video_pid; t->stream_type = pmt.video_type;
        t->timescale = 90000;
    } else {
        if (!pmt.has_audio) return -1;
        t->kind = 1; t->pid = pmt.audio_pid; t->stream_type = pmt.audio_type;
    }
    InitCollect col; memset(&col, 0, sizeof(col));
    ts_walk_pes(ts, len, t->pid, init_collect_cb, &col);
    // Anchor the timeline on decode time (DTS). With B-frames the first PTS is
    // offset from DTS; using DTS keeps A/V aligned across separate audio/video
    // playlists because both tracks are anchored at the same muxer base time.
    if (col.has_pts) { t->origin_ticks = col.first_dts; t->origin_set = 1; }
    int ok = -1;
    if (t->kind == 0) {
        if (!col.es || !col.len) goto done;
        if (!find_nal(col.es, col.len, 7, t->sps, sizeof(t->sps), &t->sps_len)) goto done;
        if (!find_nal(col.es, col.len, 8, t->pps, sizeof(t->pps), &t->pps_len)) goto done;
        t->width = 1280; t->height = 720;
        parse_sps_dims(t->sps, (size_t)t->sps_len, &t->width, &t->height);
        ok = 0;
    } else {
        if (!col.es || !col.len) goto done;
        int flen, hlen, sr, ch, aot;
        size_t pos = 0;
        int found_adts = 0;
        for (; pos + 7 <= col.len && pos < 4096; pos++) {
            if (parse_adts_header(col.es + pos, col.len - pos, &flen, &hlen, &sr, &ch, &aot)) {
                found_adts = 1; break;
            }
        }
        if (!found_adts) goto done;
        int sfi = -1;
        static const int sr_tbl[13] = { 96000, 88200, 64000, 48000, 44100, 32000,
                                        24000, 22050, 16000, 12000, 11025, 8000, 7350 };
        for (int i = 0; i < 13; i++) if (sr_tbl[i] == sr) { sfi = i; break; }
        if (sfi < 0) sfi = 3;
        t->sample_rate = sr;
        t->channels = ch > 0 ? ch : 2;
        t->aot = aot > 0 ? aot : 2;
        t->timescale = (uint32_t)sr;
        t->asc[0] = (uint8_t)((t->aot << 3) | ((sfi >> 1) & 7));
        t->asc[1] = (uint8_t)(((sfi & 1) << 7) | ((t->channels & 0xf) << 3));
        t->asc_len = 2;
        ok = 0;
    }
done:
    free(col.es);
    t->seq = 1;
    return ok;
}

// ---------------------------------------------------------------- init.mp4
static void write_matrix_identity(StrBuf *b) {
    put32(b, 0x00010000); put32(b, 0); put32(b, 0);
    put32(b, 0); put32(b, 0x00010000); put32(b, 0);
    put32(b, 0); put32(b, 0); put32(b, 0x40000000);
}

uint8_t *ts_build_init(const TsTrack *t, size_t *out_len) {
    StrBuf b; sb_init(&b);
    // ftyp
    size_t ftyp = box_open(&b, "ftyp");
    put_bytes(&b, "isom", 4);
    put32(&b, 512);
    put_bytes(&b, "isom", 4);
    put_bytes(&b, "iso2", 4);
    put_bytes(&b, t->kind == 0 ? "avc1" : "mp41", 4);
    if (t->kind == 1) put_bytes(&b, "isom", 4);
    box_close(&b, ftyp);

    size_t moov = box_open(&b, "moov");
    // mvhd
    size_t mvhd = fullbox_open(&b, "mvhd", 0, 0);
    put32(&b, 0); put32(&b, 0);
    put32(&b, 1000); put32(&b, 0);
    put32(&b, 0x00010000); put16(&b, 0x0100); put16(&b, 0); put32(&b, 0); put32(&b, 0);
    write_matrix_identity(&b);
    put_zero(&b, 24);
    put32(&b, 2); // next_track_ID
    box_close(&b, mvhd);

    // trak
    size_t trak = box_open(&b, "trak");
    // tkhd
    size_t tkhd = fullbox_open(&b, "tkhd", 0, 3);
    put32(&b, 0); put32(&b, 0); put32(&b, 1); put32(&b, 0); put32(&b, 0);
    put32(&b, 0); put32(&b, 0);
    put16(&b, 0); put16(&b, 0); put16(&b, t->kind == 1 ? 0x0100 : 0); put16(&b, 0);
    write_matrix_identity(&b);
    if (t->kind == 0) { put32(&b, (uint32_t)t->width << 16); put32(&b, (uint32_t)t->height << 16); }
    else { put32(&b, 0); put32(&b, 0); }
    box_close(&b, tkhd);

    // edts/elst
    size_t edts = box_open(&b, "edts");
    size_t elst = fullbox_open(&b, "elst", 0, 0);
    put32(&b, 1); put32(&b, 0); put32(&b, 0); put16(&b, 1); put16(&b, 0);
    box_close(&b, elst);
    box_close(&b, edts);

    // mdia
    size_t mdia = box_open(&b, "mdia");
    size_t mdhd = fullbox_open(&b, "mdhd", 0, 0);
    put32(&b, 0); put32(&b, 0);
    put32(&b, t->timescale);
    put32(&b, 0);
    put16(&b, 0x55c4); put16(&b, 0);
    box_close(&b, mdhd);

    size_t hdlr = fullbox_open(&b, "hdlr", 0, 0);
    put32(&b, 0);
    put_bytes(&b, t->kind == 0 ? "vide" : "soun", 4);
    put32(&b, 0); put32(&b, 0); put32(&b, 0);
    const char *hname = t->kind == 0 ? "VideoHandler" : "SoundHandler";
    put_bytes(&b, hname, strlen(hname) + 1);
    box_close(&b, hdlr);

    // minf
    size_t minf = box_open(&b, "minf");
    if (t->kind == 0) {
        size_t vmhd = fullbox_open(&b, "vmhd", 0, 1);
        put16(&b, 0); put16(&b, 0); put16(&b, 0); put16(&b, 0);
        box_close(&b, vmhd);
    } else {
        size_t smhd = fullbox_open(&b, "smhd", 0, 0);
        put16(&b, 0); put16(&b, 0);
        box_close(&b, smhd);
    }
    // dinf
    size_t dinf = box_open(&b, "dinf");
    size_t dref = fullbox_open(&b, "dref", 0, 0);
    put32(&b, 1);
    size_t url = fullbox_open(&b, "url ", 0, 1);
    box_close(&b, url);
    box_close(&b, dref);
    box_close(&b, dinf);

    // stbl
    size_t stbl = box_open(&b, "stbl");
    size_t stsd = fullbox_open(&b, "stsd", 0, 0);
    put32(&b, 1);
    if (t->kind == 0) {
        size_t avc1 = box_open(&b, "avc1");
        put_zero(&b, 6);
        put16(&b, 1); // data_reference_index
        put16(&b, 0); put16(&b, 0);
        put32(&b, 0); put32(&b, 0); put32(&b, 0);
        put16(&b, (uint16_t)t->width);
        put16(&b, (uint16_t)t->height);
        put32(&b, 0x00480000); put32(&b, 0x00480000);
        put32(&b, 0);
        put16(&b, 1); // frame_count
        put_zero(&b, 32); // compressorname
        put16(&b, 0x0018);
        put16(&b, 0xffff);
        // avcC
        size_t avcc = box_open(&b, "avcC");
        put8(&b, 1);
        put8(&b, t->sps_len > 1 ? t->sps[1] : 0x64);
        put8(&b, t->sps_len > 2 ? t->sps[2] : 0);
        put8(&b, t->sps_len > 3 ? t->sps[3] : 0x28);
        put8(&b, 0xff);
        put8(&b, 0xe1);
        put16(&b, (uint16_t)t->sps_len);
        put_bytes(&b, t->sps, (size_t)t->sps_len);
        put8(&b, 1);
        put16(&b, (uint16_t)t->pps_len);
        put_bytes(&b, t->pps, (size_t)t->pps_len);
        box_close(&b, avcc);
        box_close(&b, avc1);
    } else {
        size_t mp4a = box_open(&b, "mp4a");
        put_zero(&b, 6);
        put16(&b, 1); // data_reference_index
        put32(&b, 0); put32(&b, 0);
        put16(&b, (uint16_t)(t->channels ? t->channels : 2));
        put16(&b, 16);
        put16(&b, 0); put16(&b, 0);
        put32(&b, ((uint32_t)(t->sample_rate ? t->sample_rate : 48000)) << 16);
        // esds
        size_t esds = fullbox_open(&b, "esds", 0, 0);
        uint8_t asc_len = (uint8_t)t->asc_len;
        uint8_t dsi_len = (uint8_t)(2 + asc_len);
        uint8_t dcd_len = (uint8_t)(13 + dsi_len);
        uint8_t sl_len = 3;
        uint8_t es_len = (uint8_t)(3 + dcd_len + sl_len);
        put8(&b, 0x03); put8(&b, es_len);
        put16(&b, 1); put8(&b, 0);
        put8(&b, 0x04); put8(&b, dcd_len);
        put8(&b, 0x40); put8(&b, 0x15);
        put24(&b, 0);
        put32(&b, 0); put32(&b, 0);
        put8(&b, 0x05); put8(&b, asc_len);
        put_bytes(&b, t->asc, (size_t)t->asc_len);
        put8(&b, 0x06); put8(&b, 1); put8(&b, 0x02);
        box_close(&b, esds);
        box_close(&b, mp4a);
    }
    box_close(&b, stsd);
    size_t stts = fullbox_open(&b, "stts", 0, 0); put32(&b, 0); box_close(&b, stts);
    size_t stsc = fullbox_open(&b, "stsc", 0, 0); put32(&b, 0); box_close(&b, stsc);
    size_t stsz = fullbox_open(&b, "stsz", 0, 0); put32(&b, 0); put32(&b, 0); box_close(&b, stsz);
    size_t stco = fullbox_open(&b, "stco", 0, 0); put32(&b, 0); box_close(&b, stco);
    box_close(&b, stbl);

    box_close(&b, minf);
    box_close(&b, mdia);
    box_close(&b, trak);

    // mvex/trex
    size_t mvex = box_open(&b, "mvex");
    size_t trex = fullbox_open(&b, "trex", 0, 0);
    put32(&b, 1); // track id
    put32(&b, 1); // default_sample_description_index
    put32(&b, 0); put32(&b, 0); put32(&b, 0);
    box_close(&b, trex);
    box_close(&b, mvex);

    box_close(&b, moov);

    *out_len = b.len;
    return (uint8_t *)b.buf;
}

// ---------------------------------------------------------------- segment remux
typedef struct {
    uint8_t *data;
    size_t len, cap;
    uint32_t dur;
    uint32_t flags;
    int64_t pts, dts;
} Sample;

typedef struct {
    int is_video;
    Sample *samples;
    int count, cap;
    uint8_t *scratch; // ES buffer for audio
    size_t scratch_len, scratch_cap;
    int64_t first_pts;
    int64_t first_dts;
    int has_pts;
} SegCollect;

static int sample_push(SegCollect *c, const uint8_t *d, size_t n, uint32_t dur, uint32_t flags) {
    if (c->count == c->cap) {
        int cap = c->cap ? c->cap * 2 : 64;
        if (cap > 8192) return 0;
        Sample *ns = (Sample *)realloc(c->samples, (size_t)cap * sizeof(Sample));
        if (!ns) return 0;
        c->samples = ns; c->cap = cap;
    }
    Sample *s = &c->samples[c->count];
    s->data = (uint8_t *)malloc(n ? n : 1);
    if (!s->data) return 0;
    if (n) memcpy(s->data, d, n);
    s->len = n;
    s->dur = dur;
    s->flags = flags;
    s->pts = 0;
    s->dts = 0;
    c->count++;
    return 1;
}

static void free_samples(SegCollect *c) {
    for (int i = 0; i < c->count; i++) free(c->samples[i].data);
    free(c->samples);
    c->samples = NULL; c->count = c->cap = 0;
}

// Convert an Annex-B access unit to length-prefixed AVCC sample bytes.
static int annexb_to_avcc(const uint8_t *es, size_t len, uint8_t **out, size_t *out_len, int *has_idr) {
    StrBuf b; sb_init(&b);
    size_t sc_pos, sc_len, pos = 0;
    size_t prev_start = 0; int have_prev = 0;
    // Iterate start codes, emitting previous NAL when the next start code is found.
    while (find_start_code(es, len, pos, &sc_pos, &sc_len)) {
        if (have_prev) {
            size_t nal_start = prev_start;
            size_t nal_end = sc_pos;
            while (nal_end > nal_start && es[nal_end - 1] == 0) nal_end--;
            size_t nal_len = nal_end - nal_start;
            if (nal_len > 0) {
                int type = es[nal_start] & 0x1f;
                if (type == 5) *has_idr = 1;
                put32(&b, (uint32_t)nal_len);
                put_bytes(&b, es + nal_start, nal_len);
            }
        }
        prev_start = sc_pos + sc_len;
        have_prev = 1;
        pos = prev_start;
    }
    if (have_prev) {
        size_t nal_start = prev_start;
        size_t nal_end = len;
        while (nal_end > nal_start && es[nal_end - 1] == 0) nal_end--;
        size_t nal_len = nal_end - nal_start;
        if (nal_len > 0) {
            int type = es[nal_start] & 0x1f;
            if (type == 5) *has_idr = 1;
            put32(&b, (uint32_t)nal_len);
            put_bytes(&b, es + nal_start, nal_len);
        }
    }
    *out_len = b.len;
    *out = (uint8_t *)b.buf;
    return 0;
}

typedef struct { SegCollect *c; const TsTrack *t; } VideoCtx;

static void video_pes_cb(void *ud, const uint8_t *es, size_t len, int64_t pts, int64_t dts, int has_pts) {
    VideoCtx *vc = (VideoCtx *)ud;
    SegCollect *c = vc->c;
    if (!has_pts) return;
    if (!c->has_pts) { c->first_pts = pts; c->first_dts = dts; c->has_pts = 1; }
    uint8_t *avcc = NULL; size_t alen = 0; int idr = 0;
    annexb_to_avcc(es, len, &avcc, &alen, &idr);
    if (!avcc) return;
    uint32_t flags = idr ? 0x02000000u : 0x01010000u;
    if (sample_push(c, avcc, alen, 0, flags)) {
        free(avcc);
    } else {
        free(avcc);
        return;
    }
    c->samples[c->count - 1].pts = pts;
    c->samples[c->count - 1].dts = dts;
}

typedef struct { SegCollect *c; const TsTrack *t; } AudioCtx;

static void audio_pes_cb(void *ud, const uint8_t *es, size_t len, int64_t pts, int64_t dts, int has_pts) {
    AudioCtx *ac = (AudioCtx *)ud;
    SegCollect *c = ac->c;
    if (!c->has_pts && has_pts) { c->first_pts = pts; c->first_dts = dts; c->has_pts = 1; }
    if (c->scratch_len + len > c->scratch_cap) {
        size_t cap = c->scratch_cap ? c->scratch_cap : 65536;
        while (cap < c->scratch_len + len) cap *= 2;
        uint8_t *nd = (uint8_t *)realloc(c->scratch, cap);
        if (!nd) return;
        c->scratch = nd; c->scratch_cap = cap;
    }
    memcpy(c->scratch + c->scratch_len, es, len);
    c->scratch_len += len;
}

static uint8_t *ts_remux_segment_impl(TsTrack *t, const uint8_t *ts, size_t len, size_t *out_len, int free_input) {
    if (!out_len) { if (free_input) free((void *)ts); return NULL; }
    *out_len = 0;
    if (!t || !ts || len < TS_PKT) { if (free_input) free((void *)ts); return NULL; }
    SegCollect c; memset(&c, 0, sizeof(c));
    if (t->kind == 0) {
        VideoCtx vc = { &c, t };
        ts_walk_pes(ts, len, t->pid, video_pes_cb, &vc);
        if (!c.count) { free_samples(&c); if (free_input) free((void *)ts); return NULL; }
        // Compute decode-order sample durations from DTS deltas. PTS is not
        // monotonic in decode order when B-frames are present; using PTS deltas
        // here inflated segment durations and broke playback/A-V sync. The
        // PTS-DTS difference is emitted as the trun composition time offset.
        int64_t last_dur = 0;
        for (int i = 0; i < c.count; i++) {
            int64_t d = 0;
            if (i + 1 < c.count) d = c.samples[i + 1].dts - c.samples[i].dts;
            else d = last_dur;
            if (d <= 0 || d > 90000 * 2) d = last_dur > 0 ? last_dur : 3754;
            c.samples[i].dur = (uint32_t)d;
            if (i + 1 < c.count) last_dur = d;
        }
        // Uncomment for debugging segment timing:
        // fprintf(stderr, "vid seg count=%d dur=%llu cts0=%lld\n", c.count, (unsigned long long)(c.samples[c.count-1].dts - c.first_dts + c.samples[c.count-1].dur), (long long)(c.samples[0].pts - c.samples[0].dts));
    } else {
        AudioCtx ac = { &c, t };
        ts_walk_pes(ts, len, t->pid, audio_pes_cb, &ac);
        int flen, hlen, sr, ch, aot;
        size_t pos = 0;
        while (pos + 7 <= c.scratch_len) {
            if (!parse_adts_header(c.scratch + pos, c.scratch_len - pos, &flen, &hlen, &sr, &ch, &aot)) {
                // resync one byte
                pos++;
                continue;
            }
            if (!sample_push(&c, c.scratch + pos + hlen, (size_t)flen - (size_t)hlen, 1024u, 0x02000000u)) break;
            pos += (size_t)flen;
        }
        free(c.scratch);
        c.scratch = NULL;
        if (!c.count) { free_samples(&c); if (free_input) free((void *)ts); return NULL; }
    }
    if (free_input) free((void *)ts);
    if (!c.has_pts) { c.first_pts = t->origin_ticks; c.first_dts = t->origin_ticks; }

    int has_cts = 0;
    int neg_cts = 0;
    if (t->kind == 0) {
        for (int i = 0; i < c.count; i++) {
            int64_t co = c.samples[i].pts - c.samples[i].dts;
            if (co != 0) has_cts = 1;
            if (co < 0) neg_cts = 1;
        }
    }

    uint64_t base = 0;
    if (t->kind == 0) {
        int64_t diff = c.first_dts - t->origin_ticks;
        if (diff < 0) diff = 0;
        base = (uint64_t)diff;
    } else {
        double diff = (double)(c.first_dts - t->origin_ticks) * (double)t->timescale / 90000.0;
        if (diff < 0) diff = 0;
        base = (uint64_t)(diff + 0.5);
    }

    // Build moof first with known sizes (trun size depends on count).
    StrBuf b; sb_init(&b);
    size_t moof = box_open(&b, "moof");
    size_t mfhd = fullbox_open(&b, "mfhd", 0, 0);
    put32(&b, t->seq++);
    box_close(&b, mfhd);

    size_t traf = box_open(&b, "traf");
    size_t tfhd = fullbox_open(&b, "tfhd", 0, 0x020000); // default-base-is-moof
    put32(&b, 1); // track id
    box_close(&b, tfhd);

    size_t tfdt = fullbox_open(&b, "tfdt", 1, 0); // 64-bit baseMediaDecodeTime
    put64(&b, base);
    box_close(&b, tfdt);

    uint32_t trun_flags = 0x000001 | 0x000100 | 0x000200 | 0x000400 |
                          (has_cts ? 0x000800 : 0);
    size_t trun = fullbox_open(&b, "trun", neg_cts ? 1 : 0, trun_flags);
    put32(&b, (uint32_t)c.count);
    size_t off_pos = b.len;
    put32(&b, 0); // data_offset placeholder
    for (int i = 0; i < c.count; i++) {
        put32(&b, c.samples[i].dur);
        put32(&b, (uint32_t)c.samples[i].len);
        put32(&b, c.samples[i].flags);
        if (has_cts) put32(&b, (uint32_t)(int32_t)(c.samples[i].pts - c.samples[i].dts));
    }
    box_close(&b, trun);
    box_close(&b, traf);
    box_close(&b, moof);
    uint32_t data_offset = (uint32_t)(b.len + 8);
    if (b.buf) {
        b.buf[off_pos] = (char)(data_offset >> 24);
        b.buf[off_pos + 1] = (char)(data_offset >> 16);
        b.buf[off_pos + 2] = (char)(data_offset >> 8);
        b.buf[off_pos + 3] = (char)data_offset;
    }
    size_t payload = 0;
    for (int i = 0; i < c.count; i++) payload += c.samples[i].len;
    // Reserve the exact mdat size up front and free each sample as it is copied so
    // the peak stays ~2x the segment size (important for large 1080p segments).
    if (sb_reserve_exact(&b, payload + 8) != 0) { free_samples(&c); return NULL; }
    put32(&b, (uint32_t)(payload + 8));
    put_bytes(&b, "mdat", 4);
    for (int i = 0; i < c.count; i++) {
        put_bytes(&b, c.samples[i].data, c.samples[i].len);
        free(c.samples[i].data);
        c.samples[i].data = NULL;
    }
    free_samples(&c);
    if (!b.buf) return NULL;
    *out_len = b.len;
    return (uint8_t *)b.buf;
}

uint8_t *ts_remux_segment(TsTrack *t, const uint8_t *ts, size_t len, size_t *out_len) {
    return ts_remux_segment_impl(t, ts, len, out_len, 0);
}

uint8_t *ts_remux_segment_owned(TsTrack *t, uint8_t *ts, size_t len, size_t *out_len) {
    return ts_remux_segment_impl(t, ts, len, out_len, 1);
}

int ts_codec_strings(const uint8_t *ts, size_t len, char *vcodec, size_t vcap,
                     char *acodec, size_t acap) {
    if (vcodec && vcap) vcodec[0] = 0;
    if (acodec && acap) acodec[0] = 0;
    TsPmt pmt; int found = 0;
    parse_pat_pmt(ts, len, &pmt, &found);
    if (!found) return -1;
    if (vcodec && vcap && pmt.has_video) {
        InitCollect col; memset(&col, 0, sizeof(col));
        ts_walk_pes(ts, len, pmt.video_pid, init_collect_cb, &col);
        uint8_t sps[128]; int slen = 0;
        if (col.es && find_nal(col.es, col.len, 7, sps, sizeof(sps), &slen) && slen >= 4) {
            snprintf(vcodec, vcap, "avc1.%02x%02x%02x", sps[1], sps[2], sps[3]);
        }
        free(col.es);
    }
    if (acodec && acap && pmt.has_audio) {
        InitCollect col; memset(&col, 0, sizeof(col));
        ts_walk_pes(ts, len, pmt.audio_pid, init_collect_cb, &col);
        int flen, hlen, sr, ch, aot;
        for (size_t pos = 0; pos + 7 <= col.len && pos < 4096; pos++) {
            if (parse_adts_header(col.es + pos, col.len - pos, &flen, &hlen, &sr, &ch, &aot)) {
                snprintf(acodec, acap, "mp4a.40.%d", aot);
                break;
            }
        }
        free(col.es);
    }
    return 0;
}
