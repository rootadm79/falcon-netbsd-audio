/*	$NetBSD$	*/

/*-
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
 * Atari Falcon playback-only audio(4) driver.
 *
 * The first version intentionally supports only 16-bit signed BE stereo
 * playback through the verified internal-clock path. Input, external clock
 * selection, and DSP audio are not supported.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/types.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/device.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/kmem.h>
#include <sys/mutex.h>
#include <sys/systm.h>
#include <sys/timevar.h>

#include <sys/audioio.h>
#include <dev/audio/audio_if.h>

#include <machine/bus_funcs.h>
#include <machine/iomap.h>

#include <atari/atari/device.h>
#include <atari/atari/stalloc.h>

#define FA_SOUND_BASE           0x00ff8900U
#define FA_SOUND_SIZE           0x40
#define FA_DMA_LIMIT            0x01000000U
#define FA_SAMPLE_RATE          49170
#define FA_SAMPLE_BYTES         4       /* 16-bit stereo frame */
#define FA_MIN_BLOCKS           3
#define FA_POLL_TICKS           1
#define FA_SNAPSHOT_RETRIES     8

#define FA_R_INT_CTRL           0x00
#define FA_R_DMA_CTRL           0x01
#define FA_R_BASE_HI            0x03
#define FA_R_BASE_MID           0x05
#define FA_R_BASE_LO            0x07
#define FA_R_ADDR_HI            0x09
#define FA_R_ADDR_MID           0x0b
#define FA_R_ADDR_LO            0x0d
#define FA_R_END_HI             0x0f
#define FA_R_END_MID            0x11
#define FA_R_END_LO             0x13
#define FA_R_TRACK              0x20
#define FA_R_MODE               0x21
#define FA_R_CBAR_SRC           0x30
#define FA_R_CBAR_DEST          0x32
#define FA_R_INT_DIV            0x35
#define FA_R_CODEC_SRC          0x37
#define FA_R_CODEC_ATT          0x3a

#define FA_DMA_ENABLE           0x01
#define FA_DMA_REPEAT           0x02
#define FA_DMA_ACTIVE_MASK      0x8f
#define FA_DMA_RECORD           0x80
#define FA_MODE_16BIT_STEREO    0x40
#define FA_CBAR_DMA_MASK        0x0007
#define FA_CBAR_DMA_INTERNAL    0x0001 /* internal clock, continuous */
#define FA_CBAR_DAC_SOURCE_MASK 0xf000
#define FA_CBAR_DAC_DMA         0x0000
#define FA_CODEC_SRC_MATRIX     0x02
#define FA_CODEC_ATT_MASK       0x0ff0
#define FA_CODEC_ATT_MAX        15

#define FA_MIXER_CLASS          0
#define FA_MIXER_VOLUME         1

struct fa_buf {
	TAILQ_ENTRY(fa_buf) link;
	void *kva;
	uint32_t pa;
	size_t size;
};

TAILQ_HEAD(fa_buf_head, fa_buf);

struct fa_regs {
	uint8_t int_ctrl, dma_ctrl;
	uint8_t base_hi, base_mid, base_lo;
	uint8_t end_hi, end_mid, end_lo;
	uint8_t track, mode, int_div, codec_src;
	uint16_t cbar_src, cbar_dest;
};

struct falcon_audio_softc {
	device_t sc_dev;
	bus_space_tag_t sc_bst;
	bus_space_handle_t sc_bsh;
	struct audio_hw_if sc_hw_if;
	device_t sc_audiodev;
	kmutex_t sc_intr_lock;
	kmutex_t sc_thread_lock;
	callout_t sc_poll;
	struct fa_buf_head sc_buffers;
	struct fa_regs sc_saved;
	void *sc_ring_start;
	void *sc_ring_end;
	uint32_t sc_dma_base;
	size_t sc_ring_size;
	size_t sc_block_size;
	size_t sc_last_offset;
	void (*sc_intr)(void *);
	void *sc_intrarg;
	int sc_open;
	int sc_active;
	int sc_saved_valid;
	struct timespec sc_poll_time;
};

static int falcon_audio_match(device_t, cfdata_t, void *);
static void falcon_audio_attach(device_t, device_t, void *);

CFATTACH_DECL_NEW(falcon_audio, sizeof(struct falcon_audio_softc),
	falcon_audio_match, falcon_audio_attach, NULL, NULL);

