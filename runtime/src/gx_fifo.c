/* Декодер командного потока GX (write-gather FIFO 0xCC008000 и display lists).
 *
 * Сейчас: разбирает поток без потери синхронизации (размер вершины считается по
 * VCD/VAT), хранит теневые регистры BP/CP/XF и выполняет то, что влияет на ход
 * программы: PE_DONE (0x45) и PE_TOKEN(_INT) (0x47/0x48) -> прерывания PE.
 * Этап 3: отсюда же примитивы и состояние TEV будут уходить в бэкенд deko3d/Vulkan.
 *
 * Регистры PE (0xCC001000, 16 бит): 0x0A INTRCTRL (0 token en, 1 finish en,
 * 2 token status, 3 finish status), 0x0E TOKEN.
 */
#include "runtime.h"
#include "hostclock.h"
#include <string.h>
#include <stdio.h>

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

/* Поток GPU. Гость пишет байты в кольцо (порциями по 32 байта, как gather pipe Gekko), отдельный поток
 * хоста разбирает их и рисует. Порядок и синхронизация — как на железе: игра ждёт PE_DONE/PE_TOKEN. */
#define RING_SIZE (4u << 20)
#define BUF_SIZE  (5u << 20)            /* команда целиком: до 65535 вершин */
static uint8_t* s_ring;
/* поля разных потоков — в разных строках кэша */
static _Alignas(64) uint32_t s_w;       /* сколько записал гость (только его поток) */
static uint32_t s_rc;                   /* последнее увиденное гостем s_r */
static int      s_started;
static _Alignas(64) uint32_t s_wpub;    /* опубликовано */
static _Alignas(64) uint32_t s_r;       /* прочитано */
static _Alignas(64) int s_sleeping;
_Alignas(64) uint64_t g_gx_idle_ns, g_gx_full_ns;   /* GPU ждал игру / игра ждала место в кольце */
static pthread_mutex_t s_fmx = PTHREAD_MUTEX_INITIALIZER, s_pemx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_fcv = PTHREAD_COND_INITIALIZER;
static uint8_t* s_buf;
static uint32_t s_len;
static struct { uint32_t xfb; int w, h; int req; } s_vi;
uint32_t g_gx_dirty = ~0u;              /* GXD_*: что изменилось с последней команды рисования */

uint32_t g_gx_cp[256], g_gx_bp[256], g_gx_xf[0x1100];
#define s_cp g_gx_cp
#define s_bp g_gx_bp
#define s_xf g_gx_xf
static uint16_t s_pe_ctrl, s_pe_token;
static uint32_t s_draws, s_verts;

#define BE16(p) ((uint32_t)(p)[0] << 8 | (p)[1])
#define BE32(p) ((uint32_t)(p)[0] << 24 | (uint32_t)(p)[1] << 16 | (uint32_t)(p)[2] << 8 | (p)[3])

/* ---------------------------------------------------------------- PE */
static void pe_update(void) {
	if ((s_pe_ctrl & 0x1) && (s_pe_ctrl & 0x4)) rt_raise_pi(PI_PE_TOKEN);
	if ((s_pe_ctrl & 0x2) && (s_pe_ctrl & 0x8)) rt_raise_pi(PI_PE_FINISH);
}
static void pe_write_locked(uint32_t o, uint16_t v);
uint16_t rt_pe_read16(uint32_t o) {
	switch (o) {
	case 0x0A: return s_pe_ctrl;
	case 0x0E: return s_pe_token;
	default:   return 0;
	}
}
void rt_pe_write16(uint32_t o, uint16_t v) { pthread_mutex_lock(&s_pemx); pe_write_locked(o, v); pthread_mutex_unlock(&s_pemx); }
static void pe_write_locked(uint32_t o, uint16_t v) {
	if (o == 0x0A) {
		uint16_t ack = v & 0x0C;
		s_pe_ctrl = (uint16_t)((s_pe_ctrl & ~ack & 0x0C) | (v & 0x03));
		extern void rt_clear_pi(uint32_t);
		if (!(s_pe_ctrl & 0x4)) rt_clear_pi(PI_PE_TOKEN);
		if (!(s_pe_ctrl & 0x8)) rt_clear_pi(PI_PE_FINISH);
		pe_update();
	} else if (o == 0x0E) {
		s_pe_token = v;
	}
}

