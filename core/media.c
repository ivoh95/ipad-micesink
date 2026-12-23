/* RTP reordering, MPEG-TS demux, PES assembly and H.264/AAC framing. */
#include <stdlib.h>
#include <string.h>

#include "ms_internal.h"

#define TS_PACKET 188

static const int aac_rates[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                   16000, 12000, 11025, 8000,  7350,  0,     0,     0 };

void ms_media_init(ms_media *m)
{
    memset(m, 0, sizeof(*m));
    m->slots = calloc(MS_REORDER_SLOTS, sizeof(ms_reorder_slot));
    ms_media_reset(m);
}

static void pes_reset(ms_pes *p)
{
    p->len = 0;
    p->active = 0;
    p->corrupt = 0;
    p->cc = -1;
    p->expected = 0;
}

void ms_media_reset(ms_media *m)
{
    m->have_seq = 0;
    m->pending = 0;
    if (m->slots) {
        for (int i = 0; i < MS_REORDER_SLOTS; i++)
            m->slots[i].used = 0;
    }
    m->pmt_pid = m->video_pid = m->audio_pid = -1;
    m->audio_type = 0;
    pes_reset(&m->video);
    pes_reset(&m->audio);
    m->sps_len = m->pps_len = 0;
    m->have_format = 0;
    m->need_idr = 1;
    m->refresh_pending = 0;
    m->last_arrival_us = 0;
    m->window_max_gap_us = 0;
    m->last_frame_us = 0;
    m->have_offset = 0;
    for (int i = 0; i < MS_OFFSET_SECONDS; i++)
        m->min_offsets_us[i] = INT64_MAX;
    m->offset_slot = 0;
    m->window_max_interval_us = m->window_max_late_us = m->window_late_sum_us = 0;
    m->window_bunched = m->window_timed_frames = 0;
}

void ms_media_free(ms_media *m)
{
    free(m->slots);
    free(m->video.data);
    free(m->audio.data);
    memset(m, 0, sizeof(*m));
}

/* ---- H.264 ---- */

static size_t split_annexb(const uint8_t *d, size_t len, ms_nal *nals, size_t max)
{
    size_t count = 0;
    size_t i = 0;
    const uint8_t *start = NULL;

    while (i + 3 <= len) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start && count < max) {
                size_t n = (size_t)(d + i - start);
                while (n > 0 && start[n - 1] == 0)  /* zero byte of a 4-byte start code */
                    n--;
                if (n > 0) {
                    nals[count].data = start;
                    nals[count].len = n;
                    count++;
                }
            }
            i += 3;
            start = d + i;
        } else {
            i++;
        }
    }
    if (start && count < max && start < d + len) {
        nals[count].data = start;
        nals[count].len = (size_t)(d + len - start);
        count++;
    }
    return count;
}

/* How late each frame arrives compared with the earliest frame of the last
 * ~10 s (capture time from the PTS, arrival on our clock), and how evenly
 * frames arrive. Sources that batch frames, or a link that delivers them in
 * bursts, show up here; clock drift does not, thanks to the moving base. */
static void track_frame_timing(ms_media *m, int64_t pts_us)
{
    int64_t now = ms_now_us();

    if (m->last_frame_us) {
        int64_t interval = now - m->last_frame_us;
        if (interval > m->window_max_interval_us)
            m->window_max_interval_us = interval;
        if (interval < 8000)
            m->window_bunched++;
    }
    m->last_frame_us = now;

    if (pts_us < 0)
        return;
    int64_t offset = now - pts_us;
    if (!m->have_offset || offset < m->second_min_offset_us)
        m->second_min_offset_us = offset;
    m->have_offset = 1;
    int64_t base = m->second_min_offset_us;
    for (int i = 0; i < MS_OFFSET_SECONDS; i++) {
        if (m->min_offsets_us[i] != INT64_MAX && m->min_offsets_us[i] < base)
            base = m->min_offsets_us[i];
    }
    int64_t late = offset - base;
    if (late > 3000000) {
        /* The source restarted its clock (Windows does on a format change):
         * start the baseline again rather than report seconds of lateness. */
        for (int i = 0; i < MS_OFFSET_SECONDS; i++)
            m->min_offsets_us[i] = INT64_MAX;
        m->second_min_offset_us = offset;
        late = 0;
    }
    if (late > m->window_max_late_us)
        m->window_max_late_us = late;
    m->window_late_sum_us += late;
    m->window_timed_frames++;
}

