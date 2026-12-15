/* ff.c - media engine: demux/decode threads, packet queues, frame slots,
 * audio-master clock via an SDL audio stream, seeking with serial flushes,
 * PNG export, clipboard frame copy, frame step back/forward.
 */
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#include "player.h"
#include "pure_plugin.h"
#include <time.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define WH_COUNT      10          /* audio queue: 10 x 40 ms = 400 ms */
#define WH_MS         40
#define PKTQ_MAX_V    (8 << 20)   /* video packet queue byte cap */
#define PKTQ_MAX_A    (2 << 20)   /* audio packet queue byte cap */
#define PKTQ_MAX_N    600

/* PURE_DEBUG=1 prints audio driver/device/callback diagnostics so
 * "no sound" reports come with facts. */
static int pure_dbg(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("PURE_DEBUG");
        v = (e && *e && strcmp(e, "0") != 0);
    }
    return v;
}
#define DBG(...) do { if (pure_dbg()) { fprintf(stderr, "[pure-audio] " __VA_ARGS__); fflush(stderr); } } while (0)

#define LOCK(p)    sys_mutex_lock((p)->lock)
#define UNLOCK(p)  sys_mutex_unlock((p)->lock)

/* ============================ packet queue ============================ */

static void pktq_init(PktQ *q)
{
    q->first = q->last = NULL;
    q->nb = 0;
    q->bytes = 0;
    q->serial = 1;
}

/* caller holds p->lock */
static void pktq_flush(PktQ *q, int new_serial)
{
    PktNode *n = q->first;
    while (n) {
        PktNode *t = n->next;
        av_packet_unref(&n->pkt);
        av_free(n);
        n = t;
    }
    q->first = q->last = NULL;
    q->nb = 0;
    q->bytes = 0;
    q->serial = new_serial;
}

/* caller holds p->lock; returns 0 on success */
static int pktq_push(PktQ *q, AVPacket *src, size_t max_bytes)
{
    if (q->nb >= PKTQ_MAX_N || q->bytes + (size_t)src->size > max_bytes)
        return -1;
    PktNode *n = av_mallocz(sizeof(PktNode));
    if (!n)
        return -1;
    if (av_packet_ref(&n->pkt, src) < 0) {
        av_free(n);
        return -1;
    }
    n->serial = q->serial;
    n->next = NULL;
    if (q->last)
        q->last->next = n;
    else
        q->first = n;
    q->last = n;
    q->nb++;
    q->bytes += (size_t)n->pkt.size;
    return 0;
}

/* caller holds p->lock; caller frees node */
static PktNode *pktq_pop(PktQ *q)
{
    PktNode *n = q->first;
    if (!n)
        return NULL;
    q->first = n->next;
    if (!q->first)
        q->last = NULL;
    q->nb--;
    q->bytes -= (size_t)n->pkt.size;
    return n;
}

/* ============================ slot / fifo / history ============================ */

#define SLOT_N      6                   /* YUV slots (<= 1080p) */
#define SLOT_N_BIG  4                   /* YUV slots (larger than 1080p) */
#define YH_BUDGET   (48 << 20)          /* bytes of decoded YUV kept for stepping */

/* The history stores decoded YUV frames (reference counted, about 3/8 of the
 * size of a BGRA frame), so it can reach back 30-48 frames for the same memory
 * that used to hold 8. Only the frame on screen needs a BGRA slot. */

static YEnt *yh_at(Player *p, int k)    /* k = 0 newest */
{
    return &p->yh[(p->yh_head - k + p->yh_cap * 2) % p->yh_cap];
}

/* caller holds p->lock; takes ownership of f */
static void yh_push(Player *p, AVFrame *f, double pts)
{
    if (!f)
        return;
    if (p->yh_cap <= 0) {
        av_frame_free(&f);
        return;
    }
    p->yh_head = (p->yh_head + 1) % p->yh_cap;
    if (p->yh_n == p->yh_cap)
        av_frame_free(&p->yh[p->yh_head].f);        /* oldest falls out */
    else
        p->yh_n++;
    p->yh[p->yh_head].f = f;
    p->yh[p->yh_head].pts = pts;
}

/* caller holds p->lock */
static void yh_clear(Player *p)
{
    int i;
    for (i = 0; i < YH_MAX; i++)
        av_frame_free(&p->yh[i].f);
    p->yh_n = p->yh_head = p->yh_pos = 0;
}

/* caller holds p->lock: give a slot back */
static void slot_free(Player *p, int i)
{
    if (p->slot[i].yuv)
        av_frame_unref(p->slot[i].yuv);
    p->slot[i].state = 0;
}

/* caller holds p->lock: copy a slot's decoded frame ref into the history */
static void slot_to_hist(Player *p, int i)
{
    if (p->yh_cap > 0 && p->slot[i].yuv && p->slot[i].yuv->data[0]) {
        AVFrame *c = av_frame_clone(p->slot[i].yuv);
        if (c)
            yh_push(p, c, p->slot[i].pts);
    }
}

/* YUV (any format) -> BGRA with the stream's real matrix / range */
static int convert_bgra(struct SwsContext **ctx, const AVFrame *src, AVFrame *dst)
{
    int w = src->width, h = src->height, cs = SWS_CS_DEFAULT;
    *ctx = sws_getCachedContext(*ctx, w, h, src->format,
                                dst->width, dst->height, AV_PIX_FMT_BGRA,
                                SWS_BILINEAR, NULL, NULL, NULL);
    if (!*ctx)
        return -1;
    if (src->colorspace == AVCOL_SPC_BT709)
        cs = SWS_CS_ITU709;
    else if (src->colorspace == AVCOL_SPC_BT2020_NCL ||
             src->colorspace == AVCOL_SPC_BT2020_CL)
        cs = SWS_CS_BT2020;
    else if (src->colorspace == AVCOL_SPC_SMPTE240M)
        cs = SWS_CS_SMPTE240M;
    else if (src->colorspace == AVCOL_SPC_BT470BG ||
             src->colorspace == AVCOL_SPC_SMPTE170M)
        cs = SWS_CS_ITU601;
    else if (h >= 720)
        cs = SWS_CS_ITU709;
    {
        const int *tab = sws_getCoefficients(cs);
        sws_setColorspaceDetails(*ctx, tab, src->color_range == AVCOL_RANGE_JPEG,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1,
                                 0, 1 << 16, 1 << 16);
    }
    sws_scale(*ctx, (const uint8_t *const *)src->data, src->linesize, 0, h,
              dst->data, dst->linesize);
    return 0;
}

/* caller holds p->lock: put a decoded frame on screen and into the history */
static void display_slot(Player *p, int idx)
{
    int old = p->shown_slot;
    slot_to_hist(p, idx);
    p->shown_slot = idx;
    p->yh_pos = 0;
    if (old >= 0 && old != idx && old != p->view_slot)
        slot_free(p, old);              /* its YUV frame is already in the history */
}

/* caller holds p->lock: show history entry `pos` (0 = newest) */
static int show_hist(Player *p, int pos)
{
    int old;
    if (pos < 0 || pos >= p->yh_n || p->view_slot < 0)
        return 0;
    YEnt *e = yh_at(p, pos);
    Slot *v = &p->slot[p->view_slot];
    if (!v->yuv)
        v->yuv = av_frame_alloc();
    if (!v->yuv)
        return 0;
    av_frame_unref(v->yuv);
    if (av_frame_ref(v->yuv, e->f) < 0)
        return 0;
    v->pts = e->pts;
    v->serial = p->cur_serial;
    old = p->shown_slot;
    p->shown_slot = p->view_slot;
    p->yh_pos = pos;
    if (old >= 0 && old != p->view_slot)
        slot_free(p, old);
    return 1;
}

/* caller holds p->lock */
static void fifo_push(Player *p, int idx)
{
    p->fifo[(p->fifo_r + p->fifo_n) % SLOT_MAX] = idx;
    p->fifo_n++;
}

static int fifo_pop(Player *p)
{
    int s = p->fifo[p->fifo_r];
    p->fifo_r = (p->fifo_r + 1) % SLOT_MAX;
    p->fifo_n--;
    return s;
}

/* caller holds p->lock: drop undisplayed frames of an older serial */
static void fifo_purge_stale(Player *p)
{
    while (p->fifo_n > 0) {
        int s = p->fifo[p->fifo_r];
        if (p->slot[s].serial == p->cur_serial)
            break;
        fifo_pop(p);
        slot_free(p, s);
    }
}

