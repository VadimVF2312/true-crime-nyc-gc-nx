/* Эмуляция регистров железа GameCube на уровне MMIO (0xCC000000).
 * Стратегия «LLE железа + HLE потоков»: код Dolphin SDK из игры рекомпилирован и
 * работает как есть, а мы отвечаем на обращения к регистрам.
 *   PI  0xCC003000  — контроллер прерываний
 *   VI  0xCC002000  — видеоинтерфейс (генерируем прерывание retrace)
 *   DI  0xCC006000  — привод: команды чтения (0xA8) обслуживаются из распакованного диска
 *   SI  0xCC006400  — контроллеры (TODO: ввод с Joy-Con через hid)
 *   EXI 0xCC006800  — шина карты памяти/RTC/SRAM: передачи завершаются мгновенно,
 *                     карта памяти пока «не вставлена» (TODO: сохранения в файл)
 *   AI  0xCC006C00, DSP 0xCC005000 — звук (TODO: HLE микрокода AX)
 *   CP/PE 0xCC000000/0xCC001000, FIFO 0xCC008000 — графика (TODO: декодер FIFO -> deko3d)
 */
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint8_t  s_regs[0x10000];            /* теневая копия регистров (хранится в BE-порядке) */
static uint8_t  s_locked_cache[0x4000];     /* 16 КБ L1 locked cache @0xE0000000 */
volatile uint32_t g_irq_pending;

static uint32_t pi_intsr, pi_intmr;
static uint32_t di_regs[10];
static uint32_t exi_regs[3][5];             /* CSR, MAR, LENGTH, CR, DATA */
static uint64_t s_fifo_bytes;

#define REG32(o) (*(uint32_t*)&s_regs[(o) & 0xFFFC])

static volatile int s_dec_pending;
static volatile int s_dec_armed;
static uint32_t s_stat_mtdec;
static uint32_t si_out[4], si_poll, si_comcsr, si_sr;
static uint32_t s_stat_ext, s_stat_dec, s_stat_di, s_stat_unk;
static uint32_t s_last_unk[8];
static volatile int s_vi_present_req;   /* VI: пора показать XFB (выполняется в потоке гостя) */

void rt_hw_stats(void) {
	uint32_t dr, vx; rt_gx_stats(&dr, &vx);
	rt_log("[gx] FIFO байт=%llu, примитивов=%u, вершин=%u, кадров=%u", (unsigned long long)s_fifo_bytes, dr, vx, rt_gx_frames());
	rt_log("[hw] прерываний ext=%u dec=%u, DI-команд=%u, PI sr=0x%04X mr=0x%04X, DSPCR=0x%04X, неизв.рег=%u [%04X %04X %04X %04X]",
	       s_stat_ext, s_stat_dec, s_stat_di, pi_intsr, pi_intmr, rt_dsp_read16(0x0A), s_stat_unk,
	       s_last_unk[0], s_last_unk[1], s_last_unk[2], s_last_unk[3]);
	rt_log("[hw] DEC=0x%08X взведён=%d ожидает=%d mtdec=%u; VI DI0..3=%08X %08X %08X %08X; SI poll=%08X csr=%08X sr=%08X",
	       rt_decrementer(), s_dec_armed, s_dec_pending, s_stat_mtdec,
	       bswap32(REG32(0x2030)), bswap32(REG32(0x2034)), bswap32(REG32(0x2038)), bswap32(REG32(0x203C)), si_poll, si_comcsr, si_sr);
	{ unsigned af, av; rt_dsp_stats(&af, &av);
	  rt_log("[audio] в буфере=%u кадров, пик=%d, AI DSP %u Гц, AX кадров=%u голосо‑кадров=%u", rt_audio_buffered(), rt_audio_peak_reset(), rt_ai_dsp_rate(), af, av); }
	/* отладка: TC_PEEK="адрес[,адрес...]" — печатать 32‑битные слова памяти гостя */
	const char* pk = getenv("TC_PEEK");
	if (pk && *pk) {
		char line[512]; int n = 0;
		while (*pk && n < 440) {
			char* end; uint32_t a = (uint32_t)strtoul(pk, &end, 16);
			if (end == pk) break;
			n += snprintf(line + n, sizeof line - n, " %08X=%08X", a, R32(g_mem, a & ~3u));
			pk = (*end == ',') ? end + 1 : end;
		}
		rt_log("[peek] r13=%08X%s", g_ctx.r[13], line);
	}
}
/* Регистры прерываний меняют три потока: гость, таймер железа и поток GPU */
static pthread_mutex_t s_pi_mx = PTHREAD_MUTEX_INITIALIZER;
static void pi_change(uint32_t set, uint32_t clr) {
	pthread_mutex_lock(&s_pi_mx);
	pi_intsr = (pi_intsr & ~clr) | set;
	g_irq_pending = ((pi_intsr & pi_intmr) != 0) | (s_dec_pending ? 2 : 0);
	pthread_mutex_unlock(&s_pi_mx);
}
static void update_irq(void) { pi_change(0, 0); }
void rt_raise_pi(uint32_t cause) { pi_change(cause, 0); }
static void clear_pi(uint32_t cause) { pi_change(0, cause); }
void rt_clear_pi(uint32_t cause) { clear_pi(cause); }

#define LOG_LIMITED(...) do { static int n_; if (n_++ < 20) rt_log(__VA_ARGS__); } while (0)

