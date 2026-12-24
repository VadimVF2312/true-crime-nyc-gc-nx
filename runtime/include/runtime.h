/* Внутренний API рантайма (платформонезависимая часть + то, что реализует платформа). */
#pragma once
#include "ppc.h"
#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- лог/ошибки (platform) --- */
void rt_log(const char* fmt, ...);
void rt_fatal(const char* fmt, ...);

/* --- время (platform) --- */
uint64_t rt_host_ticks_ns(void);
uint64_t rt_timebase(void);           /* 40.5 МГц, как у Gekko */
uint32_t rt_decrementer(void);
void     rt_set_decrementer(uint32_t v);

/* --- файлы игры (platform): корень = распакованный диск (папка с sys/ и files/) --- */
void*   rt_file_open(const char* rel_path);
int64_t rt_file_read(void* h, uint64_t off, void* dst, uint64_t len);
void    rt_file_close(void* h);

/* --- запуск --- */
extern uint8_t*   g_mem;
extern PPCContext g_ctx;
int  rt_boot(const char* disc_root);  /* загрузить DOL, FST, low memory */
void rt_run(void);                    /* вызвать точку входа */
void rt_dispatch_init(void);
PPCFunc rt_lookup(uint32_t addr);

/* --- HLE-перехваты по адресу (потоки OS, и т.п.) --- */
void    rt_hle_register(uint32_t addr, PPCFunc fn, const char* name);
PPCFunc rt_hle_lookup(uint32_t addr);
void    rt_hle_install_defaults(void);
void*   hle_ctx_prepare(PPCContext* c, uint8_t* base);
void    hle_ctx_commit(PPCContext* c, uint8_t* base, void* jb);
void    hle_ctx_invalidate(void* jb);

/* --- железо --- */
void rt_hw_init(void);
void rt_hw_tick(void);                /* вызывать ~1000 раз/с из потока платформы */
void rt_dec_armed(void);
void rt_hw_stats(void);
void rt_threads_dump(void);
void rt_threads_reset(void);          /* завершить гостевые потоки перед перезагрузкой */
int  rt_on_main_thread(void);
void rt_gx_fifo_reset(void);
void rt_guest_bt(void);               /* отладка: регистры и цепочка вызовов гостя в лог */
void rt_raise_pi(uint32_t cause);
void rt_gx_fifo_set_wpar(uint32_t v);
void rt_locked_cache_zero(uint32_t ea);
void rt_locked_cache_dma(uint8_t* base, uint32_t dmau, uint32_t dmal);

/* --- GX (gx_fifo.c) --- */
void     rt_gx_fifo_push(const uint8_t* bytes, uint32_t n);
uint16_t rt_pe_read16(uint32_t o);
void     rt_pe_write16(uint32_t o, uint16_t v);
void     rt_gx_stats(uint32_t* draws, uint32_t* verts);
void     rt_clear_pi(uint32_t cause);

/* --- программный рендер GX (gx_raster.c) --- */
typedef struct {
	int width, height;                 /* точное разрешение рендера; 0 — по множителю scale */
	int widescreen, fullscreen, threads, sound;
	int software;                      /* 1 — программный рендер вместо OpenGL */
	float scale;                       /* во сколько раз кадр больше, чем на GameCube (512x480) */
} RtSettings;
extern RtSettings g_set;               /* settings.ini, platform/common/settings.c */
float rt_gx_aspect(void);              /* пропорции кадра, выдаваемого в present: 4:3 или 16:9 */
int  rt_host_cores(void);              /* сколько потоков стоит занимать растеризацией */
void rt_host_worker_start(int idx);    /* вызывается в начале рабочего потока (1..N) */
extern uint32_t g_gx_cp[256], g_gx_bp[256], g_gx_xf[0x1100];
void gx_draw(uint8_t op, const uint8_t* data, uint32_t count, uint32_t vsize);
void gx_bp_written(uint32_t reg, uint32_t val);
/* Кадр готов (копия EFB -> XFB): RGBA8 (байты R,G,B,A), w x h. Платформа рисует/сохраняет его. */
typedef void (*rt_present_fn)(const uint32_t* rgba, int w, int h);
void     rt_gx_set_present(rt_present_fn fn);
void     rt_gx_vi_present(uint32_t xfb, int w, int h);
/* поток GPU (gx_fifo.c -> gx_raster.c / gx_gl.h) */
void     gx_thread_init(void);
void     gx_vi_present(uint32_t xfb, int w, int h);
extern uint32_t g_gx_dirty;
enum { GXD_BP = 1, GXD_CP = 2, GXD_MTX = 4, GXD_NRM = 8, GXD_POST = 16, GXD_LIGHT = 32, GXD_XFREG = 64 };
/* роль потока: на Switch разводит потоки по ядрам */
enum { RT_ROLE_GAME, RT_ROLE_GPU };
void     rt_host_thread_role(int role);
/* OpenGL (platform): контекст 4.3 core в текущем потоке; 0 — успех */
int      rt_host_gl_create(void);
void*    rt_host_gl_proc(const char* name);
void     rt_host_gl_swap(void);
int      rt_host_gl_window(int* w, int* h);   /* 0 — окна нет, кадр отдаётся через present */
uint32_t rt_gx_frames(void);

