/* settings.ini: читается при запуске; если файла нет, создаётся с пояснениями.
 * ПК — рядом с местом запуска (TC_SETTINGS=путь — другой файл), Switch — sdmc:/switch/tcnyc-gc/. */
#include "runtime.h"
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

RtSettings g_set = { 0, 0, 1, 0, 0, 1, 0, 1.5f };

static const char s_default[] =
"; Настройки True Crime: New York City (GC-NX). Изменения действуют после перезапуска игры.\n"
"; Если удалить этот файл, он будет создан заново.\n"
"\n"
"[video]\n"
"; Разрешение рендера. 1x — как на GameCube (512x480), 1.5x — 768x720, 2x — 1024x960, 3x, 4x;\n"
"; или точный размер: 1280x720, 960x540, 854x480, 640x360. Чем меньше, тем быстрее.\n"
"; На экран кадр всегда выводится в 1280x720.\n"
"resolution = 1.5x\n"
"\n"
"; Широкий экран 16:9 на уровнях: 1 — да, 0 — 4:3 как в оригинале.\n"
"; Меню и ролики всегда показываются в 4:3.\n"
"widescreen = 1\n"
"\n"
"; Полный экран (только ПК): 1 или 0.\n"
"fullscreen = 0\n"
"\n"
"; Рендер: opengl — на видеокарте, software — на процессоре (медленно, для сверки).\n"
"renderer = opengl\n"
"\n"
"; Потоки программного рендера: 0 — выбрать автоматически.\n"
"threads = 0\n"
"\n"
"[audio]\n"
"; Звук: 1 или 0.\n"
"sound = 1\n";

static char* trim(char* s) {
	while (isspace((unsigned char)*s)) s++;
	char* e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
	return s;
}

static int flag(const char* v, int def) {
	if (!strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "true")) return 1;
	if (!strcmp(v, "0") || !strcmp(v, "no") || !strcmp(v, "off") || !strcmp(v, "false")) return 0;
	rt_log("settings: непонятное значение «%s», беру %d", v, def);
	return def;
}

void host_load_settings(const char* path) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		f = fopen(path, "wb");
		if (f) { fwrite(s_default, 1, sizeof s_default - 1, f); fclose(f); rt_log("settings: создан %s", path); }
		else rt_log("settings: не удалось создать %s, беру значения по умолчанию", path);
	} else {
		char ln[512]; int first = 1;
		while (fgets(ln, sizeof ln, f)) {
			char* s = ln;
			if (first && !strncmp(s, "\xEF\xBB\xBF", 3)) s += 3;      /* BOM от Блокнота */
			first = 0;
			s[strcspn(s, ";#\r\n")] = 0;
			char* eq = strchr(s, '=');
			if (!eq) continue;
			*eq = 0;
			char *k = trim(s), *v = trim(eq + 1);
			for (char* p = v; *p; p++) *p = (char)tolower((unsigned char)*p);
			if (!strcmp(k, "resolution")) {
				int w, h; char x;
				if (!strcmp(v, "original")) { g_set.width = g_set.height = 0; g_set.scale = 1; }
				else if (!strcmp(v, "1.5x") || !strcmp(v, "1,5x")) { g_set.width = g_set.height = 0; g_set.scale = 1.5f; }
				else if (v[0] >= '1' && v[0] <= '4' && v[1] == 'x' && !v[2]) { g_set.width = g_set.height = 0; g_set.scale = v[0] - '0'; }
				else if (sscanf(v, "%d %c %d", &w, &x, &h) == 3 && x == 'x' && w >= 320 && w <= 2560 && h >= 240 && h <= 1440) { g_set.width = w; g_set.height = h; }
				else rt_log("settings: разрешение «%s» не подходит (1x, 1.5x, 2x, 3x, 4x или от 320x240 до 2560x1440), беру %gx", v, g_set.scale);
			}
			else if (!strcmp(k, "widescreen")) g_set.widescreen = flag(v, g_set.widescreen);
			else if (!strcmp(k, "fullscreen")) g_set.fullscreen = flag(v, g_set.fullscreen);
			else if (!strcmp(k, "threads")) g_set.threads = atoi(v);
			else if (!strcmp(k, "renderer")) g_set.software = !strcmp(v, "software");
			else if (!strcmp(k, "sound")) g_set.sound = flag(v, g_set.sound);
			else rt_log("settings: неизвестный параметр «%s»", k);
		}
		fclose(f);
	}
	char res[32]; if (g_set.width) snprintf(res, sizeof res, "%dx%d", g_set.width, g_set.height); else snprintf(res, sizeof res, "%gx", g_set.scale);
	rt_log("settings: рендер %s, экран %s, потоки %d, звук %d", res,
		g_set.widescreen ? "16:9" : "4:3", g_set.threads, g_set.sound);
}
