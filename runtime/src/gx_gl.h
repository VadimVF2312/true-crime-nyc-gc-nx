/* Рендер GX на OpenGL 4.3 core. Подключается из gx_raster.c: разбор регистров, декодер текстур и TLUT общие
 * с программным рендером, который остаётся эталоном для сверки (TC_SOFT=1).
 *
 * Вершины разбираются на процессоре (формат зависит от VCD/VAT), а матрицы, свет, texgen и TEV исполняют
 * шейдеры, собранные под состояние GX. Подряд идущие команды с одним состоянием сливаются в одну отрисовку.
 * EFB — буфер кадра (RGBA8 + Z24), строка 0 — верх экрана, поэтому переворотов нет до вывода в окно.
 * Копии EFB живут только на видеокарте: в память игры они не пишутся, свежесть проверяется хэшем этой памяти.
 * Не реализовано: косвенные текстуры и z-текстуры (в журнале будет строка, если игра их включит). */
#include <glad/glad.h>
#include <stdio.h>
#include <stdarg.h>

#define GLF(X) \
	X(PFNGLGETSTRINGPROC, GetString) X(PFNGLGETERRORPROC, GetError) X(PFNGLENABLEPROC, Enable) X(PFNGLDISABLEPROC, Disable) \
	X(PFNGLVIEWPORTPROC, Viewport) X(PFNGLSCISSORPROC, Scissor) X(PFNGLCLEARPROC, Clear) X(PFNGLCLEARCOLORPROC, ClearColor) X(PFNGLCLEARDEPTHPROC, ClearDepth) \
	X(PFNGLCOLORMASKPROC, ColorMask) X(PFNGLDEPTHMASKPROC, DepthMask) X(PFNGLDEPTHFUNCPROC, DepthFunc) X(PFNGLCULLFACEPROC, CullFace) X(PFNGLFRONTFACEPROC, FrontFace) \
	X(PFNGLBLENDFUNCSEPARATEPROC, BlendFuncSeparate) X(PFNGLBLENDEQUATIONPROC, BlendEquation) \
	X(PFNGLGENTEXTURESPROC, GenTextures) X(PFNGLDELETETEXTURESPROC, DeleteTextures) X(PFNGLBINDTEXTUREPROC, BindTexture) X(PFNGLACTIVETEXTUREPROC, ActiveTexture) \
	X(PFNGLTEXIMAGE2DPROC, TexImage2D) X(PFNGLCOMPRESSEDTEXIMAGE2DPROC, CompressedTexImage2D) X(PFNGLTEXPARAMETERIPROC, TexParameteri) X(PFNGLPIXELSTOREIPROC, PixelStorei) \
	X(PFNGLREADPIXELSPROC, ReadPixels) X(PFNGLDRAWARRAYSPROC, DrawArrays) X(PFNGLDRAWELEMENTSPROC, DrawElements) \
	X(PFNGLGENSAMPLERSPROC, GenSamplers) X(PFNGLBINDSAMPLERPROC, BindSampler) X(PFNGLSAMPLERPARAMETERIPROC, SamplerParameteri) X(PFNGLSAMPLERPARAMETERFPROC, SamplerParameterf) \
	X(PFNGLGENBUFFERSPROC, GenBuffers) X(PFNGLBINDBUFFERPROC, BindBuffer) X(PFNGLBUFFERDATAPROC, BufferData) X(PFNGLBINDBUFFERRANGEPROC, BindBufferRange) \
	X(PFNGLMAPBUFFERRANGEPROC, MapBufferRange) X(PFNGLUNMAPBUFFERPROC, UnmapBuffer) X(PFNGLFENCESYNCPROC, FenceSync) X(PFNGLCLIENTWAITSYNCPROC, ClientWaitSync) X(PFNGLDELETESYNCPROC, DeleteSync) \
	X(PFNGLGENVERTEXARRAYSPROC, GenVertexArrays) X(PFNGLBINDVERTEXARRAYPROC, BindVertexArray) X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray) \
	X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, DisableVertexAttribArray) X(PFNGLVERTEXATTRIBFORMATPROC, VertexAttribFormat) X(PFNGLVERTEXATTRIBIFORMATPROC, VertexAttribIFormat) \
	X(PFNGLVERTEXATTRIBBINDINGPROC, VertexAttribBinding) X(PFNGLBINDVERTEXBUFFERPROC, BindVertexBuffer) \
	X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer) X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D) \
	X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus) \
	X(PFNGLCREATESHADERPROGRAMVPROC, CreateShaderProgramv) X(PFNGLGETPROGRAMIVPROC, GetProgramiv) X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog) \
	X(PFNGLGENPROGRAMPIPELINESPROC, GenProgramPipelines) X(PFNGLBINDPROGRAMPIPELINEPROC, BindProgramPipeline) X(PFNGLUSEPROGRAMSTAGESPROC, UseProgramStages) \
	X(PFNGLPROGRAMUNIFORM4FPROC, ProgramUniform4f) X(PFNGLPROGRAMUNIFORM4IPROC, ProgramUniform4i)

#define X(T, n) T n;
static struct { GLF(X) } gl;
#undef X

#define GL_DXT1A 0x83F1
#define UBO_ALIGN 256

/* ================================================================== очередь отрисовок */
enum { UB_MTX, UB_NRM, UB_POST, UB_LIGHT, UB_REG, UB_FS, UB_N };

typedef struct {
	GLuint vs, fs, tex[8], smp[8];
	uint32_t ub[UB_N];
	uint32_t bm, zm, dsta; uint8_t cull, ccw, has_alpha, stride, prim;
	int sx, sy, sw, sh;
	uint32_t voff, first, count;      /* voff — начало участка с одним шагом вершины */
} Batch_;

static uint8_t *q_v, *q_u; static uint32_t* q_i; static Batch_* q_b;
static uint32_t q_vn, q_un, q_in, q_bn;
#define QV_MAX (12u << 20)
#define QU_MAX (6u << 20)
#define QI_MAX (1u << 20)
#define QB_MAX 8192
static int g_open;                    /* последняя отрисовка очереди ещё принимает вершины */
static uint32_t g_segoff, g_segstride;
static int g_nt;                      /* координат текстур в вершине */

static GLuint g_vao, g_vaoe, g_vbo, g_ibo, g_ubo, g_pipe, g_fbo, g_fbo2, g_col, g_dep;
static int g_ww, g_wh, g_window;
static uint32_t st_batches, st_flush, st_prog, st_tex, st_texb, st_verts;

static void gl_flush(void);

/* ================================================================== шейдеры */
typedef struct { char* p; size_t n, cap; } Str;
static void sadd(Str* s, const char* f, ...) {
	va_list a; va_start(a, f); int k = vsnprintf(s->p + s->n, s->cap - s->n, f, a); va_end(a);
	if (k > 0) s->n += (size_t)k < s->cap - s->n ? (size_t)k : s->cap - s->n - 1;
}

/* реальное время, без ускорения TC_SPEED */
#include <time.h>
#include "hostclock.h"
extern uint64_t g_gx_idle_ns, g_gx_full_ns;
static uint64_t s_pf_swap, s_pf_up, s_pf_wait;
extern uint64_t g_guest_idle_ns;   /* threads.c: сколько игра ничего не считала */
static GLuint compile(GLenum type, const char* src) {
	GLuint p = gl.CreateShaderProgramv(type, 1, &src);
	GLint ok = 0; if (p) gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		static int n; char lg[900] = ""; if (p) gl.GetProgramInfoLog(p, sizeof lg, NULL, lg);
		if (n++ < 4) { rt_log("GL: шейдер не собрался: %s", lg); for (const char* q = src; *q;) { size_t k = strcspn(q, "\n"); rt_log("| %.*s", (int)(k > 300 ? 300 : k), q); q += k + (q[k] == '\n'); } }
	}
	return p;
}

/* --- вершинный */
typedef struct { uint8_t nch, ntg, dual; uint32_t cc[2], ac[2], tg[8], pt[8]; } VKey;
typedef struct { uint8_t nst, ntc, nch, afn, dsta, dual, fog, pers; uint32_t cenv[16], aenv[16]; uint16_t tref[16]; uint8_t swp[8]; } FKey;
#define PROG_MAX 2048
static struct { VKey k; GLuint p; } g_vsv[PROG_MAX]; static int g_nvs;
static struct { FKey k; GLuint p; } g_fsv[PROG_MAX]; static int g_nfs;
static int16_t g_vsh[4096], g_fsh[4096];     /* хэш -> номер + 1 */
static char g_srcbuf[65536];

static uint32_t khash(const void* k, size_t n) {
	const uint8_t* p = (const uint8_t*)k; uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
	return h ^ h >> 15;
}

static void vs_light(Str* s, int ch, int al, uint32_t ctl) {
	const char* sw = al ? "a" : "rgb"; const char* ty = al ? "float" : "vec3";
	sadd(s, "{ %s mt=%s.%s;\n", ty, ctl & 1 ? (ch ? "v1" : "v0") : (ch ? "mat[1]" : "mat[0]"), sw);
	if (!(ctl & 2)) { sadd(s, "oC%d.%s=mt; }\n", ch, sw); return; }
	sadd(s, "%s ac=%s.%s;\n", ty, ctl & 0x40 ? (ch ? "v1" : "v0") : (ch ? "amb[1]" : "amb[0]"), sw);
	uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4); int df = (ctl >> 7) & 3, af = (ctl >> 9) & 3;
	for (int i = 0; i < 8; i++) {
		if (!(mask & (1u << i))) continue;
		sadd(s, "{ vec3 L=lt[%d].xyz-vp; float d2=dot(L,L), d=sqrt(d2); L=d>0.0?L/d:N; float at=1.0;\n", i * 5 + 3);
		if (af == 3) sadd(s, "float ca=max(0.0,dot(L,lt[%d].xyz)); at=max(0.0,dot(lt[%d].xyz,vec3(1.0,ca,ca*ca)))/dot(lt[%d].xyz,vec3(1.0,d,d2));\n", i * 5 + 4, i * 5 + 1, i * 5 + 2);
		else if (af == 1) sadd(s, "float ca=dot(N,L)>=0.0?max(0.0,dot(N,lt[%d].xyz)):0.0; at=max(0.0,dot(lt[%d].xyz,vec3(1.0,ca,ca*ca)))/dot(lt[%d].xyz,vec3(1.0,ca,ca*ca));\n", i * 5 + 4, i * 5 + 1, i * 5 + 2);
		if (df == 1) sadd(s, "at*=dot(N,L);\n"); else if (df >= 2) sadd(s, "at*=max(0.0,dot(N,L));\n");
		sadd(s, "ac+=at*lt[%d].%s; }\n", i * 5, sw);
	}
	sadd(s, "oC%d.%s=mt*clamp(ac,0.0,255.0)/255.0; }\n", ch, sw);
}