/* ------------------------------------------------------------------ DI */
static void di_update(void);
/* PI_VI — уровень: активен, пока в VI DI0..DI3 (0x2030..0x203C) есть бит 31 при разрешённом бите 28 */
static void vi_update(void) {
	int pend = 0;
	for (int i = 0; i < 4; i++) {
		uint32_t v = bswap32(REG32(0x2030 + 4 * i));
		if ((v & 0x80000000u) && (v & 0x10000000u)) pend = 1;
	}
	if (pend) rt_raise_pi(PI_VI); else clear_pi(PI_VI);
}

static void di_exec(void) {
	uint32_t cmd = di_regs[2];
	if (s_stat_di++ < (getenv("TC_DI_LOG") ? 100000u : 24u)) rt_log("DI: cmd %08X %08X %08X mar=%08X len=%08X", cmd, di_regs[3], di_regs[4], di_regs[5], di_regs[6]);
	{ static int bt = -1; if (bt < 0) { const char* e = getenv("TC_DI_LOG"); bt = e && *e == '2'; } if (bt) rt_guest_bt(); }   /* TC_DI_LOG=2 — с цепочкой вызовов */
	switch (cmd >> 24) {
	case 0xA8: { /* READ: смещение>>2 в CMDBUF1, длина в CMDBUF2, DMA по адресу MAR */
		uint32_t off = di_regs[3] << 2, len = di_regs[4], mar = di_regs[5] & 0x03FFFFE0u;
	#ifdef PPC_WATCH
	{ void rt_watch_dma(uint32_t, uint32_t, const char*); rt_watch_dma(mar, len, "DI"); }
#endif
	if (len && rt_disc_read(off, g_mem + (mar & GUEST_MEM_MASK), len) != 0)
			rt_log("DI: ошибка чтения off=0x%08X len=0x%X", off, len);
		di_regs[6] = 0;
		break;
	}
	case 0x12: { /* inquiry: ревизия 0x0002, код устройства 0x2002, дата прошивки 2002-04-02 */
		static const uint8_t inq[32] = { 0x00, 0x00, 0x00, 0x02, 0x20, 0x02, 0x04, 0x02, 0x61, 0x00, 0x00, 0x00 };
		memcpy(g_mem + (di_regs[5] & GUEST_MEM_MASK), inq, 32);
		di_regs[6] = 0;
		break;
	}
	case 0xE0: di_regs[8] = 0; break;     /* request error */
	case 0xE3: case 0xE4: case 0xAB: break; /* stop motor / audio stream / seek */
	default: rt_log("DI: команда 0x%08X не реализована", cmd); break;
	}
	di_regs[7] &= ~1u;            /* DICR.TSTART = 0 */
	di_regs[0] |= 0x10;           /* DISR.TCINT */
	di_update();
}

/* PI_DI — уровень: DISR (DE 2/1, TC 4/3, BRK 6/5 — статус/маска), DICVR (CVR 2/1) */
static void di_update(void) {
	uint32_t sr = di_regs[0], cvr = di_regs[1];
	int pend = ((sr & 0x04) && (sr & 0x02)) || ((sr & 0x10) && (sr & 0x08)) ||
	           ((sr & 0x40) && (sr & 0x20)) || ((cvr & 0x04) && (cvr & 0x02));
	if (pend) rt_raise_pi(PI_DI); else clear_pi(PI_DI);
}

static void di_write(uint32_t o, uint32_t v) {
	uint32_t i = (o >> 2) % 10;
	if (i == 0) { /* DISR: биты прерываний сбрасываются записью 1 */
		LOG_LIMITED("DISR W = %08X (было %08X)", v, di_regs[0]);
		uint32_t ack = v & 0x54;
		di_regs[0] = (di_regs[0] & ~ack & 0x54) | (v & 0x2B);
		di_update();
		return;
	}
	if (i == 1) { /* DICVR: бит 2 сбрасывается записью 1, бит 0 = крышка открыта (всегда 0) */
		di_regs[1] = (di_regs[1] & ~(v & 4) & 4) | (v & 2);
		di_update();
		return;
	}
	di_regs[i] = v;
	if (i == 7 && (v & 1)) di_exec();
}

/* ------------------------------------------------------------------ EXI */
static uint32_t exi_read(uint32_t o) {
	uint32_t ch = o / 0x14, r = (o % 0x14) >> 2;
	if (ch > 2) return 0;
	uint32_t v = exi_regs[ch][r];
	if (r == 0) {
		/* CSR.EXT (бит 12): устройство подключено. Канал 0 = слот A, канал 1 = слот B.
		   Карта памяти бывает только в слоте A; канал 0 устройство 1 (SRAM/RTC) отвечает всегда. */
		v &= ~(1u << 12);
		if (ch == 0 && rt_memcard_present()) v |= 1u << 12;
	}
	return v;
}

/* --- Устройство EXI 0:1 — загрузочное ПЗУ (IPL) + RTC + SRAM.
 * Первое immediate‑слово после выбора — команда: бит 31 = запись; адрес < 0x20000000 — ПЗУ
 * (смещение = адрес >> 6), 0x20000000 — RTC, 0x20000100.. — SRAM ((адрес-0x20000100) >> 6).
 * Дальше чтения/записи идут последовательно. ПЗУ консоли у нас нет: в область ANSI‑шрифта
 * (0x1FCF00) кладётся собственный шрифт (см. ipl_build_font), всё остальное — нули. */
