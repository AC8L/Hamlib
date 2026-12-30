/*
 *  Hamlib streaming subsystem
 *  Copyright (c) 2026 by Sardar Azari AC8L
 *
 *   This library is free software; you can redistribute it and/or
 *   modify it under the terms of the GNU Lesser General Public
 *   License as published by the Free Software Foundation; either
 *   version 2.1 of the License, or (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public
 *   License along with this library; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* Sound card (ALSA) audio source for rigs whose driver has no streams. */
/* One thread for each open stream moves audio between the PCM device and */
/* the ring buffer; see HAMLIB_STREAMING_SNDCARD.md. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "stream_sndcard.h"

#ifdef HAVE_ALSA

#include "stream.h"
#include "stream_account.h"
#include "stream_convert.h"
#include "stream_proto.h"
#include "stream_time.h"
#include "hamlib/rig_state.h"
#include "misc.h"

#include <alsa/asoundlib.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SNDCARD_RATE              48000
#define SNDCARD_CHANNELS          1
#define SNDCARD_PERIOD_FRAMES     480   /* 10 ms */
#define SNDCARD_CAPTURE_PERIODS   4
#define SNDCARD_PLAYBACK_PERIODS  8

/* Longest wait for the device or the ring, which bounds a close */
#define SNDCARD_WAIT_MS           100
/* Ring wait while the device still holds audio: its end is polled for */
#define SNDCARD_BUSY_WAIT_MS      10
/* Audio too short to start the device by itself is played after this long
 * without more */
#define SNDCARD_START_IDLE_MS     50
/* Pause before asking again when a wait said "ready" and nothing was */
#define SNDCARD_RETRY_MS          2
#define SNDCARD_IDLE_MS           10
/* Tries, SNDCARD_IDLE_MS apart, to resume a device that is not ready yet */
#define SNDCARD_RESUME_TRIES      10

#define NS_PER_MS   1000000LL
#define NS_PER_SEC  1000000000LL


/* The device names as they were at rig_open() */
struct sndcard_names
{
    char capture[sizeof(((struct rig_state *)0)->stream_sndcard_capture)];
    char playback[sizeof(((struct rig_state *)0)->stream_sndcard_playback)];
};


/* Per-stream state, in stream->backend_priv */
struct sndcard_stream
{
    struct rig_stream *stream;
    snd_pcm_t *pcm;
    int rate;                       /* The device's, from backend_config */
    size_t frame_bytes;
    snd_pcm_uframes_t buffer_frames;
    unsigned char *buf;             /* SNDCARD_PERIOD_FRAMES frames */
    pthread_t thread;
    HAMLIB_ATOMIC int running;

    /* Protected by stream->ringbuf.lock */
    int drainers;                   /* Callers inside stream_drain */
    int tx_status;                  /* -RIG_ETIMEOUT while audio taken from
                                     * the ring is not played yet */

    /* The I/O thread's own */
    int stalled;                    /* No audio moved since the last restart */
    uint64_t native_pos;            /* Capture: next sample to deliver */
    uint64_t seen_pos;              /* Capture: samples the device had taken */
    int64_t seen_ns;                /* at this time */
    uint64_t queued;                /* Playback: frames since the last prepare */
    int in_audio;                   /* Playback: running dry is an underrun */
};


/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int64_t mono_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * NS_PER_SEC + ts.tv_nsec;
}


static int64_t frames_to_ns(const struct sndcard_stream *ss, int64_t frames)
{
    return frames * NS_PER_SEC / ss->rate;
}


static void nap_ms(int ms)
{
    hl_usleep((rig_useconds_t)ms * 1000);
}


/* The device stopped by itself (overrun, underrun, system suspend) and can
 * be started again. */
static int pcm_stopped(int err)
{
    return err == -EPIPE || err == -ESTRPIPE;
}


static int pcm_retry(int err)
{
    return err == -EAGAIN || err == -EINTR;
}


/* Frames ready to read or to write, or a negative ALSA error */
static snd_pcm_sframes_t pcm_avail(snd_pcm_t *pcm)
{
    /* Of a device that is gone or suspended, the last count is still
     * reported. */
    switch (snd_pcm_state(pcm))
    {
    case SND_PCM_STATE_DISCONNECTED:
        return -ENODEV;

    case SND_PCM_STATE_SUSPENDED:
        return -ESTRPIPE;

    default:
        return snd_pcm_avail_update(pcm);
    }
}


