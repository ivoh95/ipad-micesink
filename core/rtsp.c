/* RTSP message parsing and WFD parameter helpers. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ms_internal.h"

static const uint8_t *find_header_end(const uint8_t *d, size_t len)
{
    for (size_t i = 0; i + 3 < len; i++) {
        if (d[i] == '\r' && d[i + 1] == '\n' && d[i + 2] == '\r' && d[i + 3] == '\n')
            return d + i + 4;
    }
    return NULL;
}

static void copy_trimmed(char *dst, size_t dstlen, const char *src, size_t n)
{
    while (n > 0 && isspace((unsigned char)*src)) {
        src++;
        n--;
    }
    while (n > 0 && isspace((unsigned char)src[n - 1]))
        n--;
    if (n >= dstlen)
        n = dstlen - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void ms_rtsp_msg_clear(ms_rtsp_msg *m)
{
    free(m->body);
    memset(m, 0, sizeof(*m));
}

int ms_rtsp_parse(ms_buf *in, ms_rtsp_msg *m)
{
    ms_rtsp_msg_clear(m);

    /* Skip stray CRLFs between messages. */
    size_t skip = 0;
    while (skip < in->len && (in->data[skip] == '\r' || in->data[skip] == '\n'))
        skip++;
    ms_buf_consume(in, skip);

    const uint8_t *end = find_header_end(in->data, in->len);
    if (!end) {
        return in->len > 32768 ? -1 : 0;
    }
    size_t hdr_len = (size_t)(end - in->data);

    /* Work on a NUL-terminated copy of the header block. */
    char *hdr = malloc(hdr_len + 1);
    if (!hdr)
        return -1;
    memcpy(hdr, in->data, hdr_len);
    hdr[hdr_len] = '\0';

    char *line = hdr;
    char *eol = strstr(line, "\r\n");
    *eol = '\0';
    if (strncmp(line, "RTSP/", 5) == 0) {
        m->is_response = 1;
        const char *sp = strchr(line, ' ');
        m->status = sp ? atoi(sp + 1) : 0;
    } else {
        char *sp1 = strchr(line, ' ');
        char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
        if (!sp1 || !sp2 || strncmp(sp2 + 1, "RTSP/", 5) != 0) {
            free(hdr);
            return -1;
        }
        copy_trimmed(m->method, sizeof(m->method), line, (size_t)(sp1 - line));
        copy_trimmed(m->uri, sizeof(m->uri), sp1 + 1, (size_t)(sp2 - sp1 - 1));
    }

    size_t content_length = 0;
    line = eol + 2;
    while (*line) {
        eol = strstr(line, "\r\n");
        if (!eol)
            break;
        *eol = '\0';
        char *colon = strchr(line, ':');
        if (colon && m->nheaders < MS_RTSP_MAX_HEADERS) {
            int h = m->nheaders++;
            copy_trimmed(m->name[h], sizeof(m->name[h]), line, (size_t)(colon - line));
            copy_trimmed(m->value[h], sizeof(m->value[h]), colon + 1, strlen(colon + 1));
            if (strcasecmp(m->name[h], "Content-Length") == 0)
                content_length = (size_t)strtoul(m->value[h], NULL, 10);
        }
        line = eol + 2;
    }
    free(hdr);

    if (content_length > 65536)
        return -1;
    if (in->len < hdr_len + content_length) {
        ms_rtsp_msg_clear(m);
        return 0;
    }
    m->body = malloc(content_length + 1);
    if (!m->body)
        return -1;
    memcpy(m->body, in->data + hdr_len, content_length);
    m->body[content_length] = '\0';
    m->body_len = content_length;
    ms_buf_consume(in, hdr_len + content_length);
    return 1;
}

const char *ms_rtsp_get(const ms_rtsp_msg *m, const char *name)
{
    for (int i = 0; i < m->nheaders; i++) {
        if (strcasecmp(m->name[i], name) == 0)
            return m->value[i];
    }
    return NULL;
}

void ms_params_foreach(const char *body, void (*fn)(void *ctx, const char *key, const char *value), void *ctx)
{
    const char *p = body;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        char line[1024];
        copy_trimmed(line, sizeof(line), p, n);
        if (line[0]) {
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                char key[128], value[896];
                copy_trimmed(key, sizeof(key), line, strlen(line));
                copy_trimmed(value, sizeof(value), colon + 1, strlen(colon + 1));
                fn(ctx, key, value);
            } else {
                fn(ctx, line, NULL);
            }
        }
        p = nl ? nl + 1 : NULL;
    }
}

/* Wi-Fi Display resolution tables, indexed by bit position. */
typedef struct {
    uint16_t w, h;
    uint8_t fps;
} wfd_mode;

static const wfd_mode cea_modes[] = {
    { 640, 480, 60 },   { 720, 480, 60 },   { 720, 480, 60 },   { 720, 576, 50 },   { 720, 576, 50 },
    { 1280, 720, 30 },  { 1280, 720, 60 },  { 1920, 1080, 30 }, { 1920, 1080, 60 }, { 1920, 1080, 60 },
    { 1280, 720, 25 },  { 1280, 720, 50 },  { 1920, 1080, 25 }, { 1920, 1080, 50 }, { 1920, 1080, 50 },
    { 1280, 720, 24 },  { 1920, 1080, 24 },
};

