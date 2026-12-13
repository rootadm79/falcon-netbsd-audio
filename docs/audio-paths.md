# NetBSD/Atari Falcon audio output: implementation design

## 1. Objective and scope

Provide a first usable NetBSD audio(4) playback path on the Atari Falcon with CT60:

```text
audio(4) client / CPU MP3 decoder
       → NetBSD audio(9) mixer and block queue
       → signed 16-bit big-endian stereo PCM in ST-RAM
       → Falcon sound DMA, continuous repeat
       → sound connection matrix → codec DAC → analog output
```

The initial driver is deliberately narrow: playback only, signed linear 16-bit big-endian stereo PCM in ST-RAM, using the Falcon's internal clock. The external clock path is deferred. The internal-clock route has already produced a clean, equal-level stereo tone at approximately 49.17 kHz on this Falcon. MP3 decoding belongs in userspace and can use the 68060. Capture, DSP decoding, external-clock selection, and additional PCM formats are outside this implementation.

FalcAMP is a useful later reference for CPU/DSP MP3 architecture. Its surviving historical descriptions establish that it used both processors, but do not by themselves prove a CPU-to-Falcon-DMA output implementation. NetBSD's audio device should remain format-oriented and independent of any one player.

## 2. Evidence labels

- **Source-established** means confirmed in the Falcon hardware specification, the NetBSD 10.1 source audited on the machine, or the cited Linux driver.
- **Design choice** is the proposed first implementation policy.
- **Falcon check** is a concrete physical-hardware verification still needed before enabling that part in a production kernel. It is not treated as a fact inferred from documentation.

## 3. Hardware and stream format

### PCM format

The Falcon specification describes 16-bit stereo playback as alternating left and right 16-bit words, with the sign bit in the most significant position. On m68k this maps naturally to `AUDIO_ENCODING_SLINEAR_BE`, precision/validbits 16, two channels. A frame is four bytes; addresses and ring lengths must be word-aligned, and each block must be a multiple of four bytes. NetBSD's m68k audio interface uses signed linear big-endian as its native format.

**Falcon check:** make a low-level diagnostic emit a low-amplitude known waveform before advertising the format. Confirm channel order, polarity, byte order, codec routing, and safe output level on the actual CT60/Falcon. The specification supports the format choice, but this is still the first end-to-end electrical check.

### Clock and matrix route

The verified first path selects the Falcon's internal 25.175 MHz source for DMA playback and CODEC transmit, with internal divider `1`, yielding 25.175 MHz / 256 / 2 = 49,169.9 Hz. The external-clock input is DSP connector pin 26. Its module works under FreeMiNT, but external-clock playback under NetBSD produced only clicks, so that path is deferred until the internal-clock audio(4) device works.

**Design choice:** expose the measured internal hardware rate of 49,170 Hz and allow the NetBSD audio layer to convert client streams to it. Leave the external divider and external clock selectors untouched. Do not advertise 48 kHz as the nominal internal-clock rate. External 44.1 kHz selection and its register sequence are deliberately deferred.

The design intentionally states the register operations semantically rather than publishing guessed register words. The field definitions are documented, but the exact composed values depend on the current board state and full matrix topology. Register masks and values must be derived from the reference before coding and reviewed against the observed register image. Do not use a global sound reset casually: it resets the sound subsection and is not a routine start/stop operation.

**Deferred:** no external-clock probing, register setup, or sampling-rate claim is needed for the first playback driver.

FreeMiNT software reportedly detects the installed external clock automatically. The mechanism is not required for the first NetBSD playback driver and will be investigated when external clock support resumes.

### DMA addressing and frame semantics

Use the standard 24-bit sound-DMA frame base, current counter, and frame-end pointers. Atari's 26 August 1992 Falcon specification additionally lists upper-upper bytes at `0x8915`, `0x8917`, and `0x8919`, but this conflicts with the implemented register map: EmuTOS's Falcon-capable sound driver uses three-byte pointers and reserves offsets `0x14–0x1f`, while the Atari Compendium documents the same 24-bit pointers and marks `0xFF8914–0xFF8919` N/A in its memory map. The #5 hardware panic at `0x8915` corroborates that those draft extension registers cannot be safely accessed on this Falcon. The driver must never read or write them. Frame end remains the address after the last sample (exclusive). CT60 alternate RAM is not a substitute for ST-RAM buffers.

