/* Event loop, MS-MICE listener and the Wi-Fi Display RTSP sink state machine.
 *
 * Flow (source = RTSP server, sink = us):
 *   source -> TCP 7250: SOURCE_READY (RTSP port)
 *   sink connects to source RTSP port
 *   M1 source OPTIONS        -> reply, then sink sends M2 OPTIONS
 *   M3 source GET_PARAMETER  -> reply with our capabilities
 *   M4 source SET_PARAMETER  -> selected formats + presentation URL
 *   M5 source SET_PARAMETER  wfd_trigger_method: SETUP
 *   M6 sink SETUP, M7 sink PLAY -> RTP/MPEG-TS on UDP rtp_port
 *   keep-alive: source GET_PARAMETER (empty) every ~25 s
 *   on loss: sink SET_PARAMETER wfd_idr_request
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ms_internal.h"

/* Native 1024x768p30 (VESA index 2): 30 fps halves the packet rate over
 * Wi-Fi. CEA 640x480p60, 720p30/60, 1080p30 and VESA 1024x768p30/60, for both
 * Constrained Baseline and Constrained High at level 4.1. The A5 decodes all
 * of these in hardware. */
static const char *default_video_formats =
    "11 00 01 08 000000E1 0000000C 00000000 00 0000 0000 00 none none, "
    "02 08 000000E1 0000000C 00000000 00 0000 0000 00 none none";
static const char *default_audio_codecs = "LPCM 00000002 00, AAC 00000001 00";

/* Windows enables no input for a Generic-touch-only offer; for this one it
 * selects HIDC Mouse/USB, MultiTouch/USB and takes our touchscreen. */
static const char *uibc_offer = "input_category_list=GENERIC, HIDC;generic_cap_list=Mouse, SingleTouch, MultiTouch;"
                                "hidc_cap_list=Mouse/USB, MultiTouch/USB;port=none";

/* A touchscreen reports fingers that are down at its scan rate, also when
 * they keep still: Windows' press-and-hold (right click) needs that. */
#define MS_UIBC_REPEAT_US 16000

#define MS_IDR_MIN_INTERVAL_US 300000
#define MS_IDR_RETRY_US 1000000
#define MS_CONNECT_TIMEOUT_US 5000000

void ms_log(ms_sink *s, const char *fmt, ...)
{
    if (!s->cb.log)
        return;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    s->cb.log(s->cb.ctx, line);
}

static void set_state(ms_sink *s, ms_state st)
{
    if (s->state == st)
        return;
    s->state = st;
    if (s->cb.state_changed)
        s->cb.state_changed(s->cb.ctx, st, s->source_name);
}

/* ---- RTSP output ---- */

static void end_session(ms_sink *s, const char *reason);
static void uibc_close(ms_sink *s, const char *why);
static void uibc_update(ms_sink *s);
static int uibc_touching(ms_sink *s);
static void uibc_repeat(ms_sink *s);
static int recv_failed(void);

static void log_rtsp(ms_sink *s, const char *dir, const char *raw, size_t len)
{
    char line[600];
    size_t o = 0;
    for (size_t i = 0; i < len && o + 4 < sizeof(line); i++) {
        if (raw[i] == '\r')
            continue;
        if (raw[i] == '\n') {
            if (i + 1 < len && o > 0) {
                line[o++] = ' ';
                line[o++] = '|';
                line[o++] = ' ';
            }
            continue;
        }
        line[o++] = raw[i];
    }
    line[o] = '\0';
    ms_log(s, "rtsp %s %s", dir, line);
}

static void send_raw(ms_sink *s, const char *msg, size_t len)
{
    if (s->rtsp_fd < 0)
        return;
    log_rtsp(s, "->", msg, len);
    if (ms_send_all(s->rtsp_fd, msg, len) != 0)
        end_session(s, "RTSP send failed");
}

typedef struct {
    char buf[4096];
    size_t len;
} ms_strbuf;

