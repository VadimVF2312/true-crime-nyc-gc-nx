/* Запуск на ПК: та же рекомпилированная игра, программный рендер в окне, без звука.
 * Нужен, чтобы быстро увидеть, где загрузка упирается в нереализованное железо.
 * Использование: tc_pc.exe [путь_к_disc]   (по умолчанию ../disc) */
#include "runtime.h"
#include "../common/host.h"
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>

void host_fatal_exit(void) {
	fprintf(stdout, "  PC=? LR=0x%08X r1=0x%08X r3=0x%08X\n", g_cur_ctx->lr, g_cur_ctx->r[1], g_cur_ctx->r[3]);
	fflush(stdout);
	exit(2);
}

static void on_signal(int s) {
	fprintf(stdout, "[rt] сигнал %d, LR=0x%08X r1=0x%08X\n", s, g_cur_ctx->lr, g_cur_ctx->r[1]);
	fflush(stdout);
	exit(3);
}

/* Сторожевой поток: тик VI 60 Гц и раз в секунду — снимок LR (последний вызов гостя). */
#include <pthread.h>
#include <time.h>
static void* watchdog(void* arg) {
	(void)arg;
	__declspec(dllimport) unsigned __stdcall timeBeginPeriod(unsigned); timeBeginPeriod(1);   /* иначе тик «железа» 15 мс вместо 1 */
	int frames = 0;
	for (;;) {
		struct timespec ts = {0, 1000000};
		nanosleep(&ts, NULL);
		rt_hw_tick();
		int sec = (int)(rt_host_ticks_ns() / 1000000000ull);
		static int every; if (!every) { const char* e = getenv("TC_WD"); every = e ? atoi(e) : 5; if (every < 1) every = 1; }
		if (sec >= frames + every) {
			frames = sec;
			rt_log("[wd] %ds LR=0x%08X r1=0x%08X r3=0x%08X msr=0x%08X", sec, g_cur_ctx->lr, g_cur_ctx->r[1], g_cur_ctx->r[3], g_cur_ctx->msr);
			rt_hw_stats();
			rt_threads_dump();
		}
	}
	return NULL;
}

/* Снимки кадров: TC_DUMP=N — сохранять каждый N‑й кадр в build/pc/frames/NNNNN.png. */
int png_write_rgba(const char* path, const uint32_t* rgba, int w, int h);
static int s_dump_every;
void win_present(const uint32_t* rgba, int w, int h);
int  win_start(void);
void pc_audio_start(void);
uint16_t win_buttons(uint8_t axes[6]);

/* Сценарий ввода для автопроверок: TC_INPUT="кадр:кнопки,…", кнопки — буквы
 * A B X Y S(start) Z L R u d l r (D‑pad); ^ v < > — левый стик, [ ] — правый стик влево/вправо; «-» — отпустить всё. Пример: "120:A,130:-,300:d,305:-". */
static struct { uint32_t frame; uint16_t btn; uint8_t stick; } s_script[256];
static int s_script_n, s_script_i;
static uint16_t s_script_btn;
static uint8_t s_script_stick;          /* биты: 1 вверх, 2 вниз, 4 влево, 8 вправо, 16/32 камера влево/вправо */
static void script_parse(const char* s) {
	while (*s && s_script_n < 256) {
		uint32_t f = (uint32_t)strtoul(s, (char**)&s, 10);
		uint16_t b = 0;
		uint8_t st = 0;
		if (*s == 0x3A) s++;
		for (; *s && *s != 0x2C; s++) switch (*s) {
			case 0x41: b |= PAD_A; break; case 0x42: b |= PAD_B; break; case 0x58: b |= PAD_X; break; case 0x59: b |= PAD_Y; break;
			case 0x53: b |= PAD_START; break; case 0x5A: b |= PAD_Z; break; case 0x4C: b |= PAD_L; break; case 0x52: b |= PAD_R; break;
			case 0x75: b |= PAD_UP; break; case 0x64: b |= PAD_DOWN; break; case 0x6C: b |= PAD_LEFT; break; case 0x72: b |= PAD_RIGHT; break;
			case '^': st |= 1; break; case 'v': st |= 2; break; case '<': st |= 4; break; case '>': st |= 8; break;
			case '[': st |= 16; break; case ']': st |= 32; break;
			default: break;
		}
		s_script[s_script_n].stick = st;
		s_script[s_script_n].frame = f; s_script[s_script_n].btn = b; s_script_n++;
		if (*s == 0x2C) s++;
	}
}