static const char k_vs_head[] =
"#version 430 core\n"
"layout(location=0) in vec3 aP; layout(location=1) in vec3 aN; layout(location=2) in uint aM; layout(location=3) in uvec4 aT0; layout(location=4) in uvec4 aT1;\n"
"layout(location=5) in vec4 v0; layout(location=6) in vec4 v1;\n"
"layout(location=7) in vec2 t0; layout(location=8) in vec2 t1; layout(location=9) in vec2 t2; layout(location=10) in vec2 t3;\n"
"layout(location=11) in vec2 t4; layout(location=12) in vec2 t5; layout(location=13) in vec2 t6; layout(location=14) in vec2 t7;\n"
"layout(std140,binding=0) uniform U0 { vec4 m[66]; };\n"
"layout(std140,binding=1) uniform U1 { vec4 nm[34]; };\n"
"layout(std140,binding=2) uniform U2 { vec4 pm[66]; };\n"
"layout(std140,binding=3) uniform U3 { vec4 lt[40]; };\n"      /* цвет, cosatt, distatt, pos, dir */
"layout(std140,binding=4) uniform U4 { vec4 amb[2], mat[2], pa, pb, vs, vo; };\n"
"out gl_PerVertex { vec4 gl_Position; float gl_PointSize; float gl_ClipDistance[1]; };\n"
"layout(location=0) out vec4 oC0; layout(location=1) out vec4 oC1; layout(location=2) out vec3 oT[8];\n"
"invariant gl_Position;\n"
"void main() {\n"
"int pn=int(aM); vec4 P=vec4(aP,1.0); vec3 vp=vec3(dot(m[pn],P),dot(m[pn+1],P),dot(m[pn+2],P));\n"
"vec4 c=pb.z>0.5?vec4(pa.x*vp.x+pa.y,pa.z*vp.y+pa.w,pb.x*vp.z+pb.y,1.0):vec4(pa.x*vp.x+pa.y*vp.z,pa.z*vp.y+pa.w*vp.z,pb.x*vp.z+pb.y,-vp.z);\n"
"c.x*=pb.w; gl_ClipDistance[0]=c.z+c.w; gl_PointSize=vs.w;\n"
"gl_Position=vec4(c.x*vs.x+c.w*vo.x, c.y*vs.y+c.w*vo.y, c.z*vs.z+c.w*vo.z, c.w);\n"
"vec3 Nr=aN*2.0; int nb=pn&31; vec3 N=vec3(dot(nm[nb].xyz,Nr),dot(nm[nb+1].xyz,Nr),dot(nm[nb+2].xyz,Nr)); float nl=length(N); N=nl>0.0?N/nl:vec3(0.0,0.0,1.0);\n"
"oC0=vec4(0.0); oC1=vec4(0.0); vec3 r; vec4 q;\n";

static GLuint vs_get(const VKey* k) {
	uint32_t h = khash(k, sizeof *k) & 4095;
	while (g_vsh[h]) { if (!memcmp(&g_vsv[g_vsh[h] - 1].k, k, sizeof *k)) return g_vsv[g_vsh[h] - 1].p; h = (h + 1) & 4095; }
	Str s = { g_srcbuf, 0, sizeof g_srcbuf };
	sadd(&s, "%s", k_vs_head);
	for (int c = 0; c < k->nch && c < 2; c++) { vs_light(&s, c, 0, k->cc[c]); vs_light(&s, c, 1, k->ac[c]); }
	for (int i = 0; i < 8; i++) {
		if (i >= k->ntg) { sadd(&s, "oT[%d]=vec3(0.0,0.0,1.0);\n", i); continue; }
		uint32_t t = k->tg[i]; int proj = (t >> 1) & 1, form = (t >> 2) & 1, type = (t >> 4) & 7, row = (t >> 7) & 31;
		if (type == 0) {
			if (row == 0) sadd(&s, "q=vec4(aP,1.0);\n"); else if (row == 1) sadd(&s, "q=vec4(Nr,1.0);\n");
			else if (row >= 5 && row <= 12) sadd(&s, "q=vec4(t%d,1.0,1.0);\n", row - 5); else sadd(&s, "q=vec4(0.0,0.0,1.0,1.0);\n");
			if (!form) sadd(&s, "q.z=1.0;\n");
			sadd(&s, "{ int b=int(aT%d[%d]); r=vec3(dot(m[b],q),dot(m[b+1],q),%s); }\n", i >> 2, i & 3, proj ? "dot(m[b+2],q)" : "1.0");
		} else if (type >= 2) sadd(&s, "r=vec3(oC%d.rg/255.0,1.0);\n", type == 3 ? 1 : 0);
		else sadd(&s, "r=%s%d%s;\n", i ? "oT[" : "vec3(", i ? i - 1 : 0, i ? "]" : ")");
		if (k->dual) {
			if (k->pt[i] & 0x100) sadd(&s, "r=normalize(r);\n");
			int pb = (int)(k->pt[i] & 63);
			sadd(&s, "{ vec4 g=vec4(r,1.0); r=vec3(dot(pm[%d],g),dot(pm[%d],g),", pb, pb + 1);
			if (proj) sadd(&s, "dot(pm[%d],g)); }\n", pb + 2); else sadd(&s, "1.0); }\n");
		}
		sadd(&s, "oT[%d]=r;\n", i);
	}
	sadd(&s, "}\n");
	if (g_nvs == PROG_MAX) { rt_log("GL: слишком много вершинных шейдеров"); return g_vsv[0].p; }
	g_vsv[g_nvs].k = *k; g_vsv[g_nvs].p = compile(GL_VERTEX_SHADER, g_srcbuf); g_vsh[h] = (int16_t)++g_nvs; st_prog++;
	return g_vsv[g_nvs - 1].p;
}

/* --- фрагментный (TEV) */
static const char k_fs_head[] =
"#version 430 core\n"
"layout(location=0) in vec4 iC0; layout(location=1) in vec4 iC1; layout(location=2) in vec3 iT[8];\n"
"layout(binding=0) uniform sampler2D T[8];\n"
"layout(std140,binding=5) uniform U5 { ivec4 rg[4]; ivec4 kk[16]; vec4 ts[16]; ivec4 af; vec4 fp; ivec4 fi, fc; };\n";

static const char* k_cin[16] = { "r0.rgb", "r0.aaa", "r1.rgb", "r1.aaa", "r2.rgb", "r2.aaa", "r3.rgb", "r3.aaa", "t.rgb", "t.aaa", "ra.rgb", "ra.aaa", "ivec3(255)", "ivec3(128)", "k.rgb", "ivec3(0)" };
static const char* k_ain[8] = { "r0.a", "r1.a", "r2.a", "r3.a", "t.a", "ra.a", "k.a", "0" };

static void fs_op(Str* s, int al, uint32_t env) {
	const char* ty = al ? "int" : "ivec3"; const char* p = al ? "a" : "c";
	int bias = (env >> 16) & 3, op = (env >> 18) & 1, sc = (env >> 20) & 3, cl = (env >> 19) & 1;
	if (bias == 3) {
		if (sc == 3) {
			if (al) sadd(s, "ao=ad+((aa%sab)?ac:0);\n", op ? "==" : ">");
			else sadd(s, "co=cd+cc*ivec3(%s(ca,cb));\n", op ? "equal" : "greaterThan");
		} else {
			const char* w = sc == 0 ? "ivec3(1,0,0)" : sc == 1 ? "ivec3(1,256,0)" : "ivec3(1,256,65536)";
			sadd(s, "%so=%sd+((%s(ca*%s)%s%s(cb*%s))?%sc:%s(0));\n", p, p, "sum3", w, op ? "==" : ">", "sum3", w, p, ty);
		}
	} else {
		sadd(s, "{ %s e=%sc+(%sc>>7); %s l=(%sa*(256-e)+%sb*e)>>8; %so=%sd%sl%s; }\n", ty, p, p, ty, p, p, p, p, op ? "-" : "+", bias == 1 ? "+128" : bias == 2 ? "-128" : "");
		if (sc == 1) sadd(s, "%so<<=1;\n", p); else if (sc == 2) sadd(s, "%so<<=2;\n", p); else if (sc == 3) sadd(s, "%so>>=1;\n", p);
	}
	sadd(s, "%so=clamp(%so,%s);\n", p, p, cl ? "0,255" : "-1024,1023");
}

static const char* cmpf(int f) { static const char* t[8] = { "false", "a<R", "a==R", "a<=R", "a>R", "a!=R", "a>=R", "true" }; return t[f]; }

static GLuint fs_get(const FKey* k) {
	uint32_t h = khash(k, sizeof *k) & 4095;
	while (g_fsh[h]) { if (!memcmp(&g_fsv[g_fsh[h] - 1].k, k, sizeof *k)) return g_fsv[g_fsh[h] - 1].p; h = (h + 1) & 4095; }
	Str s = { g_srcbuf, 0, sizeof g_srcbuf };
	sadd(&s, "%s", k_fs_head);
	sadd(&s, k->dual ? "layout(location=0,index=0) out vec4 O; layout(location=0,index=1) out vec4 O1;\n" : "layout(location=0) out vec4 O;\n");
	sadd(&s, "int sum3(ivec3 v){ return v.x+v.y+v.z; }\nvoid main() {\nivec4 r0=rg[0],r1=rg[1],r2=rg[2],r3=rg[3],t=ivec4(255),ra,k; ivec3 ca,cb,cc,cd,co; int aa,ab,ac,ad,ao;\n");
	sadd(&s, "ivec4 c0=ivec4(clamp(iC0,0.0,255.0)), c1=ivec4(clamp(iC1,0.0,255.0));\n");
	const char* xy = "rgba";
	int cd = 0, ad = 0;
	for (int i = 0; i < k->nst; i++) {
		uint32_t ce = k->cenv[i], ae = k->aenv[i], tr = k->tref[i];
		int map = tr & 7, co = (tr >> 3) & 7, ch = (tr >> 7) & 7, ts = (ae >> 2) & 3, rs = ae & 3;
		uint8_t tw = k->swp[ts], rw = k->swp[rs];
		if ((tr >> 6) & 1) {
			if (co < k->ntc) sadd(&s, "{ vec3 q=iT[%d]; t=ivec4(texture(T[%d], q.xy/(q.z==0.0?1.0:q.z)*ts[%d].xy)*255.0+0.5).%c%c%c%c; }\n", co, map, i, xy[tw & 3], xy[(tw >> 2) & 3], xy[(tw >> 4) & 3], xy[tw >> 6]);
			else sadd(&s, "t=ivec4(texture(T[%d],vec2(0.0))*255.0+0.5).%c%c%c%c;\n", map, xy[tw & 3], xy[(tw >> 2) & 3], xy[(tw >> 4) & 3], xy[tw >> 6]);
		} else sadd(&s, "t=ivec4(255);\n");
		if (ch < 2) sadd(&s, "ra=c%d.%c%c%c%c;\n", ch, xy[rw & 3], xy[(rw >> 2) & 3], xy[(rw >> 4) & 3], xy[rw >> 6]); else sadd(&s, "ra=ivec4(0);\n");
		sadd(&s, "k=kk[%d];\n", i);
		sadd(&s, "ca=%s&255; cb=%s&255; cc=%s&255; cd=%s;\n", k_cin[(ce >> 12) & 15], k_cin[(ce >> 8) & 15], k_cin[(ce >> 4) & 15], k_cin[ce & 15]);
		sadd(&s, "aa=%s&255; ab=%s&255; ac=%s&255; ad=%s;\n", k_ain[(ae >> 13) & 7], k_ain[(ae >> 10) & 7], k_ain[(ae >> 7) & 7], k_ain[(ae >> 4) & 7]);
		fs_op(&s, 0, ce); fs_op(&s, 1, ae);
		cd = (ce >> 22) & 3; ad = (ae >> 22) & 3;
		sadd(&s, "r%d.rgb=co; r%d.a=ao;\n", cd, ad);
	}
	sadd(&s, "ivec3 C=clamp(r%d.rgb,0,255); int a=clamp(r%d.a,0,255);\n", cd, ad);
	int f0 = k->afn & 7, f1 = (k->afn >> 3) & 7, lop = k->afn >> 6;
	if (!(f0 == 7 && f1 == 7 && lop < 2)) {
		static const char* ops[4] = { "&&", "||", "!=", "==" };
		sadd(&s, "bool p0,p1; { int R=af.x; p0=%s; } { int R=af.y; p1=%s; } if (!(p0%sp1)) discard;\n", cmpf(f0), cmpf(f1), ops[lop]);
	}
	if (k->fog) {
		sadd(&s, "{ float z=floor(gl_FragCoord.z*16777215.0); float ze=%s; float f=clamp(ze-fp.y,0.0,1.0);\n",
			k->pers ? "(fp.x*16777216.0)/(float(fi.x)-float(int(z)>>fi.y))" : "fp.x*z/16777216.0");
		if (k->fog == 4) sadd(&s, "f=1.0-exp2(-8.0*f);\n"); else if (k->fog == 5) sadd(&s, "f=1.0-exp2(-8.0*f*f);\n");
		else if (k->fog == 6) sadd(&s, "f=exp2(-8.0*(1.0-f));\n"); else if (k->fog == 7) sadd(&s, "f=1.0-f; f=exp2(-8.0*f*f);\n");
		sadd(&s, "int g=int(f*256.0+0.5); C=(C*(256-g)+fc.rgb*g)>>8; }\n");
	}
	sadd(&s, "O=vec4(vec3(C),%s)/255.0;\n", k->dsta ? "float(af.z)" : "float(a)");
	if (k->dual) sadd(&s, "O1=vec4(float(a)/255.0);\n");
	sadd(&s, "}\n");
	if (g_nfs == PROG_MAX) { rt_log("GL: слишком много фрагментных шейдеров"); return g_fsv[0].p; }
	g_fsv[g_nfs].k = *k; g_fsv[g_nfs].p = compile(GL_FRAGMENT_SHADER, g_srcbuf); g_fsh[h] = (int16_t)++g_nfs; st_prog++;
	return g_fsv[g_nfs - 1].p;
}

