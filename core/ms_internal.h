/* Internal declarations shared by the micesink core modules. */
#ifndef MS_INTERNAL_H
#define MS_INTERNAL_H

#include <pthread.h>
#include <stdarg.h>
#include <sys/socket.h>

#include "micesink.h"

#ifndef MSG_NOSIGNAL /* Apple: sockets use SO_NOSIGPIPE instead */
#define MSG_NOSIGNAL 0
#endif

#define MS_DEFAULT_MICE_PORT 7250
#define MS_DEFAULT_RTP_PORT 15550
#define MS_DEFAULT_RTSP_PORT 7236

#define MS_REOPEN_INTERVAL_US 1000000

#define MS_MAX_MICE_CONNS 4
#define MS_MAX_PENDING 8
#define MS_MAX_NALS 64

/* RTP reorder window: a gap is declared lost once this many newer packets
 * have arrived. Only adds latency while a packet is actually missing. */
#define MS_REORDER_SLOTS 64
#define MS_REORDER_DEPTH 8
#define MS_RTP_MAX 2048

/* Seconds of history for the frame arrival delay base. */
#define MS_OFFSET_SECONDS 10

/* ---- util.c ---- */

typedef struct {
    uint8_t *data;
    size_t len, cap;
} ms_buf;

int ms_buf_append(ms_buf *b, const void *d, size_t n);
void ms_buf_consume(ms_buf *b, size_t n);
void ms_buf_free(ms_buf *b);

int64_t ms_now_us(void);
int ms_set_nonblock(int fd);
void ms_sock_nosigpipe(int fd);
int ms_send_all(int fd, const void *buf, size_t len);
const char *ms_addr_str(const struct sockaddr *sa, char *out, size_t outlen);

/* ---- mice.c ---- */

enum {
    MS_MICE_SOURCE_READY = 0x01,
    MS_MICE_STOP_PROJECTION = 0x02,
    MS_MICE_SECURITY_HANDSHAKE = 0x03,
    MS_MICE_SESSION_REQUEST = 0x04,
    MS_MICE_PIN_CHALLENGE = 0x05,
    MS_MICE_PIN_RESPONSE = 0x06,
};

typedef struct {
    int command;
    int has_rtsp_port;
    uint16_t rtsp_port;
    char friendly_name[128];  /* UTF-8 */
} ms_mice_msg;

/* Returns bytes consumed (> 0), 0 if more data is needed, -1 if malformed. */
int ms_mice_parse(const uint8_t *d, size_t len, ms_mice_msg *out);

/* ---- rtsp.c ---- */

#define MS_RTSP_MAX_HEADERS 24

typedef struct {
    int is_response;
    int status;
    char method[32];
    char uri[512];
    int nheaders;
    char name[MS_RTSP_MAX_HEADERS][48];
    char value[MS_RTSP_MAX_HEADERS][512];
    char *body;  /* NUL-terminated, owned */
    size_t body_len;
} ms_rtsp_msg;

/* Returns 1 and consumes one message, 0 if incomplete, -1 on garbage. */
int ms_rtsp_parse(ms_buf *in, ms_rtsp_msg *msg);
const char *ms_rtsp_get(const ms_rtsp_msg *m, const char *name);
void ms_rtsp_msg_clear(ms_rtsp_msg *m);

/* Splits "key: value" lines of a text/parameters body. Calls fn for every
 * non-empty line; value is NULL for bare parameter names (GET_PARAMETER). */
void ms_params_foreach(const char *body, void (*fn)(void *ctx, const char *key, const char *value), void *ctx);

/* Decodes the selected mode of an M4 wfd_video_formats value. */
int ms_wfd_parse_mode(const char *value, uint32_t *w, uint32_t *h, uint32_t *fps);

/* wfd_display_edid value ("0001 " + 256 hex digits) describing a 1024x768
 * 4:3 panel; out needs 262 bytes. */
void ms_wfd_edid(char *out, size_t outlen);

/* ---- uibc.c ---- */

/* The source's UIBC TCP port from a wfd_uibc_capability value ("...;port=N"),
 * 0 if none or if it does not use the generic input category. */
uint16_t ms_uibc_port(const char *capability);
/* One UIBC packet with a generic touch message, coordinates scaled to the
 * negotiated w x h. Returns its length, 0 if out is too small. */
size_t ms_uibc_touch_packet(uint8_t *out, size_t cap, ms_touch_kind kind, const ms_touch *points, int count,
                            uint32_t w, uint32_t h);

/* HIDC: a touchscreen with this many fingers at once. */
#define MS_UIBC_CONTACTS 5
typedef struct {
    uint8_t id;
    uint8_t state; /* 0 = free, 1 = down, 2 = lifted (reported once more, then free) */
    float x, y;    /* 0..1 in the picture */
} ms_uibc_contact;
/* The HID report descriptor and the contact count maximum, sent once the
 * UIBC connection is up; returns the length of both packets together. */
