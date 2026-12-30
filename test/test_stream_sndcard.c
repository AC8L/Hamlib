/*
 *  Hamlib sound card stream source tests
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

/* Tests for the sound card stream source: when it takes over, what it
 * publishes, and its threads against ALSA's null device. No sound hardware is
 * needed. Without ALSA in the build only the first test remains. */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#ifdef HAVE_ALSA
#  include <dlfcn.h>            /* RTLD_NEXT: config.h defines _GNU_SOURCE */
#  include <alsa/asoundlib.h>
#endif

#include "acutest.h"
#include "test_debug.h"
#include <hamlib/rig.h>
#include "hamlib/rig_state.h"
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "misc.h"
#include "stream.h"
#include "stream_sndcard.h"


/* Sets a token only when the build has it, as an application would. */
static void set_name(RIG *rig, const char *token, const char *name)
{
    hamlib_token_t t = rig_token_lookup(rig, token);

#ifdef HAVE_ALSA
    TEST_ASSERT_(t != RIG_CONF_END, "token %s exists", token);
#else
    TEST_CHECK_(t == RIG_CONF_END, "token %s does not exist", token);
#endif

    if (t != RIG_CONF_END)
    {
        TEST_CHECK(rig_set_conf(rig, t, name) == RIG_OK);
    }
}


static RIG *open_rig(rig_model_t model, const char *capture,
                     const char *playback)
{
    RIG *rig = rig_init(model);
    TEST_ASSERT(rig != NULL);

    if (capture)
    {
        set_name(rig, "stream_sndcard_capture", capture);
    }

    if (playback)
    {
        set_name(rig, "stream_sndcard_playback", playback);
    }

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    return rig;
}


static void close_rig(RIG *rig)
{
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}


/* A model with streams of its own keeps them; a model without streams gets
 * none unless a name is set. */
static void test_not_installed_without_names(void)
{
    RIG *rig = open_rig(RIG_MODEL_DUMMY, NULL, NULL);
    int own = rig_stream_caps_count(rig);
    TEST_CHECK(own > 0);
    close_rig(rig);

    rig = open_rig(RIG_MODEL_DUMMY, "null", "null");
    TEST_CHECK(rig_stream_caps_count(rig) == own);
    TEST_CHECK(stream_ops_for(rig)->stream_open == rig->caps->stream_open);
    close_rig(rig);

    rig = open_rig(RIG_MODEL_DUMMY_NOVFO, NULL, NULL);
    TEST_CHECK(rig_stream_caps_count(rig) == 0);
    TEST_CHECK(stream_ops_for(rig)->stream_open == NULL);
    TEST_CHECK(stream_sndcard_install(rig) == RIG_OK);
    TEST_CHECK(rig_stream_caps_count(rig) == 0);
    close_rig(rig);
}


#ifdef HAVE_ALSA

/* ------------------------------------------------------------------ */
/* Device faults. The library's calls of these snd_pcm_ functions come */
/* here, because the program's symbols go before a shared library's.   */
/* ------------------------------------------------------------------ */

static _Atomic int fault_capture;       /* Error to return, once */
static _Atomic int fault_playback;
static _Atomic int fault_stays;         /* ... or from then on */

/* A system suspend of the playback device, with its buffer full. As with a
 * sound card in that state, the available frames can still be asked for; a
 * wait returns at once with the error, and only a resume or a prepare ends
 * it. */
static _Atomic int suspended;

snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t *pcm)
{
    static snd_pcm_sframes_t (*real)(snd_pcm_t *);
    _Atomic int *fault = snd_pcm_stream(pcm) == SND_PCM_STREAM_CAPTURE
                         ? &fault_capture : &fault_playback;
    int err = fault_stays ? *fault : atomic_exchange(fault, 0);

    if (suspended && fault == &fault_playback)
    {
        return 0;               /* A full device */
    }

    if (err)
    {
        return err;
    }

    if (!real)
    {
        *(void **)&real = dlsym(RTLD_NEXT, "snd_pcm_avail_update");
    }

    return real(pcm);
}


static _Atomic int resume_again;        /* -EAGAIN this many times first */
static _Atomic int resume_result;
static _Atomic int resumes;
static _Atomic int prepares;

