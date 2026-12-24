/* HLE переключения контекстов ОС Dolphin SDK на потоках хоста.
 *
 * На GameCube планировщик (SelectThread) делает:
 *     if (OSSaveContext(&cur->context)) return;   // 1 = нас возобновили
 *     ...
 *     OSLoadContext(&next->context);               // rfi в другой поток, не возвращается
 * В статически рекомпилированном коде «прыгнуть» в чужой стек нельзя, поэтому:
 *   - каждый OSContext гостя, который выполняется, принадлежит потоку хоста;
 *   - в месте вызова OSSaveContext генератор вставляет setjmp (кадр вызывающей
 *     функции жив, пока поток стоит в OSLoadContext), рантайм запоминает снимок PPCContext;
 *   - OSLoadContext(ctx):
 *       * ctx — контекст прерванного кода (выход из обработчика прерывания) -> longjmp в ppc_service_irq;
 *       * ctx сохранён этим же потоком -> восстановить снимок, longjmp (OSSaveContext вернёт 1);
 *       * ctx принадлежит другому потоку -> передать ему «жезл» и уснуть;
 *       * ctx новый (OSCreateThread + OSInitContext) -> создать поток хоста, передать жезл.
 * Одновременно исполняется ровно один поток гостя (GameCube одноядерный).
 */
#include "runtime.h"
#include "hostclock.h"
uint64_t g_guest_idle_ns; static uint64_t s_idle_from; static int s_idle_irq;
/* Чего ждала игра: простой по местам, откуда уснул последний поток (цепочка LR по стеку гостя) */
#define WAITS 32
void rt_vi_wait(int first); void rt_gx_fifo_kick(void);
uint32_t rt_host_thread_handle(void); volatile uint32_t g_active_handle;   /* поток хоста, который сейчас исполняет игру */
static struct { uint32_t lr[5]; uint64_t ns; uint32_t n; } s_wait[WAITS]; static int s_nwait, s_wait_cur = -1;
static void idle_stop(void) {
	if (!s_idle_from) return;
	uint64_t t = real_ns() - s_idle_from; s_idle_from = 0; g_guest_idle_ns += t;
	if (s_wait_cur >= 0) s_wait[s_wait_cur].ns += t;
}
static void wait_key(PPCContext* c) {
	uint32_t k[5] = {0}, sp = c->r[1]; int n = 0;
	for (int i = 0; i < 9 && n < 5; i++) {
		if (sp < 0x7E000000u || sp >= 0x81800000u) break;
		uint32_t up = R32(g_mem, sp); if (up <= sp || up - sp > 0x100000) break;
		if (i >= 1) k[n++] = R32(g_mem, up + 4);
		sp = up;
	}
	int i; for (i = 0; i < s_nwait && memcmp(s_wait[i].lr, k, sizeof k); i++) {}
	if (i == s_nwait) { if (s_nwait == WAITS) { s_wait_cur = -1; return; } s_nwait++; memcpy(s_wait[i].lr, k, sizeof k); s_wait[i].ns = 0; s_wait[i].n = 0; }
	s_wait[i].n++; s_wait_cur = i;
	if (k[0] == 0x8000D064u && (k[1] == 0x8003D194u || k[1] == 0x8003D1BCu)) rt_vi_wait(k[1] == 0x8003D194u);   /* конец кадра */
}
void rt_wait_report(int frames) {
	for (int q = 0; q < 5; q++) {
		int b = -1; for (int i = 0; i < s_nwait; i++) if (s_wait[i].n && (b < 0 || s_wait[i].ns > s_wait[b].ns)) b = i;
		if (b < 0) break;
		rt_log("  ждёт %.1f мс/кадр, %.1f раз: %08X < %08X < %08X < %08X < %08X", s_wait[b].ns * 1e-6 / frames, (double)s_wait[b].n / frames, s_wait[b].lr[0], s_wait[b].lr[1], s_wait[b].lr[2], s_wait[b].lr[3], s_wait[b].lr[4]);
		s_wait[b].n = 0; s_wait[b].ns = 0;
	}
	for (int i = 0; i < s_nwait; i++) s_wait[i].n = 0, s_wait[i].ns = 0;
}
   /* простой игры: от входа SelectThread в ожидание до выбора потока */
#include <pthread.h>
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>

typedef struct HostThread HostThread;

