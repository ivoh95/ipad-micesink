/*
 * p2ptool - drive the iPad's Broadcom Wi-Fi Direct (P2P) support from
 * userland, through IO80211's CARD_SPECIFIC passthrough to the firmware's
 * wl ioctls/iovars. Needs root and the com.apple.wlan.authentication
 * entitlement.
 *
 * The firmware answers Wi-Fi Direct searches (probe requests) itself, with
 * the IEs we give it: P2P and Wi-Fi Display (a Miracast sink) plus WSC with
 * the MS-MICE vendor extension, which tells sources that can do Miracast
 * over Infrastructure to connect over the network instead. Answers only go
 * out on the channel of the Wi-Fi network we are on: the firmware cannot
 * serve two channels at once.
 *
 *   p2ptool serve
 *       the app's helper (installed setuid root next to it): reads
 *       "start NAME" / "stop" lines on stdin and, while started, answers
 *       searches as a Miracast sink called NAME. Log lines on stdout, among
 *       them "status: TEXT" and "address: P2P-DEVICE-ADDRESS".
 *       Reverts and exits at end of input, i.e. when the app goes away.
 */
#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

struct apple80211req {
    char ifname[16];
    int type;
    int val;
    uint32_t len;
    void *data;
};
#define SIOCSA80211 0x802069C8
#define APPLE80211_IOC_CARD_SPECIFIC 0xFFFFFFFF

#define WLC_GET_MAGIC 0
#define WLC_GET_VERSION 1
#define WLC_GET_BSSID 23
#define WLC_GET_VAR 262
#define WLC_SET_VAR 263
#define WLC_MAGIC_VALUE 0x14e46c77

#define VNDR_IE_PRBRSP_FLAG 0x2
#define P2P_DISC_ST_SCAN 0
#define P2P_DISC_ST_LISTEN 1
#define LISTEN_DWELL_MS 400

static int sock = -1;

/* One line for the app's log, which adds the timestamps. */
static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static int wl(int cmd, void *buf, uint32_t len)
{
    struct apple80211req req;
    memset(&req, 0, sizeof(req));
    strncpy(req.ifname, "en0", sizeof(req.ifname));
    req.type = (int)APPLE80211_IOC_CARD_SPECIFIC;
    req.val = cmd;
    req.len = len;
    req.data = buf;
    return ioctl(sock, SIOCSA80211, &req);
}

static int firmware_ok(void)
{
    uint32_t magic = 0;
    return wl(WLC_GET_MAGIC, &magic, sizeof(magic)) == 0 && magic == WLC_MAGIC_VALUE;
}

/* iovar buffers: "name\0" + value, or "bsscfg:name\0" + u32 index + value */
static int iovar(int cmd, int bsscfg, const char *name, const void *val, size_t vlen, void *out, size_t outlen)
{
    uint8_t buf[1536];
    size_t n = 0;
    if (bsscfg >= 0)
        n += (size_t)snprintf((char *)buf, sizeof(buf), "bsscfg:%s", name) + 1;
    else
        n += (size_t)snprintf((char *)buf, sizeof(buf), "%s", name) + 1;
    if (bsscfg >= 0) {
        uint32_t idx = (uint32_t)bsscfg;
        memcpy(buf + n, &idx, 4);
        n += 4;
    }
    if (vlen + n > sizeof(buf))
        return -1;
    memcpy(buf + n, val, vlen);
    n += vlen;
    uint32_t len = cmd == WLC_GET_VAR ? (uint32_t)sizeof(buf) : (uint32_t)n;
    if (wl(cmd, buf, len) != 0)
        return -1;
    if (out)
        memcpy(out, buf, outlen);
    return 0;
}

static int get_int(const char *name, int bsscfg, uint32_t *v)
{
    return iovar(WLC_GET_VAR, bsscfg, name, NULL, 0, v, sizeof(*v));
}