static int convert_yuv420p(struct SwsContext **ctx, const AVFrame *src, AVFrame *dst)
{
    int w = src->width, h = src->height;
    *ctx = sws_getCachedContext(*ctx, w, h, src->format,
                                w, h, AV_PIX_FMT_YUV420P,
                                SWS_BILINEAR, NULL, NULL, NULL);
    if (!*ctx)
        return -1;
    if (dst->format != AV_PIX_FMT_YUV420P || dst->width != w || dst->height != h) {
        av_frame_unref(dst);
        dst->format = AV_PIX_FMT_YUV420P;
        dst->width = w;
        dst->height = h;
        if (av_frame_get_buffer(dst, 32) < 0)
            return -1;
    }
    if (av_frame_make_writable(dst) < 0)
        return -1;
    sws_scale(*ctx, (const uint8_t *const *)src->data, src->linesize, 0, h,
              dst->data, dst->linesize);
    return 0;
}

/* caller holds p->lock; (re)allocate YUV slots + history for a frame size */
static int ensure_slots(Player *p, int w, int h, int fmt)
{
    int i, yb, cap;
    if (p->slot_n && p->vw == w && p->vh == h)
        return 1;
    for (i = 0; i < SLOT_MAX; i++) {
        av_frame_free(&p->slot[i].bgra);
        av_frame_free(&p->slot[i].yuv);
        p->slot[i].state = 0;
    }
    yh_clear(p);
    p->fifo_n = p->fifo_r = 0;
    p->shown_slot = -1;
    p->pend_slot = -1;
    yb = av_image_get_buffer_size((enum AVPixelFormat)fmt, w, h, 1);
    if (yb <= 0)
        yb = w * h * 2;
    cap = YH_BUDGET / yb;
    p->yh_cap = (cap < 4) ? 4 : (cap > YH_MAX) ? YH_MAX : cap;
    p->slot_n = ((int64_t)w * h > 1920 * 1080) ? SLOT_N_BIG : SLOT_N;
    for (i = 0; i < p->slot_n; i++) {
        Slot *s = &p->slot[i];
        s->state = 0;
        s->serial = 0;
        s->yuv = av_frame_alloc();
        if (!s->yuv)
            break;
    }
    p->slot_n = i;
    p->view_slot = -1;
    if (p->slot_n >= 3) {               /* last slot is reserved for history */
        p->view_slot = p->slot_n - 1;
        p->slot[p->view_slot].state = 3;
    }
    p->vw = w;
    p->vh = h;
    return p->slot_n >= 3;
}

/* ============================ audio helpers ============================ */

static void ring_peek_s16(const Player *p, int frame_off, int16_t *dst, int nframes)
{
    int pos = (p->ring_r + frame_off * 4) % p->ring_cap;
    int bytes = nframes * 4;
    int first = p->ring_cap - pos;
    if (first > bytes) first = bytes;
    memcpy(dst, p->ring + pos, (size_t)first);
    if (bytes > first)
        memcpy((uint8_t *)dst + first, p->ring, (size_t)(bytes - first));
}

static void wsola_step(Player *p, double spd)
{
    enum { OL = 512, H_OUT = 1024, W = OL + H_OUT, SEARCH = 768 };
    int16_t grain[W * 2];
    int need_bytes = (W + SEARCH) * 4;
    if (!p->ring || p->ring_used < need_bytes)
        return;

    double adv_f = (double)H_OUT * spd + p->wsola_frac;
    int adv = (int)adv_f;
    if (adv < 1) adv = 1;
    if (adv * 4 > p->ring_used)
        return;
    p->wsola_frac = adv_f - (double)adv;

    int best_off = 0;
    if (p->wsola_init) {
        int coarse = 0;
        int64_t best_err = INT64_MAX;
        for (int off = 0; off <= SEARCH; off += 4) {
            int64_t err = 0;
            for (int k = 0; k < OL; k += 8) {
                int idx = (p->ring_r + (off + k) * 4) % p->ring_cap;
                const int16_t *sp = (const int16_t *)(p->ring + idx);
                int32_t dl = (int32_t)p->wsola_prev[k * 2] - sp[0];
                int32_t dr = (int32_t)p->wsola_prev[k * 2 + 1] - sp[1];
                err += (dl < 0 ? -dl : dl) + (dr < 0 ? -dr : dr);
            }
            if (err < best_err) {
                best_err = err;
                coarse = off;
            }
        }
        int lo = coarse - 4; if (lo < 0) lo = 0;
        int hi = coarse + 4; if (hi > SEARCH) hi = SEARCH;
        best_err = INT64_MAX;
        for (int off = lo; off <= hi; off++) {
            int64_t err = 0;
            for (int k = 0; k < OL; k += 4) {
                int idx = (p->ring_r + (off + k) * 4) % p->ring_cap;
                const int16_t *sp = (const int16_t *)(p->ring + idx);
                int32_t dl = (int32_t)p->wsola_prev[k * 2] - sp[0];
                int32_t dr = (int32_t)p->wsola_prev[k * 2 + 1] - sp[1];
                err += (dl < 0 ? -dl : dl) + (dr < 0 ? -dr : dr);
            }
            if (err < best_err) {
                best_err = err;
                best_off = off;
            }
        }
    }

    ring_peek_s16(p, best_off, grain, W);
    if (p->wsola_init) {
        for (int k = 0; k < OL; k++) {
            float t = (float)k / (float)OL;
            float a = t * t * (3.0f - 2.0f * t);
            float b = 1.0f - a;
            grain[k * 2]     = (int16_t)(p->wsola_prev[k * 2]     * b + grain[k * 2]     * a);
            grain[k * 2 + 1] = (int16_t)(p->wsola_prev[k * 2 + 1] * b + grain[k * 2 + 1] * a);
        }
    }
    memcpy(p->wsola_prev, grain + H_OUT * 2, (size_t)OL * 4);
    p->wsola_init = 1;

    int cap = (int)(sizeof(p->wsola_out) / 4);
    for (int k = 0; k < H_OUT && p->wsola_out_n < cap; k++) {
        int wi = (p->wsola_out_r + p->wsola_out_n) % cap;
        p->wsola_out[wi * 2]     = grain[k * 2];
        p->wsola_out[wi * 2 + 1] = grain[k * 2 + 1];
        p->wsola_out_n++;
    }

    int adv_bytes = adv * 4;
    p->ring_r = (p->ring_r + adv_bytes) % p->ring_cap;
    p->ring_used -= adv_bytes;
    p->frames_played += (uint64_t)adv;
}

static void ma_data_cb(ma_device *dev, void *out, const void *in, ma_uint32 frames)
{
    (void)in;
    Player *p = (Player *)dev->pUserData;
    int bytes = (int)frames * 4;
    int copied = 0;
    double spd = (p->speed > 0.1) ? p->speed : 1.0;

    sys_mutex_lock(p->audio_lock);
    if (!p->paused && !p->buffering && p->ring) {
        if (spd > 1.005 || p->wsola_out_n > 0) {
            int cap = (int)(sizeof(p->wsola_out) / 4);
            while (spd > 1.005 && p->wsola_out_n < (int)frames) {
                int prev_n = p->wsola_out_n;
                wsola_step(p, spd);
                if (p->wsola_out_n == prev_n)
                    break;
            }
            int take_f = ((int)frames < p->wsola_out_n) ? (int)frames : p->wsola_out_n;
            if (take_f > 0) {
                int first_f = cap - p->wsola_out_r;
                if (first_f > take_f) first_f = take_f;
                memcpy(out, p->wsola_out + p->wsola_out_r * 2, (size_t)first_f * 4);
                if (take_f > first_f)
                    memcpy((uint8_t *)out + first_f * 4, p->wsola_out,
                           (size_t)(take_f - first_f) * 4);
                p->wsola_out_r = (p->wsola_out_r + take_f) % cap;
                p->wsola_out_n -= take_f;
                copied = take_f * 4;
            }
            if (spd <= 1.005 && p->wsola_out_n == 0)
                p->wsola_init = 0;
        }
        if (spd <= 1.005 && copied < bytes && p->ring_used > 0) {
            int rem = bytes - copied;
            int take = (rem < p->ring_used) ? rem : p->ring_used;
            int first = p->ring_cap - p->ring_r;
            if (first > take) first = take;
            memcpy((uint8_t *)out + copied, p->ring + p->ring_r, (size_t)first);
            if (take > first)
                memcpy((uint8_t *)out + copied + first, p->ring, (size_t)(take - first));
            p->ring_r = (p->ring_r + take) % p->ring_cap;
            p->ring_used -= take;
            p->frames_played += (uint64_t)(take / 4);
            copied += take;
        }
    }
    sys_mutex_unlock(p->audio_lock);

    if (copied < bytes)
        memset((uint8_t *)out + copied, 0, (size_t)(bytes - copied));

    float g = p->muted ? 0.0f : (float)p->volume;
    if (g < 0.0f) g = 0.0f;
    if (g > 1.0f) g = 1.0f;
    if (copied > 0 && g < 0.999f) {
        int16_t *s = (int16_t *)out;
        int n = copied / 2;
        for (int i = 0; i < n; i++)
            s[i] = (int16_t)((float)s[i] * g);
    }
}