static int fa_open(void *, int);
static void fa_close(void *);
static int fa_query_format(void *, audio_format_query_t *);
static int fa_set_format(void *, int, const audio_params_t *,
	const audio_params_t *, audio_filter_reg_t *, audio_filter_reg_t *);
static int fa_round_blocksize(void *, int, int, const audio_params_t *);
static int fa_commit_settings(void *);
static int fa_halt_output(void *);
static void fa_halt_locked(struct falcon_audio_softc *);
static int fa_getdev(void *, struct audio_device *);
static int fa_set_port(void *, mixer_ctrl_t *);
static int fa_get_port(void *, mixer_ctrl_t *);
static int fa_query_devinfo(void *, mixer_devinfo_t *);
static void *fa_allocm(void *, int, size_t);
static void fa_freem(void *, void *, size_t);
static size_t fa_round_buffersize(void *, int, size_t);
static int fa_get_props(void *);
static int fa_trigger_output(void *, void *, void *, int,
	void (*)(void *), void *, const audio_params_t *);
static void fa_get_locks(void *, kmutex_t **, kmutex_t **);
static void fa_poll(void *);

static const struct audio_hw_if fa_hw_if = {
	.open = fa_open,
	.close = fa_close,
	.query_format = fa_query_format,
	.set_format = fa_set_format,
	.round_blocksize = fa_round_blocksize,
	.commit_settings = fa_commit_settings,
	.halt_output = fa_halt_output,
	.getdev = fa_getdev,
	.set_port = fa_set_port,
	.get_port = fa_get_port,
	.query_devinfo = fa_query_devinfo,
	.allocm = fa_allocm,
	.freem = fa_freem,
	.round_buffersize = fa_round_buffersize,
	.get_props = fa_get_props,
	.trigger_output = fa_trigger_output,
	.get_locks = fa_get_locks,
};

static inline uint8_t
fa_read_1(struct falcon_audio_softc *sc, bus_size_t reg)
{
	return bus_space_read_1(sc->sc_bst, sc->sc_bsh, reg);
}

static inline void
fa_write_1(struct falcon_audio_softc *sc, bus_size_t reg, uint8_t value)
{
	bus_space_write_1(sc->sc_bst, sc->sc_bsh, reg, value);
}

static inline uint16_t
fa_read_2(struct falcon_audio_softc *sc, bus_size_t reg)
{
	return bus_space_read_2(sc->sc_bst, sc->sc_bsh, reg);
}

static inline void
fa_write_2(struct falcon_audio_softc *sc, bus_size_t reg, uint16_t value)
{
	bus_space_write_2(sc->sc_bst, sc->sc_bsh, reg, value);
}

static void
fa_write_ptr(struct falcon_audio_softc *sc, bus_size_t hi, bus_size_t mid,
	bus_size_t lo, uint32_t address)
{
	fa_write_1(sc, hi, (address >> 16) & 0xff);
	fa_write_1(sc, mid, (address >> 8) & 0xff);
	fa_write_1(sc, lo, address & 0xfe);
}

static uint32_t
fa_read_counter(struct falcon_audio_softc *sc)
{
	uint8_t hi, mid, low, mid2, hi2;
	int i;

	for (i = 0; i < FA_SNAPSHOT_RETRIES; i++) {
		hi = fa_read_1(sc, FA_R_ADDR_HI);
		mid = fa_read_1(sc, FA_R_ADDR_MID);
		low = fa_read_1(sc, FA_R_ADDR_LO);
		mid2 = fa_read_1(sc, FA_R_ADDR_MID);
		hi2 = fa_read_1(sc, FA_R_ADDR_HI);
		if (hi == hi2 && mid == mid2)
			return ((uint32_t)hi << 16) |
			    ((uint32_t)mid << 8) | (low & 0xfe);
	}
	return UINT32_MAX;
}

static struct fa_buf *
fa_find_buffer(struct falcon_audio_softc *sc, void *addr, size_t len)
{
	struct fa_buf *fb;
	uintptr_t start, end, bstart, bend;

	start = (uintptr_t)addr;
	if (len == 0 || start > (uintptr_t)-1 - len)
		return NULL;
	end = start + len;
	TAILQ_FOREACH(fb, &sc->sc_buffers, link) {
		bstart = (uintptr_t)fb->kva;
		bend = bstart + fb->size;
		if (start >= bstart && end <= bend)
			return fb;
	}
	return NULL;
}

