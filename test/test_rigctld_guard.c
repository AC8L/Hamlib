/*
 *  Hamlib rigctld - tests of the guard's record of who keyed the radio
 *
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

/* Orders of events between rigctld's threads that a client cannot force. A
 * transmit stream's feeder thread keys without the rig lock; here its part is
 * played in turn with the others', on one thread. tests/rigctld-guard.sh tests
 * the guard in a running rigctld. */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"
#include "../tests/rigctld_guard.h"
#include <hamlib/rig.h>
#include "../src/cache.h"

#define CLIENT 1
#define STREAM 2

static int offs;                        /* PTT off commands the radio got */
static void (*after_off)(RIG *);        /* Once: the feeder, behind one */

static int on_ptt(RIG *rig, vfo_t vfo, ptt_t ptt, rig_ptr_t arg)
{
    (void)vfo;
    (void)arg;

    if (ptt == RIG_PTT_OFF)
    {
        void (*then)(RIG *) = after_off;

        offs++;
        after_off = NULL;

        if (then)
        {
            then(rig);
        }
    }

    return RIG_OK;
}


static RIG *begin(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    rig_set_ptt_callback(rig, on_ptt, NULL);
    rigctld_guard_enable();
    offs = 0;
    return rig;
}


static void end(RIG *rig)
{
    rig_close(rig);
    rig_cleanup(rig);
}


/* Set the PTT as a client's command does */
static void command(RIG *rig, ptt_t ptt)
{
    unsigned int mark = rigctld_guard_ptt_mark();
    int retcode = rig_set_ptt(rig, RIG_VFO_CURR, ptt);

    TEST_CHECK(retcode == RIG_OK);
    rigctld_guard_note_ptt(rig, CLIENT, ptt, retcode, 0, mark);
}


/* The radio keys, but the driver reports an error; the cache stays off */
static void stream_keys_rejected(RIG *rig)
{
    rigctld_guard_note_ptt(rig, STREAM, RIG_PTT_ON, -RIG_ERJCTED, 1,
                           rigctld_guard_ptt_mark());
}


static void stream_keys_timeout(RIG *rig)
{
    rigctld_guard_note_ptt(rig, STREAM, RIG_PTT_ON, -RIG_ETIMEOUT, 1,
                           rigctld_guard_ptt_mark());
}


static void stream_keys_io_error(RIG *rig)
{
    rigctld_guard_note_ptt(rig, STREAM, RIG_PTT_ON, -RIG_EIO, 1,
                           rigctld_guard_ptt_mark());
}


static void (*const failed_keyings[])(RIG *) =
{
    stream_keys_rejected, stream_keys_timeout, stream_keys_io_error
};


/* What closing the rig finds to do: nonzero if it unkeyed */
static int still_owed(RIG *rig)
{
    int before = offs;

    rigctld_guard_before_close(rig, 0);
    return offs - before;
}


/* A client's release reaches the radio, a stream keys, then the release is
 * noted. */
static void test_release_keeps_a_later_keying(void)
{
    for (int i = 0; i < 3; i++)
    {
        RIG *rig = begin();

        command(rig, RIG_PTT_ON);
        after_off = failed_keyings[i];
        command(rig, RIG_PTT_OFF);
        TEST_CHECK(offs == 1);
        TEST_CHECK_(still_owed(rig) == 1, "keying %d was forgotten", i);
        TEST_CHECK(still_owed(rig) == 0);
        end(rig);
    }
}


/* The same behind the guard's own unkey */
static void test_unkey_keeps_a_later_keying(void)
{
    for (int i = 0; i < 3; i++)
    {
        RIG *rig = begin();

        command(rig, RIG_PTT_ON);
        after_off = failed_keyings[i];
        rigctld_guard_client_gone(rig, CLIENT, 0);
        TEST_CHECK(offs == 1);
        TEST_CHECK_(still_owed(rig) == 1, "keying %d was forgotten", i);
        TEST_CHECK(still_owed(rig) == 0);
        end(rig);
    }
}


/* A stream's "off" that sent nothing, and that saw the PTT off just before a
 * client keyed, does not forget this client. */
static void test_metadata_off_keeps_a_client(void)
{
    RIG *rig = begin();
    unsigned int mark = rigctld_guard_ptt_mark();

    command(rig, RIG_PTT_ON);
    rig_set_cache_ptt(rig, RIG_PTT_OFF);
    rigctld_guard_note_ptt(rig, STREAM, RIG_PTT_OFF, RIG_OK, 1, mark);
    rigctld_guard_client_gone(rig, CLIENT, 0);
    TEST_CHECK_(offs == 1, "the client that keyed was forgotten");
    end(rig);
}


static void stream_repeats_on(RIG *rig)
{
    rigctld_guard_note_ptt(rig, STREAM, RIG_PTT_ON, RIG_OK, 1,
                           rigctld_guard_ptt_mark());
}


/* A stream that repeats its "on" after an unkey sends nothing to the radio.
 * It costs one more unkey, and does not keep it owed for ever. */
static void test_repeated_on_ends(void)
{
    RIG *rig = begin();

    command(rig, RIG_PTT_ON);
    after_off = stream_repeats_on;
    rigctld_guard_client_gone(rig, CLIENT, 0);
    TEST_CHECK(offs == 1);
    after_off = stream_repeats_on;
    TEST_CHECK(still_owed(rig) == 1);
    TEST_CHECK_(still_owed(rig) == 0, "the unkey stays owed");
    end(rig);
}


TEST_LIST =
{
    { "release_keeps_a_later_keying",   test_release_keeps_a_later_keying },
    { "unkey_keeps_a_later_keying",     test_unkey_keeps_a_later_keying },
    { "metadata_off_keeps_a_client",    test_metadata_off_keeps_a_client },
    { "repeated_on_ends",               test_repeated_on_ends },
    { NULL, NULL }
};