static void bp_write(uint32_t v) {
	uint32_t reg = v >> 24, val = v & 0xFFFFFF;
	/* маска BP (0xFE) применяется к следующей записи */
	if (reg != 0xFE && s_bp[0xFE] != 0xFFFFFF) {
		val = (s_bp[reg] & ~s_bp[0xFE]) | (val & s_bp[0xFE]);
		s_bp[0xFE] = 0xFFFFFF;
	}
	if (s_bp[reg] != val && !(reg >= 0x45 && reg <= 0x54) && !(reg >= 0x60 && reg <= 0x66) && reg < 0xFE) g_gx_dirty |= GXD_BP;
	s_bp[reg] = val;
	if (reg == 0x45 || reg == 0x47 || reg == 0x48) {
	pthread_mutex_lock(&s_pemx);
	switch (reg) {
	case 0x45: /* PE_DONE: кадр/рисование завершены */
		s_pe_ctrl |= 0x8; pe_update(); break;
	case 0x47: s_pe_token = (uint16_t)val; break;
	case 0x48: s_pe_token = (uint16_t)val; s_pe_ctrl |= 0x4; pe_update(); break;
	default: break;
	}
	pthread_mutex_unlock(&s_pemx);
	}
	gx_bp_written(reg, val);
}

/* ---------------------------------------------------------------- размер вершины */
static const uint8_t k_comp[8] = { 1, 1, 2, 2, 4, 4, 4, 4 };
static const uint8_t k_col[8]  = { 2, 3, 4, 2, 3, 4, 4, 4 };
static const uint8_t k_idx[4]  = { 0, 0, 1, 2 };

static uint32_t s_vsz[8];               /* размер вершины по VAT; 0 — пересчитать */
static uint32_t vertex_size(int vat) {
	uint32_t lo = s_cp[0x50], hi = s_cp[0x60];
	uint32_t a = s_cp[0x70 + vat], b = s_cp[0x80 + vat], c = s_cp[0x90 + vat];
	uint32_t sz = 0;
	sz += lo & 1;                                   /* PNMTXIDX */
	for (int i = 0; i < 8; i++) sz += (lo >> (1 + i)) & 1;  /* TEXnMTXIDX */
	uint32_t t;
	/* POS */
	t = (lo >> 9) & 3;
	if (t == 1) sz += (2 + (a & 1)) * k_comp[(a >> 1) & 7]; else sz += k_idx[t];
	/* NRM */
	t = (lo >> 11) & 3;
	if (t) {
		int nbt = (a >> 9) & 1, idx3 = (a >> 31) & 1;
		if (t == 1) sz += (nbt ? 9 : 3) * k_comp[(a >> 10) & 7];
		else sz += k_idx[t] * ((nbt && idx3) ? 3 : 1);
	}
	/* COL0/COL1 */
	t = (lo >> 13) & 3; if (t == 1) sz += k_col[(a >> 14) & 7]; else sz += k_idx[t];
	t = (lo >> 15) & 3; if (t == 1) sz += k_col[(a >> 18) & 7]; else sz += k_idx[t];
	/* TEX0..7: (cnt, fmt) */
	uint32_t tc[8][2] = {
		{ (a >> 21) & 1, (a >> 22) & 7 }, { b & 1, (b >> 1) & 7 }, { (b >> 9) & 1, (b >> 10) & 7 },
		{ (b >> 18) & 1, (b >> 19) & 7 }, { (b >> 27) & 1, (b >> 28) & 7 }, { (c >> 5) & 1, (c >> 6) & 7 },
		{ (c >> 14) & 1, (c >> 15) & 7 }, { (c >> 23) & 1, (c >> 24) & 7 },
	};
	for (int i = 0; i < 8; i++) {
		t = (hi >> (2 * i)) & 3;
		if (t == 1) sz += (1 + tc[i][0]) * k_comp[tc[i][1]]; else sz += k_idx[t];
	}
	return sz;
}

/* ---------------------------------------------------------------- разбор */
static uint32_t run(const uint8_t* p, uint32_t n, uint8_t* mem, int depth);

static inline void xf_set(uint32_t a, uint32_t v) {
	if (s_xf[a] == v) return;
	s_xf[a] = v;
	g_gx_dirty |= a < 0x400 ? GXD_MTX : a < 0x500 ? GXD_NRM : a < 0x600 ? GXD_POST : a < 0x1000 ? GXD_LIGHT : GXD_XFREG;
}

