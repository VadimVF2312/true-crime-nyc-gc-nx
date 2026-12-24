/* Программный рендер GX: вершины -> трансформация/освещение -> отсечение -> растеризация
 * в EFB (640x528, RGBA8 + Z24) -> TEV -> альфа‑тест, Z, смешивание. Копии EFB -> XFB/текстура.
 *
 * Цель — корректная картинка на ПК и Switch без зависимости от GPU, чтобы видеть, что рисует
 * игра. Аппаратный бэкенд (deko3d/Vulkan) позже сможет переиспользовать разбор вершин и
 * текстур отсюда. Не реализовано: косвенное текстурирование, туман, mip‑уровни, линии/точки,
 * предзагрузка TMEM, z‑текстуры.
 *
 * Регистры: g_gx_cp (CP), g_gx_bp (BP, 24 бита), g_gx_xf (память XF; 0x1000+ — регистры). */
#include "runtime.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#define EFB_W 640
#define EFB_H 528

/* Буфер рендера может быть больше EFB приставки: игра рисует кадр 512x480, он растягивается до
 * разрешения из settings.ini. Координаты EFB (640x528) переводятся в пиксели буфера через sclx/scly. */
#define GAME_W 512
#define GAME_H 480
static uint32_t *s_efb, *s_zb;          /* R | G<<8 | B<<16 | A<<24; Z 24 бита */
static int s_ew = EFB_W, s_eh = EFB_H;  /* размер буфера */
static float s_sx = 1.f, s_sy = 1.f;    /* пикселей буфера на пиксель EFB */
static float s_wide = 1.f;              /* сжатие основного вида по горизонтали для 16:9 */
static int s_gl_on;
static int s_main_view;                 /* в кадре был основной вид 3D (не меню) */
static float s_aspect = 4.f / 3.f;      /* пропорции последнего выданного кадра */
static inline int sclx(int v) { return (int)(v * s_sx + 0.5f); }
static inline int scly(int v) { return (int)(v * s_sy + 0.5f); }

static void efb_init(void) {
	static int done; if (done) return; done = 1;
	int w = g_set.width, h = g_set.height;
	if (w > 0 && h > 0) {
		float as = g_set.widescreen ? 16.f / 9.f : 4.f / 3.f;     /* вписываем кадр нужных пропорций */
		if ((float)w > h * as) w = (int)(h * as + 0.5f); else h = (int)(w / as + 0.5f);
		s_sx = (float)w / GAME_W; s_sy = (float)h / GAME_H;
		s_ew = sclx(EFB_W); s_eh = scly(EFB_H);
	} else if (g_set.scale > 1.f) {     /* 1.5x, 2x…: одинаково по обеим осям */
		s_sx = s_sy = g_set.scale; s_ew = sclx(EFB_W); s_eh = scly(EFB_H);
	}
	if (g_set.widescreen) s_wide = 0.75f;
	if (s_gl_on) { rt_log("GX: рендер %dx%d (EFB %dx%d), %s", sclx(GAME_W), scly(GAME_H), s_ew, s_eh, g_set.widescreen ? "16:9" : "4:3"); return; }
	s_efb = (uint32_t*)calloc((size_t)s_ew * s_eh, 4); s_zb = (uint32_t*)calloc((size_t)s_ew * s_eh, 4);
	if (!s_efb || !s_zb) rt_fatal("нет памяти под буфер рендера %dx%d", s_ew, s_eh);
	rt_log("GX: кадр %dx%d, %s", sclx(GAME_W), scly(GAME_H), g_set.widescreen ? "16:9" : "4:3");
}
float rt_gx_aspect(void) { return s_aspect; }
static uint8_t  s_tmem[1 << 20];        /* палитры (TLUT) */
static uint32_t s_tlut_hash[0x400];     /* хэш содержимого палитры по слоту — часть ключа кэша текстур */
static uint8_t  s_tmem_tex[1 << 20];    /* предзагруженные текстуры (GXPreLoadEntireTexture) */
static uint32_t s_frames;
static rt_present_fn s_present;
static uint32_t* s_frame_rgba;
static size_t    s_frame_cap;

#define CP g_gx_cp
#define BP g_gx_bp
#define XF g_gx_xf

void rt_gx_set_present(rt_present_fn fn) { s_present = fn; }
uint32_t rt_gx_frames(void) { return s_frames; }

static inline float xff(uint32_t a) { float f; uint32_t v = XF[a]; memcpy(&f, &v, 4); return f; }
static inline uint32_t rd16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline const uint8_t* gm(uint32_t a) { return g_mem + (a & GUEST_MEM_MASK); }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ================================================================== вершины */
typedef struct {
	float pos[3], nrm[3];
	float col[2][4];          /* 0..1 */
	float tex[8][2];
	int   pnmtx, texmtx[8];
	int   has_nrm, has_col[2];
} RawVtx;

typedef struct {
	float c[4];               /* клип‑координаты x,y,z,w */
	float col[2][4];          /* 0..255 */
	float tc[8][3];           /* s, t, q */
} ClipVtx;

static float rd_comp(const uint8_t** pp, int fmt, float scale) {
	const uint8_t* p = *pp;
	float v;
	switch (fmt) {
	case 0: v = (float)p[0] * scale; *pp += 1; break;
	case 1: v = (float)(int8_t)p[0] * scale; *pp += 1; break;
	case 2: v = (float)rd16(p) * scale; *pp += 2; break;
	case 3: v = (float)(int16_t)rd16(p) * scale; *pp += 2; break;
	default: { uint32_t u = rd32(p); memcpy(&v, &u, 4); *pp += 4; break; }
	}
	return v;
}