static void sb_printf(ms_strbuf *b, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

static void sb_printf(ms_strbuf *b, const char *fmt, ...)
{
    if (b->len >= sizeof(b->buf))
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->buf + b->len, sizeof(b->buf) - b->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        b->len += (size_t)n;
    if (b->len >= sizeof(b->buf))
        b->len = sizeof(b->buf) - 1;
}

static void finish_message(ms_strbuf *b, const char *body)
{
    if (body && *body)
        sb_printf(b, "Content-Type: text/parameters\r\nContent-Length: %zu\r\n\r\n%s", strlen(body), body);
    else
        sb_printf(b, "\r\n");
}

static void reply_ok(ms_sink *s, const char *cseq, const char *extra, const char *body)
{
    ms_strbuf b = { .len = 0 };
    sb_printf(&b, "RTSP/1.0 200 OK\r\nCSeq: %s\r\n", cseq);
    if (s->session_id[0])
        sb_printf(&b, "Session: %s\r\n", s->session_id);
    if (extra)
        sb_printf(&b, "%s", extra);
    finish_message(&b, body);
    send_raw(s, b.buf, b.len);
}

static void send_request(ms_sink *s, ms_req_kind kind, const char *method, const char *uri, const char *extra,
                         const char *body)
{
    if (s->rtsp_fd < 0)
        return;
    int cseq = ++s->cseq;
    int slot = cseq % MS_MAX_PENDING;
    s->pending[slot].cseq = cseq;
    s->pending[slot].kind = kind;

    ms_strbuf b = { .len = 0 };
    sb_printf(&b, "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: micesink/0.1\r\n", method, uri, cseq);
    if (s->session_id[0])
        sb_printf(&b, "Session: %s\r\n", s->session_id);
    if (extra)
        sb_printf(&b, "%s", extra);
    finish_message(&b, body);
    send_raw(s, b.buf, b.len);
}

static const char *control_uri(ms_sink *s)
{
    if (!s->presentation_url[0]) {
        char ip[64];
        ms_addr_str((const struct sockaddr *)&s->source_addr, ip, sizeof(ip));
        snprintf(s->presentation_url, sizeof(s->presentation_url), "rtsp://%s/wfd1.0/streamid=0", ip);
    }
    return s->presentation_url;
}

static void send_idr_request(ms_sink *s)
{
    s->last_idr_request_us = ms_now_us();
    MS_STATS_ADD(s, idr_requests, 1);
    send_request(s, REQ_SET_PARAMETER, "SET_PARAMETER", "rtsp://localhost/wfd1.0", NULL, "wfd_idr_request\r\n");
}

static void request_keyframe(ms_sink *s)
{
    if (s->state == MS_STATE_STREAMING && ms_now_us() - s->last_idr_request_us >= MS_IDR_MIN_INTERVAL_US)
        send_idr_request(s);
}

void ms_sink_video_broken(ms_sink *s)
{
    /* The damaged frame itself is always dropped. Without freezing, later
     * frames keep being decoded against stale references until the keyframe
     * repairs them, which keeps the picture moving on a lossy link. */
    if (s->cfg.freeze_on_loss)
        s->media.need_idr = 1;
    else
        s->media.refresh_pending = 1;
    request_keyframe(s);
}

/* ---- RTSP input ---- */

typedef struct {
    ms_sink *s;
    ms_strbuf out;
} get_ctx;

static void on_get_param(void *ctx, const char *key, const char *value)
{
    get_ctx *g = ctx;
    ms_sink *s = g->s;
    (void)value;

    if (strcmp(key, "wfd_video_formats") == 0)
        sb_printf(&g->out, "%s: %s\r\n", key, s->video_formats);
    /* Windows waits forever before M4 when both of these are "none", as if no
     * display were attached; HDMI is what other working sinks report. */
    else if (strcmp(key, "wfd_display_edid") == 0)
        sb_printf(&g->out, "%s: %s\r\n", key, s->edid);
    else if (strcmp(key, "wfd_connector_type") == 0)
        sb_printf(&g->out, "%s: 05\r\n", key);
    else if (strcmp(key, "wfd_audio_codecs") == 0)
        sb_printf(&g->out, "%s: %s\r\n", key, s->audio_codecs);
    else if (strcmp(key, "wfd_client_rtp_ports") == 0) /* second port: coupled secondary sink, none */
        sb_printf(&g->out, "%s: RTP/AVP/UDP;unicast %u 0 mode=play\r\n", key, (unsigned)s->cfg.rtp_port);
    else if (strcmp(key, "wfd_idr_request_capability") == 0)
        sb_printf(&g->out, "%s: 1\r\n", key);
    else if (strcmp(key, "wfd_uibc_capability") == 0) /* the source picks in M4 */
        sb_printf(&g->out, "%s: %s\r\n", key, uibc_offer);
    else if (strncmp(key, "wfd_", 4) == 0)
        sb_printf(&g->out, "%s: none\r\n", key); /* Wi-Fi Display defines "none" as unsupported */
    /* Unsupported R2 (wfd2_*) and vendor (intel_*, microsoft_*) parameters
     * are left out, as other working sinks do: answering "none" would claim
     * R2 support, and several MS-WFDPE parameters have no "none" value
     * (e.g. microsoft_max_bitrate is digits only). */
}

typedef struct {
    ms_sink *s;
    char trigger[32];
} set_ctx;

static void on_set_param(void *ctx, const char *key, const char *value)
{
    set_ctx *c = ctx;
    ms_sink *s = c->s;
    if (!value)
        return;

    if (strcmp(key, "wfd_trigger_method") == 0) {
        snprintf(c->trigger, sizeof(c->trigger), "%s", value);
    } else if (strcmp(key, "wfd_presentation_URL") == 0) {
        size_t n = strcspn(value, " ");
        if (n > 0 && n < sizeof(s->presentation_url) && strncmp(value, "none", 4) != 0) {
            memcpy(s->presentation_url, value, n);
            s->presentation_url[n] = '\0';
        }
    } else if (strcmp(key, "wfd_video_formats") == 0) {
        uint32_t w, h, fps;
        if (ms_wfd_parse_mode(value, &w, &h, &fps) == 0) {
            ms_log(s, "source selected %ux%u@%u", (unsigned)w, (unsigned)h, (unsigned)fps);
            pthread_mutex_lock(&s->stats_lock);
            s->stats.width = w;
            s->stats.height = h;
            s->stats.fps = fps;
            pthread_mutex_unlock(&s->stats_lock);
        }
    } else if (strcmp(key, "wfd_uibc_capability") == 0) {
        ms_log(s, "touch input: the source selected %s", value);
        uint16_t port = ms_uibc_port(value);
        if (port != s->uibc_port)
            uibc_close(s, NULL); /* reconnect to the new port */
        s->uibc_port = port;
        /* Its choice from our offer: "input_category_list=...;generic_cap_list=...;" */
        const char *generic = strstr(value, "generic_cap_list=");
        const char *generic_end = generic ? strchr(generic, ';') : NULL;
        const char *touch = strstr(value, "Touch");
        pthread_mutex_lock(&s->uibc_lock);
        s->uibc_hidc = strstr(value, "HIDC") != NULL && !strstr(value, "hidc_cap_list=none");
        s->uibc_generic_touch = generic && touch && (!generic_end || touch < generic_end);
        pthread_mutex_unlock(&s->uibc_lock);
    } else if (strcmp(key, "wfd_uibc_setting") == 0) {
        s->uibc_enabled = strncmp(value, "enable", 6) == 0;
    }
}

static void do_setup(ms_sink *s)
{
    char transport[128];
    snprintf(transport, sizeof(transport), "Transport: RTP/AVP/UDP;unicast;client_port=%u-%u\r\n",
             (unsigned)s->cfg.rtp_port, (unsigned)(s->cfg.rtp_port + 1));
    ms_media_reset(&s->media);
    send_request(s, REQ_SETUP, "SETUP", control_uri(s), transport, NULL);
}

static void handle_request(ms_sink *s, const ms_rtsp_msg *m)
{
    const char *cseq = ms_rtsp_get(m, "CSeq");
    if (!cseq)
        cseq = "0";

    if (strcmp(m->method, "OPTIONS") == 0) {
        reply_ok(s, cseq, "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n", NULL);
        send_request(s, REQ_OPTIONS, "OPTIONS", "*", "Require: org.wfa.wfd1.0\r\n", NULL);
    } else if (strcmp(m->method, "GET_PARAMETER") == 0) {
        get_ctx g = { .s = s };
        if (m->body_len)
            ms_params_foreach(m->body, on_get_param, &g);
        reply_ok(s, cseq, NULL, g.out.len ? g.out.buf : NULL);
    } else if (strcmp(m->method, "SET_PARAMETER") == 0) {
        set_ctx c = { .s = s };
        if (m->body_len)
            ms_params_foreach(m->body, on_set_param, &c);
        reply_ok(s, cseq, NULL, NULL);
        uibc_update(s);
        if (strcmp(c.trigger, "SETUP") == 0)
            do_setup(s);
        else if (strcmp(c.trigger, "PLAY") == 0)
            send_request(s, REQ_PLAY, "PLAY", control_uri(s), NULL, NULL);
        else if (strcmp(c.trigger, "PAUSE") == 0)
            send_request(s, REQ_PAUSE, "PAUSE", control_uri(s), NULL, NULL);
        else if (strcmp(c.trigger, "TEARDOWN") == 0)
            send_request(s, REQ_TEARDOWN, "TEARDOWN", control_uri(s), NULL, NULL);
    } else if (strcmp(m->method, "TEARDOWN") == 0) {
        reply_ok(s, cseq, NULL, NULL);
        end_session(s, "source sent TEARDOWN");
    } else {
        reply_ok(s, cseq, NULL, NULL);
    }
}

static void handle_response(ms_sink *s, const ms_rtsp_msg *m)
{
    const char *cseq_s = ms_rtsp_get(m, "CSeq");
    int cseq = cseq_s ? atoi(cseq_s) : -1;
    ms_req_kind kind = REQ_NONE;
    int slot = cseq >= 0 ? cseq % MS_MAX_PENDING : 0;
    if (cseq >= 0 && s->pending[slot].cseq == cseq) {
        kind = s->pending[slot].kind;
        s->pending[slot].kind = REQ_NONE;
    }

    switch (kind) {
    case REQ_SETUP: {
        if (m->status != 200) {
            end_session(s, "source rejected SETUP");
            return;
        }
        const char *sess = ms_rtsp_get(m, "Session");
        if (sess) {
            size_t n = strcspn(sess, "; ");
            if (n >= sizeof(s->session_id))
                n = sizeof(s->session_id) - 1;
            memcpy(s->session_id, sess, n);
            s->session_id[n] = '\0';
        }
        send_request(s, REQ_PLAY, "PLAY", control_uri(s), NULL, NULL);
        break;
    }
    case REQ_PLAY:
        if (m->status != 200) {
            end_session(s, "source rejected PLAY");
            return;
        }
        s->last_idr_request_us = ms_now_us();
        set_state(s, MS_STATE_STREAMING);
        break;
    case REQ_TEARDOWN:
        end_session(s, "teardown complete");
        break;
    default:
        if (m->status != 200)
            ms_log(s, "request cseq %d failed with status %d", cseq, m->status);
        break;
    }
}

static void read_rtsp(ms_sink *s)
{
    uint8_t buf[4096];
    ssize_t n = recv(s->rtsp_fd, buf, sizeof(buf), 0);
    if (n == 0) {
        end_session(s, "source closed the RTSP connection");
        return;
    }
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            end_session(s, strerror(errno));
        return;
    }
    ms_buf_append(&s->rtsp_in, buf, (size_t)n);

    int r = 0;
    while (s->rtsp_fd >= 0 && (r = ms_rtsp_parse(&s->rtsp_in, &s->msg)) > 0) {
        const ms_rtsp_msg *m = &s->msg;
        char head[700];
        if (m->is_response)
            snprintf(head, sizeof(head), "RTSP/1.0 %d (CSeq %s)\n%s", m->status,
                     ms_rtsp_get(m, "CSeq") ? ms_rtsp_get(m, "CSeq") : "?", m->body ? m->body : "");
        else
            snprintf(head, sizeof(head), "%s %s (CSeq %s)\n%s", m->method, m->uri,
                     ms_rtsp_get(m, "CSeq") ? ms_rtsp_get(m, "CSeq") : "?", m->body ? m->body : "");
        log_rtsp(s, "<-", head, strlen(head));

        if (m->is_response)
            handle_response(s, m);
        else
            handle_request(s, m);
    }
    if (r < 0)
        end_session(s, "malformed RTSP data");
}

