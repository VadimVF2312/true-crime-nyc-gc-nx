/* Виртуальный образ диска поверх распакованных файлов (disc/sys + disc/files).
 * Смещения файлов берутся из FST, поэтому DI-команда READ по смещению образа
 * превращается в чтение соответствующего файла. Нужен только распакованный диск. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct { uint32_t off, size; char path[256]; void* h; } DiscFile;

static DiscFile* s_files;
static int s_count, s_cap;

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static void add(uint32_t off, uint32_t size, const char* path) {
	if (s_count == s_cap) { s_cap = s_cap ? s_cap * 2 : 256; s_files = (DiscFile*)realloc(s_files, s_cap * sizeof *s_files); }
	DiscFile* f = &s_files[s_count++];
	f->off = off; f->size = size; f->h = NULL;
	snprintf(f->path, sizeof f->path, "%s", path);
}

static int cmp(const void* a, const void* b) {
	uint32_t x = ((const DiscFile*)a)->off, y = ((const DiscFile*)b)->off;
	return x < y ? -1 : x > y;
}

static uint8_t* read_all(const char* rel, uint32_t* n) {
	void* h = rt_file_open(rel);
	if (!h) return NULL;
	uint32_t cap = 0x10000, len = 0; uint8_t* b = (uint8_t*)malloc(cap);
	for (;;) { if (len + 0x8000 > cap) b = (uint8_t*)realloc(b, cap *= 2); int64_t r = rt_file_read(h, len, b + len, 0x8000); if (r <= 0) break; len += (uint32_t)r; }
	rt_file_close(h); *n = len; return b;
}

int rt_disc_init(const char* root) {
	(void)root;
	uint32_t n;
	uint8_t* boot = read_all("sys/boot.bin", &n);
	uint8_t* fst = NULL;
	if (!boot) return -1;
	uint32_t dol_off = be32(boot + 0x420), fst_off = be32(boot + 0x424), fst_len = be32(boot + 0x428);
	add(0, 0x440, "sys/boot.bin");
	add(0x440, 0x2000, "sys/bi2.bin");
	add(0x2440, 0, "sys/apploader.img");
	add(dol_off, 0, "sys/main.dol");
	add(fst_off, fst_len, "sys/fst.bin");
	free(boot);
	fst = read_all("sys/fst.bin", &n);
	if (!fst) return -1;
	uint32_t entries = be32(fst + 8);
	const char* names = (const char*)fst + entries * 12;
	/* стек каталогов для построения путей */
	uint32_t dir_end[64]; char dir_name[64][128]; int depth = 0;
	dir_end[0] = entries; dir_name[0][0] = 0;
	for (uint32_t i = 1; i < entries; i++) {
		while (depth > 0 && i >= dir_end[depth]) depth--;
		const uint8_t* e = fst + i * 12;
		uint32_t name_off = be32(e) & 0xFFFFFF;
		char path[256] = "files";
		for (int d = 1; d <= depth; d++) { strncat(path, "/", sizeof path - strlen(path) - 1); strncat(path, dir_name[d], sizeof path - strlen(path) - 1); }
		strncat(path, "/", sizeof path - strlen(path) - 1);
		strncat(path, names + name_off, sizeof path - strlen(path) - 1);
		if (e[0]) { /* каталог */
			if (depth < 63) { depth++; dir_end[depth] = be32(e + 8); snprintf(dir_name[depth], 128, "%s", names + name_off); }
		} else {
			add(be32(e + 4), be32(e + 8), path);
		}
	}
	free(fst);
	qsort(s_files, s_count, sizeof *s_files, cmp);
	rt_log("диск: %d файлов в FST", s_count);
	return 0;
}

int rt_disc_read(uint32_t off, void* dst, uint32_t len) {
	uint8_t* out = (uint8_t*)dst;
	while (len) {
		int lo = 0, hi = s_count - 1, k = -1;
		while (lo <= hi) { int m = (lo + hi) / 2; if (s_files[m].off <= off) { k = m; lo = m + 1; } else hi = m - 1; }
		if (k < 0) return -1;
		DiscFile* f = &s_files[k];
		if (!f->h) f->h = rt_file_open(f->path);
		if (!f->h) { rt_log("диск: нет файла %s", f->path); return -1; }
		uint32_t rel = off - f->off;
		uint32_t chunk = len;
		if (f->size && rel + chunk > f->size) chunk = rel < f->size ? f->size - rel : 0;
		if (!chunk) { memset(out, 0, len); return 0; }  /* дыра между файлами */
		int64_t r = rt_file_read(f->h, rel, out, chunk);
		if (r <= 0) { memset(out, 0, chunk); r = chunk; }
		out += r; off += (uint32_t)r; len -= (uint32_t)r;
	}
	return 0;
}
