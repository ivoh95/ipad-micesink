/* Linux test front-end for the micesink core: writes the received H.264
 * (Annex B) and AAC (ADTS) to files or stdout and prints stats each second. */
#define _GNU_SOURCE
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "micesink.h"

static ms_sink *g_sink;
static FILE *g_h264, *g_aac;
static int g_quiet;
static int g_exit_on_idle;
static volatile ms_state g_state;
static volatile int g_had_session;
static double g_t0;
static unsigned g_touch_sent, g_touch_refused;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void cb_log(void *ctx, const char *line)
{
    (void)ctx;
    if (g_quiet && strncmp(line, "rtsp ", 5) == 0)
        return;
    fprintf(stderr, "[%8.3f] %s\n", now_s() - g_t0, line);
}

static void cb_state(void *ctx, ms_state st, const char *name)
{
    (void)ctx;
    static const char *names[] = { "IDLE", "CONNECTING", "STREAMING" };
    fprintf(stderr, "[%8.3f] state: %s (%s)\n", now_s() - g_t0, names[st], name ? name : "");
    if (st != MS_STATE_IDLE)
        g_had_session = 1;
    g_state = st;
    if (st == MS_STATE_IDLE && g_exit_on_idle && g_had_session)
        ms_sink_stop(g_sink);
}

static void write_nal(FILE *f, const ms_nal *n)
{
    static const unsigned char sc[4] = { 0, 0, 0, 1 };
    fwrite(sc, 1, 4, f);
    fwrite(n->data, 1, n->len, f);
}

static void cb_format(void *ctx, const ms_nal *sps, const ms_nal *pps)
{
    (void)ctx;
    if (!g_h264)
        return;
    write_nal(g_h264, sps);
    write_nal(g_h264, pps);
}

static void cb_au(void *ctx, const ms_nal *nals, size_t count, int64_t pts_us, int keyframe)
{
    (void)ctx;
    (void)pts_us;
    (void)keyframe;
    if (!g_h264)
        return;
    for (size_t i = 0; i < count; i++)
        write_nal(g_h264, &nals[i]);
    fflush(g_h264);
}

static void cb_audio(void *ctx, ms_audio_codec codec, const uint8_t *data, size_t len, int64_t pts_us)
{
    (void)ctx;
    (void)pts_us;
    if (g_aac && codec == MS_AUDIO_AAC_ADTS)
        fwrite(data, 1, len, g_aac);
}

static void *sink_thread(void *arg)
{
    ms_sink_run(arg);
    return NULL;
}

static void on_signal(int sig)
{
    /* Both only write() to a pipe. SIGUSR1 mimics an iOS app returning from
     * the background. */
    if (sig == SIGUSR1)
        ms_sink_reopen(g_sink);
    else
        ms_sink_stop(g_sink);
}

static void touch(ms_touch_kind kind, const ms_touch *pts, int n)
{
    if (ms_sink_touch(g_sink, kind, pts, n) == 0)
        g_touch_sent++;
    else
        g_touch_refused++;
}

/* -T: a one-finger swipe, a two-finger pinch or a one-second press and
 * hold, in turn. */
static void send_gesture(int round)
{
    ms_touch p[2] = { { 0, 0.25f, 0.5f }, { 1, 0.75f, 0.5f } };
    if (round % 3 == 2) {
        touch(MS_TOUCH_DOWN, p, 1);
        usleep(1000000);
        touch(MS_TOUCH_UP, p, 1);
        return;
    }
    int n = round % 3 ? 2 : 1;
    if (n == 2)
        p[0].x = 0.4f, p[1].x = 0.6f;
    touch(MS_TOUCH_DOWN, p, n);
    for (int step = 0; step < 4; step++) {
        usleep(20000);
        p[0].x += n == 2 ? -0.05f : 0.1f;
        p[1].x += 0.05f;
        touch(MS_TOUCH_MOVE, p, n);
    }
    touch(MS_TOUCH_UP, p, n);
}