static void finish_connect(ms_sink *s)
{
    int err = 0;
    socklen_t len = sizeof(err);
    getsockopt(s->rtsp_fd, SOL_SOCKET, SO_ERROR, &err, &len);
    if (err) {
        char msg[160];
        snprintf(msg, sizeof(msg), "RTSP connect failed: %s", strerror(err));
        end_session(s, msg);
        return;
    }
    s->rtsp_state = RTSP_OPEN;
    ms_log(s, "RTSP connected");
}

/* ---- UIBC ---- */

static void uibc_close(ms_sink *s, const char *why)
{
    pthread_mutex_lock(&s->uibc_lock);
    int fd = s->uibc_fd;
    s->uibc_fd = -1;
    s->uibc_connecting = 0;
    s->uibc_mouse_id = -1;
    memset(s->uibc_contacts, 0, sizeof(s->uibc_contacts));
    pthread_mutex_unlock(&s->uibc_lock);
    if (fd >= 0) {
        close(fd);
        if (why)
            ms_log(s, "touch input off: %s", why);
    }
}

/* With HIDC the source first needs the touchscreen's report descriptor. */
static void uibc_connected(ms_sink *s)
{
    uint8_t setup[1024];
    pthread_mutex_lock(&s->uibc_lock);
    s->uibc_connecting = 0;
    int hidc = s->uibc_hidc;
    size_t len = hidc ? ms_uibc_hid_setup_packets(setup, sizeof(setup)) : 0;
    int failed = len && ms_send_all(s->uibc_fd, setup, len) != 0;
    pthread_mutex_unlock(&s->uibc_lock);
    if (failed) {
        uibc_close(s, "could not send the touchscreen description");
        return;
    }
    ms_log(s, "touch input on: UIBC connected to port %u, sending %s", (unsigned)s->uibc_port,
           hidc ? "HID touchscreen reports" : s->uibc_generic_touch ? "generic touches" : "generic mouse events");
}

