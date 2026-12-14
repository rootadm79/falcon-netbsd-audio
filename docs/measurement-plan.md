# Falcon audio: measurement preparation

> **Current scope (2026-11-23):** playback only, using the verified internal
> clock. Do not test external clock selection or audio capture in this phase.
> Entries below preserve the history of earlier diagnostics; they are not a
> request to repeat those external-clock tests.

This protocol prepares the first hardware measurements for the audio driver. It separates read-only checks from tests that require a purpose-built kernel diagnostic. It does not start DMA or change Falcon registers by itself.

## Purpose

Answer these questions with observations rather than assumptions:

1. Does the playback-only `audio(4)` implementation build against the exact NetBSD 10.1 tree?
2. Does the existing ST-RAM allocator return buffers inside the 24-bit sound-DMA address window?
3. Can one-tick DMA-address sampling deliver every audio(9) block callback with sufficient refill margin?
4. Does ordinary userspace PCM playback remain audible and clean over repeated open, halt, and close cycles?

The internal-clock route already passed the bounded audible tone diagnostic. The first `audio_hw_if` driver source and its NetBSD integration patch are now present in `kernel/`. The next step is source review and a kernel build; do not restart into a new image or run another low-level diagnostic before that review. Do not read Falcon sound registers with shell utilities or DDB commands.

## Safety and test order

- Keep the known-good boot kernel and a way to boot it without the audio diagnostic.
- Build the diagnostic as a separate, clearly identified kernel (for example `netbsd.audio-measurement`); do not overwrite the working kernel during preparation.
- The diagnostic must default to **disabled**. It must not run at boot unless explicitly enabled, must have a bounded run time, and must stop DMA and its callout on every exit path.
- Phases 0–2 are read-only or allocation-only and do not start DMA. Phase 1 identifies the documented external clock module; physical probing is conditional on a mismatch or playback problem.
- Phases 3–4 start DMA and can produce sound or expose a driver bug. Start with speakers/headphones disconnected or a known muted route and keep the known-good kernel available for recovery.
- Never run sampler measurements while another program or kernel component owns the Falcon sound hardware.

## Phase 0 — capture the baseline (read-only)

Run these commands at the Falcon console or through an SSH session that you have already established. No connection script or host address is included in this repository.

```sh
date
uname -a
/sbin/sysctl kern.clockrate
vmstat 1 5
dmesg | tail -80
```

Record the exact kernel identifier, reported `hz`, uptime, and whether display, network, or storage activity was present. The standard `FALCON` build is expected to use 64 Hz, but the runtime value is authoritative. `vmstat` samples are contextual load information, not a proof of worst-case scheduling latency.

| Baseline field | Value |
|---|---|
| Date/time and timezone | |
| `uname -a` / kernel build ID | |
| `kern.clockrate` (`hz`) | |
| Uptime | |
| `vmstat 1 5` notes | |
| Active disk/network/display work | |
| Audio hardware known to be in use? | |

### First baseline recorded

Read over the already-open SSH multiplexed session on 16 November 2026:

- Kernel: `NetBSD falcon 10.1 (FALCON) #18`, built 12 November 2026 from `/usr/src`.
- `kern.clockrate`: `hz=64`, `tick=15625` microseconds, `profhz=64`, `stathz=64`.
- Uptime at capture: 1 hour 2 minutes; load averages `0.06, 0.03, 0.01`.
- `vmstat 1 5`: CPU idle was 96–100% in the sampled intervals. The `fre` field was 460,024 units; NetBSD reports these memory values in 1 KiB units, approximately 449 MiB free at that moment. This is general VM free memory, **not** free ST-RAM pool capacity.
- `/dev/audio0`–`audio3` and related device nodes exist, but `audioctl` reports `Device not configured` for the checked control nodes. These are static device nodes; they do not indicate that an audio driver is attached. No Falcon audio driver was found in the running kernel's `dmesg` output.
- The active `/usr/src/sys/arch/atari/conf/FALCON` has `ST_POOL_SIZE=160` and attaches USB storage/HID drivers, but no `audio* at audiobus?` or `uaudio*` attachment. `atari_hwinit()` initializes YM2149 only; it does not initialize Falcon DMA audio.
- The first attempt to run `sysctl` by name failed because the noninteractive SSH `PATH` omitted `/sbin`; `/sbin/sysctl kern.clockrate` succeeded. No system state was changed.