static FILE *open_out(const char *path)
{
    if (!path)
        return NULL;
    if (strcmp(path, "-") == 0)
        return stdout;
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        exit(1);
    }
    return f;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-o video.h264|-] [-a audio.aac] [-t seconds] [-x] [-q] [-f] [-T] [-m mice_port] [-p rtp_port]\n"
            "  -t N  stop N seconds after streaming starts\n"
            "  -x    exit when the first session ends\n"
            "  -q    hide RTSP message logs\n"
            "  -f    freeze on packet loss instead of skipping only damaged frames\n"
            "  -T    send touch gestures (swipe, pinch, press and hold) while streaming\n",
            argv0);
}

int main(int argc, char **argv)
{
    const char *video_path = NULL, *audio_path = NULL;
    int seconds = 0, touches = 0, round = 0;
    ms_config cfg = { 0 };
    int c;

    while ((c = getopt(argc, argv, "o:a:t:xqfTm:p:h")) != -1) {
        switch (c) {
        case 'o': video_path = optarg; break;
        case 'a': audio_path = optarg; break;
        case 't': seconds = atoi(optarg); break;
        case 'x': g_exit_on_idle = 1; break;
        case 'q': g_quiet = 1; break;
        case 'f': cfg.freeze_on_loss = 1; break;
        case 'T': touches = 1; break;
        case 'm': cfg.mice_port = (uint16_t)atoi(optarg); break;
        case 'p': cfg.rtp_port = (uint16_t)atoi(optarg); break;
        default: usage(argv[0]); return c == 'h' ? 0 : 2;
        }
    }

    g_t0 = now_s();
    g_h264 = open_out(video_path);
    g_aac = open_out(audio_path);

    ms_callbacks cb = {
        .log = cb_log,
        .state_changed = cb_state,
        .video_format = cb_format,
        .video_au = cb_au,
        .audio_frame = cb_audio,
    };
    g_sink = ms_sink_new(&cfg, &cb);
    if (!g_sink)
        return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pthread_t th;
    pthread_create(&th, NULL, sink_thread, g_sink);

    ms_stats prev = { 0 };
    double stream_start = 0;
    for (;;) {
        /* pthread_tryjoin_np is Linux-only, fine for this harness. */
        if (pthread_tryjoin_np(th, NULL) == 0)
            break;
        usleep(1000000);
        ms_stats st;
        ms_sink_get_stats(g_sink, &st);
        if (g_state == MS_STATE_STREAMING) {
            if (stream_start == 0)
                stream_start = now_s();
            fprintf(stderr,
                    "[%8.3f] stats: %ux%u  %3llu fps  %5.2f Mbit/s  audio %llu/s  lost %llu  late %llu  "
                    "dropped %llu  idr-req %llu  gap %u ms  late %u/%u ms  interval %u ms  bunched %u\n",
                    now_s() - g_t0, st.width, st.height, (unsigned long long)(st.video_frames - prev.video_frames),
                    (st.rtp_bytes - prev.rtp_bytes) * 8 / 1e6,
                    (unsigned long long)(st.audio_frames - prev.audio_frames), (unsigned long long)st.rtp_lost,
                    (unsigned long long)st.rtp_late, (unsigned long long)st.video_dropped,
                    (unsigned long long)st.idr_requests, st.max_gap_ms, st.frame_late_avg_ms, st.frame_late_max_ms,
                    st.frame_interval_max_ms, st.frames_bunched);
            if (touches)
                send_gesture(round++);
            if (seconds > 0 && now_s() - stream_start >= seconds)
                ms_sink_stop(g_sink);
        }
        prev = st;
    }

    ms_stats st;
    ms_sink_get_stats(g_sink, &st);
    fprintf(stderr, "summary: frames %llu  dropped %llu  audio %llu  rtp %llu  lost %llu  late %llu  idr-req %llu\n",
            (unsigned long long)st.video_frames, (unsigned long long)st.video_dropped,
            (unsigned long long)st.audio_frames, (unsigned long long)st.rtp_packets,
            (unsigned long long)st.rtp_lost, (unsigned long long)st.rtp_late, (unsigned long long)st.idr_requests);
    if (touches)
        fprintf(stderr, "touch events: %u sent, %u refused (input not enabled by the source)\n", g_touch_sent,
                g_touch_refused);
    ms_sink_free(g_sink);
    if (g_h264 && g_h264 != stdout)
        fclose(g_h264);
    if (g_aac && g_aac != stdout)
        fclose(g_aac);
    return 0;
}
