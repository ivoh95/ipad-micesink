/* User Input Back Channel (Wi-Fi Display 4.11): touch input to the source,
 * as Generic touch/mouse messages or as reports of a HID touchscreen (HIDC),
 * whichever the source selected. */
#include <stdlib.h>
#include <string.h>

#include "ms_internal.h"

#define RID_TOUCH 1
#define RID_MAX_CONTACTS 2

uint16_t ms_uibc_port(const char *capability)
{
    if (!strstr(capability, "GENERIC") && !strstr(capability, "HIDC"))
        return 0;
    const char *p = strstr(capability, "port=");
    if (!p)
        return 0;
    long port = strtol(p + 5, NULL, 10); /* "none" parses as 0 */
    return port > 0 && port < 65536 ? (uint16_t)port : 0;
}

static uint16_t scale(float v, uint32_t size)
{
    if (!(v > 0)) /* also NaN */
        v = 0;
    if (v > 1)
        v = 1;
    return (uint16_t)(v * (float)(size - 1) + 0.5f);
}

/* Common header (version 0, no timestamp, category 0 = generic) and one
 * generic input message: type, length, pointer count, then per pointer its
 * ID and X/Y in the negotiated resolution. All big endian, padded to an even
 * length. */
size_t ms_uibc_touch_packet(uint8_t *out, size_t cap, ms_touch_kind kind, const ms_touch *points, int count,
                            uint32_t w, uint32_t h)
{
    if (count < 1 || count > 255 || !w || !h)
        return 0;
    size_t describe = 1 + 5 * (size_t)count;
    size_t len = 4 + 3 + describe;
    len += len & 1;
    if (len > cap)
        return 0;
    memset(out, 0, len);
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    out[4] = (uint8_t)kind;
    out[5] = (uint8_t)(describe >> 8);
    out[6] = (uint8_t)describe;
    out[7] = (uint8_t)count;
    uint8_t *p = out + 8;
    for (int i = 0; i < count; i++) {
        uint16_t x = scale(points[i].x, w), y = scale(points[i].y, h);
        *p++ = points[i].id;
        *p++ = (uint8_t)(x >> 8);
        *p++ = (uint8_t)x;
        *p++ = (uint8_t)(y >> 8);
        *p++ = (uint8_t)y;
    }
    return len;
}

/* ---- HIDC: a multi-touch screen ---- */

/* HID report descriptor of a touchscreen reporting MS_UIBC_CONTACTS fingers
 * at once (HID Usage Tables: Digitizer page), positions 0..32767 over the
 * whole picture. Input report RID_TOUCH: per finger a byte with tip switch
 * and confidence, the contact ID and X/Y (16 bit), then a scan time in
 * 100 us and the contact count. Feature RID_MAX_CONTACTS: contact count
 * maximum, pushed after the descriptor since the source cannot ask. */
static const uint8_t touch_head[] = {
    0x05, 0x0d,              /* Usage Page (Digitizer) */
    0x09, 0x04,              /* Usage (Touch Screen) */
    0xa1, 0x01,              /* Collection (Application) */
    0x85, RID_TOUCH,         /*   Report ID */
};
static const uint8_t touch_finger[] = {
    0x05, 0x0d,              /*   Usage Page (Digitizer) */
    0x09, 0x22,              /*   Usage (Finger) */
    0xa1, 0x02,              /*   Collection (Logical) */
    0x15, 0x00,              /*     Logical Minimum (0) */
    0x25, 0x01,              /*     Logical Maximum (1) */
    0x75, 0x01,              /*     Report Size (1) */
    0x95, 0x01,              /*     Report Count (1) */
    0x09, 0x42,              /*     Usage (Tip Switch) */
    0x81, 0x02,              /*     Input (Data, Variable, Absolute) */
    0x09, 0x47,              /*     Usage (Confidence) */
    0x81, 0x02,              /*     Input */
    0x95, 0x06,              /*     Report Count (6) */
    0x81, 0x03,              /*     Input (Constant): padding */
    0x75, 0x08,              /*     Report Size (8) */
    0x95, 0x01,              /*     Report Count (1) */
    0x25, 0x7f,              /*     Logical Maximum (127) */
    0x09, 0x51,              /*     Usage (Contact Identifier) */
    0x81, 0x02,              /*     Input */
    0x05, 0x01,              /*     Usage Page (Generic Desktop) */
    0x75, 0x10,              /*     Report Size (16) */
    0x26, 0xff, 0x7f,        /*     Logical Maximum (32767) */
    0x55, 0x0e,              /*     Unit Exponent (-2) */
    0x65, 0x11,              /*     Unit (cm) */
    0x35, 0x00,              /*     Physical Minimum (0) */
    0x46, 0x40, 0x06,        /*     Physical Maximum (16.00 cm) */
    0x09, 0x30,              /*     Usage (X) */
    0x81, 0x02,              /*     Input */
    0x46, 0xb0, 0x04,        /*     Physical Maximum (12.00 cm) */
    0x09, 0x31,              /*     Usage (Y) */
    0x81, 0x02,              /*     Input */
    0x45, 0x00,              /*     Physical Maximum (0): reset */
    0x65, 0x00,              /*     Unit (none) */
    0x55, 0x00,              /*     Unit Exponent (0) */
    0xc0,                    /*   End Collection */
};
static const uint8_t touch_tail[] = {
    0x05, 0x0d,              /*   Usage Page (Digitizer) */
    0x27, 0xff, 0xff, 0x00, 0x00, /* Logical Maximum (65535) */
    0x75, 0x10,              /*   Report Size (16) */
    0x95, 0x01,              /*   Report Count (1) */
    0x55, 0x0c,              /*   Unit Exponent (-4) */
    0x66, 0x01, 0x10,        /*   Unit (seconds) */
    0x47, 0xff, 0xff, 0x00, 0x00, /* Physical Maximum (65535) */
    0x09, 0x56,              /*   Usage (Scan Time) */
    0x81, 0x02,              /*   Input */
    0x45, 0x00,              /*   Physical Maximum (0): reset */
    0x65, 0x00,              /*   Unit (none) */
    0x55, 0x00,              /*   Unit Exponent (0) */
    0x25, 0x7f,              /*   Logical Maximum (127) */
    0x75, 0x08,              /*   Report Size (8) */
    0x09, 0x54,              /*   Usage (Contact Count) */
    0x81, 0x02,              /*   Input */
    0x85, RID_MAX_CONTACTS,  /*   Report ID */
    0x09, 0x55,              /*   Usage (Contact Count Maximum) */
    0x25, MS_UIBC_CONTACTS,  /*   Logical Maximum */
    0xb1, 0x02,              /*   Feature (Data, Variable, Absolute) */
    0xc0,                    /* End Collection */
};