snd_pcm_state_t snd_pcm_state(snd_pcm_t *pcm)
{
    static snd_pcm_state_t (*real)(snd_pcm_t *);

    if (suspended && snd_pcm_stream(pcm) == SND_PCM_STREAM_PLAYBACK)
    {
        return SND_PCM_STATE_SUSPENDED;
    }

    if (!real)
    {
        *(void **)&real = dlsym(RTLD_NEXT, "snd_pcm_state");
    }

    return real(pcm);
}


int snd_pcm_wait(snd_pcm_t *pcm, int timeout)
{
    static int (*real)(snd_pcm_t *, int);

    if (suspended && snd_pcm_stream(pcm) == SND_PCM_STREAM_PLAYBACK)
    {
        return -ESTRPIPE;
    }

    if (!real)
    {
        *(void **)&real = dlsym(RTLD_NEXT, "snd_pcm_wait");
    }

    return real(pcm, timeout);
}


snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer,
                                 snd_pcm_uframes_t size)
{
    static snd_pcm_sframes_t (*real)(snd_pcm_t *, const void *,
                                     snd_pcm_uframes_t);

    if (suspended)
    {
        return -ESTRPIPE;
    }

    if (!real)
    {
        *(void **)&real = dlsym(RTLD_NEXT, "snd_pcm_writei");
    }

    return real(pcm, buffer, size);
}


int snd_pcm_resume(snd_pcm_t *pcm)
{
    (void)pcm;
    resumes++;

    if (resume_again > 0)
    {
        resume_again--;
        return -EAGAIN;
    }

    if (resume_result == 0)
    {
        suspended = 0;
    }

    return resume_result;
}


int snd_pcm_prepare(snd_pcm_t *pcm)
{
    static int (*real)(snd_pcm_t *);

    if (snd_pcm_stream(pcm) == SND_PCM_STREAM_PLAYBACK)
    {
        prepares++;
        suspended = 0;
    }

    if (!real)
    {
        *(void **)&real = dlsym(RTLD_NEXT, "snd_pcm_prepare");
    }

    return real(pcm);
}


/* The software parameters given to the last device that was opened */
static snd_pcm_uframes_t sw_boundary, sw_silence_size, sw_silence_threshold;
static snd_pcm_uframes_t sw_start, sw_stop;

int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *params)
{
    static int (*real)(snd_pcm_t *, snd_pcm_sw_params_t *);

    snd_pcm_sw_params_get_boundary(params, &sw_boundary);
    snd_pcm_sw_params_get_silence_size(params, &sw_silence_size);
    snd_pcm_sw_params_get_silence_threshold(params, &sw_silence_threshold);
    snd_pcm_sw_params_get_start_threshold(params, &sw_start);
    snd_pcm_sw_params_get_stop_threshold(params, &sw_stop);

    if (!real)
    {
        *(void **)&real = dlsym(RTLD_NEXT, "snd_pcm_sw_params");
    }

    return real(pcm, params);
}


static int open_stream(RIG *rig, rig_stream_type_t type,
                       rig_stream_format_t format, int channels,
                       rig_stream_t **stream)
{
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = type;
    config->format = format;
    config->sample_rate = 48000;
    config->channels = channels;
    *stream = NULL;
    int ret = rig_stream_open(rig, config, stream);
    rig_stream_config_free(config);
    return ret;
}


static int open_native(RIG *rig, rig_stream_type_t type, rig_stream_t **stream)
{
    return open_stream(rig, type, RIG_STREAM_FORMAT_PCM_S16, 1, stream);
}


static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}


