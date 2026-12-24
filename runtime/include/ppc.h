/* Состояние CPU Gekko и примитивы доступа к памяти для рекомпилированного кода.
 * Целевые платформы: AArch64 (Nintendo Switch, libnx) и x86-64/AArch64 ПК (отладочная сборка).
 * Память гостя — 32 МБ буфер (MEM1 = 24 МБ), адрес 0x80000000/0xC0000000 зеркалируется маской.
 */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Кадр хоста функции, в которой есть блоки catch. Список — на стеке хоста, голова в PPCContext,
 * поэтому снимки контекста (потоки, прерывания) сохраняют и восстанавливают её сами. */
typedef struct PPCCatch {
	struct PPCCatch* prev;
	uint32_t func;      /* адрес функции гостя */
	uint32_t sp;        /* r1 гостя на входе в функцию */
	jmp_buf  jb;
} PPCCatch;

typedef struct PPCContext {
	uint32_t r[32];
	double   f[32];     /* ps0 */
	double   ps1[32];
	uint32_t cr, lr, ctr;
	uint32_t xer_so, xer_ov, xer_ca, xer_bc;
	uint32_t fpscr, msr;
	uint32_t gqr[8];
	uint32_t srr0, srr1, sprg[4], dar, dsisr, dec, hid0, hid1, hid2, hid4, wpar, dmau, dmal, l2cr;
	uint32_t thread_id;
	uint32_t eh_target; /* адрес блока catch, куда передаёт управление раскрутчик */
	PPCCatch* eh_top;
} PPCContext;

typedef void (*PPCFunc)(PPCContext* c, uint8_t* base);

typedef struct PPCFuncEntry {
	uint32_t addr;
	uint32_t size;
	PPCFunc  fn;
} PPCFuncEntry;

/* 64 МБ: 0x0000000–0x17FFFFF — 24 МБ RAM (зеркала 0x80/0xC0), 0x2000000–0x3FFFFFF — окно виртуальной
 * памяти 0x7E000000–0x7FFFFFFF. Игра держит там главную кучу (VM‑библиотека SDK подкачивает страницы
 * из ARAM через исключения DSI); мы подпираем окно обычной памятью хоста, страничных ошибок не бывает. */
#define GUEST_MEM_SIZE 0x04000000u
#define GUEST_MEM_MASK 0x03FFFFFFu

#if defined(__GNUC__)
#define PPC_LIKELY(x)   __builtin_expect(!!(x), 1)
#define PPC_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define PPC_INLINE static inline __attribute__((always_inline))
#else
#define PPC_LIKELY(x) (x)
#define PPC_UNLIKELY(x) (x)
#define PPC_INLINE static inline
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define PPC_NEON 1
#endif

/* ---- медленный путь: MMIO (0xCC000000), locked cache (0xE0000000) ---- */
uint32_t hw_read32(uint8_t* base, uint32_t a);
uint16_t hw_read16(uint8_t* base, uint32_t a);
uint8_t  hw_read8(uint8_t* base, uint32_t a);
void     hw_write32(uint8_t* base, uint32_t a, uint32_t v);
void     hw_write16(uint8_t* base, uint32_t a, uint16_t v);
void     hw_write8(uint8_t* base, uint32_t a, uint8_t v);

/* Всё, что не попадает в зеркала RAM 0x0/0x8/0xC + 32 МБ, — железо. */
/* MMIO (0xCC……) и locked cache (0xE……) — «железо»; RAM и окно 0x7E/0x7F — прямой доступ.
 * +0x02000000 переводит 0x7E/0x7F в 0x80/0x81, у которых биты 0x3C000000 нулевые. */
#define PPC_IS_HW(a) ((((a) + 0x02000000u) & 0x3C000000u) != 0)

PPC_INLINE uint32_t bswap32(uint32_t v) { return __builtin_bswap32(v); }
PPC_INLINE uint16_t bswap16(uint16_t v) { return __builtin_bswap16(v); }