/* ================================================================== текстуры */
typedef struct {
	uint32_t addr, tlut, epoch, used; size_t bytes; uint64_t hash;
	uint16_t w, h; uint8_t fmt, levels, rt, live, cfmt;
	GLuint id;
	int next;                         /* цепочка хэша по адресу, -1 — конец */
} GTex;
#define GT_MAX 3072
static GTex g_tx[GT_MAX]; static int g_txn, g_txh[1024];
static uint32_t g_epoch = 1;          /* раз в кадр: память текстур могла измениться */
static uint32_t* g_dec; static size_t g_decn;

/* Большие текстуры проверяются по 64 порциям по 32 байта: полный хэш всех текстур кадра слишком дорог. */
static uint64_t probe_mem(uint32_t addr, size_t n) {
	size_t a = addr & GUEST_MEM_MASK; if (a + n > GUEST_MEM_SIZE) n = GUEST_MEM_SIZE - a;
	const uint8_t* p = g_mem + a;
	if (n <= 4096) return hash_mem(p, n);
	uint64_t h = n; size_t st = ((n - 32) / 63) & ~(size_t)7;
	for (int i = 0; i < 64; i++) h = (h ^ hash_mem(p + st * i, 32)) * 0x9FB21C651E98DF25ull + (h >> 29);
	return h;
}

static int g_bound_tex0 = 0;
static void tex_bind_edit(GLuint id) { gl.ActiveTexture(GL_TEXTURE0); gl.BindTexture(GL_TEXTURE_2D, id); g_bound_tex0 = 1; }

static void gt_free(int i) { if (g_tx[i].id) gl.DeleteTextures(1, &g_tx[i].id); memset(&g_tx[i], 0, sizeof g_tx[i]); }
static void gt_rehash(void) {
	int n = 0;
	for (int i = 0; i < g_txn; i++) if (g_tx[i].live) { if (n != i) g_tx[n] = g_tx[i]; n++; }
	g_txn = n;
	for (int i = 0; i < 1024; i++) g_txh[i] = -1;
	for (int i = 0; i < n; i++) { uint32_t h = (g_tx[i].addr >> 5) * 2654435761u >> 22; g_tx[i].next = g_txh[h]; g_txh[h] = i; }
}
static GTex* gt_new(uint32_t addr) {
	if (g_txn == GT_MAX) {
		gl_flush();
		for (int pass = 0; pass < 2; pass++) {
			int fr = 0;
			for (int i = 0; i < g_txn; i++) if (g_tx[i].live && (pass || s_frames - g_tx[i].used > 60)) { gt_free(i); fr++; }
			if (fr > GT_MAX / 8) break;
		}
		gt_rehash();
	}
	GTex* t = &g_tx[g_txn]; memset(t, 0, sizeof *t);
	uint32_t h = (addr >> 5) * 2654435761u >> 22;
	t->addr = addr; t->live = 1; t->next = g_txh[h]; g_txh[h] = g_txn++;
	gl.GenTextures(1, &t->id);
	return t;
}
static void gt_kill(GTex* t) { gl_flush(); gl.DeleteTextures(1, &t->id); t->id = 0; t->live = 0; t->addr = 0xFFFFFFFF; }

static void upload_level(int lv, int fmt, int w, int h, const uint8_t* src, uint32_t tlut) {
	if (fmt == 14 && !(w & 3) && !(h & 3)) {     /* CMPR — тот же DXT1, другой порядок блоков и бит */
		size_t need = (size_t)w * h / 2; uint8_t* o = (uint8_t*)g_dec; int bw = w / 4, bh = h / 4;
		for (int by = 0; by < bh; by += 2) for (int bx = 0; bx < bw; bx += 2) for (int k = 0; k < 4; k++, src += 8) {
			int x = bx + (k & 1), y = by + (k >> 1); if (x >= bw || y >= bh) continue;
			uint8_t* d = o + (size_t)(y * bw + x) * 8;
			d[0] = src[1]; d[1] = src[0]; d[2] = src[3]; d[3] = src[2];
			for (int j = 4; j < 8; j++) { uint8_t b = src[j]; d[j] = (uint8_t)(b << 6 | (b & 0x0C) << 2 | (b >> 2 & 0x0C) | b >> 6); }
		}
		gl.CompressedTexImage2D(GL_TEXTURE_2D, lv, GL_DXT1A, w, h, 0, (GLsizei)need, o);
	} else {
		decode_texture(src, fmt, w, h, tlut, g_dec);
		gl.TexImage2D(GL_TEXTURE_2D, lv, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_dec);
	}
	st_texb += (uint32_t)tex_bytes(fmt, w, h);
}

static void blit_pass(GLuint src, GLuint dst_tex, int dw, int dh, const float r[4], int mode, GLuint pal);

static GLuint gl_texture(int map, int* mips) {
	uint32_t o = map < 4 ? (uint32_t)map : 0x20 + (uint32_t)(map - 4);
	uint32_t img0 = BP[0x88 + o], img1 = BP[0x8C + o], tl = BP[0x98 + o], m0 = BP[0x80 + o], m1 = BP[0x84 + o];
	uint32_t addr = (BP[0x94 + o] & 0xFFFFFF) << 5 & GUEST_MEM_MASK;
	int w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15, pal = fmt == 8 || fmt == 9 || fmt == 10;
	uint32_t tkey = pal ? (tl ^ s_tlut_hash[tl & 0x3FF]) | 1 : 0;
	int pre = (img1 >> 21) & 1, lv = 1;
	if (pre) addr = 0x80000000u | (img1 & 0x7FFF) << 5;
	else if ((m0 >> 5) & 3) {                 /* mip-уровни идут в памяти подряд */
		int mx = (int)(((m1 >> 8) & 255) + 15) / 16, q = w > h ? w : h;
		while (lv <= mx && (q >> lv)) lv++;
	}
	*mips = lv > 1;
	GTex* rt = NULL;
	for (int i = g_txh[(addr >> 5) * 2654435761u >> 22], nx; i >= 0; i = nx) {
		GTex* t = &g_tx[i]; nx = t->next;
		if (t->addr != addr || !t->live) continue;
		if (t->rt) {
			if (t->epoch != g_epoch) { if (probe_mem(addr, t->bytes) != t->hash) { gt_kill(t); continue; } t->epoch = g_epoch; }
			if (t->w == w && t->h == h && !pal) { t->used = s_frames; *mips = 0; return t->id; }
			rt = t; continue;
		}
		if (t->fmt != fmt || t->w != w || t->h != h || t->tlut != tkey || t->levels < lv) continue;
		if (t->epoch != g_epoch) {
			if (pre ? t->hash != s_tmem_gen : t->hash != probe_mem(addr, t->bytes)) { gt_kill(t); continue; }
			t->epoch = g_epoch;
		}
		t->used = s_frames;
		return t->id;
	}
	if (rt && pal && rt->w == w && rt->h == h) {     /* копия EFB, прочитанная через палитру */
		gl_flush();
		static uint32_t pc[256]; static GLuint pt, out[4]; static int on;
		const uint8_t* p = s_tmem + ((tl & 0x3FF) << 9); int n = fmt == 8 ? 16 : 256;
		for (int i = 0; i < 256; i++) pc[i] = pal_color(rd16(p + 2 * (i % n)), (tl >> 10) & 3);
		if (!pt) { gl.GenTextures(1, &pt); gl.GenTextures(4, out); }
		tex_bind_edit(pt); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pc);
		GLuint d = out[on++ & 3]; int dw = sclx(w), dh = scly(h);
		tex_bind_edit(d); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, dw, dh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		float r[4] = { 0, 0, 1, 1 }; blit_pass(rt->id, d, dw, dh, r, fmt == 8 ? 21 : 20, pt);
		*mips = 0; return d;
	}
	if (rt) { static int n; if (n++ < 12) rt_log("GL: копия EFB 0x%08X %dx%d читается как %dx%d fmt=%d", addr, rt->w, rt->h, w, h, fmt); if (w <= rt->w * 2 && h <= rt->h * 2 && !pal) { *mips = 0; return rt->id; } }
	GTex* t = gt_new(addr);
	t->fmt = (uint8_t)fmt; t->w = (uint16_t)w; t->h = (uint16_t)h; t->tlut = tkey; t->levels = (uint8_t)lv; t->epoch = g_epoch; t->used = s_frames;
	st_tex++;
	size_t need = (size_t)(w + 8) * (h + 8);
	if (need > g_decn) { free(g_dec); g_dec = (uint32_t*)malloc(need * 4); g_decn = need; }
	tex_bind_edit(t->id);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, lv - 1);
	if (pre) {
		static uint8_t tmp[(1 << 20) + 0x20000];
		uint32_t ev = (img1 & 0x7FFF) << 5, od = (BP[0x90 + o] & 0x7FFF) << 5; size_t n = tex_bytes(fmt, w, h);
		if (fmt == 6) for (uint32_t i = 0; i * 64 < n && i * 64 + 64 <= (1u << 20); i++) {
			memcpy(tmp + i * 64, s_tmem_tex + ((ev + i * 32) & 0xFFFE0), 32); memcpy(tmp + i * 64 + 32, s_tmem_tex + ((od + i * 32) & 0xFFFE0), 32);
		} else memcpy(tmp, s_tmem_tex + ev, sizeof s_tmem_tex - ev);
		if (n <= sizeof tmp) upload_level(0, fmt, w, h, tmp, tl);
		t->hash = s_tmem_gen;
		return t->id;
	}
	size_t off = 0;
	for (int l = 0; l < lv; l++) {
		int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1; size_t n = tex_bytes(fmt, lw, lh);
		if (addr + off + n > GUEST_MEM_SIZE) { gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, l ? l - 1 : 0); break; }
		upload_level(l, fmt, lw, lh, g_mem + addr + off, tl); off += n;
	}
	t->bytes = tex_bytes(fmt, w, h); t->hash = probe_mem(addr, t->bytes);
	return t->id;
}

