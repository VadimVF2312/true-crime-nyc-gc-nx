/* Точка входа Nintendo Switch (libnx, homebrew .nro).
 * Файлы диска: sdmc:/switch/tcnyc-gc/disc/{sys,files}.
 * Игра исполняется в отдельном потоке с большим стеком и на своём ядре.
 * Главный поток: таймер железа (~1 кГц) и ввод Joy-Con/Pro Controller -> пад GameCube.
 * Рисует поток GPU (gx_fifo.c) через OpenGL; при renderer = software кадр выводит главный поток.
 * Звук: отдельный поток audout (48 кГц, стерео), сэмплы из кольца рантайма (rt_audio_pull).
 * Выход: + и - одновременно. */
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"
#include "../common/host.h"
#include <sys/stat.h>

#define HOME "sdmc:/switch/tcnyc-gc"
#define DISC_ROOT HOME "/disc"
#define FB_W 1280
#define FB_H 720

static Thread s_game;
static volatile bool s_game_done;
static volatile bool s_fatal;

/* последний кадр игры (RGBA), пишет поток игры, читает главный */
static Mutex     s_frame_lock;
static uint32_t* s_frame;
static int       s_frame_w, s_frame_h, s_frame_cap;
static float     s_frame_asp = 4.f / 3.f;
static volatile bool s_frame_new;

static void present(const uint32_t* rgba, int w, int h) {
	mutexLock(&s_frame_lock);
	if (w * h > s_frame_cap) {
		free(s_frame);
		s_frame = (uint32_t*)malloc((size_t)w * h * 4);
		s_frame_cap = s_frame ? w * h : 0;
	}
	if (s_frame) {
		memcpy(s_frame, rgba, (size_t)w * h * 4);
		s_frame_w = w; s_frame_h = h; s_frame_asp = rt_gx_aspect();
		s_frame_new = true;
	}
	mutexUnlock(&s_frame_lock);
}

void host_fatal_exit(void) {
	rt_log("Критическая ошибка. LR=0x%08X r1=0x%08X r3=0x%08X", g_ctx.lr, g_ctx.r[1], g_ctx.r[3]);
	s_fatal = true;
	s_game_done = true;
	threadExit();
}

/* Вылет: записать в журнал место. Адреса — смещения в .elf (aarch64-none-elf-addr2line -e TrueCrimeNYC-GC.elf). */
alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
void __libnx_exception_handler(ThreadExceptionDump* x) {
	MemoryInfo mi = {0}; u32 pi; svcQueryMemory(&mi, &pi, (u64)&__libnx_exception_handler);   /* начало сегмента кода = смещение 0 в .elf */
	u64 b = mi.addr;
	rt_log("ВЫЛЕТ: код 0x%X, PC=+0x%llX LR=+0x%llX SP=0x%llX FAR=0x%llX", x->error_desc, (unsigned long long)(x->pc.x - b), (unsigned long long)(x->lr.x - b), (unsigned long long)x->sp.x, (unsigned long long)x->far.x);
	u64 fp = x->fp.x;
	for (int i = 0; i < 16 && fp && !(fp & 7); i++) { u64* f = (u64*)fp; rt_log("  +0x%llX", (unsigned long long)(f[1] - b)); if (f[0] <= fp) break; fp = f[0]; }
	rt_log("  гость: LR=0x%08X r1=0x%08X r3=0x%08X", g_cur_ctx->lr, g_cur_ctx->r[1], g_cur_ctx->r[3]);
	svcExitProcess();
}

static void game_thread(void* arg) {
	(void)arg;
	rt_run();
	s_game_done = true;
}

/* ---------------------------------------------------------------- звук (audout) */
#define AUD_FRAMES 1024                       /* ≈21 мс на буфер */
#define AUD_NBUF   4
#define AUD_BYTES  ((AUD_FRAMES * 4 + 0xFFF) & ~0xFFF)

static Thread       s_audio;
static volatile bool s_audio_run;
static AudioOutBuffer s_aob[AUD_NBUF];
static void*        s_aud_mem[AUD_NBUF];