#define IPL_FONT_ANSI_OFF 0x1FCF00u
#define IPL_FONT_ANSI_MAX 0x3000u
static uint8_t  s_ipl_font[IPL_FONT_ANSI_MAX];
static uint32_t s_ipl_font_len;
static uint8_t  s_sram[64];
static struct { int have_cmd; uint32_t cmd; uint32_t pos; } s_ipl;

static void put_be16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* Сжатие Yay0: литералы и повторы с дистанцией 1 (для пустых листов глифов этого достаточно). */
static uint32_t yay0_encode(const uint8_t* src, uint32_t n, uint8_t* out, uint32_t cap) {
	static uint32_t mask[4096]; static uint16_t links[4096]; static uint8_t chunk[16384];
	uint32_t nm = 0, nl = 0, nc = 0, bit = 0, cur = 0, i = 0;
	while (i < n) {
		uint32_t run = 0;
		if (i > 0) while (i + run < n && run < 0x111 && src[i + run] == src[i - 1]) run++;
		if (run >= 3) {
			if (run >= 0x12) { links[nl++] = 0x0000; chunk[nc++] = (uint8_t)(run - 0x12); }
			else links[nl++] = (uint16_t)((run - 2) << 12);
			i += run;
		} else {
			cur |= 0x80000000u >> bit;
			chunk[nc++] = src[i++];
		}
		if (++bit == 32) { mask[nm++] = cur; cur = 0; bit = 0; }
	}
	if (bit) mask[nm++] = cur;
	uint32_t link_off = 0x10 + nm * 4, chunk_off = link_off + nl * 2, total = chunk_off + nc;
	if (total > cap) return 0;
	memcpy(out, "Yay0", 4); put_be32(out + 4, n); put_be32(out + 8, link_off); put_be32(out + 12, chunk_off);
	for (uint32_t k = 0; k < nm; k++) put_be32(out + 0x10 + 4 * k, mask[k]);
	for (uint32_t k = 0; k < nl; k++) put_be16(out + link_off + 2 * k, links[k]);
	memcpy(out + chunk_off, chunk, nc);
	return total;
}

/* Шрифт ANSI в формате OSFontHeader: 224 символа 0x20..0xFF, ячейка 16x24, 2 листа 256x192 (I4 после
 * развёртки из 2 бит/пиксель). Глифы пока пустые — шрифт нужен лишь экранам ошибок привода (TRC). */
static void ipl_build_font(void) {
	static uint8_t f[0x120 + 0x6000];
	memset(f, 0, sizeof f);
	put_be16(f + 0x00, 0);      /* fontType: ANSI */
	put_be16(f + 0x02, 0x20);   /* firstChar */
	put_be16(f + 0x04, 0xFF);   /* lastChar */
	put_be16(f + 0x06, 0x20);   /* invalChar */
	put_be16(f + 0x08, 18);     /* ascent */
	put_be16(f + 0x0A, 6);      /* descent */
	put_be16(f + 0x0C, 16);     /* width */
	put_be16(f + 0x0E, 24);     /* leading */
	put_be16(f + 0x10, 16);     /* cellWidth */
	put_be16(f + 0x12, 24);     /* cellHeight */
	put_be32(f + 0x14, 0x6000); /* sheetSize (I4) */
	put_be16(f + 0x18, 0);      /* sheetFormat: GX_TF_I4 */
	put_be16(f + 0x1A, 16);     /* sheetColumn */
	put_be16(f + 0x1C, 8);      /* sheetRow */
	put_be16(f + 0x1E, 256);    /* sheetWidth */
	put_be16(f + 0x20, 192);    /* sheetHeight */
	put_be16(f + 0x22, 0x30);   /* widthTable */
	put_be32(f + 0x24, 0x120);  /* sheetImage */
	put_be32(f + 0x28, 0xC000); /* sheetFullSize (I4, оба листа) */
	f[0x2C] = 0x00; f[0x2D] = 0x55; f[0x2E] = 0xAA; f[0x2F] = 0xFF;   /* уровни яркости 2‑битных пикселей */
	for (int i = 0; i < 224; i++) f[0x30 + i] = 12;                     /* ширины символов */
	s_ipl_font_len = yay0_encode(f, sizeof f, s_ipl_font, sizeof s_ipl_font);
	if (!s_ipl_font_len) rt_log("IPL: шрифт не поместился в 0x%X байт", IPL_FONT_ANSI_MAX);
}

static uint8_t ipl_byte(uint32_t i) {
	uint32_t a = s_ipl.cmd & 0x7FFFFFFFu;
	if (a < 0x20000000u) {
		uint32_t off = (a >> 6) + i;
		if (off >= IPL_FONT_ANSI_OFF && off - IPL_FONT_ANSI_OFF < s_ipl_font_len) return s_ipl_font[off - IPL_FONT_ANSI_OFF];
		return 0;
	}
	if (a == 0x20000000u) {   /* RTC: секунды с 2000‑01‑01, старшим байтом вперёд */
		uint32_t t = (uint32_t)((int64_t)time(NULL) - 946684800LL);
		return (uint8_t)(t >> (8 * (3 - (i & 3))));
	}
	if (a >= 0x20000100u && a < 0x20000200u) {
		uint32_t off = ((a - 0x20000100u) >> 6) + i;
		return off < sizeof s_sram ? s_sram[off] : 0;
	}
	return 0;
}