static int
fa_valid_range(uint32_t pa, size_t size)
{
	if ((pa & 3) != 0 || (size & 3) != 0 || size == 0 ||
	    pa >= FA_DMA_LIMIT || size >= FA_DMA_LIMIT - pa)
		return 0;
	return 1;
}

static int
falcon_audio_match(device_t parent, cfdata_t cf, void *aux)
{
	(void)parent;
	(void)cf;
	return strcmp((const char *)aux, "falcon_audio") == 0;
}

static void
falcon_audio_attach(device_t parent, device_t self, void *aux)
{
	struct falcon_audio_softc *sc = device_private(self);
	int error;

	(void)parent;
	(void)aux;
	sc->sc_dev = self;
	TAILQ_INIT(&sc->sc_buffers);
	mutex_init(&sc->sc_intr_lock, MUTEX_DEFAULT, IPL_SOFTCLOCK);
	mutex_init(&sc->sc_thread_lock, MUTEX_DEFAULT, IPL_NONE);
	callout_init(&sc->sc_poll, CALLOUT_MPSAFE);

	sc->sc_bst = mb_alloc_bus_space_tag();
	if (sc->sc_bst == NULL) {
		aprint_error_dev(self, "cannot allocate mainbus space tag\n");
		return;
	}
	sc->sc_bst->stride = 0;
	error = bus_space_map(sc->sc_bst, FA_SOUND_BASE, FA_SOUND_SIZE, 0,
	    &sc->sc_bsh);
	if (error != 0) {
		aprint_error_dev(self, "cannot map sound registers: %d\n", error);
		return;
	}

	aprint_normal(": Falcon DMA audio output, internal clock %u Hz\n",
	    FA_SAMPLE_RATE);
	sc->sc_audiodev = audio_attach_mi(&fa_hw_if, sc, self);
}

static int
fa_open(void *hdl, int flags)
{
	struct falcon_audio_softc *sc = hdl;

	/* audio(9) calls open with both driver locks held. */
	KASSERT(mutex_owned(&sc->sc_intr_lock));
	KASSERT(mutex_owned(&sc->sc_thread_lock));
	/*
	 * The MI audio layer may include FREAD in its hardware-open flags
	 * even for a playback-only stream.  Recording is excluded by
	 * AUDIO_PROP_PLAYBACK and fa_set_format(), not by this callback.
	 */
	(void)flags;
	if (sc->sc_open)
		return EBUSY;
	sc->sc_open = 1;
	return 0;
}

static void
fa_close(void *hdl)
{
	struct falcon_audio_softc *sc = hdl;

	/* audio(9) calls close with both driver locks held. */
	KASSERT(mutex_owned(&sc->sc_intr_lock));
	KASSERT(mutex_owned(&sc->sc_thread_lock));
	fa_halt_locked(sc);
	sc->sc_open = 0;
}

static int
fa_query_format(void *hdl, audio_format_query_t *afp)
{
	struct audio_format fmt;

	(void)hdl;
	memset(&fmt, 0, sizeof(fmt));
	fmt.mode = AUMODE_PLAY;
	fmt.encoding = AUDIO_ENCODING_SLINEAR_BE;
	fmt.validbits = fmt.precision = 16;
	fmt.channels = 2;
	fmt.channel_mask = AUFMT_STEREO;
	fmt.frequency_type = 1;
	fmt.frequency[0] = FA_SAMPLE_RATE;
	fmt.priority = 1;
	return audio_query_format(&fmt, 1, afp);
}

static int
fa_set_format(void *hdl, int setmode, const audio_params_t *play,
	const audio_params_t *rec, audio_filter_reg_t *pfil,
	audio_filter_reg_t *rfil)
{
	(void)hdl;
	(void)rec;
	(void)pfil;
	(void)rfil;
	if (setmode & AUMODE_RECORD)
		return ENXIO;
	if (play != NULL && (play->encoding != AUDIO_ENCODING_SLINEAR_BE ||
	    play->precision != 16 || play->validbits != 16 ||
	    play->channels != 2 || play->sample_rate != FA_SAMPLE_RATE))
		return EINVAL;
	return 0;
}