static void handle_video_pes(ms_sink *s, const uint8_t *d, size_t len, int64_t pts_us)
{
    ms_media *m = &s->media;
    track_frame_timing(m, pts_us);
    ms_nal all[MS_MAX_NALS];
    size_t n = split_annexb(d, len, all, MS_MAX_NALS);
    size_t out = 0;
    int keyframe = 0;
    const ms_nal *sps = NULL, *pps = NULL;

    for (size_t i = 0; i < n; i++) {
        switch (all[i].data[0] & 0x1F) {
        case 7:
            sps = &all[i];
            break;
        case 8:
            pps = &all[i];
            break;
        case 5:
            keyframe = 1;
            m->nals[out++] = all[i];
            break;
        case 1:
            m->nals[out++] = all[i];
            break;
        default: /* AUD, SEI, filler, ... */
            break;
        }
    }

    if (sps && pps && sps->len <= sizeof(m->sps) && pps->len <= sizeof(m->pps)) {
        if (!m->have_format || sps->len != m->sps_len || pps->len != m->pps_len ||
            memcmp(sps->data, m->sps, sps->len) != 0 || memcmp(pps->data, m->pps, pps->len) != 0) {
            memcpy(m->sps, sps->data, sps->len);
            memcpy(m->pps, pps->data, pps->len);
            m->sps_len = sps->len;
            m->pps_len = pps->len;
            m->have_format = 1;
            ms_nal fs = { m->sps, m->sps_len }, fp = { m->pps, m->pps_len };
            ms_log(s, "video: new SPS/PPS (%zu/%zu bytes)", m->sps_len, m->pps_len);
            if (s->cb.video_format)
                s->cb.video_format(s->cb.ctx, &fs, &fp);
        }
    }

    if (out == 0)
        return;
    if (!m->have_format || (m->need_idr && !keyframe)) {
        MS_STATS_ADD(s, video_dropped, 1);
        return;
    }
    m->need_idr = 0;
    if (keyframe)
        m->refresh_pending = 0;
    MS_STATS_ADD(s, video_frames, 1);
    if (s->cb.video_au)
        s->cb.video_au(s->cb.ctx, m->nals, out, pts_us, keyframe);
}

/* ---- audio ---- */

static void handle_audio_pes(ms_sink *s, const uint8_t *d, size_t len, int64_t pts_us)
{
    ms_media *m = &s->media;

    if (m->audio_type == 0x83) {
        /* WFD LPCM: 4 byte private header, then BE 16-bit samples. */
        if (len > 4 && s->cb.audio_frame) {
            MS_STATS_ADD(s, audio_frames, 1);
            s->cb.audio_frame(s->cb.ctx, MS_AUDIO_LPCM, d + 4, len - 4, pts_us);
        }
        return;
    }
    if (m->audio_type != 0x0F)
        return;

    size_t i = 0;
    int frame = 0;
    while (i + 7 <= len) {
        const uint8_t *h = d + i;
        if (h[0] != 0xFF || (h[1] & 0xF0) != 0xF0) {
            i++;
            continue;
        }
        size_t flen = (size_t)((h[3] & 0x03) << 11 | h[4] << 3 | h[5] >> 5);
        int rate = aac_rates[(h[2] >> 2) & 0x0F];
        if (flen < 7 || i + flen > len || rate == 0)
            break;
        int64_t ts = pts_us >= 0 ? pts_us + (int64_t)frame * 1024 * 1000000 / rate : -1;
        MS_STATS_ADD(s, audio_frames, 1);
        if (s->cb.audio_frame)
            s->cb.audio_frame(s->cb.ctx, MS_AUDIO_AAC_ADTS, h, flen, ts);
        i += flen;
        frame++;
    }
}

/* ---- PES ---- */