/* Отладка: -DPPC_WATCH=0x000000D4 ловит записи по физическому адресу (с точностью до слова). */
#ifdef PPC_WATCH
void ppc_watch_hit(uint32_t a, uint32_t v, int size);
#define WATCH(a, v, n) do { if ((((a) & GUEST_MEM_MASK) & ~3u) == (((PPC_WATCH) & GUEST_MEM_MASK) & ~3u)) ppc_watch_hit((a), (v), (n)); } while (0)
#else
#define WATCH(a, v, n) do { } while (0)
#endif

PPC_INLINE uint32_t R32(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) return hw_read32(base, a);
	uint32_t v; memcpy(&v, base + (a & GUEST_MEM_MASK), 4); return bswap32(v);
}
PPC_INLINE uint32_t R16(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) return hw_read16(base, a);
	uint16_t v; memcpy(&v, base + (a & GUEST_MEM_MASK), 2); return bswap16(v);
}
PPC_INLINE uint32_t R8(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) return hw_read8(base, a);
	return base[a & GUEST_MEM_MASK];
}
PPC_INLINE void W32(uint8_t* base, uint32_t a, uint32_t v) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) { hw_write32(base, a, v); return; }
	WATCH(a, v, 4);
	v = bswap32(v); memcpy(base + (a & GUEST_MEM_MASK), &v, 4);
}
PPC_INLINE void W16(uint8_t* base, uint32_t a, uint32_t v) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) { hw_write16(base, a, (uint16_t)v); return; }
	WATCH(a, v, 2);
	uint16_t s = bswap16((uint16_t)v); memcpy(base + (a & GUEST_MEM_MASK), &s, 2);
}
PPC_INLINE void W8(uint8_t* base, uint32_t a, uint32_t v) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) { hw_write8(base, a, (uint8_t)v); return; }
	WATCH(a, v, 1);
	base[a & GUEST_MEM_MASK] = (uint8_t)v;
}
PPC_INLINE uint32_t R32BR(uint8_t* base, uint32_t a) { return bswap32(R32(base, a)); }
PPC_INLINE uint32_t R16BR(uint8_t* base, uint32_t a) { return bswap16((uint16_t)R16(base, a)); }
PPC_INLINE void W32BR(uint8_t* base, uint32_t a, uint32_t v) { W32(base, a, bswap32(v)); }
PPC_INLINE void W16BR(uint8_t* base, uint32_t a, uint32_t v) { W16(base, a, bswap16((uint16_t)v)); }

PPC_INLINE uint64_t ppc_f2bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
PPC_INLINE double   ppc_bits2f(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
PPC_INLINE uint64_t bswap64(uint64_t v) { return __builtin_bswap64(v); }
/* Дробные числа: одна проверка адреса и одно обращение на значение (на ARM — без пересылки через целые регистры) */
PPC_INLINE double RF32(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(PPC_IS_HW(a))) { uint32_t u = hw_read32(base, a); float f; memcpy(&f, &u, 4); return (double)f; }
#ifdef PPC_NEON
	uint32x2_t v = vld1_lane_u32((const uint32_t*)(base + (a & GUEST_MEM_MASK)), vdup_n_u32(0), 0);
	return (double)vget_lane_f32(vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_u32(v))), 0);
#else
	uint32_t u; float f; memcpy(&u, base + (a & GUEST_MEM_MASK), 4); u = bswap32(u); memcpy(&f, &u, 4); return (double)f;
#endif
}
PPC_INLINE void WF32(uint8_t* base, uint32_t a, double d) {
	float f = (float)d; uint32_t u;
#if defined(PPC_NEON) && !defined(PPC_WATCH)
	if (PPC_LIKELY(!PPC_IS_HW(a))) {
		vst1_lane_u32((uint32_t*)(base + (a & GUEST_MEM_MASK)), vreinterpret_u32_u8(vrev32_u8(vreinterpret_u8_f32(vset_lane_f32(f, vdup_n_f32(0), 0)))), 0);
		return;
	}
#endif
	memcpy(&u, &f, 4); W32(base, a, u);
}
PPC_INLINE double RF64(uint8_t* base, uint32_t a) {
	uint64_t u;
	if (PPC_UNLIKELY(PPC_IS_HW(a))) u = ((uint64_t)hw_read32(base, a) << 32) | hw_read32(base, a + 4);
	else { memcpy(&u, base + (a & GUEST_MEM_MASK), 8); u = bswap64(u); }
	return ppc_bits2f(u);
}
PPC_INLINE void WF64(uint8_t* base, uint32_t a, double d) {
	uint64_t u = ppc_f2bits(d);
	if (PPC_UNLIKELY(PPC_IS_HW(a))) { hw_write32(base, a, (uint32_t)(u >> 32)); hw_write32(base, a + 4, (uint32_t)u); return; }
	WATCH(a, (uint32_t)(u >> 32), 4); WATCH(a + 4, (uint32_t)u, 4);
	u = bswap64(u); memcpy(base + (a & GUEST_MEM_MASK), &u, 8);
}