typedef struct CtxRec {
	uint32_t    addr;        /* адрес OSContext в памяти гостя */
	HostThread* owner;
	int         saved;       /* есть действующий setjmp-кадр */
	int         fresh;       /* ещё не запускался */
	jmp_buf     jb;
	PPCContext  snap;
} CtxRec;

typedef struct IrqFrame {
	uint32_t   ctx;
	jmp_buf    jb;
	PPCContext snap;
} IrqFrame;

struct HostThread {
	pthread_t       th;
	pthread_cond_t  cv;
	uint32_t        resume;  /* адрес контекста, который надо возобновить в этом потоке */
	PPCContext      cpu;     /* для потоков, созданных рантаймом */
	PPCContext*     cur;     /* текущий PPCContext потока */
	IrqFrame        irq[4];
	int             irq_depth;
	int             id;
};

#define MAX_CTX 256
static CtxRec          s_recs[MAX_CTX];
static int             s_nrecs;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread HostThread* t_self;
static int             s_next_id;
static uint32_t        s_exit_fn;      /* адрес OSExitThread: LR свежего контекста после OSCreateThread */
#define RESUME_DIE 0xFFFFFFFFu         /* «возобнови» = заверши поток хоста (его гостевой поток пересоздан) */
PPCContext* volatile   g_cur_ctx = &g_ctx;

static HostThread* self_thread(PPCContext* c) {
	if (!t_self) {
		t_self = (HostThread*)calloc(1, sizeof(HostThread));
		pthread_cond_init(&t_self->cv, NULL);
		t_self->th = pthread_self();
		t_self->id = s_next_id++;
		t_self->cur = c;
		g_active_handle = rt_host_thread_handle();
	}
	return t_self;
}

static CtxRec* rec_find(uint32_t addr, int create) {
	for (int i = 0; i < s_nrecs; i++) if (s_recs[i].addr == addr) return &s_recs[i];
	if (!create) return NULL;
	if (s_nrecs == MAX_CTX) { rt_fatal("threads: слишком много контекстов"); return NULL; }
	CtxRec* r = &s_recs[s_nrecs++];
	memset(r, 0, sizeof *r);
	r->addr = addr;
	return r;
}

/* ---------------------------------------------------------------- OSSaveContext (место вызова) */
void* hle_ctx_prepare(PPCContext* c, uint8_t* base) {
	(void)base;
	HostThread* me = self_thread(c);
	pthread_mutex_lock(&s_lock);
	CtxRec* r = rec_find(c->r[3], 1);
	r->owner = me;
	r->saved = 0;
	r->fresh = 0;
	pthread_mutex_unlock(&s_lock);
	return &r->jb;
}

void hle_ctx_commit(PPCContext* c, uint8_t* base, void* jb) {
	(void)base;
	CtxRec* r = (CtxRec*)((char*)jb - offsetof(CtxRec, jb));
	r->snap = *c;
	r->saved = 1;
}

void hle_ctx_invalidate(void* jb) {
	CtxRec* r = (CtxRec*)((char*)jb - offsetof(CtxRec, jb));
	r->saved = 0;
}

/* Отладочная проверка: r1 восстанавливаемого состояния должен указывать в память гостя */
void rt_check_sp(const PPCContext* c, const char* where, uint32_t ctx) {
	uint32_t sp = c->r[1];
	int ok = (sp >= 0x80000400u && sp < 0x81800000u) || (sp >= 0x7E000000u && sp < 0x80000000u);
	if (!ok) {
		static int n;
		if (n++ < 8) rt_log("threads: ПЛОХОЙ r1=0x%08X после «%s» (ctx 0x%08X, LR=0x%08X, srr0=0x%08X)", sp, where, ctx, c->lr, c->srr0);
	}
}

/* ---------------------------------------------------------------- переключение */
static void resume_here(PPCContext* c, uint8_t* base, uint32_t ctx);

/* Передать жезл потоку `to` (возобновить у него ctx) и ждать, пока возобновят нас. */
/* журнал последних передач жезла (для rt_threads_dump) */
static struct { int from, to; uint32_t ctx, lr; } s_hist[8];
static unsigned s_nhist;