static GLuint gl_sampler(int map, int mips) {
	static struct { uint32_t k0, k1; GLuint id; } c[256]; static int n;
	uint32_t o = map < 4 ? (uint32_t)map : 0x20 + (uint32_t)(map - 4), k0 = (BP[0x80 + o] & 0x1FEFF) | (uint32_t)mips << 20, k1 = mips ? BP[0x84 + o] & 0xFFFF : 0;
	if (!mips) k0 &= ~0x1FE00u;
	for (int i = 0; i < n; i++) if (c[i].k0 == k0 && c[i].k1 == k1) return c[i].id;
	if (n == 256) return c[0].id;
	static const GLint wr[4] = { GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE };
	GLuint s; gl.GenSamplers(1, &s); int mf = (k0 >> 5) & 3, lin = (k0 >> 7) & 1;
	gl.SamplerParameteri(s, GL_TEXTURE_WRAP_S, wr[k0 & 3]); gl.SamplerParameteri(s, GL_TEXTURE_WRAP_T, wr[(k0 >> 2) & 3]);
	gl.SamplerParameteri(s, GL_TEXTURE_MAG_FILTER, (k0 >> 4) & 1 ? GL_LINEAR : GL_NEAREST);
	gl.SamplerParameteri(s, GL_TEXTURE_MIN_FILTER, !mips || !mf ? (lin ? GL_LINEAR : GL_NEAREST) : mf == 1 ? (lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST) : (lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR));
	if (mips) {
		gl.SamplerParameterf(s, GL_TEXTURE_LOD_BIAS, (float)(int8_t)((k0 >> 9) & 255) / 32.f);
		gl.SamplerParameterf(s, GL_TEXTURE_MIN_LOD, (float)(k1 & 255) / 16.f); gl.SamplerParameterf(s, GL_TEXTURE_MAX_LOD, (float)(k1 >> 8) / 16.f);
	}
	c[n].k0 = k0; c[n].k1 = k1; c[n++].id = s;
	return s;
}

/* ================================================================== вершины */
typedef struct { uint8_t src, arr, fmt, cnt, dst; float sc; uint32_t off; } VOp;     /* src: 1 — в потоке, 2/3 — индекс 8/16 бит */
static struct { int npm, pm[9]; int nop; VOp op[13]; int ntc; int has0, has1; } g_pl[8]; static uint8_t g_plok[8];

static void plan_build(int vat) {
	uint32_t lo = CP[0x50], hi = CP[0x60], a = CP[0x70 + vat], b = CP[0x80 + vat], c = CP[0x90 + vat];
	uint32_t tcf[8][3] = {
		{ (a >> 21) & 1, (a >> 22) & 7, (a >> 25) & 31 }, { b & 1, (b >> 1) & 7, (b >> 4) & 31 }, { (b >> 9) & 1, (b >> 10) & 7, (b >> 13) & 31 },
		{ (b >> 18) & 1, (b >> 19) & 7, (b >> 22) & 31 }, { (b >> 27) & 1, (b >> 28) & 7, c & 31 }, { (c >> 5) & 1, (c >> 6) & 7, (c >> 9) & 31 },
		{ (c >> 14) & 1, (c >> 15) & 7, (c >> 18) & 31 }, { (c >> 23) & 1, (c >> 24) & 7, (c >> 27) & 31 } };
	__typeof__(g_pl[0])* p = &g_pl[vat]; memset(p, 0, sizeof *p);
	for (int i = 0; i < 9; i++) if ((lo >> i) & 1) p->pm[p->npm++] = i;
	int t = (lo >> 9) & 3;
	if (t) p->op[p->nop++] = (VOp){ (uint8_t)t, 0, (uint8_t)((a >> 1) & 7), (uint8_t)(2 + (a & 1)), 0, 1.f / (float)(1u << ((a >> 4) & 31)) };
	t = (lo >> 11) & 3;
	if (t) {
		int nbt = (a >> 9) & 1, f = (a >> 10) & 7;
		p->op[p->nop++] = (VOp){ (uint8_t)t, 1, (uint8_t)f, (uint8_t)(t == 1 && nbt ? 9 : 3), 1, f == 1 ? 1.f / 64 : f == 3 ? 1.f / 16384 : 1.f };
		if (t > 1 && nbt && (a >> 31)) p->op[p->nop++] = (VOp){ (uint8_t)t, 0, 0, 0, 99, 0 };       /* индексы бинормалей */
	}
	for (int k = 0; k < 2; k++) if ((t = (lo >> (13 + 2 * k)) & 3)) { p->op[p->nop++] = (VOp){ (uint8_t)t, (uint8_t)(2 + k), (uint8_t)((a >> (14 + 4 * k)) & 7), 0, (uint8_t)(2 + k), 0 }; if (k) p->has1 = 1; else p->has0 = 1; }
	for (int i = 0; i < 8; i++) if ((t = (hi >> (2 * i)) & 3)) p->op[p->nop++] = (VOp){ (uint8_t)t, (uint8_t)(4 + i), (uint8_t)tcf[i][1], (uint8_t)(1 + tcf[i][0]), (uint8_t)(4 + i), 1.f / (float)(1u << tcf[i][2]) };
	uint32_t off = (uint32_t)p->npm;            /* место каждого поля внутри вершины */
	static const uint8_t cb[8] = { 1, 1, 2, 2, 4, 4, 4, 4 }, cc[8] = { 2, 3, 4, 2, 3, 4, 4, 4 };
	for (int k = 0; k < p->nop; k++) {
		VOp* o = &p->op[k]; o->off = off;
		off += o->dst == 99 ? (o->src == 2 ? 2 : 4) : o->src == 2 ? 1 : o->src == 3 ? 2 : (o->dst == 2 || o->dst == 3) ? cc[o->fmt] : (uint32_t)o->cnt * cb[o->fmt];
		if (o->dst >= 4 && o->dst < 12) p->ntc++;
	}
	g_plok[vat] = 1;
}

static inline const uint8_t* rd_n(const uint8_t* q, int fmt, int n, float sc, float* o) {
	switch (fmt) {
	case 0: for (int i = 0; i < n; i++) o[i] = (float)q[i] * sc; return q + n;
	case 1: for (int i = 0; i < n; i++) o[i] = (float)(int8_t)q[i] * sc; return q + n;
	case 2: for (int i = 0; i < n; i++) o[i] = (float)rd16(q + 2 * i) * sc; return q + 2 * n;
	case 3: for (int i = 0; i < n; i++) o[i] = (float)(int16_t)rd16(q + 2 * i) * sc; return q + 2 * n;
	default: for (int i = 0; i < n; i++) { uint32_t u = rd32(q + 4 * i); memcpy(&o[i], &u, 4); } return q + 4 * n;
	}
}
static inline const uint8_t* rd_col8(const uint8_t* q, int fmt, uint8_t* o) {
	uint32_t v; o[3] = 255;
	switch (fmt) {
	case 0: v = rd16(q); o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); return q + 2;
	case 1: memcpy(o, q, 3); return q + 3;
	case 2: memcpy(o, q, 3); return q + 4;
	case 3: v = rd16(q); o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)(((v >> 8) & 15) * 17); o[2] = (uint8_t)(((v >> 4) & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); return q + 2;
	case 4: v = (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2];
		o[0] = (uint8_t)((v >> 18) * 255 / 63); o[1] = (uint8_t)(((v >> 12) & 63) * 255 / 63); o[2] = (uint8_t)(((v >> 6) & 63) * 255 / 63); o[3] = (uint8_t)((v & 63) * 255 / 63); return q + 3;
	default: memcpy(o, q, 4); return q + 4;
	}
}

/* вершина в буфере: pos 3f | нормаль 3s16 + pnmtx u16 | texmtx 8u8 | цвета 2x4u8 | nt x 2f */
#define VBASE 36
/* Разбор по полям: формат поля один на всю команду, поэтому выбор вынесен из цикла по вершинам */
#define AINL static inline __attribute__((always_inline))
AINL const uint8_t* fld(const uint8_t* p, int src, const uint8_t* ab, uint32_t as) {
	if (src == 1) return p;
	const uint8_t* q = ab + (src == 2 ? (uint32_t)*p : (uint32_t)rd16(p)) * as;
	return q > g_mem + GUEST_MEM_SIZE - 64 ? g_mem : q;
}
AINL void fld_f(const uint8_t* p, uint32_t count, uint32_t vsize, uint8_t* d, int stride, int src, const uint8_t* ab, uint32_t as, float sc, int kind, int fmt, int n) {
	for (uint32_t i = 0; i < count; i++, p += vsize, d += stride) {
		float f[3]; f[1] = f[2] = 0; rd_n(fld(p, src, ab, as), fmt, n, sc, f);
		if (kind == 0) memcpy(d, f, 12);
		else if (kind == 2) memcpy(d, f, 8);
		else { int16_t m[3]; for (int j = 0; j < 3; j++) { float x = f[j] * 16383.5f; m[j] = (int16_t)(x > 32767.f ? 32767.f : x < -32767.f ? -32767.f : x); } memcpy(d, m, 6); }
	}
}
static void decode_fast(int vat, const uint8_t* p, uint32_t count, uint32_t vsize, uint8_t* d, int stride) {
	const __typeof__(g_pl[0])* pl = &g_pl[vat];
	uint32_t mi0 = CP[0x30], mi1 = CP[0x40];
	uint8_t def[VBASE]; memset(def, 0, sizeof def); def[18] = mi0 & 63; memset(def + 28, 255, 8);
	for (int i = 0; i < 4; i++) { def[20 + i] = (mi0 >> (6 + 6 * i)) & 63; def[24 + i] = (mi1 >> (6 * i)) & 63; }
	int nt = (stride - VBASE) / 8, gap = pl->ntc != nt;
	uint8_t* v = d; for (uint32_t i = 0; i < count; i++, v += stride) { memcpy(v, def, VBASE); if (gap) memset(v + VBASE, 0, (size_t)nt * 8); }
	for (int k = 0; k < pl->npm; k++) {
		const uint8_t* s = p + k; int to = pl->pm[k] ? 19 + pl->pm[k] : 18; v = d;
		for (uint32_t i = 0; i < count; i++, s += vsize, v += stride) v[to] = *s & 63;
	}
	for (int k = 0; k < pl->nop; k++) {
		const VOp* o = &pl->op[k]; if (o->dst == 99) continue;
		const uint8_t* s = p + o->off; int src = o->src, fmt = o->fmt > 4 ? 4 : o->fmt; float sc = o->sc;
		const uint8_t* ab = gm(CP[0xA0 + o->arr]); uint32_t as = CP[0xB0 + o->arr];
		if (o->dst == 2 || o->dst == 3) {
			uint8_t* w = d + 28 + 4 * (o->dst - 2); int both = o->dst == 2 && !pl->has1;
			if (o->fmt >= 5) for (uint32_t i = 0; i < count; i++, s += vsize, w += stride) { const uint8_t* q = fld(s, src, ab, as); memcpy(w, q, 4); if (both) memcpy(w + 4, q, 4); }
			else for (uint32_t i = 0; i < count; i++, s += vsize, w += stride) { rd_col8(fld(s, src, ab, as), o->fmt, w); if (both) memcpy(w + 4, w, 4); }
			continue;
		}
		int kind = o->dst == 0 ? 0 : o->dst == 1 ? 1 : 2, n = kind == 1 ? 3 : o->cnt;
		uint8_t* w = d + (kind == 0 ? 0 : kind == 1 ? 12 : VBASE + 8 * (o->dst - 4));
#define F1(K, F, N) case (K) << 6 | (F) << 2 | (N): \
		if (src == 1) fld_f(s, count, vsize, w, stride, 1, ab, as, sc, K, F, N); \
		else if (src == 2) fld_f(s, count, vsize, w, stride, 2, ab, as, sc, K, F, N); \
		else fld_f(s, count, vsize, w, stride, 3, ab, as, sc, K, F, N); break;
#define F5(K, N) F1(K, 0, N) F1(K, 1, N) F1(K, 2, N) F1(K, 3, N) F1(K, 4, N)
		switch (kind << 6 | fmt << 2 | n) { F5(0, 2) F5(0, 3) F5(1, 3) F5(2, 1) F5(2, 2) }
	}
}

