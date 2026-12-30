/*
 *  Hamlib rigctld - the guard: refused commands and modes, a limit on
 *  transmissions, and a radio that is never left keyed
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

#include "hamlib/config.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "cache.h"
#include "misc.h"
#include "rigctld_guard.h"

#define WATCH_INTERVAL_MS   200
#define RETRY_INTERVAL_MS   1000
/* rigctld itself tries for about four seconds to open a rig that failed;
 * after that only a new client's command would. */
#define REOPEN_INTERVAL_MS  5000
#define TRIES_AT_END        3
/* So many I/O errors in a row, and the link itself is taken to be dead: the
 * rig still counts as open, but only a new open reaches the radio again. */
#define ERRORS_TO_REOPEN    2

enum guard_class
{
    GUARD_REFUSED,
    GUARD_PASSED,
    GUARD_MODE_CHECKED      /* Passed, but for the modes of --refuse-modes */
};

struct guard_command
{
    const char *name;
    enum guard_class class;
};

/* Every command of rigctl_parse.c by its long name. A command that is not
 * here is refused; tests/rigctld-guard.sh fails for one, so that a command
 * new in rigctl_parse.c gets its class on purpose. */
static const struct guard_command guard_commands[] =
{
    /* Setting what a control program sets */
    { "set_freq",               GUARD_PASSED },
    { "set_mode",               GUARD_MODE_CHECKED },
    { "set_split_freq",         GUARD_PASSED },
    { "set_split_mode",         GUARD_MODE_CHECKED },
    { "set_split_freq_mode",    GUARD_MODE_CHECKED },
    { "set_split_vfo",          GUARD_PASSED },     /* not with MEM */
    { "set_vfo",                GUARD_PASSED },     /* not MEM */
    { "set_ptt",                GUARD_PASSED },
    { "set_rit",                GUARD_PASSED },
    { "set_xit",                GUARD_PASSED },
    { "set_ts",                 GUARD_PASSED },
    { "set_level",              GUARD_PASSED },
    { "set_func",               GUARD_PASSED },
    { "set_parm",               GUARD_PASSED },
    { "set_ant",                GUARD_PASSED },
    { "set_rptr_shift",         GUARD_PASSED },
    { "set_rptr_offs",          GUARD_PASSED },
    { "set_ctcss_tone",         GUARD_PASSED },
    { "set_dcs_code",           GUARD_PASSED },
    { "set_ctcss_sql",          GUARD_PASSED },
    { "set_dcs_sql",            GUARD_PASSED },
    { "set_powerstat",          GUARD_PASSED },
    { "set_lock_mode",          GUARD_PASSED },
    { "set_vfo_opt",            GUARD_PASSED },

    /* Only reading */
    { "get_freq",               GUARD_PASSED },
    { "get_mode",               GUARD_PASSED },
    { "get_split_freq",         GUARD_PASSED },
    { "get_split_mode",         GUARD_PASSED },
    { "get_split_freq_mode",    GUARD_PASSED },
    { "get_split_vfo",          GUARD_PASSED },
    { "get_ts",                 GUARD_PASSED },
    { "get_level",              GUARD_PASSED },
    { "get_func",               GUARD_PASSED },
    { "get_parm",               GUARD_PASSED },
    { "get_trn",                GUARD_PASSED },
    { "get_rptr_shift",         GUARD_PASSED },
    { "get_rptr_offs",          GUARD_PASSED },
    { "get_ctcss_tone",         GUARD_PASSED },
    { "get_dcs_code",           GUARD_PASSED },
    { "get_ctcss_sql",          GUARD_PASSED },
    { "get_dcs_sql",            GUARD_PASSED },
    { "get_vfo",                GUARD_PASSED },
    { "get_ptt",                GUARD_PASSED },
    { "get_mem",                GUARD_PASSED },
    { "get_info",               GUARD_PASSED },
    { "get_rit",                GUARD_PASSED },
    { "get_xit",                GUARD_PASSED },
    { "get_ant",                GUARD_PASSED },
    { "get_powerstat",          GUARD_PASSED },
    { "recv_dtmf",              GUARD_PASSED },
    { "get_dcd",                GUARD_PASSED },
    { "get_twiddle",            GUARD_PASSED },
    { "get_cache",              GUARD_PASSED },
    { "power2mW",               GUARD_PASSED },
    { "mW2power",               GUARD_PASSED },
    { "dump_caps",              GUARD_PASSED },
    { "dump_conf",              GUARD_PASSED },
    { "dump_state",             GUARD_PASSED },
    { "chk_vfo",                GUARD_PASSED },
    { "get_vfo_info",           GUARD_PASSED },
    { "get_rig_info",           GUARD_PASSED },
    { "get_vfo_list",           GUARD_PASSED },
    { "get_modes",              GUARD_PASSED },
    { "get_clock",              GUARD_PASSED },
    { "get_separator",          GUARD_PASSED },
    { "get_lock_mode",          GUARD_PASSED },
    { "get_mode_bandwidths",    GUARD_PASSED },
    { "hamlib_version",         GUARD_PASSED },
    { "get_gpio",               GUARD_PASSED },
    { "get_conf",               GUARD_PASSED },

    /* The client about itself */
    { "client_version",         GUARD_PASSED },
    { "password",               GUARD_PASSED },

    /* Streams */
    { "stream_caps",            GUARD_PASSED },
    { "stream_open",            GUARD_PASSED },
    { "stream_close",           GUARD_PASSED },
    { "stream_status",          GUARD_PASSED },
    { "stream_pause",           GUARD_PASSED },
    { "stream_resume",          GUARD_PASSED },
    { "stream_mute",            GUARD_PASSED },
    { "stream_unmute",          GUARD_PASSED },
    { "stream_metadata_read",   GUARD_PASSED },
    { "stream_drain",           GUARD_PASSED },
    { "stream_list",            GUARD_PASSED },

    /* Raw: nobody can say what these do */
    { "send_cmd",               GUARD_REFUSED },
    { "send_cmd_rx",            GUARD_REFUSED },
    { "send_raw",               GUARD_REFUSED },

    /* Memories and channels hold a mode of their own. get_channel recalls
     * the channel to read it. */
    { "set_mem",                GUARD_REFUSED },
    { "set_bank",               GUARD_REFUSED },
    { "set_channel",            GUARD_REFUSED },
    { "get_channel",            GUARD_REFUSED },
    { "vfo_op",                 GUARD_REFUSED },
    { "scan",                   GUARD_REFUSED },

    /* Sending without the PTT. wait_morse holds the rig lock while it
     * waits. */
    { "send_morse",             GUARD_REFUSED },
    { "stop_morse",             GUARD_REFUSED },
    { "wait_morse",             GUARD_REFUSED },
    { "send_voice_mem",         GUARD_REFUSED },
    { "stop_voice_mem",         GUARD_REFUSED },
    { "send_dtmf",              GUARD_REFUSED },
    { "test",                   GUARD_REFUSED },
    { "set_gpio",               GUARD_REFUSED },

    /* The radio's and the daemon's own set-up */
    { "reset",                  GUARD_REFUSED },
    { "set_conf",               GUARD_REFUSED },
    { "set_trn",                GUARD_REFUSED },
    { "uplink",                 GUARD_REFUSED },
    { "set_twiddle",            GUARD_REFUSED },
    { "set_cache",              GUARD_REFUSED },
    { "set_clock",              GUARD_REFUSED },
    { "set_separator",          GUARD_REFUSED },
    { "pause",                  GUARD_REFUSED },
    { "halt",                   GUARD_REFUSED },
};

