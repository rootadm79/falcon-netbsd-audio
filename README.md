# NetBSD audio output for Atari Falcon

This project develops a playback-only audio driver for NetBSD on the Atari
Falcon. It is an independent project from the NetUSBee USB host-controller
driver.

## Scope

- Audio output only. Audio capture/input is not implemented.
- Falcon's internal sound clock only. **External clock modules and clock
  selection are not supported by this driver.**
- Signed 16-bit big-endian stereo PCM at approximately 49.17 kHz.
- Playback through Falcon sound DMA using buffers allocated in ST-RAM.
- The first implementation is a statically configured kernel driver, not a
  loadable module.

MP3 decoding is expected to run in userland on the CPU and feed PCM through
NetBSD `audio(4)`. A user-tested `mpg123` build played a live MP3 stream
smoothly on a CT60 Falcon, but that player is separate from this driver.

## Status

The low-level DMA path has been measured on the target Falcon, and a bounded
tone was heard using the internal clock. The playback-only `audio(4)` driver
and NetBSD 10.1 Atari kernel integration have been written and compiled with
`-O2 -Werror` on the Falcon. Kernel `FALCON_AUDIO_PLAYBACK #8` is now booted;
`audioctl -a` reports the `Falcon DMA` device, its `internal-clock` config, and
support for signed 16-bit big-endian PCM. Playback was inactive at the time of
that query. The project owner reports using the Falcon's USB and audio support
for several days with very stable operation. The exact audio workloads and
stress coverage are not recorded here. Ordinary userland playback through
`audio(4)`, callback behavior under load, and clean stop/reopen behavior still
need explicit validation.

The implementation is an initial experimental contribution and is not yet
ready to be treated as a supported NetBSD driver.

## Contents

- [`kernel/falcon_audio.c`](kernel/falcon_audio.c): playback-only `audio(4)`
  driver.
- [`kernel/netbsd-10.1-integration.patch`](kernel/netbsd-10.1-integration.patch):
  Atari configuration and mainbus integration for NetBSD 10.1.
- [`docs/audio-paths.md`](docs/audio-paths.md): hardware path and design
  decisions.
- [`docs/measurement-plan.md`](docs/measurement-plan.md): target-hardware
  measurements and validation history.

## Build and integration

This patch targets the NetBSD 10.1 source tree. Copy `falcon_audio.c` to
`sys/arch/atari/dev/`, then apply the integration patch from the source root.
Review the patch against the exact NetBSD source revision in use before
building a kernel. The project does not currently provide a standalone build
system or claim compatibility with other NetBSD releases.

The driver allocates DMA audio buffers from Atari ST-RAM. The Falcon-specific
allocator and hardware register definitions are supplied by the NetBSD Atari
kernel; they are not bundled here.

## License

See [`LICENSE`](LICENSE). The source is provided under a two-clause BSD-style
license by Michal Pavlis.