static void present_dump(const uint32_t* rgba, int w, int h) {
	uint32_t n = rt_gx_frames();
	win_present(rgba, w, h);
	/* TC_AUTO=1: до запуска AX (экран загрузки меню) сами жмём A+Start, дальше кадры TC_INPUT считаются от него */
	static int automode = -1; static uint32_t t0;
	if (automode < 0) automode = getenv("TC_AUTO") != NULL;
	if (automode == 1) {
		unsigned af, av; rt_dsp_stats(&af, &av);
		s_script_btn = n % 60 < 8 ? PAD_A | PAD_START : 0;
		if (af) { automode = 2; t0 = n; s_script_btn = 0; rt_log("AUTO: AX запущен на кадре %u, дальше TC_INPUT", n); }
	}
	if (automode != 1)
		while (s_script_i < s_script_n && s_script[s_script_i].frame + t0 <= n) {
			s_script_stick = s_script[s_script_i].stick;
			s_script_btn = s_script[s_script_i++].btn;
		}
	uint8_t ax[6];
	uint16_t b = win_buttons(ax) | s_script_btn;
	if (s_script_stick & 1) ax[1] = 0x80 + 90;
	if (s_script_stick & 2) ax[1] = 0x80 - 90;
	if (s_script_stick & 4) ax[0] = 0x80 - 90;
	if (s_script_stick & 8) ax[0] = 0x80 + 90;
	if (s_script_stick & 16) ax[2] = 0x80 - 80;
	if (s_script_stick & 32) ax[2] = 0x80 + 80;
	if (s_script_btn & PAD_L) ax[4] = 255;      /* курки аналоговые: игра смотрит на ход, а не на щелчок */
	if (s_script_btn & PAD_R) ax[5] = 255;
	{ static int on = -1; static uint8_t p[6]; if (on < 0) on = getenv("TC_PAD_LOG") != NULL; if (on && memcmp(p, ax, 6)) { memcpy(p, ax, 6); rt_log("pad: кадр %u кнопки %04X оси %02X %02X %02X %02X %02X %02X", n, b, ax[0], ax[1], ax[2], ax[3], ax[4], ax[5]); } }
	rt_pad_set(b, ax);
	if (!s_dump_every || n % (uint32_t)s_dump_every) return;
	char path[256];
	snprintf(path, sizeof path, "build/pc/frames/%05u.png", n);
	png_write_rgba(path, rgba, w, h);
}

uint32_t rt_host_thread_handle(void) { return 0; }
int main(int argc, char** argv) {
	host_set_disc_root(argc > 1 ? argv[1] : "../disc");
	if (getenv("TC_DUMP")) { s_dump_every = atoi(getenv("TC_DUMP")); if (s_dump_every < 1) s_dump_every = 1; }
	if (getenv("TC_INPUT")) script_parse(getenv("TC_INPUT"));
	host_load_settings(getenv("TC_SETTINGS") ? getenv("TC_SETTINGS") : "settings.ini");
	rt_gx_set_present(present_dump);
	win_start();
	if (g_set.sound) pc_audio_start();
	signal(SIGSEGV, on_signal);
	signal(SIGABRT, on_signal);
	pthread_t wd; pthread_create(&wd, NULL, watchdog, NULL);
	rt_dispatch_init();
	rt_hle_install_defaults();
	rt_hw_init();
	rt_memcard_init(getenv("TC_CARD") ? getenv("TC_CARD") : "memcard_a.raw");
	if (rt_disc_init(NULL) != 0) { rt_log("не удалось прочитать FST"); return 1; }
	if (rt_boot(NULL) != 0) return 1;
	rt_run();
	return 0;
}