static int set_int(const char *name, int bsscfg, uint32_t v)
{
    return iovar(WLC_SET_VAR, bsscfg, name, &v, sizeof(v), NULL, 0);
}

/* ---- chanspec ---- */

/* The firmware uses either the 802.11n or the 802.11ac chanspec layout;
 * WLC_GET_VERSION says which (1 = 11n, 2 = 11ac). */
static int chanspec_11ac(void)
{
    static int io_type = -1;
    uint32_t v = 0;
    if (io_type < 0 && wl(WLC_GET_VERSION, &v, sizeof(v)) == 0)
        io_type = (int)v;
    return io_type == 2;
}

/* Control (primary) channel of a chanspec; 40/80/160 MHz ones carry the
 * centre channel plus the control sideband. */
static int control_channel(uint16_t cs)
{
    int ch = cs & 0xff;
    if (!chanspec_11ac()) {
        if ((cs & 0x0C00) == 0x0C00) /* 40 MHz: lower or upper sideband */
            ch += (cs & 0x0300) == 0x0100 ? -2 : 2;
        return ch;
    }
    int bw = cs & 0x3800, sb = (cs >> 8) & 7;
    int half = bw == 0x1800 ? 2 : bw == 0x2000 ? 6 : bw == 0x2800 ? 14 : 0;
    return half ? ch - half + 4 * sb : ch;
}

/* 20 MHz chanspec for a 2.4 GHz (1-14) or 5 GHz channel. */
static uint16_t chanspec_20(int channel)
{
    int five = channel > 14;
    if (chanspec_11ac())
        return (uint16_t)((five ? 0xC000 : 0x0000) | 0x1000 | channel); /* BAND | BW_20 */
    return (uint16_t)((five ? 0x1000 : 0x2000) | 0x0800 | 0x0300 | channel); /* BAND | BW_20 | SB_NONE */
}

/* Control channel of the network we are associated with, or 0. */
static int home_channel(void)
{
    uint8_t bssid[6] = { 0 };
    uint32_t cs = 0;
    if (wl(WLC_GET_BSSID, bssid, sizeof(bssid)) != 0 || !(bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] | bssid[5]))
        return 0;
    if (get_int("chanspec", -1, &cs) != 0)
        return 0;
    return control_channel((uint16_t)cs);
}

/* ---- IEs ---- */

typedef struct {
    uint8_t b[255];
    size_t n;
} ie_t;

/* Who we say we are; strings are cut to what the IEs allow. */
typedef struct {
    uint8_t devaddr[6];       /* P2P device address */
    char name[64];            /* UTF-8 */
    char host[64];            /* unqualified host name */
    char ip[INET_ADDRSTRLEN]; /* Wi-Fi IPv4 address, "" if none */
} sink_info;

static void put(ie_t *ie, const void *d, size_t n)
{
    if (n > sizeof(ie->b) - ie->n) /* callers keep strings short enough */
        n = sizeof(ie->b) - ie->n;
    memcpy(ie->b + ie->n, d, n);
    ie->n += n;
}

static void put8(ie_t *ie, uint8_t v)
{
    put(ie, &v, 1);
}

static void put16be(ie_t *ie, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    put(ie, b, 2);
}

static void put16le(ie_t *ie, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    put(ie, b, 2);
}

/* WSC-style attribute: big endian type and length. */
static void put_tlv(ie_t *ie, uint16_t type, const void *v, size_t n)
{
    put16be(ie, type);
    put16be(ie, (uint16_t)n);
    put(ie, v, n);
}

/* strlen cut to max bytes without splitting a UTF-8 character. */
static size_t utf8_len(const char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max)
        return n;
    n = max;
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80)
        n--;
    return n;
}

static const uint8_t device_type[8] = { 0x00, 0x07, 0x00, 0x50, 0xf2, 0x04, 0x00, 0x04 }; /* Displays/Monitor */
static const uint8_t config_methods[2] = { 0x01, 0x88 }; /* display, push button, keypad */