static int audio_drained(const Player *p)
{
    if (!p->audio_done)
        return 0;
    if (!p->ma_init || !p->audio_lock)
        return 1;
    sys_mutex_lock(p->audio_lock);
    int used = p->ring_used;
    sys_mutex_unlock(p->audio_lock);
    return used <= 0;
}

static int audio_put(Player *p, const uint8_t *d, int n, int serial)
{
    if (!p->ma_init || !p->ring || n <= 0)
        return 0;
    for (;;) {
        if (p->quit || serial != p->cur_serial)
            return 0;
        sys_mutex_lock(p->audio_lock);
        int free_bytes = p->ring_cap - p->ring_used;
        int over_max = (p->ring_used + n > p->aq_max);
        if (free_bytes >= n && !over_max) {
            int first = p->ring_cap - p->ring_w;
            if (first > n) first = n;
            memcpy(p->ring + p->ring_w, d, (size_t)first);
            if (n > first)
                memcpy(p->ring, d + first, (size_t)(n - first));
            p->ring_w = (p->ring_w + n) % p->ring_cap;
            p->ring_used += n;
            p->frames_written += (uint64_t)(n / 4);
            sys_mutex_unlock(p->audio_lock);
            return 1;
        }
        sys_mutex_unlock(p->audio_lock);
        sys_sleep_ms(4);
    }
}

static void audio_reset(Player *p)
{
    if (p->audio_lock) {
        sys_mutex_lock(p->audio_lock);
        p->ring_r = p->ring_w = p->ring_used = 0;
        p->frames_written = 0;
        p->frames_played = 0;
        p->wsola_init = 0;
        p->wsola_out_r = 0;
        p->wsola_out_n = 0;
        p->wsola_frac = 0.0;
        sys_mutex_unlock(p->audio_lock);
    }
    p->audio_base = p->audio_target;
    p->audio_started = 0;
    p->aclk_valid = 0;
}

/* audio thread only: decode one frame -> resample -> queue to the device */
static void audio_out(Player *p, AVFrame *fr, int serial)
{
    if (!p->swr || serial != p->cur_serial)
        return;
    if (!p->audio_started) {
        double tb = av_q2d(p->ast->time_base);
        double pts = (fr->pts != AV_NOPTS_VALUE) ? fr->pts * tb : p->audio_target;
        double fd = (fr->sample_rate > 0) ?
                    (double)fr->nb_samples / (double)fr->sample_rate : 0.0;
        /* after a seek the demuxer restarts at the previous keyframe:
         * skip audio that lies before the requested position */
        if (p->audio_target > 0.0 && pts + fd <= p->audio_target)
            return;
        p->audio_base = pts;
        p->audio_started = 1;
    }
    int max_out = swr_get_out_samples(p->swr, fr->nb_samples);
    if (max_out < 256)
        max_out = 256;
    if ((size_t)max_out * 4 > (size_t)p->aubuf_cap) {
        uint8_t *nb = av_realloc(p->aubuf, (size_t)max_out * 4);
        if (!nb)
            return;
        p->aubuf = nb;
        p->aubuf_cap = max_out * 4;
    }
    uint8_t *out = p->aubuf;
    int got = swr_convert(p->swr, &out, max_out,
                          (const uint8_t **)fr->data, fr->nb_samples);
    if (got > 0)
        audio_put(p, p->aubuf, got * 4, serial);    /* stereo s16 = 4 bytes/sample */
}

/* ============================ video helpers ============================ */

/* video thread only: convert frame to BGRA and append to fifo.
 * Blocks while all slots are busy (never drops decoded frames). */
static void push_display_frame(Player *p, AVFrame *fr, int serial)
{
    double tb = av_q2d(p->vst->time_base);
    int64_t ts = (fr->best_effort_timestamp != AV_NOPTS_VALUE) ?
                 fr->best_effort_timestamp : fr->pts;
    double pts = (ts != AV_NOPTS_VALUE) ? ts * tb : NAN;
    if (pts != pts)   /* isnan */
        pts = p->last_vpts + (fr->duration > 0 ? fr->duration * tb : 0.04);
    if (pts < 0)
        pts = 0;
    p->last_vpts = pts;
    int w = fr->width, h = fr->height, fmt = fr->format;
    int idx = -1, i;

    LOCK(p);
    if (p->quit || serial != p->cur_serial || !ensure_slots(p, w, h, fmt)) {
        UNLOCK(p);
        return;
    }
    if (p->seek_pending) {
        /* Catch-up frames before the seek target are never shown. Skip the
         * (expensive) BGRA conversion and keep them only as YUV references in
         * the history, so stepping back right after a seek is instant. */
        int early = (p->pend_mode == 0) ? (pts + 0.04 < p->pend_target) :
                    (p->pend_mode == 1) ? (pts <= p->pend_target + 0.002) : 0;
        if (early) {
            yh_push(p, av_frame_clone(fr), pts);
            UNLOCK(p);
            return;
        }
    }
    UNLOCK(p);

    for (;;) {
        LOCK(p);
        if (p->quit || serial != p->cur_serial || !ensure_slots(p, w, h, fmt)) {
            UNLOCK(p);
            return;
        }
        for (i = 0; i < p->slot_n; i++)
            if (p->slot[i].state == 0) {
                idx = i;
                p->slot[i].state = 2;       /* being filled */
                break;
            }
        UNLOCK(p);
        if (idx >= 0)
            break;
        sys_sleep_ms(2);       /* ui hasn't consumed anything yet: wait */
    }

    Slot *s = &p->slot[idx];
    if (!s->yuv) s->yuv = av_frame_alloc();
    if (!s->yuv) {
        LOCK(p);
        s->state = 0;
        UNLOCK(p);
        return;
    }
    av_frame_unref(s->yuv);
    int conv_ok = 0;
    if (fr->format == AV_PIX_FMT_YUV420P) {
        conv_ok = (av_frame_ref(s->yuv, fr) == 0);
    } else {
        conv_ok = (convert_yuv420p(&p->sws_yuv, fr, s->yuv) == 0);
    }
    if (!conv_ok) {
        LOCK(p);
        s->state = 0;
        UNLOCK(p);
        return;
    }

    LOCK(p);
    if (!p->quit && serial == p->cur_serial) {
        s->pts = pts;
        s->serial = serial;
        s->state = 1;
        fifo_push(p, idx);
    } else {
        slot_free(p, idx);      /* a seek happened while converting */
    }
    UNLOCK(p);
}

/* ============================ threads ============================ */

static void do_seek(Player *p)
{
    double t = p->seek_target;
    int st = (p->vs >= 0) ? p->vs : p->as;
    if (st < 0) {
        p->seek_req = 0;
        return;
    }
    AVStream *s = p->fmt->streams[st];
    int64_t us = (int64_t)(t * 1000000.0 + 0.5);
    int64_t ts = av_rescale_q(us, (AVRational){ 1, 1000000 }, s->time_base);
    int ok = (av_seek_frame(p->fmt, st, ts, AVSEEK_FLAG_BACKWARD) == 0);
    p->seek_req = 0;
    if (!ok)
        return;

    int ns = ++p->serial_gen, i;
    LOCK(p);
    pktq_flush(&p->pqv, ns);
    pktq_flush(&p->pqa, ns);
    p->cur_serial = ns;
    p->fifo_n = p->fifo_r = 0;
    yh_clear(p);
    /* free every slot except the one on screen (freed on next display), the
     * view slot, and the one the video thread is filling right now */
    for (i = 0; i < p->slot_n; i++)
        if (p->slot[i].state == 1 && i != p->shown_slot)
            slot_free(p, i);
    p->eof = 0;
    p->video_done = 0;
    p->audio_done = 0;
    p->clock_sys = 0;
    p->pend_target = t;
    p->pend_mode = p->seek_mode;
    p->pend_slot = -1;
    p->seek_pending = (p->vs >= 0) ? 1 : 0;
    {
        int k = 0;
        for (int j = 0; j < p->sub_q_n; j++) {
            if (t >= p->sub_q[j].start - 0.5 && t <= p->sub_q[j].end + 0.5)
                p->sub_q[k++] = p->sub_q[j];
        }
        p->sub_q_n = k;
    }
    if (p->sctx)
        avcodec_flush_buffers(p->sctx);
    UNLOCK(p);

    p->sys_base = t;
    p->sys_t0_ticks = sys_perf_counter();
    if (p->has_audio) {
        p->audio_target = t;
        p->audio_reset_pending = 1;
    }
}