The register addresses above describe the CPU-visible Atari I/O map. NetBSD's `bus_space_map()` takes a bus physical address and creates a kernel mapping. On Falcon, `STIO_PHYS` is `0x00ff8000`, so the sound-register bus address is `0x00ff8900`; #4 incorrectly passed `0xffff8900`, which was corrected for #5. Kernel #5 nevertheless panicked while reading offset `0x15`, before any DMA start or register write. EmuTOS's register structure shows `0x14–0x1f` is filler, making the attempted access to CPU-visible `0xffff8915` the immediate bug. The driver should now map `0x00ff8900` and access only the documented three-byte pointers and other defined registers. Its standard 24-bit address fields are sufficient for ST-RAM buffers below `0x01000000`.

The Falcon-specific draft lists four pointer bytes, but the implemented EmuTOS Falcon driver programs only the low 24 address bits. The driver must enforce the verified sound-DMA address range and validate both the first and exclusive end address, including wrap behavior, before starting DMA; fail cleanly if the allocated range is outside that window. Do not assume that a CPU physical address is automatically DMA-addressable.

**Falcon check:** confirm the installed board's ST-DMA pool address range and the target's handling of the upper address byte. No code may enable playback until the bounds check is implemented.

## 4. NetBSD audio(9) integration and memory

The NetBSD 10.1 Falcon source was inspected on the running machine. The audio hardware interface provides `allocm`/`freem`, `round_blocksize`/`round_buffersize`, `commit_settings`, `trigger_output`, and related hooks. The interface also has newer `init_output`/`start_output` hooks; this design uses `trigger_output` because it exists in the audited 10.1 tree and matches that audio path. Confirm the exact method signatures against the source tree used for the eventual build.

The Atari ST-memory allocator exposes `alloc_stmem(size, &physical)` and `free_stmem(virtual)`. It returns contiguous memory, aligns allocations to `sizeof(long)` (four bytes on m68k), and briefly raises IPL. Existing users include video, floppy DMA, and the Atari 5380 SCSI bounce buffer. Its total is held in a kernel global and was not exposed by the audited source through an ordinary user sysctl. Do not create a private competing ST-memory pool.

**Design choice:** implement audio `allocm` and `freem` as wrappers around the existing ST allocator, preserving the kernel virtual address for CPU access and the associated physical address for DMA programming. Reject allocation failure normally; do not fall back to TT/CT60 memory. Ensure freeing cannot race DMA or a pending callout. `round_blocksize` returns a multiple of four. `round_buffersize` must not return less than requested and must preserve whole blocks.

NetBSD's generic audio path uses three hardware blocks (`NBLKHW=3`) and four output blocks (`NBLKOUT=4`); the hardware ring request is sized to at least three blocks. `audio_pintr()` advances the MI queue and must be called once for every hardware block boundary crossed. A whole-ring completion callback is insufficient. The machine-independent layer may call the driver with the complete ring and a block size; the driver must map that ring to consecutive hardware playback and preserve the callback cadence.

For a roughly 40 ms m68k block at 49,170 Hz stereo 16-bit:

- one block is about 7,864 bytes (after four-byte alignment);
- the three-block hardware ring is about 23,592 bytes and lasts 120 ms;
- after a block completes, DMA will reuse it after the other two blocks, or 80 ms later.

These are default sizing facts, not a requirement to hard-code 40 ms. The driver must use the block size passed by audio(9), after applying documented rounding.

## 5. Block boundary detection: selected first approach

### Why not enable a hardware interrupt first

The Falcon routes SINT to MFP1 GPIP7 and SCNT to Timer A's event input. NetBSD's Falcon clock uses Timer A for `hardclock`; Timer C serves `statclock`. Linux's Atari driver uses Timer A event counting for sound, but Linux assigns its system tick differently. Moving Timer A to sound in NetBSD would therefore require a clock-framework redesign and review, not a local driver change.

GPIP7 is also unsafe to claim without changing existing code. NetBSD's Atari ST-DMA driver installs `cdmaint` on user-vector 7 and forwards each interrupt to the active ST-DMA request's completion callback without identifying the interrupt source. A sound SINT while a floppy/SCSI DMA request is active could be mistaken for ST-DMA completion. Adding a second shared handler alone does not fix this.