These readings complete the read-only baseline only. They say nothing about Falcon sound DMA, the external clock, or real-time refill margin.

### Repeat baseline recorded

The helper was run again at 10:53 and 10:54 CET on the same kernel #18:

- `hz` remained 64 and the reported uptime/load remained about 1 hour / near idle.
- `vmstat` stabilized at `avm=191744`, `fre=303072` (1 KiB units), with zero paging in/out during the five samples and 95–100% idle CPU.
- The `audioctl` failure is expected because no audio device is attached; the helper reports it but exits successfully so baseline capture is not mistaken for a collection failure.
- Compared with the 10:09 capture, the general free-memory value changed from 460,024 to 303,072 KiB. It stayed stable across the two later samples. This is worth tracking during subsequent builds, but is not a measurement of the reserved ST-RAM pool.

## Phase 1 — external clock module identification

**Status: confirmed from the user's report and the linked module description.** This is source/owner confirmation, not an instrument measurement.

### Setup

The user identifies the installed board as Jan Krupka's external DSP clock module documented in the linked article. That article specifies a 22.5792 MHz oscillator for 44.1 kHz playback, a 24.576 MHz oscillator for 48 kHz, and a 5 V oscillator supply derived from the DSP connector's 12 V pin through a regulator. The user confirms the 44.1 kHz version is installed and changes the Falcon's original 48 kHz setup to 44.1 kHz.

For this module, treat Phase 1 as source-and-owner confirmation: verify the clock module identity/oscillator marking and that it is the 22.5792 MHz variant. Do not probe the DSP connector unless the board does not match the article or playback shows a clock problem. If a measurement is needed, use an appropriate breakout, probe, and ground reference; never short adjacent connector pins.

### Record

| Field | Observation |
|---|---|
| Module identity / schematic match | Jan Krupka DSP clock module, per user; confirm 44.1 kHz board variant |
| Oscillator marking / nominal frequency | 22.5792 MHz for 44.1 kHz variant |
| Power arrangement | Module article: 5 V oscillator supply from DSP-port 12 V through regulator |
| Physical measurement | Not required if identity and oscillator marking match; record only if performed |
| Logic levels / duty / startup | From module docs or measured only if mismatch/instability appears |

**Pass for the 44.1 kHz plan:** the module matches the documented 22.5792 MHz variant and its published power arrangement, and the driver selects the Falcon's external-clock path with settings that produce 44.1 kHz. If board identity or supply differs from the published design, stop and measure/verify the signal before enabling it in a diagnostic.

## Phase 2 — diagnostic kernel's safe inventory

The first diagnostic is built as a separate `FALCON_AUDIO_DIAG` kernel configuration. It provides a manually triggered allocation-only command and does not allocate during boot. On that diagnostic kernel, request one allocation with:

```sh
/sbin/sysctl -w hw.falcon_audio_diag.alloc_once=1
/sbin/sysctl hw.falcon_audio_diag.last_status \
    hw.falcon_audio_diag.last_phys_base hw.falcon_audio_diag.last_phys_end \
    hw.falcon_audio_diag.last_bytes
```

The trigger accepts only the value `1`; each request allocates 21,168 bytes (three 7,056-byte blocks), checks four-byte alignment and the 24-bit DMA address window, prints one result, then frees the buffer. It does not access Falcon sound registers, start DMA, or change the kernel's `ST_POOL_SIZE`. The diagnostic kernel #1 has already booted and this one-shot test has already passed; run the commands again only when that diagnostic image is active. Capture kernel build ID and `hz` separately with `uname -a` and `/sbin/sysctl kern.clockrate`.

The result should include:

- kernel build ID and `hz`;
- ST-RAM allocator request size, returned virtual address, physical base, exclusive end, and allocation result;
- calculated address window check result;
- before/after free-pool counter only if read under the allocator's required protection and the implementation can do so without exposing allocator internals unsafely.

The allocation diagnostic should be disabled by default; only an explicit command starts one allocation/free cycle. A nonzero trigger value must not be interpreted as a duration or repeat count. Accept only the documented trigger value, reject other values, and make repeated invocation safe.

The address report must use the physical address returned by `alloc_stmem`, not a cast of its kernel virtual pointer. The calculated exclusive end must not overflow, and all bytes in the ring must fit the documented/implemented DMA address range. If the current allocator cannot report free capacity safely, record only allocation success/failure and do not add a racy read of its internal free list.