static void rd_color(const uint8_t** pp, int fmt, float out[4]) {
	const uint8_t* p = *pp;
	uint32_t r = 255, g = 255, b = 255, a = 255, v;
	switch (fmt) {
	case 0: v = rd16(p); r = (v >> 11) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; *pp += 2; break;
	case 1: r = p[0]; g = p[1]; b = p[2]; *pp += 3; break;
	case 2: r = p[0]; g = p[1]; b = p[2]; *pp += 4; break;
	case 3: v = rd16(p); r = (v >> 12) * 17; g = ((v >> 8) & 15) * 17; b = ((v >> 4) & 15) * 17; a = (v & 15) * 17; *pp += 2; break;
	case 4: v = (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
		r = (v >> 18) * 255 / 63; g = ((v >> 12) & 63) * 255 / 63; b = ((v >> 6) & 63) * 255 / 63; a = (v & 63) * 255 / 63; *pp += 3; break;
	default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; *pp += 4; break;
	}
	out[0] = r / 255.f; out[1] = g / 255.f; out[2] = b / 255.f; out[3] = a / 255.f;
}

/* Указатель на атрибут: прямо из потока или по индексу из массива CP 0xA0+arr. */
static const uint8_t* attr_src(const uint8_t** pp, int type, int arr, int sub) {
	if (type == 1) return *pp;
	uint32_t idx;
	if (type == 2) { idx = (*pp)[0]; *pp += 1; } else { idx = rd16(*pp); *pp += 2; }
	(void)sub;
	return gm((CP[0xA0 + arr] & GUEST_MEM_MASK) + idx * CP[0xB0 + arr]);
}

static void decode_vertex(const uint8_t** pp, int vat, RawVtx* v) {
	uint32_t lo = CP[0x50], hi = CP[0x60];
	uint32_t a = CP[0x70 + vat], b = CP[0x80 + vat], c = CP[0x90 + vat];
	uint32_t mi0 = CP[0x30], mi1 = CP[0x40];
	memset(v, 0, sizeof *v);
	v->pnmtx = mi0 & 63;
	for (int i = 0; i < 4; i++) v->texmtx[i] = (mi0 >> (6 + 6 * i)) & 63;
	for (int i = 0; i < 4; i++) v->texmtx[4 + i] = (mi1 >> (6 * i)) & 63;
	if (lo & 1) v->pnmtx = *(*pp)++ & 63;
	for (int i = 0; i < 8; i++) if ((lo >> (1 + i)) & 1) v->texmtx[i] = *(*pp)++ & 63;

	/* POS */
	{
		int t = (lo >> 9) & 3, fmt = (a >> 1) & 7, cnt = 2 + (a & 1);
		float sc = 1.f / (float)(1u << ((a >> 4) & 31));
		const uint8_t* s = attr_src(pp, t, 0, 0);
		const uint8_t* q = s;
		v->pos[0] = rd_comp(&q, fmt, sc); v->pos[1] = rd_comp(&q, fmt, sc);
		v->pos[2] = cnt == 3 ? rd_comp(&q, fmt, sc) : 0.f;
		if (t == 1) *pp = q;
	}
	/* NRM */
	{
		int t = (lo >> 11) & 3;
		if (t) {
			int nbt = (a >> 9) & 1, fmt = (a >> 10) & 7, idx3 = (a >> 31) & 1;
			float sc = fmt == 1 ? 1.f / 64.f : fmt == 3 ? 1.f / 16384.f : 1.f;
			const uint8_t* s = attr_src(pp, t, 1, 0);
			const uint8_t* q = s;
			for (int k = 0; k < 3; k++) v->nrm[k] = rd_comp(&q, fmt, sc);
			if (t == 1) { if (nbt) for (int k = 0; k < 6; k++) rd_comp(&q, fmt, sc); *pp = q; }
			else if (nbt && idx3) *pp += (t == 2 ? 1 : 2) * 2;   /* индексы бинормалей пропускаем */
			v->has_nrm = 1;
		}
	}
	/* COL0/COL1 */
	for (int ci = 0; ci < 2; ci++) {
		int t = (lo >> (13 + 2 * ci)) & 3;
		if (!t) continue;
		int fmt = (a >> (14 + 4 * ci)) & 7;
		const uint8_t* s = attr_src(pp, t, 2 + ci, 0);
		const uint8_t* q = s;
		rd_color(&q, fmt, v->col[ci]);
		if (t == 1) *pp = q;
		v->has_col[ci] = 1;
	}
	/* TEX0..7 */
	uint32_t tcf[8][3] = {
		{ (a >> 21) & 1, (a >> 22) & 7, (a >> 25) & 31 }, { b & 1, (b >> 1) & 7, (b >> 4) & 31 },
		{ (b >> 9) & 1, (b >> 10) & 7, (b >> 13) & 31 }, { (b >> 18) & 1, (b >> 19) & 7, (b >> 22) & 31 },
		{ (b >> 27) & 1, (b >> 28) & 7, c & 31 }, { (c >> 5) & 1, (c >> 6) & 7, (c >> 9) & 31 },
		{ (c >> 14) & 1, (c >> 15) & 7, (c >> 18) & 31 }, { (c >> 23) & 1, (c >> 24) & 7, (c >> 27) & 31 },
	};
	for (int i = 0; i < 8; i++) {
		int t = (hi >> (2 * i)) & 3;
		if (!t) continue;
		float sc = 1.f / (float)(1u << tcf[i][2]);
		const uint8_t* s = attr_src(pp, t, 4 + i, 0);
		const uint8_t* q = s;
		v->tex[i][0] = rd_comp(&q, tcf[i][1], sc);
		v->tex[i][1] = tcf[i][0] ? rd_comp(&q, tcf[i][1], sc) : 0.f;
		if (t == 1) *pp = q;
	}
}

/* ================================================================== трансформация и свет */
static void mtx_row_apply(uint32_t base, int rows, const float in[4], float* out) {
	for (int r = 0; r < rows; r++)
		out[r] = xff(base + 4 * r) * in[0] + xff(base + 4 * r + 1) * in[1] + xff(base + 4 * r + 2) * in[2] + xff(base + 4 * r + 3) * in[3];
}

static void unpack_rgba(uint32_t v, float o[4]) {
	o[0] = (float)(v >> 24); o[1] = (float)((v >> 16) & 255); o[2] = (float)((v >> 8) & 255); o[3] = (float)(v & 255);
}

/* Канал цвета: XF 0x100E+ch (цвет), 0x1010+ch (альфа). Свет — диффузный, без затухания. */
static void light_channel(int ch, const RawVtx* rv, const float vpos[3], const float vn[3], float out[4]) {
	uint32_t cc = XF[0x100E + ch], ac = XF[0x1010 + ch];
	float mat[4], amb[4], vc[4];
	unpack_rgba(XF[0x100C + ch], mat);
	unpack_rgba(XF[0x100A + ch], amb);
	for (int k = 0; k < 4; k++) vc[k] = rv->has_col[ch] ? rv->col[ch][k] * 255.f : (rv->has_col[0] ? rv->col[0][k] * 255.f : 255.f);
	for (int part = 0; part < 2; part++) {      /* 0: RGB, 1: A */
		uint32_t ctl = part ? ac : cc;
		const float* m = (ctl & 1) ? vc : mat;
		int k0 = part ? 3 : 0, k1 = part ? 4 : 3;
		if (!(ctl & 2)) { for (int k = k0; k < k1; k++) out[k] = m[k]; continue; }
		const float* am = (ctl & 0x40) ? vc : amb;
		float acc[4] = { am[0], am[1], am[2], am[3] };
		uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
		int dfn = (ctl >> 7) & 3, afn = (ctl >> 9) & 3;
		for (int li = 0; li < 8; li++) {
			if (!(mask & (1u << li))) continue;
			uint32_t lb = 0x600 + 0x10 * li;
			float lc[4]; unpack_rgba(XF[lb + 3], lc);
			float L[3] = { xff(lb + 10) - vpos[0], xff(lb + 11) - vpos[1], xff(lb + 12) - vpos[2] };
			float len = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
			float d = 1.f, at = 1.f;
			if (afn == 3) {             /* прожектор: угол и расстояние */
				float ca = len > 0.f ? (L[0] * xff(lb + 13) + L[1] * xff(lb + 14) + L[2] * xff(lb + 15)) / len : 0.f;
				if (ca < 0.f) ca = 0.f;
				float nu = xff(lb + 4) + xff(lb + 5) * ca + xff(lb + 6) * ca * ca, de = xff(lb + 7) + xff(lb + 8) * len + xff(lb + 9) * len * len;
				at = nu > 0.f && de != 0.f ? nu / de : 0.f;
			} else if (afn == 1) {      /* блик: L — направление, dir — половинный вектор */
				float ca = L[0] * vn[0] + L[1] * vn[1] + L[2] * vn[2] >= 0.f ? xff(lb + 13) * vn[0] + xff(lb + 14) * vn[1] + xff(lb + 15) * vn[2] : 0.f;
				if (ca < 0.f) ca = 0.f;
				float nu = xff(lb + 4) + xff(lb + 5) * ca + xff(lb + 6) * ca * ca, de = xff(lb + 7) + xff(lb + 8) * ca + xff(lb + 9) * ca * ca;
				at = nu > 0.f && de != 0.f ? nu / de : 0.f;
			}
			if (dfn && len > 0.f) {
				d = (L[0] * vn[0] + L[1] * vn[1] + L[2] * vn[2]) / len;
				if (dfn == 2 && d < 0.f) d = 0.f;
			}
			for (int k = k0; k < k1; k++) acc[k] += lc[k] * d * at;
		}
		for (int k = k0; k < k1; k++) { float x = acc[k] < 0 ? 0 : acc[k] > 255 ? 255 : acc[k]; out[k] = m[k] * x / 255.f; }
	}
}

static void transform_vertex(const RawVtx* rv, ClipVtx* o) {
	float p4[4] = { rv->pos[0], rv->pos[1], rv->pos[2], 1.f }, vp[3];
	mtx_row_apply((uint32_t)rv->pnmtx * 4, 3, p4, vp);
	float pr[6];
	for (int i = 0; i < 6; i++) pr[i] = xff(0x1020 + i);
	if (XF[0x1026] == 0) {          /* перспектива */
		o->c[0] = pr[0] * vp[0] + pr[1] * vp[2];
		o->c[1] = pr[2] * vp[1] + pr[3] * vp[2];
		o->c[2] = pr[4] * vp[2] + pr[5];
		o->c[3] = -vp[2];
		/* Основной вид: одинаковый масштаб по осям и неквадратный вьюпорт. Виды источников света
		 * (карты теней) не трогаем — их проекция продублирована в текстурных матрицах. */
		if (fabsf(pr[0] - pr[2]) < 1e-3f * fabsf(pr[0]) && fabsf(xff(0x101A)) != fabsf(xff(0x101B))) { o->c[0] *= s_wide; s_main_view = 1; }
	} else {                        /* орто */
		o->c[0] = pr[0] * vp[0] + pr[1];
		o->c[1] = pr[2] * vp[1] + pr[3];
		o->c[2] = pr[4] * vp[2] + pr[5];
		o->c[3] = 1.f;
	}
	/* нормаль: матрица нормалей 0x400 + (pnmtx & 31) * 3 (3x3) */
	float vn[3] = { 0, 0, 1 };
	if (rv->has_nrm) {
		uint32_t nb = 0x400 + (uint32_t)(rv->pnmtx & 31) * 3;
		for (int r = 0; r < 3; r++) vn[r] = xff(nb + 3 * r) * rv->nrm[0] + xff(nb + 3 * r + 1) * rv->nrm[1] + xff(nb + 3 * r + 2) * rv->nrm[2];
		float l = sqrtf(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]);
		if (l > 0) { vn[0] /= l; vn[1] /= l; vn[2] /= l; }
	}
	int nch = (BP[0x00] >> 4) & 7;
	for (int ch = 0; ch < 2; ch++) {
		if (ch < nch) light_channel(ch, rv, vp, vn, o->col[ch]);
		else for (int k = 0; k < 4; k++) o->col[ch][k] = 0.f;
	}
	/* генерация текстурных координат */
	int ntg = BP[0x00] & 15;
	for (int i = 0; i < ntg && i < 8; i++) {
		uint32_t info = XF[0x1040 + i];
		int proj = (info >> 1) & 1, form = (info >> 2) & 1, type = (info >> 4) & 7, row = (info >> 7) & 31;
		float in[4] = { 0, 0, 1, 1 }, out[3] = { 0, 0, 1 };
		if (type == 0) {
			if (row == 0) { in[0] = rv->pos[0]; in[1] = rv->pos[1]; in[2] = rv->pos[2]; }
			else if (row == 1) { in[0] = rv->nrm[0]; in[1] = rv->nrm[1]; in[2] = rv->nrm[2]; }
			else if (row >= 5 && row <= 12) { in[0] = rv->tex[row - 5][0]; in[1] = rv->tex[row - 5][1]; in[2] = 1.f; }
			if (form == 0) in[2] = 1.f;
			mtx_row_apply((uint32_t)rv->texmtx[i] * 4, proj ? 3 : 2, in, out);
			if (!proj) out[2] = 1.f;
		} else if (type == 2 || type == 3) {
			out[0] = o->col[0][0] / 255.f; out[1] = o->col[0][1] / 255.f; out[2] = 1.f;
		} else {                  /* emboss: берём исходную координату */
			out[0] = o->tc[i > 0 ? i - 1 : 0][0]; out[1] = o->tc[i > 0 ? i - 1 : 0][1];
		}
		/* пост‑матрица (dual tex) */
		if (XF[0x1012] & 1) {
			uint32_t pi = XF[0x1050 + i];
			float v3[4] = { out[0], out[1], out[2], 1.f }, r[3];
			if (pi & 0x100) { float l = sqrtf(v3[0] * v3[0] + v3[1] * v3[1] + v3[2] * v3[2]); if (l > 0) { v3[0] /= l; v3[1] /= l; v3[2] /= l; } }
			mtx_row_apply(0x500 + (pi & 63) * 4, 3, v3, r);
			out[0] = r[0]; out[1] = r[1]; out[2] = proj ? r[2] : 1.f;
		}
		o->tc[i][0] = out[0]; o->tc[i][1] = out[1]; o->tc[i][2] = out[2];
	}
}

/* ================================================================== текстуры */
typedef struct {
	uint32_t key_addr, key_fmt, key_w, key_h, key_tlut;
	int w, h;
	uint32_t* px;   /* RGBA8 */
	uint32_t epoch, tmem_gen, rt_id; uint64_t hash;
} TexEntry;

#define TEX_CACHE 512
static TexEntry s_tex[TEX_CACHE];
static int s_tex_n;

static void raster_flush(void);
static void pool_run(void (*fn)(int), int n, int parallel);
static uint64_t s_pf_tex;

/* После копии EFB текстуры могли измениться. Вместо сброса кэша помечаем их непроверенными:
 * при следующем обращении сверяем хэш исходных данных и декодируем заново только изменившиеся. */
static uint32_t s_tex_epoch, s_tmem_gen;

static uint64_t hash_mem(const uint8_t* p, size_t n) {
	uint64_t h[4] = { 0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull };
	for (size_t i = 0; i + 32 <= n; i += 32)
		for (int k = 0; k < 4; k++) { uint64_t v; memcpy(&v, p + i + 8 * k, 8); h[k] = (h[k] ^ v) * 0x9FB21C651E98DF25ull; h[k] ^= h[k] >> 32; }
	return ((h[0] * 31 + h[1]) * 31 + h[2]) * 31 + h[3];
}

