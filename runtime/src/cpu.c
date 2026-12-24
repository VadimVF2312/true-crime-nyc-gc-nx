/* Сервисы CPU для рекомпилированного кода: косвенные вызовы, SPR, paired-single квантование. */
#include "ppc.h"
#include "runtime.h"
#include <stdio.h>
void rt_watch_dump(void);
PPCContext* rt_self_ctx(int* id);
#include <stdlib.h>

extern const PPCFuncEntry g_recomp_funcs[];
extern const uint32_t g_recomp_func_count;

/* Код лежит в двух диапазонах: main.dol (0x80……) и модуль игры, скопированный в окно 0x7F000000. */
static struct { uint32_t lo, hi; PPCFunc* fn; } s_rng[2] = { { 0xFFFFFFFFu, 0, NULL }, { 0xFFFFFFFFu, 0, NULL } };

void rt_dispatch_init(void) {
	for (uint32_t i = 0; i < g_recomp_func_count; i++) {
		const PPCFuncEntry* e = &g_recomp_funcs[i];
		int k = e->addr >= 0x80000000u;
		if (e->addr < s_rng[k].lo) s_rng[k].lo = e->addr;
		if (e->addr + e->size > s_rng[k].hi) s_rng[k].hi = e->addr + e->size;
	}
	for (int k = 0; k < 2; k++) {
		if (!s_rng[k].hi) { s_rng[k].lo = 0; continue; }
		s_rng[k].fn = (PPCFunc*)calloc((s_rng[k].hi - s_rng[k].lo) >> 2, sizeof(PPCFunc));
		rt_log("dispatch: код 0x%08X..0x%08X", s_rng[k].lo, s_rng[k].hi);
	}
	for (uint32_t i = 0; i < g_recomp_func_count; i++) {
		int k = g_recomp_funcs[i].addr >= 0x80000000u;
		s_rng[k].fn[(g_recomp_funcs[i].addr - s_rng[k].lo) >> 2] = g_recomp_funcs[i].fn;
	}
	rt_log("dispatch: %u функций", g_recomp_func_count);
}

void rt_guest_bt(void) {
	PPCContext* c = g_cur_ctx;
	char bt[260]; int n = 0; uint32_t sp = c->r[1];
	bt[0] = 0;
	for (int k = 0; k < 18 && n < 230; k++) {
		uint32_t prev = R32(g_mem, sp);
		if (!prev || prev <= sp || prev - sp > 0x100000) break;
		n += snprintf(bt + n, sizeof bt - n, " %08X", R32(g_mem, prev + 4));
		sp = prev;
	}
	rt_log("  LR=%08X цепочка:%s", c->lr, bt);
	for (int i = 0; i < 32; i += 8)
		rt_log("  r%-2d %08X %08X %08X %08X %08X %08X %08X %08X", i, c->r[i], c->r[i+1], c->r[i+2], c->r[i+3], c->r[i+4], c->r[i+5], c->r[i+6], c->r[i+7]);
}

PPCFunc rt_lookup(uint32_t addr) {
	PPCFunc hook = rt_hle_lookup(addr);
	if (hook) return hook;
	int k = (addr >> 25) != 0x3F;                            /* 0x7E/0x7F — окно виртуальной памяти */
	if (k) { addr |= 0x80000000u; addr &= ~0x40000000u; }   /* код иногда вызывается через зеркало 0x0/0xC */
	if (addr < s_rng[k].lo || addr >= s_rng[k].hi || (addr & 3)) return NULL;
	return s_rng[k].fn[(addr - s_rng[k].lo) >> 2];
}

void ppc_call(PPCContext* c, uint8_t* base, uint32_t target) {
	PPCFunc f = rt_lookup(target);
	if (PPC_UNLIKELY(!f)) {
		{   /* цепочка вызовов гостя по back-chain стека: LR вызывающих функций */
			char bt[200]; int n = 0; uint32_t sp = c->r[1];
			bt[0] = 0;
			for (int k = 0; k < 12 && sp && n < 180; k++) {
				uint32_t prev = R32(base, sp);
				if (!prev || prev <= sp || prev - sp > 0x100000) break;
				n += snprintf(bt + n, sizeof bt - n, " %08X", R32(base, prev + 4));
				sp = prev;
			}
			rt_log("стек:%s", bt);
		}
		rt_fatal("косвенный вызов неизвестного адреса 0x%08X (LR=0x%08X, r3=0x%08X)", target, c->lr, c->r[3]);
		return;
	}
	f(c, base);
}

