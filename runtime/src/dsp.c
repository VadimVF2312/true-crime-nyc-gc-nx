/* DSP-интерфейс (0xCC005000): почтовые ящики, регистр управления, ARAM и DMA ARAM.
 * Микрокод DSP не исполняется. Пока реализовано ровно столько, чтобы прошла
 * инициализация (__OSInitAudioSystem, ARInit). Протокол микрокода AX (звук) —
 * этап 4 в docs/ROADMAP.md.
 *
 * Регистры (16 бит):
 *   0x00/0x02 CPU->DSP mailbox (hi бит 15 = почта ещё не прочитана DSP)
 *   0x04/0x06 DSP->CPU mailbox (hi бит 15 = есть почта)
 *   0x0A      DSPCR: 0 RES, 1 PIINT, 2 HALT, 3 AIINT, 4 AIINTMSK, 5 ARINT, 6 ARINTMSK,
 *                    7 DSPINT, 8 DSPINTMSK, 9 DSPDMA(занят), 11 DSPINIT
 *   0x12 AR_SIZE, 0x16 AR_MODE, 0x1A AR_REFRESH
 *   0x20/0x22 AR_DMA_MMADDR, 0x24/0x26 AR_DMA_ARADDR, 0x28/0x2A AR_DMA_CNT (бит 31: ARAM->RAM)
 *   0x30..0x3A — AI DMA (поток сэмплов в аудиовыход)
 */
#include "runtime.h"
#include <stdlib.h>

#define ARAM_SIZE (16u << 20)

static uint8_t* s_aram;
static uint16_t s_regs[0x80];
static uint16_t s_dspcr;
static uint32_t s_dsp_mail;       /* текущая почта DSP->CPU */
static int      s_dsp_mail_valid;
static uint32_t s_mq[16];         /* очередь следующих писем DSP->CPU */
static int      s_mq_irq[16];
static int      s_mq_n;

/* Микрокод: 0 — ROM (ждём загрузку задачи), 1 — AX (HLE, ax.c), 2 — приём 10 писем загрузки
 * после NEW_UCODE, 3 — неизвестный микрокод (письма игнорируются). */
static int      s_mode;
static uint32_t s_boot[10];
static int      s_boot_n;
static uint32_t s_rom_key;        /* ROM: ключ 0x80F3xxxx, ждём значение */
static uint32_t s_iram_addr, s_iram_len;

void ax_init(int old_pb, uint8_t* aram, uint32_t aram_size);
int  ax_mail(uint32_t m);
void ax_stats(unsigned* frames, unsigned* voices);

static void dsp_update_irq(void) {
	int pend = ((s_dspcr & 0x08) && (s_dspcr & 0x10)) ||
	           ((s_dspcr & 0x20) && (s_dspcr & 0x40)) ||
	           ((s_dspcr & 0x80) && (s_dspcr & 0x100));
	if (pend) rt_raise_pi(PI_DSP); else rt_clear_pi(PI_DSP);
}

static void send_mail(uint32_t mail, int irq) {
	if (s_dsp_mail_valid) {                       /* ящик занят: в очередь */
		if (s_mq_n < 16) { s_mq[s_mq_n] = mail; s_mq_irq[s_mq_n++] = irq; }
		return;
	}
	s_dsp_mail = mail | 0x80000000u;
	s_dsp_mail_valid = 1;
	if (irq) { s_dspcr |= 0x80; dsp_update_irq(); }
}
void rt_dsp_send_mail(uint32_t mail) { send_mail(mail, 1); }

/* ROM DSP кладёт «готов» без прерывания: SDK (__DSP_boot_task) ждёт его опросом. С прерыванием
 * письмо забирал бы __DSPHandler, и AXInit зависал. */
static void rom_ready(void) { send_mail(0x8071FEED, 0); }

/* AI DMA: 0x30/0x32 адрес, 0x36 бит 15 — запуск, биты 0..14 — длина в 32‑байтных блоках, 0x3A — осталось.
 * Блок «проигрывается» в реальном времени (32 или 48 кГц по AICR бит 6, стерео, 16 бит), после чего
 * выставляется AIDINT (DSPCR бит 3) и защёлкиваются регистры следующего буфера. В начале блока
 * его сэмплы уходят в звуковой выход хоста (audio.c). */
static uint64_t s_aid_end;
static int      s_aid_active;
static uint64_t s_aid_bps = 128000;      /* байт в секунду текущего блока */
uint32_t        g_aid_addr, g_aid_len;   /* текущий буфер — для будущего аудиовывода */