static int ipl_selected(void) { return (exi_regs[0][0] & (7u << 7)) == (2u << 7); }  /* CS1 */

static int card_selected(void) { return (exi_regs[0][0] & (7u << 7)) == (1u << 7) && rt_memcard_present(); }   /* CS0 */

/* PI_EXI — уровень: EXIINT(1/0), TCINT(3/2), EXTINT(11/10) каждого канала с их масками */
static void exi_update(void) {
	int pend = 0;
	for (int c = 0; c < 3; c++) {
		uint32_t v = exi_regs[c][0];
		if ((v & 3) == 3 || (v & 0xC) == 0xC || (v & 0xC00) == 0xC00) pend = 1;
	}
	if (pend) rt_raise_pi(PI_EXI); else clear_pi(PI_EXI);
}

static void exi_write(uint32_t o, uint32_t v) {
	uint32_t ch = o / 0x14, r = (o % 0x14) >> 2;
	if (ch > 2) return;
	if (r == 0) { /* CSR: биты прерываний (1,3,11) сбрасываются записью 1 */
		uint32_t ack = v & 0x80A;
		int was = card_selected();
		exi_regs[ch][0] = (exi_regs[ch][0] & ~ack & 0x80A) | (v & ~0x80Au);
		if (ch == 0 && !ipl_selected()) s_ipl.have_cmd = 0;
		if (ch == 0 && was != card_selected()) {
			rt_memcard_select(!was);
			if (was && rt_memcard_irq()) exi_regs[0][0] |= 2;      /* запись или стирание завершены */
		}
		exi_update();
		return;
	}
	exi_regs[ch][r] = v;
	if (r == 3 && (v & 1)) {          /* CR.TSTART */
		uint32_t dma = v & 2, rw = (v >> 2) & 3;
		int ipl = ch == 0 && ipl_selected();
		if (ch == 0 && card_selected()) {
			uint32_t len = dma ? exi_regs[0][2] : ((v >> 4) & 3) + 1, in = exi_regs[0][4], out = 0;
			uint8_t* p = g_mem + (exi_regs[0][1] & 0x01FFFFE0u);
			for (uint32_t k = 0; k < len; k++) {
				uint8_t b = rw == 0 ? 0 : dma ? p[k] : (uint8_t)(in >> (24 - 8 * k));
				uint8_t r = rt_memcard_byte(b);
				if (rw != 1) { if (dma) p[k] = r; else out |= (uint32_t)r << (24 - 8 * k); }
			}
			if (!dma && rw != 1) exi_regs[0][4] = out;
		} else if (ipl && !dma && rw == 1 && !s_ipl.have_cmd) {          /* команда устройства */
			s_ipl.cmd = exi_regs[0][4]; s_ipl.have_cmd = 1; s_ipl.pos = 0;
		} else if (ipl && s_ipl.have_cmd && (s_ipl.cmd & 0x80000000u)) {
			/* запись в SRAM/UART: SRAM запоминаем, остальное игнорируем */
			uint32_t a = s_ipl.cmd & 0x7FFFFFFFu, len = dma ? exi_regs[0][2] : ((v >> 4) & 3) + 1;
			for (uint32_t k = 0; k < len; k++) {
				uint8_t b = dma ? g_mem[((exi_regs[0][1] & 0x03FFFFE0u) + k) & GUEST_MEM_MASK]
				                : (uint8_t)(exi_regs[0][4] >> (24 - 8 * k));
				if (a >= 0x20000100u && a < 0x20000200u) {
					uint32_t off = ((a - 0x20000100u) >> 6) + s_ipl.pos + k;
					if (off < sizeof s_sram) s_sram[off] = b;
				}
			}
			s_ipl.pos += len;
		} else if (dma && rw == 0) {  /* DMA-чтение */
			uint32_t mar = exi_regs[ch][1] & 0x03FFFFE0u, len = exi_regs[ch][2];
			uint8_t* dst = g_mem + (mar & GUEST_MEM_MASK);
			if (ipl && s_ipl.have_cmd) { for (uint32_t k = 0; k < len; k++) dst[k] = ipl_byte(s_ipl.pos + k); s_ipl.pos += len; }
			else if (len) {
#ifdef PPC_WATCH
				void rt_watch_dma(uint32_t, uint32_t, const char*); rt_watch_dma(mar, len, "EXI");
#endif
				memset(dst, 0, len);   /* устройства нет -> нули */
			}
		} else if (!dma && rw != 1) {
			uint32_t val = 0;
			if (ipl && s_ipl.have_cmd) {
				uint32_t len = ((v >> 4) & 3) + 1;
				for (uint32_t k = 0; k < len; k++) val |= (uint32_t)ipl_byte(s_ipl.pos + k) << (24 - 8 * k);
				s_ipl.pos += len;
			}
			exi_regs[ch][4] = val;    /* immediate read */
		}
		exi_regs[ch][3] &= ~1u;
		exi_regs[ch][0] |= 1u << 3;   /* TCINT */
		exi_update();
	}
}

/* ------------------------------------------------------------------ AI (0xCC006C00)
 * 0x00 AICR: 0 PSTAT (воспроизведение потока), 1 AFR (48 кГц), 2 AIINTMSK, 3 AIINT,
 *            4 AIINTVLD, 5 SCRESET, 6 DSP 32 кГц
 * 0x04 AIVR громкость, 0x08 AISCNT счётчик сэмплов, 0x0C AIIT порог прерывания */