PPC_INLINE uint32_t ROTL32(uint32_t v, uint32_t n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }

/* ---- регистр условий ---- */
#define CRBIT(c, n)        (((c)->cr >> (31 - (n))) & 1u)
#define CRSETBIT(c, n, v)  ((c)->cr = ((c)->cr & ~(0x80000000u >> (n))) | ((uint32_t)(v) << (31 - (n))))
#define CRGETF(c, f)       (((c)->cr >> (28 - 4 * (f))) & 0xFu)
#define CRSETF(c, f, v)    ((c)->cr = ((c)->cr & ~(0xF0000000u >> (4 * (f)))) | ((uint32_t)(v) << (28 - 4 * (f))))

PPC_INLINE void ppc_cmpw(PPCContext* c, int f, int32_t a, int32_t b) {
	CRSETF(c, f, (a < b ? 8 : a > b ? 4 : 2) | (c->xer_so & 1));
}
PPC_INLINE void ppc_cmplw(PPCContext* c, int f, uint32_t a, uint32_t b) {
	CRSETF(c, f, (a < b ? 8 : a > b ? 4 : 2) | (c->xer_so & 1));
}
PPC_INLINE void ppc_rc0(PPCContext* c, uint32_t v) { ppc_cmpw(c, 0, (int32_t)v, 0); }
PPC_INLINE void ppc_rc1(PPCContext* c) { CRSETF(c, 1, (c->fpscr >> 28) & 0xF); }
PPC_INLINE void ppc_fcmp(PPCContext* c, int f, double a, double b) {
	uint32_t v = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
	CRSETF(c, f, v);
	c->fpscr = (c->fpscr & ~0xF000u) | (v << 12);
}

/* То же для полей условий в локальных переменных k0..k7 (см. emit.py): сравнение и переход сливаются в одно */
PPC_INLINE uint32_t ppc_k_cmpw(uint32_t so, int32_t a, int32_t b) { return (a < b ? 8 : a > b ? 4 : 2) | (so & 1); }
PPC_INLINE uint32_t ppc_k_cmplw(uint32_t so, uint32_t a, uint32_t b) { return (a < b ? 8 : a > b ? 4 : 2) | (so & 1); }
PPC_INLINE uint32_t ppc_k_fcmp(double a, double b) { return a < b ? 8 : a > b ? 4 : a == b ? 2 : 1; }

PPC_INLINE uint32_t ppc_divw(uint32_t a, uint32_t b) {
	int32_t sa = (int32_t)a, sb = (int32_t)b;
	if (sb == 0 || (sa == INT32_MIN && sb == -1)) return (sa < 0) ? 0xFFFFFFFFu : 0;
	return (uint32_t)(sa / sb);
}
PPC_INLINE uint32_t ppc_sraw(PPCContext* c, uint32_t s, uint32_t b) {
	int32_t v = (int32_t)s;
	if (b & 0x20) { c->xer_ca = v < 0; return (uint32_t)(v >> 31); }
	uint32_t n = b & 31;
	c->xer_ca = (v < 0) && n && (s & ((1u << n) - 1));
	return (uint32_t)(v >> n);
}
PPC_INLINE uint32_t ppc_srawi(PPCContext* c, uint32_t s, uint32_t n) {
	int32_t v = (int32_t)s;
	c->xer_ca = (v < 0) && n && (s & ((1u << n) - 1));
	return (uint32_t)(v >> n);
}
PPC_INLINE int32_t ppc_fctiw(double d, uint32_t rn) {
	if (d != d) return INT32_MIN;
	double r;
	switch (rn) { case 0: r = nearbyint(d); break; case 1: r = trunc(d); break; case 2: r = ceil(d); break; default: r = floor(d); }
	if (r >= 2147483647.0) return INT32_MAX;
	if (r <= -2147483648.0) return INT32_MIN;
	return (int32_t)r;
}

