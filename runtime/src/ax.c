/* HLE микрокода AX (звуковой микшер Dolphin SDK) — вместо исполнения кода DSP.
 *
 * Протокол (по описанию HLE эмулятора Dolphin):
 *   CPU->DSP: 0xBABE0000|n — размер списка команд в словах, следующее письмо — его адрес в RAM.
 *             0xCDD10000 RESUME, 0xCDD10001 NEW_UCODE (+10 писем загрузки), 0xCDD10002 RESET,
 *             0xCDD10003 CONTINUE.
 *   DSP->CPU: 0xDCD10000 INIT (после загрузки), 0xDCD10001 RESUME, 0xDCD10002 YIELD (после
 *             каждого списка команд).
 * Кадр AX — 5 мс при 32 кГц = 160 сэмплов, 5 подкадров по 32. Девять шин микширования по 160 s32:
 * main/auxA/auxB × L/R/S. CMD_OUTPUT пишет R,L (s16 big-endian) в буфер, который потом
 * проигрывает AI DMA (dsp.c -> audio.c).
 *
 * Упрощения: полифазный ресемплер (нужна таблица из ROM DSP) заменён линейным; ITD не делается;
 * компрессор не применяется; начальные значения шин (CMD_SETUP) — нули. */
#include "runtime.h"
#include <string.h>
#include <stdlib.h>

#define LOG_LIMITED(...) do { static int n_; if (n_++ < 16) rt_log(__VA_ARGS__); } while (0)

#define NS 160                    /* сэмплов в кадре */
enum { ML, MR, MS, AL, AR, AS, BL, BR, BS, NBUF };
static int32_t s_buf[NBUF][NS];

static int s_old_pb;              /* микрокод 0x4E8A8B21: PB без LPF (118 слов), старый mixer_control */
static uint32_t s_pb_head;