static uint32_t hand_off(HostThread* me, HostThread* to, uint32_t ctx) {
	pthread_mutex_lock(&s_lock);
	unsigned h = s_nhist++ & 7;
	s_hist[h].from = me->id; s_hist[h].to = to->id; s_hist[h].ctx = ctx; s_hist[h].lr = me->cur ? me->cur->lr : 0;
	if (to->resume) rt_log("threads: поток %d уже имеет ожидающее возобновление 0x%08X, затираем на 0x%08X", to->id, to->resume, ctx);
	to->resume = ctx;
	pthread_cond_signal(&to->cv);
	while (!me->resume) pthread_cond_wait(&me->cv, &s_lock);
	uint32_t r = me->resume;
	me->resume = 0;
	pthread_mutex_unlock(&s_lock);
	g_active_handle = rt_host_thread_handle();
	return r;
}

static void build_cpu_from_guest(PPCContext* c, uint8_t* base, uint32_t ctx) {
	memset(c, 0, sizeof *c);
	for (int i = 0; i < 32; i++) c->r[i] = R32(base, ctx + 4 * i);
	c->cr = R32(base, ctx + 0x80);
	c->lr = R32(base, ctx + 0x84);
	c->ctr = R32(base, ctx + 0x88);
	uint32_t xer = R32(base, ctx + 0x8C);
	c->xer_so = xer >> 31; c->xer_ov = (xer >> 30) & 1; c->xer_ca = (xer >> 29) & 1;
	for (int i = 0; i < 32; i++) c->f[i] = RF64(base, ctx + 0x90 + 8 * i);
	c->fpscr = R32(base, ctx + 0x194);
	c->srr0 = R32(base, ctx + 0x198);
	c->srr1 = c->msr = R32(base, ctx + 0x19C);
	for (int i = 0; i < 8; i++) c->gqr[i] = R32(base, ctx + 0x1A4 + 4 * i);
	for (int i = 0; i < 32; i++) c->ps1[i] = RF64(base, ctx + 0x1C8 + 8 * i);
	c->hid2 = g_ctx.hid2;
}

/* отладка: контекст и номер гостевого потока, выполняющегося в этом потоке хоста */
PPCContext* rt_self_ctx(int* id) { if (id) *id = t_self ? t_self->id : -1; return t_self && t_self->cur ? t_self->cur : g_cur_ctx; }

static void* thread_main(void* arg) {
	HostThread* me = (HostThread*)arg;
	t_self = me;
	rt_host_thread_role(RT_ROLE_GAME);
	pthread_mutex_lock(&s_lock);
	while (!me->resume) pthread_cond_wait(&me->cv, &s_lock);
	uint32_t ctx = me->resume;
	me->resume = 0;
	pthread_mutex_unlock(&s_lock);
	if (ctx == RESUME_DIE) return NULL;
	g_active_handle = rt_host_thread_handle();
	resume_here(&me->cpu, g_mem, ctx);
	return NULL;
}

/* Возобновить ctx в текущем потоке хоста. Не возвращается. */
static void resume_here(PPCContext* c, uint8_t* base, uint32_t ctx) {
	HostThread* me = self_thread(c);
	CtxRec* r = rec_find(ctx, 0);
	if (r && r->fresh) {
		r->fresh = 0;
		build_cpu_from_guest(c, base, ctx);
		me->cur = c;
		g_cur_ctx = c;
		uint32_t entry = c->srr0, exit_fn = c->lr;
		if (!s_exit_fn) s_exit_fn = exit_fn;
		rt_log("threads: поток %d стартует с 0x%08X (ctx 0x%08X, r1=0x%08X)", me->id, entry, ctx, c->r[1]);
		rt_check_sp(c, "старт потока", ctx);
		c->lr = exit_fn;
		ppc_call(c, base, entry);
		/* функция потока вернулась: как на железе, «возврат» в LR = OSExitThread */
		ppc_call(c, base, exit_fn);
		rt_fatal("threads: поток %d вышел из OSExitThread (0x%08X), OSCurrentContext=0x%08X, OSCurrentThread=0x%08X, Reschedule=%d, irq_depth=%d", me->id, exit_fn, R32(base, 0x800000D4), R32(base, 0x800000E4), (int)R32(base, c->r[13] - 0x5CA0), me->irq_depth);
	}
	if (r && r->saved && r->owner == me) {
		r->saved = 0;
		*c = r->snap;
		me->cur = c;
		g_cur_ctx = c;
		rt_check_sp(c, "снимок OSSaveContext", ctx);
		longjmp(r->jb, 1);
	}
	rt_fatal("threads: нечего возобновлять для ctx 0x%08X в потоке %d", ctx, me->id);
}