static void aid_start_block(uint64_t now) {
	uint32_t blocks = s_regs[0x36 / 2] & 0x7FFF;
	g_aid_addr = ((uint32_t)s_regs[0x30 / 2] << 16 | s_regs[0x32 / 2]) & 0x03FFFFE0u;
	g_aid_len = blocks * 32;
	s_regs[0x3A / 2] = (uint16_t)blocks;
	uint32_t rate = rt_ai_dsp_rate();
	if (blocks) rt_audio_push_be(g_mem + g_aid_addr, g_aid_len / 4, rate);
	if (!blocks) blocks = 1;
	s_aid_bps = rate * 4ull;
	s_aid_end = now + (uint64_t)blocks * 32ull * 1000000000ull / s_aid_bps;
	s_aid_active = 1;
}

void rt_dsp_tick(uint64_t now) {
	if (!s_aid_active) return;
	if (!(s_regs[0x36 / 2] & 0x8000)) { s_aid_active = 0; s_regs[0x3A / 2] = 0; return; }
	if (now < s_aid_end) {
		uint64_t left = (s_aid_end - now) * s_aid_bps / 1000000000ull / 32ull;
		s_regs[0x3A / 2] = (uint16_t)left;
		return;
	}
	s_dspcr |= 0x08;                 /* AIDINT */
	dsp_update_irq();
	/* следующий блок идёт встык с прошлым: иначе опоздания потока таймера копятся и звук отстаёт */
	aid_start_block(now - s_aid_end < 20000000ull ? s_aid_end : now);
}

static void aram_dma(void) {
	uint32_t mm = ((uint32_t)s_regs[0x20 / 2] << 16 | s_regs[0x22 / 2]) & 0x03FFFFE0u;
	uint32_t ar = ((uint32_t)s_regs[0x24 / 2] << 16 | s_regs[0x26 / 2]) & 0x03FFFFE0u;
	uint32_t cnt = (uint32_t)s_regs[0x28 / 2] << 16 | s_regs[0x2A / 2];
	uint32_t len = cnt & 0x7FFFFFE0u;
	uint32_t full = len;   /* выше 16 МБ ничего нет (расширения ARAM не стоит): читаются нули, запись теряется */
	if (ar >= ARAM_SIZE) len = 0; else if (ar + len > ARAM_SIZE) len = ARAM_SIZE - ar;
	{ static int on = -1; if (on < 0) on = getenv("TC_ARAM_LOG") != NULL;
	  if (on) rt_log("ARAM %s кадр %u ram=0x%08X aram=0x%06X len=0x%X LR=0x%08X", cnt >> 31 ? "->" : "<-", rt_gx_frames(), mm, ar, len, g_cur_ctx->lr); }
	if (mm + full > 0x01800000u) { rt_log("ARAM: DMA мимо RAM: 0x%08X+0x%X", mm, full); return; }
	if (cnt & 0x80000000u) { if (len) memcpy(g_mem + mm, s_aram + ar, len); memset(g_mem + mm + len, 0, full - len); }
	else if (len)          memcpy(s_aram + ar, g_mem + (mm & GUEST_MEM_MASK), len);
	s_regs[0x28 / 2] = s_regs[0x2A / 2] = 0;
	s_dspcr |= 0x20;   /* ARINT */
	dsp_update_irq();
}

/* CRC загруженного IRAM (как HashEctor в Dolphin) — по нему выбирается HLE микрокода */
static uint32_t hash_ector(uint32_t addr, uint32_t len) {
	uint32_t crc = 0;
	for (uint32_t i = 0; i < len; i++) {
		crc ^= g_mem[(addr + i) & GUEST_MEM_MASK];
		crc = (crc << 3) | (crc >> 29);
	}
	return crc;
}

static void boot_ucode(uint32_t iram, uint32_t len, int resumed) {
	uint32_t crc = hash_ector(iram & 0x03FFFFFFu, len);
	int old = crc == 0x4E8A8B21u;
	int ax = old || crc == 0x3AD3B7ACu || crc == 0x3DAF59B9u || crc == 0x07F88145u ||
	         crc == 0xE2136399u || crc == 0x3389A79Eu;
	rt_log("DSP: загружен микрокод IRAM=0x%08X len=0x%X crc=0x%08X -> %s", iram, len, crc,
	       ax ? (old ? "AX (старый PB)" : "AX") : "неизвестный, пробуем как AX");
	s_mode = 1;
	ax_init(old, s_aram, ARAM_SIZE);
	if (resumed) rt_dsp_send_mail(0xDCD10001u);
}