/* Возвращает длину команды или 0, если данных пока не хватает. */
static uint32_t cmd(const uint8_t* p, uint32_t n, uint8_t* mem, int depth) {
	uint8_t op = p[0];
	switch (op) {
	case 0x00: return 1;                                  /* NOP */
	case 0x48: return 1;                                  /* invalidate vertex cache */
	case 0x08:                                            /* CP */
		if (n < 6) return 0;
		{ uint32_t v = BE32(p + 2); if (s_cp[p[1]] != v) { s_cp[p[1]] = v; g_gx_dirty |= GXD_CP; if (p[1] >= 0x50 && p[1] < 0xA0) memset(s_vsz, 0, sizeof s_vsz); } }
		return 6;
	case 0x10: {                                          /* XF: count-1, addr, data */
		if (n < 5) return 0;
		uint32_t cnt = (BE16(p + 1) & 0xF) + 1, addr = BE16(p + 3);
		if (n < 5 + 4 * cnt) return 0;
		for (uint32_t i = 0; i < cnt; i++) if (addr + i < 0x1100) xf_set(addr + i, BE32(p + 5 + 4 * i));
		return 5 + 4 * cnt;
	}
	case 0x20: case 0x28: case 0x30: case 0x38: {        /* индексная загрузка XF из массивов 12..15 */
		if (n < 5) return 0;
		uint32_t v = BE32(p + 1), arr = 12 + ((op - 0x20) >> 3);
		uint32_t idx = v >> 16, cnt = ((v >> 12) & 0xF) + 1, addr = v & 0xFFF;
		uint32_t src = (s_cp[0xA0 + arr] & GUEST_MEM_MASK) + idx * s_cp[0xB0 + arr];
		for (uint32_t i = 0; i < cnt && addr + i < 0x1100; i++) xf_set(addr + i, BE32(mem + ((src + 4 * i) & GUEST_MEM_MASK)));
		return 5;
	}
	case 0x40: {                                          /* CALL_DL */
		if (n < 9) return 0;
		uint32_t addr = BE32(p + 1) & GUEST_MEM_MASK, size = BE32(p + 5);
		if (depth < 4 && size < GUEST_MEM_SIZE && addr + size <= GUEST_MEM_SIZE) run(mem + addr, size, mem, depth + 1);
		return 9;
	}
	case 0x61:                                            /* BP */
		if (n < 5) return 0;
		bp_write(BE32(p + 1));
		return 5;
	default:
		if (op >= 0x80 && op < 0xC0) {                    /* примитив */
			if (n < 3) return 0;
			uint32_t count = BE16(p + 1);
			uint32_t vs = s_vsz[op & 7]; if (!vs) vs = s_vsz[op & 7] = vertex_size(op & 7);
			uint32_t total = 3 + count * vs;
			if (n < total) return 0;
			s_draws++; s_verts += count;
			gx_draw(op, p + 3, count, vs);
			return total;
		}
		{ static int warned; if (warned++ < 8) rt_log("GX: неизвестная команда 0x%02X", op); }
		return 1;                                         /* пропускаем байт */
	}
}

static uint32_t run(const uint8_t* p, uint32_t n, uint8_t* mem, int depth) {
	uint32_t i = 0;
	while (i < n) {
		uint32_t k = cmd(p + i, n - i, mem, depth);
		if (!k) break;
		i += k;
	}
	return i;
}

static void wake(void) {
	if (__atomic_load_n(&s_sleeping, __ATOMIC_SEQ_CST)) { pthread_mutex_lock(&s_fmx); pthread_cond_signal(&s_fcv); pthread_mutex_unlock(&s_fmx); }
}

static void* gpu_thread(void* arg) {
	(void)arg;
	rt_host_thread_role(RT_ROLE_GPU);
	gx_thread_init();
	uint32_t r = s_r;
	for (;;) {
		if (__atomic_load_n(&s_vi.req, __ATOMIC_ACQUIRE)) {
			uint32_t x = s_vi.xfb; int w = s_vi.w, h = s_vi.h;
			__atomic_store_n(&s_vi.req, 0, __ATOMIC_RELEASE);
			gx_vi_present(x, w, h);
		}
		uint32_t w = __atomic_load_n(&s_wpub, __ATOMIC_SEQ_CST);
		if (w == r) {
			uint64_t t0 = real_ns();
			pthread_mutex_lock(&s_fmx);
			__atomic_store_n(&s_sleeping, 1, __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&s_wpub, __ATOMIC_SEQ_CST) == r && !__atomic_load_n(&s_vi.req, __ATOMIC_ACQUIRE)) {
				struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000) { ts.tv_nsec -= 1000000000; ts.tv_sec++; }
				pthread_cond_timedwait(&s_fcv, &s_fmx, &ts);
			}
			__atomic_store_n(&s_sleeping, 0, __ATOMIC_SEQ_CST);
			pthread_mutex_unlock(&s_fmx);
			g_gx_idle_ns += real_ns() - t0;
			continue;
		}
		uint32_t n = w - r, o = r & (RING_SIZE - 1);
		if (n > RING_SIZE - o) n = RING_SIZE - o;
		if (n > 65536) n = 65536;
		if (s_len + n > BUF_SIZE) { rt_log("GX: команда длиннее буфера, сброс"); s_len = 0; }
		memcpy(s_buf + s_len, s_ring + o, n);
		s_len += n; r += n;
		uint32_t used = run(s_buf, s_len, g_mem, 0);
		if (used) { memmove(s_buf, s_buf + used, s_len - used); s_len -= used; }
		__atomic_store_n(&s_r, r, __ATOMIC_RELEASE);     /* после разбора: s_r == s_wpub значит «GPU свободен» */
	}
	return NULL;
}