#define GUARD_COMMAND_COUNT (sizeof(guard_commands) / sizeof(guard_commands[0]))

/* The options: written before any thread runs, only read afterwards */
static int guard_enabled;
static rmode_t refused_modes;
static int max_tx_s;

/* Connections that have keyed the radio and not released it. With more than
 * fit here, the end of any connection unkeys. */
#define MAX_KEYERS 32

static struct
{
    pthread_mutex_t mutex;      /* Guards what follows, up to the thread */
    int keyers[MAX_KEYERS];
    int keyer_count;
    int keyers_overflow;
    int timing;                 /* A transmission is running since ... */
    struct timespec keyed_since;
    int seen_off;               /* In receive since it was last keyed */
    unsigned int keyings;       /* Counts what may have keyed the radio */
    int unkey_wanted;           /* Until rig_set_ptt() has done it */
    const char *unkey_reason;
    struct timespec next_try;
    int io_errors;              /* Of the unkeying, since the last open */

    /* The watch thread */
    HAMLIB_ATOMIC int running;
    pthread_t thread;
    RIG *rig;
    void (*lock)(int);
    int (*reopen)(RIG *);
} guard = { .mutex = PTHREAD_MUTEX_INITIALIZER, .seen_off = 1 };


/* --- The options --- */

void rigctld_guard_enable(void)
{
    guard_enabled = 1;
}