static int sndcard_stopped(struct sndcard_stream *ss)
{
    struct rig_stream_ringbuf *rb = &ss->stream->ringbuf;

    pthread_mutex_lock(&rb->lock);
    int stopped = !ss->running || rb->closing || rb->failed;
    pthread_mutex_unlock(&rb->lock);
    return stopped;
}


static void sndcard_fail(struct sndcard_stream *ss, const char *what, int err)
{
    rig_debug(RIG_DEBUG_ERR, "%s: %s stream %d: %s: %s\n", __func__,
              stream_type_name(ss->stream->type), ss->stream->id, what,
              snd_strerror(err));
    stream_mark_failed(ss->stream, RIG_COMM_REASON_SOCKET_ERROR);
}


/* Make a stopped device ready again. A device that stops over and over
 * without moving any audio is asked at a bounded rate. */
static int sndcard_prepare(struct sndcard_stream *ss)
{
    if (ss->stalled)
    {
        nap_ms(SNDCARD_IDLE_MS);
    }

    ss->stalled = 1;
    return snd_pcm_prepare(ss->pcm);
}


/* ------------------------------------------------------------------ */
/* Capture                                                             */
/* ------------------------------------------------------------------ */

/* Say when the sample at native_pos was taken: avail frames before now. */
static void capture_anchor(struct sndcard_stream *ss, snd_pcm_sframes_t avail,
                           uint32_t flags)
{
    struct rig_stream_time_anchor anchor;
    int64_t seconds;
    uint64_t picoseconds;

    stream_time_now(&seconds, &picoseconds);
    int64_t ns = stream_time_to_ns(seconds, picoseconds)
                 - frames_to_ns(ss, avail);

    memset(&anchor, 0, sizeof(anchor));
    anchor.sample_index = ss->native_pos;
    stream_time_from_ns(ns, &anchor.seconds, &anchor.picoseconds);
    anchor.source = RIG_STREAM_TIME_SRC_HOST;
    anchor.accuracy = RIG_STREAM_TIME_ACC_MS;
    anchor.flags = flags;
    rig_stream_push_time_anchor(ss->stream, &anchor);
}


static int capture_start(struct sndcard_stream *ss)
{
    int err = sndcard_prepare(ss);

    if (err >= 0)
    {
        err = snd_pcm_start(ss->pcm);
    }

    return err;
}


/* Start again after an overrun and account for what was lost: the audio the
 * device held and everything since, by the clock. */
static int capture_recover(struct sndcard_stream *ss)
{
    int err = capture_start(ss);

    if (err < 0)
    {
        return err;
    }

    int64_t now = mono_ns();
    uint64_t taken = ss->seen_pos
                     + (uint64_t)((now - ss->seen_ns) / 1000 * ss->rate / 1000000);
    uint64_t lost = taken > ss->native_pos ? taken - ss->native_pos : 0;

    rig_debug(RIG_DEBUG_WARN, "%s: stream %d: overrun, %llu samples lost\n",
              __func__, ss->stream->id, (unsigned long long)lost);

    stream_fill_gap(ss->stream, lost, RIG_STREAM_DROP_OVERRUN);
    ss->native_pos += lost;
    ss->seen_pos = ss->native_pos;
    ss->seen_ns = now;
    capture_anchor(ss, 0, RIG_STREAM_TIME_FLAG_DISCONTINUITY);
    return 0;
}