No DMA should start in this phase. Acceptance is a correct bounded ST-RAM allocation, a valid address-range result, immediate free, and no change to sound hardware state. The running #18 configuration reserves 160 `PAGE_SIZE` units for ST-RAM, but this total reserve does not reveal current free contiguous capacity.

## Phase 3 — bounded playback and position observation

After Phase 1 and Phase 2 pass, use a diagnostic-only three-block ST-RAM ring. This is **not** read-only with respect to the sound hardware: the diagnostic saves the registers it will touch, fills the ring with digital silence, selects the confirmed external-clock path, and starts repeat DMA for about 30 seconds. After startup it only observes the DMA position: it does not call `audio_pintr()` or modify ring data while DMA is active. The user confirms no audio output is connected; the diagnostic also leaves DAC destination routing untouched and emits no audible sample data. It stops DMA, restores the saved register values, then frees the ring when its one-shot callout completes.

At each system tick, it should:

1. Record the monotonic time and poll interval. The current implementation uses a one-tick callout (64 Hz on the observed kernel).
2. Read current DMA address using a bounded snapshot attempt: read the three address bytes (`0xFFFF8909`, `890B`, `890D`) high-to-low, reread middle and high, and accept only if those values match; count retries and failures. The snapshot rule is a candidate, not a hardware guarantee.
3. Validate the address lies in the active physical ring; convert it to an offset and block number, handling exclusive-end-to-base wrap.
4. Count boundaries crossed since the previous accepted position. Treat a possible full ring traversal between samples as ambiguous/overrun.
5. Update counters in memory only. Do not print in the callout.

At automatic stop, print one summary containing:

| Metric | Required output |
|---|---|
| Poll count | Number of timer callbacks |
| Poll interval | Minimum, average, maximum elapsed time |
| Snapshot | Accepted reads, retries, exhausted retries |
| Address range | Minimum/maximum offset, out-of-range count |
| Progress | Boundaries crossed, ring wraps, ambiguous traversals |
| Timing | Minimum/average/maximum poll interval; maximum counter-read cost; estimated boundary-to-sample delay |
| Cost | Total/maximum sampler time, if the timecounter resolution supports it |
| Cleanup | DMA stopped, saved register state restored, ring freed |

### Run matrix

Use the same diagnostic image and duration for each row. Keep other variables as stable as practical.

| Run | Workload during the 30-second sample | Purpose |
|---|---|---|
| A | Idle console | Baseline counter and timer behavior |
| B | Normal display activity | GUI/display contention |
| C | Existing network activity | Network interrupt/load effect |
| D | Ordinary disk read activity | Storage and bus contention |
| E | Typical combined use | Worst representative user workload |

Do not use stress tools that write disks or change system state just to create load. Record the actual command or activity and keep the diagnostic's output bounded.

### Pass/fail interpretation

- **Immediate fail:** invalid/out-of-ring address, no stable snapshot within bounded retries, missed/ambiguous ring traversal, counter regression inconsistent with wrap, unexpected sound-register change, DMA not stopped on exit, or kernel instability.
- **Not yet qualified:** zero observed misses in one short run. Repeat the matrix and inspect worst-case margins.
- **Candidate pass:** all runs show stable in-range samples, no missed or ambiguous crossings, no unbounded retries, clean teardown, and a measured worst-case completion-to-sample delay comfortably below the 80 ms block-reuse interval. “Comfortably” must be judged from observed worst case plus a documented margin, not average latency.

A position-only sampler cannot prove refill timing because it does not run the audio mixer or update buffers. It only qualifies the counter/timer mechanism.

## Phase 4 — callback/refill qualification

Only after Phase 3 passes, enable the diagnostic path that advances the audio ring and invokes `audio_pintr()` at each counted block boundary. Use a three-block ring with a changing but bounded test pattern so repeated/stale data is detectable. Keep the run short initially, then repeat the same workload matrix.

Record every callback count and block index in memory. At each block reuse, verify that software completed the corresponding refill before DMA returned to it. Report missed refills, duplicate/skipped callbacks, maximum callback delay, and clean stop/restart. Do not log each boundary to the console.

**Pass:** callback sequence matches the observed DMA boundary sequence through wraps; no block is reused before refill; no missed/duplicate callback; stop drains callbacks and callout before freeing memory; all workload runs pass with margin. Failure means do not implement periodic polling as the production notification strategy; revisit a source-level timer/interrupt design.