static void pes_emit(ms_sink *s, ms_pes *p, int is_video)
{
    const uint8_t *d = p->data;
    size_t len = p->len;

    if (p->expected && len > p->expected)
        len = p->expected;
    if (p->corrupt || (p->expected && p->len < p->expected)) {
        if (is_video)
            ms_sink_video_broken(s);
        return;
    }
    if (len < 9 || d[0] != 0 || d[1] != 0 || d[2] != 1)
        return;
    size_t hdr = 9 + (size_t)d[8];
    if (hdr > len)
        return;

    int64_t pts_us = -1;
    if ((d[7] & 0x80) && d[8] >= 5) {
        const uint8_t *t = d + 9;
        int64_t pts = ((int64_t)(t[0] & 0x0E) << 29) | ((int64_t)t[1] << 22) | ((int64_t)(t[2] & 0xFE) << 14) |
                      ((int64_t)t[3] << 7) | ((int64_t)t[4] >> 1);
        pts_us = pts * 100 / 9;
    }

    /* Callbacks run on the receive thread; a slow one lets the UDP socket
     * buffer overflow, so make that visible. */
    int64_t t0 = ms_now_us();
    if (is_video)
        handle_video_pes(s, d + hdr, len - hdr, pts_us);
    else
        handle_audio_pes(s, d + hdr, len - hdr, pts_us);
    int64_t took = ms_now_us() - t0;
    if (took > 20000)
        ms_log(s, "slow %s callback: %lld ms", is_video ? "video" : "audio", (long long)(took / 1000));
}

static void pes_append(ms_pes *p, const uint8_t *d, size_t n)
{
    if (p->len + n > p->cap) {
        size_t cap = p->cap ? p->cap : 65536;
        while (cap < p->len + n)
            cap *= 2;
        uint8_t *nd = realloc(p->data, cap);
        if (!nd) {
            p->corrupt = 1;
            return;
        }
        p->data = nd;
        p->cap = cap;
    }
    memcpy(p->data + p->len, d, n);
    p->len += n;
}

/* ---- PSI ---- */

static const uint8_t *psi_section(const uint8_t *pl, size_t n, uint8_t table_id, size_t *sec_len)
{
    if (n < 1)
        return NULL;
    size_t ptr = pl[0];
    if (1 + ptr + 3 > n)
        return NULL;
    const uint8_t *t = pl + 1 + ptr;
    size_t rem = n - 1 - ptr;
    if (t[0] != table_id)
        return NULL;
    size_t slen = (size_t)((t[1] & 0x0F) << 8 | t[2]);
    if (3 + slen > rem || slen < 9)
        return NULL;
    *sec_len = 3 + slen;
    return t;
}

static void parse_pat(ms_media *m, const uint8_t *pl, size_t n)
{
    size_t total;
    const uint8_t *t = psi_section(pl, n, 0x00, &total);
    if (!t)
        return;
    for (size_t i = 8; i + 4 <= total - 4; i += 4) {
        int program = t[i] << 8 | t[i + 1];
        int pid = (t[i + 2] & 0x1F) << 8 | t[i + 3];
        if (program != 0) {
            m->pmt_pid = pid;
            return;
        }
    }
}

static void parse_pmt(ms_sink *s, const uint8_t *pl, size_t n)
{
    ms_media *m = &s->media;
    size_t total;
    const uint8_t *t = psi_section(pl, n, 0x02, &total);
    if (!t || total < 16)
        return;
    size_t info_len = (size_t)((t[10] & 0x0F) << 8 | t[11]);
    int video = -1, audio = -1;
    uint8_t audio_type = 0;
    for (size_t i = 12 + info_len; i + 5 <= total - 4;) {
        uint8_t type = t[i];
        int pid = (t[i + 1] & 0x1F) << 8 | t[i + 2];
        size_t es_len = (size_t)((t[i + 3] & 0x0F) << 8 | t[i + 4]);
        if (type == 0x1B && video < 0)
            video = pid;
        else if ((type == 0x0F || type == 0x83) && audio < 0) {
            audio = pid;
            audio_type = type;
        }
        i += 5 + es_len;
    }
    if (video != m->video_pid || audio != m->audio_pid) {
        ms_log(s, "ts: video pid 0x%x, audio pid 0x%x (type 0x%02x)", (unsigned)video, (unsigned)audio, audio_type);
        m->video_pid = video;
        m->audio_pid = audio;
        m->audio_type = audio_type;
        pes_reset(&m->video);
        pes_reset(&m->audio);
    }
}