/* размер исходных данных: блоки 4x4 (8x8, 8x4) по 32 байта, RGBA8 — 64 */
static size_t tex_bytes(int fmt, int w, int h) {
	switch (fmt) {
	case 0: case 8: case 14: return (size_t)((w + 7) / 8) * ((h + 7) / 8) * 32;
	case 1: case 2: case 9: return (size_t)((w + 7) / 8) * ((h + 3) / 4) * 32;
	case 6: return (size_t)((w + 3) / 4) * ((h + 3) / 4) * 64;
	default: return (size_t)((w + 3) / 4) * ((h + 3) / 4) * 32;
	}
}
static uint64_t tex_hash(uint32_t addr, int fmt, int w, int h) {
	size_t n = tex_bytes(fmt, w, h), a = addr & GUEST_MEM_MASK;
	if (a + n > GUEST_MEM_SIZE) n = GUEST_MEM_SIZE - a;
	return hash_mem(g_mem + a, n);
}

static void tex_cache_clear(void) {
	raster_flush();      /* очередь ссылается на пиксели текстур */
	for (int i = 0; i < s_tex_n; i++) free(s_tex[i].px);
	s_tex_n = 0;
}

static inline uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }

static uint32_t pal_color(uint32_t v, int pfmt) {
	switch (pfmt) {
	case 0: return rgba(v & 255, v & 255, v & 255, v >> 8);                     /* IA8 */
	case 1: return rgba((v >> 11) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31, 255);
	default:
		if (v & 0x8000) return rgba(((v >> 10) & 31) * 255 / 31, ((v >> 5) & 31) * 255 / 31, (v & 31) * 255 / 31, 255);
		return rgba(((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17, ((v >> 12) & 7) * 255 / 7);
	}
}

static void decode_texture(const uint8_t* src, int fmt, int w, int h, uint32_t tlut, uint32_t* out) {
	int bw, bh;
	switch (fmt) {
	case 0: case 8: case 14: bw = 8; bh = 8; break;
	case 1: case 2: case 9: bw = 8; bh = 4; break;
	default: bw = 4; bh = 4; break;
	}
	const uint8_t* pal = s_tmem + ((tlut & 0x3FF) << 9);
	int pfmt = (tlut >> 10) & 3;
	int bx_n = (w + bw - 1) / bw, by_n = (h + bh - 1) / bh;
	for (int by = 0; by < by_n; by++)
	for (int bx = 0; bx < bx_n; bx++) {
		for (int y = 0; y < bh; y++)
		for (int x = 0; x < bw; x++) {
			int px = bx * bw + x, py = by * bh + y;
			uint32_t c = 0;
			switch (fmt) {
			case 0: { uint8_t b8 = src[y * 4 + x / 2]; uint32_t i = (x & 1 ? b8 & 15 : b8 >> 4) * 17; c = rgba(i, i, i, i); break; }
			case 1: { uint32_t i = src[y * 8 + x]; c = rgba(i, i, i, i); break; }
			case 2: { uint8_t b8 = src[y * 8 + x]; uint32_t i = (b8 & 15) * 17; c = rgba(i, i, i, (b8 >> 4) * 17); break; }
			case 3: { const uint8_t* q = src + (y * 4 + x) * 2; c = rgba(q[1], q[1], q[1], q[0]); break; }
			case 4: { uint32_t v = rd16(src + (y * 4 + x) * 2); c = pal_color(v, 1); break; }
			case 5: { uint32_t v = rd16(src + (y * 4 + x) * 2); c = pal_color(v, 2); break; }
			case 6: { int o = (y * 4 + x) * 2; c = rgba(src[o + 1], src[32 + o], src[32 + o + 1], src[o]); break; }
			case 8: { uint8_t b8 = src[y * 4 + x / 2]; uint32_t i = x & 1 ? b8 & 15 : b8 >> 4; c = pal_color(rd16(pal + 2 * i), pfmt); break; }
			case 9: { uint32_t i = src[y * 8 + x]; c = pal_color(rd16(pal + 2 * i), pfmt); break; }
			case 10: { uint32_t i = rd16(src + (y * 4 + x) * 2) & 0x3FFF; c = pal_color(rd16(pal + 2 * i), pfmt); break; }
			case 14: {  /* CMPR: 8x8 из четырёх блоков DXT1 4x4 */
				const uint8_t* sb = src + ((y >> 2) * 2 + (x >> 2)) * 8;
				uint32_t c0 = rd16(sb), c1 = rd16(sb + 2);
				uint32_t r0 = (c0 >> 11) * 255 / 31, g0 = ((c0 >> 5) & 63) * 255 / 63, b0 = (c0 & 31) * 255 / 31;
				uint32_t r1 = (c1 >> 11) * 255 / 31, g1 = ((c1 >> 5) & 63) * 255 / 63, b1 = (c1 & 31) * 255 / 31;
				uint32_t idx = (sb[4 + (y & 3)] >> (6 - 2 * (x & 3))) & 3;
				if (idx == 0) c = rgba(r0, g0, b0, 255);
				else if (idx == 1) c = rgba(r1, g1, b1, 255);
				else if (c0 > c1) c = idx == 2 ? rgba((2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3, 255)
				                               : rgba((r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3, 255);
				else c = idx == 2 ? rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 255) : 0;
				break;
			}
			default: c = rgba(255, 0, 255, 255); break;
			}
			if (px < w && py < h) out[py * w + px] = c;
		}
		src += (fmt == 6) ? 64 : 32;
	}
}

/* ------------------------------------------------------------------ копии EFB в высоком разрешении
 * В память игры копия пишется как на приставке, а рядом хранится она же в разрешении буфера. Если игра
 * берёт эту память как текстуру и её содержимое не изменилось (хэш), подставляется подробная копия. */
typedef struct { uint32_t addr, id; int w, h, hw, hh; size_t bytes, cap; uint64_t hash; uint32_t* raw; } RtCopy;
#define RT_MAX 24
static RtCopy s_rt[RT_MAX];
static uint32_t s_rt_id;

static inline uint32_t raw_decode(uint32_t v, int fmt, const uint8_t* pal, int pfmt) {
	uint32_t i;
	switch (fmt) {
	case 0: i = (v & 15) * 17; return rgba(i, i, i, i);
	case 1: i = v & 255; return rgba(i, i, i, i);
	case 2: i = (v & 15) * 17; return rgba(i, i, i, ((v >> 4) & 15) * 17);
	case 3: i = v & 255; return rgba(i, i, i, (v >> 8) & 255);
	case 4: return pal_color(v & 0xFFFF, 1);
	case 5: return pal_color(v & 0xFFFF, 2);
	case 6: return rgba((v >> 16) & 255, (v >> 8) & 255, v & 255, v >> 24);
	case 8: return pal_color(rd16(pal + 2 * (v & 15)), pfmt);
	case 9: return pal_color(rd16(pal + 2 * (v & 255)), pfmt);
	default: return pal_color(rd16(pal + 2 * (v & 0x3FFF)), pfmt);
	}
}

static const RtCopy* rt_find(uint32_t addr, int fmt, int w, int h, uint64_t hash) {
	if (fmt == 14) return NULL;
	for (int i = 0; i < RT_MAX; i++) {
		const RtCopy* c = &s_rt[i];
		if (c->raw && c->id && c->addr == addr && c->w == w && c->h == h && c->bytes == tex_bytes(fmt, w, h) && c->hash == hash) return c;
	}
	return NULL;
}

static struct { const RtCopy* c; uint32_t* out; int fmt, pfmt; const uint8_t* pal; } s_dj;
static void rt_decode_job(int b) {
	int y0 = b * 16, y1 = y0 + 16 < s_dj.c->hh ? y0 + 16 : s_dj.c->hh;
	for (int i = y0 * s_dj.c->hw; i < y1 * s_dj.c->hw; i++) s_dj.out[i] = raw_decode(s_dj.c->raw[i], s_dj.fmt, s_dj.pal, s_dj.pfmt);
}

static const TexEntry* get_texture(int map) {
	uint32_t o = map < 4 ? (uint32_t)map : 0x20 + (uint32_t)(map - 4);
	uint32_t img0 = BP[0x88 + o], img3 = BP[0x94 + o], tl = BP[0x98 + o];
	uint32_t addr = (img3 & 0xFFFFFF) << 5;
	int w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
	uint32_t tlut = (fmt == 8 || fmt == 9 || fmt == 10) ? tl : 0;
	uint32_t key_tlut = tlut || fmt == 8 || fmt == 9 || fmt == 10 ? tl ^ s_tlut_hash[tl & 0x3FF] : 0;
	/* TX_SETIMAGE1 бит 21: текстура уже в TMEM (игра могла освободить её память), адрес в RAM не смотрим */
	uint32_t img1 = BP[0x8C + o];
	int pre = (img1 >> 21) & 1;
	if (pre) addr = 0x80000000u | (img1 & 0x7FFF) << 5;
	for (int i = 0; i < s_tex_n; i++) {
		TexEntry* e = &s_tex[i];
		if (e->key_addr == addr && e->key_fmt == (uint32_t)fmt && e->key_w == (uint32_t)w && e->key_h == (uint32_t)h && e->key_tlut == key_tlut) {
			if (pre ? e->tmem_gen == s_tmem_gen : e->epoch == s_tex_epoch) return e;
			if (!pre && tex_hash(addr, fmt, w, h) == e->hash) {
				const RtCopy* c = rt_find(addr, fmt, w, h, e->hash);
				if ((c ? c->id : 0) == e->rt_id) { e->epoch = s_tex_epoch; return e; }
			}
			raster_flush();               /* старые пиксели ещё могут быть в очереди */
			free(e->px); *e = s_tex[--s_tex_n];
			break;
		}
	}
	if (s_tex_n == TEX_CACHE) tex_cache_clear();
	TexEntry* e = &s_tex[s_tex_n++];
	e->epoch = s_tex_epoch; e->tmem_gen = s_tmem_gen;
	e->hash = pre ? 0 : tex_hash(addr, fmt, w, h);
	e->key_addr = addr; e->key_fmt = fmt; e->key_w = w; e->key_h = h; e->key_tlut = key_tlut;
	e->w = w; e->h = h; e->rt_id = 0;
	const RtCopy* rc = pre ? NULL : rt_find(addr, fmt, w, h, e->hash);
	if (rc) {
		e->rt_id = rc->id; e->w = rc->hw; e->h = rc->hh;
		e->px = (uint32_t*)malloc((size_t)rc->hw * rc->hh * 4);
		s_dj.c = rc; s_dj.out = e->px; s_dj.fmt = fmt; s_dj.pfmt = (tlut >> 10) & 3; s_dj.pal = s_tmem + ((tlut & 0x3FF) << 9);
		pool_run(rt_decode_job, (rc->hh + 15) / 16, rc->hw * rc->hh > 16384);
		return e;
	}
	e->px = (uint32_t*)malloc((size_t)w * h * 4);
	{	/* TC_TEX_LOG=1: каждая новая текстура (отладка) */
		static int on = -1; static uint32_t seen[512]; static int ns;
		if (on < 0) on = getenv("TC_TEX_LOG") != NULL;
		if (on) {
			uint32_t k = addr ^ (uint32_t)fmt << 28 ^ (uint32_t)w << 13 ^ (uint32_t)h; int i = 0;
			while (i < ns && seen[i] != k) i++;
			if (i == ns && ns < 512) { seen[ns++] = k; rt_log("TEX кадр %u: map%d addr=0x%08X fmt=%d %dx%d", rt_gx_frames(), map, addr, fmt, w, h); }
		}
	}
	if (pre) {
		static uint8_t tmp[(1 << 20) + 0x20000];   /* хвост нулевой: декодер не выйдет за границу */
		uint32_t ev = (img1 & 0x7FFF) << 5, od = (BP[0x90 + o] & 0x7FFF) << 5;
		uint32_t tiles = (uint32_t)((w + 3) / 4) * ((h + 3) / 4);
		if (fmt == 6) {   /* AR и GB лежат в разных банках: собираем блоки 32+32 */
			for (uint32_t i = 0; i < tiles && i * 64 + 64 <= (1u << 20); i++) {
				memcpy(tmp + i * 64, s_tmem_tex + ((ev + i * 32) & 0xFFFE0), 32);
				memcpy(tmp + i * 64 + 32, s_tmem_tex + ((od + i * 32) & 0xFFFE0), 32);
			}
		} else {
			memset(tmp, 0, 1 << 20);
			memcpy(tmp, s_tmem_tex + ev, sizeof s_tmem_tex - ev);
		}
		if (tiles * 64 <= sizeof tmp) decode_texture(tmp, fmt, w, h, tlut, e->px);
		else memset(e->px, 0, (size_t)w * h * 4);
	} else decode_texture(gm(addr), fmt, w, h, tlut, e->px);
	return e;
}

static inline int wrap(int v, int n, int mode) {
	if (mode == 1) { v %= n; return v < 0 ? v + n : v; }
	if (mode == 2) { int p = 2 * n; v %= p; if (v < 0) v += p; return v >= n ? p - 1 - v : v; }
	return v < 0 ? 0 : v >= n ? n - 1 : v;
}

static inline __attribute__((always_inline)) int ifloor(float f) { int i = (int)f; return i - (f < (float)i); }

/* ================================================================== TEV */
typedef struct { int r, g, b, a; } C4;

static C4 s_tevreg[4], s_konst[4];

/* Снимок состояния GX на одну команду рисования: растеризация отложена и идёт в других потоках,
 * поэтому к BP и кэшу текстур она не обращается. */
typedef struct {
	uint32_t cenv, aenv;
	const uint32_t* px; int w, h, wm_s, wm_t;      /* текстура стадии (NULL — нет) */
	float ks, kt;                                  /* координата -> тексель хранимой текстуры */
	int coord, chan;
	uint8_t tsw[4], rsw[4];                        /* swap-таблицы текстуры и растеризованного цвета */
	uint8_t ci[4][3], ai[4];                       /* входы a,b,c,d -> индексы в таблице значений */
	int k[4];
} Stage;
typedef struct {
	uint32_t zm, bm, dsta, afn;
	int has_alpha, nst, ntc, nch;
	int reg[16];
	Stage st[16];
} RState;

static void tev_regs_update(uint32_t reg, uint32_t v) {
	int i = (reg - 0xE0) >> 1, hi = (reg - 0xE0) & 1;
	int x = (int)(v & 0x7FF), y = (int)((v >> 12) & 0x7FF);
	if (x & 0x400) x -= 0x800;
	if (y & 0x400) y -= 0x800;
	C4* d = (v >> 23) & 1 ? &s_konst[i] : &s_tevreg[i];
	if (!hi) { d->r = x; d->a = y; } else { d->b = x; d->g = y; }
}

static inline int comp_of(C4 c, int k) { return k == 0 ? c.r : k == 1 ? c.g : k == 2 ? c.b : c.a; }
static int konst_frac(int sel) { static const int f[8] = { 255, 223, 191, 159, 128, 96, 64, 32 }; return f[sel & 7]; }

static C4 konst_color(int stage) {
	uint32_t ks = BP[0xF6 + stage / 2];
	int csel = stage & 1 ? (ks >> 14) & 31 : (ks >> 4) & 31;
	int asel = stage & 1 ? (ks >> 19) & 31 : (ks >> 9) & 31;
	C4 o;
	if (csel < 8) { o.r = o.g = o.b = konst_frac(csel); }
	else if (csel >= 12 && csel < 16) { C4 k = s_konst[csel - 12]; o.r = k.r; o.g = k.g; o.b = k.b; }
	else if (csel >= 16) { C4 k = s_konst[(csel - 16) & 3]; int v = comp_of(k, (csel - 16) >> 2); o.r = o.g = o.b = v; }
	else { o.r = o.g = o.b = 0; }
	if (asel < 8) o.a = konst_frac(asel);
	else if (asel >= 16) o.a = comp_of(s_konst[(asel - 16) & 3], (asel - 16) >> 2);
	else o.a = 0;
	return o;
}

/* Таблица значений: reg[0..3] -> 0..15, tex 16..19, ras 20..23, konst 24..27, 255, 128, 0 */
enum { V_TEX = 16, V_RAS = 20, V_K = 24, V_255 = 28, V_128, V_0, V_N };

static void swap_table(int table, uint8_t o[4]) {
	uint32_t s0 = BP[0xF6 + 2 * table], s1 = BP[0xF7 + 2 * table];
	o[0] = s0 & 3; o[1] = (s0 >> 2) & 3; o[2] = s1 & 3; o[3] = (s1 >> 2) & 3;
}

static void build_state(RState* R) {
	R->zm = BP[0x40]; R->bm = BP[0x41]; R->dsta = BP[0x42]; R->afn = BP[0xF3];
	R->has_alpha = (BP[0x43] & 7) == 1;
	R->ntc = clampi(BP[0x00] & 15, 0, 8); R->nch = (BP[0x00] >> 4) & 7;
	R->nst = ((BP[0x00] >> 10) & 15) + 1;
	memcpy(R->reg, s_tevreg, sizeof R->reg);
	for (int s = 0; s < R->nst; s++) {
		Stage* t = &R->st[s];
		t->cenv = BP[0xC0 + 2 * s]; t->aenv = BP[0xC1 + 2 * s];
		uint32_t tref = BP[0x28 + s / 2] >> ((s & 1) * 12);
		int map = tref & 7;
		t->coord = (tref >> 3) & 7; t->chan = (tref >> 7) & 7;
		t->px = NULL;
		if ((tref >> 6) & 1) {
			const TexEntry* e = get_texture(map);
			uint32_t m0 = BP[0x80 + (map < 4 ? map : 0x20 + map - 4)];
			t->px = e->px; t->w = e->w; t->h = e->h; t->wm_s = m0 & 3; t->wm_t = (m0 >> 2) & 3;
			/* Множитель берётся не из размера текстуры, а из SU_SSIZE/SU_TSIZE координаты (0x30+2i): обычно они
			 * совпадают, но меню True Crime задаёт координаты сразу в текселях и ставит множитель 1. */
			t->ks = (float)((BP[0x30 + 2 * t->coord] & 0xFFFF) + 1) * (float)e->w / (float)e->key_w;
			t->kt = (float)((BP[0x31 + 2 * t->coord] & 0xFFFF) + 1) * (float)e->h / (float)e->key_h;
		}
		swap_table((t->aenv >> 2) & 3, t->tsw); swap_table(t->aenv & 3, t->rsw);
		C4 k = konst_color(s); memcpy(t->k, &k, sizeof t->k);
		for (int j = 0; j < 4; j++) {
			int sel = (t->cenv >> (12 - 4 * j)) & 15;
			for (int c = 0; c < 3; c++) {
				int v;
				if (sel < 8) v = (sel >> 1) * 4 + (sel & 1 ? 3 : c);
				else switch (sel) {
				case 8: v = V_TEX + c; break;  case 9: v = V_TEX + 3; break;
				case 10: v = V_RAS + c; break; case 11: v = V_RAS + 3; break;
				case 12: v = V_255; break;     case 13: v = V_128; break;
				case 14: v = V_K + c; break;   default: v = V_0; break;
				}
				t->ci[j][c] = (uint8_t)v;
			}
			sel = (t->aenv >> (13 - 3 * j)) & 7;
			t->ai[j] = (uint8_t)(sel < 7 ? sel * 4 + 3 : V_0);
		}
	}
}

static int alpha_cmp(int a, int ref, int fn) {
	switch (fn) {
	case 0: return 0; case 1: return a < ref; case 2: return a == ref; case 3: return a <= ref;
	case 4: return a > ref; case 5: return a != ref; case 6: return a >= ref; default: return 1;
	}
}

static inline int alpha_test(uint32_t v, int a) {
	int r0 = alpha_cmp(a, v & 255, (v >> 16) & 7), r1 = alpha_cmp(a, (v >> 8) & 255, (v >> 19) & 7);
	switch ((v >> 22) & 3) { case 0: return r0 && r1; case 1: return r0 || r1; case 2: return r0 ^ r1; default: return !(r0 ^ r1); }
}

/* ================================================================== растеризация */
typedef struct { float x, y, z, iw; float a[40]; } ScrVtx;   /* a: col0(4) col1(4) tc(8*3), умноженные на 1/w */

static void to_screen(const ClipVtx* v, ScrVtx* o) {
	float iw = 1.f / v->c[3];
	float xoff = (float)((BP[0x59] & 0x3FF) * 2), yoff = (float)(((BP[0x59] >> 10) & 0x3FF) * 2);
	o->x = v->c[0] * iw * xff(0x101A) + xff(0x101D) - xoff;
	o->y = v->c[1] * iw * xff(0x101B) + xff(0x101E) - yoff;
	o->x *= s_sx; o->y *= s_sy;
	o->z = xff(0x101F) + v->c[2] * iw * xff(0x101C);
	o->iw = iw;
	int n = 0;
	for (int ch = 0; ch < 2; ch++) for (int k = 0; k < 4; k++) o->a[n++] = v->col[ch][k] * iw;
	for (int t = 0; t < 8; t++) for (int k = 0; k < 3; k++) o->a[n++] = v->tc[t][k] * iw;
}

/* Очередь: вершины, треугольники и снимки состояний копятся до копии EFB (или сброса кэша текстур),
 * затем потоки разбирают экран полосами. Внутри полосы порядок треугольников сохраняется,
 * поэтому результат не зависит от числа потоков. */
typedef struct { uint32_t v0, v1, v2, st; int16_t x0, x1, y0, y1; float inv; } Tri;
#define MAX_TRI 65536
#define MAX_VTX (MAX_TRI * 3)
#define MAX_ST  4096
#define BAND_H  8
static Tri*    s_tri;
static ScrVtx* s_vtx;
static RState* s_st;
static uint32_t s_ntri, s_nvtx, s_nst;
static uint64_t s_qarea;             /* сумма площадей прямоугольников — оценка работы */
static int s_draw_st = -1;           /* снимок текущей команды рисования (-1 — ещё не сделан) */

static void queue_tri(uint32_t i0, uint32_t i1, uint32_t i2) {
	const ScrVtx *v0 = &s_vtx[i0], *v1 = &s_vtx[i1], *v2 = &s_vtx[i2];
	float area = (v1->x - v0->x) * (v2->y - v0->y) - (v2->x - v0->x) * (v1->y - v0->y);
	if (fabsf(area) < 1e-6f) return;
	/* ножницы (координаты BP со смещением 342) */
	float xoff = (float)((BP[0x59] & 0x3FF) * 2), yoff = (float)(((BP[0x59] >> 10) & 0x3FF) * 2);
	int sx0 = (int)(((BP[0x20] >> 12) & 0x7FF) - xoff), sy0 = (int)((BP[0x20] & 0x7FF) - yoff);
	int sx1 = (int)(((BP[0x21] >> 12) & 0x7FF) - xoff), sy1 = (int)((BP[0x21] & 0x7FF) - yoff);
	sx0 = sclx(clampi(sx0, 0, EFB_W - 1)); sx1 = clampi(sclx(clampi(sx1, 0, EFB_W - 1) + 1) - 1, 0, s_ew - 1);
	sy0 = scly(clampi(sy0, 0, EFB_H - 1)); sy1 = clampi(scly(clampi(sy1, 0, EFB_H - 1) + 1) - 1, 0, s_eh - 1);
	float minx = fminf(v0->x, fminf(v1->x, v2->x)), maxx = fmaxf(v0->x, fmaxf(v1->x, v2->x));
	float miny = fminf(v0->y, fminf(v1->y, v2->y)), maxy = fmaxf(v0->y, fmaxf(v1->y, v2->y));
	int x0 = clampi((int)floorf(minx), sx0, sx1), x1 = clampi((int)ceilf(maxx), sx0, sx1);
	int y0 = clampi((int)floorf(miny), sy0, sy1), y1 = clampi((int)ceilf(maxy), sy0, sy1);
	if (x0 > x1 || y0 > y1) return;
	float inv = 1.f / area;
	s_tri[s_ntri++] = (Tri){ i0, i1, i2, (uint32_t)s_draw_st, (int16_t)x0, (int16_t)x1, (int16_t)y0, (int16_t)y1, inv };
	s_qarea += (uint64_t)(x1 - x0 + 1) * (uint64_t)(y1 - y0 + 1);
}

#define BN 16
#define ALN __attribute__((aligned(32)))
typedef struct { ALN float w0[BN], w1[BN], w2[BN]; uint32_t z[BN]; int idx[BN]; int n; } Batch;

/* обёртка координат: степени двойки — масками */
#define KERNEL_HELPERS(SUF, ATTR) \
ATTR static void wrap_##SUF(int* v, int m, int n, int mode) { \
	if (mode == 1 && !(n & (n - 1))) { for (int i = 0; i < m; i++) v[i] &= n - 1; } \
	else if (mode == 2 && !(n & (n - 1))) { for (int i = 0; i < m; i++) { int q = v[i] & (2 * n - 1); v[i] = q >= n ? 2 * n - 1 - q : q; } } \
	else if (mode == 1 || mode == 2) { for (int i = 0; i < m; i++) v[i] = wrap(v[i], n, mode); } \
	else for (int i = 0; i < m; i++) { int q = v[i] < 0 ? 0 : v[i]; v[i] = q >= n ? n - 1 : q; } \
} \
ATTR static void factor_##SUF(int f, int is_src, int s[4][BN], int d[4][BN], int k, int m, int* o) { \
	const int* q = f < 2 ? NULL : f < 4 ? (is_src ? d[k] : s[k]) : f < 6 ? s[3] : d[3]; \
	if (!q) { for (int i = 0; i < m; i++) o[i] = f ? 255 : 0; } \
	else if (f & 1) { for (int i = 0; i < m; i++) o[i] = 255 - q[i]; } \
	else for (int i = 0; i < m; i++) o[i] = q[i]; \
}

KERNEL_HELPERS(base, )
#define K(n) n##_base
#define KATTR
#include "gx_kernel.h"
#undef K
#undef KATTR
#ifdef __x86_64__
#define KAVX __attribute__((target("avx2")))
KERNEL_HELPERS(avx2, KAVX)
#define K(n) n##_avx2
#define KATTR KAVX
#include "gx_kernel.h"
#undef K
#undef KATTR
#endif
static void (*s_raster_tri)(const Tri*, int, int);

static void kernel_select(void) {        /* TC_NOAVX=1 — базовый набор команд */
	s_raster_tri = raster_tri_base;
#ifdef __x86_64__
	__builtin_cpu_init();
	if (__builtin_cpu_supports("avx2") && !getenv("TC_NOAVX")) s_raster_tri = raster_tri_avx2;
	rt_log("GX: ядро растеризации %s", s_raster_tri == raster_tri_base ? "SSE2" : "AVX2");
#endif
}

/* ------------------------------------------------------------------ потоки растеризации */
#define MAX_WORKERS 31
static pthread_mutex_t s_pl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_pwork = PTHREAD_COND_INITIALIZER, s_pdone = PTHREAD_COND_INITIALIZER;
static int s_nworkers = -1, s_pactive, s_popen;
static uint32_t s_pgen;
static int s_pnext;
static int s_pcount;
static void (*s_pfn)(int);

static void pool_drain(void) {
	int i;
	while ((i = __atomic_fetch_add(&s_pnext, 1, __ATOMIC_ACQ_REL)) < s_pcount) s_pfn(i);
}

static void* pool_worker(void* arg) {
	uint32_t seen = 0;
	rt_host_worker_start((int)(intptr_t)arg);
	pthread_mutex_lock(&s_pl);
	for (;;) {
		while (!s_popen || s_pgen == seen) pthread_cond_wait(&s_pwork, &s_pl);
		seen = s_pgen; s_pactive++;
		pthread_mutex_unlock(&s_pl);
		pool_drain();
		pthread_mutex_lock(&s_pl);
		if (--s_pactive == 0) pthread_cond_signal(&s_pdone);
	}
	return NULL;
}

/* Выполнить fn(0..n-1) всеми потоками, включая текущий. TC_THREADS=N — всего потоков (1 — без пула). */
static void pool_run(void (*fn)(int), int n, int parallel) {
	if (s_nworkers < 0) {
		const char* e = getenv("TC_THREADS");
		int want = clampi(e ? atoi(e) : g_set.threads > 0 ? g_set.threads : rt_host_cores(), 1, MAX_WORKERS + 1) - 1;
		s_nworkers = 0;
		kernel_select();
		for (int i = 0; i < want; i++) {
			pthread_t t;
			if (pthread_create(&t, NULL, pool_worker, (void*)(intptr_t)(i + 1))) break;
			pthread_detach(t); s_nworkers++;
		}
		rt_log("GX: потоков растеризации: %d", s_nworkers + 1);
	}
	if (!parallel || !s_nworkers) { for (int i = 0; i < n; i++) fn(i); return; }
	pthread_mutex_lock(&s_pl);
	s_pfn = fn; s_pcount = n; __atomic_store_n(&s_pnext, 0, __ATOMIC_RELEASE);
	s_pgen++; s_popen = 1;
	pthread_cond_broadcast(&s_pwork);
	pthread_mutex_unlock(&s_pl);
	pool_drain();
	pthread_mutex_lock(&s_pl);
	s_popen = 0;                      /* не проснувшихся к этому моменту не ждём */
	while (s_pactive) pthread_cond_wait(&s_pdone, &s_pl);
	pthread_mutex_unlock(&s_pl);
}

static void raster_band(int b) {
	int by0 = b * BAND_H, by1 = by0 + BAND_H - 1;
	for (uint32_t i = 0; i < s_ntri; i++) {
		const Tri* t = &s_tri[i];
		if (t->y0 > by1 || t->y1 < by0) continue;
		s_raster_tri(t, t->y0 > by0 ? t->y0 : by0, t->y1 < by1 ? t->y1 : by1);
	}
}

static uint64_t s_pf_flush, s_pf_draw, s_pf_copy, s_pf_area;   /* TC_PERF=1 */

static void raster_flush(void) {
	if (s_ntri) {
		uint64_t t0 = rt_host_ticks_ns();
		pool_run(raster_band, (s_eh + BAND_H - 1) / BAND_H, s_qarea > 4096);
		s_pf_flush += rt_host_ticks_ns() - t0; s_pf_area += s_qarea;
	}
	s_ntri = s_nvtx = s_nst = 0; s_qarea = 0;
	s_draw_st = -1;
}

static void perf_frame(void);
static void xfb_copied(uint32_t addr, uint32_t len);
static void perf_frame(void) {
	static int on = -1, n; static uint64_t last;
	if (on < 0) on = getenv("TC_PERF") != NULL;
	uint64_t now = rt_host_ticks_ns();
	if (++n < 30) return;
	if (on) {
		double k = 1e-6 / n;
		rt_log("PERF: кадр %.1f мс (вершины %.1f, текстуры %.1f, растр %.1f, копии %.1f, остальное %.1f), площадь %.0f тыс.", (now - last) * k,
			(s_pf_draw - s_pf_tex) * k, s_pf_tex * k, s_pf_flush * k, s_pf_copy * k, (now - last - s_pf_draw - s_pf_flush - s_pf_copy) * k, (double)s_pf_area / n / 1000);
	}
	last = now; n = 0; s_pf_flush = s_pf_draw = s_pf_copy = s_pf_area = s_pf_tex = 0;
}

/* Отсечение многоугольника по ближней плоскости (z >= -w) и w > eps. */
static int clip_poly(ClipVtx* in, int n, ClipVtx* out) {
	ClipVtx tmp[16];
	ClipVtx* src = in; ClipVtx* dst = tmp;
	for (int plane = 0; plane < 2; plane++) {
		int m = 0;
		for (int i = 0; i < n; i++) {
			ClipVtx* a = &src[i]; ClipVtx* b = &src[(i + 1) % n];
			float da = plane == 0 ? a->c[2] + a->c[3] : a->c[3] - 1e-5f;
			float db = plane == 0 ? b->c[2] + b->c[3] : b->c[3] - 1e-5f;
			if (da >= 0) dst[m++] = *a;
			if ((da >= 0) != (db >= 0) && m < 15) {
				float t = da / (da - db);
				ClipVtx* r = &dst[m++];
				float* fa = (float*)a; float* fb = (float*)b; float* fr = (float*)r;
				for (size_t k = 0; k < sizeof(ClipVtx) / sizeof(float); k++) fr[k] = fa[k] + (fb[k] - fa[k]) * t;
			}
		}
		n = m;
		if (n < 3) return 0;
		src = dst; dst = plane == 0 ? out : tmp;
	}
	if (src != out) memcpy(out, src, sizeof(ClipVtx) * n);
	return n;
}

static int is_culled(const ClipVtx* a, const ClipVtx* b, const ClipVtx* c) {
	int mode = (BP[0x00] >> 14) & 3;
	if (mode == 0) return 0;
	if (mode == 3) return 1;
	float nz = a->c[0] * (b->c[1] * c->c[3] - c->c[1] * b->c[3])
	         + b->c[0] * (c->c[1] * a->c[3] - a->c[1] * c->c[3])
	         + c->c[0] * (a->c[1] * b->c[3] - b->c[1] * a->c[3]);
	int back = nz > 0;    /* против часовой в клип‑пространстве = задняя грань */
	return mode == 1 ? back : !back;
}

static ClipVtx* s_cv;                /* вершины текущей команды */
static uint32_t* s_ci;               /* их номера в s_vtx (NO_VTX — ещё не спроецирована) */
#define NO_VTX 0xFFFFFFFFu
static uint32_t s_ccount;

static void draw_begin(void) {       /* снимок состояния для команды; вершины проецируются заново */
	if (s_nst + 1 > MAX_ST) raster_flush();
	uint64_t t0 = rt_host_ticks_ns(), f0 = s_pf_flush;
	RState R; build_state(&R);        /* может вызвать raster_flush */
	s_pf_tex += rt_host_ticks_ns() - t0 - (s_pf_flush - f0);
	s_st[s_nst] = R; s_draw_st = (int)s_nst++;
	memset(s_ci, 0xFF, sizeof(uint32_t) * s_ccount);
}

static uint32_t scr_index(uint32_t i) {
	if (s_ci[i] == NO_VTX) { to_screen(&s_cv[i], &s_vtx[s_nvtx]); s_ci[i] = s_nvtx++; }
	return s_ci[i];
}

static void draw_tri(uint32_t ia, uint32_t ib, uint32_t ic) {
	const ClipVtx *a = &s_cv[ia], *b = &s_cv[ib], *c = &s_cv[ic];
	if (is_culled(a, b, c)) return;
	if (s_ntri + 16 > MAX_TRI || s_nvtx + 16 > MAX_VTX) raster_flush();
	if (s_draw_st < 0) draw_begin();
	if (a->c[2] + a->c[3] >= 0 && b->c[2] + b->c[3] >= 0 && c->c[2] + c->c[3] >= 0 &&
	    a->c[3] - 1e-5f >= 0 && b->c[3] - 1e-5f >= 0 && c->c[3] - 1e-5f >= 0) {
		uint32_t i0 = scr_index(ia), i1 = scr_index(ib), i2 = scr_index(ic);
		queue_tri(i0, i1, i2);
		return;
	}
	ClipVtx in[3] = { *a, *b, *c }, out[16];
	int n = clip_poly(in, 3, out);
	if (n < 3) return;
	uint32_t base = s_nvtx;
	for (int i = 0; i < n; i++) to_screen(&out[i], &s_vtx[base + i]);
	s_nvtx += n;
	for (int i = 1; i + 1 < n; i++) queue_tri(base, base + i, base + i + 1);
}

static uint32_t s_skipped_prims;

#ifdef GX_COMPARE   /* сверка со старым рендером: рисуют оба, буферы сравниваются перед каждой копией EFB */
void old_gx_draw(uint8_t op, const uint8_t* data, uint32_t count, uint32_t vsize);
void old_gx_bp_written(uint32_t reg, uint32_t val);
void gx_compare(const uint32_t* efb, const uint32_t* zb);
#endif

#include "gx_gl.h"

static int s_gl;                     /* рисует OpenGL (gx_gl.h), а не этот файл */
void gx_thread_init(void) {
	const char* e = getenv("TC_SOFT");
	if ((e && *e == '1') || g_set.software) { rt_log("GX: программный рендер"); return; }
	s_gl = gl_init() == 0;
	if (!s_gl) rt_log("GX: OpenGL недоступен, программный рендер");
}

void gx_draw(uint8_t op, const uint8_t* data, uint32_t count, uint32_t vsize) {
	if (s_gl) { gl_draw(op, data, count, vsize); return; }
#ifdef GX_COMPARE
	old_gx_draw(op, data, count, vsize);
#endif
	static int nodraw = -1, every;   /* TC_NODRAW=1 — растеризовать только кадры, идущие в TC_DUMP */
	if (nodraw < 0) {
		const char* e = getenv("TC_NODRAW"); nodraw = e ? atoi(e) : 0;
		e = getenv("TC_DUMP"); every = e ? atoi(e) : 0;
	}
	if (nodraw && (every < 1 || (rt_gx_frames() + 4) % (uint32_t)every > 4)) return;
	int vat = op & 7, prim = op & 0xF8;
	if (prim >= 0xA8) { s_skipped_prims++; return; }       /* линии и точки пока не рисуем */
	if (count < 3 || count > 0x10000) return;
	efb_init();
	if (!s_tri) {
		s_tri = (Tri*)malloc(sizeof(Tri) * MAX_TRI); s_vtx = (ScrVtx*)malloc(sizeof(ScrVtx) * MAX_VTX); s_st = (RState*)malloc(sizeof(RState) * MAX_ST);
		if (!s_tri || !s_vtx || !s_st) { rt_fatal("нет памяти под очередь растеризации"); return; }
	}
	uint64_t t0 = rt_host_ticks_ns(), f0 = s_pf_flush;
	s_draw_st = -1;
	if (s_tex_n > TEX_CACHE - 8) tex_cache_clear();   /* чтобы get_texture не сбросил кэш посреди команды */
	static uint32_t vcap;
	if (count > vcap) {
		free(s_cv); free(s_ci); vcap = 0;
		s_cv = (ClipVtx*)malloc(sizeof(ClipVtx) * count); s_ci = (uint32_t*)malloc(sizeof(uint32_t) * count);
		if (!s_cv || !s_ci) return;
		vcap = count;
	}
	ClipVtx* v = s_cv; s_ccount = count;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t* p = data + i * vsize;
		RawVtx rv;
		decode_vertex(&p, vat, &rv);
		transform_vertex(&rv, &v[i]);
	}
	{	/* TC_DRAW_LOG=N — все команды кадра N: состояние и вершины в клип‑координатах (отладка) */
		static int lf = -1;
		if (lf < 0) { const char* e = getenv("TC_DRAW_LOG"); lf = e ? atoi(e) : 0; }
		if (lf && s_frames == (uint32_t)lf) {
			uint32_t gm0 = BP[0x00], im0 = BP[0x88], im3 = BP[0x94];
			rt_log("DRAW %02X n=%u vcd=%08X/%08X vat=%08X gen=%06X zm=%06X bl=%06X ac=%06X su=%06X/%06X vp=%.0f,%.0f,%.0f,%.0f sc=%03X-%03X", op, count, CP[0x50], CP[0x60], CP[0x70 + vat],
				gm0, BP[0x40], BP[0x41], BP[0xF3], BP[0x30], BP[0x31], xff(0x101A), xff(0x101B), xff(0x101D), xff(0x101E), BP[0x20], BP[0x21]);
			rt_log("  tex0 %08X %dx%d f%d mode=%06X tref=%06X env0=%06X/%06X ksel=%06X mat=%08X amb=%08X cc=%X ac=%X", (im3 & 0xFFFFFF) << 5, (im0 & 0x3FF) + 1, ((im0 >> 10) & 0x3FF) + 1, (im0 >> 20) & 15,
				BP[0x80], BP[0x28], BP[0xC0], BP[0xC1], BP[0xF6], XF[0x100C], XF[0x100A], XF[0x100E], XF[0x1010]);
			for (uint32_t i = 0; i < count && i < 4; i++)
				rt_log("  v%u (%.3f %.3f %.3f %.3f) rgba %.0f %.0f %.0f %.0f st %.4f %.4f %.4f", i, v[i].c[0], v[i].c[1], v[i].c[2], v[i].c[3], v[i].col[0][0], v[i].col[0][1], v[i].col[0][2], v[i].col[0][3], v[i].tc[0][0], v[i].tc[0][1], v[i].tc[0][2]);
		}
	}
	switch (prim) {
	case 0x80: case 0x88:      /* quads */
		for (uint32_t i = 0; i + 3 < count; i += 4) { draw_tri(i, i + 1, i + 2); draw_tri(i, i + 2, i + 3); }
		break;
	case 0x90:                 /* triangles */
		for (uint32_t i = 0; i + 2 < count; i += 3) draw_tri(i, i + 1, i + 2);
		break;
	case 0x98:                 /* strip */
		for (uint32_t i = 0; i + 2 < count; i++) {
			if (i & 1) draw_tri(i + 1, i, i + 2); else draw_tri(i, i + 1, i + 2);
		}
		break;
	case 0xA0:                 /* fan */
		for (uint32_t i = 1; i + 1 < count; i++) draw_tri(0, i, i + 1);
		break;
	}
	s_pf_draw += rt_host_ticks_ns() - t0 - (s_pf_flush - f0);
}

