/*	$NetBSD$	*/

/*
 * Copyright (c) 2026 Michal Pavlis.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDER "AS IS" AND ANY EXPRESS
 * OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER BE LIABLE FOR ANY
 * DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH
 * DAMAGE.
 */

/*
 * Temporary, opt-in ST-RAM and DMA-position/audio diagnostic for Atari Falcon
 * audio. Compile only into the dedicated FALCON_AUDIO_DIAG kernel.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/types.h>
#include <sys/device.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/callout.h>
#include <sys/timevar.h>
#include <sys/bus.h>
#include <machine/iomap.h>
#include <machine/bus_funcs.h>

#include <atari/atari/stalloc.h>
#include <atari/atari/device.h>

#define FAD_ALLOC_BYTES	(3 * 7056)
#define FAD_DMA_LIMIT	0x01000000U
#define FAD_BLOCK_BYTES	7056
#define FAD_RING_BYTES	(3 * FAD_BLOCK_BYTES)
#define FAD_DMA_BYTES_PER_SEC	(44100 * 2 * 2)
#define FAD_TEST_SECONDS	3
#define FAD_TONE_AMPLITUDE	2048
#define FAD_TONE_CYCLES	53
#define FAD_RING_FRAMES	(FAD_RING_BYTES / 4)
/*
 * bus_space_map() takes a bus physical address, not the CPU-visible
 * sign-extended Atari I/O address.  Falcon ST-I/O is physically at 0x00ff8000
 * (STIO_PHYS in atari/include/iomap.h), so sound DMA registers start at
 * 0x00ff8900 here.  Passing 0xffff8900 maps the wrong physical page and
 * faults on the first register access.
 */
#define FAD_SOUND_BASE	0x00ff8900U
#define FAD_SOUND_SIZE	0x40

#define FAD_R_INT_CTRL	0x00
#define FAD_R_DMA_CTRL	0x01
#define FAD_R_BASE_HI	0x03
#define FAD_R_BASE_MID	0x05
#define FAD_R_BASE_LO	0x07
#define FAD_R_ADDR_HI	0x09
#define FAD_R_ADDR_MID	0x0b
#define FAD_R_ADDR_LO	0x0d
#define FAD_R_END_HI	0x0f
#define FAD_R_END_MID	0x11
#define FAD_R_END_LO	0x13
#define FAD_R_TRACK	0x20
#define FAD_R_MODE	0x21
#define FAD_R_CBAR_SRC	0x30
#define FAD_R_CBAR_DEST	0x32
#define FAD_R_EXT_DIV	0x34
#define FAD_R_INT_DIV	0x35
#define FAD_R_CODEC_SRC	0x37
#define FAD_R_CODEC_CTRL	0x38
#define FAD_R_CODEC_ATT	0x3a
#define FAD_R_CODEC_STATUS	0x3c

#define FAD_DMA_ENABLE	0x01
#define FAD_DMA_REPEAT	0x02
#define FAD_DMA_ACTIVE	0x11
#define FAD_MODE_16BIT_STEREO	0x40
#define FAD_CBAR_DMA_MASK	0x0007
#define FAD_CBAR_DMA_EXTERNAL_NOHS	0x0003
#define FAD_CBAR_CODEC_CLOCK_MASK	0x6000
#define FAD_CBAR_CODEC_CLOCK_EXTERNAL	0x2000
#define FAD_CBAR_DAC_SOURCE_MASK	0xf000
#define FAD_CBAR_DAC_DMA	0x0000
#define FAD_EXTERNAL_DIV_44K1	0x01
#define FAD_CODEC_SRC_MATRIX	0x02
#define FAD_SNAPSHOT_RETRIES	8

struct fad_sound_regs {
	uint8_t int_ctrl;
	uint8_t dma_ctrl;
	uint8_t base_hi, base_mid, base_lo;
	uint8_t end_hi, end_mid, end_lo;
	uint8_t track, mode;
	uint8_t ext_div, int_div, codec_src;
	uint16_t codec_att;
	uint16_t cbar_src;
	uint16_t cbar_dest;
};

