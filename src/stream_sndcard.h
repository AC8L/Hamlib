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

#ifndef HAMLIB_STREAM_SNDCARD_H
#define HAMLIB_STREAM_SNDCARD_H

#include <hamlib/rig.h>

#ifdef HAVE_ALSA

/* Serve the rig's audio streams from the sound card named by the
 * stream_sndcard_capture and stream_sndcard_playback conf tokens. rig_open()
 * calls this once the stream state exists. Does nothing and returns RIG_OK
 * when the driver has streams of its own or when neither name is set. The
 * names are copied: a later rig_set_conf() has no effect until the next
 * rig_open(). Opens no device. */
int stream_sndcard_install(RIG *rig);

#else

static inline int stream_sndcard_install(RIG *rig)
{
    (void)rig;
    return RIG_OK;
}

#endif /* HAVE_ALSA */

#endif /* HAMLIB_STREAM_SNDCARD_H */