/* Connect to or leave the source's UIBC port, as M4/M14/M15 say. The source
 * listens before it sends the port. */
static void uibc_update(ms_sink *s)
{
    if (!s->uibc_enabled || !s->uibc_port || s->rtsp_fd < 0) {
        uibc_close(s, "the source disabled it");
        return;
    }
    if (s->uibc_fd >= 0)
        return;
    struct sockaddr_storage addr = s->source_addr;
    struct sockaddr *sa = (struct sockaddr *)&addr;
    if (sa->sa_family == AF_INET)
        ((struct sockaddr_in *)sa)->sin_port = htons(s->uibc_port);
    else
        ((struct sockaddr_in6 *)sa)->sin6_port = htons(s->uibc_port);
    int fd = socket(sa->sa_family, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ms_sock_nosigpipe(fd);
    ms_set_nonblock(fd);
    int r = connect(fd, sa, s->source_addr_len);
    if (r < 0 && errno != EINPROGRESS) {
        ms_log(s, "touch input: connect to port %u: %s", (unsigned)s->uibc_port, strerror(errno));
        close(fd);
        return;
    }
    pthread_mutex_lock(&s->uibc_lock);
    s->uibc_fd = fd;
    s->uibc_connecting = 1;
    pthread_mutex_unlock(&s->uibc_lock);
    if (r == 0)
        uibc_connected(s);
}

static void uibc_ready(ms_sink *s)
{
    if (s->uibc_connecting) {
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(s->uibc_fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err) {
            ms_log(s, "touch input: UIBC connect to port %u failed: %s", (unsigned)s->uibc_port, strerror(err));
            uibc_close(s, NULL);
            return;
        }
        uibc_connected(s);
        return;
    }
    /* Nothing is expected from the source; this notices it closing. */
    uint8_t buf[256];
    ssize_t n = recv(s->uibc_fd, buf, sizeof(buf), 0);
    if (n == 0 || (n < 0 && recv_failed()))
        uibc_close(s, "the source closed the UIBC connection");
}

/* ---- session ---- */

static void end_session(ms_sink *s, const char *reason)
{
    if (s->rtsp_fd >= 0)
        close(s->rtsp_fd);
    s->rtsp_fd = -1;
    s->rtsp_state = RTSP_CLOSED;
    s->rtsp_in.len = 0;
    memset(s->pending, 0, sizeof(s->pending));
    s->session_id[0] = '\0';
    s->presentation_url[0] = '\0';
    uibc_close(s, NULL);
    s->uibc_port = 0;
    s->uibc_enabled = 0;
    ms_media_reset(&s->media);
    if (s->state != MS_STATE_IDLE) {
        ms_log(s, "session ended: %s", reason);
        set_state(s, MS_STATE_IDLE);
    }
}

static void start_session(ms_sink *s, const ms_mice_conn *c, uint16_t port, const char *name)
{
    if (s->state != MS_STATE_IDLE)
        end_session(s, "replaced by a new source");

    memcpy(&s->source_addr, &c->peer, c->peer_len);
    s->source_addr_len = c->peer_len;
    struct sockaddr *sa = (struct sockaddr *)&s->source_addr;
    if (sa->sa_family == AF_INET)
        ((struct sockaddr_in *)sa)->sin_port = htons(port);
    else
        ((struct sockaddr_in6 *)sa)->sin6_port = htons(port);
    snprintf(s->source_name, sizeof(s->source_name), "%s", name);

    pthread_mutex_lock(&s->stats_lock);
    memset(&s->stats, 0, sizeof(s->stats));
    pthread_mutex_unlock(&s->stats_lock);
    ms_media_reset(&s->media);
    s->cseq = 0;

    int fd = socket(sa->sa_family, SOCK_STREAM, 0);
    if (fd < 0) {
        ms_log(s, "socket: %s", strerror(errno));
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ms_sock_nosigpipe(fd);
    ms_set_nonblock(fd);

    char ip[64];
    ms_log(s, "connecting to %s RTSP at %s:%u", s->source_name, ms_addr_str(sa, ip, sizeof(ip)), (unsigned)port);
    int r = connect(fd, sa, s->source_addr_len);
    if (r < 0 && errno != EINPROGRESS) {
        ms_log(s, "connect: %s", strerror(errno));
        close(fd);
        return;
    }
    s->rtsp_fd = fd;
    s->rtsp_state = r == 0 ? RTSP_OPEN : RTSP_CONNECTING;
    s->connect_deadline_us = ms_now_us() + MS_CONNECT_TIMEOUT_US;
    set_state(s, MS_STATE_CONNECTING);
}

/* ---- MS-MICE ---- */

static void close_mice(ms_mice_conn *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->in.len = 0;
}

static void reset_listeners(ms_sink *s, const char *why);

static void accept_mice(ms_sink *s)
{
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer);
    int fd = accept(s->mice_fd, (struct sockaddr *)&peer, &len);
    if (fd < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            reset_listeners(s, strerror(errno));
        return;
    }

    ms_mice_conn *c = NULL;
    for (int i = 0; i < MS_MAX_MICE_CONNS; i++) {
        if (s->mice[i].fd < 0) {
            c = &s->mice[i];
            break;
        }
    }
    if (!c) {
        /* Drop the oldest; a stale source may never have closed it. */
        c = &s->mice[0];
        close_mice(c);
    }
    ms_set_nonblock(fd);
    ms_sock_nosigpipe(fd);
    c->fd = fd;
    c->in.len = 0;
    memcpy(&c->peer, &peer, len);
    c->peer_len = len;

    char ip[64];
    ms_log(s, "MICE connection from %s", ms_addr_str((struct sockaddr *)&peer, ip, sizeof(ip)));
}

static void read_mice(ms_sink *s, ms_mice_conn *c)
{
    uint8_t buf[2048];
    ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        ms_log(s, "MICE connection closed");
        close_mice(c);
        return;
    }
    if (n < 0)
        return;
    ms_buf_append(&c->in, buf, (size_t)n);

    ms_mice_msg msg;
    int r;
    while ((r = ms_mice_parse(c->in.data, c->in.len, &msg)) > 0) {
        ms_buf_consume(&c->in, (size_t)r);
        if (msg.command == MS_MICE_SOURCE_READY) {
            char ip[64];
            const char *name = msg.friendly_name[0] ? msg.friendly_name
                                                    : ms_addr_str((struct sockaddr *)&c->peer, ip, sizeof(ip));
            uint16_t port = msg.has_rtsp_port ? msg.rtsp_port : MS_DEFAULT_RTSP_PORT;
            ms_log(s, "MICE SOURCE_READY from \"%s\", RTSP port %u", name, (unsigned)port);
            start_session(s, c, port, name);
        } else if (msg.command == MS_MICE_STOP_PROJECTION) {
            ms_log(s, "MICE STOP_PROJECTION");
            end_session(s, "source stopped projecting");
        } else {
            ms_log(s, "MICE command 0x%02x not supported (security/PIN handshakes are not implemented)",
                   msg.command);
        }
    }
    if (r < 0) {
        ms_log(s, "malformed MICE message");
        close_mice(c);
    }
}

