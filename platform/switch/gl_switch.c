/* OpenGL 4.3 core на Switch: mesa/nouveau из portlibs через EGL. Вызывается из потока GPU. */
#include <switch.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include "runtime.h"

static EGLDisplay s_dpy; static EGLContext s_ctx; static EGLSurface s_surf;

int rt_host_gl_create(void) {
	s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!s_dpy || !eglInitialize(s_dpy, NULL, NULL)) { rt_log("EGL: инициализация не удалась, 0x%X", eglGetError()); return -1; }
	if (!eglBindAPI(EGL_OPENGL_API)) { rt_log("EGL: нет OpenGL, 0x%X", eglGetError()); goto fail; }
	static const EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
	EGLConfig cfg; EGLint n = 0;
	if (!eglChooseConfig(s_dpy, ca, &cfg, 1, &n) || !n) { rt_log("EGL: нет подходящей конфигурации, 0x%X", eglGetError()); goto fail; }
	s_surf = eglCreateWindowSurface(s_dpy, cfg, nwindowGetDefault(), NULL);
	if (!s_surf) { rt_log("EGL: поверхность не создана, 0x%X", eglGetError()); goto fail; }
	static const EGLint xa[] = { EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR, EGL_CONTEXT_MAJOR_VERSION_KHR, 4, EGL_CONTEXT_MINOR_VERSION_KHR, 3, EGL_NONE };
	s_ctx = eglCreateContext(s_dpy, cfg, EGL_NO_CONTEXT, xa);
	if (!s_ctx) { rt_log("EGL: контекст не создан, 0x%X", eglGetError()); goto fail; }
	if (!eglMakeCurrent(s_dpy, s_surf, s_surf, s_ctx)) { rt_log("EGL: контекст не включился, 0x%X", eglGetError()); goto fail; }
	eglSwapInterval(s_dpy, 1);
	return 0;
fail:
	if (s_ctx) eglDestroyContext(s_dpy, s_ctx);
	if (s_surf) eglDestroySurface(s_dpy, s_surf);
	eglTerminate(s_dpy); s_ctx = NULL; s_surf = NULL;
	return -1;
}
void* rt_host_gl_proc(const char* n) { return (void*)eglGetProcAddress(n); }
void  rt_host_gl_swap(void) { eglSwapBuffers(s_dpy, s_surf); }
int   rt_host_gl_window(int* w, int* h) { *w = 1280; *h = 720; return 1; }