/* ------------------------------------------------------------------ память */
static uint8_t* ram(uint32_t a) { return g_mem + (a & GUEST_MEM_MASK); }
static uint16_t r16(uint32_t a) { uint8_t* p = ram(a); return (uint16_t)(p[0] << 8 | p[1]); }
static void     w16(uint32_t a, uint16_t v) { uint8_t* p = ram(a); p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint32_t r32(uint32_t a) { return (uint32_t)r16(a) << 16 | r16(a + 2); }
static void     w32(uint32_t a, uint32_t v) { w16(a, (uint16_t)(v >> 16)); w16(a + 2, (uint16_t)v); }

static int16_t clamp16(int32_t v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

/* ------------------------------------------------------------------ PB (в словах) */
enum {
	PB_NEXT = 0, PB_SRC_TYPE = 4, PB_COEF_SEL = 5, PB_MIXCTL = 6, PB_RUNNING = 7, PB_IS_STREAM = 8,
	PB_MIXER = 9,                 /* 9 пар (volume, delta) */
	PB_UPD_NUM = 34, PB_UPD_DATA = 39, PB_DPOP = 41,
	PB_VE_VOL = 50, PB_VE_DELTA = 51,
	PB_LOOPING = 55, PB_FORMAT = 56, PB_LOOP = 57, PB_END = 59, PB_CUR = 61,
	PB_COEFS = 63, PB_GAIN = 79, PB_PS = 80, PB_YN1 = 81, PB_YN2 = 82,
	PB_RATIO = 83, PB_FRAC = 85, PB_LAST = 86, PB_LOOP_PS = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92,
	PB_LPF_ON = 93, PB_LPF_YN1 = 94, PB_LPF_A0 = 95, PB_LPF_B0 = 96, PB_LOOP_CNT = 97,
	PB_WORDS = 122, PB_WORDS_OLD = 118
};
/* порядок пар микшера в PB -> шина; порядок dpop -> шина */
static const int k_mix_bus[9]  = { ML, MR, AL, AR, BL, BR, BS, MS, AS };
static const int k_dpop_bus[9] = { ML, AL, BL, MR, AR, BR, MS, AS, BS };

static void pb_read(uint32_t a, uint16_t* pb) {
	memset(pb, 0, PB_WORDS * 2);
	if (s_old_pb) {
		for (int i = 0; i < PB_LPF_ON; i++) pb[i] = r16(a + 2 * i);
		pb[PB_LOOP_CNT] = r16(a + 2 * PB_LPF_ON);
	} else {
		for (int i = 0; i < PB_WORDS; i++) pb[i] = r16(a + 2 * i);
	}
}
static void pb_write(uint32_t a, const uint16_t* pb) {
	if (s_old_pb) {
		for (int i = 0; i < PB_LPF_ON; i++) w16(a + 2 * i, pb[i]);
		w16(a + 2 * PB_LPF_ON, pb[PB_LOOP_CNT]);
	} else {
		for (int i = 0; i < PB_WORDS; i++) w16(a + 2 * i, pb[i]);
	}
}
static uint32_t pb32(const uint16_t* pb, int i) { return (uint32_t)pb[i] << 16 | pb[i + 1]; }
static void     pb32w(uint16_t* pb, int i, uint32_t v) { pb[i] = (uint16_t)(v >> 16); pb[i + 1] = (uint16_t)v; }

/* ------------------------------------------------------------------ акселератор: чтение сэмпла из ARAM */
static uint8_t* s_aram;
static uint32_t s_aram_mask;

static int16_t read_sample(uint16_t* pb) {
	if (pb[PB_RUNNING] != 1) return 0;
	uint32_t addr = pb32(pb, PB_CUR);
	int32_t v = 0;
	switch (pb[PB_FORMAT]) {
	case 0x00: {                                   /* ADPCM: адрес в полубайтах, кадр 8 байт = 2 заголовок + 14 */
		if ((addr & 15) == 0) { pb[PB_PS] = s_aram[(addr >> 1) & s_aram_mask]; addr += 2; }
		int ps = pb[PB_PS], scale = 1 << (ps & 15), ci = (ps >> 4) & 7;
		int32_t c1 = (int16_t)pb[PB_COEFS + 2 * ci], c2 = (int16_t)pb[PB_COEFS + 2 * ci + 1];
		uint8_t b = s_aram[(addr >> 1) & s_aram_mask];
		int n = (addr & 1) ? (b & 15) : (b >> 4);
		if (n >= 8) n -= 16;
		int32_t yn1 = (int16_t)pb[PB_YN1], yn2 = (int16_t)pb[PB_YN2];
		v = clamp16(scale * n + ((0x400 + c1 * yn1 + c2 * yn2) >> 11));
		pb[PB_YN2] = (uint16_t)yn1; pb[PB_YN1] = (uint16_t)(int16_t)v;
		break;
	}
	case 0x0A: {                                   /* PCM16: адрес в сэмплах */
		uint32_t o = (addr * 2) & s_aram_mask;
		v = (int16_t)(s_aram[o] << 8 | s_aram[(o + 1) & s_aram_mask]);
		pb[PB_YN2] = pb[PB_YN1]; pb[PB_YN1] = (uint16_t)v;
		break;
	}
	case 0x19:                                     /* PCM8: адрес в байтах */
		v = (int8_t)s_aram[addr & s_aram_mask] << 8;
		pb[PB_YN2] = pb[PB_YN1]; pb[PB_YN1] = (uint16_t)v;
		break;
	default:
		return 0;
	}
	if (addr == pb32(pb, PB_END)) {                /* конец сэмпла (включительно) */
		if (pb[PB_LOOPING]) {
			pb[PB_PS] = pb[PB_LOOP_PS];
			if (pb[PB_IS_STREAM] != 1) { pb[PB_YN1] = pb[PB_LOOP_YN1]; pb[PB_YN2] = pb[PB_LOOP_YN2]; }
			else pb[PB_LOOP_CNT]++;
			addr = pb32(pb, PB_LOOP);
		} else {
			pb[PB_RUNNING] = 0;
			addr++;
		}
	} else {
		addr++;
	}
	pb32w(pb, PB_CUR, addr);
	return (int16_t)v;
}

/* ------------------------------------------------------------------ голос */
static void mixer_enable(uint16_t mc, int en[9], int ramp[9]) {
	/* en/ramp — по индексам пар микшера PB (k_mix_bus) */
	memset(en, 0, 9 * sizeof(int)); memset(ramp, 0, 9 * sizeof(int));
	enum { iML, iMR, iAL, iAR, iBL, iBR, iBS, iMS, iAS };
	if (s_old_pb) {
		en[iML] = en[iMR] = 1;
		if (mc & 0x10) {
			if ((mc & 6) == 0) en[iBL] = en[iBR] = 1;
			if ((mc & 7) == 1) en[iAL] = en[iAR] = en[iAS] = 1;
		} else {
			if (mc & 1) en[iAL] = en[iAR] = 1;
			if (mc & 2) en[iBL] = en[iBR] = 1;
			if (mc & 4) { en[iMS] = 1; if (en[iAL]) en[iAS] = 1; if (en[iBL]) en[iBS] = 1; }
		}
		if (mc & 8) for (int i = 0; i < 9; i++) ramp[i] = 1;
		return;
	}
	en[iML] = !!(mc & 0x0001); en[iMR] = !!(mc & 0x0002); en[iMS] = !!(mc & 0x0004);
	if (mc & 0x0008) ramp[iML] = ramp[iMR] = ramp[iMS] = 1;
	en[iAL] = !!(mc & 0x0010); en[iAR] = !!(mc & 0x0020); if (mc & 0x0040) ramp[iAL] = ramp[iAR] = 1;
	en[iAS] = !!(mc & 0x0080); if (mc & 0x0100) ramp[iAS] = 1;
	en[iBL] = !!(mc & 0x0200); en[iBR] = !!(mc & 0x0400); if (mc & 0x0800) ramp[iBL] = ramp[iBR] = 1;
	en[iBS] = !!(mc & 0x1000); if (mc & 0x2000) ramp[iBS] = 1;
}

static void apply_updates(uint16_t* pb, int ms) {
	uint32_t start = 0;
	for (int i = 0; i < ms; i++) start += pb[PB_UPD_NUM + i];
	uint32_t n = pb[PB_UPD_NUM + ms];
	if (!n || start + n > 32) return;
	uint32_t tab = pb32(pb, PB_UPD_DATA);
	for (uint32_t i = 0; i < n; i++) {
		uint16_t off = r16(tab + 4 * (start + i)), val = r16(tab + 4 * (start + i) + 2);
		if (off < PB_WORDS) pb[off] = val;
	}
}

static void process_voice(uint16_t* pb, int ms) {
	if (pb[PB_RUNNING] != 1) return;
	int16_t smp[32];
	/* ресемплинг: 16.16, линейная интерполяция по двум последним входным сэмплам */
	uint32_t ratio = pb32(pb, PB_RATIO), frac = pb[PB_FRAC];
	for (int i = 0; i < 32; i++) {
		frac += ratio;
		while (frac >= 0x10000u) {
			pb[PB_LAST] = pb[PB_LAST + 1]; pb[PB_LAST + 1] = pb[PB_LAST + 2]; pb[PB_LAST + 2] = pb[PB_LAST + 3];
			pb[PB_LAST + 3] = (uint16_t)read_sample(pb);
			frac -= 0x10000u;
		}
		int32_t s0 = (int16_t)pb[PB_LAST + 2], s1 = (int16_t)pb[PB_LAST + 3];
		if (pb[PB_SRC_TYPE] == 2) smp[i] = (int16_t)s1;
		else smp[i] = (int16_t)((s0 * (int32_t)(0x10000 - frac) + s1 * (int32_t)frac) >> 16);
	}
	pb[PB_FRAC] = (uint16_t)frac;
	/* огибающая громкости */
	int32_t vol = (int16_t)pb[PB_VE_VOL], dv = (int16_t)pb[PB_VE_DELTA];
	for (int i = 0; i < 32; i++) { smp[i] = clamp16((smp[i] * vol) >> 15); vol += dv; }
	pb[PB_VE_VOL] = (uint16_t)vol;
	/* однополюсный ФНЧ */
	if (!s_old_pb && pb[PB_LPF_ON]) {
		int32_t y = (int16_t)pb[PB_LPF_YN1], a0 = pb[PB_LPF_A0], b0 = (int16_t)pb[PB_LPF_B0];
		for (int i = 0; i < 32; i++) { y = clamp16((a0 * smp[i] + b0 * y) >> 15); smp[i] = (int16_t)y; }
		pb[PB_LPF_YN1] = (uint16_t)y;
	}
	/* микширование */
	int en[9], ramp[9];
	mixer_enable(pb[PB_MIXCTL], en, ramp);
	for (int k = 0; k < 9; k++) {
		if (!en[k]) continue;
		int bus = k_mix_bus[k];
		uint32_t v = pb[PB_MIXER + 2 * k];
		uint16_t d = ramp[k] ? pb[PB_MIXER + 2 * k + 1] : 0;
		int32_t* out = s_buf[bus] + ms * 32;
		int16_t last = 0;
		for (int i = 0; i < 32; i++) {
			last = clamp16((smp[i] * (int32_t)(v & 0xFFFF)) >> 15);
			out[i] += last;
			v = (v + d) & 0xFFFF;
		}
		pb[PB_MIXER + 2 * k] = (uint16_t)v;
		for (int j = 0; j < 9; j++) if (k_dpop_bus[j] == bus) pb[PB_DPOP + j] = (uint16_t)last;
	}
}

static unsigned s_stat_voices, s_stat_frames;

static void process_pb_list(void) {
	uint16_t pb[PB_WORDS];
	uint32_t a = s_pb_head;
	for (int guard = 0; a && guard < 256; guard++) {
		pb_read(a, pb);
		for (int ms = 0; ms < 5; ms++) { apply_updates(pb, ms); process_voice(pb, ms); }
		if (pb[PB_RUNNING] == 1) s_stat_voices++;
		pb_write(a, pb);
		a = pb32(pb, PB_NEXT);
	}
	s_stat_frames++;
}

/* ------------------------------------------------------------------ шины <-> RAM */
static void up(uint32_t a, int bus) { for (int i = 0; i < NS; i++) w32(a + 4 * i, (uint32_t)s_buf[bus][i]); }
static void add_from(uint32_t a, int bus, int sign) { for (int i = 0; i < NS; i++) s_buf[bus][i] += sign * (int32_t)r32(a + 4 * i); }

static void run_cmdlist(uint32_t addr, uint32_t words) {
	uint16_t list[2048];
	if (words > 2048) words = 2048;
	for (uint32_t i = 0; i < words; i++) list[i] = r16(addr + 2 * i);
	uint32_t p = 0;
#define A32() (p += 2, (uint32_t)list[p - 2] << 16 | list[p - 1])
	while (p < words) {
		uint16_t cmd = list[p++];
		switch (cmd) {
		case 0x00: A32(); memset(s_buf, 0, sizeof s_buf); break;                       /* SETUP */
		case 0x01: {                                                                  /* DL_AND_VOL_MIX */
			uint32_t a = A32(); int16_t vm = (int16_t)list[p++], va = (int16_t)list[p++], vb = (int16_t)list[p++];
			int16_t vols[3] = { vm, va, vb };
			for (int g = 0; g < 3; g++)
				for (int c = 0; c < 3; c++)
					for (int i = 0; i < NS; i++)
						s_buf[g * 3 + c][i] += (int32_t)(((int64_t)(int32_t)r32(a + 4 * (c * NS + i)) * vols[g]) >> 15);
			break;
		}
		case 0x02: s_pb_head = A32(); break;                                          /* PB_ADDR */
		case 0x03: process_pb_list(); break;                                           /* PROCESS */
		case 0x04: case 0x05: {                                                       /* MIX_AUXA / MIX_AUXB */
			uint32_t wa = A32(), ra = A32(); int b0 = cmd == 0x04 ? AL : BL;
			if (wa) { up(wa, b0); up(wa + 4 * NS, b0 + 1); up(wa + 8 * NS, b0 + 2); }
			add_from(ra, ML, 1); add_from(ra + 4 * NS, MR, 1); add_from(ra + 8 * NS, MS, 1);
			break;
		}
		case 0x06: { uint32_t a = A32(); up(a, ML); up(a + 4 * NS, MR); up(a + 8 * NS, MS); break; } /* UPLOAD_LRS */
		case 0x07: case 0x11: {                                                       /* SET_LR / SET_OPPOSITE_LR */
			uint32_t a = A32();
			for (int i = 0; i < NS; i++) {
				int32_t v = (int32_t)r32(a + 4 * i);
				s_buf[ML][i] = cmd == 0x11 ? -v : v; s_buf[MR][i] = v; s_buf[MS][i] = 0;
			}
			break;
		}
		case 0x08: p += 10; break;
		case 0x09: { uint32_t ra = A32(); add_from(ra, ML, 1); add_from(ra + 4 * NS, MR, 1); add_from(ra + 8 * NS, MS, 1); break; }
		case 0x0A: case 0x0B: case 0x0C: break;
		case 0x0D: {                                                                  /* MORE: новый список */
			uint32_t a = A32(); uint32_t n = list[p++];
			if (n > 2048) n = 2048;
			for (uint32_t i = 0; i < n; i++) list[i] = r16(a + 2 * i);
			words = n; p = 0;
			break;
		}
		case 0x0E: {                                                                  /* OUTPUT */
			uint32_t sa = A32(), la = A32();
			if (sa) for (int i = 0; i < NS; i++) w32(sa + 4 * i, (uint32_t)s_buf[MS][i]);
			for (int i = 0; i < NS; i++) {
				w16(la + 4 * i, (uint16_t)clamp16(s_buf[MR][i]));
				w16(la + 4 * i + 2, (uint16_t)clamp16(s_buf[ML][i]));
			}
			break;
		}
		case 0x0F: return;                                                            /* END */
		case 0x10: {                                                                  /* MIX_AUXB_LR */
			uint32_t ua = A32(), da = A32();
			up(ua, BL); up(ua + 4 * NS, BR);
			for (int i = 0; i < NS; i++) {
				int32_t l = (int32_t)r32(da + 4 * i), r = (int32_t)r32(da + 4 * (NS + i));
				s_buf[BL][i] = l; s_buf[ML][i] += l;
				s_buf[BR][i] = r; s_buf[MR][i] -= r;
			}
			break;
		}
		case 0x12: p += 4; break;                                                     /* COMPRESSOR: пропуск */
		case 0x13: {                                                                  /* SEND_AUX_AND_MIX */
			uint32_t a1 = A32(), a2 = A32(), r1 = A32(), r2 = A32(), r3 = A32(), r4 = A32();
			up(a1, AL); up(a1 + 4 * NS, AR); up(a1 + 8 * NS, AS); up(a2, BS);
			add_from(r1, ML, 1); add_from(r2, MR, 1); add_from(r3, BL, 1); add_from(r4, BR, 1);
			break;
		}
		default:
			LOG_LIMITED("AX: неизвестная команда 0x%04X в списке 0x%08X", cmd, addr);
			return;
		}
	}
#undef A32
}

/* ------------------------------------------------------------------ почта */
static enum { WAIT_SIZE, WAIT_ADDR, WAIT_TASK } s_state;
static uint32_t s_list_words;

void ax_init(int old_pb, uint8_t* aram, uint32_t aram_size) {
	s_old_pb = old_pb;
	s_aram = aram; s_aram_mask = aram_size - 1;
	s_state = WAIT_SIZE;
	memset(s_buf, 0, sizeof s_buf);
	rt_dsp_send_mail(0xDCD10000u);                 /* DSP_INIT */
}

/* Возвращает 1, если микрокод просит новую задачу (NEW_UCODE) — дальше письма загрузки. */
int ax_mail(uint32_t m) {
	switch (s_state) {
	case WAIT_SIZE:
		if ((m & 0xFFFF0000u) == 0xBABE0000u) { s_list_words = m & 0xFFFF; s_state = WAIT_ADDR; }
		else if ((m & 0xFFFF0000u) == 0xCDD10000u) { s_state = WAIT_TASK; return ax_mail(m); }
		else LOG_LIMITED("AX: неожиданное письмо 0x%08X", m);
		return 0;
	case WAIT_ADDR:
		run_cmdlist(m, s_list_words);
		s_state = WAIT_TASK;
		rt_dsp_send_mail(0xDCD10002u);             /* DSP_YIELD */
		return 0;
	case WAIT_TASK:
		m = (m & 0xFFFF) | 0xCDD10000u;
		switch (m) {
		case 0xCDD10000u: rt_dsp_send_mail(0xDCD10001u); s_state = WAIT_SIZE; return 0;  /* RESUME */
		case 0xCDD10001u: s_state = WAIT_SIZE; return 1;                                   /* NEW_UCODE */
		case 0xCDD10002u: s_state = WAIT_SIZE; return 2;                                   /* RESET */
		case 0xCDD10003u: s_state = WAIT_SIZE; return 0;                                   /* CONTINUE */
		default: LOG_LIMITED("AX: письмо задачи 0x%08X", m); return 0;
		}
	}
	return 0;
}

void ax_stats(unsigned* frames, unsigned* voices) { *frames = s_stat_frames; *voices = s_stat_voices; }