static int
fa_round_blocksize(void *hdl, int blk, int mode, const audio_params_t *p)
{
	int minblk;

	(void)hdl;
	(void)mode;
	(void)p;
	if (blk <= 0 || blk > INT_MAX - 3 || hz <= 0)
		return 0;
	minblk = (FA_SAMPLE_RATE * FA_SAMPLE_BYTES * 2 + hz - 1) / hz;
	if (minblk > INT_MAX - 3)
		return 0;
	minblk = (minblk + 3) & ~3;
	blk = (blk + 3) & ~3;
	return MAX(blk, minblk);
}

static int
fa_commit_settings(void *hdl)
{
	(void)hdl;
	return 0;
}

static void
fa_save_regs(struct falcon_audio_softc *sc)
{
	struct fa_regs *r = &sc->sc_saved;

	r->int_ctrl = fa_read_1(sc, FA_R_INT_CTRL);
	r->dma_ctrl = fa_read_1(sc, FA_R_DMA_CTRL);
	r->base_hi = fa_read_1(sc, FA_R_BASE_HI);
	r->base_mid = fa_read_1(sc, FA_R_BASE_MID);
	r->base_lo = fa_read_1(sc, FA_R_BASE_LO);
	r->end_hi = fa_read_1(sc, FA_R_END_HI);
	r->end_mid = fa_read_1(sc, FA_R_END_MID);
	r->end_lo = fa_read_1(sc, FA_R_END_LO);
	r->track = fa_read_1(sc, FA_R_TRACK);
	r->mode = fa_read_1(sc, FA_R_MODE);
	r->int_div = fa_read_1(sc, FA_R_INT_DIV);
	r->cbar_src = fa_read_2(sc, FA_R_CBAR_SRC);
	r->cbar_dest = fa_read_2(sc, FA_R_CBAR_DEST);
	r->codec_src = fa_read_1(sc, FA_R_CODEC_SRC);
	sc->sc_saved_valid = 1;
}

static void
fa_restore_regs(struct falcon_audio_softc *sc)
{
	struct fa_regs *r = &sc->sc_saved;

	if (!sc->sc_saved_valid)
		return;
	/* Do not restore an active bit: the original stream was required idle. */
	fa_write_1(sc, FA_R_DMA_CTRL, 0);
	fa_write_1(sc, FA_R_INT_CTRL, r->int_ctrl);
	fa_write_ptr(sc, FA_R_BASE_HI, FA_R_BASE_MID, FA_R_BASE_LO,
	    ((uint32_t)r->base_hi << 16) | ((uint32_t)r->base_mid << 8) |
	    (r->base_lo & 0xfe));
	fa_write_ptr(sc, FA_R_END_HI, FA_R_END_MID, FA_R_END_LO,
	    ((uint32_t)r->end_hi << 16) | ((uint32_t)r->end_mid << 8) |
	    (r->end_lo & 0xfe));
	fa_write_1(sc, FA_R_TRACK, r->track);
	fa_write_1(sc, FA_R_MODE, r->mode);
	fa_write_1(sc, FA_R_INT_DIV, r->int_div);
	fa_write_2(sc, FA_R_CBAR_SRC, r->cbar_src);
	fa_write_2(sc, FA_R_CBAR_DEST, r->cbar_dest);
	fa_write_1(sc, FA_R_CODEC_SRC, r->codec_src);
	fa_write_1(sc, FA_R_DMA_CTRL, r->dma_ctrl);
	sc->sc_saved_valid = 0;
}

static int
fa_halt_output(void *hdl)
{
	struct falcon_audio_softc *sc = hdl;

	/* audio(9) calls halt_output with sc_intr_lock held. */
	KASSERT(mutex_owned(&sc->sc_intr_lock));
	fa_halt_locked(sc);
	return 0;
}

static void
fa_halt_locked(struct falcon_audio_softc *sc)
{
	KASSERT(mutex_owned(&sc->sc_intr_lock));
	if (sc->sc_active) {
		sc->sc_active = 0;
		fa_write_1(sc, FA_R_DMA_CTRL, 0);
	}
	fa_restore_regs(sc);
	sc->sc_ring_start = sc->sc_ring_end = NULL;
	sc->sc_ring_size = sc->sc_block_size = sc->sc_last_offset = 0;
	sc->sc_dma_base = 0;
	sc->sc_intr = NULL;
	sc->sc_intrarg = NULL;
}