#ifdef GX_DECODE_CHECK   /* простой разбор по вершинам: эталон для сверки */
static void decode_verts(int vat, const uint8_t* p, uint32_t count, uint32_t vsize, uint8_t* d, int stride) {
	const __typeof__(g_pl[0])* pl = &g_pl[vat];
	uint32_t mi0 = CP[0x30], mi1 = CP[0x40]; uint8_t dm[9]; dm[0] = mi0 & 63;
	for (int i = 0; i < 4; i++) { dm[1 + i] = (mi0 >> (6 + 6 * i)) & 63; dm[5 + i] = (mi1 >> (6 * i)) & 63; }
	const uint8_t* ab[12]; uint32_t as[12]; for (int i = 0; i < 12; i++) { ab[i] = gm(CP[0xA0 + i]); as[i] = CP[0xB0 + i]; }
	const uint8_t* lim = g_mem + GUEST_MEM_SIZE - 64;
	uint8_t def[VBASE]; memset(def, 0, sizeof def); memcpy(def + 20, dm + 1, 8); memset(def + 28, 255, 8);
	uint16_t pn0 = dm[0]; memcpy(def + 18, &pn0, 2);
	int nt = (stride - VBASE) / 8;
	for (uint32_t i = 0; i < count; i++, p += vsize, d += stride) {
		const uint8_t* s = p; memcpy(d, def, VBASE); if (nt) memset(d + VBASE, 0, (size_t)nt * 8);
		for (int k = 0; k < pl->npm; k++) { uint8_t v = *s++ & 63; if (pl->pm[k] == 0) { uint16_t q = v; memcpy(d + 18, &q, 2); } else d[19 + pl->pm[k]] = v; }
		for (int k = 0; k < pl->nop; k++) {
			const VOp* o = &pl->op[k]; const uint8_t* q = s;
			if (o->dst == 99) { s += o->src == 2 ? 2 : 4; continue; }
			if (o->src == 2) { q = ab[o->arr] + *s * as[o->arr]; s += 1; } else if (o->src == 3) { q = ab[o->arr] + rd16(s) * as[o->arr]; s += 2; }
			if (q > lim && o->src != 1) q = g_mem;
			float f[9]; const uint8_t* e;
			if (o->dst == 0) { f[2] = 0; e = rd_n(q, o->fmt, o->cnt, o->sc, f); memcpy(d, f, 12); }
			else if (o->dst == 1) { e = rd_n(q, o->fmt, o->cnt, o->sc, f); int16_t n[3]; for (int j = 0; j < 3; j++) { float x = f[j] * 16383.5f; n[j] = (int16_t)(x > 32767.f ? 32767.f : x < -32767.f ? -32767.f : x); } memcpy(d + 12, n, 6); }
			else if (o->dst < 4) { e = rd_col8(q, o->fmt, d + 28 + 4 * (o->dst - 2)); if (o->dst == 2 && !pl->has1) memcpy(d + 32, d + 28, 4); }
			else { f[1] = 0; e = rd_n(q, o->fmt, o->cnt, o->sc, f); memcpy(d + VBASE + 8 * (o->dst - 4), f, 8); }
			if (o->src == 1) s = e;
		}
	}
}
static void decode_check(int vat, const uint8_t* p, uint32_t count, uint32_t vsize, const uint8_t* d, int stride) {
	static uint8_t* r; if (!r) r = (uint8_t*)malloc(65536 * 100); static uint64_t n, bad;
	decode_verts(vat, p, count, vsize, r, stride);
	if (memcmp(r, d, count * (size_t)stride) && bad++ < 5) rt_log("DECODE: расхождение, VCD %08X %08X VAT %08X", CP[0x50], CP[0x60], CP[0x70 + vat]);
	if (++n % 1000000 == 0) rt_log("DECODE: сверено команд %llu, расхождений %llu", (unsigned long long)n, (unsigned long long)bad);
}
#endif

/* ================================================================== состояние -> отрисовка */
static uint32_t ub_put(const void* p, size_t n) {
	uint32_t o = q_un; memcpy(q_u + o, p, n); q_un = (uint32_t)(o + n + UBO_ALIGN - 1) & ~(UBO_ALIGN - 1u);
	return o;
}
static float bpf20(uint32_t v) { uint32_t u = ((v >> 19) & 1) << 31 | ((v >> 11) & 255) << 23 | (v & 0x7FF) << 12; float f; memcpy(&f, &u, 4); return f; }

static uint32_t g_ub[UB_N], g_ubdirty = ~0u;
static uint8_t g_ublast[2][1024];           /* последние UB_REG и UB_FS */
static uint32_t ub_same(int slot, int k, const void* p, size_t n, int keep) {
	if (keep && !memcmp(g_ublast[k], p, n)) return g_ub[slot];
	memcpy(g_ublast[k], p, n); return ub_put(p, n);
}
typedef struct { int32_t rg[4][4], kk[16][4]; float ts[16][4]; int32_t af[4]; float fp[4]; int32_t fi[4], fc[4]; } FUbo;

static void batch_open(int prim, int nt) {
	uint32_t dirty = g_gx_dirty | g_ubdirty;
	Batch_* prev = q_bn ? &q_b[q_bn - 1] : NULL;
	Batch_ b; if (prev && !(g_ubdirty)) b = *prev; else memset(&b, 0, sizeof b);
	/* текстуры — первыми: обращение к ним может сбросить очередь */
	int nst = ((BP[0x00] >> 10) & 15) + 1, ntc = clampi(BP[0x00] & 15, 0, 8), nch = clampi((BP[0x00] >> 4) & 7, 0, 2);
	uint32_t bn0 = st_flush;
	for (int tries = 0; tries < 2; tries++) {
		bn0 = st_flush; memset(b.tex, 0, sizeof b.tex);
		for (int s = 0; s < nst; s++) {
			uint32_t tr = BP[0x28 + s / 2] >> ((s & 1) * 12); int map = tr & 7, mips;
			if (!((tr >> 6) & 1) || b.tex[map]) continue;
			b.tex[map] = gl_texture(map, &mips); b.smp[map] = gl_sampler(map, mips);
		}
		if (bn0 == st_flush) break;                /* сброса не было — всё годится */
	}
	dirty |= g_ubdirty; int keep = !g_ubdirty;
	if (dirty & GXD_MTX) { static float m[66 * 4]; for (int i = 0; i < 256; i++) m[i] = xff((uint32_t)i); g_ub[UB_MTX] = ub_put(m, sizeof m); }
	if (dirty & GXD_NRM) { static float m[34 * 4]; for (int r = 0; r < 32; r++) for (int k = 0; k < 3; k++) m[r * 4 + k] = xff(0x400 + (uint32_t)(3 * r + k)); g_ub[UB_NRM] = ub_put(m, sizeof m); }
	if (dirty & GXD_POST) { static float m[66 * 4]; for (int i = 0; i < 256; i++) m[i] = xff(0x500 + (uint32_t)i); g_ub[UB_POST] = ub_put(m, sizeof m); }
	if (dirty & GXD_LIGHT) {
		static float m[40][4];
		for (uint32_t i = 0; i < 8; i++) { uint32_t l = 0x600 + 16 * i; unpack_rgba(XF[l + 3], m[i * 5]); for (uint32_t j = 0; j < 4; j++) for (uint32_t k = 0; k < 3; k++) m[i * 5 + 1 + j][k] = xff(l + 4 + 3 * j + k); }
		g_ub[UB_LIGHT] = ub_put(m, sizeof m);
	}
	if (dirty & (GXD_XFREG | GXD_BP)) {
		float r[8][4]; for (uint32_t i = 0; i < 2; i++) { unpack_rgba(XF[0x100A + i], r[i]); unpack_rgba(XF[0x100C + i], r[2 + i]); }
		for (uint32_t i = 0; i < 4; i++) r[4][i] = xff(0x1020 + i);
		r[5][0] = xff(0x1024); r[5][1] = xff(0x1025); r[5][2] = XF[0x1026] ? 1.f : 0.f; r[5][3] = 1.f;
		float vx = xff(0x101A), vy = xff(0x101B), vz = xff(0x101C), xo = xff(0x101D) - (float)((BP[0x59] & 0x3FF) * 2), yo = xff(0x101E) - (float)(((BP[0x59] >> 10) & 0x3FF) * 2);
		/* основной вид: перспектива 4:3 почти на весь кадр; в 16:9 показываем больше по бокам */
		if (!XF[0x1026] && fabsf(vx) * 2 >= GAME_W * 0.9f && fabsf(vy) * 2 >= GAME_H * 0.6f) { if (s_wide != 1.f) r[5][3] = s_wide; s_main_view = 1; }
		float kx = 2.f / EFB_W, ky = 2.f / EFB_H;
		r[6][0] = vx * kx; r[6][1] = vy * ky; r[6][2] = vz * 2.f / 16777216.f; r[6][3] = (float)((BP[0x22] >> 8) & 255) / 6.f * s_sy;
		r[7][0] = xo * kx - 1.f; r[7][1] = yo * ky - 1.f; r[7][2] = xff(0x101F) * 2.f / 16777216.f - 1.f; r[7][3] = 0;
		if (r[6][3] < 1.f) r[6][3] = 1.f;
		g_ub[UB_REG] = ub_same(UB_REG, 0, r, sizeof r, keep);
	}
	if (dirty & (GXD_XFREG | GXD_BP)) {
		VKey k; memset(&k, 0, sizeof k); k.nch = (uint8_t)nch; k.ntg = (uint8_t)ntc; k.dual = XF[0x1012] & 1;
		for (int i = 0; i < nch; i++) { k.cc[i] = XF[0x100E + i] & 0x7FFF; k.ac[i] = XF[0x1010 + i] & 0x7FFF; }
		for (int i = 0; i < ntc; i++) { k.tg[i] = XF[0x1040 + i] & 0xFF6; if (k.dual) k.pt[i] = XF[0x1050 + i] & 0x13F; }
		b.vs = vs_get(&k);
	}
	if (dirty & (GXD_BP | GXD_XFREG)) {
		uint32_t bm = BP[0x41], dsta = BP[0x42], afn = BP[0xF3], fog = BP[0xF1];
		b.has_alpha = (BP[0x43] & 7) == 1; b.bm = bm; b.zm = BP[0x40] & 0x1F; b.dsta = dsta;
		FKey k; memset(&k, 0, sizeof k); k.nst = (uint8_t)nst; k.ntc = (uint8_t)ntc; k.nch = (uint8_t)nch;
		k.afn = (uint8_t)(((afn >> 16) & 7) | ((afn >> 19) & 7) << 3 | ((afn >> 22) & 3) << 6); k.dsta = (dsta >> 8) & 1;
		uint32_t sf = (bm >> 8) & 7, df = (bm >> 5) & 7;
		k.dual = k.dsta && (bm & 1) && (sf == 4 || sf == 5 || df == 4 || df == 5);
		k.fog = (uint8_t)((fog >> 21) & 7); if (k.fog < 2) k.fog = 0; k.pers = !((fog >> 20) & 1);
		FUbo u; memset(&u, 0, sizeof u);
		for (int i = 0; i < 4; i++) { u.rg[i][0] = s_tevreg[i].r; u.rg[i][1] = s_tevreg[i].g; u.rg[i][2] = s_tevreg[i].b; u.rg[i][3] = s_tevreg[i].a; }
		for (int s = 0; s < nst; s++) {
			uint32_t tr = (BP[0x28 + s / 2] >> ((s & 1) * 12)) & 0x3FF; int map = tr & 7, co = (tr >> 3) & 7;
			if (!((tr >> 6) & 1)) tr &= 0x380;
			k.cenv[s] = BP[0xC0 + 2 * s]; k.aenv[s] = BP[0xC1 + 2 * s]; k.tref[s] = (uint16_t)tr;
			C4 c = konst_color(s); u.kk[s][0] = c.r; u.kk[s][1] = c.g; u.kk[s][2] = c.b; u.kk[s][3] = c.a;
			uint32_t im = BP[0x88 + (map < 4 ? map : 0x20 + map - 4)];
			u.ts[s][0] = (float)((BP[0x30 + 2 * co] & 0xFFFF) + 1) / (float)((im & 0x3FF) + 1); u.ts[s][1] = (float)((BP[0x31 + 2 * co] & 0xFFFF) + 1) / (float)(((im >> 10) & 0x3FF) + 1);
		}
		for (int i = 0; i < 4; i++) { uint8_t w[4]; swap_table(i, w); k.swp[i] = (uint8_t)(w[0] | w[1] << 2 | w[2] << 4 | w[3] << 6); }
		u.af[0] = afn & 255; u.af[1] = (afn >> 8) & 255; u.af[2] = dsta & 255;
		u.fp[0] = bpf20(BP[0xEE]); u.fp[1] = bpf20(fog); u.fi[0] = (int32_t)(BP[0xEF] & 0xFFFFFF); u.fi[1] = (int32_t)(BP[0xF0] & 31);
		u.fc[0] = (BP[0xF2] >> 16) & 255; u.fc[1] = (BP[0xF2] >> 8) & 255; u.fc[2] = BP[0xF2] & 255;
		b.fs = fs_get(&k); g_ub[UB_FS] = ub_same(UB_FS, 1, &u, sizeof u, keep);
		b.cull = (BP[0x00] >> 14) & 3; b.ccw = xff(0x101A) * xff(0x101B) < 0;
		int xof = (int)(BP[0x59] & 0x3FF) * 2, yof = (int)((BP[0x59] >> 10) & 0x3FF) * 2;
		int x0 = clampi((int)((BP[0x20] >> 12) & 0x7FF) - xof, 0, EFB_W), y0 = clampi((int)(BP[0x20] & 0x7FF) - yof, 0, EFB_H);
		int x1 = clampi((int)((BP[0x21] >> 12) & 0x7FF) - xof + 1, 0, EFB_W), y1 = clampi((int)(BP[0x21] & 0x7FF) - yof + 1, 0, EFB_H);
		b.sx = sclx(x0); b.sy = scly(y0); b.sw = x1 > x0 ? sclx(x1) - b.sx : 0; b.sh = y1 > y0 ? scly(y1) - b.sy : 0;
		static int wi, wz;
		if (((BP[0x00] >> 16) & 7) && wi++ < 1) rt_log("GL: игра использует косвенные текстуры (кадр %u, стадий %d) — не реализовано", s_frames, (int)((BP[0x00] >> 16) & 7));
		if (((BP[0xF5] >> 2) & 3) && wz++ < 1) rt_log("GL: игра использует z-текстуры (кадр %u) — не реализовано", s_frames);
	}
	memcpy(b.ub, g_ub, sizeof g_ub);
	g_ubdirty = 0; g_gx_dirty = 0;
	b.prim = (uint8_t)prim; b.stride = (uint8_t)(VBASE + 8 * nt);
	if (g_segstride != b.stride) { g_segstride = b.stride; q_vn = (q_vn + 15) & ~15u; g_segoff = q_vn; }
	b.voff = g_segoff; g_nt = nt;
	if (keep && q_bn && g_open) {               /* состояние вернулось к прежнему — продолжаем тот же вызов */
		prev = &q_b[q_bn - 1]; b.first = prev->first; b.count = prev->count;
		if (!memcmp(&b, prev, sizeof b)) return;
	}
	b.first = q_in; b.count = 0;
	q_b[q_bn++] = b; g_open = 1;
}