static int fad_last_status = -1;
static int fad_last_phys_base = -1;
static int fad_last_phys_end = -1;
static int fad_last_bytes;
static int fad_dma_status;
static int fad_dma_polls;
static int fad_dma_samples;
static int fad_dma_retries;
static int fad_dma_snapshot_failures;
static int fad_dma_out_of_range;
static int fad_dma_boundaries;
static int fad_dma_wraps;
static int fad_dma_ambiguous;
static int fad_dma_first_addr;
static int fad_dma_last_addr;
static int fad_dma_min_offset;
static int fad_dma_max_offset;
static int fad_dma_max_poll_usec;
static int fad_dma_max_boundary_delay_usec;
static int fad_dma_running;
static int fad_dma_hz;
static int fad_dma_min_poll_usec;
static int fad_dma_total_poll_usec;
static int fad_dma_max_sample_usec;
static int fad_dma_min_boundary_delay_usec;
static int fad_dma_total_boundary_delay_usec;
static int fad_codec_status_before;
static int fad_codec_status_after;
static int fad_codec_ctrl_before;
static int fad_codec_ctrl_active;

static bus_space_tag_t fad_bst;
static bus_space_handle_t fad_bsh;
static callout_t fad_callout;
static void *fad_buf;
static uint32_t fad_phys_base;
static struct fad_sound_regs fad_saved_regs;
static struct timespec fad_prev_time;
static struct timespec fad_last_position_time;
static uint32_t fad_prev_offset;
static int fad_prev_valid;
static int fad_have_time;

/*
 * Fill a repeated-ring-compatible, low-level (~-24 dBFS) 441.7 Hz triangle.
 * Choosing 53 cycles per ring avoids a phase discontinuity at ring wrap.
 * The Falcon CPU is big-endian, matching the 16-bit stereo DAC format.
 */
static void
fad_fill_tone(void *buffer)
{
	int16_t *pcm = buffer;
	int32_t sample;
	uint32_t frame, phase;
	const uint32_t half = FAD_RING_FRAMES / 2;

	for (frame = 0; frame < FAD_RING_FRAMES; frame++) {
		phase = (frame * FAD_TONE_CYCLES) % FAD_RING_FRAMES;
		if (phase < half)
			sample = -FAD_TONE_AMPLITUDE +
			    (int32_t)(phase * (2 * FAD_TONE_AMPLITUDE)) / half;
		else
			sample = FAD_TONE_AMPLITUDE -
			    (int32_t)((phase - half) *
			    (2 * FAD_TONE_AMPLITUDE)) / half;
		pcm[frame * 2] = (int16_t)sample;
		pcm[frame * 2 + 1] = (int16_t)sample;
	}
}

static int fad_sysctl_alloc(SYSCTLFN_ARGS);
static int fad_sysctl_dma_run(SYSCTLFN_ARGS);
static void fad_dma_poll(void *);
static void fad_dma_finish(int);
static uint8_t fad_read_1(bus_size_t);
static void fad_write_1(bus_size_t, uint8_t);
static uint32_t fad_read_counter(int *);
static int fad_address_offset(uint32_t, uint32_t *);
static int fad_elapsed_usec(const struct timespec *, const struct timespec *);
static void fad_write_pointer(bus_size_t, bus_size_t, bus_size_t,
	uint32_t);

static uint8_t
fad_read_1(bus_size_t reg)
{
	return bus_space_read_1(fad_bst, fad_bsh, reg);
}

static void
fad_write_1(bus_size_t reg, uint8_t value)
{
	bus_space_write_1(fad_bst, fad_bsh, reg, value);
}

static void
fad_write_pointer(bus_size_t hi, bus_size_t mid, bus_size_t lo,
	uint32_t address)
{
	/* Falcon sound pointers use the three documented low address bytes. */
	fad_write_1(hi, (address >> 16) & 0xff);
	fad_write_1(mid, (address >> 8) & 0xff);
	/* The low register carries address bits 7..1; bit 0 is always zero. */
	fad_write_1(lo, address & 0xfe);
}