static void check_entry(const struct rig_stream_caps *e, rig_stream_type_t type)
{
    TEST_ASSERT(e != NULL);
    TEST_CHECK(e->type == type);
#ifndef HAVE_SAMPLERATE
    TEST_CHECK(e->sample_rates[0] == 48000);
    TEST_CHECK(e->sample_rates[1] == 0);
#endif
    TEST_CHECK(e->channels[0] == 1);
    TEST_CHECK((e->formats & RIG_STREAM_FORMAT_PCM_S16) != 0);
    TEST_CHECK(e->native_formats == RIG_STREAM_FORMAT_PCM_S16);
    TEST_CHECK(e->native_sample_rates[0] == 48000);
    TEST_CHECK(e->native_sample_rates[1] == 0);
    TEST_CHECK(e->native_channels[0] == 1);
    TEST_CHECK(e->native_channels[1] == 0);
    TEST_CHECK(e->max_streams == 1);
    TEST_CHECK(e->caps_flags == 0);
    TEST_CHECK(e->tx_schedule_horizon_ms == 0);
}


static void test_installed_for_model_without_streams(void)
{
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", "null");
    TEST_ASSERT(rig_stream_caps_count(rig) == 2);
    check_entry(rig_stream_caps_at(rig, 0), RIG_STREAM_TYPE_AUDIO_RX);
    check_entry(rig_stream_caps_at(rig, 1), RIG_STREAM_TYPE_AUDIO_TX);
    /* The model's shared description is not written to. */
    TEST_CHECK(rig->caps->stream_caps == NULL);
    TEST_CHECK(rig->caps->stream_open == NULL);
    close_rig(rig);

    rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", NULL);
    TEST_ASSERT(rig_stream_caps_count(rig) == 1);
    check_entry(rig_stream_caps_at(rig, 0), RIG_STREAM_TYPE_AUDIO_RX);
    rig_stream_t *stream;
    TEST_CHECK(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &stream)
               == -RIG_EINVAL);
    close_rig(rig);

    rig = open_rig(RIG_MODEL_DUMMY_NOVFO, NULL, "null");
    TEST_ASSERT(rig_stream_caps_count(rig) == 1);
    check_entry(rig_stream_caps_at(rig, 0), RIG_STREAM_TYPE_AUDIO_TX);
    close_rig(rig);
}


static void test_names_are_fixed_at_open(void)
{
    rig_stream_t *stream;
    char value[256];

    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", "null");
    set_name(rig, "stream_sndcard_capture", "no_such_pcm");
    set_name(rig, "stream_sndcard_playback", "");
    TEST_CHECK(rig_get_conf2(rig, rig_token_lookup(rig,
                             "stream_sndcard_capture"), value, sizeof(value)) == RIG_OK);
    TEST_CHECK(strcmp(value, "no_such_pcm") == 0);
    TEST_CHECK(rig_stream_caps_count(rig) == 2);
    TEST_CHECK(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    /* The next rig_open() reads them again. */
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_stream_caps_count(rig) == 1);
    TEST_CHECK(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream)
               == -RIG_ENAVAIL);
    close_rig(rig);
}


static void test_name_length(void)
{
    char name[129];
    char value[256];
    RIG *rig = rig_init(RIG_MODEL_DUMMY_NOVFO);
    TEST_ASSERT(rig != NULL);
    hamlib_token_t t = rig_token_lookup(rig, "stream_sndcard_playback");

    memset(name, 'x', 128);
    name[128] = '\0';
    TEST_CHECK(rig_set_conf(rig, t, name) == -RIG_EINVAL);
    name[127] = '\0';
    TEST_CHECK(rig_set_conf(rig, t, name) == RIG_OK);
    TEST_CHECK(rig_get_conf2(rig, t, value, sizeof(value)) == RIG_OK);
    TEST_CHECK(strcmp(value, name) == 0);
    rig_cleanup(rig);
}


/* A device that cannot be opened is a soft error, so that rigctld keeps the
 * radio, and leaves nothing behind that would refuse the next open. */
static void test_missing_device_is_a_soft_error(void)
{
    rig_stream_t *stream;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "no_such_pcm", "no_such_pcm");

    TEST_CHECK(RIG_IS_SOFT_ERRCODE(-RIG_ENAVAIL));

    for (int i = 0; i < 3; i++)
    {
        TEST_CHECK(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream)
                   == -RIG_ENAVAIL);
        TEST_CHECK(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &stream)
                   == -RIG_ENAVAIL);
    }

    freq_t freq;
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_CURR, &freq) == RIG_OK);
    close_rig(rig);
}


