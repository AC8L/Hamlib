# Audio streams from a sound card

Many radios have CAT control on a serial port and their audio on a sound
card: the radio's own USB audio, or an interface between the radio's audio
connector and the computer. Their Hamlib drivers have no streams, because the
CAT link carries no audio.

The sound card source (`src/stream_sndcard.c`) gives such a rig the two audio
streams of the streaming subsystem (`HAMLIB_STREAMING.md`), taken from ALSA
devices that you name. A client sees no difference from a radio whose driver
streams: `\stream_caps`, `\stream_open`, `rig_stream_open()` and
`rigstreamtest` work as usual, also through rigctld and model 2.

It needs ALSA, so Linux. `configure` uses it when it finds alsa-lib
(`libasound2-dev` in Debian); `--without-alsa` leaves it out. The summary of
`configure` has a line "With ALSA sound card streams". Without ALSA the two
tokens below do not exist.

## Choosing the devices

Two configuration tokens, both empty by default:

| Token                     | Gives the stream | Value                      |
|---------------------------|------------------|----------------------------|
| `stream_sndcard_capture`  | `AUDIO_RX`       | ALSA PCM name, for capture |
| `stream_sndcard_playback` | `AUDIO_TX`       | ALSA PCM name, for playback|

```
rigctld -m 2057 -r /dev/ttyACM0 \
    -C stream_sndcard_capture=plughw:CARD=QMX,stream_sndcard_playback=plughw:CARD=QMX
```

- `arecord -L` and `aplay -L` list the names.
- A name has at most 127 characters; a longer one is refused.
- **`-C` splits its value at commas**, so a name with a comma cannot be given
  there: `plughw:CARD=QMX,DEV=0` arrives cut at the comma. Leave out `,DEV=0`,
  which is the default, or give the device a name of its own in an ALSA
  configuration file (`~/.asoundrc`, `/etc/asound.conf`). `-C` also ends a
  value at a space and after 99 characters. `rig_set_conf()` has none of these
  limits.
- **`rigctld -C` accepts a token it does not know without an error**, so a
  misspelt `stream_sndcard_capture`, or a build without ALSA, gives a rigctld
  that starts cleanly and has no audio. To see what was understood, ask it:
  `rigctl -m 2 -r 127.0.0.1:4532 1` prints the capabilities, whose stream
  lines name `AUDIO_RX` and `AUDIO_TX`, each only if its token was taken.
- The names are read when the rig is opened. Setting a token on an open rig
  changes nothing until the rig is opened again.
- The devices are opened with the streams, not with the rig.

The source is a fallback. A driver that has streams of its own keeps them, and
the tokens then have no effect.

## What it offers

One `AUDIO_RX` stream and one `AUDIO_TX` stream at a time: 48000 Hz, one
channel, `PCM_S16`. While a stream is open, a second open of the same type, by
whichever client, is refused. The device is asked for exactly that, and the open fails
if it cannot. A `hw:` device that has only stereo or only another rate is such
a case; `plughw:` or a `plug` device converts.

Hamlib converts to the other sample formats and to two channels as for every
stream, and to other sample rates in a build with libsamplerate.

The device buffer is 40 ms for receive and 80 ms for transmit, where the
device allows it. Playing starts when half of the buffer is filled, or after
50 ms without more audio.

What can go wrong, and how it shows:

| Event | Reported as |
|---|---|
| The device is missing, busy, or cannot do the format | The open returns `-RIG_ENAVAIL`. rigctld keeps the radio open and CAT goes on. |
| Capture overrun | Silence for the lost audio, `overruns` and `concealed_samples_overrun` in the statistics, a time anchor marked as a discontinuity |
| Playback underrun | One `UNDERRUN` write-status event and one count in `underruns` for each time the device runs dry. The end of a burst marked with `EOB`, a drain, a pause and a mute are not underruns. What the device plays before it stops is silence, not old audio. |
| The computer was suspended | Playing goes on where it stopped if the device can resume. If not, it starts afresh, and audio lost that way is an underrun. |
| The device goes away (a USB radio unplugged) | The stream fails: reads and writes return `-RIG_EIO`. Close it and open it again. |

`rig_stream_drain()` waits until the device has played everything. Closing a
stream without a drain drops what is not played yet, at most the device
buffer and the ring.

## What it does not do

- **The mixer.** Levels, switches and input selection stay as they are. Set
  them with `alsamixer`.
- **PTT.** The source never keys the radio. The application does, with
  `rig_set_ptt()`, or with stream metadata as `HAMLIB_STREAMING.md` describes.
  If VOX is set on the radio itself, the transmit audio keys it without the
  PTT.
- **Timed transmit.** The streams have no timed-transmit flags.
- **I/Q.** A radio that puts I/Q on its sound card gets no I/Q streams.
- **Time from the radio.** Capture times are the host's clock.

## Trying it without a radio

ALSA's `null` device captures silence and discards what is played. Model 6
("Dummy No VFO") has no streams and needs no radio:

```
tests/rigctld -m 6 -T 127.0.0.1 -t 4532 \
    -C stream_sndcard_capture=null,stream_sndcard_playback=null

tests/rigstreamtest -m 2 -r 127.0.0.1:4532 -t audio_rx -s 48000 -c 1 -d 3
tests/rigstreamtest -m 2 -r 127.0.0.1:4532 -t audio_tx -s 48000 -c 1 -d 3
```

`rigstreamtest` defaults to 24000 Hz, which needs libsamplerate; hence
`-s 48000`.

`tests/rigstreamtest-sndcard.sh` does this in `make check`, also with a file as
the sound card and with a device that does not exist.
`test/test_stream_sndcard.c` tests the source inside the library.