/* ---- sockets ---- */

static int open_listener(int type, uint16_t port)
{
    int one = 1;
    int fd = socket(AF_INET6, type, 0);
    if (fd >= 0) {
        int off = 0;
        struct sockaddr_in6 a;
        memset(&a, 0, sizeof(a));
#ifdef __APPLE__
        a.sin6_len = sizeof(a);
#endif
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(port);
        a.sin6_addr = in6addr_any;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0)
            goto bound;
        close(fd);
    }
    fd = socket(AF_INET, type, 0);
    if (fd < 0)
        return -1;
    {
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
#ifdef __APPLE__
        a.sin_len = sizeof(a);
#endif
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
            close(fd);
            return -1;
        }
    }
bound:
    if (type == SOCK_STREAM && listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    ms_set_nonblock(fd);
    return fd;
}

static int recv_failed(void)
{
    return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
}

static void read_rtp(ms_sink *s, uint8_t *buf, size_t cap)
{
    for (int i = 0; i < 128; i++) {
        ssize_t n = recv(s->rtp_fd, buf, cap, 0);
        if (n < 0) {
            if (recv_failed())
                reset_listeners(s, strerror(errno));
            return;
        }
        if (n > 0 && s->state != MS_STATE_IDLE)
            ms_media_rtp(s, buf, (size_t)n);
    }
}

static void drain_rtcp(ms_sink *s)
{
    uint8_t buf[1500];
    for (int i = 0; i < 64; i++) {
        if (recv(s->rtcp_fd, buf, sizeof(buf), 0) < 0) {
            if (recv_failed())
                reset_listeners(s, strerror(errno));
            return;
        }
    }
}

static void close_listeners(ms_sink *s)
{
    if (s->mice_fd >= 0)
        close(s->mice_fd);
    if (s->rtp_fd >= 0)
        close(s->rtp_fd);
    if (s->rtcp_fd >= 0)
        close(s->rtcp_fd);
    s->mice_fd = s->rtp_fd = s->rtcp_fd = -1;
}