/* Reads for ms milliseconds; returns the frames read and the drop flags. */
static size_t read_for(RIG *rig, rig_stream_t *stream, size_t frame_bytes,
                       int ms, uint8_t *flags)
{
    static unsigned char buf[8192];
    size_t total = 0;
    int64_t end = now_ms() + ms;

    while (now_ms() < end)
    {
        struct rig_stream_read_info info;
        size_t got = 0;
        int ret = rig_stream_read(rig, stream, buf, 480 * frame_bytes, &got,
                                  200, &info);

        if (ret != RIG_OK)
        {
            break;
        }

        TEST_CHECK(info.time_valid);
        TEST_CHECK(info.time_source == RIG_STREAM_TIME_SRC_HOST);
        total += got / frame_bytes;

        if (flags)
        {
            *flags |= info.drop_flags;
        }
    }

    return total;
}


static void check_no_loss(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_stats stats;
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK_(stats.overruns == 0, "overruns %u", stats.overruns);
    TEST_CHECK_(stats.gaps == 0, "gaps %u", stats.gaps);
}


/* The null device gives audio without end at once; it is held to real time. */
static void test_capture_runs_at_real_time(void)
{
    rig_stream_t *stream;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", "null");
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);

    size_t frames = read_for(rig, stream, 2, 1000, NULL);
    TEST_CHECK_(frames > 40000 && frames < 56000, "%zu frames in 1 s", frames);
    check_no_loss(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    /* Converted by the frontend: stereo float */
    TEST_ASSERT(open_stream(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_F32, 2, &stream) == RIG_OK);
    frames = read_for(rig, stream, 8, 500, NULL);
    TEST_CHECK_(frames > 18000 && frames < 30000, "%zu frames in 0.5 s",
                frames);
    check_no_loss(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


static void test_capture_pause(void)
{
    rig_stream_t *stream;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", NULL);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    read_for(rig, stream, 2, 100, NULL);

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    hl_usleep(100 * 1000);
    uint64_t before = rig_stream_get_samples_written(stream);
    hl_usleep(200 * 1000);
    TEST_CHECK(rig_stream_get_samples_written(stream) == before);

    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
    TEST_CHECK(read_for(rig, stream, 2, 300, NULL) > 9600);
    TEST_CHECK(rig_stream_get_samples_written(stream) > before);
    check_no_loss(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


static void test_capture_overrun_is_accounted(void)
{
    rig_stream_t *stream;
    struct rig_stream_stats stats;
    uint8_t flags = 0;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", NULL);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    read_for(rig, stream, 2, 100, NULL);

    fault_capture = -EPIPE;

    /* The reads up to the lost audio, then the first one behind it */
    struct rig_stream_time_anchor anchor;
    struct rig_stream_read_info info;
    int16_t audio[480];
    size_t n;
    uint64_t lost_index = 0;
    int lost_seen = 0, next_seen = 0;

    for (int i = 0; i < 100 && !next_seen; i++)
    {
        TEST_ASSERT(rig_stream_read(rig, stream, audio, sizeof(audio), &n, 200,
                                    &info) == RIG_OK);
        flags |= info.drop_flags;

        if (!lost_seen && (info.drop_flags & RIG_STREAM_DROP_OVERRUN))
        {
            lost_seen = 1;
            lost_index = info.sample_index;
            TEST_CHECK(info.time_flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY);
            TEST_CHECK(info.time_flags & RIG_STREAM_TIME_FLAG_DISC_OVERRUN);
        }

        /* The source's own mark: the newest anchor stands where the audio
         * goes on, and the read that begins there or behind it has its flag.
         * The source fills the gap first and marks it then, so for a moment
         * the newest anchor is still the one before the loss. */
        if (lost_seen
                && rig_stream_get_time_anchor(stream, &anchor) == RIG_OK
                && anchor.sample_index > lost_index
                && info.sample_index >= anchor.sample_index)
        {
            next_seen = 1;
            TEST_CHECK(anchor.sample_index > 0);
            TEST_CHECK(anchor.flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY);
            TEST_CHECK(info.drop_flags == 0);
            TEST_CHECK(info.time_flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY);
        }
    }

    TEST_CHECK(lost_seen && next_seen);
    TEST_CHECK((flags & RIG_STREAM_DROP_OVERRUN) != 0);
    TEST_CHECK((flags & RIG_STREAM_DROP_CONCEALED) != 0);
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK_(stats.overruns == 1, "overruns %u", stats.overruns);
    TEST_CHECK(stats.gaps == 0);
    TEST_CHECK_(stats.concealed_samples_overrun > 0
                && stats.concealed_samples_overrun < 9600, "%llu samples",
                (unsigned long long)stats.concealed_samples_overrun);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* A USB radio that is unplugged ends its streams; closing them and opening
 * them again works. */
static void test_device_gone_fails_the_stream(void)
{
    static const int16_t audio[480];
    rig_stream_t *rx, *tx;
    struct rig_stream_stats stats;
    size_t n = 0;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", "null");
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    fault_stays = 1;
    fault_capture = fault_playback = -ENODEV;
    hl_usleep(300 * 1000);

    static unsigned char buf[65536];
    int ret = RIG_OK;

    for (int i = 0; i < 100 && ret == RIG_OK; i++)
    {
        ret = rig_stream_read(rig, rx, buf, sizeof(buf), &n, 200, NULL);
    }

    TEST_CHECK_(ret == -RIG_EIO, "read returns %d", ret);
    TEST_CHECK(rig_stream_write(rig, tx, audio, sizeof(audio), &n, 200, NULL)
               == -RIG_EIO);
    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason != RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);

    fault_stays = 0;
    fault_capture = fault_playback = 0;
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_CHECK(read_for(rig, rx, 2, 200, NULL) > 0);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    close_rig(rig);
}


static void write_audio(RIG *rig, rig_stream_t *tx, int blocks)
{
    static const int16_t audio[480];

    for (int i = 0; i < blocks; i++)
    {
        size_t n = 0;
        TEST_CHECK(rig_stream_write(rig, tx, audio, sizeof(audio), &n, 1000,
                                    NULL) == RIG_OK);
        TEST_CHECK(n == sizeof(audio));
    }
}


static void test_playback_drain(void)
{
    rig_stream_t *tx;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, NULL, "null");
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 500) == RIG_OK);

    write_audio(rig, tx, 20);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);

    /* Nothing is taken in a pause. */
    TEST_CHECK(rig_stream_pause(rig, tx) == RIG_OK);
    hl_usleep(50 * 1000);
    write_audio(rig, tx, 1);
    TEST_CHECK(rig_stream_drain(rig, tx, 100) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_stream_resume(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


static void test_playback_underrun_once(void)
{
    rig_stream_t *tx;
    struct rig_stream_write_status status;
    struct rig_stream_stats stats;
    size_t n;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, NULL, "null");
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    /* Audio was due: one event for the episode, however long it lasts */
    write_audio(rig, tx, 5);
    hl_usleep(100 * 1000);
    fault_playback = -EPIPE;
    TEST_ASSERT(rig_stream_wait_write_status(rig, tx, &status, 1000) == RIG_OK);
    TEST_CHECK(status.event == RIG_STREAM_WRITE_EVENT_UNDERRUN);
    TEST_CHECK_(status.sample_index == 5 * 480, "at %llu",
                (unsigned long long)status.sample_index);
    fault_playback = -EPIPE;
    TEST_CHECK(rig_stream_wait_write_status(rig, tx, &status, 400)
               == -RIG_ETIMEOUT);

    /* The end of a marked burst is not an underrun. */
    const struct rig_stream_write_info end =
    { .flags = RIG_STREAM_TIME_FLAG_EOB };
    write_audio(rig, tx, 5);
    TEST_CHECK(rig_stream_write(rig, tx, "", 0, &n, 100, &end) == RIG_OK);
    hl_usleep(200 * 1000);
    fault_playback = -EPIPE;
    TEST_CHECK(rig_stream_wait_write_status(rig, tx, &status, 400)
               == -RIG_ETIMEOUT);

    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK_(stats.underruns == 1, "underruns %u", stats.underruns);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* When it runs dry, a sound card plays silence and not its buffer again. The
 * null device plays nothing that could be looked at, so this checks what the
 * device is asked for. It still stops when it is dry, which is how an
 * underrun is seen, and still starts at half a buffer. */
static void test_playback_runs_dry_silently(void)
{
    rig_stream_t *stream;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", "null");

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &stream) == RIG_OK);
    TEST_CHECK(sw_boundary > 0);
    TEST_CHECK_(sw_silence_size == sw_boundary, "silence size %lu",
                (unsigned long)sw_silence_size);
    TEST_CHECK(sw_silence_threshold == 0);
    TEST_CHECK_(sw_start == 8 * 480 / 2, "start %lu", (unsigned long)sw_start);
    TEST_CHECK_(sw_stop == 8 * 480, "stop %lu", (unsigned long)sw_stop);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    /* There is nothing to play into a capture device. */
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    TEST_CHECK(sw_silence_size == 0);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* After a system suspend the device goes on: by a resume where it can, which
 * may take several tries, else from a prepare. */
static void test_playback_suspended(void)
{
    static const struct { int again, result, prepared; } cases[] =
    {
        { 0, 0, 0 }, { 3, 0, 0 }, { 0, -ENOSYS, 1 }, { 1000000, 0, 1 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        rig_stream_t *tx;
        struct rig_stream_stats stats;
        RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, NULL, "null");
        TEST_CASE_("case %d", (int)i);
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
        /* Too short to start the device at once: it still holds audio, and
         * nothing more is written until it goes on. */
        write_audio(rig, tx, 1);
        hl_usleep(20 * 1000);

        resumes = prepares = 0;
        resume_again = cases[i].again;
        resume_result = cases[i].result;
        suspended = 1;
        int64_t end = now_ms() + 1000;

        while (suspended && now_ms() < end)
        {
            hl_usleep(1000);
        }

        TEST_CHECK_(!suspended, "still suspended after 1 s");
        TEST_CHECK_(resumes > 0, "never resumed");
        TEST_CHECK_(resumes <= 20, "%d resumes", (int)resumes);
        TEST_CHECK_(prepares == cases[i].prepared, "%d prepares",
                    (int)prepares);

        suspended = 0;
        write_audio(rig, tx, 5);
        TEST_CHECK(rig_stream_drain(rig, tx, 1000) == RIG_OK);
        TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
        TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_NONE);
        TEST_CHECK_((int)stats.underruns == cases[i].prepared, "underruns %u",
                    stats.underruns);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        close_rig(rig);
    }
}


/* Streams still open are closed with the rig, and none of it takes long. */
static void test_close_is_prompt(void)
{
    rig_stream_t *rx, *tx;
    RIG *rig = open_rig(RIG_MODEL_DUMMY_NOVFO, "null", "null");

    for (int i = 0; i < 5; i++)
    {
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
        int64_t start = now_ms();
        TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        TEST_CHECK(now_ms() - start < 500);
    }

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    write_audio(rig, tx, 3);
    close_rig(rig);
}

#endif /* HAVE_ALSA */


TEST_LIST =
{
    { "sndcard_not_installed_without_names", test_not_installed_without_names },
#ifdef HAVE_ALSA
    { "sndcard_installed_for_model_without_streams", test_installed_for_model_without_streams },
    { "sndcard_names_are_fixed_at_open", test_names_are_fixed_at_open },
    { "sndcard_name_length", test_name_length },
    { "sndcard_missing_device_is_a_soft_error", test_missing_device_is_a_soft_error },
    { "sndcard_capture_runs_at_real_time", test_capture_runs_at_real_time },
    { "sndcard_capture_pause", test_capture_pause },
    { "sndcard_capture_overrun_is_accounted", test_capture_overrun_is_accounted },
    { "sndcard_device_gone_fails_the_stream", test_device_gone_fails_the_stream },
    { "sndcard_playback_drain", test_playback_drain },
    { "sndcard_playback_underrun_once", test_playback_underrun_once },
    { "sndcard_playback_runs_dry_silently", test_playback_runs_dry_silently },
    { "sndcard_playback_suspended", test_playback_suspended },
    { "sndcard_close_is_prompt", test_close_is_prompt },
#endif
    { NULL, NULL }
};