static uint32_t
fad_read_counter(int *retries)
{
	uint8_t a, b, c, c2, b2;
	int i;

	for (i = 0; i < FAD_SNAPSHOT_RETRIES; i++) {
		a = fad_read_1(FAD_R_ADDR_HI);
		b = fad_read_1(FAD_R_ADDR_MID);
		c = fad_read_1(FAD_R_ADDR_LO);
		c2 = fad_read_1(FAD_R_ADDR_MID);
		b2 = fad_read_1(FAD_R_ADDR_HI);
		if (a == b2 && b == c2) {
			*retries += i;
			return ((uint32_t)a << 16) | ((uint32_t)b << 8) |
			    (c & 0xfe);
		}
	}
	*retries += FAD_SNAPSHOT_RETRIES;
	return UINT32_MAX;
}

static int
fad_address_offset(uint32_t address, uint32_t *offset)
{
	uint32_t end;

	end = fad_phys_base + FAD_RING_BYTES;
	if (address == end) {
		*offset = 0;
		return 0;
	}
	if (address < fad_phys_base || address >= end)
		return ERANGE;
	*offset = address - fad_phys_base;
	return 0;
}

static int
fad_elapsed_usec(const struct timespec *newer, const struct timespec *older)
{
	int64_t nsec;

	nsec = ((int64_t)newer->tv_sec - older->tv_sec) * 1000000000LL +
	    newer->tv_nsec - older->tv_nsec;
	if (nsec < 0)
		return 0;
	if (nsec / 1000 > INT_MAX)
		return INT_MAX;
	return nsec / 1000;
}

void fadiagattach(int);

void
fadiagattach(int num)
{
	callout_init(&fad_callout, CALLOUT_MPSAFE);
	printf("%s: %d instance(s), ST-RAM allocation diagnostic available via sysctl\n",
	    __func__, num);
}