static void sub_strip_ass(const char *src, char *dst, int cap, int is_ass)
{
    int i = 0, commas = 0, in_tag = 0;
    if (!src || cap <= 1) {
        if (cap > 0) dst[0] = 0;
        return;
    }
    if (is_ass) {
        /* "Dialogue: ..." has 9 commas; Matroska ASS packet has 8 commas */
        int need = (strncmp(src, "Dialogue:", 9) == 0) ? 9 : 8;
        const char *q = src;
        while (*q && commas < need) {
            if (*q == ',') commas++;
            q++;
        }
        if (commas == need)
            src = q;
    }
    while (*src && i < cap - 1) {
        if (*src == '{') {
            in_tag = 1;
            src++;
            continue;
        }
        if (in_tag) {
            if (*src == '}')
                in_tag = 0;
            src++;
            continue;
        }
        if (src[0] == '\\' && (src[1] == 'N' || src[1] == 'n')) {
            dst[i++] = '\n';
            src += 2;
            continue;
        }
        if (src[0] == '\\' && src[1] == 'h') {
            dst[i++] = ' ';
            src += 2;
            continue;
        }
        if (*src != '\r')
            dst[i++] = *src;
        src++;
    }
    while (i > 0 && (dst[i - 1] == '\n' || dst[i - 1] == ' '))
        i--;
    dst[i] = 0;
}

static void decode_sub_pkt(Player *p, AVPacket *pkt)
{
    AVSubtitle sub;
    int got = 0;
    if (!p->sctx || pkt->stream_index != p->ss)
        return;
    if (avcodec_decode_subtitle2(p->sctx, &sub, &got, pkt) < 0 || !got)
        return;
    AVStream *st = p->fmt->streams[p->ss];
    double tb = av_q2d(st->time_base);
    double pts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts * tb :
                 (pkt->dts != AV_NOPTS_VALUE) ? pkt->dts * tb : ff_clock(p);
    double start = pts + (double)sub.start_display_time / 1000.0;
    double dur_s = (sub.end_display_time > sub.start_display_time)
                   ? (double)(sub.end_display_time - sub.start_display_time) / 1000.0
                   : (pkt->duration > 0 ? (double)pkt->duration * tb : 4.0);
    if (dur_s < 0.2) dur_s = 2.0;
    double end = start + dur_s;
    char buf[512];
    int pos = 0;
    buf[0] = 0;
    for (unsigned r = 0; r < sub.num_rects && pos < (int)sizeof(buf) - 2; r++) {
        AVSubtitleRect *rc = sub.rects[r];
        const char *txt = NULL;
        int is_ass = 0;
        if (rc->type == SUBTITLE_ASS && rc->ass) {
            txt = rc->ass;
            is_ass = 1;
        } else if (rc->type == SUBTITLE_TEXT && rc->text) {
            txt = rc->text;
        }
        if (txt && *txt) {
            char line[512];
            sub_strip_ass(txt, line, sizeof line, is_ass);
            if (line[0]) {
                if (pos > 0 && pos < (int)sizeof(buf) - 2)
                    buf[pos++] = '\n';
                int n = snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%s", line);
                if (n > 0)
                    pos += (pos + n < (int)sizeof(buf)) ? n : (int)sizeof(buf) - 1 - pos;
            }
        }
    }
    avsubtitle_free(&sub);
    if (buf[0]) {
        int dup = 0;
        for (int j = 0; j < p->sub_q_n; j++) {
            if (strcmp(p->sub_q[j].text, buf) == 0 &&
                start <= p->sub_q[j].end + 0.1 &&
                end >= p->sub_q[j].start - 0.1) {
                if (start < p->sub_q[j].start) p->sub_q[j].start = start;
                if (end > p->sub_q[j].end) p->sub_q[j].end = end;
                dup = 1;
                break;
            }
        }
        if (!dup) {
            for (int j = 0; j < p->sub_q_n; j++) {
                if (start > p->sub_q[j].start + 0.15 &&
                    p->sub_q[j].end > start &&
                    p->sub_q[j].end - start < 0.25)
                    p->sub_q[j].end = start;
            }
            if (p->sub_q_n == SUB_Q) {
                memmove(&p->sub_q[0], &p->sub_q[1], (size_t)(SUB_Q - 1) * sizeof(SubEnt));
                p->sub_q_n--;
            }
            SubEnt *e = &p->sub_q[p->sub_q_n++];
            sys_strlcpy(e->text, buf, sizeof e->text);
            e->start = start;
            e->end = end;
        }
    }
}