/* ---- сервисы рантайма ---- */
void     ppc_call(PPCContext* c, uint8_t* base, uint32_t target);   /* косвенный вызов */
void     ppc_unimpl(PPCContext* c, uint8_t* base, uint32_t pc, uint32_t insn);
void     ppc_trap(PPCContext* c, uint8_t* base, uint32_t pc);
void     ppc_sc(PPCContext* c, uint8_t* base);
void     ppc_rfi(PPCContext* c, uint8_t* base);
uint32_t ppc_mfspr(PPCContext* c, uint32_t spr);
void     ppc_mtspr(PPCContext* c, uint8_t* base, uint32_t spr, uint32_t v);
uint32_t ppc_mftb(PPCContext* c, uint32_t tbr);
void     ppc_mtmsr(PPCContext* c, uint8_t* base, uint32_t v);
void     ppc_mtfsf(PPCContext* c, uint32_t fm, uint32_t v);
void     ppc_dcbz(PPCContext* c, uint8_t* base, uint32_t ea);
/* Квантованные загрузка и запись пары. Почти всегда тип GQR — float: этот путь встраивается, остальные в cpu.c */
/* Медленные пути не получают контекст: иначе локальные регистры (см. ниже) пришлось бы держать в памяти */
typedef struct { double a, b; } PPCPair;
PPCPair  ppc_psq_load_slow(uint8_t* base, uint32_t ea, int w, uint32_t gqr);
void     ppc_psq_store_slow(uint8_t* base, uint32_t ea, double a, double b, int w, uint32_t gqr);
PPC_INLINE void ppc_psq_load(PPCContext* c, uint8_t* base, uint32_t ea, int fd, int w, int i) {
	if (PPC_UNLIKELY((c->gqr[i] & 0x00040000u) || PPC_IS_HW(ea))) { PPCPair v = ppc_psq_load_slow(base, ea, w, c->gqr[i]); c->f[fd] = v.a; c->ps1[fd] = v.b; return; }
	const uint8_t* p = base + (ea & GUEST_MEM_MASK); uint32_t u; float f;
#ifdef PPC_NEON
	if (!w) {
		float64x2_t v = vcvt_f64_f32(vreinterpret_f32_u8(vrev32_u8(vld1_u8(p))));
		vst1q_lane_f64(&c->f[fd], v, 0); vst1q_lane_f64(&c->ps1[fd], v, 1); return;
	}
#endif
	memcpy(&u, p, 4); u = bswap32(u); memcpy(&f, &u, 4); c->f[fd] = f;
	if (w) { c->ps1[fd] = 1.0; return; }
	memcpy(&u, p + 4, 4); u = bswap32(u); memcpy(&f, &u, 4); c->ps1[fd] = f;
}
PPC_INLINE void ppc_psq_store(PPCContext* c, uint8_t* base, uint32_t ea, int fs, int w, int i) {
#ifndef PPC_WATCH
	if (PPC_LIKELY(!(c->gqr[i] & 4u) && !PPC_IS_HW(ea))) {
		uint8_t* p = base + (ea & GUEST_MEM_MASK);
#ifdef PPC_NEON
		if (!w) { vst1_u8(p, vrev32_u8(vreinterpret_u8_f32(vcvt_f32_f64(vcombine_f64(vld1_f64(&c->f[fs]), vld1_f64(&c->ps1[fs])))))); return; }
#endif
		float f = (float)c->f[fs]; uint32_t u;
		memcpy(&u, &f, 4); u = bswap32(u); memcpy(p, &u, 4);
		if (!w) { f = (float)c->ps1[fs]; memcpy(&u, &f, 4); u = bswap32(u); memcpy(p + 4, &u, 4); }
		return;
	}
#endif
	ppc_psq_store_slow(base, ea, c->f[fs], c->ps1[fs], w, c->gqr[i]);
}
/* Обращения относительно r1 (стек), r2 и r13 (глобальные данные): всегда ОЗУ, проверка на железо не нужна */
PPC_INLINE uint32_t R32S(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(0)) return hw_read32(base, a);
	uint32_t v; memcpy(&v, base + (a & GUEST_MEM_MASK), 4); return bswap32(v);
}
PPC_INLINE uint32_t R16S(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(0)) return hw_read16(base, a);
	uint16_t v; memcpy(&v, base + (a & GUEST_MEM_MASK), 2); return bswap16(v);
}
PPC_INLINE uint32_t R8S(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(0)) return hw_read8(base, a);
	return base[a & GUEST_MEM_MASK];
}
PPC_INLINE void W32S(uint8_t* base, uint32_t a, uint32_t v) {
	if (PPC_UNLIKELY(0)) { hw_write32(base, a, v); return; }
	WATCH(a, v, 4);
	v = bswap32(v); memcpy(base + (a & GUEST_MEM_MASK), &v, 4);
}
PPC_INLINE void W16S(uint8_t* base, uint32_t a, uint32_t v) {
	if (PPC_UNLIKELY(0)) { hw_write16(base, a, (uint16_t)v); return; }
	WATCH(a, v, 2);
	uint16_t s = bswap16((uint16_t)v); memcpy(base + (a & GUEST_MEM_MASK), &s, 2);
}
PPC_INLINE void W8S(uint8_t* base, uint32_t a, uint32_t v) {
	if (PPC_UNLIKELY(0)) { hw_write8(base, a, (uint8_t)v); return; }
	WATCH(a, v, 1);
	base[a & GUEST_MEM_MASK] = (uint8_t)v;
}
PPC_INLINE double RF32S(uint8_t* base, uint32_t a) {
	if (PPC_UNLIKELY(0)) { uint32_t u = hw_read32(base, a); float f; memcpy(&f, &u, 4); return (double)f; }
#ifdef PPC_NEON
	uint32x2_t v = vld1_lane_u32((const uint32_t*)(base + (a & GUEST_MEM_MASK)), vdup_n_u32(0), 0);
	return (double)vget_lane_f32(vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_u32(v))), 0);