uint32_t g_prev_sp;
void rt_spcheck_fail(PPCContext* c, uint32_t pc) {
	static int n;
	if (n++ >= 4) return;
	{ int id; rt_self_ctx(&id); rt_log("SPCHECK: в потоке %d", id); }
	rt_log("SPCHECK: r1 было 0x%08X ([r1]=0x%08X [r1+4]=0x%08X)", g_prev_sp, R32(g_mem, g_prev_sp), R32(g_mem, g_prev_sp + 4));
#ifdef PPC_WATCH
	if (n == 1) rt_watch_dump();
#endif
	rt_log("SPCHECK: r1=0x%08X после инструкции 0x%08X (LR=0x%08X r0=0x%08X r3=0x%08X r29=0x%08X r31=0x%08X)",
	       c->r[1], pc, c->lr, c->r[0], c->r[3], c->r[29], c->r[31]);
}

void ppc_unimpl(PPCContext* c, uint8_t* base, uint32_t pc, uint32_t insn) {
	(void)base;
	rt_fatal("неподдержанная инструкция 0x%08X по адресу 0x%08X (LR=0x%08X)", insn, pc, c->lr);
}

void ppc_trap(PPCContext* c, uint8_t* base, uint32_t pc) {
	(void)base;
	rt_log("trap по адресу 0x%08X (LR=0x%08X) — игнорируется", pc, c->lr);
}

void ppc_sc(PPCContext* c, uint8_t* base) { (void)c; (void)base; /* __OSSyncSc / кэш: не требуется */ }

volatile int g_rfi_flag;
void ppc_rfi(PPCContext* c, uint8_t* base) { (void)base; c->msr = c->srr1; g_rfi_flag = 1; }

uint32_t ppc_mfspr(PPCContext* c, uint32_t spr) {
	switch (spr) {
	case 1:   return (c->xer_so << 31) | (c->xer_ov << 30) | (c->xer_ca << 29) | c->xer_bc;
	case 8:   return c->lr;
	case 9:   return c->ctr;
	case 18:  return c->dsisr;
	case 19:  return c->dar;
	case 22:  return rt_decrementer();
	case 26:  return c->srr0;
	case 27:  return c->srr1;
	case 272: case 273: case 274: case 275: return c->sprg[spr - 272];
	case 268: return (uint32_t)rt_timebase();
	case 269: return (uint32_t)(rt_timebase() >> 32);
	case 287: return 0x00083214; /* PVR Gekko */
	case 912: case 913: case 914: case 915: case 916: case 917: case 918: case 919: return c->gqr[spr - 912];
	case 920: return c->hid2;
	case 921: return c->wpar;
	case 922: return c->dmau;
	case 923: return c->dmal;
	case 1008: return c->hid0;
	case 1009: return c->hid1;
	case 1017: return c->l2cr;
	default:  return 0;
	}
}

void ppc_mtspr(PPCContext* c, uint8_t* base, uint32_t spr, uint32_t v) {
	switch (spr) {
	case 1:   c->xer_so = v >> 31; c->xer_ov = (v >> 30) & 1; c->xer_ca = (v >> 29) & 1; c->xer_bc = v & 0x7F; break;
	case 8:   c->lr = v; break;
	case 9:   c->ctr = v; break;
	case 18:  c->dsisr = v; break;
	case 19:  c->dar = v; break;
	case 22:  rt_set_decrementer(v); rt_dec_armed(); break;
	case 26:  c->srr0 = v; break;
	case 27:  c->srr1 = v; break;
	case 272: case 273: case 274: case 275: c->sprg[spr - 272] = v; break;
	case 912: case 913: case 914: case 915: case 916: case 917: case 918: case 919: c->gqr[spr - 912] = v; break;
	case 920: c->hid2 = v; break;
	case 921: c->wpar = v; rt_gx_fifo_set_wpar(v); break;
	case 922: c->dmau = v; break;
	case 923: c->dmal = v; if (v & 2) rt_locked_cache_dma(base, c->dmau, c->dmal); c->dmal &= ~2u; break;
	case 1008: c->hid0 = v; break;
	case 1009: c->hid1 = v; break;
	case 1017: c->l2cr = v & ~1u; break;
	default: break;
	}
}

uint32_t ppc_mftb(PPCContext* c, uint32_t tbr) {
	(void)c;
	uint64_t tb = rt_timebase();
	return tbr == 269 ? (uint32_t)(tb >> 32) : (uint32_t)tb;
}

void ppc_mtmsr(PPCContext* c, uint8_t* base, uint32_t v) {
	uint32_t was = c->msr & 0x8000;
	c->msr = v;
	if (!was && (v & 0x8000) && g_irq_pending) ppc_service_irq(c, base);
}