static void gl_draw(uint8_t op, const uint8_t* data, uint32_t count, uint32_t vsize) {
	int vat = op & 7, pc = (op >> 3) & 7;                  /* 0,1 quads, 2 tri, 3 strip, 4 fan, 5 lines, 6 linestrip, 7 points */
	int prim = pc < 5 ? 0 : pc < 7 ? 1 : 2;
	if (count < (prim == 0 ? 3u : prim == 1 ? 2u : 1u)) return;
	if (prim == 0 && ((BP[0x00] >> 14) & 3) == 3) return;
	efb_init();
	uint64_t t0 = real_ns(), f0 = s_pf_flush;
	if (g_gx_dirty & GXD_CP) memset(g_plok, 0, sizeof g_plok);
	if (!g_plok[vat]) plan_build(vat);
	int nt = 0; for (int i = 0; i < 8; i++) if ((CP[0x60] >> (2 * i)) & 3) nt = i + 1;
	if (q_vn + count * (VBASE + 64) + 64 > QV_MAX || q_in + count * 3 > QI_MAX || q_un + 16384 > QU_MAX || q_bn + 1 > QB_MAX) gl_flush();
	if (!g_open || (g_gx_dirty & ~GXD_CP) || nt != g_nt || q_b[q_bn - 1].prim != prim) batch_open(prim, nt);
	g_gx_dirty = 0;
	Batch_* b = &q_b[q_bn - 1]; int st = b->stride;
	decode_fast(vat, data, count, vsize, q_v + q_vn, st);
#ifdef GX_DECODE_CHECK
	decode_check(vat, data, count, vsize, q_v + q_vn, st);
#endif
	uint32_t v = (q_vn - b->voff) / (uint32_t)st, *ix = q_i + q_in, n = 0;
	q_vn += count * (uint32_t)st; st_verts += count;
	switch (pc) {
	case 0: case 1: for (uint32_t i = 0; i + 3 < count; i += 4) { ix[n++] = v + i; ix[n++] = v + i + 1; ix[n++] = v + i + 2; ix[n++] = v + i; ix[n++] = v + i + 2; ix[n++] = v + i + 3; } break;
	case 2: for (; n < count / 3 * 3; n++) ix[n] = v + n; break;
	case 3: for (uint32_t i = 0; i + 2 < count; i++) { ix[n++] = v + i + (i & 1); ix[n++] = v + i + !(i & 1); ix[n++] = v + i + 2; } break;
	case 4: for (uint32_t i = 1; i + 1 < count; i++) { ix[n++] = v; ix[n++] = v + i; ix[n++] = v + i + 1; } break;
	case 5: for (; n < (count & ~1u); n++) ix[n] = v + n; break;
	case 6: for (uint32_t i = 0; i + 1 < count; i++) { ix[n++] = v + i; ix[n++] = v + i + 1; } break;
	default: for (; n < count; n++) ix[n] = v + n; break;
	}
	q_in += n; b->count += n;
	s_pf_draw += real_ns() - t0 - (s_pf_flush - f0);
}

/* ================================================================== исполнение очереди */
static GLenum bfac(int f, int src, int ha, int dual) {
	switch (f) {
	case 0: return GL_ZERO; case 1: return GL_ONE;
	case 2: return src ? GL_DST_COLOR : GL_SRC_COLOR; case 3: return src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
	case 4: return dual ? GL_SRC1_ALPHA : GL_SRC_ALPHA; case 5: return dual ? GL_ONE_MINUS_SRC1_ALPHA : GL_ONE_MINUS_SRC_ALPHA;
	case 6: return ha ? GL_DST_ALPHA : GL_ONE; default: return ha ? GL_ONE_MINUS_DST_ALPHA : GL_ZERO;
	}
}

/* Кольцо из трёх больших кусков вместо выделения буфера на каждый сброс. Кусок используется снова,
 * когда видеокарта его дочитала (fence). */