int rigctld_guard_refuse_modes(const char *list)
{
    const char *p = list;

    do
    {
        char name[32];
        size_t length = strcspn(p, ",");
        rmode_t mode;

        if (length == 0 || length >= sizeof(name))
        {
            return -RIG_EINVAL;
        }

        memcpy(name, p, length);
        name[length] = '\0';
        mode = rig_parse_mode(name);

        if (mode == RIG_MODE_NONE)
        {
            return -RIG_EINVAL;
        }

        refused_modes |= mode;
        p += length;
    }
    while (*p++ == ',');

    return RIG_OK;
}


int rigctld_guard_set_max_tx(const char *text)
{
    char *end;
    long value;

    errno = 0;
    value = strtol(text, &end, 10);

    if (end == text || *end != '\0' || errno != 0
            || value < 0 || value > RIGCTLD_GUARD_MAX_TX_LIMIT)
    {
        return -RIG_EINVAL;
    }

    max_tx_s = (int)value;
    return RIG_OK;
}


/* Is it this program's job to unkey the radio? */
static int guard_unkeys(void)
{
    return guard_enabled || max_tx_s > 0;
}


/* --- The check --- */

static const char *class_name(enum guard_class class)
{
    switch (class)
    {
    case GUARD_PASSED:
        return "passed";

    case GUARD_MODE_CHECKED:
        return "mode-checked";

    default:
        return "refused";
    }
}


void rigctld_guard_list(FILE *fout)
{
    for (size_t i = 0; i < GUARD_COMMAND_COUNT; i++)
    {
        fprintf(fout, "%s %s\n", guard_commands[i].name,
                class_name(guard_commands[i].class));
    }
}


static enum guard_class guard_classify(const char *command)
{
    for (size_t i = 0; i < GUARD_COMMAND_COUNT; i++)
    {
        if (!strcmp(command, guard_commands[i].name))
        {
            return guard_commands[i].class;
        }
    }

    return GUARD_REFUSED;
}


/* Only a mode Hamlib knows by this name passes. The handlers take any other
 * text as "the mode the radio is in" and may send that one again. */
static int mode_allowed(const char *name)
{
    rmode_t mode;

    if (!name || !strcmp(name, "?"))
    {
        return 1;       /* No mode given, or the list of modes asked for */
    }

    mode = rig_parse_mode(name);
    return mode != RIG_MODE_NONE && !(mode & refused_modes);
}


static int guard_refuse(const char *command, const char *reason)
{
    rig_debug(RIG_DEBUG_WARN, "rigctld guard: %s refused: %s\n", command,
              reason);
    return -RIG_ERJCTED;
}


int rigctld_guard_check(const char *command, vfo_t vfo, const char *arg1,
                        const char *arg2, const char *arg3)
{
    (void)arg3;     /* No command has anything to check there */

    if (refused_modes)
    {
        const char *mode = NULL;

        if (!strcmp(command, "set_mode") || !strcmp(command, "set_split_mode"))
        {
            mode = arg1;
        }
        else if (!strcmp(command, "set_split_freq_mode"))
        {
            mode = arg2;
        }

        if (!mode_allowed(mode))
        {
            return guard_refuse(command, "mode refused or unknown");
        }
    }

    if (!guard_enabled)
    {
        return RIG_OK;
    }

    if (guard_classify(command) == GUARD_REFUSED)
    {
        return guard_refuse(command, "not a command for clients");
    }

    /* A memory brings its own mode with it */
    if (vfo == RIG_VFO_MEM
            || (!strcmp(command, "set_vfo") && arg1
                && rig_parse_vfo(arg1) == RIG_VFO_MEM)
            || (!strcmp(command, "set_split_vfo") && arg2
                && rig_parse_vfo(arg2) == RIG_VFO_MEM))
    {
        return guard_refuse(command, "memories are not for clients");
    }

    return RIG_OK;
}