static int demux_thread(void *arg)
{
    Player *p = (Player *)arg;
    AVPacket *pkt = av_packet_alloc();
    while (!p->quit) {
        if (p->seek_req) {
            p->seek_abort = 0;
            if (p->fmt && p->fmt->pb) {
                p->fmt->pb->error = 0;
                p->fmt->pb->eof_reached = 0;
            }
            do_seek(p);
            continue;
        }
        int r = av_read_frame(p->fmt, pkt);
        if (r < 0) {
            if (p->seek_abort || p->seek_req) {
                p->seek_abort = 0;
                continue;
            }
            if (r == AVERROR(EAGAIN)) {
                sys_sleep_ms(5);
                continue;
            }
            p->eof = 1;
            sys_sleep_ms(12);
            continue;
        }
        int si = pkt->stream_index;
        if (si == p->ss && p->sctx) {
            LOCK(p);
            int active = (si == p->ss && p->sctx != NULL);
            if (active)
                decode_sub_pkt(p, pkt);
            UNLOCK(p);
            av_packet_unref(pkt);
            continue;
        }
        PktQ *q = (si == p->vs) ? &p->pqv :
                  (si == p->as && p->has_audio) ? &p->pqa : NULL;
        if (!q) {
            av_packet_unref(pkt);
            continue;
        }
        size_t cap = (q == &p->pqv) ? PKTQ_MAX_V : PKTQ_MAX_A;
        for (;;) {
            int pushed;
            LOCK(p);
            pushed = (pktq_push(q, pkt, cap) == 0);
            UNLOCK(p);
            if (pushed)
                break;
            if (p->quit || p->seek_req)
                break;    /* drop; seek will flush anyway */
            sys_sleep_ms(8);
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return 0;
}

static int video_thread(void *arg)
{
    Player *p = (Player *)arg;
    AVFrame *fr = av_frame_alloc();
    int last_serial = -1;
    while (!p->quit) {
        LOCK(p);
        PktNode *n = pktq_pop(&p->pqv);
        UNLOCK(p);

        if (!n) {
            if (p->eof && !p->video_done) {
                avcodec_send_packet(p->vctx, NULL);
                for (;;) {
                    int r = avcodec_receive_frame(p->vctx, fr);
                    if (r == 0) {
                        push_display_frame(p, fr, last_serial);
                        av_frame_unref(fr);
                    } else {
                        if (r == AVERROR_EOF && last_serial == p->cur_serial)
                            p->video_done = 1;
                        break;
                    }
                }
            } else {
                sys_sleep_ms(8);
            }
            continue;
        }
        int serial = n->serial;
        if (serial != last_serial) {
            avcodec_flush_buffers(p->vctx);
            last_serial = serial;
        }
        avcodec_send_packet(p->vctx, &n->pkt);
        av_packet_unref(&n->pkt);
        av_free(n);
        for (;;) {
            int r = avcodec_receive_frame(p->vctx, fr);
            if (r == 0) {
                push_display_frame(p, fr, serial);
                av_frame_unref(fr);
            } else {
                break;
            }
        }
    }
    av_frame_free(&fr);
    return 0;
}

static int audio_thread(void *arg)
{
    Player *p = (Player *)arg;
    AVFrame *fr = av_frame_alloc();
    int last_serial = -1;
    while (!p->quit) {
        LOCK(p);
        PktNode *n = pktq_pop(&p->pqa);
        UNLOCK(p);

        if (!n) {
            if (p->audio_reset_pending && p->eof) {
                avcodec_flush_buffers(p->actx);
                audio_reset(p);
                p->audio_reset_pending = 0;
                last_serial = p->cur_serial;
            }
            if (p->eof && !p->audio_done) {
                avcodec_send_packet(p->actx, NULL);
                for (;;) {
                    int r = avcodec_receive_frame(p->actx, fr);
                    if (r == 0) {
                        audio_out(p, fr, last_serial);
                        av_frame_unref(fr);
                    } else {
                        if (r == AVERROR_EOF && last_serial == p->cur_serial)
                            p->audio_done = 1;
                        break;
                    }
                }
            } else {
                sys_sleep_ms(8);
            }
            continue;
        }
        int serial = n->serial;
        if (serial != last_serial) {
            avcodec_flush_buffers(p->actx);
            if (p->audio_reset_pending)
                audio_reset(p);
            p->audio_reset_pending = 0;
            last_serial = serial;
        }
        avcodec_send_packet(p->actx, &n->pkt);
        av_packet_unref(&n->pkt);
        av_free(n);
        for (;;) {
            int r = avcodec_receive_frame(p->actx, fr);
            if (r == 0) {
                audio_out(p, fr, serial);
                av_frame_unref(fr);
            } else {
                break;
            }
        }
    }
    av_frame_free(&fr);
    return 0;
}

/* ============================ public API ============================ */

void ff_init(Player *p)
{
    p->lock = sys_mutex_create();
    p->pc_freq = sys_perf_freq();
    p->speed = 1.0;
    p->speed_target = 1.0;
}

double ff_clock(Player *p)
{
    double spd = (p->speed > 0.1) ? p->speed : 1.0;
    if (!p->has_audio || !p->ma_init || p->clock_sys) {
        if (p->paused)
            return p->sys_base;
        double dt = (double)(sys_perf_counter() - p->sys_t0_ticks) /
                    (double)p->pc_freq;
        return p->sys_base + dt * spd;
    }

    uint64_t played = 0;
    sys_mutex_lock(p->audio_lock);
    played = p->frames_played;
    sys_mutex_unlock(p->audio_lock);
    ma_device *dev = (ma_device *)p->ma_dev;
    double hw_lat = (dev && dev->playback.internalSampleRate > 0)
        ? (double)(dev->playback.internalPeriodSizeInFrames * dev->playback.internalPeriods) /
          (double)dev->playback.internalSampleRate : 0.0;
    double raw = p->audio_base + (double)played / (double)p->sample_rate - hw_lat;
    if (raw < p->audio_base) raw = p->audio_base;

    uint64_t now = sys_perf_counter();
    double clk = raw;
    if (p->paused || !p->aclk_valid) {
        p->aclk_est = raw;
        p->aclk_t = now;
        p->aclk_valid = !p->paused;
    } else {
        double dt = (double)(now - p->aclk_t) / (double)p->pc_freq;
        if (dt > 0.25)
            dt = 0.25;
        clk = p->aclk_est + dt * spd;
        double err = raw - clk;
        if (fabs(err) > 0.1)
            clk = raw;
        else
            clk += err * (dt * 10.0 < 1.0 ? dt * 10.0 : 1.0);
        p->aclk_est = clk;
        p->aclk_t = now;
    }
    if (p->dur > 0 && clk > p->dur)
        clk = p->dur;
    return clk;
}

double ff_pos(Player *p)
{
    if (!p->playing)
        return 0;
    double c;
    if (p->seek_req)
        c = p->seek_target;                 /* show where we are going, not */
    else if (p->seek_pending || (p->audio_reset_pending && !p->eof))
        c = p->pend_target;                 /* where the old clock still is */
    else if (p->paused && p->stepped && p->shown_slot >= 0)
        c = p->slot[p->shown_slot].pts;
    else
        c = ff_clock(p);
    if (c < 0)
        c = 0;
    if (p->dur > 0 && c > p->dur)
        c = p->dur;
    return c;
}

static int seek_common(Player *p, double sec, int mode)
{
    if (!p->playing || !p->fmt)
        return -1;
    if (sec < 0)
        sec = 0;
    if (p->dur > 0 && sec > p->dur - 0.05)
        sec = (p->dur > 0.1) ? p->dur - 0.05 : 0;
    p->seek_target = sec;
    p->seek_mode = mode;
    p->seek_wait_t0 = sys_ticks_ms();
    if (p->buffering || p->seek_pending) {
        p->seek_abort = 1;
        if (p->stream_api && p->stream_handle) {
            const PureStreamPlugin *api = (const PureStreamPlugin *)p->stream_api;
            if (api->abort_wait)
                api->abort_wait((PureStreamHandle *)p->stream_handle);
        }
    }
    p->seek_req = 1;
    return 0;
}

int ff_seek(Player *p, double sec)
{
    p->stepped = 0;
    return seek_common(p, sec, 0);
}

/* latest keyframe at or before t, from the container index; -1 = unknown */
static double keyframe_before(const Player *p, double t)
{
    int lo = 0, hi = p->kf_n - 1, r = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (p->kf[mid] <= t + 1e-4) { r = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return (r >= 0) ? p->kf[r] : -1.0;
}

/* Seekbar drag: show the exact frame at t as fast as possible.
 *  1. a frame in the history covers t        -> show it, no decoding at all
 *  2. the decoder is already inside t's GOP  -> keep decoding forward, no restart
 *  3. otherwise                              -> real seek to the previous keyframe
 * Returns 1 when the picture changed right away. */
int ff_scrub(Player *p, double t)
{
    double fd = (p->vfd > 0) ? p->vfd : 0.04;
    int shown = 0, fwd = 0;
    if (!p->playing || !p->fmt)
        return 0;
    if (p->vs < 0) {                    /* audio only: plain seek */
        seek_common(p, t, 0);
        return 0;
    }
    if (p->seek_pending || p->seek_req)
        return 0;
    if (t < 0)
        t = 0;
    if (p->dur > 0 && t > p->dur - 0.05)
        t = (p->dur > 0.1) ? p->dur - 0.05 : 0;
    p->stepped = 0;

    LOCK(p);
    if (p->yh_n > 0) {
        double newest = yh_at(p, 0)->pts, oldest = yh_at(p, p->yh_n - 1)->pts;
        if (t >= oldest - fd * 0.5 && t <= newest + fd * 0.5) {
            int k;
            for (k = 0; k < p->yh_n; k++)
                if (yh_at(p, k)->pts <= t + fd * 0.5)
                    break;
            if (k >= p->yh_n)
                k = p->yh_n - 1;
            if (p->shown_slot == p->view_slot && p->yh_pos == k)
                shown = 0;                      /* already on screen */
            else
                shown = show_hist(p, k);
            UNLOCK(p);
            return shown;
        }
    }
    {
        double newest = (p->yh_n > 0) ? yh_at(p, 0)->pts : -1.0;
        double kfp = keyframe_before(p, t);
        double pos = p->last_vpts;              /* newest frame the decoder produced */
        if (t > newest && !p->video_done) {
            if (kfp >= 0)
                fwd = (pos >= kfp - 1e-4 && t - pos < 1.5);
            else
                fwd = (t - pos < 1.5);
        }
        if (fwd) {
            p->pend_target = t;
            p->pend_mode = 2;                   /* fast scrub preview */
            p->seek_pending = 1;
        }
    }
    UNLOCK(p);
    if (!fwd)
        seek_common(p, t, 2);                   /* instant keyframe preview while dragging */
    return 0;
}

void ff_set_paused(Player *p, int pause)
{
    if (!p->playing || pause == p->paused)
        return;
    if (pause) {
        p->sys_base = ff_clock(p);
        p->paused = 1;
        p->aclk_valid = 0;
    } else {
        p->paused = 0;
        p->aclk_valid = 0;
        if (p->stepped && p->shown_slot >= 0) {
            double pts = p->slot[p->shown_slot].pts;
            ff_seek(p, pts);
        }
        p->stepped = 0;
        p->sys_t0_ticks = sys_perf_counter();
    }
}

void ff_set_volume(Player *p)
{
    (void)p;
}

void ff_set_speed(Player *p, double spd)
{
    if (spd < 0.25) spd = 0.25;
    if (spd > 4.0) spd = 4.0;
    if (fabs(spd - p->speed) < 1e-4)
        return;
    if (p->playing && !p->paused && (!p->has_audio || !p->ma_init || p->clock_sys)) {
        p->sys_base = ff_clock(p);
        p->sys_t0_ticks = sys_perf_counter();
    }
    p->speed = spd;
}

int ff_step_fwd(Player *p)
{
    int ok = 0;
    if (p->seek_pending || p->seek_req)
        return 0;
    LOCK(p);
    fifo_purge_stale(p);
    if (p->yh_pos > 0) {
        ok = show_hist(p, p->yh_pos - 1);
    } else if (p->fifo_n > 0) {
        int s = p->fifo[p->fifo_r];
        if (p->slot[s].serial == p->cur_serial) {
            fifo_pop(p);
            display_slot(p, s);
            ok = 1;
        }
    }
    UNLOCK(p);
    if (ok)
        p->stepped = 1;
    return ok;
}

int ff_step_back(Player *p)
{
    int ok = 0;
    double target = -1.0;
    if (p->seek_pending || p->seek_req)
        return 0;
    LOCK(p);
    if (p->shown_slot >= 0) {
        if (p->yh_pos + 1 < p->yh_n) {
            ok = show_hist(p, p->yh_pos + 1);
        } else {
            /* history used up: jump back to just before the shown frame; the
             * catch-up decode refills the history with the frames before it */
            double pts = p->slot[p->shown_slot].pts;
            double fd = (p->vfd > 0) ? p->vfd : 0.04;
            if (pts > fd * 0.5)
                target = pts - fd * 0.5;
        }
    }
    UNLOCK(p);
    if (target >= 0.0) {
        seek_common(p, target, 1);
        ok = 1;
    }
    if (ok)
        p->stepped = 1;
    return ok;
}

int ff_tick(Player *p)
{
    if (!p->playing)
        return 0;
    int shown_new = 0, cand = -1;
    LOCK(p);
    fifo_purge_stale(p);
    if (p->seek_pending) {
        /* After a seek the decoder starts at the previous keyframe. Catch-up
         * frames are never shown (that looked like a fast-forward): the video
         * thread filed them in the history, the screen keeps the old picture
         * until the frame we are after is ready. */
        if (p->pend_mode == 1) {
            /* step back: everything before the target is in the history, the
             * first frame after it has arrived (or the stream ended) */
            if (p->fifo_n > 0 || p->video_done) {
                if (p->yh_n > 0 && show_hist(p, 0))
                    shown_new = 1;
                p->seek_pending = 0;
            }
        } else {
            /* exact: first frame at/after the target. Frames queued before it
             * (decoder was already running when the target moved forward) go
             * to the history. */
            while (p->fifo_n > 0) {
                int s = p->fifo[p->fifo_r];
                fifo_pop(p);
                if (p->pend_mode != 2 && p->slot[s].pts + 0.04 < p->pend_target) {
                    slot_to_hist(p, s);
                    slot_free(p, s);
                    continue;
                }
                cand = s;
                p->seek_pending = 0;
                break;
            }
            if (p->seek_pending && p->fifo_n == 0 && p->video_done) {
                /* target is past the last frame: show the last one we have */
                if (p->yh_n > 0 && show_hist(p, 0))
                    shown_new = 1;
                p->seek_pending = 0;
            }
        }
    } else if (!p->paused && !(p->audio_reset_pending && !p->eof)) {
        if (p->has_audio && !p->clock_sys && p->vs >= 0 && audio_drained(p)) {
            /* audio ended before the video: keep the clock running */
            p->sys_base = ff_clock(p);
            p->sys_t0_ticks = sys_perf_counter();
            p->clock_sys = 1;
        }
        double clk = ff_clock(p);
        while (p->fifo_n > 0) {
            int s = p->fifo[p->fifo_r];
            if (p->slot[s].pts > clk + 0.012)
                break;
            fifo_pop(p);
            if (cand >= 0) {            /* a newer frame is due too: the     */
                slot_to_hist(p, cand);  /* skipped one still goes to history */
                slot_free(p, cand);
            }
            cand = s;
        }
    }
    if (cand >= 0) {
        display_slot(p, cand);
        shown_new = 1;
    }
    UNLOCK(p);
    return shown_new;
}

int ff_at_end(Player *p)
{
    if (!p->playing)
        return 0;
    if (!p->eof || p->seek_req || p->seek_pending)
        return 0;
    if (!p->video_done || p->fifo_n > 0)
        return 0;
    if (p->has_audio && !audio_drained(p))
        return 0;
    return 1;
}

int ff_eop(Player *p)
{
    if (!p->playing || p->paused)
        return 0;
    return ff_at_end(p);
}

/* ---------------- frame export ---------------- */

int ff_png_from_bgra(const uint8_t *src, int w, int h, int stride,
                     int keep_alpha, uint8_t **out, size_t *outsz)
{
    int ret = -3, y, x, bpp = keep_alpha ? 4 : 3;
    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    AVCodecContext *ec = NULL;
    AVFrame *fr = NULL;
    AVPacket *pkt = NULL;
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_PNG);

    *out = NULL;
    *outsz = 0;
    if (!c)
        return -2;
    ec = avcodec_alloc_context3(c);
    if (!ec)
        return -2;
    ec->width = w;
    ec->height = h;
    ec->pix_fmt = keep_alpha ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB24;
    ec->time_base = (AVRational){ 1, 25 };
    if (avcodec_open2(ec, c, NULL) < 0)
        goto done;
    fr = av_frame_alloc();
    if (!fr)
        goto done;
    fr->format = ec->pix_fmt;
    fr->width = w;
    fr->height = h;
    if (av_frame_get_buffer(fr, 32) < 0)
        goto done;
    for (y = 0; y < h; y++) {
        uint8_t *d = fr->data[0] + (size_t)y * fr->linesize[0];
        const uint8_t *s = src + (size_t)y * stride;
        for (x = 0; x < w; x++) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            if (keep_alpha)
                d[3] = s[3];
            d += bpp;
            s += 4;
        }
    }
    fr->pts = 0;

    pkt = av_packet_alloc();
    if (!pkt)
        goto done;
    avcodec_send_frame(ec, fr);
    avcodec_send_frame(ec, NULL);
    while (avcodec_receive_packet(ec, pkt) == 0) {
        if (len + (size_t)pkt->size > cap) {
            size_t nc = (len + (size_t)pkt->size) * 2;
            uint8_t *nb = (uint8_t *)realloc(buf, nc);
            if (!nb) {
                av_packet_unref(pkt);
                goto done;
            }
            buf = nb;
            cap = nc;
        }
        memcpy(buf + len, pkt->data, (size_t)pkt->size);
        len += (size_t)pkt->size;
        av_packet_unref(pkt);
    }
    if (len > 0) {
        *out = buf;
        *outsz = len;
        buf = NULL;
        ret = 0;
    }
done:
    free(buf);
    av_packet_free(&pkt);
    av_frame_free(&fr);
    avcodec_free_context(&ec);
    return ret;
}

static AVFrame *slot_to_bgra(const AVFrame *yuv)
{
    if (!yuv || !yuv->data[0]) return NULL;
    AVFrame *bgra = av_frame_alloc();
    if (!bgra) return NULL;
    bgra->format = AV_PIX_FMT_BGRA;
    bgra->width = yuv->width;
    bgra->height = yuv->height;
    if (av_frame_get_buffer(bgra, 32) < 0) {
        av_frame_free(&bgra);
        return NULL;
    }
    struct SwsContext *sws = NULL;
    if (convert_bgra(&sws, yuv, bgra) < 0) {
        sws_freeContext(sws);
        av_frame_free(&bgra);
        return NULL;
    }
    sws_freeContext(sws);
    return bgra;
}

int ff_save_frame_png(Player *p, char *out_name, int out_cap)
{
    int ret = -1;
    uint8_t *png = NULL;
    size_t pn = 0;
    if (p->shown_slot < 0 || !p->slot[p->shown_slot].yuv)
        return -1;
    AVFrame *src = slot_to_bgra(p->slot[p->shown_slot].yuv);
    if (!src) return -3;
    int enc = ff_png_from_bgra(src->data[0], src->width, src->height, src->linesize[0],
                               0, &png, &pn);
    av_frame_free(&src);
    if (enc != 0)
        return -3;

    char name[96], full[PATHLEN + 96];
    time_t now = time(NULL);
    struct tm tm_now;
#ifdef _WIN32
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    snprintf(name, sizeof name, "pure_%04d%02d%02d_%02d%02d%02d_%03d.png",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
             (int)(sys_ticks_ms() % 1000));

    const char *home = getenv("USERPROFILE");
    if (!home || !*home) home = getenv("HOME");
    if (home && *home) {
        char dir[PATHLEN];
        size_t hl = strlen(home);
        snprintf(dir, sizeof dir, "%s%sPictures", home,
                 (home[hl - 1] == '/' || home[hl - 1] == '\\') ? "" : "/");
#ifdef _WIN32
        CreateDirectoryA(dir, NULL);
#else
        mkdir(dir, 0755);
#endif
        snprintf(full, sizeof full, "%s/%s", dir, name);
    } else {
        snprintf(full, sizeof full, "./%s", name);
    }
    if (sys_save_file(full, png, pn)) {
        if (out_name && out_cap > 0) {
            strncpy(out_name, name, (size_t)out_cap - 1);
            out_name[out_cap - 1] = 0;
        }
        ret = 0;
    }
    free(png);
    return ret;
}

int ff_copy_frame(Player *p)
{
    if (p->shown_slot < 0 || !p->slot[p->shown_slot].yuv)
        return -1;
    AVFrame *src = slot_to_bgra(p->slot[p->shown_slot].yuv);
    if (!src) return -3;
    int r = plat_clip_image(p, src->data[0], src->width, src->height, src->linesize[0]);
    av_frame_free(&src);
    return r == 0 ? 0 : -3;
}

/* ---------------- open / close ---------------- */

/* decode the attached picture of `st` into p->cover (BGRA, max 2048 px) */
static void load_cover(Player *p, AVStream *st)
{
    const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext *cc = NULL;
    AVFrame *fr = NULL, *out = NULL;
    struct SwsContext *sws = NULL;

    av_frame_free(&p->cover);
    if (!c || st->attached_pic.size <= 0)
        return;
    cc = avcodec_alloc_context3(c);
    fr = av_frame_alloc();
    if (!cc || !fr)
        goto done;
    if (avcodec_parameters_to_context(cc, st->codecpar) < 0 ||
        avcodec_open2(cc, c, NULL) < 0)
        goto done;
    if (avcodec_send_packet(cc, &st->attached_pic) < 0)
        goto done;
    if (avcodec_receive_frame(cc, fr) < 0) {
        avcodec_send_packet(cc, NULL);          /* flush: some decoders hold it */
        if (avcodec_receive_frame(cc, fr) < 0)
            goto done;
    }
    if (fr->width <= 0 || fr->height <= 0)
        goto done;
    {
        int w = fr->width, h = fr->height;
        if (w > 2048 || h > 2048) {
            double sc = 2048.0 / (w > h ? w : h);
            w = (int)(w * sc + 0.5);
            h = (int)(h * sc + 0.5);
            if (w < 1) w = 1;
            if (h < 1) h = 1;
        }
        out = av_frame_alloc();
        if (!out)
            goto done;
        out->format = AV_PIX_FMT_BGRA;
        out->width = w;
        out->height = h;
        if (av_frame_get_buffer(out, 32) < 0)
            goto done;
        if (convert_bgra(&sws, fr, out) < 0)
            goto done;
        p->cover = out;
        out = NULL;
    }
done:
    sws_freeContext(sws);
    av_frame_free(&out);
    av_frame_free(&fr);
    avcodec_free_context(&cc);
}

static int ff_interrupt_cb(void *opaque)
{
    const Player *p = (const Player *)opaque;
    return p && (p->open_cancel || p->quit || p->seek_abort);
}

int ff_open(Player *p, const char *path)
{
    ff_close(p);
    p->quit = 0;

    AVFormatContext *f = avformat_alloc_context();
    if (!f)
        return -1;
    f->flags |= AVFMT_FLAG_GENPTS;
    f->interrupt_callback.callback = ff_interrupt_cb;
    f->interrupt_callback.opaque = p;
    AVDictionary *opts = NULL;
    if (strstr(path, "://")) {
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "reconnect_streamed", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "5", 0);
        av_dict_set(&opts, "rw_timeout", "60000000", 0);
        av_dict_set(&opts, "user_agent", "PurePlayer/2.1.0", 0);
    }
    int open_rc = avformat_open_input(&f, path, NULL, &opts);
    av_dict_free(&opts);
    if (open_rc < 0)
        return -1;
    if (avformat_find_stream_info(f, NULL) < 0) {
        avformat_close_input(&f);
        return -2;
    }
    p->fmt = f;

    /* pick streams: first video (skip attached art), first audio, collect subtitles */
    unsigned i;
    int cs = -1;                        /* attached picture (cover art) stream */
    p->vs = p->as = p->ss = -1;
    p->sub_n = 0;
    p->sub_cur = -1;
    p->sub_q_n = 0;
    for (i = 0; i < f->nb_streams; i++) {
        AVStream *st = f->streams[i];
        AVCodecParameters *par = st->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO &&
            !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) && p->vs < 0)
            p->vs = (int)i;
        else if (par->codec_type == AVMEDIA_TYPE_AUDIO && p->as < 0)
            p->as = (int)i;
        else if (par->codec_type == AVMEDIA_TYPE_SUBTITLE && p->sub_n < SUB_MAX) {
            SubTrack *t = &p->sub_tracks[p->sub_n++];
            AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
            AVDictionaryEntry *tit = av_dict_get(st->metadata, "title", NULL, 0);
            t->stream_idx = (int)i;
            sys_strlcpy(t->lang, (lang && lang->value) ? lang->value : "", sizeof t->lang);
            sys_strlcpy(t->title, (tit && tit->value) ? tit->value : "", sizeof t->title);
        } else if (par->codec_type == AVMEDIA_TYPE_VIDEO &&
                 (st->disposition & AV_DISPOSITION_ATTACHED_PIC) && cs < 0)
            cs = (int)i;
    }

    /* open decoders */
    if (p->vs >= 0) {
        AVStream *st = f->streams[p->vs];
        const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
        if (c) {
            p->vctx = avcodec_alloc_context3(c);
            if (p->vctx) {
                avcodec_parameters_to_context(p->vctx, st->codecpar);
                p->vctx->thread_count = 4;
                if (avcodec_open2(p->vctx, c, NULL) < 0) {
                    avcodec_free_context(&p->vctx);
                }
            }
        }
        if (!p->vctx)
            p->vs = -1;
    }
    if (p->as >= 0) {
        AVStream *st = f->streams[p->as];
        const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
        if (c) {
            p->actx = avcodec_alloc_context3(c);
            if (p->actx) {
                avcodec_parameters_to_context(p->actx, st->codecpar);
                p->actx->thread_count = 0;
                if (avcodec_open2(p->actx, c, NULL) < 0) {
                    avcodec_free_context(&p->actx);
                }
            }
        }
        if (!p->actx)
            p->as = -1;
    }
    if (p->vs < 0 && p->as < 0) {
        avformat_close_input(&p->fmt);
        return -3;
    }
    p->vst = (p->vs >= 0) ? f->streams[p->vs] : NULL;
    p->ast = (p->as >= 0) ? f->streams[p->as] : NULL;
    p->vw = p->vst ? p->vst->codecpar->width : 0;
    p->vh = p->vst ? p->vst->codecpar->height : 0;
    p->kf = NULL;
    p->kf_n = 0;
    if (p->vst) {                       /* keyframe times from the container index */
        int n = avformat_index_get_entries_count(p->vst), k = 0, e;
        if (n > 0 && n < (1 << 20)) {
            p->kf = (double *)av_malloc_array((size_t)n, sizeof(double));
            if (p->kf) {
                for (e = 0; e < n; e++) {
                    const AVIndexEntry *ie = avformat_index_get_entry(p->vst, e);
                    if (ie && (ie->flags & AVINDEX_KEYFRAME))
                        p->kf[k++] = (double)ie->timestamp * av_q2d(p->vst->time_base);
                }
                p->kf_n = k;
            }
        }
    }
    p->vdar = (p->vh > 0) ? (double)p->vw / (double)p->vh : 0.0;
    p->vfd = 0.04;
    if (p->vst) {
        AVRational sar = av_guess_sample_aspect_ratio(f, p->vst, NULL);
        AVRational fr = av_guess_frame_rate(f, p->vst, NULL);
        if (sar.num > 0 && sar.den > 0 && p->vh > 0)
            p->vdar = (double)p->vw * sar.num / ((double)p->vh * sar.den);
        if (fr.num > 0 && fr.den > 0)
            p->vfd = (double)fr.den / (double)fr.num;
    }

    /* duration */
    p->dur = (f->duration > 0) ? (double)f->duration / (double)AV_TIME_BASE : 0;
    sys_strlcpy(p->cur_open_path, path, sizeof p->cur_open_path);
    p->media_title[0] = 0;
    {
        AVDictionaryEntry *te = av_dict_get(f->metadata, "title", NULL, 0);
        if (!te && p->vst) te = av_dict_get(p->vst->metadata, "title", NULL, 0);
        if (!te && p->ast) te = av_dict_get(p->ast->metadata, "title", NULL, 0);
        if (te && te->value) {
            const char *s = te->value;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
            sys_strlcpy(p->media_title, s, sizeof p->media_title);
            size_t l = strlen(p->media_title);
            while (l > 0 && (p->media_title[l - 1] == ' ' || p->media_title[l - 1] == '\t' ||
                             p->media_title[l - 1] == '\r' || p->media_title[l - 1] == '\n'))
                p->media_title[--l] = 0;
        }
    }
    if (p->dur <= 0 && p->vst && p->vst->duration > 0)
        p->dur = p->vst->duration * av_q2d(p->vst->time_base);

    /* audio: resampler to stereo s16 + SDL audio stream */
    p->has_audio = 0;
    if (p->as >= 0) {
        if (p->actx->sample_rate <= 0)
            p->actx->sample_rate = 44100;
        if (p->actx->ch_layout.nb_channels == 0)
            av_channel_layout_default(&p->actx->ch_layout, 2);
        AVChannelLayout out;
        av_channel_layout_default(&out, 2);
        int rate = p->actx->sample_rate;
        if (rate < 8000 || rate > 384000)
            rate = 44100;
        DBG("in: %d Hz %dch fmt=%d -> out: %d Hz stereo S16\n",
            p->actx->sample_rate, (int)p->actx->ch_layout.nb_channels,
            (int)p->actx->sample_fmt, rate);
        if (swr_alloc_set_opts2(&p->swr, &out, AV_SAMPLE_FMT_S16, rate,
                                &p->actx->ch_layout, p->actx->sample_fmt,
                                p->actx->sample_rate, 0, NULL) == 0) {
            swr_init(p->swr);
            p->audio_lock = sys_mutex_create();
            p->sample_rate = rate;
            p->aq_max = (rate * 4 * 5) / 10;
            p->ring_cap = rate * 4;
            p->ring = (uint8_t *)calloc(1, (size_t)p->ring_cap);
            p->ring_r = p->ring_w = p->ring_used = 0;
            p->aubuf_cap = 65536;
            p->aubuf = av_mallocz((size_t)p->aubuf_cap);
            ma_device *dev = (ma_device *)calloc(1, sizeof(ma_device));
            if (p->audio_lock && p->ring && p->aubuf && dev) {
                ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
                cfg.playback.format   = ma_format_s16;
                cfg.playback.channels = 2;
                cfg.sampleRate        = (ma_uint32)rate;
                cfg.dataCallback      = ma_data_cb;
                cfg.pUserData         = p;
                cfg.performanceProfile = ma_performance_profile_low_latency;
                if (ma_device_init(NULL, &cfg, dev) == MA_SUCCESS) {
                    p->ma_dev = dev;
                    p->ma_init = 1;
                    p->has_audio = 1;
                } else {
                    free(dev);
                }
            } else {
                free(dev);
            }
        } else {
            DBG("swr_alloc_set_opts2 FAILED\n");
        }
        DBG("has_audio=%d ma_init=%d\n", p->has_audio, p->ma_init);
        if (!p->has_audio) {
            swr_free(&p->swr);
            avcodec_free_context(&p->actx);
            p->as = -1;
            p->ast = NULL;
        }
    }
    if (p->vs < 0 && p->as < 0) {
        avformat_close_input(&p->fmt);
        return -3;
    }

    /* audio file with embedded cover art: decode it once for the main screen */
    if (p->vs < 0 && cs >= 0)
        load_cover(p, f->streams[cs]);

    /* state */
    p->serial_gen = 1;
    p->cur_serial = 1;
    pktq_init(&p->pqv);
    pktq_init(&p->pqa);
    p->slot_n = 0;
    p->fifo_n = p->fifo_r = 0;
    p->yh_cap = 0;
    p->yh_n = p->yh_head = p->yh_pos = 0;
    p->view_slot = -1;
    p->shown_slot = -1;
    p->eof = 0;
    p->video_done = (p->vs < 0) ? 1 : 0;
    p->audio_done = 0;
    p->seek_req = 0;
    p->seek_pending = 0;
    p->buffering = 0;
    p->seek_abort = 0;
    p->seek_wait_t0 = 0;
    p->audio_base = 0;
    p->audio_started = 0;
    p->audio_reset_pending = 0;
    p->audio_target = 0;
    p->aclk_valid = 0;
    p->pend_slot = -1;
    p->stepped = 0;
    p->seek_mode = p->pend_mode = 0;
    p->clock_sys = 0;
    p->pend_target = 0;
    p->frames_written = 0;
    p->frames_played = 0;
    p->last_vpts = 0;
    p->sys_base = 0;
    p->sys_t0_ticks = sys_perf_counter();
    p->paused = 0;
    p->quit = 0;

    /* threads: demux, video, audio */
    p->th[0] = sys_thread_create(demux_thread, p);
    if (p->vs >= 0)
        p->th[1] = sys_thread_create(video_thread, p);
    if (p->has_audio)
        p->th[2] = sys_thread_create(audio_thread, p);

    p->playing = 1;
    ff_set_volume(p);
    if (p->ma_init && p->ma_dev)
        ma_device_start((ma_device *)p->ma_dev);
    p->media_gen++;
    return 0;
}