/* ================================================================== копии EFB */
static void efb_clear_rect(int x0, int y0, int w, int h) {
	uint32_t bm = BP[0x41];
	uint32_t col = (BP[0x4F] & 255) | (BP[0x50] >> 8 & 255) << 8 | (BP[0x50] & 255) << 16 | ((BP[0x4F] >> 8) & 255) << 24;
	uint32_t z = BP[0x51] & 0xFFFFFF;
	uint32_t mask = 0;
	if (bm & 0x8) mask |= 0x00FFFFFFu;
	if (bm & 0x10) mask |= 0xFF000000u;
	int zu = (BP[0x40] & 0x10) != 0;
	int px0 = sclx(x0), px1 = sclx(x0 + w), py0 = scly(y0), py1 = scly(y0 + h);
	for (int y = py0; y < py1 && y < s_eh; y++)
		for (int x = px0; x < px1 && x < s_ew; x++) {
			int i = y * s_ew + x;
			s_efb[i] = (s_efb[i] & ~mask) | (col & mask);
			if (zu) s_zb[i] = z;
		}
}

/* пиксель буфера рендера */
static inline uint32_t buf_texel(int x, int y, int depth) {
	x = clampi(x, 0, s_ew - 1); y = clampi(y, 0, s_eh - 1);
	if (depth) { uint32_t z = s_zb[y * s_ew + x]; return rgba(z >> 16, (z >> 8) & 255, z & 255, 255); }
	uint32_t c = s_efb[y * s_ew + x];
	if ((BP[0x43] & 7) != 1) c |= 0xFF000000u;
	return c;
}
/* пиксель в координатах EFB приставки */
static inline uint32_t efb_texel(int x, int y, int depth) { return buf_texel((int)((x + 0.5f) * s_sx), (int)((y + 0.5f) * s_sy), depth); }