/* --- Who keyed the radio --- */

static void time_now(struct timespec *now)
{
    clock_gettime(CLOCK_MONOTONIC, now);
}


static long ms_since(const struct timespec *then, const struct timespec *now)
{
    return (long)(now->tv_sec - then->tv_sec) * 1000
           + (now->tv_nsec - then->tv_nsec) / 1000000;
}


/* The library's own record of the PTT: no CAT traffic, and rig_set_ptt()
 * keeps it whoever called it, so it also has a keying by a stream. It has a
 * lock of its own and lives as long as the handle, also while the rig is
 * closed. */
static int cached_ptt_on(RIG *rig)
{
    ptt_t ptt;
    int cache_ms, timeout_ms;

    rig_get_cache_ptt(rig, &ptt, &cache_ms, &timeout_ms);
    return ptt != RIG_PTT_OFF;
}


/* These four with guard.mutex held */

static void want_unkey(const char *reason)
{
    if (!guard.unkey_wanted)
    {
        guard.unkey_wanted = 1;
        guard.unkey_reason = reason;
        time_now(&guard.next_try);
    }
}


static void set_released(void)
{
    guard.keyer_count = 0;
    guard.keyers_overflow = 0;
    guard.timing = 0;
    guard.seen_off = 1;
    guard.unkey_wanted = 0;
    guard.io_errors = 0;
}


static int is_keyer(int client_id)
{
    for (int i = 0; i < guard.keyer_count; i++)
    {
        if (guard.keyers[i] == client_id)
        {
            return 1;
        }
    }

    return guard.keyers_overflow;
}


static void add_keyer(int client_id)
{
    if (is_keyer(client_id))
    {
        return;
    }

    if (guard.keyer_count < MAX_KEYERS)
    {
        guard.keyers[guard.keyer_count++] = client_id;
    }
    else
    {
        guard.keyers_overflow = 1;
    }
}


/* The library's answer for a rig without a PTT, but also a driver's for a
 * radio that says "not now" */
static int no_ptt_error(int retcode)
{
    return retcode == -RIG_ENIMPL || retcode == -RIG_ENAVAIL;
}


unsigned int rigctld_guard_ptt_mark(void)
{
    unsigned int mark;

    pthread_mutex_lock(&guard.mutex);
    mark = guard.keyings;
    pthread_mutex_unlock(&guard.mutex);
    return mark;
}


void rigctld_guard_note_ptt(RIG *rig, int client_id, int ptt, int retcode,
                            int by_metadata, unsigned int mark)
{
    int on;

    /* The set_ptt command refuses any other value before the rig sees it */
    if (!guard_unkeys()
            || (ptt != RIG_PTT_OFF && ptt != RIG_PTT_ON
                && ptt != RIG_PTT_ON_MIC && ptt != RIG_PTT_ON_DATA))
    {
        return;
    }

    /* A stream sends its metadata again and again, and the library applies
     * only what changed: what counts is what the PTT is now. */
    on = cached_ptt_on(rig);
    pthread_mutex_lock(&guard.mutex);

    /* Not a keying that worked and is over: a stream that repeats its "on"
     * after an unkey sends nothing, and would keep that unkey owed for ever. */
    if (ptt != RIG_PTT_OFF && (retcode != RIG_OK || on))
    {
        guard.keyings++;
    }

    if (retcode != RIG_OK)
    {
        /* A keying that failed may have keyed the radio all the same: the
         * command was written, and what came back was a timeout or "busy".
         * The cache does not know of it. Only these two errors may also mean
         * that there is no PTT to set; then one try has to do. */
        if (ptt != RIG_PTT_OFF && !no_ptt_error(retcode))
        {
            add_keyer(client_id);
        }

        /* A release that failed has left the radio keyed */
        if (ptt != RIG_PTT_OFF || !RIG_IS_SOFT_ERRCODE(retcode)
                || on || guard.keyer_count > 0)
        {
            want_unkey("setting the PTT failed");
        }
    }
    else if (ptt != RIG_PTT_OFF && on)
    {
        if (guard.seen_off || !guard.timing)
        {
            guard.timing = 1;
            guard.seen_off = 0;
            time_now(&guard.keyed_since);
        }

        add_keyer(client_id);
    }
    else if (ptt == RIG_PTT_OFF && !on && mark == guard.keyings
             && !(by_metadata && guard.unkey_wanted))
    {
        /* Metadata that repeats the last "off" that worked is not sent to
         * the radio, so its RIG_OK does not settle an unkey that is owed. */
        set_released();
    }

    pthread_mutex_unlock(&guard.mutex);
}