static int
fad_sysctl_dma_run(SYSCTLFN_ARGS)
{
	struct sysctlnode node;
	void *phys_addr;
	uintptr_t pa;
	uint16_t cbar;
	int trigger, error, codec_src_active;

	node = *rnode;
	trigger = 0;
	node.sysctl_data = &trigger;
	error = sysctl_lookup(SYSCTLFN_CALL(&node));
	if (error || newp == NULL)
		return error;
	if (trigger != 1)
		return EINVAL;
	if (fad_dma_running)
		return EBUSY;

	fad_dma_status = EINPROGRESS;
	fad_dma_polls = fad_dma_samples = fad_dma_retries = 0;
	fad_dma_snapshot_failures = fad_dma_out_of_range = 0;
	fad_dma_boundaries = fad_dma_wraps = fad_dma_ambiguous = 0;
	fad_dma_first_addr = fad_dma_last_addr = -1;
	fad_dma_min_offset = FAD_RING_BYTES;
	fad_dma_max_offset = 0;
	fad_dma_max_poll_usec = fad_dma_min_poll_usec = 0;
	fad_dma_total_poll_usec = fad_dma_max_sample_usec = 0;
	fad_dma_max_boundary_delay_usec = 0;
	fad_dma_min_boundary_delay_usec = INT_MAX;
	fad_dma_total_boundary_delay_usec = 0;
	fad_prev_valid = fad_have_time = 0;

	/* Map byte-wide Falcon sound registers through the Atari mainbus. */
	if (fad_bst == NULL) {
		fad_bst = mb_alloc_bus_space_tag();
		if (fad_bst == NULL) {
			fad_dma_status = ENOMEM;
			return 0;
		}
	}
	fad_bst->stride = 0;
	error = bus_space_map(fad_bst, FAD_SOUND_BASE, FAD_SOUND_SIZE, 0,
	    &fad_bsh);
	if (error) {
		fad_dma_status = error;
		return 0;
	}

	/* Refuse to disturb an active playback or record stream. */
	fad_saved_regs.dma_ctrl = fad_read_1(FAD_R_DMA_CTRL);
	if ((fad_saved_regs.dma_ctrl & FAD_DMA_ACTIVE) != 0 ||
	    (fad_saved_regs.dma_ctrl & 0x80) != 0) {
		bus_space_unmap(fad_bst, fad_bsh, FAD_SOUND_SIZE);
		fad_dma_status = EBUSY;
		return 0;
	}

	phys_addr = NULL;
	fad_buf = alloc_stmem(FAD_RING_BYTES, &phys_addr);
	if (fad_buf == NULL) {
		bus_space_unmap(fad_bst, fad_bsh, FAD_SOUND_SIZE);
		fad_dma_status = ENOMEM;
		return 0;
	}
	pa = (uintptr_t)phys_addr;
	if ((pa & 3) != 0 || pa >= FAD_DMA_LIMIT ||
	    FAD_RING_BYTES >= FAD_DMA_LIMIT - pa ||
	    (pa + FAD_RING_BYTES) > 0x100000000ULL) {
		free_stmem(fad_buf);
		fad_buf = NULL;
		bus_space_unmap(fad_bst, fad_bsh, FAD_SOUND_SIZE);
		fad_dma_status = ERANGE;
		return 0;
	}
	fad_phys_base = (uint32_t)pa;
	fad_fill_tone(fad_buf);

	/* Save only registers this one-shot diagnostic will modify. */
	fad_saved_regs.int_ctrl = fad_read_1(FAD_R_INT_CTRL);
	fad_saved_regs.base_hi = fad_read_1(FAD_R_BASE_HI);
	fad_saved_regs.base_mid = fad_read_1(FAD_R_BASE_MID);
	fad_saved_regs.base_lo = fad_read_1(FAD_R_BASE_LO);
	fad_saved_regs.end_hi = fad_read_1(FAD_R_END_HI);
	fad_saved_regs.end_mid = fad_read_1(FAD_R_END_MID);
	fad_saved_regs.end_lo = fad_read_1(FAD_R_END_LO);
	fad_saved_regs.track = fad_read_1(FAD_R_TRACK);
	fad_saved_regs.mode = fad_read_1(FAD_R_MODE);
	fad_saved_regs.ext_div = fad_read_1(FAD_R_EXT_DIV);
	fad_saved_regs.int_div = fad_read_1(FAD_R_INT_DIV);
	fad_saved_regs.cbar_src = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CBAR_SRC);
	fad_saved_regs.cbar_dest = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CBAR_DEST);
	fad_saved_regs.codec_src = fad_read_1(FAD_R_CODEC_SRC);
	fad_saved_regs.codec_att = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CODEC_ATT);
	fad_codec_status_before = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CODEC_STATUS) >> 4 & 0x000f;
	fad_codec_ctrl_before = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CODEC_CTRL);

	/* Select external 22.5792 MHz / 2 / 256 = 44.1 kHz for DMA and CODEC. */
	fad_write_1(FAD_R_INT_CTRL, 0);
	fad_write_1(FAD_R_DMA_CTRL, 0);
	fad_write_pointer(FAD_R_BASE_HI, FAD_R_BASE_MID, FAD_R_BASE_LO,
	    fad_phys_base);
	fad_write_pointer(FAD_R_END_HI, FAD_R_END_MID, FAD_R_END_LO,
	    fad_phys_base + FAD_RING_BYTES);
	fad_write_1(FAD_R_TRACK, 0); /* one stereo track; monitor track 0 */
	fad_write_1(FAD_R_MODE, FAD_MODE_16BIT_STEREO);
	fad_write_1(FAD_R_EXT_DIV, FAD_EXTERNAL_DIV_44K1);
	cbar = (fad_saved_regs.cbar_src & ~FAD_CBAR_DMA_MASK) |
	    FAD_CBAR_DMA_EXTERNAL_NOHS;
	cbar = (cbar & ~FAD_CBAR_CODEC_CLOCK_MASK) |
	    FAD_CBAR_CODEC_CLOCK_EXTERNAL;
	bus_space_write_2(fad_bst, fad_bsh, FAD_R_CBAR_SRC, cbar);
	cbar = (fad_saved_regs.cbar_dest & ~FAD_CBAR_DAC_SOURCE_MASK) |
	    FAD_CBAR_DAC_DMA;
	bus_space_write_2(fad_bst, fad_bsh, FAD_R_CBAR_DEST, cbar);
	fad_write_1(FAD_R_CODEC_SRC,
	    fad_saved_regs.codec_src | FAD_CODEC_SRC_MATRIX);
	codec_src_active = fad_read_1(FAD_R_CODEC_SRC);
	/* XBIOS attenuation 0 means full output level; save and restore it. */
	bus_space_write_2(fad_bst, fad_bsh, FAD_R_CODEC_ATT, 0);
	/* Read, but do not alter, the CODEC control word (includes mute bit). */
	fad_codec_ctrl_active = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CODEC_CTRL);

	fad_dma_hz = hz;
	if (fad_dma_hz <= 0) {
		free_stmem(fad_buf);
		fad_buf = NULL;
		bus_space_unmap(fad_bst, fad_bsh, FAD_SOUND_SIZE);
		fad_dma_status = EINVAL;
		return 0;
	}
	fad_dma_running = 1;
	fad_dma_status = 0;
	fad_write_1(FAD_R_DMA_CTRL, FAD_DMA_ENABLE | FAD_DMA_REPEAT);
	callout_reset(&fad_callout, 1, fad_dma_poll, NULL);
	printf("falcon_audio_diag: DAC control before/active=%#x/%#x (matrix=%d); CODEC control before/active=%#x/%#x (mute=%d); CODEC status before=%#x, attenuation active=%#x; DMA route src/dest=%#x/%#x mode=%#x track=%#x ext-div=%#x\n",
	    fad_saved_regs.codec_src, codec_src_active,
	    (codec_src_active & FAD_CODEC_SRC_MATRIX) != 0,
	    fad_codec_ctrl_before, fad_codec_ctrl_active,
	    (fad_codec_ctrl_active >> 10) & 1, fad_codec_status_before,
	    bus_space_read_2(fad_bst, fad_bsh, FAD_R_CODEC_ATT),
	    bus_space_read_2(fad_bst, fad_bsh, FAD_R_CBAR_SRC),
	    bus_space_read_2(fad_bst, fad_bsh, FAD_R_CBAR_DEST),
	    fad_read_1(FAD_R_MODE), fad_read_1(FAD_R_TRACK),
	    fad_read_1(FAD_R_EXT_DIV));
	printf("falcon_audio_diag: low-level 441.7 Hz stereo tone started base=%#lx end=%#lx bytes=%u duration=%u s amplitude=%d; DMA and CODEC use external 44.1 kHz clock, output attenuation 0\n",
	    (u_long)fad_phys_base, (u_long)(fad_phys_base + FAD_RING_BYTES),
	    (unsigned int)FAD_RING_BYTES, (unsigned int)FAD_TEST_SECONDS,
	    FAD_TONE_AMPLITUDE);
	return 0;
}