void ppc_mtfsf(PPCContext* c, uint32_t fm, uint32_t v) {
	uint32_t m = 0;
	for (int i = 0; i < 8; i++) if (fm & (0x80 >> i)) m |= 0xF0000000u >> (4 * i);
	c->fpscr = (v & m) | (c->fpscr & ~m);
}

void ppc_dcbz(PPCContext* c, uint8_t* base, uint32_t ea) {
	(void)c;
	if ((ea >> 28) == 0xE) { rt_locked_cache_zero(ea); return; }
	for (int i = 0; i < 32; i += 4) WATCH(ea + i, 0, 32);
	memset(base + (ea & GUEST_MEM_MASK), 0, 32);
}

/* ---- quantized load/store (GQR) ---- */
static const float s_dequant[64] = {
	1.0f / (1u << 0), 1.0f / (1u << 1), 1.0f / (1u << 2), 1.0f / (1u << 3), 1.0f / (1u << 4), 1.0f / (1u << 5), 1.0f / (1u << 6), 1.0f / (1u << 7),
	1.0f / (1u << 8), 1.0f / (1u << 9), 1.0f / (1u << 10), 1.0f / (1u << 11), 1.0f / (1u << 12), 1.0f / (1u << 13), 1.0f / (1u << 14), 1.0f / (1u << 15),
	1.0f / (1u << 16), 1.0f / (1u << 17), 1.0f / (1u << 18), 1.0f / (1u << 19), 1.0f / (1u << 20), 1.0f / (1u << 21), 1.0f / (1u << 22), 1.0f / (1u << 23),
	1.0f / (1u << 24), 1.0f / (1u << 25), 1.0f / (1u << 26), 1.0f / (1u << 27), 1.0f / (1u << 28), 1.0f / (1u << 29), 1.0f / (1u << 30), 1.0f / (1u << 31),
	(float)(1ull << 32), (float)(1ull << 31), (float)(1ull << 30), (float)(1ull << 29), (float)(1ull << 28), (float)(1ull << 27), (float)(1ull << 26), (float)(1ull << 25),
	(float)(1ull << 24), (float)(1ull << 23), (float)(1ull << 22), (float)(1ull << 21), (float)(1ull << 20), (float)(1ull << 19), (float)(1ull << 18), (float)(1ull << 17),
	(float)(1ull << 16), (float)(1ull << 15), (float)(1ull << 14), (float)(1ull << 13), (float)(1ull << 12), (float)(1ull << 11), (float)(1ull << 10), (float)(1ull << 9),
	(float)(1ull << 8), (float)(1ull << 7), (float)(1ull << 6), (float)(1ull << 5), (float)(1ull << 4), (float)(1ull << 3), (float)(1ull << 2), (float)(1ull << 1),
};

static double psq_ld1(uint8_t* base, uint32_t ea, uint32_t type, uint32_t scale) {
	float s = s_dequant[scale & 63];
	switch (type) {
	case 4: return (double)((float)(uint8_t)R8(base, ea) * s);
	case 5: return (double)((float)(uint16_t)R16(base, ea) * s);
	case 6: return (double)((float)(int8_t)R8(base, ea) * s);
	case 7: return (double)((float)(int16_t)R16(base, ea) * s);
	default: return RF32(base, ea);
	}
}

PPCPair ppc_psq_load_slow(uint8_t* base, uint32_t ea, int w, uint32_t g) {
	PPCPair v;
	uint32_t type = (g >> 16) & 7, scale = (g >> 24) & 63;
	uint32_t sz = (type == 4 || type == 6) ? 1 : (type == 5 || type == 7) ? 2 : 4;
	v.a = psq_ld1(base, ea, type, scale);
	v.b = w ? 1.0 : psq_ld1(base, ea + sz, type, scale);
	return v;
}

static void psq_st1(uint8_t* base, uint32_t ea, double v, uint32_t type, uint32_t scale) {
	/* квантование: умножение на 2^scale (обратная таблица) с насыщением */
	float q = (float)v * s_dequant[(64 - scale) & 63];
	switch (type) {
	case 4: W8(base, ea, q <= 0 ? 0 : q >= 255 ? 255 : (uint8_t)q); break;
	case 5: W16(base, ea, q <= 0 ? 0 : q >= 65535 ? 65535 : (uint16_t)q); break;
	case 6: W8(base, ea, (uint8_t)(q <= -128 ? -128 : q >= 127 ? 127 : (int8_t)q)); break;
	case 7: W16(base, ea, (uint16_t)(q <= -32768 ? -32768 : q >= 32767 ? 32767 : (int16_t)q)); break;
	default: WF32(base, ea, v); break;
	}
}

