#pragma once
/* Настоящее время в наносекундах (rt_host_ticks_ns идёт быстрее при TC_SPEED). */
#include <stdint.h>
#include <time.h>
static inline uint64_t real_ns(void) {
#ifdef __SWITCH__
	uint64_t t; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));      /* 19,2 МГц; без вызова библиотеки */
	return t * 625 / 12;
#else
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}