static int
fa_getdev(void *hdl, struct audio_device *adev)
{
	(void)hdl;
	strlcpy(adev->name, "Falcon DMA", sizeof(adev->name));
	strlcpy(adev->version, "1.0", sizeof(adev->version));
	strlcpy(adev->config, "internal-clock playback", sizeof(adev->config));
	return 0;
}

static int
fa_set_port(void *hdl, mixer_ctrl_t *mc)
{
	struct falcon_audio_softc *sc = hdl;
	int left, right;
	uint16_t att;

	if (mc->dev != FA_MIXER_VOLUME || mc->type != AUDIO_MIXER_VALUE ||
	    mc->un.value.num_channels != 2)
		return EINVAL;
	left = mc->un.value.level[AUDIO_MIXER_LEVEL_LEFT];
	right = mc->un.value.level[AUDIO_MIXER_LEVEL_RIGHT];
	if (left < AUDIO_MIN_GAIN || left > AUDIO_MAX_GAIN ||
	    right < AUDIO_MIN_GAIN || right > AUDIO_MAX_GAIN)
		return EINVAL;
	mutex_enter(&sc->sc_intr_lock);
	att = ((FA_CODEC_ATT_MAX - left * FA_CODEC_ATT_MAX / AUDIO_MAX_GAIN)
	    << 8) | ((FA_CODEC_ATT_MAX - right * FA_CODEC_ATT_MAX /
	    AUDIO_MAX_GAIN) << 4);
	fa_write_2(sc, FA_R_CODEC_ATT,
	    (fa_read_2(sc, FA_R_CODEC_ATT) & ~FA_CODEC_ATT_MASK) | att);
	mutex_exit(&sc->sc_intr_lock);
	return 0;
}

static int
fa_get_port(void *hdl, mixer_ctrl_t *mc)
{
	struct falcon_audio_softc *sc = hdl;
	uint16_t att;

	if (mc->dev != FA_MIXER_VOLUME || mc->type != AUDIO_MIXER_VALUE)
		return EINVAL;
	mutex_enter(&sc->sc_intr_lock);
	att = fa_read_2(sc, FA_R_CODEC_ATT);
	mutex_exit(&sc->sc_intr_lock);
	mc->un.value.num_channels = 2;
	mc->un.value.level[AUDIO_MIXER_LEVEL_LEFT] =
	    AUDIO_MAX_GAIN - (((att >> 8) & 0x0f) * AUDIO_MAX_GAIN /
	    FA_CODEC_ATT_MAX);
	mc->un.value.level[AUDIO_MIXER_LEVEL_RIGHT] =
	    AUDIO_MAX_GAIN - (((att >> 4) & 0x0f) * AUDIO_MAX_GAIN /
	    FA_CODEC_ATT_MAX);
	return 0;
}

static int
fa_query_devinfo(void *hdl, mixer_devinfo_t *di)
{
	(void)hdl;
	memset(&di->un, 0, sizeof(di->un));
	switch (di->index) {
	case FA_MIXER_CLASS:
		strlcpy(di->label.name, "outputs", sizeof(di->label.name));
		di->type = AUDIO_MIXER_CLASS;
		di->mixer_class = FA_MIXER_CLASS;
		di->next = FA_MIXER_VOLUME;
		di->prev = AUDIO_MIXER_LAST;
		return 0;
	case FA_MIXER_VOLUME:
		strlcpy(di->label.name, "dac", sizeof(di->label.name));
		di->type = AUDIO_MIXER_VALUE;
		di->mixer_class = FA_MIXER_CLASS;
		di->next = AUDIO_MIXER_LAST;
		di->prev = FA_MIXER_CLASS;
		strlcpy(di->un.v.units.name, "volume",
		    sizeof(di->un.v.units.name));
		di->un.v.num_channels = 2;
		di->un.v.delta = AUDIO_MAX_GAIN / FA_CODEC_ATT_MAX;
		return 0;
	default:
		return ENXIO;
	}
}