static void audio_thread(void* arg) {
	(void)arg;
	for (int i = 0; i < AUD_NBUF; i++) {
		rt_audio_pull((int16_t*)s_aud_mem[i], AUD_FRAMES);
		audoutAppendAudioOutBuffer(&s_aob[i]);
	}
	while (s_audio_run) {
		AudioOutBuffer* done = NULL; u32 n = 0;
		if (R_FAILED(audoutWaitPlayFinish(&done, &n, 100000000ull)) || !done) continue;
		rt_audio_pull((int16_t*)done->buffer, AUD_FRAMES);
		audoutAppendAudioOutBuffer(done);
	}
}

static bool audio_start(void) {
	if (R_FAILED(audoutInitialize())) return false;
	if (R_FAILED(audoutStartAudioOut())) { audoutExit(); return false; }
	for (int i = 0; i < AUD_NBUF; i++) {
		s_aud_mem[i] = aligned_alloc(0x1000, AUD_BYTES);
		memset(s_aud_mem[i], 0, AUD_BYTES);
		s_aob[i].next = NULL;
		s_aob[i].buffer = s_aud_mem[i];
		s_aob[i].buffer_size = AUD_BYTES;
		s_aob[i].data_size = AUD_FRAMES * 4;
		s_aob[i].data_offset = 0;
	}
	s_audio_run = true;
	if (R_FAILED(threadCreate(&s_audio, audio_thread, NULL, NULL, 0x8000, 0x2B, 0))) { s_audio_run = false; return false; }
	threadStart(&s_audio);
	return true;
}

static void audio_stop(void) {
	if (!s_audio_run) return;
	s_audio_run = false;
	threadWaitForExit(&s_audio);
	threadClose(&s_audio);
	audoutStopAudioOut();
	audoutExit();
}

/* масштабирование ближайшим соседом в область 4:3 или 16:9 по центру экрана */
static void blit(uint32_t* dst, u32 stride_px) {
	mutexLock(&s_frame_lock);
	const int out_h = FB_H, out_w = s_frame_asp > 1.5f ? FB_W : FB_H * 4 / 3, x0 = (FB_W - out_w) / 2;
	int w = s_frame_w, h = s_frame_h;
	for (int y = 0; y < out_h; y++) {
		uint32_t* row = dst + (size_t)y * stride_px;
		memset(row, 0, (size_t)x0 * 4);
		memset(row + x0 + out_w, 0, (size_t)(FB_W - x0 - out_w) * 4);
		if (!s_frame || !w) { memset(row + x0, 0, (size_t)out_w * 4); continue; }
		const uint32_t* src = s_frame + (size_t)(y * h / out_h) * w;
		for (int x = 0; x < out_w; x++) row[x0 + x] = src[x * w / out_w];
	}
	s_frame_new = false;
	mutexUnlock(&s_frame_lock);
}

static uint8_t stick_axis(s32 v) {          /* -32768..32767 -> 0..255, центр 0x80 */
	int a = 0x80 + v / 256;
	return (uint8_t)(a < 0 ? 0 : a > 255 ? 255 : a);
}

static void update_pad(PadState* pad) {
	u64 k = padGetButtons(pad);
	uint16_t b = 0;
	if (k & HidNpadButton_A)     b |= PAD_A;
	if (k & HidNpadButton_B)     b |= PAD_B;
	if (k & HidNpadButton_X)     b |= PAD_X;
	if (k & HidNpadButton_Y)     b |= PAD_Y;
	if (k & HidNpadButton_Plus)  b |= PAD_START;
	if (k & HidNpadButton_R)     b |= PAD_Z;
	if (k & HidNpadButton_ZL)    b |= PAD_L;
	if (k & HidNpadButton_ZR)    b |= PAD_R;
	if (k & HidNpadButton_Up)    b |= PAD_UP;
	if (k & HidNpadButton_Down)  b |= PAD_DOWN;
	if (k & HidNpadButton_Left)  b |= PAD_LEFT;
	if (k & HidNpadButton_Right) b |= PAD_RIGHT;
	HidAnalogStickState l = padGetStickPos(pad, 0), r = padGetStickPos(pad, 1);
	uint8_t ax[6] = { stick_axis(l.x), stick_axis(l.y), stick_axis(r.x), stick_axis(r.y),
	                  (uint8_t)((k & HidNpadButton_ZL) ? 0xFF : 0), (uint8_t)((k & HidNpadButton_ZR) ? 0xFF : 0) };
	rt_pad_set(b, ax);
}

