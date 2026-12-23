/*
 * micesink - portable Miracast over Infrastructure (MS-MICE) sink core.
 *
 * Listens for MS-MICE SOURCE_READY on TCP 7250, runs the Wi-Fi Display RTSP
 * negotiation as the sink, receives RTP/MPEG-TS over UDP and hands complete
 * H.264 access units and audio frames to the platform layer. Touches go back
 * to the source over the User Input Back Channel (UIBC) when it allows input.
 *
 * Plain C99 + POSIX sockets/pthreads; builds for Linux and iOS 9 (armv7).
 */
#ifndef MICESINK_H
#define MICESINK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ms_sink ms_sink;

typedef enum {
    MS_STATE_IDLE = 0,    /* listening, no source */
    MS_STATE_CONNECTING,  /* source sent SOURCE_READY, RTSP negotiation running */
    MS_STATE_STREAMING,   /* PLAY acknowledged, media flowing */
} ms_state;

typedef enum {
    MS_AUDIO_NONE = 0,
    MS_AUDIO_AAC_ADTS,    /* one complete ADTS frame, header included */
    MS_AUDIO_LPCM,        /* big-endian signed 16-bit interleaved, 48 kHz stereo */
} ms_audio_codec;

typedef struct {
    const uint8_t *data;  /* NAL unit, no start code */
    size_t len;
} ms_nal;

/* Touch input for the source (UIBC generic input type IDs). */
typedef enum {
    MS_TOUCH_DOWN = 0,
    MS_TOUCH_UP = 1,
    MS_TOUCH_MOVE = 2,
} ms_touch_kind;

typedef struct {
    uint8_t id;  /* pointer ID, the same for one finger from down to up */
    float x, y;  /* position in the picture, 0..1 from its top-left corner */
} ms_touch;

typedef struct {
    uint64_t rtp_packets;
    uint64_t rtp_bytes;
    uint64_t rtp_lost;
    uint64_t rtp_late;
    uint64_t video_frames;
    uint64_t video_dropped;  /* AUs discarded while waiting for an IDR */
    uint64_t audio_frames;
    uint64_t idr_requests;
    uint32_t width, height;  /* negotiated in M4, 0 if unknown */
    uint32_t fps;
    uint32_t max_gap_ms;     /* longest pause between RTP packets in the last
                                second; a frame interval is normal, much more
                                means the radio dropped out */
    /* Video frame delivery in the last second. "Late" is how much later than
     * the earliest frame of the last ~10 s a frame arrived, relative to its
     * capture time: steady delivery stays near 0, batching or bursts do not. */
    uint32_t frame_late_max_ms;
    uint32_t frame_late_avg_ms;
    uint32_t frame_interval_max_ms; /* longest wait between two frames */
    uint32_t frames_bunched;        /* frames arriving < 8 ms after the previous */
} ms_stats;

typedef struct {
    void *ctx;
    /* All callbacks run on the thread that called ms_sink_run(). */
    void (*log)(void *ctx, const char *line);
    void (*state_changed)(void *ctx, ms_state state, const char *source_name);
    /* New SPS/PPS: (re)create the decoder before the next video_au. */
    void (*video_format)(void *ctx, const ms_nal *sps, const ms_nal *pps);
    /* One complete H.264 access unit; AUD, SPS, PPS, SEI and filler are stripped. */
    void (*video_au)(void *ctx, const ms_nal *nals, size_t count, int64_t pts_us, int keyframe);
    void (*audio_frame)(void *ctx, ms_audio_codec codec, const uint8_t *data, size_t len, int64_t pts_us);
} ms_callbacks;

typedef struct {
    uint16_t mice_port;         /* 0 = 7250 */
    uint16_t rtp_port;          /* 0 = 15550; RTCP is rtp_port + 1 */
    const char *video_formats;  /* wfd_video_formats value, NULL = default */
    const char *audio_codecs;   /* wfd_audio_codecs value, NULL = default */
    /* On packet loss, 0 skips only the damaged frame and keeps decoding (brief
     * artifacts until the requested keyframe arrives); 1 freezes the picture
     * until that keyframe. */
    int freeze_on_loss;
} ms_config;

ms_sink *ms_sink_new(const ms_config *cfg, const ms_callbacks *cb);
/* Runs the event loop until ms_sink_stop(); returns 0 on clean exit, -1 if
 * the listening sockets could not be opened. */
int ms_sink_run(ms_sink *s);
void ms_sink_free(ms_sink *s);

/* Thread-safe controls. */
void ms_sink_stop(ms_sink *s);
void ms_sink_disconnect(ms_sink *s);
void ms_sink_request_idr(ms_sink *s);
/* Reopen the listening sockets, e.g. when an iOS app returns from the
 * background: the system reclaims the sockets of suspended apps. */
void ms_sink_reopen(ms_sink *s);
void ms_sink_get_stats(ms_sink *s, ms_stats *out);
/* Sends touches to the source over the User Input Back Channel. DOWN and UP
 * list the fingers that went down or up, MOVE all fingers that are down.
 * Returns 0 if sent, -1 if the source has not enabled input (on Windows the
 * user allows it when connecting) or the event could not be sent. */
int ms_sink_touch(ms_sink *s, ms_touch_kind kind, const ms_touch *points, int count);

#ifdef __cplusplus
}
#endif

#endif