static int open_listeners(ms_sink *s)
{
    const char *failed = NULL;
    if ((s->mice_fd = open_listener(SOCK_STREAM, s->cfg.mice_port)) < 0)
        failed = "MICE tcp";
    else if ((s->rtp_fd = open_listener(SOCK_DGRAM, s->cfg.rtp_port)) < 0)
        failed = "RTP udp";
    else if ((s->rtcp_fd = open_listener(SOCK_DGRAM, (uint16_t)(s->cfg.rtp_port + 1))) < 0)
        failed = "RTCP udp";
    if (failed) {
        int err = errno;
        ms_log(s, "cannot open the %s port: %s", failed, strerror(err));
        close_listeners(s);
        errno = err;
        return -1;
    }
    /* The kernel rejects sizes above its limit, so step down until accepted. */
    for (int want = 4 * 1024 * 1024; want >= 256 * 1024; want /= 2) {
        if (setsockopt(s->rtp_fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) == 0)
            break;
    }
    int rcvbuf = 0;
    socklen_t rcvlen = sizeof(rcvbuf);
    getsockopt(s->rtp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &rcvlen);
    ms_log(s, "listening: MICE tcp/%u, RTP udp/%u (receive buffer %d KB)", (unsigned)s->cfg.mice_port,
           (unsigned)s->cfg.rtp_port, rcvbuf / 1024);
    return 0;
}

/* iOS reclaims the sockets of suspended apps. A reclaimed listener refuses
 * connections and polls as permanently ready, so close it at once (the loop
 * would spin otherwise) and reopen it, at most once a second. */
static void reset_listeners(ms_sink *s, const char *why)
{
    if (s->reopen_at_us)
        return;
    ms_log(s, "listening sockets unusable (%s), reopening", why);
    close_listeners(s);
    int64_t earliest = s->last_reopen_us + MS_REOPEN_INTERVAL_US;
    int64_t now = ms_now_us();
    s->reopen_at_us = earliest > now ? earliest : now;
}

static void handle_wake(ms_sink *s)
{
    char cmds[32];
    ssize_t n = read(s->wake_rd, cmds, sizeof(cmds));
    for (ssize_t i = 0; i < n; i++) {
        switch (cmds[i]) {
        case 'q':
            s->quit = 1;
            break;
        case 'd':
            if (s->state == MS_STATE_STREAMING)
                send_request(s, REQ_TEARDOWN, "TEARDOWN", control_uri(s), NULL, NULL);
            end_session(s, "disconnected locally");
            break;
        case 'i':
            /* The platform decoder failed: it cannot continue without one. */
            s->media.need_idr = 1;
            request_keyframe(s);
            break;
        case 'r':
            reset_listeners(s, "requested");
            break;
        }
    }
}

static void run_timers(ms_sink *s)
{
    int64_t now = ms_now_us();
    if (s->rtsp_state == RTSP_CONNECTING && now > s->connect_deadline_us)
        end_session(s, "RTSP connect timed out");
    if (s->state == MS_STATE_STREAMING && (s->media.need_idr || s->media.refresh_pending) &&
        now - s->last_idr_request_us >= MS_IDR_RETRY_US)
        send_idr_request(s);

    if (s->reopen_at_us && now >= s->reopen_at_us) {
        s->last_reopen_us = now;
        if (open_listeners(s) == 0) {
            s->reopen_at_us = 0;
        } else {
            ms_log(s, "reopening listening sockets failed: %s", strerror(errno));
            s->reopen_at_us = now + MS_REOPEN_INTERVAL_US;
        }
    }

    if (now - s->last_loss_log_us >= 1000000) {
        s->last_loss_log_us = now;
        /* A stream that stopped entirely counts as one long gap. */
        int64_t gap = s->media.window_max_gap_us;
        if (s->state == MS_STATE_STREAMING && s->media.last_arrival_us && now - s->media.last_arrival_us > gap)
            gap = now - s->media.last_arrival_us;
        s->media.window_max_gap_us = 0;
        ms_media *m = &s->media;
        uint32_t late_max = (uint32_t)(m->window_max_late_us / 1000);
        uint32_t late_avg = m->window_timed_frames ? (uint32_t)(m->window_late_sum_us / m->window_timed_frames / 1000) : 0;
        uint32_t interval_max = (uint32_t)(m->window_max_interval_us / 1000);
        uint32_t bunched = m->window_bunched;
        if (m->have_offset) {
            m->min_offsets_us[m->offset_slot] = m->second_min_offset_us;
            m->offset_slot = (m->offset_slot + 1) % MS_OFFSET_SECONDS;
            m->have_offset = 0;
        }
        m->window_max_late_us = m->window_late_sum_us = m->window_max_interval_us = 0;
        m->window_bunched = m->window_timed_frames = 0;
        pthread_mutex_lock(&s->stats_lock);
        s->stats.max_gap_ms = s->state == MS_STATE_STREAMING ? (uint32_t)(gap / 1000) : 0;
        s->stats.frame_late_max_ms = late_max;
        s->stats.frame_late_avg_ms = late_avg;
        s->stats.frame_interval_max_ms = interval_max;
        s->stats.frames_bunched = bunched;
        uint64_t lost = s->stats.rtp_lost, late = s->stats.rtp_late;
        pthread_mutex_unlock(&s->stats_lock);
        if (lost < s->lost_logged || late < s->late_logged)
            s->lost_logged = s->late_logged = 0;
        if (lost > s->lost_logged || late > s->late_logged)
            ms_log(s, "rtp: %llu lost, %llu late in the last second", (unsigned long long)(lost - s->lost_logged),
                   (unsigned long long)(late - s->late_logged));
        s->lost_logged = lost;
        s->late_logged = late;
    }
}

/* ---- public API ---- */