static void
fad_dma_poll(void *arg)
{
	struct timespec now, sample_start, sample_end;
	uint32_t address, offset, distance, total;
	int retries, interval, position_interval, sample_usec, crossed, delay;

	(void)arg;
	if (!fad_dma_running)
		return;
	getnanouptime(&now);
	interval = fad_have_time ? fad_elapsed_usec(&now, &fad_prev_time) : 0;
	fad_prev_time = now;
	fad_have_time = 1;
	fad_dma_polls++;
	if (interval != 0) {
		if (fad_dma_min_poll_usec == 0 || interval < fad_dma_min_poll_usec)
			fad_dma_min_poll_usec = interval;
		if (interval > fad_dma_max_poll_usec)
			fad_dma_max_poll_usec = interval;
		fad_dma_total_poll_usec += interval;
	}

	retries = 0;
	getnanouptime(&sample_start);
	address = fad_read_counter(&retries);
	getnanouptime(&sample_end);
	sample_usec = fad_elapsed_usec(&sample_end, &sample_start);
	fad_dma_retries += retries;
	if (address == UINT32_MAX) {
		fad_dma_snapshot_failures++;
		goto next;
	}
	if (fad_address_offset(address, &offset) != 0) {
		fad_dma_out_of_range++;
		goto next;
	}
	fad_dma_samples++;
	if (fad_dma_first_addr < 0)
		fad_dma_first_addr = (int)address;
	fad_dma_last_addr = (int)address;
	if (offset < (uint32_t)fad_dma_min_offset)
		fad_dma_min_offset = (int)offset;
	if (offset > (uint32_t)fad_dma_max_offset)
		fad_dma_max_offset = (int)offset;
	if (sample_usec > fad_dma_max_sample_usec)
		fad_dma_max_sample_usec = sample_usec;

	if (fad_prev_valid) {
		position_interval = fad_elapsed_usec(&sample_end,
		    &fad_last_position_time);
		if ((uint64_t)position_interval * FAD_DMA_BYTES_PER_SEC >=
		    (uint64_t)FAD_RING_BYTES * 1000000ULL) {
			fad_dma_ambiguous++;
		} else {
			distance = offset >= fad_prev_offset ? offset - fad_prev_offset :
			    FAD_RING_BYTES - fad_prev_offset + offset;
			if (offset < fad_prev_offset)
				fad_dma_wraps++;
			total = fad_prev_offset + distance;
			crossed = total / FAD_BLOCK_BYTES -
			    fad_prev_offset / FAD_BLOCK_BYTES;
			fad_dma_boundaries += crossed;
			if (crossed != 0) {
				delay = (offset % FAD_BLOCK_BYTES) * 1000000 /
				    FAD_DMA_BYTES_PER_SEC;
				if (delay < fad_dma_min_boundary_delay_usec)
					fad_dma_min_boundary_delay_usec = delay;
				if (delay + (crossed - 1) * 40000 >
				    fad_dma_max_boundary_delay_usec)
					fad_dma_max_boundary_delay_usec = delay +
					    (crossed - 1) * 40000;
				fad_dma_total_boundary_delay_usec += delay * crossed +
				    crossed * (crossed - 1) / 2 * 40000;
			}
		}
	}
	fad_prev_offset = offset;
	fad_last_position_time = sample_end;
	fad_prev_valid = 1;

next:
	if (fad_dma_polls >= FAD_TEST_SECONDS * fad_dma_hz) {
		fad_dma_finish(0);
		return;
	}
	callout_reset(&fad_callout, 1, fad_dma_poll, NULL);
}