/* P2P IE (Wi-Fi P2P spec 4.1): capability + device info. Attribute lengths
 * are little endian; fields borrowed from WSC are big endian. */
static void build_p2p_ie(ie_t *ie, const sink_info *s)
{
    static const uint8_t oui[4] = { 0x50, 0x6f, 0x9a, 0x09 };
    size_t namelen = utf8_len(s->name, 32);
    ie->n = 0;
    put(ie, oui, 4);

    put8(ie, 2); /* P2P Capability */
    put16le(ie, 2);
    put8(ie, 0x25); /* device: service discovery, concurrent operation, invitation */
    put8(ie, 0x00); /* group: not a group owner */

    put8(ie, 13); /* P2P Device Info */
    put16le(ie, (uint16_t)(6 + 2 + 8 + 1 + 4 + namelen));
    put(ie, s->devaddr, 6);
    put(ie, config_methods, 2);
    put(ie, device_type, 8);
    put8(ie, 0); /* no secondary device types */
    put_tlv(ie, 0x1011, s->name, namelen); /* WSC Device Name */
}

/* WFD IE (Wi-Fi Display spec 5.1): device information subelement. */
static void build_wfd_ie(ie_t *ie)
{
    static const uint8_t oui[4] = { 0x50, 0x6f, 0x9a, 0x0a };
    ie->n = 0;
    put(ie, oui, 4);
    put8(ie, 0); /* WFD Device Information */
    put16be(ie, 6);
    put16be(ie, 0x0011); /* primary sink, session available */
    put16be(ie, 7236);   /* RTSP port */
    put16be(ie, 300);    /* max throughput, Mbit/s */
}

/* Name-based UUID (RFC 4122 version 5 layout) from the device address, so it
 * stays the same across runs. */
static void make_uuid(uint8_t uuid[16], const uint8_t devaddr[6])
{
    uint8_t in[14] = "micesink";
    uint8_t md[CC_SHA1_DIGEST_LENGTH];
    memcpy(in + 8, devaddr, 6);
    CC_SHA1(in, sizeof(in), md);
    memcpy(uuid, md, 16);
    uuid[6] = (uint8_t)((uuid[6] & 0x0f) | 0x50);
    uuid[8] = (uint8_t)((uuid[8] & 0x3f) | 0x80);
}

/* WSC IE as a P2P device puts in probe responses (WSC 2.0 8.2.5), plus the
 * MS-MICE vendor extension (MS-MICE 2.2.8): capability "Miracast over
 * Infrastructure, version 1", our host name and address, and a connection
 * preference for the network only, since we cannot do the Wi-Fi Direct
 * connection itself. */