**Design choice:** first investigate periodic DMA-position sampling. Do not reassign Timer A, enable SINT on GPIP7, or modify the system clock as part of the first audio driver.

### Timing budget and feasibility

The standard Atari `FALCON` configuration sets `HZ=64`, a 15.625 ms tick. Atari clock code accepts 48, 64, and 96 Hz; verify the running kernel's actual `kern.clockrate.hz` before relying on the standard value. NetBSD callouts are serviced from softclock, so tick interval is not the whole delay: soft interrupt, mixer work, and scheduling add latency.

With 40 ms blocks, the three-block hardware ring provides 80 ms from a block completion until DMA returns to that block. One 64 Hz tick consumes up to 15.625 ms of that window, leaving at most about 64 ms before deferred work and later scheduling delays. This makes polling worth measuring, but is not a guarantee of refill in time. If the measured worst-case latency is too high, do not ship polling as if it were safe; revisit an explicit timer/clock design.

### Counter sampling and wrap policy

The current DMA address is exposed through three byte registers at `0xFFFF8909`, `0xFFFF890B`, and `0xFFFF890D`. No atomic latch or coherent multi-byte read protocol is documented. A candidate snapshot reads high, middle, low, then middle and high again; accept only if the two high and middle reads match. Retry a bounded number of times; if no stable sample is obtained, record an inconsistent read and do not fabricate progress. Treat this as an algorithm to validate, not a hardware guarantee.

Map each accepted physical address into the ring, including the exclusive-end-to-base wrap. Track the previous position and count every block boundary crossed. A complete ring traversal cannot be inferred from the current address alone; if elapsed time permits one or more full traversals, classify it as ambiguous/overrun. Never silently convert it into one block callback.

At the documented maximum sound-DMA throughput of 1 MB/s, lower-24-bit address wrap takes about 16 seconds. This makes rapid wrap unlikely during one short sample sequence, but does not prove the byte registers form a coherent snapshot. Measure MMIO read timing and counter behavior.

### Bounded sampler qualification

Before wiring the sampler to audio callbacks, run an opt-in diagnostic with a three-block ST-RAM ring and no GPIP7 or Timer A reassignment:

1. Verify runtime HZ and validate that the DMA base and exclusive end are inside the supported address window.
2. Start repeat playback using a known low-level buffer and the verified internal-clock route.
3. Poll once per system tick. Read the current address with the bounded stability algorithm, map it to the ring, count crossed boundaries, and retain statistics in memory. Do not log on every tick.
4. Record poll interval, maximum observed delay, retries/inconsistent reads, crossed blocks per poll, wraps, ambiguous traversals, sampler CPU time, and the minimum observed margin before reuse. Report one summary when the diagnostic is stopped.
5. Repeat under normal display, storage, and network activity. A pass requires no missed or ambiguous traversals and meaningful margin, not merely one successful run.

Only after that observational phase passes should the sampler call `audio_pintr()` for each crossed block and be tested for timely refill under the same load. `audio_pintr()` must run from the context expected by the audited audio layer; keep tick work bounded and defer heavier processing as required. Callback count and buffer reuse must remain correct through wrap and start/stop.

## 6. Register ownership, start, and stop

Falcon sound registers are shared hardware state. The driver must serialize ownership for the full active stream and reject a second incompatible owner. It should save the relevant register image before the first change and restore it only after DMA has stopped and pending sampler/callback work has been quiesced. Avoid overwriting unrelated matrix bits with hard-coded whole-register values. If the platform has no reliable ownership protocol with other sound clients, the first implementation must document exclusive ownership while active.

### Start sequence

1. Validate the negotiated format and exact supported rate; reject unsupported rates rather than silently resampling in the kernel.
2. Acquire exclusive audio hardware ownership and snapshot the relevant DMA, matrix, clock, and codec control state.
3. Confirm DMA is stopped. Validate ST-RAM physical base, exclusive end, alignment, block size, and 24-bit address constraints.
4. Program the playback frame base/top and 16-bit stereo mode. Select the internal playback and CODEC clock, set the internal divider, route DMA Playback to the codec DAC, enable matrix output to the codec, and select continuous clock mode. Preserve unrelated fields and leave external-clock registers untouched.
5. Initialize the sampler state and ring position before enabling repeat DMA. Start DMA last so no boundary can arrive against uninitialized software state.