static const wfd_mode vesa_modes[] = {
    { 800, 600, 30 },   { 800, 600, 60 },   { 1024, 768, 30 },  { 1024, 768, 60 },  { 1152, 864, 30 },
    { 1152, 864, 60 },  { 1280, 768, 30 },  { 1280, 768, 60 },  { 1280, 800, 30 },  { 1280, 800, 60 },
    { 1360, 768, 30 },  { 1360, 768, 60 },  { 1366, 768, 30 },  { 1366, 768, 60 },  { 1280, 1024, 30 },
    { 1280, 1024, 60 }, { 1400, 1050, 30 }, { 1400, 1050, 60 }, { 1440, 900, 30 },  { 1440, 900, 60 },
    { 1600, 900, 30 },  { 1600, 900, 60 },  { 1600, 1200, 30 }, { 1600, 1200, 60 }, { 1680, 1024, 30 },
    { 1680, 1024, 60 }, { 1680, 1050, 30 }, { 1680, 1050, 60 }, { 1920, 1200, 30 }, { 1920, 1200, 60 },
};

static const wfd_mode hh_modes[] = {
    { 800, 480, 30 }, { 800, 480, 60 }, { 854, 480, 30 }, { 854, 480, 60 }, { 864, 480, 30 }, { 864, 480, 60 },
    { 640, 360, 30 }, { 640, 360, 60 }, { 960, 540, 30 }, { 960, 540, 60 }, { 848, 480, 30 }, { 848, 480, 60 },
};

static const wfd_mode *lowest_bit(uint32_t bits, const wfd_mode *table, size_t n)
{
    for (size_t i = 0; i < n && i < 32; i++) {
        if (bits & (1u << i))
            return &table[i];
    }
    return NULL;
}

/* "<native> <pref> <profile> <level> <CEA> <VESA> <HH> ..." as sent in M4,
 * where exactly one resolution bit is set. */
int ms_wfd_parse_mode(const char *value, uint32_t *w, uint32_t *h, uint32_t *fps)
{
    unsigned native, pref, profile, level;
    unsigned long cea, vesa, hh;
    if (sscanf(value, "%x %x %x %x %lx %lx %lx", &native, &pref, &profile, &level, &cea, &vesa, &hh) != 7)
        return -1;
    const wfd_mode *mode = lowest_bit((uint32_t)cea, cea_modes, sizeof(cea_modes) / sizeof(cea_modes[0]));
    if (!mode)
        mode = lowest_bit((uint32_t)vesa, vesa_modes, sizeof(vesa_modes) / sizeof(vesa_modes[0]));
    if (!mode)
        mode = lowest_bit((uint32_t)hh, hh_modes, sizeof(hh_modes) / sizeof(hh_modes[0]));
    if (!mode)
        return -1;
    *w = mode->w;
    *h = mode->h;
    *fps = mode->fps;
    return 0;
}

/* EDID 1.3 for the iPad's 1024x768 panel. Windows builds the monitor for a
 * Miracast session from the sink's EDID. Preferred timing 1024x768@60 (VESA
 * DMT); the range limits also allow the 30 Hz the stream uses. */
void ms_wfd_edid(char *out, size_t outlen)
{
    static const uint8_t head[38] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, /* header */
        0x36, 0x6b, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, /* "MSK", product 1, serial 1 */
        0x01, 36, 0x01, 0x03,                           /* week 1 of 2026, EDID 1.3 */
        0x80, 16, 12, 0x78, 0x0a,                       /* digital, 16x12 cm, gamma 2.2, RGB, DTD 1 preferred */
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54, /* sRGB primaries */
        0x21, 0x08, 0x00,                               /* 640x480@60, 800x600@60, 1024x768@60 */
    };
    static const uint8_t dtd[4][18] = {
        /* 65 MHz, 1024+320 x 768+38, sync 24/136 and 3/6 (both negative), 160x120 mm */
        { 0x64, 0x19, 0x00, 0x40, 0x41, 0x00, 0x26, 0x30, 0x18, 0x88, 0x36, 0x00, 0xa0, 0x78, 0x00, 0x00, 0x00, 0x18 },
        /* range limits: 24-75 Hz, 30-70 kHz, 80 MHz */
        { 0x00, 0x00, 0x00, 0xfd, 0x00, 24, 75, 30, 70, 8, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20 },
        /* monitor name */
        { 0x00, 0x00, 0x00, 0xfc, 0x00, 'M', 'i', 'c', 'e', 'S', 'i', 'n', 'k', 0x0a, 0x20, 0x20, 0x20, 0x20 },
        { 0x00, 0x00, 0x00, 0x10, 0x00 }, /* unused */
    };
    uint8_t e[128] = { 0 };
    memcpy(e, head, sizeof(head));
    memset(e + 38, 0x01, 16); /* no standard timings */
    memcpy(e + 54, dtd, sizeof(dtd));
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++)
        sum = (uint8_t)(sum + e[i]);
    e[127] = (uint8_t)(0x100 - sum);
    size_t n = (size_t)snprintf(out, outlen, "0001 ");
    for (int i = 0; i < 128 && n + 2 < outlen; i++)
        n += (size_t)snprintf(out + n, outlen - n, "%02X", e[i]);
}
