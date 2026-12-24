/* Реестр HLE-перехватов по гостевому адресу.
 * Сюда попадут функции Dolphin SDK, которые нельзя исполнять как есть
 * (переключение контекстов потоков OS, ожидание DSP и т.п.).
 * Адреса пока не определены: символов для этой игры нет, их предстоит найти
 * сигнатурами (см. docs/ROADMAP.md, этап 2). */
#include "runtime.h"

typedef struct { uint32_t addr; PPCFunc fn; const char* name; } Hook;
static Hook s_hooks[512];
static int s_n;

void rt_hle_register(uint32_t addr, PPCFunc fn, const char* name) {
	if (s_n < 512) { s_hooks[s_n].addr = addr; s_hooks[s_n].fn = fn; s_hooks[s_n].name = name; s_n++; }
	rt_log("HLE: %s @ 0x%08X", name, addr);
}

PPCFunc rt_hle_lookup(uint32_t addr) {
	for (int i = 0; i < s_n; i++) if (s_hooks[i].addr == addr) return s_hooks[i].fn;
	return NULL;
}

void rt_hle_install_defaults(void) {
	/* TODO(этап 2): OSCreateThread/OSResumeThread/OSSleepThread/OSWakeupThread/
	   OSYieldThread/OSExitThread/OSLoadContext/OSSwitchContext -> потоки хоста. */
}
