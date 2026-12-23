/* MS-MICE message parsing (TCP 7250).
 *
 * Message: size (u16 BE, whole message) | version (u8, 1) | command (u8) | TLVs
 * TLV:     type (u8) | length (u16 BE) | value
 */
#include <string.h>

#include "ms_internal.h"

enum {
    TLV_FRIENDLY_NAME = 0x00,
    TLV_RTSP_PORT = 0x02,
    TLV_SOURCE_ID = 0x03,
};

/* The friendly name is UTF-16. Little endian unless a big-endian BOM says
 * otherwise; some sources prefix a BOM, which is dropped. */
static void utf16_to_utf8(const uint8_t *in, size_t len, char *out, size_t outlen)
{
    int big_endian = 0;
    size_t o = 0;

    if (len >= 2 && in[0] == 0xFE && in[1] == 0xFF) {
        big_endian = 1;
        in += 2;
        len -= 2;
    }
    for (size_t i = 0; i + 1 < len; i += 2) {
        uint32_t c = big_endian ? (uint32_t)(in[i] << 8 | in[i + 1]) : (uint32_t)(in[i + 1] << 8 | in[i]);
        if (c == 0xFEFF || c == 0)
            continue;
        if (c >= 0xD800 && c <= 0xDBFF && i + 3 < len) {
            uint32_t lo = big_endian ? (uint32_t)(in[i + 2] << 8 | in[i + 3]) : (uint32_t)(in[i + 3] << 8 | in[i + 2]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        uint8_t enc[4];
        size_t n;
        if (c < 0x80) {
            enc[0] = (uint8_t)c;
            n = 1;
        } else if (c < 0x800) {
            enc[0] = (uint8_t)(0xC0 | c >> 6);
            enc[1] = (uint8_t)(0x80 | (c & 0x3F));
            n = 2;
        } else if (c < 0x10000) {
            enc[0] = (uint8_t)(0xE0 | c >> 12);
            enc[1] = (uint8_t)(0x80 | ((c >> 6) & 0x3F));
            enc[2] = (uint8_t)(0x80 | (c & 0x3F));
            n = 3;
        } else {
            enc[0] = (uint8_t)(0xF0 | c >> 18);
            enc[1] = (uint8_t)(0x80 | ((c >> 12) & 0x3F));
            enc[2] = (uint8_t)(0x80 | ((c >> 6) & 0x3F));
            enc[3] = (uint8_t)(0x80 | (c & 0x3F));
            n = 4;
        }
        if (o + n >= outlen)
            break;
        memcpy(out + o, enc, n);
        o += n;
    }
    out[o] = '\0';
}

int ms_mice_parse(const uint8_t *d, size_t len, ms_mice_msg *out)
{
    if (len < 4)
        return 0;
    size_t size = (size_t)(d[0] << 8 | d[1]);
    if (size < 4)
        return -1;
    if (len < size)
        return 0;

    memset(out, 0, sizeof(*out));
    out->command = d[3];

    size_t i = 4;
    while (i + 3 <= size) {
        uint8_t type = d[i];
        size_t tlen = (size_t)(d[i + 1] << 8 | d[i + 2]);
        const uint8_t *v = d + i + 3;
        if (i + 3 + tlen > size)
            return -1;
        switch (type) {
        case TLV_FRIENDLY_NAME:
            utf16_to_utf8(v, tlen, out->friendly_name, sizeof(out->friendly_name));
            break;
        case TLV_RTSP_PORT:
            if (tlen == 2) {
                out->rtsp_port = (uint16_t)(v[0] << 8 | v[1]);
                out->has_rtsp_port = 1;
            }
            break;
        default:
            break;
        }
        i += 3 + tlen;
    }
    return (int)size;
}