/* One HIDC message in a UIBC packet: input path USB, HID type multi-touch,
 * usage 0 = input report, 1 = report descriptor. */
static size_t hidc_packet(uint8_t *out, size_t cap, uint8_t usage, const uint8_t *value, size_t len)
{
    size_t total = 4 + 5 + len;
    total += total & 1;
    if (total > cap)
        return 0;
    memset(out, 0, total);
    out[1] = 1; /* input category HIDC */
    out[2] = (uint8_t)(total >> 8);
    out[3] = (uint8_t)total;
    out[4] = 1; /* USB */
    out[5] = 3; /* multi touch */
    out[6] = usage;
    out[7] = (uint8_t)(len >> 8);
    out[8] = (uint8_t)len;
    memcpy(out + 9, value, len);
    return total;
}

size_t ms_uibc_hid_setup_packets(uint8_t *out, size_t cap)
{
    uint8_t desc[sizeof(touch_head) + MS_UIBC_CONTACTS * sizeof(touch_finger) + sizeof(touch_tail)];
    size_t n = 0;
    memcpy(desc, touch_head, sizeof(touch_head));
    n += sizeof(touch_head);
    for (int i = 0; i < MS_UIBC_CONTACTS; i++) {
        memcpy(desc + n, touch_finger, sizeof(touch_finger));
        n += sizeof(touch_finger);
    }
    memcpy(desc + n, touch_tail, sizeof(touch_tail));
    n += sizeof(touch_tail);
    size_t a = hidc_packet(out, cap, 1, desc, n);
    const uint8_t max[2] = { RID_MAX_CONTACTS, MS_UIBC_CONTACTS };
    size_t b = a ? hidc_packet(out + a, cap - a, 0, max, sizeof(max)) : 0;
    return b ? a + b : 0;
}

size_t ms_uibc_hid_touch_packet(uint8_t *out, size_t cap, const ms_uibc_contact *contacts, uint16_t scan_time)
{
    uint8_t report[1 + MS_UIBC_CONTACTS * 6 + 3];
    memset(report, 0, sizeof(report));
    report[0] = RID_TOUCH;
    int count = 0;
    for (int i = 0; i < MS_UIBC_CONTACTS; i++) {
        const ms_uibc_contact *c = &contacts[i];
        if (!c->state)
            continue;
        uint8_t *f = report + 1 + 6 * count++;
        f[0] = (uint8_t)((c->state == 1 ? 1 : 0) | 2); /* tip switch (0 when lifting), confidence */
        f[1] = c->id;
        uint16_t x = scale(c->x, 32768), y = scale(c->y, 32768);
        f[2] = (uint8_t)x;
        f[3] = (uint8_t)(x >> 8);
        f[4] = (uint8_t)y;
        f[5] = (uint8_t)(y >> 8);
    }
    uint8_t *t = report + 1 + MS_UIBC_CONTACTS * 6;
    t[0] = (uint8_t)scan_time;
    t[1] = (uint8_t)(scan_time >> 8);
    t[2] = (uint8_t)count;
    return hidc_packet(out, cap, 0, report, sizeof(report));
}
