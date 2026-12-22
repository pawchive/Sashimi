#include "subs.h"
#include "util.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

int looks_like_ass(const char *data, size_t len) {
    if (!data || len < 8) return 0;
    size_t n = len < 4096 ? len : 4096;
    return find_bytes(data, n, "[Script Info]", 13) >= 0 ||
           find_bytes(data, n, "[Events]", 8) >= 0;
}

// Parse a VTT timestamp within [s, e). Accepts [HH:]MM:SS.mmm / ,mmm.
static int parse_vtt_ts(const char *s, const char *e, double *out) {
    // Find the first digit sequence / colon timestamp in the range.
    const char *p = s;
    while (p < e && !isdigit((unsigned char)*p)) p++;
    if (p >= e) return 0;
    long parts[4] = {0, 0, 0, 0};
    int np = 0;
    long frac = 0;
    int frac_digits = 0;
    while (p < e) {
        if (isdigit((unsigned char)*p)) {
            long v = 0;
            while (p < e && isdigit((unsigned char)*p)) { v = v * 10 + (*p - '0'); p++; }
            if (np < 4) parts[np++] = v;
        } else if (*p == ':') {
            p++;
        } else if (*p == '.' || *p == ',') {
            p++;
            // fractional part
            while (p < e && isdigit((unsigned char)*p) && frac_digits < 3) {
                frac = frac * 10 + (*p - '0');
                frac_digits++;
                p++;
            }
            while (p < e && isdigit((unsigned char)*p)) p++;
            break;
        } else break;
    }
    if (np == 0) return 0;
    while (frac_digits < 3) { frac *= 10; frac_digits++; }
    double sec = 0.0;
    if (np == 1) sec = (double)parts[0];
    else if (np == 2) sec = parts[0] * 60.0 + parts[1];
    else if (np == 3) sec = parts[0] * 3600.0 + parts[1] * 60.0 + parts[2];
    else sec = parts[0] * 3600.0 + parts[1] * 60.0 + parts[2];
    sec += (double)frac / 1000.0;
    *out = sec;
    return 1;
}

static void ass_ts(double sec, char *out, size_t cap) {
    if (sec < 0) sec = 0;
    long cs = (long)(sec * 100.0 + 0.5);
    long h = cs / 360000; cs %= 360000;
    long m = cs / 6000; cs %= 6000;
    long s = cs / 100; long c = cs % 100;
    snprintf(out, cap, "%ld:%02ld:%02ld.%02ld", h, m, s, c);
}

static int starts_with_ci(const char *s, const char *e, const char *lit) {
    size_t n = strlen(lit);
    if ((size_t)(e - s) < n) return 0;
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) return 0;
    }
    return 1;
}

// Clean one cue text line into ASS text, appending to out.
static void clean_cue_line(StrBuf *out, const char *line, size_t len) {
    // Trim
    while (len && (unsigned char)line[0] <= 0x20) { line++; len--; }
    while (len && (unsigned char)line[len - 1] <= 0x20) len--;
    if (!len) return;

    // Remove <ruby ...>...</ruby> spans in this line.
    StrBuf nr; sb_init(&nr);
    size_t i = 0;
    while (i < len) {
        if (line[i] == '<' && i + 6 <= len && starts_with_ci(line + i, line + len, "<ruby")) {
            const char *close = NULL;
            for (size_t j = i + 5; j + 7 <= len; j++) {
                if (line[j] == '<' && starts_with_ci(line + j, line + len, "</ruby>")) {
                    close = line + j + 7;
                    break;
                }
            }
            if (close) { i = (size_t)(close - line); continue; }
        }
        sb_putc(&nr, line[i++]);
    }
    const char *src = nr.buf ? nr.buf : "";
    size_t slen = nr.len;

    char *un = html_unescape_dup(src, slen);
    sb_free(&nr);
    if (!un) return;

    // Convert simple emphasis tags to placeholders and drop other tags.
    StrBuf mid; sb_init(&mid);
    size_t ulen = strlen(un);
    i = 0;
    while (i < ulen) {
        if (un[i] == '<') {
            size_t close = i + 1;
            while (close < ulen && un[close] != '>') close++;
            if (close < ulen) {
                const char *tag = un + i + 1;
                size_t tl = close - i - 1;
                while (tl && (unsigned char)*tag <= 0x20) { tag++; tl--; }
                while (tl && (unsigned char)tag[tl - 1] <= 0x20) tl--;
                int closing = 0;
                if (tl && tag[0] == '/') { closing = 1; tag++; tl--; }
                if (tl == 1 && (tag[0] == 'i' || tag[0] == 'I' || tag[0] == 'b' || tag[0] == 'B' ||
                                tag[0] == 'u' || tag[0] == 'U')) {
                    char code = (char)tolower((unsigned char)tag[0]);
                    char ph[5] = { 0x01, code, closing ? '0' : '1', 0x02, 0 };
                    sb_puts(&mid, ph);
                }
                i = close + 1;
                continue;
            }
        }
        char c = un[i++];
        if (c == '{') c = '(';
        else if (c == '}') c = ')';
        sb_putc(&mid, c);
    }
    free(un);

    // Replace placeholders with ASS override tags.
    size_t k = 0;
    while (k < mid.len) {
        if ((unsigned char)mid.buf[k] == 0x01 && k + 3 < mid.len &&
            (unsigned char)mid.buf[k + 3] == 0x02) {
            sb_puts(out, "{\\");
            sb_putc(out, mid.buf[k + 1]);
            sb_putc(out, mid.buf[k + 2]);
            sb_putc(out, '}');
            k += 4;
        } else {
            sb_putc(out, mid.buf[k++]);
        }
    }
    sb_free(&mid);
}