static void
fad_dma_finish(int status)
{
	int avg_poll, avg_boundary;

	if (!fad_dma_running)
		return;
	/* AUX A input/status is read-only; sample before stopping DMA. */
	fad_codec_status_after = bus_space_read_2(fad_bst, fad_bsh,
	    FAD_R_CODEC_STATUS) >> 4 & 0x000f;
	/* Stop first; then restore the state changed by the diagnostic. */
	fad_write_1(FAD_R_DMA_CTRL, 0);
	fad_write_1(FAD_R_INT_CTRL, fad_saved_regs.int_ctrl);
	fad_write_1(FAD_R_BASE_HI, fad_saved_regs.base_hi);
	fad_write_1(FAD_R_BASE_MID, fad_saved_regs.base_mid);
	fad_write_1(FAD_R_BASE_LO, fad_saved_regs.base_lo);
	fad_write_1(FAD_R_END_HI, fad_saved_regs.end_hi);
	fad_write_1(FAD_R_END_MID, fad_saved_regs.end_mid);
	fad_write_1(FAD_R_END_LO, fad_saved_regs.end_lo);
	fad_write_1(FAD_R_TRACK, fad_saved_regs.track);
	fad_write_1(FAD_R_MODE, fad_saved_regs.mode);
	fad_write_1(FAD_R_EXT_DIV, fad_saved_regs.ext_div);
	fad_write_1(FAD_R_INT_DIV, fad_saved_regs.int_div);
	bus_space_write_2(fad_bst, fad_bsh, FAD_R_CBAR_SRC,
	    fad_saved_regs.cbar_src);
	bus_space_write_2(fad_bst, fad_bsh, FAD_R_CBAR_DEST,
	    fad_saved_regs.cbar_dest);
	fad_write_1(FAD_R_CODEC_SRC, fad_saved_regs.codec_src);
	bus_space_write_2(fad_bst, fad_bsh, FAD_R_CODEC_ATT,
	    fad_saved_regs.codec_att);
	fad_write_1(FAD_R_DMA_CTRL, fad_saved_regs.dma_ctrl);
	fad_dma_running = 0;
	bus_space_unmap(fad_bst, fad_bsh, FAD_SOUND_SIZE);
	free_stmem(fad_buf);
	fad_buf = NULL;
	avg_poll = fad_dma_polls > 1 ? fad_dma_total_poll_usec /
	    (fad_dma_polls - 1) : 0;
	avg_boundary = fad_dma_boundaries != 0 ?
	    fad_dma_total_boundary_delay_usec / fad_dma_boundaries : 0;
	if (status == 0 && (fad_dma_snapshot_failures != 0 ||
	    fad_dma_out_of_range != 0 || fad_dma_ambiguous != 0))
		status = EIO;
	fad_dma_status = status;
	printf("falcon_audio_diag: DMA position run done status=%d codec-status[before/after]=%#x/%#x polls=%d samples=%d retries=%d unstable=%d range-errors=%d addr=%#x..%#x boundaries=%d wraps=%d ambiguous=%d offsets=%d..%d poll-usec[min/avg/max]=%d/%d/%d sample-max-usec=%d boundary-delay-usec[min/avg/max]=%d/%d/%d; registers restored and ST-RAM freed\n",
	    status, fad_codec_status_before, fad_codec_status_after,
	    fad_dma_polls, fad_dma_samples, fad_dma_retries,
	    fad_dma_snapshot_failures, fad_dma_out_of_range,
	    fad_dma_first_addr, fad_dma_last_addr, fad_dma_boundaries,
	    fad_dma_wraps, fad_dma_ambiguous,
	    fad_dma_min_offset, fad_dma_max_offset, fad_dma_min_poll_usec,
	    avg_poll, fad_dma_max_poll_usec, fad_dma_max_sample_usec,
	    fad_dma_min_boundary_delay_usec == INT_MAX ? 0 :
	    fad_dma_min_boundary_delay_usec, avg_boundary,
	    fad_dma_max_boundary_delay_usec);
}