The final register order and any required stabilization delay must be checked against the hardware guide and a minimal low-level proof before it is encoded in the production driver. The documentation establishes the fields but not every board-specific sequencing delay.

### Stop, close, and error path

On halt or close: stop DMA first; prevent new sampler invocations; stop/drain the callout and any deferred callback using the NetBSD-supported synchronization rules; only then release ring memory. Restore saved hardware state after the device is quiescent. Start failure must unwind ownership and any partially programmed state. Unsupported format/rate returns the audio framework's normal error. ST-RAM exhaustion returns allocation failure. Unstable counter reads, invalid addresses, or ambiguous ring traversal stop or mark the stream failed according to audio(9) semantics; they must not produce unbounded logging or false completion callbacks.

The exact locking and callout-drain primitives must be selected for NetBSD 10.1 and the callback context confirmed in source before implementation. Do not sleep while holding an IPL-protected region; the allocator itself raises IPL briefly.

## 7. Implementation and acceptance sequence

This section records implementation status and acceptance work. The playback driver and Atari kernel integration have compiled and linked against the Falcon's NetBSD 10.1 tree with `-O2 -Werror`. The dedicated image has not been installed or booted, so runtime audio(4) playback remains to be validated.

### Phase A — low-level playback proof

The low-level internal-clock diagnostic has already produced an audible, equal-level 492 Hz tone. `kernel/falcon_audio.c` contains the first playback-only audio(4) implementation, and `kernel/netbsd-10.1-integration.patch` records the required Atari configuration and mainbus hooks. The dedicated kernel completed a full link as `NetBSD 10.1 (FALCON_AUDIO_PLAYBACK) #2`, MD5 `42b5f80be5756376a146a402e73a33c9`. Its embedded config includes `falcon_audio0 at mainbus0` and `audio* at audiobus?`; it does not include the allocation diagnostic pseudo-device. The image is staged at `/netbsd.audio-playback-20261123` and has not been booted. Do not reintroduce external clock selection until the internal-clock audio(4) path works.

### Phase B — sampler proof

Run the observational sampler described above, then its callback-enabled form. Acceptance: stable reads, no missed/ambiguous block boundaries, no false callbacks, no late buffer reuse under representative load, bounded CPU use, and clean stop/restart. If polling fails, design an explicit Timer A/timekeeping or alternative notification change and obtain a separate source-level review before implementing it.

### Phase C — audio(4) integration

The first `audio_hw_if` implementation is written in `kernel/falcon_audio.c`. It advertises only SLINEAR_BE, 16-bit stereo at 49,170 Hz, allocates from ST-RAM, polls the standard 24-bit DMA counter, and returns one audio(9) completion per crossed block. The driver and configured kernel compiled and linked; the interface has not been exercised at runtime. Acceptance remains: ordinary userspace PCM playback, correct callback cadence, repeated opens/closes, busy-owner behavior, unsupported-format rejection, allocation failure, and recovery after halt.

### Phase D — robustness and later features

Exercise start/stop during active playback, repeated configuration, competing client attempts, system activity, and restoration of prior matrix/codec state. Only after stable PCM playback should work begin on 48 kHz, other formats, mixer controls, capture, or DSP-assisted decoding.

## 8. Decision and verification ledger

