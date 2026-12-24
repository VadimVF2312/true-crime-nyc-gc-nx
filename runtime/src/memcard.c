/* Карта памяти в слоте A: устройство EXI 0:0, флеш 16 Мбит (2 МБ, 251 блок) с командами Nintendo.
 * Образ лежит в файле (обычный .raw, как у Dolphin). Если файла нет, создаётся уже отформатированная карта.
 *
 * Обмен побайтовый: выбор устройства (CS) начинает команду, первый байт — код, дальше адрес и данные;
 * запись страницы и стирание сектора выполняются при снятии CS, затем поднимается прерывание EXI.
 * Изменённые секторы сбрасываются в файл из rt_memcard_tick, когда запись затихла на полсекунды. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>

#define CARD_SIZE   (2u << 20)
#define SECTOR      0x2000u
#define N_SECTORS   (CARD_SIZE / SECTOR)
#define CARD_ID     0x00000010u          /* размер в Мбит */
#define ST_BUSY     0x80
#define ST_UNLOCKED 0x40
#define ST_READY    0x01

static uint8_t* s_card;
static char     s_path[512];
static uint8_t  s_status, s_cmd, s_int_on, s_int_set;
static uint32_t s_pos, s_addr;
static uint8_t  s_page[128];
static volatile uint8_t  s_dirty[N_SECTORS];
static volatile uint64_t s_dirty_at;         /* время последней записи, 0 — сбрасывать нечего */

static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* контрольная сумма SDK: сумма 16-битных слов и сумма их инверсий */
static void checksum(const uint8_t* p, uint32_t len, uint8_t* out) {
	uint16_t a = 0, b = 0;
	for (uint32_t i = 0; i < len; i += 2) { uint16_t w = (uint16_t)(p[i] << 8 | p[i + 1]); a += w; b += (uint16_t)~w; }
	put16(out, a == 0xFFFF ? 0 : a); put16(out + 2, b == 0xFFFF ? 0 : b);
}

static void format_card(void) {
	memset(s_card, 0xFF, CARD_SIZE);
	/* сектор 0: серийный номер = flashID из SRAM (нули) + генератор от времени форматирования (0) */
	uint8_t* h = s_card;
	memset(h, 0, 0x26);
	int64_t rnd = 0;
	for (int i = 0; i < 12; i++) {
		rnd = (rnd * 1103515245ll + 12345) >> 16;
		h[i] = (uint8_t)rnd;
		rnd = ((rnd * 1103515245ll + 12345) >> 16) & 0x7FFF;
	}
	put16(h + 0x22, CARD_ID);
	checksum(h, 0x1FC, h + 0x1FC);
	for (int k = 0; k < 2; k++) {
		uint8_t* dir = s_card + SECTOR * (1 + k);      /* каталог и его копия */
		put16(dir + 0x1FFA, k);
		checksum(dir, 0x1FFC, dir + 0x1FFC);
		uint8_t* bat = s_card + SECTOR * (3 + k);      /* таблица блоков и её копия */
		memset(bat, 0, SECTOR);
		put16(bat + 4, k); put16(bat + 6, N_SECTORS - 5); put16(bat + 8, 4);
		checksum(bat + 4, 0x1FFC, bat);
	}
}

void rt_memcard_init(const char* path) {
	if (!s_card) s_card = (uint8_t*)malloc(CARD_SIZE);
	if (!s_card) { rt_log("карта памяти: не хватает памяти, слот пуст"); return; }
	snprintf(s_path, sizeof s_path, "%s", path);
	FILE* f = fopen(path, "rb");
	size_t n = f ? fread(s_card, 1, CARD_SIZE, f) : 0;
	if (f) fclose(f);
	if (n == CARD_SIZE) rt_log("карта памяти: %s", path);
	else {
		if (f) {   /* файл есть, но он не того размера: сохраняем его рядом и начинаем новую карту */
			char bak[520]; snprintf(bak, sizeof bak, "%s.bak", path);
			rt_log("карта памяти: %s повреждён (%u байт), переименован в .bak", path, (unsigned)n);
			rename(path, bak);
		}
		format_card();
		f = fopen(path, "wb");
		if (f) { n = fwrite(s_card, 1, CARD_SIZE, f); fclose(f); }
		if (n == CARD_SIZE) rt_log("карта памяти: создана новая, %s", path);
		else rt_log("карта памяти: не удалось записать %s — сохранения пропадут после выхода", path);
	}
	s_status = ST_BUSY | ST_UNLOCKED | ST_READY;
}