/* HLE OSLoadContext(r3 = OSContext*) */
void hle_OSLoadContext(PPCContext* c, uint8_t* base) {
	HostThread* me = self_thread(c);
	uint32_t ctx = c->r[3];
	int irq_ret = me->irq_depth && me->irq[me->irq_depth - 1].ctx == ctx;
	idle_stop();
	if (!irq_ret) s_idle_irq = 0;

	/* 1. возврат из обработчика прерывания в прерванный код этого же потока */
	if (irq_ret) {
		IrqFrame* f = &me->irq[me->irq_depth - 1];
		*c = f->snap;
		rt_check_sp(c, "возврат из прерывания (OSLoadContext)", ctx);
		longjmp(f->jb, 1);
	}

	pthread_mutex_lock(&s_lock);
	CtxRec* r = rec_find(ctx, 1);
	/* Гостевой поток пересоздан по тому же адресу OSThread (OSCreateThread после выхода старого):
	   контекст снова «свежий» — LR указывает на OSExitThread. Старый поток хоста завершаем. */
	if (r->owner && !r->fresh && s_exit_fn && R32(base, ctx + 0x84) == s_exit_fn && R32(base, ctx + 0x198) != 0) {
		HostThread* old = r->owner;
		r->owner = NULL; r->saved = 0;
		if (old != me) { old->resume = RESUME_DIE; pthread_cond_signal(&old->cv); }
	}
	if (!r->owner) {
		/* 4. новый поток (OSCreateThread): контекст в памяти гостя, ещё не исполнялся */
		HostThread* t = (HostThread*)calloc(1, sizeof(HostThread));
		pthread_cond_init(&t->cv, NULL);
		t->id = s_next_id++;
		t->cur = &t->cpu;
		r->owner = t;
		r->fresh = 1;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 8u << 20);
		if (pthread_create(&t->th, &attr, thread_main, t) != 0) rt_fatal("threads: pthread_create");
		pthread_attr_destroy(&attr);
	}
	HostThread* owner = r->owner;
	pthread_mutex_unlock(&s_lock);

	if (owner == me) { resume_here(c, base, ctx); return; }   /* 2. свой сохранённый контекст */

	/* 3. чужой поток: передаём жезл и спим, пока не возобновят один из наших контекстов */
	uint32_t mine = hand_off(me, owner, ctx);
	if (mine == RESUME_DIE) pthread_exit(NULL);
	/* Нас вытеснили внутри обработчика прерывания: возобновление = возврат из прерывания
	   (контекст сохранил вход в исключение, а не OSSaveContext). */
	if (me->irq_depth && me->irq[me->irq_depth - 1].ctx == mine) {
		IrqFrame* f = &me->irq[me->irq_depth - 1];
		*c = f->snap;
		rt_check_sp(c, "возобновление вытесненного в прерывании", mine);
		longjmp(f->jb, 1);
	}
	resume_here(c, base, mine);
}


/* HLE передачи управления в блок catch (Metrowerks C++; в True Crime не используется):
 * r3 = ThrowContext, r4 = r2 функции, r5 = адрес блока catch. Оригинал восстанавливает
 * r13–r31, f14–f31, CR и прыгает на r5, оставляя r1 на глубине throw (кадры снимет сам catch).
 * Функция с catch жива на стеке хоста: находим её PPCCatch и делаем longjmp в неё. */
void hle_ThrowRestore(PPCContext* c, uint8_t* base) {
	uint32_t ctx = c->r[3], target = c->r[5];
	c->r[2] = c->r[4];
	c->cr = R32(base, ctx + 0x280);
	for (int i = 13; i < 32; i++) c->r[i] = R32(base, ctx + 0x234 + 4 * (i - 13));
	for (int i = 14; i < 32; i++) {
		uint32_t d = ctx + 0xE0 + 0x10 * (i - 14);
		ppc_psq_load(c, base, d + 8, i, 0, 0);
		c->f[i] = RF64(base, d);
	}
	c->lr = target;
	c->r[1] = R32(base, ctx + 0x28C);
	c->r[3] = R32(base, R32(base, ctx + 0x284));   /* back-chain кадра = r1 на входе в функцию */
	W32(base, c->r[1], c->r[3]);

	PPCCatch* e = c->eh_top;
	while (e && !(e->sp == c->r[3] && target > e->func && target - e->func < 0x10000)) e = e->prev;
	static int n;
	if (n++ < 40) rt_log("C++: catch 0x%08X (функция 0x%08X, r1=0x%08X)", target, e ? e->func : 0, c->r[1]);
	if (!e) { rt_fatal("C++: нет кадра хоста для catch 0x%08X (sp=0x%08X)", target, c->r[3]); return; }
	c->eh_top = e;
	c->eh_target = target;
	longjmp(e->jb, 1);
}