/* ---------------------------------------------------------------- профиль игры в журнал
 * Раз в 2 мс останавливаем поток игры на мгновение и смотрим, в какой функции он стоит. */
extern const PPCFuncEntry g_recomp_funcs[]; extern const uint32_t g_recomp_func_count;
extern volatile uint32_t g_active_handle;
uint32_t rt_host_thread_handle(void) { return threadGetCurHandle(); }
static struct { u64 pc; u32 addr; } *s_pfn;
static u32 *s_phit, s_ptotal, s_pother[256]; static u64 s_pbase; static u64 s_potha[256];
static int pfn_cmp(const void* a, const void* b) { u64 x = *(const u64*)a, y = *(const u64*)b; return x < y ? -1 : x > y; }
static void prof_init(void) {
	MemoryInfo mi = {0}; u32 pi; svcQueryMemory(&mi, &pi, (u64)&prof_init); s_pbase = mi.addr;
	s_pfn = malloc(sizeof *s_pfn * g_recomp_func_count); s_phit = calloc(g_recomp_func_count, 4);
	if (!s_pfn || !s_phit) { s_pfn = NULL; return; }
	for (u32 i = 0; i < g_recomp_func_count; i++) { s_pfn[i].pc = (u64)g_recomp_funcs[i].fn; s_pfn[i].addr = g_recomp_funcs[i].addr; }
	qsort(s_pfn, g_recomp_func_count, sizeof *s_pfn, pfn_cmp);
}
static void prof_sample(void) {
	Handle h = g_active_handle; ThreadContext x;
	if (!s_pfn || !h || R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) return;
	Result rc = svcGetThreadContext3(&x, h);
	svcSetThreadActivity(h, ThreadActivity_Runnable);
	if (R_FAILED(rc)) return;
	u64 pc = x.pc.x; u32 lo = 0, hi = g_recomp_func_count; s_ptotal++;
	while (lo < hi) { u32 m = (lo + hi) / 2; if (s_pfn[m].pc <= pc) lo = m + 1; else hi = m; }
	if (lo && lo < g_recomp_func_count) { s_phit[lo - 1]++; return; }
	pc = (pc - s_pbase) & ~0x3Full;                                   /* рантайм, libnx, ядро: смещение в .elf */
	for (int i = 0; i < 256; i++) { if (!s_pother[i]) s_potha[i] = pc; if (s_potha[i] == pc) { s_pother[i]++; return; } }
}
static void prof_report(void) {
	if (!s_pfn || s_ptotal < 100) return;
	for (int row = 0; row < 3; row++) {
		char b[400]; int n = 0;
		for (int k = 0; k < 12; k++) {
			u32 best = 0, bi = 0; int oth = 0;
			for (u32 i = 0; i < g_recomp_func_count; i++) if (s_phit[i] > best) { best = s_phit[i]; bi = i; }
			for (u32 i = 0; i < 256; i++) if (s_pother[i] > best) { best = s_pother[i]; bi = i; oth = 1; }
			if (!best) break;
			n += snprintf(b + n, sizeof b - n, oth ? " +%llX:%.1f" : " %llX:%.1f", (unsigned long long)(oth ? s_potha[bi] : s_pfn[bi].addr), best * 100.0 / s_ptotal);
			if (oth) s_pother[bi] = 0; else s_phit[bi] = 0;
		}
		if (n) rt_log("[проф]%s", b);
	}
	memset(s_phit, 0, g_recomp_func_count * 4); memset(s_pother, 0, sizeof s_pother); s_ptotal = 0;
}