static void *sndcard_capture_thread(void *arg)
{
    struct sndcard_stream *ss = arg;
    struct rig_stream *stream = ss->stream;
    int started = 1;                /* sndcard_open() started the device */
    int ready = 0;                  /* The last wait said there is audio */
    int64_t paced_ns = 0;           /* When the audio read since the last wait
                                     * ends; 0 = none */
    uint64_t anchor_at = 0;

    ss->seen_ns = mono_ns();

    while (!sndcard_stopped(ss))
    {
        if (stream->paused)
        {
            if (started)
            {
                snd_pcm_drop(ss->pcm);
                started = 0;
            }

            nap_ms(SNDCARD_IDLE_MS);
            continue;
        }

        int err;

        if (!started)
        {
            err = capture_start(ss);

            if (err < 0)
            {
                sndcard_fail(ss, "cannot restart", err);
                break;
            }

            /* The index stands still in a pause: nothing was lost. */
            started = 1;
            ready = 0;
            paced_ns = 0;
            ss->seen_pos = ss->native_pos;
            ss->seen_ns = mono_ns();
            capture_anchor(ss, 0, RIG_STREAM_TIME_FLAG_DISCONTINUITY);
            anchor_at = ss->native_pos + (uint64_t)ss->rate / 4;
        }

        snd_pcm_sframes_t avail = pcm_avail(ss->pcm);
        snd_pcm_sframes_t got = avail;

        if (avail >= 0)
        {
            ss->seen_pos = ss->native_pos + (uint64_t)avail;
            ss->seen_ns = mono_ns();

            if (avail < SNDCARD_PERIOD_FRAMES && !ready)
            {
                err = snd_pcm_wait(ss->pcm, SNDCARD_WAIT_MS);
                ready = err > 0;
                paced_ns = 0;

                if (err >= 0)
                {
                    continue;
                }

                got = err;
            }
            else if (avail == 0)
            {
                got = -EAGAIN;
            }
            else
            {
                got = snd_pcm_readi(ss->pcm, ss->buf,
                                    avail < SNDCARD_PERIOD_FRAMES
                                    ? (snd_pcm_uframes_t)avail
                                    : SNDCARD_PERIOD_FRAMES);
            }

            ready = 0;
        }

        if (got == 0 || pcm_retry((int)got))
        {
            nap_ms(SNDCARD_RETRY_MS);
            continue;
        }

        if (got < 0)
        {
            err = (int)got;

            if (pcm_stopped(err))
            {
                err = capture_recover(ss);
            }

            if (err < 0)
            {
                sndcard_fail(ss, "capture failed", err);
                break;
            }

            paced_ns = 0;
            anchor_at = ss->native_pos + (uint64_t)ss->rate / 4;
            continue;
        }

        ss->stalled = 0;

        if (ss->native_pos >= anchor_at)
        {
            capture_anchor(ss, avail, 0);
            anchor_at = ss->native_pos + (uint64_t)ss->rate / 4;
        }

        stream_backend_write(stream, ss->buf, (size_t)got * ss->frame_bytes);
        ss->native_pos += (uint64_t)got;

        /* A sound card sets the pace: once its buffer is read empty, the wait
         * above blocks. ALSA's null and file devices always have audio, so
         * audio read without a wait is held to real time here, with the
         * device's buffer as the allowance a real backlog needs. */
        int64_t now = mono_ns();

        paced_ns = (paced_ns ? paced_ns : now) + frames_to_ns(ss, got);

        int64_t early = paced_ns - now
                        - frames_to_ns(ss, (int64_t)ss->buffer_frames);

        if (early > 0)
        {
            hl_usleep((rig_useconds_t)(early / 1000 + 1));
        }
    }

    return NULL;
}


/* ------------------------------------------------------------------ */
/* Playback                                                            */
/* ------------------------------------------------------------------ */

/* Wait up to timeout_ms for a frame to play. Caller holds ringbuf.lock.
 * stream_tx_wait_locked() with a timeout counts an underrun for each one that
 * expires; here an underrun is the device running dry, counted once. */