static void *
fa_allocm(void *hdl, int direction, size_t size)
{
	struct falcon_audio_softc *sc = hdl;
	struct fa_buf *fb;
	void *pa, *kva;
	uintptr_t p;

	if ((direction & AUMODE_RECORD) != 0 || size == 0 ||
	    size > FA_DMA_LIMIT)
		return NULL;
	fb = kmem_alloc(sizeof(*fb), KM_SLEEP);
	kva = alloc_stmem(size, &pa);
	if (kva == NULL) {
		kmem_free(fb, sizeof(*fb));
		return NULL;
	}
	p = (uintptr_t)pa;
	if (!fa_valid_range((uint32_t)p, size)) {
		free_stmem(kva);
		kmem_free(fb, sizeof(*fb));
		return NULL;
	}
	fb->kva = kva;
	fb->pa = (uint32_t)p;
	fb->size = size;
	mutex_enter(&sc->sc_thread_lock);
	mutex_enter(&sc->sc_intr_lock);
	TAILQ_INSERT_TAIL(&sc->sc_buffers, fb, link);
	mutex_exit(&sc->sc_intr_lock);
	mutex_exit(&sc->sc_thread_lock);
	return kva;
}

static void
fa_freem(void *hdl, void *addr, size_t size)
{
	struct falcon_audio_softc *sc = hdl;
	struct fa_buf *fb;

	(void)size;
	mutex_enter(&sc->sc_thread_lock);
	mutex_enter(&sc->sc_intr_lock);
	fb = fa_find_buffer(sc, addr, 1);
	if (fb == NULL || sc->sc_active) {
		mutex_exit(&sc->sc_intr_lock);
		mutex_exit(&sc->sc_thread_lock);
		return;
	}
	/* The audio core halts playback before releasing its hardware buffer. */
	KASSERT(!sc->sc_active);
	TAILQ_REMOVE(&sc->sc_buffers, fb, link);
	mutex_exit(&sc->sc_intr_lock);
	mutex_exit(&sc->sc_thread_lock);
	free_stmem(fb->kva);
	kmem_free(fb, sizeof(*fb));
}

static size_t
fa_round_buffersize(void *hdl, int direction, size_t size)
{
	(void)hdl;
	if ((direction & AUMODE_RECORD) != 0)
		return 0;
	return size;
}

static int
fa_get_props(void *hdl)
{
	(void)hdl;
	return AUDIO_PROP_PLAYBACK;
}

static void
fa_get_locks(void *hdl, kmutex_t **intr, kmutex_t **thread)
{
	struct falcon_audio_softc *sc = hdl;

	*intr = &sc->sc_intr_lock;
	*thread = &sc->sc_thread_lock;
}

static int
fa_trigger_output(void *hdl, void *start, void *end, int blksize,
	void (*intr)(void *), void *intrarg, const audio_params_t *params)
{
	struct falcon_audio_softc *sc = hdl;
	struct fa_buf *fb;
	uintptr_t kva_start, kva_end, pa;
	size_t ring_size;
	uint32_t cbar, cbar_dest;

	if (params == NULL || params->encoding != AUDIO_ENCODING_SLINEAR_BE ||
	    params->precision != 16 || params->validbits != 16 ||
	    params->channels != 2 || params->sample_rate != FA_SAMPLE_RATE)
		return EINVAL;
	if (blksize <= 0 || (blksize & 3) != 0)
		return EINVAL;
	kva_start = (uintptr_t)start;
	kva_end = (uintptr_t)end;
	if (kva_end <= kva_start)
		return EINVAL;
	ring_size = kva_end - kva_start;
	if (ring_size < (size_t)blksize * FA_MIN_BLOCKS ||
	    ring_size % blksize != 0 || (ring_size & 3) != 0)
		return EINVAL;

	/* The ring stays allocated from mixer creation through halt_output. */
	fb = fa_find_buffer(sc, start, ring_size);
	if (fb == NULL) {
		return EINVAL;
	}
	pa = fb->pa + (kva_start - (uintptr_t)fb->kva);
	if (!fa_valid_range((uint32_t)pa, ring_size)) {
		return ERANGE;
	}

	/* audio(9) calls trigger_output with sc_intr_lock held. */
	KASSERT(mutex_owned(&sc->sc_intr_lock));
	if (sc->sc_active) {
		return EBUSY;
	}
	if ((fa_read_1(sc, FA_R_DMA_CTRL) & FA_DMA_ACTIVE_MASK) != 0) {
		return EBUSY;
	}
	fa_save_regs(sc);

	/* Stop old playback and configure a continuous internal-clock stream. */
	fa_write_1(sc, FA_R_INT_CTRL, 0);
	fa_write_1(sc, FA_R_DMA_CTRL, 0);
	fa_write_ptr(sc, FA_R_BASE_HI, FA_R_BASE_MID, FA_R_BASE_LO,
	    (uint32_t)pa);
	fa_write_ptr(sc, FA_R_END_HI, FA_R_END_MID, FA_R_END_LO,
	    (uint32_t)(pa + ring_size));
	fa_write_1(sc, FA_R_TRACK, 0);
	fa_write_1(sc, FA_R_MODE, FA_MODE_16BIT_STEREO);
	fa_write_1(sc, FA_R_INT_DIV, 1);
	cbar = (fa_read_2(sc, FA_R_CBAR_SRC) & ~FA_CBAR_DMA_MASK) |
	    FA_CBAR_DMA_INTERNAL;
	fa_write_2(sc, FA_R_CBAR_SRC, cbar);
	cbar_dest = (fa_read_2(sc, FA_R_CBAR_DEST) &
	    ~FA_CBAR_DAC_SOURCE_MASK) | FA_CBAR_DAC_DMA;
	fa_write_2(sc, FA_R_CBAR_DEST, cbar_dest);
	fa_write_1(sc, FA_R_CODEC_SRC,
	    fa_read_1(sc, FA_R_CODEC_SRC) | FA_CODEC_SRC_MATRIX);

	sc->sc_ring_start = start;
	sc->sc_ring_end = end;
	sc->sc_ring_size = ring_size;
	sc->sc_dma_base = (uint32_t)pa;
	sc->sc_block_size = blksize;
	sc->sc_last_offset = 0;
	sc->sc_intr = intr;
	sc->sc_intrarg = intrarg;
	sc->sc_active = 1;
	getnanouptime(&sc->sc_poll_time);
	/* Start DMA only after all ring and callback state is ready. */
	fa_write_1(sc, FA_R_DMA_CTRL, FA_DMA_ENABLE | FA_DMA_REPEAT);
	callout_reset(&sc->sc_poll, FA_POLL_TICKS, fa_poll, sc);
	return 0;
}

