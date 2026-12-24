/* Окно ПК‑версии (Win32 GDI): показывает последний кадр и читает клавиатуру.
 * Клавиши: стрелки — D‑pad, WASD — стик, Enter — Start, Space/J — A, Backspace/K — B,
 * L — X, I — Y, Q/E — L/R, Z — Z, Esc — выход. Без Win32 (или с TC_NOWINDOW=1) окно не создаётся.
 * Геймпад XInput (Xbox и совместимые; xinput1_4/1_3/9_1_0.dll грузится динамически), первый
 * подключённый: левый стик — стик, правый — C‑стик, крестовина, A/B/X/Y, Start — Start,
 * LT/RT — L/R (аналоговые), RB или LB — Z. Работает и при неактивном окне. */
#if defined(__has_include)
#  if __has_include(<windows.h>)
#    define HAVE_WIN32 1
#  endif
#endif

#include "runtime.h"
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

void win_present(const uint32_t* rgba, int w, int h);
int  win_start(void);
uint16_t win_buttons(uint8_t axes[6]);

#ifdef HAVE_WIN32
#include <windows.h>

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t* s_bgra;
static int s_w, s_h, s_dirty;
static float s_asp = 4.f / 3.f;
static HWND s_hwnd;

void win_present(const uint32_t* rgba, int w, int h) {
	pthread_mutex_lock(&s_mx);
	if (w != s_w || h != s_h) { free(s_bgra); s_bgra = (uint32_t*)malloc((size_t)w * h * 4); s_w = w; s_h = h; }
	for (int i = 0; i < w * h; i++) { uint32_t c = rgba[i]; s_bgra[i] = (c & 0xFF00FF00u) | (c & 255) << 16 | ((c >> 16) & 255); }
	s_dirty = 1; s_asp = rt_gx_aspect();
	pthread_mutex_unlock(&s_mx);
	if (s_hwnd) InvalidateRect(s_hwnd, NULL, FALSE);
}

static LRESULT CALLBACK wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
	switch (msg) {
	case WM_PAINT: {
		PAINTSTRUCT ps; HDC dc = BeginPaint(hw, &ps);
		RECT rc; GetClientRect(hw, &rc);
		pthread_mutex_lock(&s_mx);
		if (s_bgra) {
			BITMAPINFO bi; memset(&bi, 0, sizeof bi);
			bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = s_w; bi.bmiHeader.biHeight = -s_h;
			bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
			/* кадр 4:3 или 16:9 по центру окна, поля чёрные */
			int cw = rc.right, ch = rc.bottom, dw = cw, dh = (int)(cw / s_asp + 0.5f);
			if (dh > ch) { dh = ch; dw = (int)(ch * s_asp + 0.5f); }
			int bx = (cw - dw) / 2, by = (ch - dh) / 2;
			if (bx > 0) { PatBlt(dc, 0, 0, bx, ch, BLACKNESS); PatBlt(dc, bx + dw, 0, cw - bx - dw, ch, BLACKNESS); }
			if (by > 0) { PatBlt(dc, 0, 0, cw, by, BLACKNESS); PatBlt(dc, 0, by + dh, cw, ch - by - dh, BLACKNESS); }
			SetStretchBltMode(dc, HALFTONE);
			StretchDIBits(dc, (cw - dw) / 2, (ch - dh) / 2, dw, dh, 0, 0, s_w, s_h, s_bgra, &bi, DIB_RGB_COLORS, SRCCOPY);
		}
		pthread_mutex_unlock(&s_mx);
		EndPaint(hw, &ps);
		return 0;
	}
	case WM_ERASEBKGND: return 1;
	case WM_KEYDOWN: if (wp == VK_ESCAPE) PostQuitMessage(0); return 0;
	case WM_CLOSE: case WM_DESTROY: PostQuitMessage(0); return 0;
	}
	return DefWindowProcA(hw, msg, wp, lp);
}

