# The branch `link705-stream`

This branch is Hamlib's master of 2026-12-30 (commit `5af0fd6b9`) with four
additions. Two of them are pull requests to Hamlib as they stood on
2027-01-01, one is the driver of a third pull request, and one has not been
proposed.

1. **A sound card audio source for the stream interface**, for a radio whose
   driver has no streams of its own. It is Hamlib pull request 2484 at its
   commit `f3cedb0f5`, unchanged: `src/stream_sndcard.c` with a backend for
   ALSA (`src/stream_sndcard_alsa.c`) and one for CoreAudio on macOS
   (`src/stream_sndcard_coreaudio.c`), described in
   `HAMLIB_STREAMING_SNDCARD.md`. A radio that has its audio on a sound card
   (the TX-500MP through an interface, the QRP Labs QMX and QMX+ over USB)
   then offers `AUDIO_RX` and `AUDIO_TX` through `rigctld` like a radio with
   network audio: 48000 Hz, one channel, 16 bit.
2. **`--announce` for `rigctld`, `rotctld` and `ampctld`**: the daemon
   announces itself on the local network by DNS-SD (`_rigctld._tcp`). It is
   Hamlib pull request 2475 at its commit `21e81f7b3`, unchanged:
   `tests/dnssd_announce*.c`, described in the man pages. Off unless the
   option is given. On Linux it is built only where Avahi's client library is
   found (`libavahi-client-dev` on Debian), and `rigctld` then needs
   `libavahi-client.so.3` and `libavahi-common.so.3` to start at all;
   `./configure --without-dnssd` leaves it out.
3. **The Lab599 TX-500MP**, model 2060: `rigs/kenwood/tx500mp.c`, the same
   file as in Hamlib pull request 2441.
4. **A guard in `rigctld`**: `--guard`, `--refuse-modes` and `--max-tx`, in
   `tests/rigctld_guard.c` and described in the `rigctld` man page. It refuses
   the commands and modes a served radio must not get, limits a transmission,
   and returns the radio to receive when the client that keyed it goes away.
   Not proposed to Hamlib.

[Link705](https://github.com/AC8L/Link705) builds the `rigctld` of its
experimental Hamlib Streaming from one commit of this branch.

## How the branch got here

Up to commit `194d7cf50` the branch was master of 2026-12-27 with the
TX-500MP, an earlier sound card source (`377c4e982`, `83691775d`,
`f4b2f5f1d`; ALSA only) and the guard. The merge commit after it brought in
the two pull requests. The earlier sound card source is gone: every file of
pull request 2484 is as the pull request has it, and what `f4b2f5f1d` had
fixed (silence, not old audio, when the device runs dry; playing on after a
system suspend) is in the pull request's own ALSA backend.

The guard is the same code as before. Three things were fitted to the pull
requests in the merge commit:

- `tests/rigctld.c`: `--announce` keeps option number 1008, and the guard's
  four options have 1009 to 1012.
- `tests/rigctl_parse.c`: master now discards the rest of the line after a
  `stream_open` that failed, so the guard no longer does. It still does so for
  a `set_channel` that failed, and like master only for a client without a
  prompt.
- `HAMLIB_STREAMING_SNDCARD.md` is the pull request's: two sentences a guard
  commit had added to the earlier document (a second open of a stream type is
  refused; VOX on the radio keys it without the PTT) are not in it.

## A place to start

A pull request that takes the TX-500MP, the QMX or the QMX+ further can start
from this branch. It has the TX-500MP's driver on a current master and the
audio of all three as Hamlib streams, so CAT and audio can be worked on and
tried together through one `rigctld`.

- The QMX and QMX+ use Hamlib's own driver (model 2057); this branch does not
  change it. The sound card source serves them because that driver has no
  streams.
- The guard's commits are in the history before the merge: `502690ba2` and
  the three fixes after it (`4007caff1`, `2dc7483b7`, `194d7cf50`). To make a
  pull request of the guard, take those four and the three changes named
  above.
- Before a pull request, bring the branch up to Hamlib's master of that day.

## What has been tried

As of 2027-01-01, on Debian 13 (arm64, in a container), built the way Link705
builds it (static, without libusb, readline, libsamplerate and the C++
binding): Hamlib's `make check`, with Avahi's client library and without it.
It includes the unit tests of the sound card source, of the guard and of the
announcement, and the scripts `tests/rigstreamtest-sndcard.sh`,
`tests/rigctld-guard.sh` and `tests/testannounce.sh`, on ALSA's stand-in
devices and the dummy radio. In the build with Avahi, `rigctld --announce` was
seen from `avahi-browse` with its name, port and TXT record. On macOS the
branch compiles with the CoreAudio backend, and the tests of the guard, of the
announcement and of the CoreAudio backend on its stand-in pass.

Not yet on a radio, and not on a real sound card, in this state of the
branch.

Known and not fixed: `rigctld` keeps no TCP keepalive on client connections,
an explicit close of a transmit stream does not return a keyed radio to
receive (the end of the connection and `--max-tx` do), and the signal handler
is not async-signal-safe.