static enum stream_tx_wait_result playback_wait_locked(struct sndcard_stream
        *ss, int timeout_ms)
{
    struct rig_stream_ringbuf *rb = &ss->stream->ringbuf;
    enum stream_tx_wait_result result =
        stream_tx_wait_locked(ss->stream, ss->frame_bytes, 0, 0);

    if (result != STREAM_TX_TIMEOUT)
    {
        return result;
    }

    struct timespec ts;
    clock_gettime(rb->use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
    ts.tv_nsec += timeout_ms * NS_PER_MS;

    if (ts.tv_nsec >= NS_PER_SEC)
    {
        ts.tv_sec++;
        ts.tv_nsec -= NS_PER_SEC;
    }

    pthread_cond_timedwait(&rb->data_available, &rb->lock, &ts);
    return stream_tx_wait_locked(ss->stream, ss->frame_bytes, 0, 0);
}


/* Let a suspended device play on with the audio it holds. Returns 0, or a
 * negative ALSA error when it cannot and has to be prepared. */
static int playback_resume(struct sndcard_stream *ss)
{
    int err = snd_pcm_resume(ss->pcm);

    for (int i = 1; i < SNDCARD_RESUME_TRIES && err == -EAGAIN
            && !sndcard_stopped(ss); i++)
    {
        nap_ms(SNDCARD_IDLE_MS);
        err = snd_pcm_resume(ss->pcm);
    }

    return err;
}


/* The device stopped with err: suspended with the system, or run dry. A
 * suspended one is resumed if it can be. Otherwise start afresh, and report
 * an underrun when audio was still due, which is not so at the end of a
 * marked burst, in a drain, a pause or a mute. next_index is the first sample
 * not played. */
static int playback_recover(struct sndcard_stream *ss, int err,
                            uint64_t next_index)
{
    struct rig_stream *stream = ss->stream;

    if (err == -ESTRPIPE && playback_resume(ss) == 0)
    {
        return 0;
    }

    pthread_mutex_lock(&stream->ringbuf.lock);
    int due = ss->in_audio && !ss->drainers && !stream->paused
              && !stream->muted;

    if (due)
    {
        stream->ringbuf.underrun_count++;
    }

    pthread_mutex_unlock(&stream->ringbuf.lock);

    if (due)
    {
        struct rig_stream_write_status ev;

        memset(&ev, 0, sizeof(ev));
        ev.event = RIG_STREAM_WRITE_EVENT_UNDERRUN;
        ev.sample_index = next_index;
        rig_debug(RIG_DEBUG_VERBOSE, "%s: stream %d: underrun at sample %llu\n",
                  __func__, stream->id, (unsigned long long)next_index);
        stream_record_write_status(stream, &ev, 0);
    }

    ss->in_audio = 0;
    ss->queued = 0;
    return sndcard_prepare(ss);
}


/* Take the burst marks that playing has reached. The application keys the
 * radio itself; here a mark only tells that silence is meant. */
static uint64_t playback_marks(struct sndcard_stream *ss)
{
    struct rig_stream_tx_target mark;
    uint64_t next_index = stream_first_readable_index(ss->stream);

    while (rig_stream_pop_tx_target(ss->stream, next_index, &mark))
    {
        if (mark.flags & RIG_STREAM_TIME_FLAG_EOB)
        {
            ss->in_audio = mark.sample_index < next_index;
        }
    }

    return next_index;
}


/* Has the device played all it was given? */
static int playback_empty(struct sndcard_stream *ss)
{
    snd_pcm_sframes_t delay = 0;

    if (ss->queued == 0)
    {
        return 1;
    }

    return snd_pcm_state(ss->pcm) == SND_PCM_STATE_RUNNING
           && snd_pcm_delay(ss->pcm, &delay) == 0 && delay <= 0;
}


/* Give frames from ss->buf to the device. first_index is the first one's
 * position. Returns 0, or a negative ALSA error that ends the stream. */
static int playback_write(struct sndcard_stream *ss, size_t frames,
                          uint64_t first_index)
{
    size_t done = 0;

    while (done < frames && !sndcard_stopped(ss))
    {
        snd_pcm_sframes_t n = snd_pcm_writei(ss->pcm,
                                             ss->buf + done * ss->frame_bytes,
                                             frames - done);

        if (n > 0)
        {
            done += (size_t)n;
            ss->queued += (uint64_t)n;
            ss->stalled = 0;
            continue;
        }

        int err = (int)n;

        if (err == 0 || pcm_retry(err))
        {
            err = snd_pcm_wait(ss->pcm, SNDCARD_WAIT_MS);

            if (err > 0 || pcm_retry(err))
            {
                nap_ms(SNDCARD_RETRY_MS);
                continue;
            }
        }

        if (pcm_stopped(err))
        {
            err = playback_recover(ss, err, first_index + done);
        }

        if (err < 0)
        {
            return err;
        }
    }

    return 0;
}


static void *sndcard_playback_thread(void *arg)
{
    struct sndcard_stream *ss = arg;
    struct rig_stream *stream = ss->stream;
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    int64_t last_audio_ns = 0;

    while (!sndcard_stopped(ss))
    {
        uint64_t next_index = playback_marks(ss);
        snd_pcm_sframes_t avail = pcm_avail(ss->pcm);
        int err = avail < 0 ? (int)avail : 0;

        if (pcm_stopped(err))
        {
            err = playback_recover(ss, err, next_index);
            avail = 0;
        }
        else if (pcm_retry(err))
        {
            err = 0;
            avail = 0;
        }

        if (err < 0)
        {
            sndcard_fail(ss, "playback failed", err);
            break;
        }

        /* Nothing taken from the ring is in hand at this point. */
        int empty = playback_empty(ss);

        if (empty)
        {
            pthread_mutex_lock(&rb->lock);
            ss->tx_status = RIG_OK;
            pthread_mutex_unlock(&rb->lock);
        }

        if (stream->paused)
        {
            /* What the device holds plays out; nothing more is taken. */
            ss->in_audio = 0;
        }

        /* Leave audio in the ring until the device has room for it, so that
         * the writer feels a full device and a close is not held up. */
        if (!empty && avail < SNDCARD_PERIOD_FRAMES && !stream->paused)
        {
            err = snd_pcm_wait(ss->pcm, SNDCARD_WAIT_MS);

            if (err < 0 && !pcm_stopped(err) && !pcm_retry(err))
            {
                sndcard_fail(ss, "playback failed", err);
                break;
            }

            if (err != 0)
            {
                nap_ms(SNDCARD_RETRY_MS);
            }

            continue;
        }

        size_t frames = 0;

        pthread_mutex_lock(&rb->lock);
        enum stream_tx_wait_result result =
            playback_wait_locked(ss, empty ? SNDCARD_WAIT_MS
                                 : SNDCARD_BUSY_WAIT_MS);

        if (result == STREAM_TX_DATA)
        {
            frames = rb->count / ss->frame_bytes;

            if (frames > SNDCARD_PERIOD_FRAMES)
            {
                frames = SNDCARD_PERIOD_FRAMES;
            }

            next_index = stream_first_readable_index_locked(stream);
            stream_ringbuf_consume_locked(rb, ss->buf,
                                          frames * ss->frame_bytes);
            ss->tx_status = -RIG_ETIMEOUT;
        }

        int draining = ss->drainers > 0;
        pthread_mutex_unlock(&rb->lock);

        if (result == STREAM_TX_STOPPED)
        {
            break;
        }

        if (frames > 0)
        {
            err = playback_write(ss, frames, next_index);
            ss->in_audio = 1;
            last_audio_ns = mono_ns();
        }
        else
        {
            if (result == STREAM_TX_PAUSED)
            {
                nap_ms(SNDCARD_IDLE_MS);
            }

            /* The device starts by itself at half a buffer. Less than that
             * with nothing to follow has to be started. */
            if (!empty && snd_pcm_state(ss->pcm) == SND_PCM_STATE_PREPARED
                    && (draining || !ss->in_audio
                        || mono_ns() - last_audio_ns
                        >= SNDCARD_START_IDLE_MS * NS_PER_MS))
            {
                err = snd_pcm_start(ss->pcm);

                if (pcm_stopped(err))
                {
                    err = 0;        /* Seen and handled in the next round */
                }
            }
        }

        if (err < 0)
        {
            sndcard_fail(ss, "playback failed", err);
            break;
        }
    }

    return NULL;
}


/* ------------------------------------------------------------------ */
/* Device setup                                                        */
/* ------------------------------------------------------------------ */

/* Ask the device for exactly the stream's native format, rate and channels;
 * period and buffer as near to ours as it can. Returns 0 or a negative ALSA
 * error, with the step that failed in *what. */
static int sndcard_configure(struct sndcard_stream *ss, const char *name,
                             int is_rx, const char **what)
{
    const struct rig_stream_config *cfg = &ss->stream->backend_config;
    snd_pcm_uframes_t period = SNDCARD_PERIOD_FRAMES;
    snd_pcm_uframes_t buffer = SNDCARD_PERIOD_FRAMES
                               * (is_rx ? SNDCARD_CAPTURE_PERIODS
                                  : SNDCARD_PLAYBACK_PERIODS);
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_uframes_t boundary;
    int err;

    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);

#define TRY(step, call) \
    do { *what = (step); err = (call); if (err < 0) { return err; } } while (0)

    TRY("no configuration", snd_pcm_hw_params_any(ss->pcm, hw));

    /* A plug device converts by itself; a bare one must run at the rate. */
    if (strncmp(name, "hw:", 3) == 0)
    {
        TRY("resampling off",
            snd_pcm_hw_params_set_rate_resample(ss->pcm, hw, 0));
    }

    TRY("access", snd_pcm_hw_params_set_access(ss->pcm, hw,
            SND_PCM_ACCESS_RW_INTERLEAVED));
    TRY("format S16_LE", snd_pcm_hw_params_set_format(ss->pcm, hw,
            SND_PCM_FORMAT_S16_LE));
    TRY("channel count", snd_pcm_hw_params_set_channels(ss->pcm, hw,
            (unsigned int)cfg->channels));
    TRY("sample rate", snd_pcm_hw_params_set_rate(ss->pcm, hw,
            (unsigned int)cfg->sample_rate, 0));
    TRY("period size", snd_pcm_hw_params_set_period_size_near(ss->pcm, hw,
            &period, NULL));
    TRY("buffer size", snd_pcm_hw_params_set_buffer_size_near(ss->pcm, hw,
            &buffer));
    TRY("hardware parameters", snd_pcm_hw_params(ss->pcm, hw));

    ss->buffer_frames = buffer;

    TRY("software parameters", snd_pcm_sw_params_current(ss->pcm, sw));
    TRY("wakeup level", snd_pcm_sw_params_set_avail_min(ss->pcm, sw, period));
    TRY("start level", snd_pcm_sw_params_set_start_threshold(ss->pcm, sw,
            is_rx ? 1 : buffer / 2));

    /* A device that runs dry goes on over its ring until it is stopped, up to
     * a period later. A silence size of the boundary clears what has been
     * played, so that this is silence and not old audio, sent while the radio
     * is still keyed. The device still stops, and reports it. */
    if (!is_rx)
    {
        TRY("boundary", snd_pcm_sw_params_get_boundary(sw, &boundary));
        TRY("silence threshold",
            snd_pcm_sw_params_set_silence_threshold(ss->pcm, sw, 0));
        TRY("silence size",
            snd_pcm_sw_params_set_silence_size(ss->pcm, sw, boundary));
    }

    TRY("software parameters", snd_pcm_sw_params(ss->pcm, sw));

    if (is_rx)
    {
        TRY("start", snd_pcm_start(ss->pcm));
    }

#undef TRY

    rig_debug(RIG_DEBUG_VERBOSE, "%s: %s: period %lu, buffer %lu frames\n",
              __func__, name, (unsigned long)period, (unsigned long)buffer);
    return 0;
}