int main(int argc, char** argv) {
	(void)argc; (void)argv;
	mkdir("sdmc:/switch", 0777); mkdir(HOME, 0777);
	host_open_log(HOME "/log.txt");
	{
		u64 total = 0, used = 0; u32 hv = hosversionGet();
		svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
		rt_log("True Crime NYC (GC) сборка " __DATE__ " " __TIME__ ", прошивка %u.%u.%u, режим %s, память %u из %u МБ",
		       HOSVER_MAJOR(hv), HOSVER_MINOR(hv), HOSVER_MICRO(hv),
		       appletGetAppletType() == AppletType_Application ? "приложение" : "апплет", (unsigned)(used >> 20), (unsigned)(total >> 20));
	}
	padConfigureInput(1, HidNpadStyleSet_NpadStandard);
	PadState pad; padInitializeDefault(&pad);
	mutexInit(&s_frame_lock);

	Framebuffer fb; bool fb_on = false;      /* только для программного рендера: окном владеет EGL */

	host_set_disc_root(DISC_ROOT);
	host_load_settings("sdmc:/switch/tcnyc-gc/settings.ini");
	rt_dispatch_init();
	prof_init();
	rt_hle_install_defaults();
	rt_hw_init();
	rt_memcard_init(HOME "/memcard_a.raw");
	rt_gx_set_present(present);
	if (g_set.sound && !audio_start()) rt_log("audio: audout не запустился — без звука");
	bool started = false;
	u64 next_stat = 0;
	if (rt_disc_init(NULL) == 0 && rt_boot(NULL) == 0 &&
	    R_SUCCEEDED(threadCreate(&s_game, game_thread, NULL, NULL, 8 * 1024 * 1024, 0x2C, 2))) {
		threadStart(&s_game);
		started = true;
	}

	u64 next = armGetSystemTick();
	const u64 frame = armNsToTicks(1000000000ull / 60);
	while (appletMainLoop()) {
		padUpdate(&pad);
		u64 held = padGetButtons(&pad);
		if ((held & HidNpadButton_Plus) && (held & HidNpadButton_Minus)) break;
		update_pad(&pad);
		rt_hw_tick();                                  /* декрементер, AI DMA, VI — ~1 кГц */
		u64 now = armGetSystemTick();
		static int tick; if (started && !(++tick & 1)) prof_sample();
		if (now >= next_stat) { static int k; next_stat = now + armNsToTicks(5000000000ull); rt_hw_stats(); if (++k % 3 == 0) prof_report(); }
		if (now >= next) {
			next += frame;
			if (now > next + frame * 4) next = now;    /* не догонять после долгих пауз */
			if (!started || s_fatal) {
				ErrorApplicationConfig ec;
				errorApplicationCreate(&ec, started ? "Игра остановлена из-за ошибки." : "Не найдены файлы игры.",
					started ? "Подробности: sdmc:/switch/tcnyc-gc/log.txt" : "Скопируйте папки sys и files образа GameCube в\nsdmc:/switch/tcnyc-gc/disc/\n\nЖурнал: sdmc:/switch/tcnyc-gc/log.txt");
				errorApplicationShow(&ec);
				break;
			}
			if (s_frame_new) {
				if (!fb_on) { framebufferCreate(&fb, nwindowGetDefault(), FB_W, FB_H, PIXEL_FORMAT_RGBA_8888, 2); framebufferMakeLinear(&fb); fb_on = true; }
				u32 stride;
				uint32_t* px = (uint32_t*)framebufferBegin(&fb, &stride);
				blit(px, stride / 4);
				framebufferEnd(&fb);
			}
		}
		svcSleepThread(1000000);
	}
	rt_memcard_flush();
	audio_stop();
	rt_log("Выход");
	if (fb_on) framebufferClose(&fb);
	/* потоки игры и GPU ещё работают: завершаем процесс целиком, без разрушения контекста GL под ними */
	fflush(NULL); fsdevCommitDevice("sdmc");
	svcExitProcess();
	return 0;
}