void ppc_psq_store_slow(uint8_t* base, uint32_t ea, double a, double b, int w, uint32_t g) {
	uint32_t type = g & 7, scale = (g >> 8) & 63;
	uint32_t sz = (type == 4 || type == 6) ? 1 : (type == 5 || type == 7) ? 2 : 4;
	psq_st1(base, ea, a, type, scale);
	if (!w) psq_st1(base, ea + sz, b, type, scale);
}

void ppc_lswi(PPCContext* c, uint8_t* base, uint32_t ea, int rd, int n) {
	int r = rd - 1, i = 0;
	while (n > 0) {
		if (i == 0) { r = (r + 1) & 31; c->r[r] = 0; }
		c->r[r] |= R8(base, ea) << (24 - i);
		i = (i + 8) & 31; ea++; n--;
	}
}

void ppc_stswi(PPCContext* c, uint8_t* base, uint32_t ea, int rs, int n) {
	int r = rs - 1, i = 0;
	while (n > 0) {
		if (i == 0) r = (r + 1) & 31;
		W8(base, ea, (c->r[r] >> (24 - i)) & 0xFF);
		i = (i + 8) & 31; ea++; n--;
	}
}

#ifdef PPC_WATCH
static struct { uint32_t a, v, lr, sp; int id; } s_wring[16]; static unsigned s_wn;
void rt_watch_dump(void) {
	for (unsigned k = s_wn > 16 ? s_wn - 16 : 0; k < s_wn; k++)
		rt_log("  WATCH#%u: 0x%08X = 0x%08X  поток %d LR=0x%08X r1=0x%08X", k, s_wring[k & 15].a, s_wring[k & 15].v, s_wring[k & 15].id, s_wring[k & 15].lr, s_wring[k & 15].sp);
}
void rt_watch_dma(uint32_t addr, uint32_t len, const char* what) {
	uint32_t w = (PPC_WATCH) & GUEST_MEM_MASK & ~3u, a = addr & GUEST_MEM_MASK;
	if (w >= a && w < a + len) {
		unsigned k = s_wn++ & 15;
		s_wring[k].a = addr; s_wring[k].v = len; s_wring[k].lr = 0xD3A00000u; s_wring[k].sp = 0;
		rt_log("WATCH: DMA %s 0x%08X..+0x%X накрывает сторожок", what, addr, len);
	}
}
void ppc_watch_hit(uint32_t a, uint32_t v, int size) {
	{ int id; PPCContext* sc = rt_self_ctx(&id); unsigned k = s_wn++ & 15; s_wring[k].a = a; s_wring[k].v = v; s_wring[k].lr = sc->lr; s_wring[k].sp = sc->r[1]; s_wring[k].id = id; }
	if (getenv("TC_WATCH_QUIET")) return;
	static int n;
	if (n++ < 3000) rt_log("WATCH: запись 0x%08X = 0x%08X (%d) последний вызов LR=0x%08X r1=0x%08X", a, v, size, g_cur_ctx->lr, g_cur_ctx->r[1]);
	if ((a & 0xF0000000u) == 0 && n < 0) {   /* запись через NULL: печатаем цепочку вызовов */
		uint32_t sp = g_cur_ctx->r[1];
		for (int k = 0; k < 14 && sp; k++) {
			uint32_t prev = R32(g_mem, sp);
			if (!prev || prev <= sp || prev - sp > 0x100000) break;
			rt_log("    #%d 0x%08X  (r3=0x%08X r4=0x%08X r5=0x%08X)", k, R32(g_mem, prev + 4), g_cur_ctx->r[3], g_cur_ctx->r[4], g_cur_ctx->r[5]);
			sp = prev;
		}
		n = 1000;
	}
}
#endif
/* Отладочная проба (config "probes"): регистры, первые 40 срабатываний каждой. */
void rt_probe(PPCContext* c, uint8_t* base, uint32_t pc) {
	(void)base;
	static uint32_t pcs[64], cnt[64];
	int k = 0;
	while (k < 64 && pcs[k] && pcs[k] != pc) k++;
	if (k == 64) return;
	pcs[k] = pc;
	if (++cnt[k] > 40) return;
	rt_log("PROBE %08X #%u LR=%08X r3=%08X r4=%08X r5=%08X r6=%08X r9=%08X r31=%08X", pc, cnt[k], c->lr, c->r[3], c->r[4], c->r[5], c->r[6], c->r[9], c->r[31]);
	if (getenv("TC_PROBE_BT")) rt_guest_bt();
}