/* ------------------------------------------------------------------ */
/* Stream callbacks                                                    */
/* ------------------------------------------------------------------ */

static int sndcard_open(RIG *rig, struct rig_stream *stream)
{
    const struct rig_stream_state *state = STATE(rig)->stream_state;
    const struct sndcard_names *names = state->fallback_priv;
    int is_rx = stream_type_is_rx(stream->type);
    const char *name = is_rx ? names->capture : names->playback;
    const char *what = "open";

    rig_debug(RIG_DEBUG_VERBOSE, "%s: type=%s device=%s\n", __func__,
              stream_type_name(stream->type), name);

    struct sndcard_stream *ss = calloc(1, sizeof(*ss));

    if (!ss)
    {
        return -RIG_ENOMEM;
    }

    ss->stream = stream;
    ss->rate = stream->backend_config.sample_rate;
    ss->frame_bytes =
        (size_t)rig_stream_format_sample_size(stream->backend_config.format)
        * (size_t)stream->backend_config.channels;
    ss->buf = malloc(SNDCARD_PERIOD_FRAMES * ss->frame_bytes);

    if (!ss->buf)
    {
        free(ss);
        return -RIG_ENOMEM;
    }

    /* Never wait for a device another program holds: rigctld opens streams
     * under the lock that all its clients' commands need. */
    int err = snd_pcm_open(&ss->pcm, name,
                           is_rx ? SND_PCM_STREAM_CAPTURE
                           : SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);

    if (err < 0)
    {
        ss->pcm = NULL;
    }
    else
    {
        err = sndcard_configure(ss, name, is_rx, &what);
    }

    if (err >= 0)
    {
        what = "thread";
        ss->running = 1;
        err = -pthread_create(&ss->thread, NULL,
                              is_rx ? sndcard_capture_thread
                              : sndcard_playback_thread, ss);
    }

    if (err < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: sound device \"%s\": %s: %s\n",
                  __func__, name, what, snd_strerror(err));

        if (ss->pcm)
        {
            snd_pcm_close(ss->pcm);
        }

        free(ss->buf);
        free(ss);

        /* A soft error: a sound device that is busy or missing says nothing
         * about the radio, which rigctld would otherwise close and reopen. */
        return -RIG_ENAVAIL;
    }

    stream->backend_priv = ss;
    return RIG_OK;
}


