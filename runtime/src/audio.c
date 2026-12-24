/* Звуковой выход рантайма: кольцевой буфер int16 стерео 48 кГц.
 * Производитель — AI DMA (rt_dsp_tick, поток железа): блок из памяти гостя
 * (big-endian, порядок R, L — так пишет микрокод AX) пересчитывается в 48 кГц.
 * Потребитель — аудиопоток платформы (waveOut на ПК, audout на Switch) через rt_audio_pull.
 * Один производитель и один потребитель: хватает атомарных индексов (__atomic GCC/clang). */
#define LD(p, o)    __atomic_load_n(&(p), o)
#define ST(p, v, o) __atomic_store_n(&(p), v, o)
#define RLX __ATOMIC_RELAXED
#define ACQ __ATOMIC_ACQUIRE
#define REL __ATOMIC_RELEASE
#include "runtime.h"
#include <string.h>
#include <stdlib.h>

#define RING_FRAMES 16384u              /* ≈0,34 с при 48 кГц, степень двойки */
#define PREFILL     4800u               /* 100 мс задержки перед стартом и после опустошения */

static int16_t        s_ring[RING_FRAMES * 2];
static unsigned      s_wr, s_rd;       /* счётчики кадров (переполняются по модулю 2^32) */
static int           s_started;
static uint32_t       s_phase;          /* дробная позиция ресемплера, 16.16 */
static int16_t        s_prev[2];
static int            s_disabled = -1;
static int            s_peak;           /* для статистики: максимум |сэмпла| с прошлого опроса */

static int audio_disabled(void) {
	if (s_disabled < 0) { const char* e = getenv("TC_NOAUDIO"); s_disabled = e && *e && *e != '0'; }
	return s_disabled;
}

static void ring_put(int16_t l, int16_t r) {
	unsigned wr = LD(s_wr, RLX);
	unsigned rd = LD(s_rd, ACQ);
	if (wr - rd >= RING_FRAMES) return;                 /* переполнение: кадр теряется */
	s_ring[(wr & (RING_FRAMES - 1)) * 2] = l;
	s_ring[(wr & (RING_FRAMES - 1)) * 2 + 1] = r;
	ST(s_wr, wr + 1, REL);
}

void rt_audio_push_be(const uint8_t* src, uint32_t frames, uint32_t rate) {
	for (uint32_t i = 0; i < 2 * frames; i++) {   /* пик считаем и при выключенном выводе */
		int m = (int16_t)(src[2 * i] << 8 | src[2 * i + 1]);
		if (m < 0) m = -m;
		if (m > s_peak) s_peak = m;
	}
	if (audio_disabled() || !rate) return;
	uint32_t step = (uint32_t)(((uint64_t)rate << 16) / 48000u);
	for (uint32_t i = 0; i < frames; i++) {
		int16_t r = (int16_t)(src[4 * i] << 8 | src[4 * i + 1]);
		int16_t l = (int16_t)(src[4 * i + 2] << 8 | src[4 * i + 3]);
		/* линейная интерполяция между предыдущим и текущим сэмплом */
		while (s_phase < 0x10000u) {
			int32_t f = (int32_t)s_phase;
			ring_put((int16_t)(s_prev[0] + (((l - s_prev[0]) * f) >> 16)),
			         (int16_t)(s_prev[1] + (((r - s_prev[1]) * f) >> 16)));
			s_phase += step;
		}
		s_phase -= 0x10000u;
		s_prev[0] = l; s_prev[1] = r;
	}
}

void rt_audio_pull(int16_t* out, uint32_t frames) {
	unsigned rd = LD(s_rd, RLX);
	unsigned wr = LD(s_wr, ACQ);
	unsigned avail = wr - rd;
	if (!LD(s_started, ACQ)) {
		if (avail < PREFILL) { memset(out, 0, (size_t)frames * 4); return; }
		ST(s_started, 1, REL);
	}
	uint32_t n = avail < frames ? avail : frames;
	for (uint32_t i = 0; i < n; i++) {
		unsigned k = ((rd + i) & (RING_FRAMES - 1)) * 2;
		out[2 * i] = s_ring[k]; out[2 * i + 1] = s_ring[k + 1];
	}
	if (n < frames) {                                    /* опустошение: тишина и снова предзаполнение */
		memset(out + 2 * n, 0, (size_t)(frames - n) * 4);
		ST(s_started, 0, REL);
	}
	ST(s_rd, rd + n, REL);
}

int rt_audio_peak_reset(void) { int p = s_peak; s_peak = 0; return p; }

uint32_t rt_audio_buffered(void) { return LD(s_wr, ACQ) - LD(s_rd, ACQ); }