/* HLE OSSetCurrentContext(r3): та же семантика, что у оригинала,
 * плюс диагностика установки NULL. */
void hle_OSSetCurrentContext(PPCContext* c, uint8_t* base) {
	if (c->lr == 0x80021984u) { rt_gx_fifo_kick(); wait_key(c); s_idle_from = real_ns(); }     /* SelectThread: готовых потоков нет */
	uint32_t ctx = c->r[3];
	if (!ctx) {
		static int n;
		if (n++ < 10) rt_log("OSSetCurrentContext(NULL) из LR=0x%08X r1=0x%08X", c->lr, c->r[1]);
	}
	W32(base, 0x800000D4, ctx);
	W32(base, 0x800000C0, ctx & 0x3FFFFFFF);
	if (ctx) {
		uint32_t srr1 = R32(base, ctx + 0x19C);
		if (R32(base, 0x800000D8) == ctx) { W32(base, ctx + 0x19C, srr1 | 0x2000); c->msr |= 0x2; }
		else { W32(base, ctx + 0x19C, srr1 & ~0x2000u); c->msr = (c->msr & ~0x2000u) | 0x2; }
	}
}

int rt_on_main_thread(void) { return !t_self || t_self->id == 0; }

/* Мягкая перезагрузка гостя: остальные потоки стоят в ожидании жезла — завершаем их. */
void rt_threads_reset(void) {
	pthread_mutex_lock(&s_lock);
	for (int i = 0; i < s_nrecs; i++) {
		HostThread* t = s_recs[i].owner;
		if (t && t != t_self) { t->resume = RESUME_DIE; pthread_cond_signal(&t->cv); }
	}
	memset(s_recs, 0, sizeof s_recs);
	s_nrecs = 0;
	s_nhist = 0;
	if (t_self) { t_self->resume = 0; t_self->irq_depth = 0; t_self->cur = &g_ctx; }
	g_cur_ctx = &g_ctx;
	pthread_mutex_unlock(&s_lock);
}

/* Дамп спящих контекстов с обратной трассировкой по back-chain стека гостя. */
void rt_threads_dump(void) {
	for (unsigned k = s_nhist > 8 ? s_nhist - 8 : 0; k < s_nhist; k++)
		rt_log("[thr] передача #%u: поток %d -> %d (ctx 0x%08X, LR=0x%08X)", k, s_hist[k & 7].from, s_hist[k & 7].to, s_hist[k & 7].ctx, s_hist[k & 7].lr);
	for (int i = 0; i < s_nrecs; i++) {
		CtxRec* r = &s_recs[i];
		char bt[256]; int n = 0;
		bt[0] = 0;
		if (r->saved) {
			uint32_t sp = r->snap.r[1];
			n += snprintf(bt + n, sizeof bt - n, " %08X", r->snap.lr);
			for (int k = 0; k < 10 && sp && n < 230; k++) {
				uint32_t prev = R32(g_mem, sp);
				if (!prev || prev <= sp || prev - sp > 0x100000) break;
				n += snprintf(bt + n, sizeof bt - n, " %08X", R32(g_mem, prev + 4));
				sp = prev;
			}
		}
		rt_log("[thr] ctx 0x%08X поток %d %s%s%s", r->addr, r->owner ? r->owner->id : -1,
		       r->fresh ? "новый" : r->saved ? "спит:" : "работает", bt, "");
	}
}

/* ---------------------------------------------------------------- прерывания */
int  hle_irq_enter(PPCContext* c, uint32_t ctx, void** jb_out) {
	HostThread* me = self_thread(c);
	if (me->irq_depth >= 4) return -1;
	if (s_idle_from) { idle_stop(); s_idle_irq = 1; }   /* обработчик — не простой */
	IrqFrame* f = &me->irq[me->irq_depth++];
	f->ctx = ctx;
	f->snap = *c;
	*jb_out = &f->jb;
	return 0;
}
void hle_irq_leave(PPCContext* c) {
	HostThread* me = self_thread(c);
	if (me->irq_depth > 0) me->irq_depth--;
	if (s_idle_irq && !me->irq_depth) { s_idle_irq = 0; s_idle_from = real_ns(); }
}
int hle_irq_depth(PPCContext* c) { return self_thread(c)->irq_depth; }