static void build_wsc_ie(ie_t *ie, const sink_info *s)
{
    static const uint8_t oui[4] = { 0x00, 0x50, 0xf2, 0x04 };
    static const uint8_t wfa_ext[6] = { 0x00, 0x37, 0x2a, 0x00, 0x01, 0x20 }; /* WFA: Version2 = 2.0 */
    static const uint8_t ms_oui[3] = { 0x00, 0x01, 0x37 };
    static const uint8_t mice_only[4] = { 0x10, 0, 0, 0 }; /* transport IDs, 4 bits each */
    uint8_t uuid[16], v;
    size_t hostlen = strlen(s->host), iplen = strlen(s->ip);
    ie->n = 0;
    put(ie, oui, 4);

    v = 0x10;
    put_tlv(ie, 0x104a, &v, 1); /* Version (1.0; 2.0 is in the WFA extension) */
    v = 0x01;
    put_tlv(ie, 0x1044, &v, 1); /* Wi-Fi Protected Setup State: not configured */
    v = 0x00;
    put_tlv(ie, 0x103b, &v, 1); /* Response Type: enrollee, info only */
    make_uuid(uuid, s->devaddr);
    put_tlv(ie, 0x1047, uuid, 16);                         /* UUID-E */
    put_tlv(ie, 0x1021, "", 0);                            /* Manufacturer */
    put_tlv(ie, 0x1023, "", 0);                            /* Model Name */
    put_tlv(ie, 0x1024, "", 0);                            /* Model Number */
    put_tlv(ie, 0x1042, "", 0);                            /* Serial Number */
    put_tlv(ie, 0x1054, device_type, 8);                   /* Primary Device Type */
    put_tlv(ie, 0x1011, s->name, utf8_len(s->name, 32));   /* Device Name */
    put_tlv(ie, 0x1008, config_methods, 2);                /* Config Methods */
    put_tlv(ie, 0x1049, wfa_ext, sizeof(wfa_ext));         /* Vendor Extension */

    put16be(ie, 0x1049); /* Vendor Extension: Microsoft, MS-MICE attributes */
    put16be(ie, (uint16_t)(3 + 5 + 4 + hostlen + (iplen ? 4 + iplen : 0) + 8));
    put(ie, ms_oui, 3);
    v = 0x05;
    put_tlv(ie, 0x2001, &v, 1);             /* Capability: supported, version 1 */
    put_tlv(ie, 0x2002, s->host, hostlen);  /* Host Name */
    if (iplen)
        put_tlv(ie, 0x2005, s->ip, iplen);  /* IP Address, as text */
    put_tlv(ie, 0x2004, mice_only, 4);      /* Connection Preference */
}

/* vndr_ie: "add"/"del" + u32 count + u32 pktflag + 0xdd len oui... */
static int vndr_ie(int bsscfg, const char *cmd, uint32_t pktflag, const ie_t *ie)
{
    uint8_t buf[300];
    size_t n = 0;
    memset(buf, 0, 4);
    memcpy(buf, cmd, strlen(cmd));
    n = 4;
    uint32_t count = 1;
    memcpy(buf + n, &count, 4);
    n += 4;
    memcpy(buf + n, &pktflag, 4);
    n += 4;
    buf[n++] = 0xdd;
    buf[n++] = (uint8_t)ie->n;
    memcpy(buf + n, ie->b, ie->n);
    n += ie->n;
    return iovar(WLC_SET_VAR, bsscfg, "vndr_ie", buf, n, NULL, 0);
}

/* struct wl_p2p_disc_st { u8 state; u16 chspec; u16 dwell; }, naturally
 * aligned: a padding byte follows the state. */
static int p2p_state(int bsscfg, uint8_t state, uint16_t chanspec, uint16_t dwell_ms)
{
    uint8_t st[6] = { state, 0, (uint8_t)chanspec, (uint8_t)(chanspec >> 8), (uint8_t)dwell_ms, (uint8_t)(dwell_ms >> 8) };
    return iovar(WLC_SET_VAR, bsscfg, "p2p_state", st, sizeof(st), NULL, 0);
}

/* What sources need to reach us over the network: the host name without
 * domain (MS-MICE forbids dots) and the Wi-Fi IPv4 address. */
static void network_identity(sink_info *s)
{
    if (gethostname(s->host, sizeof(s->host)) != 0)
        s->host[0] = 0;
    s->host[sizeof(s->host) - 1] = 0;
    char *dot = strchr(s->host, '.');
    if (dot)
        *dot = 0;
    s->ip[0] = 0;
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0)
        return;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && strcmp(i->ifa_name, "en0") == 0) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, s->ip, sizeof(s->ip));
            break;
        }
    }
    freeifaddrs(list);
}

static volatile sig_atomic_t stop;

/* Wait up to ms (forever if < 0); returns 1 as soon as fd is readable, 0 on
 * timeout, -1 on error or signal. */
static int wait_ms(int ms, int fd)
{
    while (!stop) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
        int r = select(fd + 1, &fds, NULL, NULL, ms < 0 ? NULL : &tv);
        if (r < 0 && errno == EINTR)
            continue;
        return r < 0 ? -1 : r > 0;
    }
    return -1;
}