static void dsp_mail_from_cpu(uint32_t m) {
	static int nlog;
	if (nlog++ < 24) rt_log("DSP: почта CPU->DSP %08X (режим %d)", m, s_mode);
	switch (s_mode) {
	case 0:                                        /* ROM: пары «ключ 0x80F3xxxx, значение» */
		if (!s_rom_key && (m & 0xFFFF0000u) == 0x80F30000u) { s_rom_key = m; return; }
		switch (s_rom_key) {
		case 0x80F3A001u: s_iram_addr = m; break;  /* IRAM: адрес в RAM */
		case 0x80F3A002u: s_iram_len = m; break;   /* IRAM: длина в байтах */
		case 0x80F3D001u: boot_ucode(s_iram_addr, s_iram_len, 0); break;   /* вектор старта */
		default: break;
		}
		s_rom_key = 0;
		return;
	case 1: {
		int r = ax_mail(m);
		if (r == 1) { s_mode = 2; s_boot_n = 0; }
		else if (r == 2) { s_mode = 0; s_rom_key = 0; rom_ready(); }
		return;
	}
	case 2:                                        /* NEW_UCODE: 10 писем загрузки */
		s_boot[s_boot_n++] = m;
		if (s_boot_n == 10) boot_ucode(s_boot[3], s_boot[4] & 0xFFFF, 1);
		return;
	default:
		return;
	}
}

uint16_t rt_dsp_read16(uint32_t o) {
	switch (o) {
	case 0x00: return 0;                        /* DSP мгновенно «прочитал» нашу почту */
	case 0x02: return s_regs[1];
	case 0x04:
		return s_dsp_mail_valid ? (uint16_t)(s_dsp_mail >> 16) | 0x8000 : (uint16_t)((s_dsp_mail >> 16) & 0x7FFF);
	case 0x06: {
		uint16_t lo = (uint16_t)s_dsp_mail;
		s_dsp_mail_valid = 0;
		if (s_mq_n) {                              /* следующее письмо из очереди */
			uint32_t m = s_mq[0]; int irq = s_mq_irq[0];
			s_mq_n--;
			memmove(s_mq, s_mq + 1, (size_t)s_mq_n * sizeof s_mq[0]);
			memmove(s_mq_irq, s_mq_irq + 1, (size_t)s_mq_n * sizeof s_mq_irq[0]);
			send_mail(m, irq);
		}
		return lo;
	}
	case 0x0A: return s_dspcr & ~0x0601u;       /* RES, DMA-занят и бит 10 всегда сброшены */
	case 0x16: return s_regs[0x16 / 2] | 1;     /* AR_MODE: бит 0 — контроллер ARAM готов */
	case 0x3A: return s_aid_active ? s_regs[0x3A / 2] : 0;   /* AI DMA: осталось блоков */
	default:   return s_regs[(o >> 1) & 0x7F];
	}
}

void rt_dsp_write16(uint32_t o, uint16_t v) {
	if (o == 0x0A) {
		{ static int n; if (getenv("TC_DSP_LOG") && n++ < 80 && (v ^ s_dspcr) & 0x807) rt_log("DSPCR W %04X (было %04X) LR=0x%08X", v, s_dspcr, g_cur_ctx->lr); }
		uint16_t ack = v & 0xA8;                 /* AIDINT/ARINT/DSPINT: запись 1 сбрасывает */
		uint16_t was_halted = s_dspcr & 0x04;
		s_dspcr = (s_dspcr & ~ack & 0xA8) | (v & ~0xA8u & ~1u);
		if (v & 1) { s_dsp_mail_valid = 0; s_mq_n = 0; s_mode = 0; }   /* сброс DSP */
		/* DSP снят с HALT: ROM/загруженный код отвечает письмом «готов» */
		if (was_halted && !(v & 0x04) && !(v & 1)) rom_ready();
		dsp_update_irq();
		return;
	}
	s_regs[(o >> 1) & 0x7F] = v;
	if (o == 0x2A) aram_dma();
	if (o == 0x36) {
		if ((v & 0x8000) && !s_aid_active) aid_start_block(rt_host_ticks_ns());
		else if (!(v & 0x8000)) s_aid_active = 0;
	}
	if (o == 0x02) dsp_mail_from_cpu((uint32_t)s_regs[0] << 16 | v);
}

void rt_dsp_init(void) {
	if (!s_aram) s_aram = (uint8_t*)calloc(1, ARAM_SIZE);
	memset(s_regs, 0, sizeof s_regs);
	s_dspcr = 0;
	s_dsp_mail_valid = 0;
	s_mq_n = 0; s_mode = 0; s_rom_key = 0;
	s_aid_active = 0;
}

void rt_dsp_stats(unsigned* frames, unsigned* voices) {
	if (s_mode == 1) ax_stats(frames, voices); else *frames = *voices = 0;
}