char *vtt_to_ass(const char *vtt, size_t len) {
    if (!vtt) return NULL;
    StrBuf out; sb_init(&out);
    sb_puts(&out,
        "[Script Info]\n"
        "Title: Crunchyroll\n"
        "ScriptType: v4.00+\n"
        "WrapStyle: 0\n"
        "PlayResX: 1920\n"
        "PlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
        "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
        "Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Arial,54,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
        "0,0,0,0,100,100,0,0,1,3,0,2,60,60,54,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");

    size_t pos = 0;
    while (pos < len) {
        // Find line end.
        size_t le = pos;
        while (le < len && vtt[le] != '\n' && vtt[le] != '\r') le++;
        const char *line = vtt + pos;
        size_t llen = le - pos;
        size_t next = le;
        if (next < len && vtt[next] == '\r') next++;
        if (next < len && vtt[next] == '\n') next++;

        // Is this a timing line?
        const char *arrow = NULL;
        for (size_t k = 0; k + 2 < llen; k++) {
            if (line[k] == '-' && line[k + 1] == '-' && line[k + 2] == '>') {
                arrow = line + k;
                break;
            }
        }
        if (!arrow) { pos = next; continue; }
        double start = 0, end = 0;
        if (!parse_vtt_ts(line, arrow, &start) ||
            !parse_vtt_ts(arrow + 3, line + llen, &end) || end <= start) {
            pos = next;
            continue;
        }
        pos = next;
        // Gather cue body lines until a blank line or EOF.
        StrBuf body; sb_init(&body);
        while (pos < len) {
            size_t e2 = pos;
            while (e2 < len && vtt[e2] != '\n' && vtt[e2] != '\r') e2++;
            const char *bl = vtt + pos;
            size_t blen = e2 - pos;
            // blank line ends the cue
            size_t k = 0;
            while (k < blen && (unsigned char)bl[k] <= 0x20) k++;
            if (k == blen) {
                pos = e2;
                if (pos < len && vtt[pos] == '\r') pos++;
                if (pos < len && vtt[pos] == '\n') pos++;
                break;
            }
            // Stop if the line itself looks like the next timing line (malformed cue without blank)
            int has_arrow = 0;
            for (size_t q = 0; q + 2 < blen; q++) {
                if (bl[q] == '-' && bl[q + 1] == '-' && bl[q + 2] == '>') { has_arrow = 1; break; }
            }
            if (has_arrow) break;
            StrBuf cl; sb_init(&cl);
            clean_cue_line(&cl, bl, blen);
            if (cl.len) {
                if (body.len) sb_puts(&body, "\\N");
                sb_append(&body, cl.buf, cl.len);
            }
            sb_free(&cl);
            pos = e2;
            if (pos < len && vtt[pos] == '\r') pos++;
            if (pos < len && vtt[pos] == '\n') pos++;
        }
        if (body.len) {
            char ts1[32], ts2[32];
            ass_ts(start, ts1, sizeof(ts1));
            ass_ts(end, ts2, sizeof(ts2));
            sb_printf(&out, "Dialogue: 0,%s,%s,Default,,0,0,0,,", ts1, ts2);
            sb_append(&out, body.buf, body.len);
            sb_putc(&out, '\n');
        }
        sb_free(&body);
    }
    if (!out.buf) return NULL;
    return out.buf;
}