| Topic | Established / selected | Still to verify on Falcon or in target source |
|---|---|---|
| Data path | CPU/userspace decode → PCM → Falcon DMA → matrix → codec DAC | Ordinary audio(4) playback and block callback cadence |
| Format | Signed 16-bit big-endian stereo; low-level internal-clock tone was audible on both channels | Userspace stream byte/channel order and sustained callback behavior |
| Rate | Internal 25.175 MHz with internal divider 1; audible playback about 49.17 kHz verified | Audio(4) stream conversion and sustained playback |
| Memory | Existing `alloc_stmem`/`free_stmem`; contiguous ST-RAM; no TT/CT60 fallback | Runtime address bounds and available pool capacity on the installed kernel |
| DMA ring | NetBSD default at least three hardware blocks; callback each crossed block | Real-time reuse margin and exact counter behavior |
| Notifications | First candidate is periodic address sampling; avoid GPIP7/Timer A changes | Snapshot stability, softclock lateness, CPU cost under load |
| GPIP7 | Existing ST-DMA handler can falsely complete active transfer if sound shares vector | Any safe framework redesign is outside v1 |
| Timer A | NetBSD Falcon hardclock owns it; Linux's sound use is not directly portable | Any alternative requires a separate clock-framework design |
| Register lifecycle | Stop before reprogramming; serialize owner; preserve unrelated bits | Exact register masks/order, stabilization timing, safe restore semantics |
| Userspace MP3 | Decode in CPU and submit PCM; kernel handles timed output | Choose player only after generic PCM device works |

## 9. Source references

### Primary hardware documentation

- [Atari Falcon030 Hardware Reference Guide (Developer Support Package)](https://www.atarimania.com/documents/Atari-Falcon030-Developer-Support-Package.pdf)
- [Atari Falcon specification, 26 August 1992](https://mikrosk.github.io/sparrow/falcon_specification_19920826.html) — sound DMA address bytes and access modes (lines 1392–1408 and 2662–2676), playback mode, SRC/RVC, external clock pin 26, and prescalers.
- [EmuTOS DMA sound implementation](https://github.com/emutos/emutos/blob/master/bios/dmasound.c) — Falcon-capable source uses three-byte pointers and reserves offsets `0x14–0x1f`.
- [Atari Compendium, DMA sound](https://bus-error.nokturnal.pl/atari_compendium/html/chap5.htm) — documents the 24-bit frame pointers; its memory map marks `0xFF8914–0xFF8919` N/A.
- [Atari Compendium: Falcon sound system](https://bus-error.nokturnal.pl/atari_compendium/html/chap4.htm)
- [Atari Compendium: DMA sound hardware](https://bus-error.nokturnal.pl/atari_compendium/html/chap5.htm)
- [External clock for Atari Falcon DSP](http://www.krupkaj.cz/sblog/clanek/externi-hodiny-pro-atari-falcon-dsp) — module schematic/implementation, oscillator rates, and power supply. The user confirms this is the module installed on the Falcon.

### NetBSD 10.1 and comparison sources

The NetBSD source findings below were inspected from `/usr/src` on the Falcon while running kernel #18; they were not all independently re-fetched from the network for this document. Reconfirm against the exact checkout used to build the driver.

- [NetBSD `audio(9)` interface](https://man.netbsd.org/NetBSD-10.x-BRANCH/audio.9)
- [NetBSD Atari FALCON configuration](https://github.com/NetBSD/src/blob/netbsd-10/sys/arch/atari/conf/FALCON)
- [NetBSD Atari MFP clock implementation](https://github.com/NetBSD/src/blob/netbsd-10/sys/arch/atari/dev/clock.c)
- [NetBSD m68k audio block duration](https://github.com/NetBSD/src/blob/netbsd-10/sys/arch/m68k/include/param.h)
- [NetBSD audio block counts](https://github.com/NetBSD/src/blob/netbsd-10/sys/dev/audio/audiodef.h)
- [NetBSD Atari ST-memory allocator source directory](https://ftp.riken.go.jp/NetBSD/NetBSD-release-10/src/sys/arch/atari/atari/)
- [NetBSD/atari FAQ: ST-memory pool](https://www.netbsd.org/ports/atari/faq.html)
- [NetBSD source change documenting ST-RAM DMA-bounce use](https://mail-index.netbsd.org/source-changes-hg/2022/06/25/msg357854.html)
- [NetBSD `callout(9)`](https://man.netbsd.org/callout.9)
- [Linux Atari Falcon sound driver](https://github.com/torvalds/linux/blob/master/sound/oss/dmasound/dmasound_atari.c)
- [Linux Atari clock implementation](https://github.com/torvalds/linux/blob/master/arch/m68k/atari/time.c)
- [FalcAMP historical technical interview](https://stcarchiv.de/st-computer/1999/10/falcon-mp3)
- [FalcAMP player listing](https://jfhaslam.atari.org/download.htm)