/* One try to unkey, with the rig lock held. Nonzero when it is done. A rig
 * that is closed is left alone; the wish stays. */
static int try_unkey(RIG *rig)
{
    const char *reason;
    unsigned int mark;
    int wanted, retcode, on;

    pthread_mutex_lock(&guard.mutex);
    mark = guard.keyings;
    wanted = guard.unkey_wanted;
    reason = guard.unkey_reason;
    pthread_mutex_unlock(&guard.mutex);

    if (!wanted)
    {
        return 1;       /* Released by a client in the meantime */
    }

    if (!STATE(rig)->comm_state)
    {
        pthread_mutex_lock(&guard.mutex);
        guard.io_errors = 0;
        pthread_mutex_unlock(&guard.mutex);
        return 0;
    }

    retcode = rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF);
    on = cached_ptt_on(rig);
    pthread_mutex_lock(&guard.mutex);
    guard.io_errors = retcode == RIG_OK || RIG_IS_SOFT_ERRCODE(retcode)
                      ? 0 : guard.io_errors + 1;

    /* Only RIG_OK says that it is done; or there is no PTT to set and
     * nothing says that the radio was ever keyed. */
    if (retcode == RIG_OK
            || (no_ptt_error(retcode) && !on && guard.keyer_count == 0))
    {
        /* A feeder thread does not wait for the rig lock. If one has keyed
         * meanwhile, this may have come before it: once more, at once. */
        if (mark == guard.keyings)
        {
            set_released();
        }
    }
    else
    {
        time_now(&guard.next_try);
        guard.next_try.tv_sec += RETRY_INTERVAL_MS / 1000;
    }

    wanted = guard.unkey_wanted;
    pthread_mutex_unlock(&guard.mutex);

    rig_debug(wanted ? RIG_DEBUG_ERR : RIG_DEBUG_WARN,
              "rigctld guard: PTT set off (%s): %s\n", reason,
              rigerror2(retcode));
    return !wanted;
}


void rigctld_guard_client_gone(RIG *rig, int client_id, int owned_tx)
{
    int unkey;

    if (!guard_enabled)
    {
        return;
    }

    owned_tx = owned_tx && cached_ptt_on(rig);
    pthread_mutex_lock(&guard.mutex);
    unkey = owned_tx || is_keyer(client_id);

    if (unkey)
    {
        want_unkey("the client that keyed is gone");
    }

    pthread_mutex_unlock(&guard.mutex);

    if (unkey)
    {
        try_unkey(rig);     /* The watch thread tries again if this fails */
    }
}


void rigctld_guard_stream_silent(RIG *rig)
{
    if (!guard_enabled || !cached_ptt_on(rig))
    {
        return;
    }

    pthread_mutex_lock(&guard.mutex);
    want_unkey("the transmit stream is silent");
    pthread_mutex_unlock(&guard.mutex);
}


void rigctld_guard_stream_failed(RIG *rig)
{
    if (!guard_unkeys() || !cached_ptt_on(rig))
    {
        return;
    }

    pthread_mutex_lock(&guard.mutex);
    want_unkey("the transmit stream has failed");
    pthread_mutex_unlock(&guard.mutex);
}


static int unkey_owed(void)
{
    int owed;

    pthread_mutex_lock(&guard.mutex);
    owed = guard.unkey_wanted;
    pthread_mutex_unlock(&guard.mutex);
    return owed;
}


static int guard_link_dead(int errors)
{
    int dead;

    pthread_mutex_lock(&guard.mutex);
    dead = guard.io_errors >= errors;
    pthread_mutex_unlock(&guard.mutex);
    return dead;
}