static struct { int sx, sy, w, h; uint32_t dst, copy, stride; } s_cj;   /* задание копии для потоков */

static void copy_tex_rows(int by_from, int by_to) {
	int sx = s_cj.sx, sy = s_cj.sy, w = s_cj.w, h = s_cj.h; uint32_t dst_addr = s_cj.dst, copy = s_cj.copy;
	int f = (copy >> 3) & 15, fmt = (f >> 1) | ((f & 1) << 3), intensity = (copy >> 15) & 1, half = (copy >> 9) & 1;
	int depth = (BP[0x43] & 7) == 3;
	if (half) { w /= 2; h /= 2; }
	int bw, bh, bpp;
	switch (fmt) {
	case 0: bw = 8; bh = 8; bpp = 4; break;
	case 1: case 2: case 7: case 8: case 9: case 10: bw = 8; bh = 4; bpp = 8; break;
	case 6: bw = 4; bh = 4; bpp = 32; break;
	default: bw = 4; bh = 4; bpp = 16; break;
	}
	uint32_t stride = (BP[0x4D] & 0x3FF) * 32;   /* байт на строку блоков */
	int bx_n = (w + bw - 1) / bw, by_n = (h + bh - 1) / bh;
	for (int by = by_from; by < by_to && by < by_n; by++) {
		uint8_t* row = g_mem + ((dst_addr + (uint32_t)by * stride) & GUEST_MEM_MASK);
		for (int bx = 0; bx < bx_n; bx++) {
			uint8_t* blk = row + bx * (bpp == 32 ? 64 : 32);
			for (int y = 0; y < bh; y++)
			for (int x = 0; x < bw; x++) {
				int px = bx * bw + x, py = by * bh + y;
				uint32_t c;
				if (half) {
					uint32_t a = efb_texel(sx + 2 * px, sy + 2 * py, depth), b = efb_texel(sx + 2 * px + 1, sy + 2 * py, depth);
					uint32_t d = efb_texel(sx + 2 * px, sy + 2 * py + 1, depth), e = efb_texel(sx + 2 * px + 1, sy + 2 * py + 1, depth);
					c = 0;
					for (int k = 0; k < 32; k += 8) c |= ((((a >> k) & 255) + ((b >> k) & 255) + ((d >> k) & 255) + ((e >> k) & 255)) / 4) << k;
				} else c = efb_texel(sx + px, sy + py, depth);
				uint32_t r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255, a = c >> 24;
				if (intensity && !depth && (fmt <= 3 || fmt == 8)) {
					uint32_t yv = (66 * r + 129 * g + 25 * b + 128) / 256 + 16;
					r = g = b = yv > 255 ? 255 : yv;
				}
				int o = y * bw + x;
				switch (fmt) {
				case 0: { uint8_t* q = blk + o / 2; uint8_t n = (uint8_t)(r >> 4); *q = (o & 1) ? (uint8_t)((*q & 0xF0) | n) : (uint8_t)((*q & 0x0F) | n << 4); break; }
				case 1: case 8: blk[o] = (uint8_t)r; break;
				case 9: blk[o] = (uint8_t)g; break;
				case 10: blk[o] = (uint8_t)b; break;
				case 7: blk[o] = (uint8_t)a; break;
				case 2: blk[o] = (uint8_t)((a & 0xF0) | (r >> 4)); break;
				case 3: blk[2 * o] = (uint8_t)a; blk[2 * o + 1] = (uint8_t)r; break;
				case 4: { uint32_t v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); blk[2 * o] = (uint8_t)(v >> 8); blk[2 * o + 1] = (uint8_t)v; break; }
				case 5: {
					uint32_t v = a >= 0xE0 ? 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3)
					                       : (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4);
					blk[2 * o] = (uint8_t)(v >> 8); blk[2 * o + 1] = (uint8_t)v; break;
				}
				case 6: blk[2 * o] = (uint8_t)a; blk[2 * o + 1] = (uint8_t)r; blk[32 + 2 * o] = (uint8_t)g; blk[32 + 2 * o + 1] = (uint8_t)b; break;
				case 11: blk[2 * o] = (uint8_t)r; blk[2 * o + 1] = (uint8_t)g; break;
				default: blk[2 * o] = (uint8_t)g; blk[2 * o + 1] = (uint8_t)b; break;
				}
			}
		}
	}
}
static void copy_tex_job(int i) { copy_tex_rows(i * 4, i * 4 + 4); }