static uint32_t ai_cr, ai_vr, ai_it, ai_cnt_base;
static uint64_t ai_t0;

static uint32_t ai_count(void) {
	if (!(ai_cr & 1)) return ai_cnt_base;
	uint64_t rate = (ai_cr & 2) ? 48000 : 32000;
	return ai_cnt_base + (uint32_t)((rt_host_ticks_ns() - ai_t0) * rate / 1000000000ull);
}
static uint32_t ai_read(uint32_t o) {
	switch (o) {
	case 0x00: return ai_cr;
	case 0x04: return ai_vr;
	case 0x08: return ai_count();
	default:   return ai_it;
	}
}
static void ai_write(uint32_t o, uint32_t v) {
	switch (o) {
	case 0x00: {
		uint32_t cnt = ai_count();
		if (v & 0x20) cnt = 0;                         /* SCRESET */
		if ((v & 8)) { ai_cr &= ~8u; clear_pi(PI_AI); } /* AIINT: запись 1 сбрасывает */
		ai_cr = (ai_cr & 8) | (v & ~0x28u);
		ai_cnt_base = cnt; ai_t0 = rt_host_ticks_ns();
		break;
	}
	case 0x04: ai_vr = v; break;
	case 0x08: break;
	default:   ai_it = v; break;
	}
}
/* частота DMA‑потока DSP: AICR бит 6 (AIDFR) = 1 — 32 кГц, 0 — 48 кГц */
uint32_t rt_ai_dsp_rate(void) { return (ai_cr & 0x40) ? 32000u : 48000u; }

static void ai_tick(void) {
	if ((ai_cr & 1) && (ai_cr & 4) && !(ai_cr & 8) && ai_it && ai_count() >= ai_it) {
		ai_cr |= 8;
		rt_raise_pi(PI_AI);
	}
}

/* ------------------------------------------------------------------ SI (0xCC006400) — контроллеры
 * 0x00+12*ch OUTBUF, 0x04 INBUFH, 0x08 INBUFL; 0x30 SIPOLL; 0x34 COMCSR; 0x38 SISR; 0x80..0xFF буфер.
 * Подключён только порт 1 (ch 0) — стандартный контроллер (ID 0x0900). Состояние кнопок даёт платформа. */

static uint8_t  si_io[128];
static volatile uint16_t s_pad_btn;
static volatile uint8_t  s_pad_ax[6] = { 0x80, 0x80, 0x80, 0x80, 0, 0 };   /* sx sy cx cy l r */

void rt_pad_set(uint16_t buttons, const uint8_t axes[6]) {
	s_pad_btn = buttons;
	for (int i = 0; i < 6; i++) s_pad_ax[i] = axes[i];
}

static void si_update_irq(void) {
	int rdst = (si_sr & ((1u << 29) | (1u << 21) | (1u << 13) | (1u << 5))) != 0;
	si_comcsr = (si_comcsr & ~(1u << 28)) | (rdst ? 1u << 28 : 0);
	int pend = ((si_comcsr >> 31) & (si_comcsr >> 30) & 1) || ((si_comcsr >> 28) & (si_comcsr >> 27) & 1);
	if (pend) rt_raise_pi(PI_SI); else clear_pi(PI_SI);
}

static uint32_t si_status_hi(void) {
	/* бит 0x80 (PAD_USE_ORIGIN) у проводного геймпада стоит всегда: без него SDK обнуляет стики */
	return (uint32_t)((s_pad_btn & 0x1F7F) | 0x80) << 16 | (uint32_t)s_pad_ax[0] << 8 | s_pad_ax[1];
}
static uint32_t si_status_lo(void) {
	return (uint32_t)s_pad_ax[2] << 24 | (uint32_t)s_pad_ax[3] << 16 | (uint32_t)s_pad_ax[4] << 8 | s_pad_ax[5];
}

static void si_transfer(void) {
	int ch = (si_comcsr >> 1) & 3;
	uint32_t inlen = (si_comcsr >> 8) & 0x7F; if (!inlen) inlen = 128;
	uint8_t cmd = si_io[0];
	uint8_t resp[128]; memset(resp, 0, sizeof resp);
	int ok = ch == 0;
	if (ok) {
		switch (cmd) {
		case 0x00: case 0xFF: resp[0] = 0x09; resp[1] = 0x00; resp[2] = 0x00; break;
		case 0x41: case 0x42:
			resp[0] = 0x00; resp[1] = 0x80; resp[2] = 0x80; resp[3] = 0x80; resp[4] = 0x80; resp[5] = 0x80;
			resp[6] = 0x00; resp[7] = 0x00; break;
		case 0x40: {
			uint32_t h = si_status_hi(), l = si_status_lo();
			for (int i = 0; i < 4; i++) { resp[i] = (uint8_t)(h >> (24 - 8 * i)); resp[4 + i] = (uint8_t)(l >> (24 - 8 * i)); }
			break;
		}
		default: { static int w; if (w++ < 4) rt_log("SI: неизвестная команда 0x%02X", cmd); break; }
		}
		memcpy(si_io, resp, inlen);
	} else {
		si_comcsr |= 1u << 29;                         /* COMERR */
		si_sr |= 1u << (27 - 8 * ch);                  /* NOREP */
	}
	si_comcsr &= ~1u;
	si_comcsr |= 1u << 31;                             /* TCINT */
	si_update_irq();
}