#else
	uint32_t u; float f; memcpy(&u, base + (a & GUEST_MEM_MASK), 4); u = bswap32(u); memcpy(&f, &u, 4); return (double)f;
#endif
}
PPC_INLINE void WF32S(uint8_t* base, uint32_t a, double d) {
	float f = (float)d; uint32_t u;
#if defined(PPC_NEON) && !defined(PPC_WATCH)
	if (PPC_LIKELY(!0)) {
		vst1_lane_u32((uint32_t*)(base + (a & GUEST_MEM_MASK)), vreinterpret_u32_u8(vrev32_u8(vreinterpret_u8_f32(vset_lane_f32(f, vdup_n_f32(0), 0)))), 0);
		return;
	}
#endif
	memcpy(&u, &f, 4); W32S(base, a, u);
}
PPC_INLINE double RF64S(uint8_t* base, uint32_t a) {
	uint64_t u;
	if (PPC_UNLIKELY(0)) u = ((uint64_t)hw_read32(base, a) << 32) | hw_read32(base, a + 4);
	else { memcpy(&u, base + (a & GUEST_MEM_MASK), 8); u = bswap64(u); }
	return ppc_bits2f(u);
}
PPC_INLINE void WF64S(uint8_t* base, uint32_t a, double d) {
	uint64_t u = ppc_f2bits(d);
	if (PPC_UNLIKELY(0)) { hw_write32(base, a, (uint32_t)(u >> 32)); hw_write32(base, a + 4, (uint32_t)u); return; }
	WATCH(a, (uint32_t)(u >> 32), 4); WATCH(a + 4, (uint32_t)u, 4);
	u = bswap64(u); memcpy(base + (a & GUEST_MEM_MASK), &u, 8);
}
PPC_INLINE void ppc_psq_loadS(PPCContext* c, uint8_t* base, uint32_t ea, int fd, int w, int i) {
	if (PPC_UNLIKELY((c->gqr[i] & 0x00040000u) || 0)) { PPCPair v = ppc_psq_load_slow(base, ea, w, c->gqr[i]); c->f[fd] = v.a; c->ps1[fd] = v.b; return; }
	const uint8_t* p = base + (ea & GUEST_MEM_MASK); uint32_t u; float f;
#ifdef PPC_NEON
	if (!w) {
		float64x2_t v = vcvt_f64_f32(vreinterpret_f32_u8(vrev32_u8(vld1_u8(p))));
		vst1q_lane_f64(&c->f[fd], v, 0); vst1q_lane_f64(&c->ps1[fd], v, 1); return;
	}
#endif
	memcpy(&u, p, 4); u = bswap32(u); memcpy(&f, &u, 4); c->f[fd] = f;
	if (w) { c->ps1[fd] = 1.0; return; }
	memcpy(&u, p + 4, 4); u = bswap32(u); memcpy(&f, &u, 4); c->ps1[fd] = f;
}
PPC_INLINE void ppc_psq_storeS(PPCContext* c, uint8_t* base, uint32_t ea, int fs, int w, int i) {
#ifndef PPC_WATCH
	if (PPC_LIKELY(!(c->gqr[i] & 4u) && !0)) {
		uint8_t* p = base + (ea & GUEST_MEM_MASK);
#ifdef PPC_NEON
		if (!w) { vst1_u8(p, vrev32_u8(vreinterpret_u8_f32(vcvt_f32_f64(vcombine_f64(vld1_f64(&c->f[fs]), vld1_f64(&c->ps1[fs])))))); return; }
#endif
		float f = (float)c->f[fs]; uint32_t u;
		memcpy(&u, &f, 4); u = bswap32(u); memcpy(p, &u, 4);
		if (!w) { f = (float)c->ps1[fs]; memcpy(&u, &f, 4); u = bswap32(u); memcpy(p + 4, &u, 4); }
		return;
	}
#endif
	ppc_psq_store_slow(base, ea, c->f[fs], c->ps1[fs], w, c->gqr[i]);
}
/* То же для регистров в локальных переменных (tools/gcrecomp/regs.py) */
PPC_INLINE PPCPair ppc_psq_loadP(uint8_t* base, uint32_t ea, int w, uint32_t gqr) {
	PPCPair o;
	if (PPC_UNLIKELY((gqr & 0x00040000u) || PPC_IS_HW(ea))) return ppc_psq_load_slow(base, ea, w, gqr);
	const uint8_t* p = base + (ea & GUEST_MEM_MASK); uint32_t u; float f;
#ifdef PPC_NEON
	if (!w) {
		float64x2_t v = vcvt_f64_f32(vreinterpret_f32_u8(vrev32_u8(vld1_u8(p))));
		o.a = vgetq_lane_f64(v, 0); o.b = vgetq_lane_f64(v, 1); return o;
	}
#endif
	memcpy(&u, p, 4); u = bswap32(u); memcpy(&f, &u, 4); o.a = f; o.b = 1.0;
	if (!w) { memcpy(&u, p + 4, 4); u = bswap32(u); memcpy(&f, &u, 4); o.b = f; }
	return o;
}
PPC_INLINE void ppc_psq_storeP(uint8_t* base, uint32_t ea, double a, double b, int w, uint32_t gqr) {
#ifndef PPC_WATCH
	if (PPC_LIKELY(!(gqr & 4u) && !PPC_IS_HW(ea))) {
		uint8_t* p = base + (ea & GUEST_MEM_MASK);
#ifdef PPC_NEON
		if (!w) { vst1_u8(p, vrev32_u8(vreinterpret_u8_f32(vcvt_f32_f64(vsetq_lane_f64(b, vdupq_n_f64(a), 1))))); return; }
#endif
		float f = (float)a; uint32_t u;
		memcpy(&u, &f, 4); u = bswap32(u); memcpy(p, &u, 4);
		if (!w) { f = (float)b; memcpy(&u, &f, 4); u = bswap32(u); memcpy(p + 4, &u, 4); }
		return;
	}
#endif
	ppc_psq_store_slow(base, ea, a, b, w, gqr);
}
PPC_INLINE PPCPair ppc_psq_loadPS(uint8_t* base, uint32_t ea, int w, uint32_t gqr) {
	PPCPair o;
	if (PPC_UNLIKELY((gqr & 0x00040000u) || 0)) return ppc_psq_load_slow(base, ea, w, gqr);
	const uint8_t* p = base + (ea & GUEST_MEM_MASK); uint32_t u; float f;
#ifdef PPC_NEON
	if (!w) {
		float64x2_t v = vcvt_f64_f32(vreinterpret_f32_u8(vrev32_u8(vld1_u8(p))));
		o.a = vgetq_lane_f64(v, 0); o.b = vgetq_lane_f64(v, 1); return o;
	}
#endif
	memcpy(&u, p, 4); u = bswap32(u); memcpy(&f, &u, 4); o.a = f; o.b = 1.0;
	if (!w) { memcpy(&u, p + 4, 4); u = bswap32(u); memcpy(&f, &u, 4); o.b = f; }
	return o;
}
PPC_INLINE void ppc_psq_storePS(uint8_t* base, uint32_t ea, double a, double b, int w, uint32_t gqr) {
#ifndef PPC_WATCH
	if (PPC_LIKELY(!(gqr & 4u) && !0)) {
		uint8_t* p = base + (ea & GUEST_MEM_MASK);
#ifdef PPC_NEON
		if (!w) { vst1_u8(p, vrev32_u8(vreinterpret_u8_f32(vcvt_f32_f64(vsetq_lane_f64(b, vdupq_n_f64(a), 1))))); return; }
#endif
		float f = (float)a; uint32_t u;
		memcpy(&u, &f, 4); u = bswap32(u); memcpy(p, &u, 4);
		if (!w) { f = (float)b; memcpy(&u, &f, 4); u = bswap32(u); memcpy(p + 4, &u, 4); }
		return;
	}
#endif
	ppc_psq_store_slow(base, ea, a, b, w, gqr);
}
void     ppc_lswi(PPCContext* c, uint8_t* base, uint32_t ea, int rd, int n);
void     ppc_stswi(PPCContext* c, uint8_t* base, uint32_t ea, int rs, int n);