static struct { uint32_t* raw; int x0, y0, hw, hh, fmt, half, inten, depth; } s_hj;
static void copy_hi_job(int b) {
	int x0 = s_hj.x0, y0 = s_hj.y0, hw = s_hj.hw, fmt = s_hj.fmt, depth = s_hj.depth;
	for (int y = b * 16; y < b * 16 + 16 && y < s_hj.hh; y++) for (int x = 0; x < hw; x++) {
		uint32_t c;
		if (s_hj.half) {
			uint32_t q[4] = { buf_texel(x0 + 2 * x, y0 + 2 * y, depth), buf_texel(x0 + 2 * x + 1, y0 + 2 * y, depth),
			                  buf_texel(x0 + 2 * x, y0 + 2 * y + 1, depth), buf_texel(x0 + 2 * x + 1, y0 + 2 * y + 1, depth) };
			c = 0;
			for (int k = 0; k < 32; k += 8) c |= ((((q[0] >> k) & 255) + ((q[1] >> k) & 255) + ((q[2] >> k) & 255) + ((q[3] >> k) & 255)) / 4) << k;
		} else c = buf_texel(x0 + x, y0 + y, depth);
		uint32_t r = c & 255, g = (c >> 8) & 255, bl = (c >> 16) & 255, a = c >> 24, v;
		if (s_hj.inten && !depth && (fmt <= 3 || fmt == 8)) { uint32_t yv = (66 * r + 129 * g + 25 * bl + 128) / 256 + 16; r = g = bl = yv > 255 ? 255 : yv; }
		switch (fmt) {
		case 0: v = r >> 4; break;
		case 1: case 8: v = r; break;
		case 9: v = g; break;
		case 10: v = bl; break;
		case 7: v = a; break;
		case 2: v = (a & 0xF0) | r >> 4; break;
		case 3: v = a << 8 | r; break;
		case 4: v = (r >> 3) << 11 | (g >> 2) << 5 | bl >> 3; break;
		case 5: v = a >= 0xE0 ? 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | bl >> 3 : (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | bl >> 4; break;
		case 6: v = a << 24 | r << 16 | g << 8 | bl; break;
		case 11: v = r << 8 | g; break;
		default: v = g << 8 | bl; break;
		}
		s_hj.raw[y * hw + x] = v;
	}
}

static void copy_hi(int sx, int sy, int w, int h, uint32_t dst, uint32_t copy) {
	int f = (copy >> 3) & 15, fmt = (f >> 1) | ((f & 1) << 3), half = (copy >> 9) & 1;
	if (half) { w /= 2; h /= 2; }
	if (w < 1 || h < 1) return;
	/* формат текстуры с тем же размером блока */
	int tf = fmt == 0 ? 0 : fmt == 6 ? 6 : (fmt == 1 || fmt == 2 || (fmt >= 7 && fmt <= 10)) ? 1 : 3;
	size_t bytes = tex_bytes(tf, w, h);
	uint32_t row = (uint32_t)(tf == 0 ? (w + 7) / 8 : tf == 1 ? (w + 7) / 8 : (w + 3) / 4) * (tf == 6 ? 64 : 32);
	RtCopy* c = NULL;
	for (int i = 0; i < RT_MAX; i++) if (s_rt[i].addr == dst && s_rt[i].id) c = &s_rt[i];
	if (!c) { c = &s_rt[0]; for (int i = 1; i < RT_MAX; i++) if (s_rt[i].id < c->id) c = &s_rt[i]; }
	c->id = 0;
	if ((BP[0x4D] & 0x3FF) * 32 != row) return;       /* копия не сплошная: останется обычная */
	int hw = sclx(w), hh = scly(h);
	size_t need = (size_t)hw * hh;
	if (need > c->cap) { free(c->raw); c->raw = (uint32_t*)malloc(need * 4); c->cap = c->raw ? need : 0; if (!c->raw) return; }
	s_hj.raw = c->raw; s_hj.x0 = sclx(sx); s_hj.y0 = scly(sy); s_hj.hw = hw; s_hj.hh = hh; s_hj.fmt = fmt; s_hj.half = half;
	s_hj.inten = (copy >> 15) & 1; s_hj.depth = (BP[0x43] & 7) == 3;
	pool_run(copy_hi_job, (hh + 15) / 16, need > 4096);
	c->addr = dst; c->w = w; c->h = h; c->hw = hw; c->hh = hh; c->bytes = bytes;
	c->hash = tex_hash(dst, tf, w, h); c->id = ++s_rt_id;
}

static void copy_to_texture(int sx, int sy, int w, int h, uint32_t dst_addr, uint32_t copy) {
	s_cj.sx = sx; s_cj.sy = sy; s_cj.w = w; s_cj.h = h; s_cj.dst = dst_addr; s_cj.copy = copy;
	/* строки блоков не перекрываются, только если шаг не меньше строки: иначе порядок важен */
	int rows = (h + 3) / 4, ok = (BP[0x4D] & 0x3FF) * 32 >= (uint32_t)w * 16;
	pool_run(copy_tex_job, (rows + 3) / 4, ok && w * h > 4096);
	if (s_sx != 1.f || s_sy != 1.f) copy_hi(sx, sy, w, h, dst_addr, copy);
	/* текстуры по этому адресу могли устареть */
	s_tex_epoch++;
}

/* XFB, заполненные копией EFB. Игра чередует два буфера, и VI может показывать не последний из них.
 * Хэш отличает такой буфер от того, в который потом писал процессор (видеоролик). */
typedef struct { uint32_t addr, len, seq; uint64_t hash; } XfbCopy;
#define XFB_MAX 4
static XfbCopy s_xfb[XFB_MAX];
static uint32_t s_xfb_seq;

static uint64_t xfb_hash(uint32_t addr, uint32_t len) {
	if (len > GUEST_MEM_SIZE - addr) len = GUEST_MEM_SIZE - addr;
	return hash_mem(g_mem + addr, len);
}
static void xfb_copied(uint32_t addr, uint32_t len) {
	XfbCopy* c = &s_xfb[0];
	for (int i = 0; i < XFB_MAX; i++) {
		if (s_xfb[i].seq && s_xfb[i].addr == addr) { c = &s_xfb[i]; break; }
		if (s_xfb[i].seq < c->seq) c = &s_xfb[i];
	}
	c->addr = addr; c->len = len; c->hash = xfb_hash(addr, len); c->seq = ++s_xfb_seq;
}
static int xfb_from_gx(uint32_t addr) {
	for (int i = 0; i < XFB_MAX; i++)
		if (s_xfb[i].seq && s_xfb[i].addr == addr) return xfb_hash(addr, s_xfb[i].len) == s_xfb[i].hash;
	return 0;
}

/* Вывод XFB, на который указывает VI. Нужен, когда кадр в XFB пишет процессор, а не GX
 * (видеоролики HVQM4 декодируются прямо в YUYV). Кадры, пришедшие копией EFB->XFB, уже
 * выведены из EFB без потерь — их пропускаем. */
void gx_vi_present(uint32_t xfb, int w, int h) {
	xfb &= GUEST_MEM_MASK;
	if ((!s_present && !s_gl) || xfb_from_gx(xfb)) return;
	size_t need = (size_t)w * h;
	if (need > s_frame_cap) { free(s_frame_rgba); s_frame_rgba = (uint32_t*)malloc(need * 4); s_frame_cap = need; }
	for (int y = 0; y < h; y++) {
		const uint8_t* row = g_mem + ((xfb + (uint32_t)(y * w * 2)) & GUEST_MEM_MASK);
		for (int x = 0; x + 1 < w; x += 2) {
			int y0 = row[2 * x] - 16, u = row[2 * x + 1] - 128, y1 = row[2 * x + 2] - 16, v = row[2 * x + 3] - 128;
			for (int k = 0; k < 2; k++) {
				int yy = 298 * (k ? y1 : y0);
				int r = clampi((yy + 409 * v + 128) >> 8, 0, 255);
				int gg = clampi((yy - 100 * u - 208 * v + 128) >> 8, 0, 255);
				int b = clampi((yy + 516 * u + 128) >> 8, 0, 255);
				s_frame_rgba[y * w + x + k] = 0xFF000000u | (uint32_t)b << 16 | (uint32_t)gg << 8 | (uint32_t)r;
			}
		}
	}
	s_frames++;
	s_aspect = 4.f / 3.f;                /* видеоролики */
	if (s_gl) gl_show_pixels(s_frame_rgba, w, h); else s_present(s_frame_rgba, w, h);
}

static void copy_xfb_job(int i) {
	int sx = s_cj.sx, sy = s_cj.sy, w = s_cj.w, h = s_cj.h; uint32_t dst_addr = s_cj.dst, stride = s_cj.stride;
	for (int y = i * 16; y < i * 16 + 16 && y < h; y++) {
		uint8_t* row = g_mem + ((dst_addr + (uint32_t)y * stride) & GUEST_MEM_MASK);
		for (int x = 0; x + 1 < w; x += 2) {
			uint32_t c0 = efb_texel(sx + x, sy + y, 0), c1 = efb_texel(sx + x + 1, sy + y, 0);
			int r0 = c0 & 255, g0 = (c0 >> 8) & 255, b0 = (c0 >> 16) & 255;
			int r1 = c1 & 255, g1 = (c1 >> 8) & 255, b1 = (c1 >> 16) & 255;
			int y0 = (66 * r0 + 129 * g0 + 25 * b0 + 128) / 256 + 16, y1 = (66 * r1 + 129 * g1 + 25 * b1 + 128) / 256 + 16;
			int r = (r0 + r1) / 2, g = (g0 + g1) / 2, b = (b0 + b1) / 2;
			int u = (-38 * r - 74 * g + 112 * b + 128) / 256 + 128, v = (112 * r - 94 * g - 18 * b + 128) / 256 + 128;
			row[2 * x] = (uint8_t)clampi(y0, 0, 255); row[2 * x + 1] = (uint8_t)clampi(u, 0, 255);
			row[2 * x + 2] = (uint8_t)clampi(y1, 0, 255); row[2 * x + 3] = (uint8_t)clampi(v, 0, 255);
		}
	}
}

static struct { int x0, y0, w, h; } s_fj;
static void frame_job(int b) {
	for (int y = b * 16; y < b * 16 + 16 && y < s_fj.h; y++)
		for (int x = 0; x < s_fj.w; x++) s_frame_rgba[y * s_fj.w + x] = buf_texel(s_fj.x0 + x, s_fj.y0 + y, 0) | 0xFF000000u;
}

static void copy_to_xfb(int sx, int sy, int w, int h, uint32_t dst_addr) {
	{ static int n; static int pw, ph; if ((w != pw || h != ph) && n++ < 12) { pw = w; ph = h; rt_log("GX: копия кадра %d,%d %dx%d -> 0x%08X (кадр %u)", sx, sy, w, h, dst_addr, s_frames); } }
	uint32_t stride = (BP[0x4D] & 0x3FF) * 32;
	if (!stride) stride = (uint32_t)w * 2;
	s_cj.sx = sx; s_cj.sy = sy; s_cj.w = w; s_cj.h = h; s_cj.dst = dst_addr; s_cj.stride = stride;
	/* кадр для платформы — прямо из EFB, без YUV */
	int fw = s_fj.w = sclx(w), fh = s_fj.h = scly(h);
	s_fj.x0 = sclx(sx); s_fj.y0 = scly(sy);
	size_t need = (size_t)fw * fh;
	if (need > s_frame_cap) { free(s_frame_rgba); s_frame_rgba = (uint32_t*)malloc(need * 4); s_frame_cap = need; }
	pool_run(copy_xfb_job, (h + 15) / 16, stride >= (uint32_t)w * 2);
	xfb_copied(dst_addr & GUEST_MEM_MASK, stride * (uint32_t)h);
	pool_run(frame_job, (fh + 15) / 16, 1);
	s_aspect = s_main_view && g_set.widescreen ? 16.f / 9.f : 4.f / 3.f;
	s_main_view = 0;
	s_frames++;
	perf_frame();
	if (s_present) s_present(s_frame_rgba, fw, fh);
	s_tex_epoch++;   /* раз в кадр: игра могла обновить текстуры в памяти */
}

void gx_bp_written(uint32_t reg, uint32_t val) {
	if (reg == 0x52) { efb_init(); raster_flush(); }
	if (s_gl && reg == 0x52) { gl_copy(val); return; }
#ifdef GX_COMPARE
	if (reg == 0x52) gx_compare(s_efb, s_zb);
	old_gx_bp_written(reg, val);
#endif
	if (reg >= 0xE0 && reg <= 0xE7) { tev_regs_update(reg, val); g_gx_dirty |= GXD_BP; return; }
	switch (reg) {
	case 0x65: {          /* загрузка TLUT: адрес из 0x64, место в TMEM и количество из 0x65 */
		uint32_t src = (BP[0x64] & 0xFFFFFF) << 5;
		uint32_t tm = (val & 0x3FF) << 9, cnt = ((val >> 10) & 0x7FF) * 32;
		if (tm + cnt <= sizeof s_tmem) memcpy(s_tmem + tm, gm(src), cnt);
		uint32_t hh = 2166136261u;
		for (uint32_t i = 0; i + 4 <= cnt; i += 4) hh = (hh ^ rd32(gm(src + i))) * 16777619u;
		if (s_tlut_hash[val & 0x3FF] != hh) g_gx_dirty |= GXD_BP;
		s_tlut_hash[val & 0x3FF] = hh;
		break;
	}
	case 0x52: {          /* копия EFB */
		int sx = BP[0x49] & 0x3FF, sy = (BP[0x49] >> 10) & 0x3FF;
		int w = (BP[0x4A] & 0x3FF) + 1, h = ((BP[0x4A] >> 10) & 0x3FF) + 1;
		uint32_t dst = (BP[0x4B] & 0xFFFFFF) << 5;
		uint64_t t0 = rt_host_ticks_ns();
		if (val & 0x4000) copy_to_xfb(sx, sy, w, h, dst);
		else copy_to_texture(sx, sy, w, h, dst, val);
		if (val & 0x800) efb_clear_rect(sx, sy, w, h);
		s_pf_copy += rt_host_ticks_ns() - t0;
		break;
	}
	case 0x63: {          /* предзагрузка TMEM: 0x60 адрес RAM, 0x61/0x62 чётный/нечётный банк, 0x63 число блоков и тип */
		uint32_t src = (BP[0x60] & 0xFFFFFF) << 5, n = val & 0x7FFF;
		uint32_t ev = (BP[0x61] & 0x7FFF) << 5, od = (BP[0x62] & 0x7FFF) << 5;
		int rgba8 = ((val >> 15) & 3) == 3;
		for (uint32_t i = 0; i < n; i++) {
			if (ev + 32 > sizeof s_tmem_tex || (rgba8 && od + 32 > sizeof s_tmem_tex)) break;
			memcpy(s_tmem_tex + ev, gm(src), 32); ev += 32; src += 32;
			if (rgba8) { memcpy(s_tmem_tex + od, gm(src), 32); od += 32; src += 32; }
		}
		s_tmem_gen++; g_gx_dirty |= GXD_BP;
		break;
	}
	default: break;
	}
}
