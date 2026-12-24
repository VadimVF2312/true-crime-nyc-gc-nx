/* Общая для ПК и Switch реализация лога, времени и файлов (stdio + clock_gettime).
 * На Switch корень диска — sdmc:/switch/tcnyc-gc/disc/ (или romfs:/disc/). */
#include "runtime.h"
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

static char s_root[512] = "disc";
static uint64_t s_t0;
static uint32_t s_dec_base_val;
static uint64_t s_dec_base_tb;

void host_set_disc_root(const char* r) { snprintf(s_root, sizeof s_root, "%s", r); }

/* Лог: на ПК — stdout, на Switch — файл рядом с игрой (открывает main.c). После каждой строки данные
 * сбрасываются на карту, поэтому при вылете в файле остаётся всё до последней строки. */
static FILE* s_logf;
void host_open_log(const char* path) { s_logf = fopen(path, "w"); }
static void log_line(const char* pre, const char* fmt, va_list ap) {
	FILE* f = s_logf ? s_logf : stdout;
	char buf[1200];
	vsnprintf(buf, sizeof buf, fmt, ap);
	if (s_logf) fprintf(f, "%8.3f ", (double)rt_host_ticks_ns() / 1e9);
	fprintf(f, "%s%s\n", pre, buf);
	fflush(f);
	if (s_logf) fsync(fileno(f));
}

void rt_log(const char* fmt, ...) {
	va_list ap; va_start(ap, fmt); log_line("[rt] ", fmt, ap); va_end(ap);
}

void rt_fatal(const char* fmt, ...) {
	va_list ap; va_start(ap, fmt); log_line("[rt] FATAL: ", fmt, ap); va_end(ap);
	host_fatal_exit();
}

uint64_t rt_host_ticks_ns(void) {
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	if (!s_t0) s_t0 = t;
	/* TC_SPEED=N — ускорить время гостя в N раз (быстрые автопроверки) */
	static uint32_t speed;
	if (!speed) { const char* e = getenv("TC_SPEED"); int v = e ? atoi(e) : 1; speed = v < 1 ? 1 : (uint32_t)v; }
	return (t - s_t0) * speed;
}

uint64_t rt_timebase(void) {
	/* 40.5 МГц = 81/2 тика за мкс */
	return rt_host_ticks_ns() * 81ull / 2000ull;
}

uint32_t rt_decrementer(void) { return s_dec_base_val - (uint32_t)(rt_timebase() - s_dec_base_tb); }
void rt_set_decrementer(uint32_t v) { s_dec_base_val = v; s_dec_base_tb = rt_timebase(); }

#ifdef __SWITCH__
/* Приложению доступны ядра 0–2; libnx создаёт потоки на ядре по умолчанию, поэтому разводим сами */
int rt_host_cores(void) { return 3; }
/* 0 — таймер железа, ввод и звук (main.c); 1 — GPU; 2 — игра. Потоки гостя работают строго по очереди. */
void rt_host_thread_role(int role) { int core = role == RT_ROLE_GPU ? 1 : 2; svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core); svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2C); }
void rt_host_worker_start(int idx) { int core = idx % 3; svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core); }
#else
int rt_host_cores(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n < 1 ? 1 : n > 16 ? 16 : (int)n; }
void rt_host_worker_start(int idx) { (void)idx; }
void rt_host_thread_role(int role) { (void)role; }
#endif

void* rt_file_open(const char* rel) {
	char p[1024]; snprintf(p, sizeof p, "%s/%s", s_root, rel);
	return fopen(p, "rb");
}
int64_t rt_file_read(void* h, uint64_t off, void* dst, uint64_t len) {
	FILE* f = (FILE*)h;
	if (fseek(f, (long)off, SEEK_SET) != 0) return -1;
	return (int64_t)fread(dst, 1, len, f);
}
void rt_file_close(void* h) { fclose((FILE*)h); }