static int
fad_sysctl_alloc(SYSCTLFN_ARGS)
{
	struct sysctlnode node;
	void *phys_addr, *kva;
	uintptr_t pa, end;
	int trigger, error;

	node = *rnode;
	trigger = 0;
	node.sysctl_data = &trigger;
	error = sysctl_lookup(SYSCTLFN_CALL(&node));
	if (error || newp == NULL)
		return error;
	if (trigger != 1)
		return EINVAL;

	/* Reset result before each manually requested single allocation. */
	fad_last_status = EIO;
	fad_last_phys_base = -1;
	fad_last_phys_end = -1;
	fad_last_bytes = 0;
	phys_addr = NULL;
	kva = alloc_stmem(FAD_ALLOC_BYTES, &phys_addr);
	if (kva == NULL) {
		fad_last_status = ENOMEM;
		printf("falcon_audio_diag: ST-RAM allocation of %u bytes failed\n",
		    (unsigned int)FAD_ALLOC_BYTES);
		return 0;
	}

	pa = (uintptr_t)phys_addr;
	fad_last_bytes = FAD_ALLOC_BYTES;
	if ((pa & 3) != 0 || (FAD_ALLOC_BYTES & 3) != 0 ||
	    pa >= FAD_DMA_LIMIT || FAD_ALLOC_BYTES > FAD_DMA_LIMIT - pa) {
		fad_last_status = ERANGE;
	} else {
		end = pa + FAD_ALLOC_BYTES;
		fad_last_phys_base = (int)pa;
		fad_last_phys_end = (int)end;
		fad_last_status = 0;
	}

	if (fad_last_status == 0) {
		printf("falcon_audio_diag: alloc kva=%p pa=%#lx end=%#lx bytes=%u status=0\n",
		    kva, (u_long)pa, (u_long)end,
		    (unsigned int)FAD_ALLOC_BYTES);
	} else {
		printf("falcon_audio_diag: alloc kva=%p pa=%#lx bytes=%u status=%d (out of DMA range)\n",
		    kva, (u_long)pa, (unsigned int)FAD_ALLOC_BYTES,
		    fad_last_status);
	}
	free_stmem(kva);

	return 0;
}