/* --- ввод (hw.c, SI): платформа сообщает состояние контроллера порта 1 ---
 * buttons — биты PAD: 0x0001 влево, 0x0002 вправо, 0x0004 вниз, 0x0008 вверх, 0x0010 Z, 0x0020 R, 0x0040 L,
 * 0x0100 A, 0x0200 B, 0x0400 X, 0x0800 Y, 0x1000 Start. axes: стик X/Y, C‑стик X/Y (центр 0x80), L, R. */
#define PAD_LEFT 0x0001
#define PAD_RIGHT 0x0002
#define PAD_DOWN 0x0004
#define PAD_UP 0x0008
#define PAD_Z 0x0010
#define PAD_R 0x0020
#define PAD_L 0x0040
#define PAD_A 0x0100
#define PAD_B 0x0200
#define PAD_X 0x0400
#define PAD_Y 0x0800
#define PAD_START 0x1000
void rt_pad_set(uint16_t buttons, const uint8_t axes[6]);

/* --- карта памяти, слот A (memcard.c) --- */
void    rt_memcard_init(const char* path);
int     rt_memcard_present(void);
int     rt_memcard_irq(void);
void    rt_memcard_select(int on);
uint8_t rt_memcard_byte(uint8_t b);
void    rt_memcard_tick(uint64_t now);
void    rt_memcard_flush(void);        /* сбросить изменения в файл (перед выходом) */

/* --- DSP/ARAM --- */
void     rt_dsp_init(void);
uint16_t rt_dsp_read16(uint32_t o);
void     rt_dsp_write16(uint32_t o, uint16_t v);
void     rt_dsp_send_mail(uint32_t mail);
void     rt_dsp_tick(uint64_t now_ns);   /* AI DMA */
uint32_t rt_ai_dsp_rate(void);           /* 32000 или 48000 */
/* Звуковой выход (audio.c): кольцо int16 стерео 48 кГц, порядок L, R. TC_NOAUDIO=1 — выключить. */
void     rt_audio_push_be(const uint8_t* src_be_rl, uint32_t frames, uint32_t rate);
void     rt_audio_pull(int16_t* out_lr, uint32_t frames);
uint32_t rt_audio_buffered(void);
int      rt_audio_peak_reset(void);
void     rt_dsp_stats(unsigned* ax_frames, unsigned* ax_voices);

/* --- диск --- */
int  rt_disc_init(const char* root);
int  rt_disc_read(uint32_t disc_off, void* dst, uint32_t len);   /* чтение по смещению образа через FST */

/* причины прерываний PI (INTSR) */
enum {
	PI_ERROR = 1 << 0, PI_RSW = 1 << 1, PI_DI = 1 << 2, PI_SI = 1 << 3, PI_EXI = 1 << 4,
	PI_AI = 1 << 5, PI_DSP = 1 << 6, PI_MEM = 1 << 7, PI_VI = 1 << 8, PI_PE_TOKEN = 1 << 9,
	PI_PE_FINISH = 1 << 10, PI_CP = 1 << 11, PI_DEBUG = 1 << 12, PI_HSP = 1 << 13,
};

#ifdef __cplusplus
}
#endif