ms_sink *ms_sink_new(const ms_config *cfg, const ms_callbacks *cb)
{
    ms_sink *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    if (cfg)
        s->cfg = *cfg;
    if (cb)
        s->cb = *cb;
    if (!s->cfg.mice_port)
        s->cfg.mice_port = MS_DEFAULT_MICE_PORT;
    if (!s->cfg.rtp_port)
        s->cfg.rtp_port = MS_DEFAULT_RTP_PORT;
    snprintf(s->video_formats, sizeof(s->video_formats), "%s",
             s->cfg.video_formats ? s->cfg.video_formats : default_video_formats);
    snprintf(s->audio_codecs, sizeof(s->audio_codecs), "%s",
             s->cfg.audio_codecs ? s->cfg.audio_codecs : default_audio_codecs);
    s->cfg.video_formats = s->cfg.audio_codecs = NULL;
    ms_wfd_edid(s->edid, sizeof(s->edid));

    int p[2];
    if (pipe(p) != 0) {
        free(s);
        return NULL;
    }
    s->wake_rd = p[0];
    s->wake_wr = p[1];
    ms_set_nonblock(s->wake_rd);

    s->mice_fd = s->rtp_fd = s->rtcp_fd = s->rtsp_fd = s->uibc_fd = s->uibc_mouse_id = -1;
    for (int i = 0; i < MS_MAX_MICE_CONNS; i++)
        s->mice[i].fd = -1;
    pthread_mutex_init(&s->stats_lock, NULL);
    pthread_mutex_init(&s->uibc_lock, NULL);
    ms_media_init(&s->media);
    if (!s->media.slots) {
        ms_sink_free(s);
        return NULL;
    }
    return s;
}

int ms_sink_run(ms_sink *s)
{
    s->quit = 0;
    s->reopen_at_us = 0;
    if (open_listeners(s) != 0) {
        ms_log(s, "cannot open listening sockets (tcp/%u, udp/%u-%u): %s", (unsigned)s->cfg.mice_port,
               (unsigned)s->cfg.rtp_port, (unsigned)(s->cfg.rtp_port + 1), strerror(errno));
        return -1;
    }

    size_t pkt_cap = 65536;
    uint8_t *pkt = malloc(pkt_cap);

    while (!s->quit && pkt) {
        struct pollfd pfd[6 + MS_MAX_MICE_CONNS];
        int conn_idx[MS_MAX_MICE_CONNS];
        int n = 0;
        pfd[n++] = (struct pollfd){ s->wake_rd, POLLIN, 0 };
        pfd[n++] = (struct pollfd){ s->mice_fd, POLLIN, 0 };
        pfd[n++] = (struct pollfd){ s->rtp_fd, POLLIN, 0 };
        pfd[n++] = (struct pollfd){ s->rtcp_fd, POLLIN, 0 };
        int rtsp_idx = -1, uibc_idx = -1;
        if (s->rtsp_fd >= 0) {
            rtsp_idx = n;
            pfd[n++] = (struct pollfd){ s->rtsp_fd, (short)(s->rtsp_state == RTSP_CONNECTING ? POLLOUT : POLLIN), 0 };
        }
        if (s->uibc_fd >= 0) {
            uibc_idx = n;
            pfd[n++] = (struct pollfd){ s->uibc_fd, (short)(s->uibc_connecting ? POLLOUT : POLLIN), 0 };
        }
        for (int i = 0; i < MS_MAX_MICE_CONNS; i++) {
            conn_idx[i] = -1;
            if (s->mice[i].fd >= 0) {
                conn_idx[i] = n;
                pfd[n++] = (struct pollfd){ s->mice[i].fd, POLLIN, 0 };
            }
        }

        int touching = uibc_touching(s);
        int r = poll(pfd, (nfds_t)n, touching ? MS_UIBC_REPEAT_US / 1000 : 100);
        if (r < 0 && errno != EINTR) {
            ms_log(s, "poll: %s", strerror(errno));
            break;
        }
        if (r > 0) {
            if (pfd[0].revents)
                handle_wake(s);
            /* RTSP before MICE: a SOURCE_READY may replace the RTSP socket
             * and reuse its descriptor number. */
            if (rtsp_idx >= 0 && pfd[rtsp_idx].revents && s->rtsp_fd == pfd[rtsp_idx].fd) {
                if (s->rtsp_state == RTSP_CONNECTING)
                    finish_connect(s);
                else
                    read_rtsp(s);
            }
            if (uibc_idx >= 0 && pfd[uibc_idx].revents && s->uibc_fd == pfd[uibc_idx].fd)
                uibc_ready(s);
            /* Listeners closed by a reset earlier in this pass are skipped. */
            const short broken = POLLERR | POLLHUP | POLLNVAL;
            if ((pfd[1].revents | pfd[2].revents | pfd[3].revents) & broken && s->mice_fd == pfd[1].fd)
                reset_listeners(s, "socket error");
            if ((pfd[2].revents & POLLIN) && s->rtp_fd == pfd[2].fd)
                read_rtp(s, pkt, pkt_cap);
            if ((pfd[3].revents & POLLIN) && s->rtcp_fd == pfd[3].fd)
                drain_rtcp(s);
            if ((pfd[1].revents & POLLIN) && s->mice_fd == pfd[1].fd)
                accept_mice(s);
            for (int i = 0; i < MS_MAX_MICE_CONNS; i++) {
                if (conn_idx[i] >= 0 && pfd[conn_idx[i]].revents && s->mice[i].fd == pfd[conn_idx[i]].fd)
                    read_mice(s, &s->mice[i]);
            }
        }
        run_timers(s);
        if (touching)
            uibc_repeat(s);
    }

    free(pkt);
    end_session(s, "sink stopped");
    for (int i = 0; i < MS_MAX_MICE_CONNS; i++)
        close_mice(&s->mice[i]);
    close_listeners(s);
    return 0;
}

static void wake(ms_sink *s, char c)
{
    ssize_t r = write(s->wake_wr, &c, 1);
    (void)r;
}

void ms_sink_stop(ms_sink *s)
{
    wake(s, 'q');
}

void ms_sink_disconnect(ms_sink *s)
{
    wake(s, 'd');
}

void ms_sink_reopen(ms_sink *s)
{
    wake(s, 'r');
}