SYSCTL_SETUP(sysctl_hw_falcon_audio_diag_setup,
    "sysctl hw.falcon_audio_diag setup")
{
	const struct sysctlnode *rnode;
	int error;

	error = sysctl_createv(clog, 0, NULL, &rnode,
	    CTLFLAG_PERMANENT, CTLTYPE_NODE, "falcon_audio_diag",
	    SYSCTL_DESCR("temporary Falcon audio diagnostics"),
	    NULL, 0, NULL, 0, CTL_HW, CTL_CREATE, CTL_EOL);
	if (error)
		goto fail;

	error = sysctl_createv(clog, 0, &rnode, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READWRITE, CTLTYPE_INT, "alloc_once",
	    SYSCTL_DESCR("write 1 to allocate and free one ST-RAM test ring"),
	    fad_sysctl_alloc, 0, NULL, 0, CTL_CREATE, CTL_EOL);
	if (error)
		goto fail;

	error = sysctl_createv(clog, 0, &rnode, NULL,
	    CTLFLAG_PERMANENT | CTLFLAG_READWRITE, CTLTYPE_INT, "dma_run_once",
	    SYSCTL_DESCR("write 1 to run a silent 30-second DMA position diagnostic"),
	    fad_sysctl_dma_run, 0, NULL, 0, CTL_CREATE, CTL_EOL);
	if (error)
		goto fail;

#define FAD_RESULT_NODE(name, data) \
	error = sysctl_createv(clog, 0, &rnode, NULL, \
	    CTLFLAG_PERMANENT, CTLTYPE_INT, name, SYSCTL_DESCR(name), \
	    NULL, 0, data, sizeof(*(data)), CTL_CREATE, CTL_EOL); \
	if (error) \
		goto fail

	FAD_RESULT_NODE("last_status", &fad_last_status);
	FAD_RESULT_NODE("last_phys_base", &fad_last_phys_base);
	FAD_RESULT_NODE("last_phys_end", &fad_last_phys_end);
	FAD_RESULT_NODE("last_bytes", &fad_last_bytes);
	FAD_RESULT_NODE("dma_status", &fad_dma_status);
	FAD_RESULT_NODE("dma_running", &fad_dma_running);
	FAD_RESULT_NODE("dma_polls", &fad_dma_polls);
	FAD_RESULT_NODE("dma_samples", &fad_dma_samples);
	FAD_RESULT_NODE("dma_retries", &fad_dma_retries);
	FAD_RESULT_NODE("dma_snapshot_failures", &fad_dma_snapshot_failures);
	FAD_RESULT_NODE("dma_out_of_range", &fad_dma_out_of_range);
	FAD_RESULT_NODE("dma_boundaries", &fad_dma_boundaries);
	FAD_RESULT_NODE("dma_wraps", &fad_dma_wraps);
	FAD_RESULT_NODE("dma_ambiguous", &fad_dma_ambiguous);
	FAD_RESULT_NODE("dma_max_poll_usec", &fad_dma_max_poll_usec);
	FAD_RESULT_NODE("dma_max_sample_usec", &fad_dma_max_sample_usec);
#undef FAD_RESULT_NODE

	return;
fail:
	aprint_error("%s: sysctl_createv failed (err = %d)\n", __func__, error);
}