static int sndcard_close(RIG *rig, struct rig_stream *stream)
{
    struct sndcard_stream *ss = stream->backend_priv;

    (void)rig;

    if (!ss)
    {
        return RIG_OK;
    }

    /* The threads wait for the device or the ring at most SNDCARD_WAIT_MS. */
    ss->running = 0;
    pthread_join(ss->thread, NULL);

    snd_pcm_drop(ss->pcm);
    int err = snd_pcm_close(ss->pcm);

    if (err < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: stream %d: %s\n", __func__, stream->id,
                  snd_strerror(err));
    }

    stream->backend_priv = NULL;
    free(ss->buf);
    free(ss);
    return RIG_OK;
}


/* Wait until the ring and the device have played everything. */
static int sndcard_drain(RIG *rig, struct rig_stream *stream, int timeout_ms)
{
    struct sndcard_stream *ss = stream->backend_priv;

    (void)rig;

    if (!ss || !stream_type_is_tx(stream->type))
    {
        return stream_drain_ring(stream, timeout_ms, NULL);
    }

    pthread_mutex_lock(&stream->ringbuf.lock);
    ss->drainers++;
    pthread_mutex_unlock(&stream->ringbuf.lock);

    int ret = stream_drain_ring(stream, timeout_ms, &ss->tx_status);

    pthread_mutex_lock(&stream->ringbuf.lock);
    ss->drainers--;
    pthread_mutex_unlock(&stream->ringbuf.lock);
    return ret;
}