static void
fa_poll(void *arg)
{
	struct falcon_audio_softc *sc = arg;
	struct timespec now;
	uint32_t address, base, offset, distance, total;
	size_t old_offset, new_offset;
	int64_t elapsed_nsec;
	uint64_t ring_ns;
	unsigned int crossed, i;

	mutex_enter(&sc->sc_intr_lock);
	if (!sc->sc_active) {
		mutex_exit(&sc->sc_intr_lock);
		return;
	}
	address = fa_read_counter(sc);
	getnanouptime(&now);
	elapsed_nsec = (int64_t)(now.tv_sec - sc->sc_poll_time.tv_sec) *
	    1000000000LL + now.tv_nsec - sc->sc_poll_time.tv_nsec;
	ring_ns = (uint64_t)sc->sc_ring_size * 1000000000ULL /
	    ((uint64_t)FA_SAMPLE_RATE * FA_SAMPLE_BYTES);
	if (elapsed_nsec < 0 || (uint64_t)elapsed_nsec >= ring_ns) {
		/* A full lap may have occurred; never invent block completions. */
		fa_halt_locked(sc);
		mutex_exit(&sc->sc_intr_lock);
		return;
	}
	sc->sc_poll_time = now;
	/* The DMA base is cached before start; never take sc_lock from a callout. */
	base = sc->sc_dma_base;
	if (address == UINT32_MAX || address < base ||
	    address > base + sc->sc_ring_size) {
		fa_halt_locked(sc);
		mutex_exit(&sc->sc_intr_lock);
		return;
	}
	offset = address == base + sc->sc_ring_size ? 0 : address - base;
	old_offset = sc->sc_last_offset;
	new_offset = offset;
	if (new_offset >= old_offset)
		distance = new_offset - old_offset;
	else
		distance = sc->sc_ring_size - old_offset + new_offset;
	total = old_offset + distance;
	crossed = total / sc->sc_block_size - old_offset / sc->sc_block_size;
	sc->sc_last_offset = new_offset;
	if (sc->sc_intr != NULL) {
		for (i = 0; i < crossed; i++)
			sc->sc_intr(sc->sc_intrarg);
	}
	if (sc->sc_active)
		callout_reset(&sc->sc_poll, FA_POLL_TICKS, fa_poll, sc);
	mutex_exit(&sc->sc_intr_lock);
}