size_t ms_uibc_hid_setup_packets(uint8_t *out, size_t cap);
/* An input report with all contacts in use; scan_time in 100 us units. */
size_t ms_uibc_hid_touch_packet(uint8_t *out, size_t cap, const ms_uibc_contact *contacts, uint16_t scan_time);

/* ---- media.c ---- */

typedef struct {
    uint8_t *data;
    size_t len, cap;
    int active;       /* a PES is being assembled */
    int corrupt;      /* data was lost inside the current PES */
    int cc;           /* last continuity counter, -1 = unknown */
    size_t expected;  /* total PES size if PES_packet_length != 0 */
} ms_pes;

typedef struct {
    uint16_t seq;
    uint16_t len;
    uint8_t used;
    uint8_t data[MS_RTP_MAX];
} ms_reorder_slot;

typedef struct {
    /* RTP */
    int have_seq;
    uint16_t expected_seq;
    uint16_t highest_seq;
    int pending;
    ms_reorder_slot *slots;
    /* MPEG-TS */
    int pmt_pid, video_pid, audio_pid;
    uint8_t audio_type;
    ms_pes video, audio;
    /* H.264 */
    uint8_t sps[256], pps[256];
    size_t sps_len, pps_len;
    int have_format;
    int need_idr;        /* the decoder cannot continue without a keyframe */
    int refresh_pending; /* a keyframe is wanted to repair loss artifacts */
    ms_nal nals[MS_MAX_NALS];
    /* packet and frame pacing, reset every second by sink.c */
    int64_t last_arrival_us;
    int64_t window_max_gap_us;
    int64_t last_frame_us;
    int64_t window_max_interval_us;
    uint32_t window_bunched;
    int have_offset;
    int64_t second_min_offset_us;              /* earliest arrival vs PTS this second */
    int64_t min_offsets_us[MS_OFFSET_SECONDS]; /* ... in the previous seconds */
    int offset_slot;
    int64_t window_max_late_us, window_late_sum_us;
    uint32_t window_timed_frames;
} ms_media;

void ms_media_init(ms_media *m);
void ms_media_reset(ms_media *m);
void ms_media_free(ms_media *m);
void ms_media_rtp(ms_sink *s, const uint8_t *pkt, size_t len);

/* ---- sink.c ---- */

typedef enum { RTSP_CLOSED, RTSP_CONNECTING, RTSP_OPEN } ms_rtsp_conn;

typedef enum {
    REQ_NONE,
    REQ_OPTIONS,
    REQ_SETUP,
    REQ_PLAY,
    REQ_PAUSE,
    REQ_TEARDOWN,
    REQ_SET_PARAMETER,
} ms_req_kind;

typedef struct {
    int fd;
    ms_buf in;
    struct sockaddr_storage peer;
    socklen_t peer_len;
} ms_mice_conn;

struct ms_sink {
    ms_config cfg;
    ms_callbacks cb;
    char video_formats[256];
    char audio_codecs[128];
    char edid[262];

    int wake_rd, wake_wr;
    int quit;

    int mice_fd;
    ms_mice_conn mice[MS_MAX_MICE_CONNS];
    int rtp_fd, rtcp_fd;

    /* session */
    ms_state state;
    char source_name[128];
    struct sockaddr_storage source_addr;
    socklen_t source_addr_len;
    int rtsp_fd;
    ms_rtsp_conn rtsp_state;
    int64_t connect_deadline_us;
    ms_buf rtsp_in;
    ms_rtsp_msg msg;
    int cseq;
    struct {
        int cseq;
        ms_req_kind kind;
    } pending[MS_MAX_PENDING];
    char session_id[128];
    char presentation_url[512];
    int64_t last_idr_request_us;
    int64_t last_loss_log_us;
    uint64_t lost_logged, late_logged;
    int64_t reopen_at_us; /* listeners closed, reopen at this time (0 = open) */
    int64_t last_reopen_us;

    /* UIBC: touch input to the source, which listens on uibc_port */
    uint16_t uibc_port;   /* from M4/M14, 0 = none */
    int uibc_enabled;     /* wfd_uibc_setting */
    /* Under uibc_lock, as ms_sink_touch() uses them too: */
    int uibc_connecting;
    int uibc_fd;
    int uibc_hidc;          /* the source chose HIDC: HID touchscreen reports */
    int uibc_generic_touch; /* Generic with touch types; else mouse, one pointer */
    int uibc_mouse_id;      /* finger acting as the mouse, -1 = none */
    ms_uibc_contact uibc_contacts[MS_UIBC_CONTACTS];
    int64_t uibc_last_report_us; /* HIDC: repeated while fingers are down */
    pthread_mutex_t uibc_lock;

    ms_media media;

    pthread_mutex_t stats_lock;
    ms_stats stats;
};

void ms_log(ms_sink *s, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* Called by media.c when the video stream is broken until the next IDR. */
void ms_sink_video_broken(ms_sink *s);

#define MS_STATS_ADD(s, field, n)              \
    do {                                       \
        pthread_mutex_lock(&(s)->stats_lock);  \
        (s)->stats.field += (n);               \
        pthread_mutex_unlock(&(s)->stats_lock); \
    } while (0)

#endif