static void gpu_start(void) {
	s_started = 1;
	s_ring = (uint8_t*)malloc(RING_SIZE); s_buf = (uint8_t*)malloc(BUF_SIZE);
	pthread_t t; pthread_attr_t a;
	pthread_attr_init(&a); pthread_attr_setstacksize(&a, 4u << 20);
	if (!s_ring || !s_buf || pthread_create(&t, &a, gpu_thread, NULL)) rt_fatal("GX: не создаётся поток GPU");
	pthread_attr_destroy(&a);
}

/* Поток GPU будим не на каждые 32 байта (на Switch это вызов ядра), а раз в 8 КБ, на конец кадра (PE)
 * и когда игра засыпает. Пропущенная побудка не страшна: поток GPU сам просыпается через 2 мс. */
#define WAKE_STEP 8192u
static uint32_t s_woken; uint32_t g_gx_wakes;
void rt_gx_fifo_kick(void) { if (s_started && s_woken != s_w) { s_woken = s_w; g_gx_wakes++; wake(); } }

static inline __attribute__((always_inline)) void fifo_publish(uint32_t w, uint32_t nw) {
#ifdef TC_FIFO_DUMP
	{ static FILE* fd; if (!fd) fd = fopen("fifo.txt", "wb"); static int k; if (k++ < 60000) { fprintf(fd, "%08X ", g_cur_ctx->lr); for (uint32_t i = w; i != nw; i++) fprintf(fd, "%02X", s_ring[i & (RING_SIZE - 1)]); fputc(10, fd); if (k == 3000 || k == 60000) fflush(fd); } }
#endif
	s_w = nw;
	if ((nw ^ w) & ~31u) {
		__atomic_store_n(&s_wpub, nw & ~31u, __ATOMIC_RELEASE);
		if (PPC_UNLIKELY(nw - s_woken >= WAKE_STEP)) rt_gx_fifo_kick();
	}
}
void rt_gx_fifo_push(const uint8_t* bytes, uint32_t n);
void rt_gx_fifo_w32(uint32_t be) {
	uint32_t w = s_w, nw = w + 4, o = w & (RING_SIZE - 1);
	if (PPC_UNLIKELY(!s_started || nw - s_rc > RING_SIZE - 64 || o > RING_SIZE - 4)) { rt_gx_fifo_push((const uint8_t*)&be, 4); return; }
	memcpy(s_ring + o, &be, 4);
	fifo_publish(w, nw);
}
void rt_gx_fifo_push(const uint8_t* bytes, uint32_t n) {
	if (PPC_UNLIKELY(!s_started)) gpu_start();
	uint32_t w = s_w, nw = w + n;
	if (PPC_UNLIKELY(nw - s_rc > RING_SIZE - 64)) {
		s_rc = __atomic_load_n(&s_r, __ATOMIC_ACQUIRE);
		if (nw - s_rc > RING_SIZE - 64) {
			uint64_t t0 = real_ns(); wake();
			while (nw - (s_rc = __atomic_load_n(&s_r, __ATOMIC_ACQUIRE)) > RING_SIZE - 64) { struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); }
			g_gx_full_ns += real_ns() - t0;
		}
	}
	uint32_t o = w & (RING_SIZE - 1);
	if (PPC_LIKELY(n == 4 && o <= RING_SIZE - 4)) memcpy(s_ring + o, bytes, 4);
	else for (uint32_t i = 0; i < n; i++) s_ring[(w + i) & (RING_SIZE - 1)] = bytes[i];
	fifo_publish(w, nw);
}

/* VI: показать XFB. Выполняет поток GPU, у него контекст GL и список копий кадра. */
void rt_gx_vi_present(uint32_t xfb, int w, int h) {
	if (!s_started || __atomic_load_n(&s_vi.req, __ATOMIC_ACQUIRE)) return;
	s_vi.xfb = xfb; s_vi.w = w; s_vi.h = h;
	__atomic_store_n(&s_vi.req, 1, __ATOMIC_RELEASE);
	wake();
}

void rt_gx_stats(uint32_t* draws, uint32_t* verts) { *draws = s_draws; *verts = s_verts; }

/* мягкая перезагрузка: дождаться потока GPU и выбросить недочитанное */
void rt_gx_fifo_reset(void) {
	if (s_started) {
		while (__atomic_load_n(&s_r, __ATOMIC_ACQUIRE) != __atomic_load_n(&s_wpub, __ATOMIC_ACQUIRE)) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
		while (s_w & 31) { uint8_t z = 0; rt_gx_fifo_push(&z, 1); }
	}
	s_pe_ctrl = s_pe_token = 0;
}