/* ---- TS ---- */

/* Adaptation field bytes that are neither flags nor the fields they announce,
 * i.e. padding. Returns 0 when unsure (private data or extensions present). */
static size_t af_stuffing(const uint8_t *p)
{
    size_t len = p[4];
    if (len == 0)
        return 1; /* the length byte alone pads one byte */
    uint8_t flags = p[5];
    if (flags & 0x03)
        return 0;
    size_t used = 1 + ((flags & 0x10) ? 6 : 0) + ((flags & 0x08) ? 6 : 0) + ((flags & 0x04) ? 1 : 0);
    return len > used ? len - used : 0;
}

static void ts_packet(ms_sink *s, const uint8_t *p)
{
    ms_media *m = &s->media;
    int pid = (p[1] & 0x1F) << 8 | p[2];
    int pusi = p[1] & 0x40;
    int afc = (p[3] >> 4) & 0x03;
    int cc = p[3] & 0x0F;
    size_t off = 4;

    if (p[1] & 0x80)  /* transport error indicator */
        return;
    size_t stuffing = 0;
    if (afc & 0x02) {
        off += 1 + (size_t)p[4];
        stuffing = af_stuffing(p);
    }
    if (!(afc & 0x01) || off >= TS_PACKET)
        return;
    const uint8_t *pl = p + off;
    size_t n = TS_PACKET - off;

    if (pid == 0) {
        if (pusi)
            parse_pat(m, pl, n);
        return;
    }
    if (pid == m->pmt_pid) {
        if (pusi)
            parse_pmt(s, pl, n);
        return;
    }

    int is_video = pid == m->video_pid;
    ms_pes *pes = is_video ? &m->video : (pid == m->audio_pid ? &m->audio : NULL);
    if (!pes)
        return;

    if (pes->cc >= 0) {
        if (cc == pes->cc)  /* duplicate packet */
            return;
        if (cc != ((pes->cc + 1) & 0x0F)) {
            pes->corrupt = 1;
            if (is_video)
                ms_sink_video_broken(s);
        }
    }
    pes->cc = cc;

    if (pusi) {
        if (pes->active)
            pes_emit(s, pes, is_video);
        pes->len = 0;
        pes->active = 1;
        pes->corrupt = 0;
        pes->expected = 0;
    } else if (!pes->active) {
        return;
    }

    pes_append(pes, pl, n);
    if (!pes->expected && pes->len >= 6) {
        size_t plen = (size_t)(pes->data[4] << 8 | pes->data[5]);
        if (plen)
            pes->expected = 6 + plen;
    }
    /* Emit as soon as the PES is complete instead of waiting for the next
     * PUSI, which saves a frame interval: when its length is known, or for
     * unbounded PES (ffmpeg, frames over 64 KB) when the muxer padded this
     * packet, which it only does to the last one. */
    if ((pes->expected && pes->len >= pes->expected) || (!pes->expected && stuffing)) {
        pes_emit(s, pes, is_video);
        pes->active = 0;
        pes->len = 0;
    }
}

static void ts_feed(ms_sink *s, const uint8_t *d, size_t n)
{
    size_t i = 0;
    while (i + TS_PACKET <= n) {
        if (d[i] != 0x47) {
            i++;
            continue;
        }
        ts_packet(s, d + i);
        i += TS_PACKET;
    }
}

/* ---- RTP ---- */