/* With the rig lock held */
static int guard_reopen(RIG *rig)
{
    int retcode;

    rig_debug(RIG_DEBUG_WARN, "rigctld guard: opening the rig again to unkey it\n");
    retcode = guard.reopen(rig);
    pthread_mutex_lock(&guard.mutex);
    guard.io_errors = 0;
    pthread_mutex_unlock(&guard.mutex);

    if (retcode != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "rigctld guard: rig_open: %s\n",
                  rigerror2(retcode));
    }

    return retcode;
}


void rigctld_guard_before_close(RIG *rig, int last)
{
    int on, tries;

    if (!guard_unkeys())
    {
        return;
    }

    on = cached_ptt_on(rig);
    pthread_mutex_lock(&guard.mutex);

    if (on || guard.keyer_count > 0)
    {
        want_unkey("the rig is being closed");
    }

    pthread_mutex_unlock(&guard.mutex);

    for (tries = last ? TRIES_AT_END : 1; tries > 0; tries--)
    {
        if (try_unkey(rig))
        {
            return;
        }

        if (tries > 1)
        {
            hl_usleep(RETRY_INTERVAL_MS * 1000);

            if (guard.reopen && (!STATE(rig)->comm_state || guard_link_dead(1)))
            {
                guard_reopen(rig);
            }
        }
    }

    rig_debug(RIG_DEBUG_ERR, "rigctld guard: closing a rig that may be keyed\n");
}


/* --- The watch thread --- */

static void *guard_watch(void *arg)
{
    RIG *rig = guard.rig;
    struct timespec now, open_seen;

    (void)arg;
    time_now(&open_seen);

    while (guard.running)
    {
        int on, due;

        hl_usleep(WATCH_INTERVAL_MS * 1000);
        on = cached_ptt_on(rig);
        time_now(&now);
        pthread_mutex_lock(&guard.mutex);

        if (on)
        {
            /* Also a keying that no client of this program did */
            if (!guard.timing)
            {
                guard.timing = 1;
                guard.keyed_since = now;
            }

            guard.seen_off = 0;
        }
        else
        {
            guard.seen_off = 1;

            /* A client that has not released the PTT still counts */
            if (guard.keyer_count == 0)
            {
                guard.timing = 0;
            }
        }

        if (guard.timing && max_tx_s > 0
                && ms_since(&guard.keyed_since, &now) >= max_tx_s * 1000L)
        {
            want_unkey("the limit of --max-tx");
        }

        due = guard.unkey_wanted && ms_since(&guard.next_try, &now) >= 0;
        pthread_mutex_unlock(&guard.mutex);

        if (!due)
        {
            open_seen = now;
            continue;
        }

        guard.lock(1);

        /* A client may have released the PTT while this waited for the lock */
        if (!unkey_owed())
        {
            guard.lock(0);
            open_seen = now;
            continue;
        }

        /* When a client's command ends in an I/O error, rigctld closes the
         * rig and opens it again. If that has failed for good, nobody else
         * would before the next client, and the radio may be keyed. If it is
         * the guard that meets the error, there is no such client at all. */
        if (STATE(rig)->comm_state)
        {
            open_seen = now;

            if (guard_link_dead(ERRORS_TO_REOPEN))
            {
                guard_reopen(rig);
            }
        }
        else if (ms_since(&open_seen, &now) >= REOPEN_INTERVAL_MS)
        {
            guard_reopen(rig);
            time_now(&open_seen);
        }

        try_unkey(rig);
        guard.lock(0);
    }

    return NULL;
}


int rigctld_guard_start(RIG *rig, void (*lock)(int), int (*reopen)(RIG *))
{
    if (!guard_unkeys())
    {
        return RIG_OK;
    }

    guard.rig = rig;
    guard.lock = lock;
    guard.reopen = reopen;
    guard.running = 1;

    if (pthread_create(&guard.thread, NULL, guard_watch, NULL) != 0)
    {
        guard.running = 0;
        return -RIG_EINTERNAL;
    }

    return RIG_OK;
}


void rigctld_guard_stop(void)
{
    if (guard.running)
    {
        guard.running = 0;
        pthread_join(guard.thread, NULL);
    }
}