## Measurement record

Copy this section for each kernel/measurement session:

```text
Session ID:
Date/time:
Kernel build ID:
Diagnostic build ID/config:
Clock measurement session / result:
Runtime HZ:
Ring bytes / block bytes / block count:
ST-RAM virtual address:
ST-RAM physical base / exclusive end:
Validated DMA address window:
Workload:
Run duration:
Poll count / interval min-avg-max:
Snapshot accepted / retries / failures:
Out-of-range addresses:
Block boundaries / ring wraps / ambiguous traversals:
Maximum poll and boundary-to-sample delay:
Sampler CPU time:
Callback/refill misses (if Phase 4):
Teardown and register restore result:
Console output / photos / notes:
Pass, fail, or inconclusive and why:
```

## Build status — 19 November 2026

- Built `/usr/src/sys/arch/atari/compile/FALCON_AUDIO_DIAG/netbsd`, configuration `FALCON_AUDIO_DIAG`, kernel identifier `NetBSD 10.1 (FALCON_AUDIO_DIAG) #1`, linked 18 November 2026. It was staged separately at `/netbsd.audio-diag-20261118` with a matching checksum.
- The image contains the `hw.falcon_audio_diag` sysctl tree and allocation result nodes. It booted successfully and the one-shot allocation test passed on the Falcon.
- Phase 2 test at 16:25 CET: `alloc_once=1` returned `last_status=0`, `last_bytes=21168`, physical base `0x00dd4c78`, exclusive end `0x00dd9f28`, and kernel virtual address `0x0082ac78`. The region is four-byte aligned and wholly below the 24-bit DMA limit (`0x01000000`). The driver printed one result and called `free_stmem`; no audio registers or DMA were used.
- Historical state: the original #18 image was preserved before the diagnostic install. The current verified backup is `/netbsd.pre-audio-measurement-20261119` (MD5 `e4ceb407a37c3ff31ea1558419a31a03`). After Phase 3 was attempted, `/netbsd` was set to kernel #4; the Falcon is currently running #4.
- The first link exposed a missing pseudo-device attach routine. `fadiagattach()` was added; the diagnostic object and kernel then linked successfully.
- An earlier GCC 10.5.0 internal error occurred while compiling `nfs_vnops.c` at `-O2`. A standalone repeat at the original `-O2` succeeded, and the final build linked with the original optimization settings.
- Replaced the allocation-only source with an opt-in Phase 3 position sampler and built configuration `FALCON_AUDIO_DIAG` as `NetBSD 10.1 (FALCON_AUDIO_DIAG) #4`, 19 November 2026. The build passed the configured `-O2 -Werror` compile and kernel link. The image is staged at `/netbsd.audio-measurement-20261119` (MD5 `8012179cd4739a379519b5fb99c952a2`).
- The initial code review followed a dated Falcon draft specification and incorrectly treated `0x8915/17/19` as implemented sound-address bytes. It did correctly identify that the low pointer byte stores address bits 7..1 in their original bit positions (bit 0 zero), not shifted down. The DMA playback source field selects external clock (`01` in bits 2:1) and continuous mode (bit 0); the external divider remains off while the internal divider byte is preserved. DAC destination routing is not changed.
- Phase 3 attempt on #4: `dma_run_once=1` panicked before DMA start. DDB showed a bus error at virtual address `0xbeec915`, from `mb_bus_space_read_1(..., 0xbeec900, 0x15, ...)` in `fad_sysctl_dma_run`. #4 passed `0xffff8900` to `bus_space_map()` even though Falcon `STIO_PHYS` is `0x00ff8000`; this was a real bus-address bug and required correction.
- Kernel #5 used physical bus address `0x00ff8900`, built with `-O2 -Werror`, booted, and was staged/installed as `/netbsd` (staged MD5 `ae573f2b16b48af36715df3fc3f67ca5`). Its single `dma_run_once=1` attempt panicked at the same KVA `0xbeec915`, same `mb_bus_space_read_1(..., 0x15, ...)`, still before any DMA start or writes. The #4 mapping error was not the complete cause. The user provided panic photos; DDB shows the bus-error traceback from `fad_sysctl_dma_run` and prompt. No new test has run since.
- Documentation/source conflict: Atari's dated 1991 draft Falcon spec lists odd addresses `0x8915`, `0x8917`, and `0x8919` as upper-upper bytes of the sound frame base/counter/end. In contrast, EmuTOS's Falcon-capable `bios/dmasound.c` defines registers at `0xffff8900`, uses only the 3-byte start/counter/end registers at offsets `03/05/07`, `09/0b/0d`, and `0f/11/13`, and explicitly leaves offset `14` through `1f` as filler before Falcon track-control at `20`. Its `setbuffer()` writes only three low address bytes. The Atari Compendium likewise documents 24-bit pointers and its full memory map marks `0xFF8914–0xFF8919` N/A. EmuTOS is direct implementation evidence for the conventional Falcon sound-DMA register map. The #5 panic at offset `0x15` is explained by reading a reserved/filler byte; avoid accesses to `0x8915/17/19`. Keep DMA buffers inside ST-RAM and program only the standard 24-bit registers.
- Updated the diagnostic to use only 24-bit frame pointers and three-byte counter snapshots; no code path accesses offsets `0x15`, `0x17`, or `0x19`. Kernel #6 built successfully on the Falcon with `-O2 -Werror` on 20 November 2026. Build ID: `NetBSD 10.1 (FALCON_AUDIO_DIAG) #6`; build kernel MD5 `3a78ed3d6a1190c215f81c73935c39fd`. Kernel #5 was preserved at `/netbsd.pre-24bit-20261120` (MD5 `ae573f2b16b48af36715df3fc3f67ca5`). #6 was staged at `/netbsd.audio-measurement-20261120-24bit`, hash-verified against the build output, copied to `/netbsd`, and rebooted.
- Kernel #6 was verified running through the existing SSH master. Its silent 30-second sampler completed with status 0: 1,920 accepted samples, zero retries/snapshot failures/range errors, address `0xdd4c98` for every sample (base `0xdd4c78` + 32 bytes), and zero block boundaries/wraps. The 32-byte advance is only the depth of the DMA output FIFO; it does not demonstrate sustained playback or successful audio output.
- Review of the #6 sampler found why its result was inconclusive. It selected the DMA Playback source clock but left the DAC destination selector untouched, so the matrix was not explicitly configured for DMA-to-DAC. It also treated adjacent byte registers `SND_FDE` (`0x8934`) and `SND_FDI` (`0x8935`) as a word, clearing the external divider. EmuTOS's `devconnect_falcon()` confirms the DAC selector is the top nibble of `crossbar_dest` and the external divider is programmed as a byte. Kernel #7 corrected both issues, saved/restored the two crossbar registers and divider bytes, and completed a 30-second silent run. Results: status 0; 1,920 polls and accepted samples; 5 bounded retries; zero unstable snapshots, range errors, or ambiguous traversals; 750 block boundaries; 250 ring wraps; poll interval 10,253/15,622/15,625 µs min/avg/max; boundary-to-sample delay 45/7,767/15,464 µs min/avg/max. The address ranged from `0xdd4c80` to `0xdd9f14`, within the allocated ring `0xdd4c78–0xdd9f28`. The diagnostic logged that registers were restored and ST-RAM freed. This demonstrates continued address movement through the silent DMA-to-DAC pipeline at the 22.5792 MHz external clock with divide-by-2 (44.1 kHz); it does not verify audible output or waveform correctness because no audio output was connected. Kernel #7 was built with `-O2 -Werror`, ID `NetBSD 10.1 (FALCON_AUDIO_DIAG) #7`, MD5 `3b57785fbea43413240ef0a65a575496`; staged at `/netbsd.audio-measurement-20261120-dac-clock`. Kernel #6 remains backed up at `/netbsd.pre-dac-clock-20261120` (MD5 `3a78ed3d6a1190c215f81c73935c39fd`).
- Kernel #8's 3-second stereo triangle test completed with no DMA/address errors, but produced no audible tone. Kernel #9 enabled the crossbar as a CODEC adder input, preserved/restored the previous selector, and raised amplitude to 2048/32768 (about -24 dBFS). The bounded 3-second run completed with status 0, 192 polls/samples, 76 boundaries and 25 ring wraps, zero retries or address errors; the user heard clicks at start/stop but no tone. The user confirmed the headphones are on the Falcon headphone jack; the hardware routes DAC audio there and to the internal speaker path, so the physical connection is correct. Online source review confirms CODEC output attenuation is controlled separately: `0` is no attenuation/full level, with 15 steps of 1.5 dB. The 16-bit register is at `0x893A`, with left attenuation in bits 11–8 and right attenuation in bits 7–4. The Atari Compendium describes higher values as quieter; Linux's Atari Falcon driver also programs this output attenuation. The user clarifies that after reset the Falcon is normally at maximum output and volume is usually adjusted on the speaker system, so attenuation is not currently considered the leading cause of the earlier silence.
- Kernel #10 was tested with the external clock module removed. It explicitly selects internal 25.175 MHz for both DMA playback and CODEC, uses internal divider `1` for 49.17 kHz, and temporarily writes zero attenuation to both output channels, restoring original attenuation and all modified clock/routing registers afterward. The ~492 Hz tone is 3 seconds at -24 dBFS. It built on Falcon with `-O2 -Werror`, ID `NetBSD 10.1 (FALCON_AUDIO_DIAG) #10`, MD5 `4174f125ea36f3677289db5e70425203`, and is installed as `/netbsd`; kernel #9 was backed up at `/netbsd.pre-internal-clock-20261120` (MD5 `ca65fac2b329ead0e3175f04313fdb76`). Three #10 runs were audible and clean. Run 1: status 0, 192 polls/samples, 1 retry, zero unstable snapshots/range errors, 82 boundaries, 27 wraps, offsets 88–20960, interval 2,929/15,558/15,625 µs min/avg/max, boundary delay 122/7,667/15,537 µs. Run 2: status 0, 192 polls/samples, 2 retries, zero unstable snapshots/range errors, 82 boundaries, 27 wraps, offsets 136–21016, interval 4,801/15,568/15,706 µs, boundary delay 122/7,762/15,476 µs. Run 3: status 0, 192 polls/samples, no retries/unstable snapshots/range errors, 82 boundaries, 27 wraps, offsets 256–21156, interval 5,533/15,571/15,625 µs, boundary delay 223/7,852/15,456 µs. Every run reported registers restored and ST-RAM freed. The user confirmed three clean ~492 Hz tones with equal loudness on both channels. This confirms the audible internal-clock path.
- The user reconnected the external 22.5792 MHz module and reports that FreeMiNT automatically detects its presence. Kernel #11 explicitly selects external clock for DMA and CODEC, sets the external divider to `1` (divide-by-2 after the fixed 256 divider, yielding 44.1 kHz), routes DMA through the CODEC matrix, and restores the saved CODEC attenuation after the test. Its expected test tone is about 441.7 Hz at -24 dBFS for 3 seconds. The kernel built on Falcon with `-O2 -Werror`, ID `NetBSD 10.1 (FALCON_AUDIO_DIAG) #11`, MD5 `a6a3882efae57c60d9b44b145947bf54`; installed as `/netbsd`, with #10 preserved at `/netbsd.pre-external-clock-20261120` (MD5 `4174f125ea36f3677289db5e70425203`). Kernel #11 booted. The external-clock run completed with status 0, 192 polls/samples, 75 block boundaries, 25 wraps, zero retries/unstable snapshots/range errors, and reported register restoration and ST-RAM freeing. The user heard only start/stop clicks, no tone. DMA position progression at the expected external rate is not proof of a valid CODEC clock or audible DAC data path.
- Follow-up source review: the Falcon hardware specification describes the high nibble of `crossbar_src` as the CODEC transmit source clock selector; `01` means external clock, so kernel #11's `0x2000` selector is correct. EmuTOS's `0x6000` write occurs in its ADC/microphone source branch and is not evidence for the DMA playback configuration. The same specification says the CODEC must use continuous (non-handshake) clocking and identifies status values for invalid control field, invalid sync format, and serial clock out of range. Kernel #12 first captured AUX A input/status at `0x893c`, but the code mistakenly logged bits 3–0, which are the revision field. Its run had status 0, 192 polls/samples, 75 boundaries, 25 wraps, no DMA/address errors, and the user heard only clicks; the displayed `0x1` was not a CODEC error status. Kernel #13 corrects extraction to bits 7–4 (the documented status field), still reading before DMA start and immediately before DMA stop. Do not reset the CODEC before capturing this status. Kernel #13 built on Falcon with `-O2 -Werror`, ID `NetBSD 10.1 (FALCON_AUDIO_DIAG) #13`, MD5 `e73b6bb2eb97dfd9929ef3575289369b`; installed at `/netbsd` and staged at `/netbsd.audio-codec-status-fixed-20261120`. Kernel #12 is preserved at `/netbsd.pre-codec-status-fixed-20261120` (MD5 `ff9a61a54b6080d59403ee5850d6c06a`). Restart into #13 was initiated; verify its boot before running the external-clock tone diagnostic.
- References: [Atari Falcon030 Hardware Reference Guide](https://www.atarimania.com/documents/Atari-Falcon030-Developer-Support-Package.pdf) (CODEC/DAC outputs and clocking), [Atari Compendium: Falcon DMA sound](https://info-coach.fr/atari/software/_development/Atari-Compendium.pdf) (sound mode and playback), [Linux Atari Falcon sound driver](https://codebrowser.dev/linux/linux/sound/oss/dmasound/dmasound_atari.c.html) (track/mode selection, CODEC matrix source, and output attenuation), and [Atari Compendium XBIOS sound routines](https://www.yardley.cc/atari/compendium/atari-compendium-chapter-4-XBIOS.htm) (attenuation semantics).
- Kernel #13 external-clock tone result: CODEC status was `0` both before playback and immediately before stop; DMA reported status 0, 192 polls/samples, 78 boundaries, 26 wraps, no unstable snapshots, range errors, or ambiguous traversal. The user heard only “click–silence–click.” This excludes the three documented CODEC error-status conditions during the sampled window, but it does not establish that the DAC is unmuted or receiving the intended samples.
- Source review of the Falcon specification found an unmeasured control word: AUX A Control at `0x8938` includes a `mute` bit (bit 10, value 1 means mute). The diagnostic changes neither this register nor its prior setting. The next diagnostic revision now reads the word before setup and after routing is configured, and logs the active mute bit plus readback of attenuation, clock/routing selectors, mode, track, and external divider. This is observational; no mute/routing fix is applied until the actual register values are known. The same specification describes the CODEC DAC as consuming the first two 16-bit stereo samples, using the AUX A/B control words as each frame's CODEC control fields, and only supporting continuous (non-handshake) clock operation. [Falcon specification: sound matrix and CODEC control registers](https://mikrosk.github.io/sparrow/falcon_specification_19920826.html#section-6-2-switching-matrix).
- Kernel #14 built on Falcon with `-O2 -Werror` as `NetBSD 10.1 (FALCON_AUDIO_DIAG) #14`, MD5 `396f0adc59d412d68b4b83e29e2efa6b`. It logs the read-only AUX A control word before setup and after routing is configured, including mute bit 10, plus active attenuation, crossbar source/destination, mode, track, and external divider. It does not modify AUX A control. The image was staged at `/netbsd.audio-codec-snapshot-20261120`, copied to `/netbsd`, and verified against the staged image. Kernel #13 is preserved at `/netbsd.pre-codec-register-snapshot-20261120` (MD5 `e73b6bb2eb97dfd9929ef3575289369b`). Reboot was initiated; wait for the user to restore the existing SSH bridge and verify #14 before any further playback test.
- Kernel #14 booted and one external-clock test was run. Readback: AUX A control `0x388` before/active, mute bit 0; CODEC status 0; DAC attenuation 0; crossbar source `0x2003`, destination `0`; playback mode `0x40` (16-bit stereo), track `0`, external divider `1`. Completion: status 0, 192 polls/samples, 75 boundaries, 25 wraps, no retries, unstable snapshots, range errors, or ambiguous traversal. Registers were restored and ST-RAM freed. The user heard only clicks/silence. Thus the measured mute, level, external-clock selection, DMA mode, and DMA progression do not explain the missing audible samples. The diagnostic currently does not print readback of DAC Control `0x8937` (the matrix-to-CODEC enable bit); although it writes bit 1, that readback remains to be confirmed. Avoid changing clock or routing fields without a specific source-based reason.
- Kernel #15 adds readback of DAC Control `0x8937` before and after setting the matrix-to-CODEC enable bit. It built on Falcon with `-O2 -Werror` as `NetBSD 10.1 (FALCON_AUDIO_DIAG) #15`, MD5 `27c619ee5352cd5de24a44960f331da1`. The image is staged at `/netbsd.audio-dac-control-readback-20261120` and installed at `/netbsd`; #14 is preserved at `/netbsd.pre-dac-control-readback-20261120` (MD5 `396f0adc59d412d68b4b83e29e2efa6b`).
- Kernel #15 was confirmed running over the user's existing SSH master. Its external-clock 3-second tone test read `0x8937` as `0x3` both before and after configuration (matrix-to-CODEC enable bit 1 is set); AUX A control was `0x388` (mute bit 0), CODEC status `0`, DAC attenuation `0`, crossbar source/destination `0x2003/0`, mode `0x40`, track `0`, external divider `1`. DMA position advanced through 74 boundaries and 25 wraps, with 192 samples, zero retries/unstable snapshots/range errors; registers were restored and ST-RAM freed. User heard only click/silence. This confirms the documented matrix enable and successful DMA position progression but does not prove that the CODEC is receiving a valid external serial clock or converting the samples audibly.
- The user confirms the external-clock setup plays audio under FreeMiNT. Treat the clock module, connection, and analog output as a working baseline; a scope measurement is no longer the next step. The remaining fault is in the NetBSD playback setup or stream. FreeMiNT's `devconnect(src=0, dst bit 3, external clock, prescale=1, protocol=1)` API defines the equivalent intended route and rate; EmuTOS's implementation programs the DMA source's low crossbar field and external divider, selects the DMA source for the DAC destination, then enables the CODEC matrix adder input. The NetBSD diagnostic currently reports the corresponding values (`crossbar_src=0x2003`, `crossbar_dest=0`, external divider `1`, CODEC matrix bit set), but we have not yet captured a side-by-side live register snapshot from FreeMiNT while it is playing. The `0x2000` in `crossbar_src` belongs to the separate ADC source field and was preserved from the machine's prior register state; don't interpret it as proof of CODEC clock selection. Next compare the live FreeMiNT register image and initialization sequence with NetBSD, especially `0x8937` low bits and all DMA mode/track settings, before changing another field. Sources: [FreeMiNT XBIOS `devconnect` documentation](https://freemint.github.io/tos.hyp/en/xbios_sound.html), [EmuTOS Falcon DMA sound implementation](https://raw.githubusercontent.com/emutos/emutos/master/bios/dmasound.c), [Atari Falcon030 Developer Support Package](https://www.atarimania.com/documents/Atari-Falcon030-Developer-Support-Package.pdf), [Falcon specification, DAC and CODEC control](https://mikrosk.github.io/sparrow/falcon_specification_19920826.html#section-6-2-switching-matrix).


## Playback driver build — 23 November 2026

- Added the playback-only `audio(4)` driver in `kernel/falcon_audio.c` and the Atari attachment/configuration changes in `kernel/netbsd-10.1-integration.patch`. It uses the internal clock, 16-bit signed big-endian stereo PCM at 49,170 Hz, ST-RAM buffers, the 24-bit DMA position counter, and bounded polling callbacks. It provides stereo DAC attenuation controls. Capture and external-clock selection are excluded.
- The driver and dedicated kernel built and linked with `-O2 -Werror`. Build ID: `NetBSD 10.1 (FALCON_AUDIO_PLAYBACK) #2`; MD5 `42b5f80be5756376a146a402e73a33c9`. Kernel path on the Falcon: `/usr/src/sys/arch/atari/compile/FALCON_AUDIO_PLAYBACK/netbsd`.
- The embedded config was checked: it attaches `falcon_audio0 at mainbus0` and `audio* at audiobus?`; the old `fadiag` allocation-test pseudo-device is absent. The image is staged separately at `/netbsd.audio-playback-20261123` with a checksum matching the build output. It has not replaced `/netbsd` or been booted. Next is a bounded ordinary userspace PCM playback check through the headphone jack, followed by callback progression, clean stop, and reopen checks.

## Runtime attachment check — 14 December 2026

- The Falcon was reachable over the existing SSH master and reported `NetBSD falcon 10.1 NetBSD 10.1 (FALCON_AUDIO_PLAYBACK) #8` from `uname -a`.
- Read-only `/usr/bin/audioctl -a` reported `name=Falcon DMA`, `version=1.0`, and `config=internal-clock`. The advertised formats include `slinear_be:16*` (signed 16-bit big-endian PCM). At the time of capture `play.open=0` and `play.active=0`.
- This confirms that the playback driver is booted, attached to `audio(4)`, and advertises its intended PCM format. It does not yet verify an ordinary userspace stream, DMA callback/refill cadence, or stop/reopen behavior. External-clock selection and audio capture remain outside the driver scope.
- The project owner reports using the Falcon's USB and audio support for several days with very stable operation. This is useful field experience on this machine; workload details and broader hardware coverage have not been recorded.