static uint32_t si_read(uint32_t o) {
	if (o >= 0x80) { uint32_t i = o - 0x80; return (uint32_t)si_io[i] << 24 | (uint32_t)si_io[i + 1] << 16 | (uint32_t)si_io[i + 2] << 8 | si_io[i + 3]; }
	if (o < 0x30) {
		int ch = o / 12, r = (o % 12) / 4;
		if (r == 0) return si_out[ch];
		if (ch != 0) return 0x80000000u;               /* ERRSTAT: устройства нет */
		if (r == 1) { si_sr &= ~(1u << 29); si_update_irq(); return si_status_hi(); }
		return si_status_lo();
	}
	switch (o) {
	case 0x30: return si_poll;
	case 0x34: return si_comcsr;
	case 0x38: return si_sr;
	default:   return 0;
	}
}

static void si_write(uint32_t o, uint32_t v) {
	if (o >= 0x80) { uint32_t i = o - 0x80; si_io[i] = (uint8_t)(v >> 24); si_io[i + 1] = (uint8_t)(v >> 16); si_io[i + 2] = (uint8_t)(v >> 8); si_io[i + 3] = (uint8_t)v; return; }
	if (o < 0x30) { if ((o % 12) == 0) si_out[o / 12] = v; return; }
	switch (o) {
	case 0x30: si_poll = v; break;
	case 0x34:
		if (v & (1u << 31)) si_comcsr &= ~(1u << 31);  /* сброс TCINT */
		si_comcsr = (si_comcsr & ((1u << 31) | (1u << 29) | (1u << 28))) | (v & ~((1u << 31) | (1u << 29) | (1u << 28)));
		if (v & (1u << 29)) si_comcsr &= ~(1u << 29);
		if (v & 1) si_transfer(); else si_update_irq();
		break;
	case 0x38:
		si_sr &= ~(v & 0x0F0F0F0Fu);                   /* ошибки сбрасываются записью 1 */
		break;
	default: break;
	}
}

/* Раз в кадр VI: новые данные опроса для включённых каналов. */
static void si_vi_poll(void) {
	if (si_poll & (1u << 7)) { si_sr |= 1u << 29; si_update_irq(); }
}

/* ------------------------------------------------------------------ общий доступ */
uint32_t hw_read32(uint8_t* base, uint32_t a) {
	(void)base;
	if ((a >> 28) == 0xE) { uint32_t v; memcpy(&v, &s_locked_cache[a & 0x3FFF], 4); return bswap32(v); }
	if ((a & 0xFF000000u) != 0xCC000000u) { LOG_LIMITED("R32 вне памяти 0x%08X", a); { static int n; if (n++ < 6) rt_guest_bt(); } return 0; }
	uint32_t o = a & 0xFFFF;
	if (o == 0x3000) return pi_intsr;
	if (o == 0x3004) return pi_intmr;
	if (o == 0x302C) return 0x246500B1;          /* PI_FLIPPER_REV */
	if (o >= 0x6000 && o < 0x6040) return di_regs[((o - 0x6000) >> 2) % 10];
	if (o >= 0x6800 && o < 0x683C) return exi_read(o - 0x6800);
	if ((o & 0xFF00) == 0x5000) return ((uint32_t)rt_dsp_read16(o & 0xFF) << 16) | rt_dsp_read16((o & 0xFF) + 2);
	if (o >= 0x6C00 && o < 0x6C10) return ai_read(o - 0x6C00);
	if ((o & 0xFF00) == 0x6400) return si_read(o & 0xFF);
	if ((o & 0xFF00) != 0x2000) { s_stat_unk++; s_last_unk[s_stat_unk & 3] = o; }
	return bswap32(REG32(o));
}

void rt_gx_fifo_w32(uint32_t be);
void hw_write32(uint8_t* base, uint32_t a, uint32_t v) {
	(void)base;
	if (PPC_LIKELY((a & 0xFFFF8000u) == 0xCC008000u)) { s_fifo_bytes += 4; rt_gx_fifo_w32(bswap32(v)); return; }   /* GX FIFO */
	if ((a >> 28) == 0xE) { v = bswap32(v); memcpy(&s_locked_cache[a & 0x3FFF], &v, 4); return; }
	if ((a & 0xFF000000u) != 0xCC000000u) { LOG_LIMITED("W32 вне памяти 0x%08X = 0x%08X", a, v); return; }
	uint32_t o = a & 0xFFFF;
	if (o == 0x3000) { clear_pi(v); return; }
	if (o == 0x3004) { pi_intmr = v; update_irq(); return; }
	if (o >= 0x6000 && o < 0x6040) { di_write(o - 0x6000, v); return; }
	if (o >= 0x6800 && o < 0x683C) { exi_write(o - 0x6800, v); return; }
	if ((o & 0xFF00) == 0x5000) { rt_dsp_write16(o & 0xFF, (uint16_t)(v >> 16)); rt_dsp_write16((o & 0xFF) + 2, (uint16_t)v); return; }
	if (o >= 0x6C00 && o < 0x6C10) { ai_write(o - 0x6C00, v); return; }
	if ((o & 0xFF00) == 0x6400) { si_write(o & 0xFF, v); return; }
	REG32(o) = bswap32(v);
	if (o >= 0x2030 && o < 0x2040) { LOG_LIMITED("VI W32 %04X = %08X", o, v); vi_update(); }
}