void ms_sink_request_idr(ms_sink *s)
{
    wake(s, 'i');
}

void ms_sink_get_stats(ms_sink *s, ms_stats *out)
{
    pthread_mutex_lock(&s->stats_lock);
    *out = s->stats;
    pthread_mutex_unlock(&s->stats_lock);
}

/* Sends one packet without blocking, under uibc_lock: a full buffer drops
 * it, and a partial write would break the framing, so that connection is
 * shut down and the sink thread closes it. */
static int uibc_send_locked(ms_sink *s, const uint8_t *pkt, size_t len)
{
    ssize_t n = send(s->uibc_fd, pkt, len, MSG_NOSIGNAL);
    if (n == (ssize_t)len)
        return 0;
    if (n > 0)
        shutdown(s->uibc_fd, SHUT_RDWR);
    return -1;
}

/* Whether the HID touchscreen has fingers down, so its report repeats. */
static int uibc_touching(ms_sink *s)
{
    int down = 0;
    pthread_mutex_lock(&s->uibc_lock);
    if (s->uibc_hidc && s->uibc_fd >= 0 && !s->uibc_connecting) {
        for (int i = 0; i < MS_UIBC_CONTACTS; i++)
            down |= s->uibc_contacts[i].state == 1;
    }
    pthread_mutex_unlock(&s->uibc_lock);
    return down;
}

static void uibc_repeat(ms_sink *s)
{
    uint8_t pkt[64];
    pthread_mutex_lock(&s->uibc_lock);
    int64_t now = ms_now_us();
    if (s->uibc_fd >= 0 && now - s->uibc_last_report_us >= MS_UIBC_REPEAT_US) {
        size_t len = ms_uibc_hid_touch_packet(pkt, sizeof(pkt), s->uibc_contacts, (uint16_t)(now / 100));
        if (len && uibc_send_locked(s, pkt, len) == 0)
            s->uibc_last_report_us = now;
    }
    pthread_mutex_unlock(&s->uibc_lock);
}

/* HIDC: update the touchscreen's contacts with this event and report all
 * of them; a lifted finger is reported once more without its tip switch. */
static size_t hid_touch(ms_sink *s, uint8_t *pkt, size_t cap, ms_touch_kind kind, const ms_touch *points, int count)
{
    ms_uibc_contact *c = s->uibc_contacts;
    for (int i = 0; i < count; i++) {
        int slot = -1, free_slot = -1;
        for (int j = 0; j < MS_UIBC_CONTACTS; j++) {
            if (c[j].state && c[j].id == points[i].id)
                slot = j;
            else if (!c[j].state && free_slot < 0)
                free_slot = j;
        }
        if (slot < 0 && kind != MS_TOUCH_UP)
            slot = free_slot;
        if (slot < 0)
            continue; /* more fingers than the touchscreen has */
        c[slot].id = points[i].id;
        c[slot].x = points[i].x;
        c[slot].y = points[i].y;
        c[slot].state = kind == MS_TOUCH_UP ? 2 : 1;
    }
    size_t len = ms_uibc_hid_touch_packet(pkt, cap, c, (uint16_t)(ms_now_us() / 100));
    for (int j = 0; j < MS_UIBC_CONTACTS; j++) {
        if (c[j].state == 2)
            c[j].state = 0;
    }
    return len;
}

/* Generic mouse: the first finger down is the left button, others are ignored. */
static size_t mouse_event(ms_sink *s, uint8_t *pkt, size_t cap, ms_touch_kind kind, const ms_touch *points,
                          int count, uint32_t w, uint32_t h)
{
    for (int i = 0; i < count; i++) {
        if (kind == MS_TOUCH_DOWN && s->uibc_mouse_id < 0)
            s->uibc_mouse_id = points[i].id;
        if (points[i].id == s->uibc_mouse_id) {
            if (kind == MS_TOUCH_UP)
                s->uibc_mouse_id = -1;
            return ms_uibc_touch_packet(pkt, cap, kind, &points[i], 1, w, h);
        }
    }
    return 0;
}

int ms_sink_touch(ms_sink *s, ms_touch_kind kind, const ms_touch *points, int count)
{
    uint8_t pkt[8 + 5 * 255 + 1];
    pthread_mutex_lock(&s->stats_lock);
    uint32_t w = s->stats.width, h = s->stats.height;
    pthread_mutex_unlock(&s->stats_lock);
    int rc = -1;
    pthread_mutex_lock(&s->uibc_lock);
    if (s->uibc_fd >= 0 && !s->uibc_connecting) {
        size_t len;
        if (s->uibc_hidc)
            len = hid_touch(s, pkt, sizeof(pkt), kind, points, count);
        else if (s->uibc_generic_touch)
            len = ms_uibc_touch_packet(pkt, sizeof(pkt), kind, points, count, w, h);
        else
            len = mouse_event(s, pkt, sizeof(pkt), kind, points, count, w, h);
        rc = len ? uibc_send_locked(s, pkt, len) : 0;
        if (len && !rc)
            s->uibc_last_report_us = ms_now_us();
    }
    pthread_mutex_unlock(&s->uibc_lock);
    return rc;
}

void ms_sink_free(ms_sink *s)
{
    if (!s)
        return;
    for (int i = 0; i < MS_MAX_MICE_CONNS; i++)
        ms_buf_free(&s->mice[i].in);
    ms_buf_free(&s->rtsp_in);
    ms_rtsp_msg_clear(&s->msg);
    ms_media_free(&s->media);
    close(s->wake_rd);
    close(s->wake_wr);
    pthread_mutex_destroy(&s->stats_lock);
    pthread_mutex_destroy(&s->uibc_lock);
    free(s);
}