#define CK_N 3
#define CK_V (16u << 20)
#define CK_I (QI_MAX * 4u)
#define CK_U (8u << 20)
static GLsync g_ckf[CK_N]; static uint32_t g_ck, g_cv, g_ci, g_cu;
static void up_put(GLenum tgt, GLuint id, uint32_t off, const void* data, uint32_t n) {
	gl.BindBuffer(tgt, id); if (!n) return;
	void* p = gl.MapBufferRange(tgt, (GLintptr)off, (GLsizeiptr)n, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
	if (!p) { static int w; if (!w++) rt_log("GL: буфер не отображается в память"); return; }
	memcpy(p, data, n); gl.UnmapBuffer(tgt);
}
static void upload(uint32_t* vb, uint32_t* ib, uint32_t* ub) {
	uint32_t in = q_in * 4;
	if (g_cv + q_vn > CK_V || g_ci + in > CK_I || g_cu + q_un > CK_U) {
		g_ckf[g_ck] = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		g_ck = (g_ck + 1) % CK_N; g_cv = g_ci = g_cu = 0;
		if (g_ckf[g_ck]) {
			uint64_t t0 = real_ns();
			while (gl.ClientWaitSync(g_ckf[g_ck], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull) == GL_TIMEOUT_EXPIRED) {}
			gl.DeleteSync(g_ckf[g_ck]); g_ckf[g_ck] = 0; s_pf_wait += real_ns() - t0;
		}
	}
	uint64_t t0 = real_ns();
	*vb = g_ck * CK_V + g_cv; *ib = g_ck * CK_I + g_ci; *ub = g_ck * CK_U + g_cu;
	up_put(GL_ARRAY_BUFFER, g_vbo, *vb, q_v, q_vn); up_put(GL_ELEMENT_ARRAY_BUFFER, g_ibo, *ib, q_i, in); up_put(GL_UNIFORM_BUFFER, g_ubo, *ub, q_u, q_un);
	g_cv = (g_cv + q_vn + 255) & ~255u; g_ci = (g_ci + in + 255) & ~255u; g_cu = (g_cu + q_un + 255) & ~255u;
	s_pf_up += real_ns() - t0;
}

static void gl_flush(void) {
	st_flush++;
	if (!q_bn) { q_vn = q_un = q_in = 0; g_open = 0; g_ubdirty = ~0u; g_segstride = 0; return; }
	uint64_t t0 = real_ns();
	gl.BindVertexArray(g_vao); gl.BindProgramPipeline(g_pipe); gl.BindFramebuffer(GL_FRAMEBUFFER, g_fbo);
	gl.Viewport(0, 0, s_ew, s_eh); gl.Enable(GL_SCISSOR_TEST); gl.Enable(GL_CLIP_DISTANCE0); gl.Enable(GL_DEPTH_CLAMP);
	uint32_t vb, ib, ub; upload(&vb, &ib, &ub);
	static const uint32_t usz[UB_N] = { 66 * 16, 34 * 16, 66 * 16, 40 * 16, 8 * 16, sizeof(FUbo) };
	const Batch_* p = NULL; int at_n = 0; GLuint tex[8], smp[8]; memset(tex, 0xFF, sizeof tex); memset(smp, 0xFF, sizeof smp);
	for (uint32_t i = 0; i < q_bn; i++) {
		const Batch_* b = &q_b[i];
		if (!b->count || b->sw <= 0 || b->sh <= 0) continue;
		if (!p || p->vs != b->vs) gl.UseProgramStages(g_pipe, GL_VERTEX_SHADER_BIT, b->vs);
		if (!p || p->fs != b->fs) gl.UseProgramStages(g_pipe, GL_FRAGMENT_SHADER_BIT, b->fs);
		for (int k = 0; k < UB_N; k++) if (!p || p->ub[k] != b->ub[k]) gl.BindBufferRange(GL_UNIFORM_BUFFER, (GLuint)k, g_ubo, ub + b->ub[k], usz[k]);
		for (int k = 0; k < 8; k++) if (b->tex[k]) {
			if (tex[k] != b->tex[k]) { gl.ActiveTexture(GL_TEXTURE0 + (GLenum)k); gl.BindTexture(GL_TEXTURE_2D, b->tex[k]); tex[k] = b->tex[k]; }
			if (smp[k] != b->smp[k]) { gl.BindSampler((GLuint)k, b->smp[k]); smp[k] = b->smp[k]; }
		}
		if (!p || p->voff != b->voff || p->stride != b->stride) {
			gl.BindVertexBuffer(0, g_vbo, vb + b->voff, b->stride); int nt = (b->stride - VBASE) / 8;
			if (!p) at_n = 8;
			if (!p) for (int k = 0; k < 8; k++) gl.EnableVertexAttribArray((GLuint)(7 + k));
			while (at_n > nt) gl.DisableVertexAttribArray((GLuint)(7 + --at_n));
			while (at_n < nt) gl.EnableVertexAttribArray((GLuint)(7 + at_n++));
		}
		if (!p || p->sx != b->sx || p->sy != b->sy || p->sw != b->sw || p->sh != b->sh) gl.Scissor(b->sx, b->sy, b->sw, b->sh);
		if (!p || p->cull != b->cull || p->ccw != b->ccw) {
			if (b->cull) { gl.Enable(GL_CULL_FACE); gl.CullFace(b->cull == 1 ? GL_BACK : GL_FRONT); } else gl.Disable(GL_CULL_FACE);
			gl.FrontFace(b->ccw ? GL_CCW : GL_CW);
		}
		if (!p || p->zm != b->zm) {
			if (b->zm & 1) gl.Enable(GL_DEPTH_TEST); else gl.Disable(GL_DEPTH_TEST);
			gl.DepthFunc(GL_NEVER + ((b->zm >> 1) & 7)); gl.DepthMask((b->zm & 0x11) == 0x11);
		}
		if (!p || p->bm != b->bm || p->dsta != b->dsta || p->has_alpha != b->has_alpha) {
			uint32_t bm = b->bm; int cw = (bm >> 3) & 1, aw = ((bm >> 4) & 1) && b->has_alpha;
			if ((bm & 3) == 2 && ((bm >> 12) & 15) == 5) cw = aw = 0;       /* логическая операция NOOP */
			gl.ColorMask((GLboolean)cw, (GLboolean)cw, (GLboolean)cw, (GLboolean)aw);
			if (bm & 1) {
				gl.Enable(GL_BLEND); int da = (b->dsta >> 8) & 1;
				if (bm & 0x800) { gl.BlendEquation(GL_FUNC_REVERSE_SUBTRACT); gl.BlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE); }
				else {
					int sf = (bm >> 8) & 7, df = (bm >> 5) & 7, dual = da && (sf == 4 || sf == 5 || df == 4 || df == 5);
					GLenum s = bfac(sf, 1, b->has_alpha, dual), d = bfac(df, 0, b->has_alpha, dual);
					gl.BlendEquation(GL_FUNC_ADD); gl.BlendFuncSeparate(s, d, da ? GL_ONE : s, da ? GL_ZERO : d);
				}
			} else gl.Disable(GL_BLEND);
		}
		gl.DrawElements(b->prim == 0 ? GL_TRIANGLES : b->prim == 1 ? GL_LINES : GL_POINTS, (GLsizei)b->count, GL_UNSIGNED_INT, (const void*)(uintptr_t)(ib + b->first * 4));
		p = b; st_batches++;
	}
	q_vn = q_un = q_in = q_bn = 0; g_open = 0; g_ubdirty = ~0u; g_segstride = 0;
	s_pf_flush += real_ns() - t0;
}

/* ================================================================== копии и вывод */
static GLuint g_bvs, g_bfs, g_near, g_lin;

/* Прямоугольник текстуры src (r: x, y, ширина, высота в долях) -> вся цель dst (0 — окно, вьюпорт уже задан).
 * mode: 0–15 формат копии цвета, +32 яркость, +64 без альфы, 16–19 глубина, 20/21 палитра, 22 кадр как есть */
static void blit_pass(GLuint src, GLuint dst, int dw, int dh, const float r[4], int mode, GLuint pal) {
	gl.BindVertexArray(g_vaoe); gl.BindProgramPipeline(g_pipe);
	gl.UseProgramStages(g_pipe, GL_VERTEX_SHADER_BIT, g_bvs); gl.UseProgramStages(g_pipe, GL_FRAGMENT_SHADER_BIT, g_bfs);
	if (dst) { gl.BindFramebuffer(GL_FRAMEBUFFER, g_fbo2); gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0); gl.Viewport(0, 0, dw, dh); }
	gl.Disable(GL_SCISSOR_TEST); gl.Disable(GL_BLEND); gl.Disable(GL_DEPTH_TEST); gl.Disable(GL_CULL_FACE); gl.Disable(GL_CLIP_DISTANCE0); gl.ColorMask(1, 1, 1, 1);
	if (pal) { gl.ActiveTexture(GL_TEXTURE1); gl.BindTexture(GL_TEXTURE_2D, pal); gl.BindSampler(1, g_near); }
	gl.ActiveTexture(GL_TEXTURE0); gl.BindTexture(GL_TEXTURE_2D, src); gl.BindSampler(0, (mode >= 16 && mode < 22) ? g_near : g_lin);
	gl.ProgramUniform4f(g_bvs, 0, r[0], r[1], r[2], r[3]); gl.ProgramUniform4i(g_bfs, 1, mode, 0, 0, 0);
	gl.DrawArrays(GL_TRIANGLES, 0, 3);
}

static void gl_clear(int x, int y, int w, int h) {
	uint32_t bm = BP[0x41]; int ha = (BP[0x43] & 7) == 1, cw = (bm >> 3) & 1, aw = ((bm >> 4) & 1) && ha, zw = (BP[0x40] >> 4) & 1;
	gl.BindFramebuffer(GL_FRAMEBUFFER, g_fbo); gl.Enable(GL_SCISSOR_TEST);
	gl.Scissor(sclx(x), scly(y), sclx(x + w) - sclx(x), scly(y + h) - scly(y));
	gl.ColorMask((GLboolean)cw, (GLboolean)cw, (GLboolean)cw, (GLboolean)aw); gl.DepthMask((GLboolean)zw);
	gl.ClearColor((float)(BP[0x4F] & 255) / 255.f, (float)((BP[0x50] >> 8) & 255) / 255.f, (float)(BP[0x50] & 255) / 255.f, (float)((BP[0x4F] >> 8) & 255) / 255.f);
	gl.ClearDepth((double)(BP[0x51] & 0xFFFFFF) / 16777215.0);
	gl.Clear((cw || aw ? GL_COLOR_BUFFER_BIT : 0) | (zw ? GL_DEPTH_BUFFER_BIT : 0));
}

static void out_rect(float asp, int* x, int* y, int* w, int* h) {
	*w = g_ww; *h = (int)(g_ww / asp + 0.5f); if (*h > g_wh) { *h = g_wh; *w = (int)(g_wh * asp + 0.5f); }
	*x = (g_ww - *w) / 2; *y = (g_wh - *h) / 2;
}
/* Без окна (ПК) тот же вывод 1280x720 рисуется в текстуру и читается обратно в present */
static GLuint g_ofbo;
static void out_present(void) {
	if (g_window) { uint64_t t0 = real_ns(); rt_host_gl_swap(); s_pf_swap += real_ns() - t0; return; }
	if (!s_present) return;
	static uint32_t *up, *px; if (!px) { up = (uint32_t*)malloc((size_t)g_ww * g_wh * 4); px = (uint32_t*)malloc((size_t)g_ww * g_wh * 4); }
	gl.BindFramebuffer(GL_FRAMEBUFFER, g_ofbo); gl.ReadPixels(0, 0, g_ww, g_wh, GL_RGBA, GL_UNSIGNED_BYTE, up);
	gl.BindFramebuffer(GL_FRAMEBUFFER, g_fbo);
	for (int y = 0; y < g_wh; y++) memcpy(px + (size_t)y * g_ww, up + (size_t)(g_wh - 1 - y) * g_ww, (size_t)g_ww * 4);
	s_aspect = (float)g_ww / g_wh; s_present(px, g_ww, g_wh);
}
static void to_window(GLuint src, const float r[4], float asp) {
	if (!g_window && !g_ofbo) {
		GLuint t; gl.GenTextures(1, &t); tex_bind_edit(t);
		gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_ww, g_wh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		gl.GenFramebuffers(1, &g_ofbo); gl.BindFramebuffer(GL_FRAMEBUFFER, g_ofbo); gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
	}
	int x, y, w, h; out_rect(asp, &x, &y, &w, &h);
	gl.BindFramebuffer(GL_FRAMEBUFFER, g_window ? 0 : g_ofbo); gl.Disable(GL_SCISSOR_TEST); gl.ColorMask(1, 1, 1, 1); gl.ClearColor(0, 0, 0, 1); gl.Clear(GL_COLOR_BUFFER_BIT);
	gl.Viewport(x, y, w, h);
	float f[4] = { r[0], r[1] + r[3], r[2], -r[3] };       /* строка 0 окна — внизу */
	blit_pass(src, 0, 0, 0, f, 22, 0);
	out_present();
}

/* кадр, который процессор записал прямо в XFB (видеоролик) */
static void gl_show_pixels(const uint32_t* px, int w, int h) {
	static GLuint t; if (!t) gl.GenTextures(1, &t);
	gl_flush();
	tex_bind_edit(t); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
	float r[4] = { 0, 0, 1, 1 }; to_window(t, r, 4.f / 3.f);
}