uint16_t hw_read16(uint8_t* base, uint32_t a) {
	if ((a >> 28) == 0xE) return (uint16_t)(hw_read32(base, a & ~3u) >> ((a & 2) ? 0 : 16));
	uint32_t o = a & 0xFFFF;
	/* VI: счётчики позиции луча — отдаём «вертикальный бланк», чтобы циклы ожидания не висли */
	if (o == 0x202C || o == 0x202E) return 1;
	if ((o & 0xFF00) == 0x5000) return rt_dsp_read16(o & 0xFF);
	if ((o & 0xFF00) == 0x1000) return rt_pe_read16(o & 0xFF);
	if (o == 0x0000) return 0x000C;   /* CP_SR: GP read idle + command idle */
	uint16_t v; memcpy(&v, &s_regs[o & 0xFFFE], 2);
	return bswap16(v);
}
void hw_write16(uint8_t* base, uint32_t a, uint16_t v) {
	(void)base;
	if ((a >> 28) == 0xE) { uint16_t s = bswap16(v); memcpy(&s_locked_cache[a & 0x3FFF], &s, 2); return; }
	if ((a & 0xFFFF) >= 0x8000) { uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v }; s_fifo_bytes += 2; rt_gx_fifo_push(b, 2); return; }
	if ((a & 0xFF00) == 0x1000) { rt_pe_write16(a & 0xFF, v); return; }
	if ((a & 0xFF00) == 0x5000) { rt_dsp_write16(a & 0xFF, v); return; }
	uint16_t s = bswap16(v);
	memcpy(&s_regs[a & 0xFFFE], &s, 2);
	if ((a & 0xFFFF) >= 0x2030 && (a & 0xFFFF) < 0x2040) { LOG_LIMITED("VI W16 %04X = %04X", a & 0xFFFF, v); vi_update(); }
}
uint8_t hw_read8(uint8_t* base, uint32_t a) {
	(void)base;
	if ((a >> 28) == 0xE) return s_locked_cache[a & 0x3FFF];
	return s_regs[a & 0xFFFF];
}
void hw_write8(uint8_t* base, uint32_t a, uint8_t v) {
	(void)base;
	if ((a >> 28) == 0xE) { s_locked_cache[a & 0x3FFF] = v; return; }
	if ((a & 0xFFFF) >= 0x8000) { s_fifo_bytes += 1; rt_gx_fifo_push(&v, 1); return; }
	s_regs[a & 0xFFFF] = v;
}

void rt_gx_fifo_set_wpar(uint32_t v) { (void)v; }
void rt_locked_cache_zero(uint32_t ea) { memset(&s_locked_cache[ea & 0x3FE0], 0, 32); }
void rt_locked_cache_dma(uint8_t* base, uint32_t dmau, uint32_t dmal) {
	uint32_t lc = dmau & 0x3FE0, mem = dmal & 0x01FFFFE0;
	uint32_t len = (((dmau & 0x1F) << 2) | ((dmal >> 2) & 3)); if (!len) len = 128;
	len *= 32;
	if (lc + len > sizeof s_locked_cache) len = sizeof s_locked_cache - lc;
	if (dmal & 0x10) memcpy(base + mem, &s_locked_cache[lc], len);   /* LD=1: cache -> RAM */
	else             memcpy(&s_locked_cache[lc], base + mem, len);
}

void rt_hw_init(void) {
	memset(s_locked_cache, 0, sizeof s_locked_cache);
	memset(s_regs, 0, sizeof s_regs);
	memset(di_regs, 0, sizeof di_regs);
	memset(exi_regs, 0, sizeof exi_regs);
	memset(&s_ipl, 0, sizeof s_ipl);
	si_poll = si_comcsr = si_sr = 0;
	ipl_build_font();
	pi_intsr = pi_intmr = 0;
	s_dec_pending = s_dec_armed = 0;
	s_vi_present_req = 0;
	ai_cr = ai_vr = ai_it = ai_cnt_base = 0;
	g_irq_pending = 0;
	memset(s_sram, 0, sizeof s_sram);
	s_sram[0x3A] = s_sram[0x3B] = 0xFF;   /* контрольные суммы flashID карт (сами flashID нулевые) */
	rt_dsp_init();
}

/* Декрементер: исключение 0x900 при переходе DEC через ноль (OSAlarm, OSSleepTicks). */
void rt_dec_armed(void) { s_stat_mtdec++; s_dec_armed = 1; s_dec_pending = 0; update_irq(); }

/* Игра показывает кадр только по обратному ходу луча и не чаще 30 раз в секунду. Кадр, который уже опоздал
 * (больше двух периодов после прошлого показа), ждать следующего луча не заставляем: иначе частота падает
 * ступенями 30, 20, 15, 12. Зовётся, когда игра уснула в ожидании луча (threads.c). */
#define VI_NS 16666667ull
static volatile int s_vi_pull, s_vi_waited; static volatile uint64_t s_flip;
void rt_vi_wait(int first) {
	if (first && rt_host_ticks_ns() - s_flip > 2 * VI_NS) s_vi_pull = 1;
	s_vi_waited = 1;
}