/* HLE переключения контекстов (threads.c). В месте вызова OSSaveContext генератор пишет:
 *   { void* jb_ = hle_ctx_prepare(c, base); if (setjmp(*(jmp_buf*)jb_)) c->r[3] = 1;
 *     else { f_OSSaveContext(c, base); hle_ctx_commit(c, base, jb_); } }            */
void* hle_ctx_prepare(PPCContext* c, uint8_t* base);
void  hle_ctx_commit(PPCContext* c, uint8_t* base, void* jb);
void  hle_OSLoadContext(PPCContext* c, uint8_t* base);
void  hle_OSSetCurrentContext(PPCContext* c, uint8_t* base);
void  hle_ThrowRestore(PPCContext* c, uint8_t* base);
void  hle_Reboot(PPCContext* c, uint8_t* base);
void  hle_OSReport(PPCContext* c, uint8_t* base);
void  hle_OSPanic(PPCContext* c, uint8_t* base);
/* -DPPC_SPCHECK: проверка указателя стека после каждой записи r1 (генератор вставляет PPC_SPCHECK) */
void  rt_spcheck_fail(PPCContext* c, uint32_t pc);
extern uint32_t g_prev_sp;
#ifdef PPC_SPCHECK
#define PPC_SPSAVE(c) (g_prev_sp = (c)->r[1])
#define PPC_SPCHECK(c, pc) do { uint32_t sp_ = (c)->r[1]; \
	if (!((sp_ >= 0x80000400u && sp_ < 0x81800000u) || (sp_ >= 0x7E000000u && sp_ < 0x80000000u))) rt_spcheck_fail((c), (pc)); } while (0)
#else
#define PPC_SPSAVE(c) ((void)0)
#define PPC_SPCHECK(c, pc) ((void)0)
#endif
void  rt_probe(PPCContext* c, uint8_t* base, uint32_t pc);   /* отладочные пробы из config "probes" */
extern PPCContext* volatile g_cur_ctx;

/* Точки проверки прерываний на обратных переходах (циклы ожидания VI/DSP). */
extern volatile uint32_t g_irq_pending;
void ppc_service_irq(PPCContext* c, uint8_t* base);
#define PPC_BACKEDGE(c) do { if (PPC_UNLIKELY(g_irq_pending)) ppc_service_irq((c), base); } while (0)

#ifdef __cplusplus
}
#endif