void ff_close(Player *p)
{
    int i;
    if (!p->fmt)
        return;
    p->quit = 1;
    for (i = 0; i < 3; i++) {
        if (p->th[i]) {
            sys_thread_join(p->th[i]);
            p->th[i] = NULL;
        }
    }
    if (p->ma_init && p->ma_dev) {
        ma_device_uninit((ma_device *)p->ma_dev);
        free(p->ma_dev);
        p->ma_dev = NULL;
        p->ma_init = 0;
    }
    free(p->ring);
    p->ring = NULL;
    p->ring_cap = p->ring_r = p->ring_w = p->ring_used = 0;
    if (p->audio_lock) {
        sys_mutex_destroy(p->audio_lock);
        p->audio_lock = NULL;
    }
    av_freep(&p->aubuf);
    p->aubuf_cap = 0;
    p->has_audio = 0;
    swr_free(&p->swr);
    sws_freeContext(p->sws_yuv);
    p->sws_yuv = NULL;
    for (i = 0; i < SLOT_MAX; i++) {
        av_frame_free(&p->slot[i].bgra);
        av_frame_free(&p->slot[i].yuv);
        p->slot[i].state = 0;
    }
    av_frame_free(&p->cover);
    yh_clear(p);
    
    av_freep(&p->kf);
    p->kf_n = 0;
    p->view_slot = -1;
    p->slot_n = 0;
    LOCK(p);
    pktq_flush(&p->pqv, 1);
    pktq_flush(&p->pqa, 1);
    UNLOCK(p);
    avcodec_free_context(&p->vctx);
    avcodec_free_context(&p->actx);
    avcodec_free_context(&p->sctx);
    avformat_close_input(&p->fmt);
    p->vs = p->as = p->ss = -1;
    p->sub_n = 0;
    p->sub_cur = -1;
    p->sub_q_n = 0;
    p->vst = p->ast = NULL;
    p->playing = 0;
    p->shown_slot = -1;
    p->pend_slot = -1;
    p->stepped = 0;
    p->vw = p->vh = 0;
    p->dur = 0;
    p->cur_open_path[0] = 0;
    p->media_title[0] = 0;
    p->eof = 0;
    p->speed = 1.0;
    p->speed_target = 1.0;
    p->video_done = p->audio_done = 0;
    p->seek_req = 0;
    p->seek_pending = 0;
    p->buffering = 0;
    p->seek_abort = 0;
    p->seek_wait_t0 = 0;
    p->paused = 0;
    p->quit = 0;
}