/* Вызывается ~1000 раз в секунду из потока платформы. */
void rt_hw_tick(void) {
	static uint64_t next_vi;
	uint64_t now = rt_host_ticks_ns();
	if (s_dec_armed && (int32_t)rt_decrementer() < 0) {
		s_dec_armed = 0;
		s_dec_pending = 1;
		update_irq();
	}
	ai_tick();
	rt_dsp_tick(now);
	rt_memcard_tick(now);
	int pull = s_vi_pull; s_vi_pull = 0;
	if (now < next_vi && !(pull && next_vi - now <= VI_NS)) return;
	next_vi += VI_NS;                                    /* досрочный луч сдвигает только себя: в среднем ровно 60 Гц */
	if (next_vi + 4 * VI_NS < now) next_vi = now + VI_NS;
	if (s_vi_waited) { s_vi_waited = 0; s_flip = now; }
	s_vi_present_req = 1;
	si_vi_poll();
	/* VI DI0 (0xCC002030): бит 31 — статус прерывания, бит 28 — разрешение */
	uint32_t di0 = bswap32(REG32(0x2030));
	if (di0 & (1u << 28)) {
		REG32(0x2030) = bswap32(di0 | (1u << 31));
		vi_update();
	}
}

/* ------------------------------------------------------------------ доставка прерываний
 * Внешнее прерывание доставляется в безопасной точке (обратный переход, mtmsr EE=1):
 * сохраняем регистры в текущий OSContext гостя, вызываем обработчик из
 * __OSExceptionTable (0x80003000 + 4*4), он завершается rfi, после чего
 * восстанавливаем исходное состояние. Переключение потоков внутри обработчика
 * здесь не поддерживается — для этого потоки OS перехватываются HLE (см. hle.c).
 */
extern volatile int g_rfi_flag;
int  hle_irq_enter(PPCContext* c, uint32_t ctx, void** jb_out);
void hle_irq_leave(PPCContext* c);
int  hle_irq_depth(PPCContext* c);
void rt_check_sp(const PPCContext* c, const char* where, uint32_t ctx);

/* В потоке гостя: показать XFB, выбранный VI (TFBL), если он не пришёл копией из EFB. */
static void vi_present(void) {
	uint32_t tfbl = bswap32(REG32(0x201C));
	uint32_t xfb = (tfbl & 0x10000000u) ? (tfbl & 0xFFFFFFu) << 5 : (tfbl & 0xFFFFFFu);
	uint32_t vtr_dcr = bswap32(REG32(0x2000));
	int acv = (int)((vtr_dcr >> 20) & 0x3FF);
	int nin = (int)((vtr_dcr >> 2) & 1);
	int w = (int)(((bswap32(REG32(0x2048)) >> 24) & 0x7F) * 16);
	int hgt = nin ? acv : acv * 2;
	if (!xfb || w < 64 || w > 720 || hgt < 64 || hgt > 576) return;
	rt_gx_vi_present(xfb, w, hgt);
}

void ppc_service_irq(PPCContext* c, uint8_t* base) {
	if (s_vi_present_req) { s_vi_present_req = 0; vi_present(); }
	if (!(c->msr & 0x8000) || !g_irq_pending || hle_irq_depth(c)) return;
	/* приоритет: внешнее прерывание (4), затем декрементер (8) */
	int exc = (pi_intsr & pi_intmr) ? 4 : 8;
	if (exc == 8) { s_dec_pending = 0; update_irq(); s_stat_dec++; } else s_stat_ext++;
	uint32_t handler = R32(base, 0x80003000 + 4 * exc);
	uint32_t ctx = R32(base, 0x800000D4);
	if (!handler || !ctx) { LOG_LIMITED("irq%d пропущено: handler=%08X ctx=%08X sr=%04X msr=%08X", exc, handler, ctx, pi_intsr, c->msr); return; }
	static int dbg;
	int log_this = getenv("TC_IRQ_LOG") && dbg++ < 40;
	if (log_this) rt_log("irq%d: до   sr=%04X mr=%04X VI0=%08X DISR=%02X osmask=%08X/%08X", exc, pi_intsr, pi_intmr,
	                     bswap32(REG32(0x2030)), di_regs[0], R32(base, 0x800000C4), R32(base, 0x800000C8));
	void* jb;
	if (hle_irq_enter(c, ctx, &jb) != 0) return;
	if (setjmp(*(jmp_buf*)jb)) {
		/* обработчик завершился через OSLoadContext(прерванный контекст): снимок уже восстановлен */
		if (log_this) rt_log("irq: после sr=%04X VI0=%08X DISR=%02X", pi_intsr, bswap32(REG32(0x2030)), di_regs[0]);
		hle_irq_leave(c);
		return;
	}
	PPCContext saved = *c;
	/* OSContext: gpr[32] @0, cr @0x80, lr @0x84, ctr @0x88, srr0 @0x198, srr1 @0x19C */
	for (int i = 0; i < 32; i++) W32(base, ctx + 4 * i, c->r[i]);
	W32(base, ctx + 0x80, c->cr); W32(base, ctx + 0x84, c->lr); W32(base, ctx + 0x88, c->ctr);
	W32(base, ctx + 0x198, 0); W32(base, ctx + 0x19C, c->msr);
	c->srr0 = 0; c->srr1 = c->msr;
	c->msr &= ~0x8000u;
	c->r[3] = exc;          /* __OS_EXCEPTION_EXTERNAL_INTERRUPT / DECREMENTER */
	c->r[4] = ctx;
	g_rfi_flag = 0;
	ppc_call(c, base, handler);
	*c = saved;   /* обработчик вернулся через rfi без OSLoadContext */
	rt_check_sp(c, "rfi из обработчика", ctx);
	hle_irq_leave(c);
}
