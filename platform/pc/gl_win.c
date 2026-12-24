/* Контекст OpenGL 4.3 core для ПК: скрытое окно WGL. Готовый кадр читается обратно и уходит в present
 * (окно GDI и снимки TC_DUMP), поэтому отладочная сборка одинаково работает с окном и без него. */
#include "runtime.h"
#if defined(__has_include)
#  if __has_include(<windows.h>)
#    define HAVE_WIN32 1
#  endif
#endif

#ifdef HAVE_WIN32
#include <windows.h>
typedef HGLRC (WINAPI *CreateCtx_t)(HDC, HGLRC, const int*);

int rt_host_gl_create(void) {
	HWND w = CreateWindowA("STATIC", "tc_gl", WS_POPUP, 0, 0, 16, 16, NULL, NULL, GetModuleHandleA(NULL), NULL);
	HDC dc = w ? GetDC(w) : NULL;
	if (!dc) return -1;
	PIXELFORMATDESCRIPTOR p; memset(&p, 0, sizeof p);
	p.nSize = sizeof p; p.nVersion = 1; p.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER; p.cColorBits = 32;
	int f = ChoosePixelFormat(dc, &p);
	if (!f || !SetPixelFormat(dc, f, &p)) return -1;
	HGLRC t = wglCreateContext(dc);
	if (!t || !wglMakeCurrent(dc, t)) return -1;
	CreateCtx_t mk = (CreateCtx_t)(void*)wglGetProcAddress("wglCreateContextAttribsARB");
	if (!mk) return -1;
	int at[] = { 0x2091, 4, 0x2092, 3, 0x9126, 1, 0x2094, getenv("TC_GLDEBUG") ? 1 : 0, 0 };   /* 4.3 core */
	HGLRC c = mk(dc, NULL, at);
	if (!c || !wglMakeCurrent(dc, c)) return -1;
	wglDeleteContext(t);
	return 0;
}
void* rt_host_gl_proc(const char* n) {
	void* p = (void*)wglGetProcAddress(n);
	if (p && p != (void*)1 && p != (void*)2 && p != (void*)3 && p != (void*)-1) return p;
	return (void*)GetProcAddress(GetModuleHandleA("opengl32.dll"), n);
}
#else
int rt_host_gl_create(void) { return -1; }
void* rt_host_gl_proc(const char* n) { (void)n; return NULL; }
#endif
void rt_host_gl_swap(void) {}
int rt_host_gl_window(int* w, int* h) { *w = 1280; *h = 720; return 0; }   /* окна нет: 720p рисуется в текстуру, как на экран Switch */
