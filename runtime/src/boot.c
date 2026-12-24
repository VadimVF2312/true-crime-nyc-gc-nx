/* Загрузка: секции DOL в память гостя, FST, «нижняя память» как после apploader IPL. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>

uint8_t*   g_mem;
PPCContext g_ctx;

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static void* load_whole(const char* rel, uint32_t* out_size) {
	void* h = rt_file_open(rel);
	if (!h) { rt_log("не найден %s", rel); return NULL; }
	uint8_t* buf = NULL; uint64_t cap = 0, n = 0;
	for (;;) {
		if (n + 0x10000 > cap) { cap = cap ? cap * 2 : 0x40000; buf = (uint8_t*)realloc(buf, cap); }
		int64_t r = rt_file_read(h, n, buf + n, 0x10000);
		if (r <= 0) break;
		n += (uint64_t)r;
	}
	rt_file_close(h);
	*out_size = (uint32_t)n;
	return buf;
}

static void put32(uint32_t a, uint32_t v) { W32(g_mem, a, v); }

int rt_boot(const char* disc_root) {
	(void)disc_root;
	/* при мягкой перезагрузке RAM не очищается: SDK передаёт через неё параметры (0x812FDFF0, 0x800030E2) */
	if (!g_mem) g_mem = (uint8_t*)calloc(1, GUEST_MEM_SIZE);
	if (!g_mem) { rt_fatal("нет памяти под гостевую RAM"); return -1; }
	memset(&g_ctx, 0, sizeof g_ctx);

	uint32_t sz;
	uint8_t* dol = (uint8_t*)load_whole("sys/main.dol", &sz);
	if (!dol) return -1;
	for (int i = 0; i < 18; i++) {
		uint32_t off = be32(dol + 4 * i), addr = be32(dol + 0x48 + 4 * i), len = be32(dol + 0x90 + 4 * i);
		if (len) memcpy(g_mem + (addr & GUEST_MEM_MASK), dol + off, len);
	}
	uint32_t bss = be32(dol + 0xD8), bss_len = be32(dol + 0xDC), entry = be32(dol + 0xE0);
	(void)bss; (void)bss_len;  /* BSS обнуляет сам __start (__init_data) */
	free(dol);

	/* boot.bin -> 0x80000000 (ID диска и т.п.) */
	uint8_t* boot = (uint8_t*)load_whole("sys/boot.bin", &sz);
	if (boot) { memcpy(g_mem, boot, 0x20); free(boot); }

	/* FST под верхнюю границу арены, как делает apploader */
	uint8_t* fst = (uint8_t*)load_whole("sys/fst.bin", &sz);
	uint32_t fst_addr = 0x81800000u;
	if (fst) {
		fst_addr = (0x81800000u - sz) & ~31u;
		memcpy(g_mem + (fst_addr & GUEST_MEM_MASK), fst, sz);
		free(fst);
		put32(0x80000038, fst_addr);
		put32(0x8000003C, sz);
	}
	uint8_t* bi2 = (uint8_t*)load_whole("sys/bi2.bin", &sz);
	uint32_t bi2_addr = (fst_addr - 0x2000) & ~31u;
	if (bi2) { memcpy(g_mem + (bi2_addr & GUEST_MEM_MASK), bi2, 0x2000); free(bi2); put32(0x800000F4, bi2_addr); }

	put32(0x80000020, 0x0D15EA5E);         /* boot magic */
	put32(0x80000024, 1);
	put32(0x80000028, 0x01800000);         /* физическая память 24 МБ */
	put32(0x8000002C, 0x00000003);         /* розничная консоль */
	put32(0x80000030, 0);                  /* arena lo: определит OSInit */
	put32(0x80000034, bi2_addr);           /* arena hi */
	put32(0x800000CC, 1);                  /* видеорежим PAL (европейский диск) */
	put32(0x800000EC, 0x81800000);         /* debug monitor = нет */
	put32(0x800000F0, 0x01800000);         /* simulated mem size */
	put32(0x800000F8, 162000000);          /* bus clock */
	put32(0x800000FC, 486000000);          /* cpu clock */

	g_ctx.r[1] = 0x816FFFF0;               /* временный стек до __init_registers */
	g_ctx.msr = 0x00002032;                /* FP, IR, DR; EE выключено */
	g_ctx.hid2 = 0xA0000000;               /* PSE + LSQE */
	g_ctx.lr = 0;
	rt_log("DOL загружен, entry=0x%08X, FST=0x%08X", entry, fst_addr);
	(void)entry;
	return 0;
}

extern const uint32_t g_recomp_entry;

/* HLE последнего шага __OSReboot (прыжок в загрузчик, прочитанный с диска в 0x81300000):
 * сброс консоли из игры. Загрузчик не исполняем, а делаем его работу сами в rt_run. */
static jmp_buf s_reboot_jb;
void hle_Reboot(PPCContext* c, uint8_t* base) {
	(void)base;
	rt_log("ПЕРЕЗАГРУЗКА: загрузчик 0x%08X, LR=0x%08X", c->r[3], c->lr);
	if (!rt_on_main_thread()) { rt_fatal("перезагрузка не из основного потока"); return; }
	longjmp(s_reboot_jb, 1);
}

void rt_run(void) {
	if (setjmp(s_reboot_jb)) {
		rt_threads_reset();
		rt_hw_init();                      /* ARAM сохраняется: в ней имя уровня и параметры запуска */
		rt_gx_fifo_reset();
		if (rt_boot(NULL) != 0) { rt_fatal("перезагрузка: не удалось загрузить DOL"); return; }
	}
	rt_log("старт с 0x%08X", g_recomp_entry);
	ppc_call(&g_ctx, g_mem, g_recomp_entry);
	rt_log("точка входа вернула управление (main завершился)");
}
