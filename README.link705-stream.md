# The branch `link705-stream`

This branch is Hamlib's master of 2026-12-27 (commit `2d459f237`) with three
additions. Nothing in it has been proposed to Hamlib.

1. **The Lab599 TX-500MP**, model 2060, as in Hamlib pull request 2441:
   `rigs/kenwood/tx500mp.c`, three commits.
2. **A sound card audio source for the stream interface**, for a radio whose
   driver has no streams of its own: `src/stream_sndcard.c`, described in
   `HAMLIB_STREAMING_SNDCARD.md`. A radio that has its audio on a sound card
   (the TX-500MP through an interface, the QRP Labs QMX and QMX+ over USB)
   then offers `AUDIO_RX` and `AUDIO_TX` through `rigctld` like a radio with
   network audio. ALSA only, 48000 Hz, one channel, 16 bit.
3. **A guard in `rigctld`**: `--guard`, `--refuse-modes` and `--max-tx`, in
   `tests/rigctld_guard.c` and described in the `rigctld` man page. It refuses
   the commands and modes a served radio must not get, limits a transmission,
   and returns the radio to receive when the client that keyed it goes away.

[Link705](https://github.com/AC8L/Link705) builds the `rigctld` of its
experimental Hamlib Streaming from one commit of this branch.

## A place to start

A pull request that takes the TX-500MP, the QMX or the QMX+ further can start
from this branch. It has the TX-500MP's driver on a current master and the
audio of all three as Hamlib streams, so CAT and audio can be worked on and
tried together through one `rigctld`.

- The QMX and QMX+ use Hamlib's own driver (model 2057); this branch does not
  change it. The sound card source serves them because that driver has no
  streams.
- The commits are kept apart by subject, so each part can become a pull
  request of its own: the accessor for a rig's stream callbacks (`377c4e982`),
  the sound card source (`83691775d`, `f4b2f5f1d`), the guard (`502690ba2` and
  the three fixes after it).
- Before a pull request, bring the branch up to Hamlib's master of that day.

## What has been tried

As of 2026-12-30: Hamlib's `make check`, and the two scripts
`tests/rigstreamtest-sndcard.sh` and `tests/rigctld-guard.sh`, on Linux with
ALSA stand-in devices and the dummy radio. Not yet on a radio.

Known and not fixed: `rigctld` keeps no TCP keepalive on client connections,
an explicit close of a transmit stream does not return a keyed radio to
receive (the end of the connection and `--max-tx` do), and the signal handler
is not async-signal-safe.