static void gl_perf(void) {
	static int n, on = -1; if (on < 0) on = getenv("TC_PERF") != NULL;
	static uint64_t last;
	if (++n < 300 && !(on && n >= 30)) return;
	uint64_t now = real_ns();
	rt_log("GL: %.1f к/с, на кадр: отрисовок %u, сбросов %u, вершин %u, новых текстур %.1f (%u КБ); шейдеров всего %d+%d, текстур %d; мс: разбор %.1f, вызовы GL %.1f, показ %.1f, GPU ждал игру %.1f, игра ждала GPU %.1f; загрузка %.1f, ждали видеокарту %.1f; игра простаивала %u%%",
		last ? n * 1e9 / (double)(now - last) : 0.0, st_batches / n, st_flush / n, st_verts / n, (double)st_tex / n, st_texb / n / 1024, g_nvs, g_nfs, g_txn, s_pf_draw * 1e-6 / n, s_pf_flush * 1e-6 / n,
		s_pf_swap * 1e-6 / n, g_gx_idle_ns * 1e-6 / n, g_gx_full_ns * 1e-6 / n, s_pf_up * 1e-6 / n, s_pf_wait * 1e-6 / n, last ? (unsigned)(g_guest_idle_ns * 100 / (now - last)) : 0);
	extern void rt_wait_report(int frames); extern uint32_t g_gx_wakes; static uint32_t pw;
	rt_log("  побудок GPU %.0f на кадр", (double)(g_gx_wakes - pw) / n); pw = g_gx_wakes; rt_wait_report(n);
	s_pf_swap = g_gx_idle_ns = g_gx_full_ns = s_pf_up = s_pf_wait = 0; g_guest_idle_ns = 0;
	last = now; n = 0; st_batches = st_flush = st_verts = st_tex = st_texb = 0; s_pf_draw = s_pf_flush = 0;
	GLenum e = gl.GetError(); static int en; if (e && en++ < 10) rt_log("GL: ошибка 0x%X", e);
}

static void gl_copy(uint32_t val) {
	int sx = BP[0x49] & 0x3FF, sy = (BP[0x49] >> 10) & 0x3FF, w = (BP[0x4A] & 0x3FF) + 1, h = ((BP[0x4A] >> 10) & 0x3FF) + 1;
	uint32_t dst = ((BP[0x4B] & 0xFFFFFF) << 5) & GUEST_MEM_MASK;
	gl_flush();
	float r[4] = { (float)sclx(sx) / s_ew, (float)scly(sy) / s_eh, (float)sclx(w) / s_ew, (float)scly(h) / s_eh };
	if (val & 0x4000) {                     /* кадр готов */
		uint32_t stride = (BP[0x4D] & 0x3FF) * 32; if (!stride) stride = (uint32_t)w * 2;
		{ static int n, pw, ph; if ((w != pw || h != ph) && n++ < 12) { pw = w; ph = h; rt_log("GX: копия кадра %d,%d %dx%d -> 0x%08X (кадр %u)", sx, sy, w, h, dst, s_frames); } }
		xfb_copied(dst, stride * (uint32_t)h);
		s_aspect = s_main_view && g_set.widescreen ? 16.f / 9.f : 4.f / 3.f; s_main_view = 0;
		s_frames++; g_epoch++; g_gx_dirty |= GXD_BP;
		gl_perf();
		to_window(g_col, r, s_aspect);
	} else {
		int f = (val >> 3) & 15, fmt = (f >> 1) | ((f & 1) << 3), half = (val >> 9) & 1, depth = (BP[0x43] & 7) == 3, inten = (val >> 15) & 1;
		if (half) { w /= 2; h /= 2; }
		int tf = fmt == 0 ? 0 : fmt == 6 ? 6 : (fmt == 1 || fmt == 2 || (fmt >= 7 && fmt <= 10)) ? 1 : 3;
		size_t bytes = tex_bytes(tf, w, h); GTex* t = NULL;
		for (int i = 0; i < g_txn; i++) {   /* всё, что лежало в этой памяти, устарело */
			GTex* q = &g_tx[i];
			if (!q->live || q->addr >= dst + bytes || q->addr + q->bytes <= dst || (q->addr & 0x80000000u)) continue;
			if (q->rt && q->addr == dst && q->w == w && q->h == h) { t = q; continue; }
			gl.DeleteTextures(1, &q->id); q->id = 0; q->live = 0; q->addr = 0xFFFFFFFF;
		}
		int dw = sclx(w), dh = scly(h);
		if (!t) {
			t = gt_new(dst); t->rt = 1; t->w = (uint16_t)w; t->h = (uint16_t)h; t->levels = 1;
			tex_bind_edit(t->id); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, dw, dh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		}
		t->bytes = bytes; t->cfmt = (uint8_t)fmt; t->hash = probe_mem(dst, bytes); t->epoch = g_epoch; t->used = s_frames;
		int mode = depth ? (fmt == 6 ? 16 : fmt == 3 || fmt == 11 ? 17 : fmt == 9 ? 18 : fmt == 10 ? 19 : 23) : fmt | (inten && (fmt <= 3 || fmt == 8) ? 32 : 0) | ((BP[0x43] & 7) != 1 ? 64 : 0);
		{ static uint32_t seen; uint32_t bit = 1u << (depth ? 16 + (fmt & 15) : fmt); if (!(seen & bit)) { seen |= bit; rt_log("GL: копия EFB в текстуру: формат %d%s, %dx%d%s (кадр %u)", fmt, depth ? " (глубина)" : "", w, h, half ? ", вдвое меньше" : "", s_frames); } }
		blit_pass(depth ? g_dep : g_col, t->id, dw, dh, r, mode, 0);
		g_gx_dirty |= GXD_BP;
	}
	if (val & 0x800) gl_clear(sx, sy, (BP[0x4A] & 0x3FF) + 1, ((BP[0x4A] >> 10) & 0x3FF) + 1);
}

static const char k_bvs[] =
"#version 430 core\nlayout(location=0) uniform vec4 r; out gl_PerVertex { vec4 gl_Position; }; layout(location=0) out vec2 uv;\n"
"void main(){ vec2 p=vec2(float((gl_VertexID&1)<<1),float(gl_VertexID&2)); uv=r.xy+p*r.zw; gl_Position=vec4(p*2.0-1.0,0.0,1.0); }\n";
static const char k_bfs[] =
"#version 430 core\nlayout(binding=0) uniform sampler2D S; layout(binding=1) uniform sampler2D P; layout(location=1) uniform ivec4 md; layout(location=0) in vec2 uv; layout(location=0) out vec4 O;\n"
"vec4 z(float a,float b,float c,float d){ return vec4(a,b,c,d)/255.0; }\n"
"void main(){ int m=md.x; vec4 c=texture(S,uv);\n"
"if(m==22){ O=vec4(c.rgb,1.0); return; }\n"
"if(m==20||m==21){ int i=int(c.r*255.0+0.5); if(m==21) i=i>>4; O=texelFetch(P,ivec2(i,0),0); return; }\n"
"if(m>=16&&m<32){ int v=int(c.r*16777215.0+0.5); float h=float((v>>16)&255), g=float((v>>8)&255), l=float(v&255);\n"
" if(m==16) O=z(h,g,l,255.0); else if(m==17) O=z(g,g,g,h); else if(m==18) O=z(g,g,g,g); else if(m==19) O=z(l,l,l,l); else O=z(h,h,h,h); return; }\n"
"if((m&64)!=0) c.a=1.0;\n"
"if((m&32)!=0) c.rgb=vec3((66.0*c.r+129.0*c.g+25.0*c.b)/256.0+16.0/255.0);\n"
"switch(m&15){ case 0: case 1: case 8: O=c.rrrr; break; case 2: case 3: O=vec4(c.rrr,c.a); break; case 4: O=vec4(c.rgb,1.0); break; case 5: case 6: O=c; break;\n"
"case 7: O=c.aaaa; break; case 9: O=c.gggg; break; case 10: O=c.bbbb; break; case 11: O=vec4(c.ggg,c.r); break; default: O=vec4(c.bbb,c.g); break; } }\n";

static int gl_init(void) {
	if (rt_host_gl_create() != 0) return -1;
#define X(T, n) if (!(gl.n = (T)rt_host_gl_proc("gl" #n))) { rt_log("GL: нет функции gl" #n); return -1; }
	GLF(X)
#undef X
	rt_log("GL: %s, %s", (const char*)gl.GetString(GL_RENDERER), (const char*)gl.GetString(GL_VERSION));
	s_gl_on = 1; efb_init();
	g_window = rt_host_gl_window(&g_ww, &g_wh);
	q_v = (uint8_t*)malloc(QV_MAX); q_u = (uint8_t*)malloc(QU_MAX); q_i = (uint32_t*)malloc(QI_MAX * 4); q_b = (Batch_*)malloc(sizeof(Batch_) * QB_MAX);
	if (!q_v || !q_u || !q_i || !q_b) { rt_log("GL: не хватает памяти"); return -1; }
	for (int i = 0; i < 1024; i++) g_txh[i] = -1;
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1); gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
	gl.GenTextures(1, &g_col); gl.GenTextures(1, &g_dep);
	tex_bind_edit(g_col); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, s_ew, s_eh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	tex_bind_edit(g_dep); gl.TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, s_ew, s_eh, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL); gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	gl.GenFramebuffers(1, &g_fbo); gl.GenFramebuffers(1, &g_fbo2);
	gl.BindFramebuffer(GL_FRAMEBUFFER, g_fbo);
	gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_col, 0); gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, g_dep, 0);
	if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { rt_log("GL: буфер кадра не собрался"); return -1; }
	gl.ClearColor(0, 0, 0, 0); gl.ClearDepth(1.0); gl.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	gl.GenBuffers(1, &g_vbo); gl.GenBuffers(1, &g_ibo); gl.GenBuffers(1, &g_ubo);
	gl.BindBuffer(GL_ARRAY_BUFFER, g_vbo); gl.BufferData(GL_ARRAY_BUFFER, CK_N * CK_V, NULL, GL_STREAM_DRAW);
	gl.BindBuffer(GL_UNIFORM_BUFFER, g_ubo); gl.BufferData(GL_UNIFORM_BUFFER, CK_N * CK_U, NULL, GL_STREAM_DRAW);
	gl.BindBuffer(GL_COPY_WRITE_BUFFER, g_ibo); gl.BufferData(GL_COPY_WRITE_BUFFER, CK_N * CK_I, NULL, GL_STREAM_DRAW);   /* не трогая VAO */
	gl.GenVertexArrays(1, &g_vaoe); gl.GenVertexArrays(1, &g_vao); gl.BindVertexArray(g_vao);
	gl.VertexAttribFormat(0, 3, GL_FLOAT, 0, 0); gl.VertexAttribFormat(1, 3, GL_SHORT, 1, 12); gl.VertexAttribIFormat(2, 1, GL_UNSIGNED_SHORT, 18);
	gl.VertexAttribIFormat(3, 4, GL_UNSIGNED_BYTE, 20); gl.VertexAttribIFormat(4, 4, GL_UNSIGNED_BYTE, 24);
	gl.VertexAttribFormat(5, 4, GL_UNSIGNED_BYTE, 0, 28); gl.VertexAttribFormat(6, 4, GL_UNSIGNED_BYTE, 0, 32);
	for (GLuint i = 0; i < 8; i++) gl.VertexAttribFormat(7 + i, 2, GL_FLOAT, 0, VBASE + 8 * i);
	for (GLuint i = 0; i < 15; i++) { gl.VertexAttribBinding(i, 0); if (i < 7) gl.EnableVertexAttribArray(i); }
	gl.GenProgramPipelines(1, &g_pipe);
	gl.GenSamplers(1, &g_near); gl.GenSamplers(1, &g_lin);
	for (int i = 0; i < 2; i++) {
		GLuint s = i ? g_lin : g_near; GLint f = i ? GL_LINEAR : GL_NEAREST;
		gl.SamplerParameteri(s, GL_TEXTURE_MIN_FILTER, f); gl.SamplerParameteri(s, GL_TEXTURE_MAG_FILTER, f);
		gl.SamplerParameteri(s, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); gl.SamplerParameteri(s, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
	gl.Enable(GL_PROGRAM_POINT_SIZE);
	g_bvs = compile(GL_VERTEX_SHADER, k_bvs); g_bfs = compile(GL_FRAGMENT_SHADER, k_bfs);
	return 0;
}