/* ---- discovery ---- */

static int disc_bsscfg = -1;
static ie_t ies[3]; /* P2P, WFD, WSC, as added to probe responses */
static unsigned ies_added;

/* Turn on P2P discovery: the firmware creates a discovery bsscfg with its own
 * (locally administered) device address. */
static int disc_start(sink_info *s)
{
    uint8_t mac[6], da[6] = { 0 };
    uint32_t v;
    if (!firmware_ok()) {
        logf_("firmware passthrough unavailable: %s", strerror(errno));
        return -1;
    }
    if (iovar(WLC_GET_VAR, -1, "cur_etheraddr", NULL, 0, mac, 6) != 0) {
        logf_("cur_etheraddr: %s", strerror(errno));
        return -1;
    }
    memcpy(s->devaddr, mac, 6);
    s->devaddr[0] |= 0x02;
    if (iovar(WLC_SET_VAR, -1, "p2p_da_override", s->devaddr, 6, NULL, 0) != 0)
        logf_("p2p_da_override: %s (continuing)", strerror(errno));
    if (set_int("p2p_disc", -1, 1) != 0) {
        logf_("p2p_disc 1 failed: %s", strerror(errno));
        return -1;
    }
    if (get_int("p2p_dev", -1, &v) != 0) {
        logf_("p2p_dev: %s", strerror(errno));
        set_int("p2p_disc", -1, 0);
        return -1;
    }
    disc_bsscfg = (int)v;
    iovar(WLC_GET_VAR, disc_bsscfg, "cur_etheraddr", NULL, 0, da, 6);
    if (da[0] | da[1] | da[2] | da[3] | da[4] | da[5])
        memcpy(s->devaddr, da, 6); /* advertise the address the firmware really uses */
    logf_("discovery bsscfg %d, address %02x:%02x:%02x:%02x:%02x:%02x", disc_bsscfg, s->devaddr[0], s->devaddr[1],
          s->devaddr[2], s->devaddr[3], s->devaddr[4], s->devaddr[5]);
    return 0;
}

/* Put our IEs in the discovery probe responses, replacing those whose
 * content changed (e.g. a new IP address). */
static void set_ies(const sink_info *s)
{
    static const char *names[3] = { "P2P", "WFD", "WSC" };
    static unsigned failed; /* log a failing IE once, not every window */
    ie_t next[3];
    build_p2p_ie(&next[0], s);
    build_wfd_ie(&next[1]);
    build_wsc_ie(&next[2], s);
    for (int i = 0; i < 3; i++) {
        unsigned bit = 1u << i;
        if ((ies_added & bit) && ies[i].n == next[i].n && memcmp(ies[i].b, next[i].b, next[i].n) == 0)
            continue;
        if (ies_added & bit)
            vndr_ie(disc_bsscfg, "del", VNDR_IE_PRBRSP_FLAG, &ies[i]);
        ies_added &= ~bit;
        ies[i] = next[i];
        if (vndr_ie(disc_bsscfg, "add", VNDR_IE_PRBRSP_FLAG, &ies[i]) == 0) {
            ies_added |= bit;
            failed &= ~bit;
        } else if (!(failed & bit)) {
            logf_("vndr_ie add %s: %s", names[i], strerror(errno));
            failed |= bit;
        }
    }
}

static void revert(void)
{
    if (disc_bsscfg >= 0) {
        p2p_state(disc_bsscfg, P2P_DISC_ST_SCAN, 0, 0);
        for (int i = 0; i < 3; i++)
            if (ies_added & (1u << i))
                vndr_ie(disc_bsscfg, "del", VNDR_IE_PRBRSP_FLAG, &ies[i]);
    }
    ies_added = 0;
    disc_bsscfg = -1;
    if (set_int("p2p_disc", -1, 0) != 0)
        logf_("p2p_disc 0 failed: %s", strerror(errno));
    logf_("reverted: P2P discovery off");
}