int rt_memcard_present(void) { return s_card != NULL; }
int rt_memcard_irq(void) { return s_int_on && s_int_set; }

static void mark(uint32_t a) { s_dirty[(a & (CARD_SIZE - 1)) / SECTOR] = 1; s_dirty_at = rt_host_ticks_ns() | 1; }

void rt_memcard_flush(void) {
	if (!s_dirty_at) return;
	s_dirty_at = 0;
	FILE* f = fopen(s_path, "r+b");
	if (!f) { rt_log("карта памяти: не открывается %s", s_path); return; }
	int cnt = 0, bad = 0;
	for (uint32_t i = 0; i < N_SECTORS; i++) {
		if (!s_dirty[i]) continue;
		s_dirty[i] = 0;
		if (fseek(f, (long)(i * SECTOR), SEEK_SET) || fwrite(s_card + i * SECTOR, 1, SECTOR, f) != SECTOR) { bad++; s_dirty[i] = 1; }
		cnt++;
	}
	if (fclose(f)) bad++;
	rt_log("карта памяти: записано секторов %d%s", cnt, bad ? ", ЕСТЬ ОШИБКИ" : "");
}

void rt_memcard_tick(uint64_t now) {
	uint64_t t = s_dirty_at;
	if (t && now > t + 500000000ull) rt_memcard_flush();
}

/* CS: 1 — устройство выбрано, 0 — снято. */
void rt_memcard_select(int on) {
	if (on) { s_pos = 0; s_cmd = 0; return; }
	int done = 0;
	switch (s_cmd) {
	case 0xF1:                                     /* стирание сектора */
		if (s_pos > 2) { uint32_t a = s_addr & (CARD_SIZE - 1) & ~(SECTOR - 1); memset(s_card + a, 0xFF, SECTOR); mark(a); done = 1; }
		break;
	case 0xF4:                                     /* стирание всей карты */
		if (s_pos > 2) { memset(s_card, 0xFF, CARD_SIZE); for (uint32_t a = 0; a < CARD_SIZE; a += SECTOR) mark(a); done = 1; }
		break;
	case 0xF2:                                     /* запись страницы, до 128 байт */
		if (s_pos > 5) {
			uint32_t n = s_pos - 5, a = s_addr & (CARD_SIZE - 1);
			if (n > 128) n = 128;
			mark(a);
			for (uint32_t i = 0; i < n; i++) { s_card[a] = s_page[i]; a = (a & ~0x1FFu) | ((a + 1) & 0x1FFu); }
			done = 1;
		}
		break;
	default: break;
	}
	s_cmd = 0; s_pos = 0;
	if (done) { s_status = (uint8_t)((s_status | ST_READY) & ~ST_BUSY); s_int_set = 1; }
}

static void take_addr(uint8_t b) {
	switch (s_pos) {
	case 1: s_addr = (uint32_t)b << 17; break;
	case 2: s_addr |= (uint32_t)b << 9; break;
	case 3: s_addr |= (uint32_t)(b & 3) << 7; break;
	case 4: s_addr |= b & 0x7F; break;
	default: break;
	}
}

/* Один байт по шине: b — от консоли, результат — от карты. */
uint8_t rt_memcard_byte(uint8_t b) {
	uint8_t r = 0xFF;
	if (s_pos == 0) {
		s_cmd = b;
		if (b == 0x89) { s_status = (uint8_t)((s_status & ~0x18) | ST_READY); s_int_set = 0; }   /* сброс состояния */
		s_pos = 1;
		return r;
	}
	switch (s_cmd) {
	case 0x00: r = s_pos == 1 ? 0x80 : (uint8_t)(CARD_ID >> (24 - 8 * ((s_pos - 2) & 3))); break;   /* EXI ID */
	case 0x85: r = (s_pos & 1) ? 0xC2 : 0x21; break;                                                  /* ID флеша */
	case 0x83: r = s_status; break;
	case 0x81: if (s_pos == 1) s_int_on = b; break;
	case 0x52:                                                                                         /* чтение */
		take_addr(b);
		if (s_pos > 4) r = s_card[s_addr & (CARD_SIZE - 1)];
		if (s_pos >= 9) s_addr = (s_addr & ~0x1FFu) | ((s_addr + 1) & 0x1FFu);
		break;
	case 0xF1: if (s_pos < 3) take_addr(b); break;
	case 0xF2:
		take_addr(b);
		if (s_pos >= 5) s_page[(s_pos - 5) & 127] = b;
		break;
	default: break;
	}
	s_pos++;
	return r;
}
