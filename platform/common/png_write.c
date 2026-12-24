/* Минимальная запись PNG (RGBA8, deflate без сжатия) — для снимков кадров при отладке. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint32_t crc_table[256];
static void crc_init(void) {
	for (uint32_t n = 0; n < 256; n++) {
		uint32_t c = n;
		for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		crc_table[n] = c;
	}
}
static uint32_t crc(uint32_t c, const uint8_t* p, size_t n) {
	for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 255] ^ (c >> 8);
	return c;
}
static void be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static void chunk(FILE* f, const char* type, const uint8_t* data, uint32_t len) {
	uint8_t h[8]; be32(h, len); memcpy(h + 4, type, 4);
	fwrite(h, 1, 8, f);
	if (len) fwrite(data, 1, len, f);
	uint32_t c = crc(0xFFFFFFFFu, (const uint8_t*)type, 4);
	c = crc(c, data, len) ^ 0xFFFFFFFFu;
	uint8_t t[4]; be32(t, c); fwrite(t, 1, 4, f);
}

/* rgba: байты R,G,B,A построчно. Возвращает 0 при успехе. */
int png_write_rgba(const char* path, const uint32_t* rgba, int w, int h) {
	static int inited;
	if (!inited) { crc_init(); inited = 1; }
	FILE* f = fopen(path, "wb");
	if (!f) return -1;
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
	fwrite(sig, 1, 8, f);
	uint8_t ihdr[13]; be32(ihdr, (uint32_t)w); be32(ihdr + 4, (uint32_t)h);
	ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
	chunk(f, "IHDR", ihdr, 13);
	size_t raw_len = (size_t)h * (1 + (size_t)w * 4);
	uint8_t* raw = (uint8_t*)malloc(raw_len);
	for (int y = 0; y < h; y++) {
		uint8_t* r = raw + (size_t)y * (1 + (size_t)w * 4);
		r[0] = 0;
		memcpy(r + 1, rgba + (size_t)y * w, (size_t)w * 4);
	}
	size_t nblk = (raw_len + 65534) / 65535;
	size_t z_len = 2 + raw_len + nblk * 5 + 4;
	uint8_t* z = (uint8_t*)malloc(z_len);
	size_t o = 0;
	z[o++] = 0x78; z[o++] = 0x01;
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < raw_len; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
	for (size_t i = 0; i < raw_len; i += 65535) {
		size_t n = raw_len - i < 65535 ? raw_len - i : 65535;
		z[o++] = (uint8_t)(i + n >= raw_len);
		z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8);
		z[o++] = (uint8_t)~n; z[o++] = (uint8_t)(~n >> 8);
		memcpy(z + o, raw + i, n); o += n;
	}
	be32(z + o, b << 16 | a); o += 4;
	chunk(f, "IDAT", z, (uint32_t)o);
	chunk(f, "IEND", NULL, 0);
	free(raw); free(z);
	fclose(f);
	return 0;
}
