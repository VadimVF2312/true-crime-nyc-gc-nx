/* HLE отладочного вывода Dolphin OS: OSReport и OSPanic печатаются в лог хоста.
 * Формат printf разбирается здесь же; аргументы берутся из r(first)..r10 и f1..f8
 * (соглашение EABI для функций с переменным числом аргументов). */
#include "ppc.h"
#include "runtime.h"
#include <stdio.h>
#include <string.h>

static void guest_str(uint8_t* base, uint32_t a, char* out, size_t cap) {
	size_t n = 0;
	if (!a) { snprintf(out, cap, "(null)"); return; }
	while (n + 1 < cap) {
		char ch = (char)R8(base, a + (uint32_t)n);
		if (!ch) break;
		out[n++] = ch;
	}
	out[n] = 0;
}

/* Форматирует строку гостя fmt; целые аргументы — c->r[gi..10], вещественные — c->f[1..8]. */
static void guest_format(PPCContext* c, uint8_t* base, uint32_t fmt, int gi, char* out, size_t cap) {
	char f[512];
	guest_str(base, fmt, f, sizeof f);
	size_t o = 0;
	int fi = 1;
	for (const char* p = f; *p && o + 1 < cap; p++) {
		if (*p != '%') { out[o++] = *p; continue; }
		char spec[32]; int sn = 0;
		spec[sn++] = '%';
		p++;
		while (*p && strchr("-+ #0123456789.lhz", *p) && sn < 28) spec[sn++] = *p++;
		if (!*p) break;
		char conv = *p;
		/* выбрасываем модификаторы длины: на хосте подставим свои */
		int k = 1;
		for (int i = 1; i < sn; i++) if (!strchr("lhz", spec[i])) spec[k++] = spec[i];
		sn = k;
		char tmp[256];
		tmp[0] = 0;
		switch (conv) {
		case '%': snprintf(tmp, sizeof tmp, "%%"); break;
		case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c': {
			uint32_t v = gi <= 10 ? c->r[gi++] : 0;
			spec[sn++] = conv; spec[sn] = 0;
			if (conv == 'd' || conv == 'i') snprintf(tmp, sizeof tmp, spec, (int)v);
			else snprintf(tmp, sizeof tmp, spec, v);
			break;
		}
		case 'p': snprintf(tmp, sizeof tmp, "0x%08X", gi <= 10 ? c->r[gi++] : 0); break;
		case 's': {
			char s[256];
			guest_str(base, gi <= 10 ? c->r[gi++] : 0, s, sizeof s);
			spec[sn++] = 's'; spec[sn] = 0;
			snprintf(tmp, sizeof tmp, spec, s);
			break;
		}
		case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
			double v = fi <= 8 ? c->f[fi++] : 0.0;
			spec[sn++] = conv; spec[sn] = 0;
			snprintf(tmp, sizeof tmp, spec, v);
			break;
		}
		default: snprintf(tmp, sizeof tmp, "%%%c", conv); break;
		}
		for (char* t = tmp; *t && o + 1 < cap; t++) out[o++] = *t;
	}
	out[o] = 0;
	/* убираем завершающие переводы строки: rt_log добавит свой */
	while (o && (out[o - 1] == '\n' || out[o - 1] == '\r')) out[--o] = 0;
}

/* OSReport(fmt, ...) */
void hle_OSReport(PPCContext* c, uint8_t* base) {
	char msg[1024];
	guest_format(c, base, c->r[3], 4, msg, sizeof msg);
	rt_log("[OSReport] %s", msg);
}

/* OSPanic(file, line, fmt, ...): печатаем сообщение и цепочку вызовов, затем останавливаемся. */
void hle_OSPanic(PPCContext* c, uint8_t* base) {
	char file[256], msg[1024];
	guest_str(base, c->r[3], file, sizeof file);
	uint32_t line = c->r[4];
	guest_format(c, base, c->r[5], 6, msg, sizeof msg);
	rt_log("[OSPanic] %s:%u: %s", file, line, msg);
	rt_log("  LR=0x%08X", c->lr);
	uint32_t sp = c->r[1];
	for (int k = 0; k < 16 && sp; k++) {
		uint32_t prev = R32(base, sp);
		if (!prev || prev <= sp || prev - sp > 0x100000) break;
		rt_log("  #%d 0x%08X", k, R32(base, prev + 4));
		sp = prev;
	}
	rt_fatal("игра вызвала OSPanic (%s:%u)", file, line);
}