/* ------------------------------------------------------------------ */
/* Installation                                                        */
/* ------------------------------------------------------------------ */

static const struct rig_stream_ops sndcard_ops =
{
    .stream_open = sndcard_open,
    .stream_close = sndcard_close,
    .stream_drain = sndcard_drain,
};


static int driver_has_streams(const struct rig_caps *caps,
                              const struct rig_stream_state *state)
{
    return caps->stream_open || caps->stream_close || caps->stream_read
           || caps->stream_write || caps->stream_drain || caps->stream_pause
           || caps->stream_resume || caps->stream_apply_metadata
           || caps->stream_hardware_time
           || (caps->stream_caps && caps->stream_caps[0].formats != 0)
           || state->session_caps;
}


int stream_sndcard_install(RIG *rig)
{
    if (!rig || !rig->caps)
    {
        return -RIG_EINVAL;
    }

    const struct rig_state *rs = STATE(rig);
    struct rig_stream_state *state = rs->stream_state;

    if ((!rs->stream_sndcard_capture[0] && !rs->stream_sndcard_playback[0])
            || !state || state->fallback_ops
            || driver_has_streams(rig->caps, state))
    {
        return RIG_OK;
    }

    struct sndcard_names *names = calloc(1, sizeof(*names));

    if (!names)
    {
        return -RIG_ENOMEM;
    }

    memcpy(names->capture, rs->stream_sndcard_capture, sizeof(names->capture));
    memcpy(names->playback, rs->stream_sndcard_playback,
           sizeof(names->playback));

    struct rig_stream_caps list[2];
    int count = 0;

    memset(list, 0, sizeof(list));

    if (names->capture[0])
    {
        list[count++].type = RIG_STREAM_TYPE_AUDIO_RX;
    }

    if (names->playback[0])
    {
        list[count++].type = RIG_STREAM_TYPE_AUDIO_TX;
    }

    for (int i = 0; i < count; i++)
    {
        list[i].formats = RIG_STREAM_FORMAT_PCM_S16;
        list[i].sample_rates[0] = SNDCARD_RATE;
        list[i].channels[0] = SNDCARD_CHANNELS;
        list[i].max_streams = 1;
    }

    int ret = stream_set_session_caps(rig, list, count);

    if (ret != RIG_OK)
    {
        free(names);
        return ret;
    }

    state->fallback_priv = names;
    state->fallback_ops = &sndcard_ops;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: capture \"%s\", playback \"%s\"\n",
              __func__, names->capture, names->playback);
    return RIG_OK;
}

#endif /* HAVE_ALSA */