static void rtp_lost(ms_sink *s, uint32_t count, size_t ts_per_rtp)
{
    ms_media *m = &s->media;
    MS_STATS_ADD(s, rtp_lost, count);
    /* While fewer than 16 TS packets are missing, the 4-bit continuity
     * counters pinpoint the damaged stream. Beyond that a counter may have
     * wrapped unnoticed, so assume everything in flight is damaged. */
    if (count * (ts_per_rtp ? ts_per_rtp : 7) < 16)
        return;
    if (m->video.active)
        m->video.corrupt = 1;
    if (m->audio.active)
        m->audio.corrupt = 1;
    ms_sink_video_broken(s);
}

static void reorder_drain(ms_sink *s)
{
    ms_media *m = &s->media;
    for (;;) {
        ms_reorder_slot *slot = &m->slots[m->expected_seq % MS_REORDER_SLOTS];
        if (!slot->used || slot->seq != m->expected_seq)
            return;
        ts_feed(s, slot->data, slot->len);
        slot->used = 0;
        m->pending--;
        m->expected_seq++;
    }
}

void ms_media_rtp(ms_sink *s, const uint8_t *pkt, size_t len)
{
    ms_media *m = &s->media;

    if (len < 12 || (pkt[0] >> 6) != 2)
        return;
    size_t off = 12 + 4 * (size_t)(pkt[0] & 0x0F);
    if (pkt[0] & 0x10) {
        if (off + 4 > len)
            return;
        off += 4 + 4 * (size_t)(pkt[off + 2] << 8 | pkt[off + 3]);
    }
    if (pkt[0] & 0x20) {
        size_t pad = pkt[len - 1];
        if (pad > len)
            return;
        len -= pad;
    }
    if (off > len || len - off > MS_RTP_MAX)
        return;
    uint16_t seq = (uint16_t)(pkt[2] << 8 | pkt[3]);
    const uint8_t *pl = pkt + off;
    size_t n = len - off;

    int64_t now = ms_now_us();
    if (m->last_arrival_us && now - m->last_arrival_us > m->window_max_gap_us)
        m->window_max_gap_us = now - m->last_arrival_us;
    m->last_arrival_us = now;

    pthread_mutex_lock(&s->stats_lock);
    s->stats.rtp_packets++;
    s->stats.rtp_bytes += len;
    pthread_mutex_unlock(&s->stats_lock);

    if (!m->have_seq) {
        m->have_seq = 1;
        m->expected_seq = seq;
        m->highest_seq = seq;
    }

    int16_t d = (int16_t)(seq - m->expected_seq);
    if (d < 0) {
        MS_STATS_ADD(s, rtp_late, 1);
        return;
    }
    if (d >= MS_REORDER_SLOTS) {
        /* Large jump (source restart or long outage): resync. */
        ms_log(s, "rtp: sequence jumped by %d (expected %u, got %u)", (int)d, (unsigned)m->expected_seq, (unsigned)seq);
        rtp_lost(s, (uint32_t)d - (uint32_t)m->pending, n / TS_PACKET);
        for (int i = 0; i < MS_REORDER_SLOTS; i++)
            m->slots[i].used = 0;
        m->pending = 0;
        m->expected_seq = seq;
        m->highest_seq = seq;
        d = 0;
    }
    if ((int16_t)(seq - m->highest_seq) > 0)
        m->highest_seq = seq;

    if (d == 0) {
        ts_feed(s, pl, n);
        m->expected_seq++;
        reorder_drain(s);
        return;
    }

    ms_reorder_slot *slot = &m->slots[seq % MS_REORDER_SLOTS];
    if (slot->used)
        return;  /* duplicate */
    slot->used = 1;
    slot->seq = seq;
    slot->len = (uint16_t)n;
    memcpy(slot->data, pl, n);
    m->pending++;

    /* Give up on missing packets once enough newer ones have arrived. */
    while (m->pending > 0 && (uint16_t)(m->highest_seq - m->expected_seq) >= MS_REORDER_DEPTH) {
        uint32_t skipped = 0;
        while (!m->slots[m->expected_seq % MS_REORDER_SLOTS].used ||
               m->slots[m->expected_seq % MS_REORDER_SLOTS].seq != m->expected_seq) {
            m->expected_seq++;
            skipped++;
        }
        rtp_lost(s, skipped, n / TS_PACKET);
        reorder_drain(s);
    }
}
