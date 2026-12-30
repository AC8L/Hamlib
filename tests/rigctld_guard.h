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

/* Nothing here does anything until one of the three options of rigctld is
 * given: --guard, --refuse-modes and --max-tx.
 *
 * Locks: "the rig lock" is rigctld's own (mutex_rigctld), under which every
 * command runs. The guard has one mutex of its own, held only for a few
 * assignments; the rig lock is never taken and no rig function called while
 * it is held. */

#ifndef RIGCTLD_GUARD_H
#define RIGCTLD_GUARD_H

#include <stdio.h>
#include "hamlib/rig.h"

#define RIGCTLD_GUARD_MAX_TX_LIMIT 3600     /* seconds */

/* --- The options, before any thread is started --- */

/* --guard */
void rigctld_guard_enable(void);

/* --refuse-modes: names as rig_parse_mode() reads them, separated by commas.
 * -RIG_EINVAL for an empty list or a name Hamlib does not know. */
int rigctld_guard_refuse_modes(const char *list);

/* --max-tx: seconds, 0 for no limit. -RIG_EINVAL if the text is not a whole
 * number from 0 to RIGCTLD_GUARD_MAX_TX_LIMIT. */
int rigctld_guard_set_max_tx(const char *text);

/* Print the class of every command the guard knows: "name class". */
void rigctld_guard_list(FILE *fout);

/* --- The check --- */

/* May this command run? Called once for every command, by its name in the
 * command table, with the VFO it is addressed to and its arguments as the
 * handler gets them (NULL for one that was not given). RIG_OK, or
 * -RIG_ERJCTED: a soft error, for which rigctld does not reopen the rig. */
int rigctld_guard_check(const char *command, vfo_t vfo, const char *arg1,
                        const char *arg2, const char *arg3);

/* --- Who keyed the radio --- */

/* Take this before the PTT is set, for rigctld_guard_note_ptt() after it. A
 * release settles nothing if another thread may have keyed in between. */
unsigned int rigctld_guard_ptt_mark(void);

/* A client has set the PTT, by a command or through a stream's metadata, with
 * this result. After a failure the radio is taken to be keyed: an error, also
 * a soft one, does not say that it is not. The library may answer metadata
 * without a command to the radio; "off" by_metadata does not cancel an unkey. */
void rigctld_guard_note_ptt(RIG *rig, int client_id, int ptt, int retcode,
                            int by_metadata, unsigned int mark);

/* A client's connection has ended and its streams are closed. owned_tx: one
 * of them was a transmit stream. Unkeys the radio if this client had keyed
 * it. The caller holds the rig lock. */
void rigctld_guard_client_gone(RIG *rig, int client_id, int owned_tx);

/* A transmit stream was closed because its client went silent. Does not
 * block and takes no rig lock: a feeder thread calls it. */
void rigctld_guard_stream_silent(RIG *rig);

/* The backend of a transmit stream has failed. As above, no lock is taken. */
void rigctld_guard_stream_failed(RIG *rig);

/* The rig is about to be closed: unkey it while it can still be reached. last:
 * rigctld ends, so nobody tries again later; try harder. The caller holds the
 * rig lock. */
void rigctld_guard_before_close(RIG *rig, int last);

/* --- The watch thread --- */

/* Start it, if an option needs it. lock is rigctld's rig lock. reopen closes
 * the rig and its streams, if it is open, and opens it again; it is called
 * with the lock held and must not call rigctld_guard_before_close(). */
int rigctld_guard_start(RIG *rig, void (*lock)(int), int (*reopen)(RIG *));

/* Stop the watch thread. The caller must not hold the rig lock. */
void rigctld_guard_stop(void);

#endif /* RIGCTLD_GUARD_H */