/* One listen window on `channel`, or on the network's channel if 0. Short
 * windows, so the station keeps serving its network in between. Returns the
 * channel, 0 if not on a network, -1 on failure. */
static int listen_window(int channel)
{
    int ch = channel ? channel : home_channel();
    if (!ch)
        return 0;
    return p2p_state(disc_bsscfg, P2P_DISC_ST_LISTEN, chanspec_20(ch), LISTEN_DWELL_MS) == 0 ? ch : -1;
}

/* ---- commands ---- */

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static void catch_signals(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
}

/* Status for the app, only when it changes. */
static void status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void status(const char *fmt, ...)
{
    static char last[128];
    char now[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(now, sizeof(now), fmt, ap);
    va_end(ap);
    if (strcmp(now, last) != 0) {
        snprintf(last, sizeof(last), "%s", now);
        logf_("status: %s", now);
    }
}

/* Our P2P device address for the app, which publishes it in mDNS (p2pMAC)
 * so sources can tell that the Wi-Fi Direct and the network entry are one
 * device; only when it changes. */
static void report_address(const uint8_t a[6])
{
    static uint8_t last[6];
    if (memcmp(a, last, 6) != 0) {
        memcpy(last, a, 6);
        logf_("address: %02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    }
}

/* Apply one command line from the app; returns whether we should answer. */
static int serve_command(char *line, sink_info *s, int active)
{
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\r' || line[n - 1] == '\n'))
        line[--n] = 0;
    if (strncmp(line, "start ", 6) == 0 && line[6]) {
        snprintf(s->name, sizeof(s->name), "%s", line + 6);
        return 1;
    }
    if (strcmp(line, "stop") == 0) {
        if (disc_bsscfg >= 0)
            revert();
        status("Paused");
        return 0;
    }
    logf_("unknown command \"%s\"", line);
    return active;
}

static int cmd_serve(void)
{
    sink_info s;
    char buf[512];
    size_t used = 0;
    int active = 0, failures = 0;
    time_t retry_at = 0;
    memset(&s, 0, sizeof(s));
    catch_signals();

    while (!stop) {
        int ch = 0;
        if (active && time(NULL) >= retry_at) {
            ch = home_channel();
            if (!ch) {
                status("Waiting for a Wi-Fi network");
            } else if (disc_bsscfg < 0 && disc_start(&s) != 0) {
                status("Unavailable");
                retry_at = time(NULL) + 10;
            } else {
                report_address(s.devaddr);
                network_identity(&s);
                set_ies(&s);
                if (listen_window(ch) > 0) {
                    failures = 0;
                    status("Answering searches on channel %d (%s GHz)", ch, ch > 14 ? "5" : "2.4");
                } else if (++failures >= 3) {
                    /* e.g. Wi-Fi was turned off and on: set up again */
                    logf_("p2p_state listen: %s, setting up again", strerror(errno));
                    revert();
                    failures = 0;
                }
            }
        }
        int r = wait_ms(active ? LISTEN_DWELL_MS + 200 : -1, STDIN_FILENO);
        if (r < 0)
            break;
        if (r == 0)
            continue;
        ssize_t n = read(STDIN_FILENO, buf + used, sizeof(buf) - 1 - used);
        if (n <= 0)
            break; /* the app is gone */
        used += (size_t)n;
        buf[used] = 0;
        char *nl;
        while ((nl = strchr(buf, '\n'))) {
            *nl = 0;
            active = serve_command(buf, &s, active);
            used -= (size_t)(nl + 1 - buf);
            memmove(buf, nl + 1, used + 1);
        }
        if (used == sizeof(buf) - 1)
            used = 0; /* overlong line */
        retry_at = 0;
    }
    if (disc_bsscfg >= 0)
        revert();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "serve") != 0) {
        fprintf(stderr, "usage: %s serve\n", argv[0]);
        return 2;
    }
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    return cmd_serve();
}