static void* win_thread(void* arg) {
	(void)arg;
	WNDCLASSA wc; memset(&wc, 0, sizeof wc);
	wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "SCGCNX";
	wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
	wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
	RegisterClassA(&wc);
	int ww = 1280, wh = 720;
	RECT r = { 0, 0, ww, wh };
	DWORD style = g_set.fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW; int pos = CW_USEDEFAULT;
	if (g_set.fullscreen) { SetProcessDPIAware(); r.right = GetSystemMetrics(SM_CXSCREEN); r.bottom = GetSystemMetrics(SM_CYSCREEN); pos = 0; }
	else AdjustWindowRect(&r, style, FALSE);
	s_hwnd = CreateWindowA("SCGCNX", "True Crime: New York City (GC-NX) (PC debug)", style | WS_VISIBLE,
	                       pos, pos, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
	MSG m;
	while (GetMessageA(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageA(&m); }
	exit(0);
	return NULL;
}

int win_start(void) {
	if (getenv("TC_NOWINDOW")) return 0;
	pthread_t t;
	return pthread_create(&t, NULL, win_thread, NULL) == 0;
}

/* ---------------------------------------------------------------- XInput */
typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XPad;
typedef struct { DWORD dwPacketNumber; XPad Gamepad; } XState;
typedef DWORD (WINAPI *XInputGetState_t)(DWORD, XState*);
static XInputGetState_t s_xget;
static int s_xtried, s_xidx = -1;
static DWORD s_xnext_scan;

static void xinput_load(void) {
	s_xtried = 1;
	const char* dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
	for (int i = 0; i < 3 && !s_xget; i++) {
		HMODULE m = LoadLibraryA(dlls[i]);
		if (m) s_xget = (XInputGetState_t)(void*)GetProcAddress(m, "XInputGetState");
	}
	rt_log("pad: XInput %s", s_xget ? "доступен" : "не найден — только клавиатура");
}

static uint8_t xaxis(SHORT v, int invert) {
	int x = invert ? -(int)v - 1 : v;
	if (x > -7849 && x < 7849) return 0x80;          /* мёртвая зона */
	int a = 0x80 + x / 256;
	return (uint8_t)(a < 1 ? 1 : a > 255 ? 255 : a);
}

/* 1 — геймпад прочитан (кнопки/оси дописаны), 0 — нет геймпада */
static int xinput_read(uint16_t* b, uint8_t axes[6]) {
	if (!s_xtried) xinput_load();
	if (!s_xget) return 0;
	XState st;
	if (s_xidx < 0) {                                /* поиск раз в 2 с: опрос пустых слотов медленный */
		DWORD now = GetTickCount();
		if ((int)(now - s_xnext_scan) < 0) return 0;
		s_xnext_scan = now + 2000;
		for (int i = 0; i < 4; i++) if (s_xget((DWORD)i, &st) == 0) { s_xidx = i; rt_log("pad: геймпад XInput #%d подключён", i); break; }
		if (s_xidx < 0) return 0;
	}
	if (s_xget((DWORD)s_xidx, &st) != 0) { rt_log("pad: геймпад XInput #%d отключён", s_xidx); s_xidx = -1; return 0; }
	WORD w = st.Gamepad.wButtons;
	if (w & 0x0001) *b |= PAD_UP;
	if (w & 0x0002) *b |= PAD_DOWN;
	if (w & 0x0004) *b |= PAD_LEFT;
	if (w & 0x0008) *b |= PAD_RIGHT;
	if (w & 0x0010) *b |= PAD_START;
	if (w & 0x0300) *b |= PAD_Z;                     /* LB или RB */
	if (w & 0x1000) *b |= PAD_A;
	if (w & 0x2000) *b |= PAD_B;
	if (w & 0x4000) *b |= PAD_X;
	if (w & 0x8000) *b |= PAD_Y;
	uint8_t lt = st.Gamepad.bLeftTrigger, rt = st.Gamepad.bRightTrigger;
	if (lt > 0xE0) *b |= PAD_L;                      /* до упора — цифровая кнопка, как у GC */
	if (rt > 0xE0) *b |= PAD_R;
	uint8_t lx = xaxis(st.Gamepad.sThumbLX, 0), ly = xaxis(st.Gamepad.sThumbLY, 0);
	uint8_t cx = xaxis(st.Gamepad.sThumbRX, 0), cy = xaxis(st.Gamepad.sThumbRY, 0);
	if (lx != 0x80) axes[0] = lx;
	if (ly != 0x80) axes[1] = ly;
	if (cx != 0x80) axes[2] = cx;
	if (cy != 0x80) axes[3] = cy;
	if (lt > axes[4]) axes[4] = lt;
	if (rt > axes[5]) axes[5] = rt;
	return 1;
}

static int key(int vk) { return s_hwnd && GetForegroundWindow() == s_hwnd && (GetAsyncKeyState(vk) & 0x8000); }

uint16_t win_buttons(uint8_t axes[6]) {
	uint16_t b = 0;
	if (key(VK_LEFT)) b |= PAD_LEFT;
	if (key(VK_RIGHT)) b |= PAD_RIGHT;
	if (key(VK_UP)) b |= PAD_UP;
	if (key(VK_DOWN)) b |= PAD_DOWN;
	if (key(VK_RETURN)) b |= PAD_START;
	if (key(VK_SPACE) || key('J')) b |= PAD_A;
	if (key(VK_BACK) || key('K')) b |= PAD_B;
	if (key('L')) b |= PAD_X;
	if (key('I')) b |= PAD_Y;
	if (key('Z')) b |= PAD_Z;
	if (key('Q')) b |= PAD_L;
	if (key('E')) b |= PAD_R;
	axes[0] = key('A') ? 0x20 : key('D') ? 0xE0 : 0x80;
	axes[1] = key('S') ? 0x20 : key('W') ? 0xE0 : 0x80;
	axes[2] = 0x80; axes[3] = 0x80;
	axes[4] = key('Q') ? 0xFF : 0; axes[5] = key('E') ? 0xFF : 0;
	xinput_read(&b, axes);
	return b;
}
#else
void win_present(const uint32_t* rgba, int w, int h) { (void)rgba; (void)w; (void)h; }
int  win_start(void) { return 0; }
uint16_t win_buttons(uint8_t axes[6]) { axes[0] = axes[1] = axes[2] = axes[3] = 0x80; axes[4] = axes[5] = 0; return 0; }
#endif