void ff_shutdown(Player *p)
{
    ff_close(p);
    if (p->pl) {
        free(p->pl);
        p->pl = NULL;
    }
    p->pl_n = p->pl_cap = 0;
}

void ff_select_sub(Player *p, int idx)
{
    AVCodecContext *old_ctx = NULL;
    if (!p->playing || !p->fmt || p->sub_n <= 0)
        return;
    if (idx < -1) idx = -1;
    if (idx >= p->sub_n) idx = p->sub_n - 1;
    LOCK(p);
    old_ctx = p->sctx;
    p->sctx = NULL;
    p->ss = -1;
    p->sub_q_n = 0;
    p->sub_cur = idx;
    if (p->sub_cur >= 0) {
        int si = p->sub_tracks[p->sub_cur].stream_idx;
        AVStream *st = p->fmt->streams[si];
        const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
        if (c) {
            AVCodecContext *sc = avcodec_alloc_context3(c);
            if (sc) {
                avcodec_parameters_to_context(sc, st->codecpar);
                if (avcodec_open2(sc, c, NULL) == 0) {
                    p->sctx = sc;
                    p->ss = si;
                } else {
                    avcodec_free_context(&sc);
                }
            }
        }
    }
    UNLOCK(p);
    if (old_ctx)
        avcodec_free_context(&old_ctx);
}

void ff_cycle_sub(Player *p)
{
    if (!p->playing || !p->fmt || p->sub_n <= 0)
        return;
    int next = p->sub_cur + 1;
    if (next >= p->sub_n)
        next = -1;
    ff_select_sub(p, next);
}

void ff_get_sub(Player *p, char *out, int cap)
{
    int i, keep = 0, pos = 0;
    if (!out || cap <= 0)
        return;
    out[0] = 0;
    if (!p->playing || p->sub_cur < 0)
        return;
    double now = ff_pos(p);
    LOCK(p);
    for (i = 0; i < p->sub_q_n; i++) {
        SubEnt *e = &p->sub_q[i];
        if (e->end < now - 10.0)
            continue;
        if (keep != i)
            p->sub_q[keep] = *e;
        keep++;
        if (now >= e->start && now < e->end && pos < cap - 2) {
            int seen = 0;
            for (int k = 0; k < keep - 1; k++) {
                if (now >= p->sub_q[k].start && now < p->sub_q[k].end &&
                    strcmp(p->sub_q[k].text, e->text) == 0) {
                    seen = 1;
                    break;
                }
            }
            if (seen) continue;
            if (pos > 0)
                out[pos++] = '\n';
            int n = snprintf(out + pos, (size_t)(cap - pos), "%s", e->text);
            if (n > 0)
                pos += (pos + n < cap) ? n : cap - 1 - pos;
        }
    }
    p->sub_q_n = keep;
    UNLOCK(p);
}
