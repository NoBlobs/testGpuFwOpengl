// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * The EGL context, programs, render targets, result checks and child processes
 * shared by every test.
 */
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "battery.h"

const char *result_name(enum result r)
{
	switch (r) {
	case R_PASS: return "PASS";
	case R_MISMATCH: return "FAIL";
	case R_TIMEOUT: return "TIMEOUT";
	case R_LOST: return "LOST";
	case R_SETUP: return "ERROR";
	case R_SKIP: return "SKIP";
	}
	return "?";
}

double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

void sleep_ms(uint32_t ms)
{
	struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };

	nanosleep(&t, nullptr);
}

enum result fail(struct gl *g, enum result r, const char *fmt, ...)
{
	va_list ap;

	if (g->o->verbose >= 0) {
		fprintf(stderr, PROG ": %s: ", g->test ? g->test : "init");
		va_start(ap, fmt);
		vfprintf(stderr, fmt, ap);
		va_end(ap);
		fputc('\n', stderr);
	}
	if (r == R_LOST)
		g->lost = true;
	if (g->err == R_PASS)
		g->err = r;
	return g->err;
}

/* ------------------------------------------------------------ context */
static bool in_list(const char *list, const char *name)
{
	size_t n = strlen(name);

	for (const char *p = list; p && (p = strstr(p, name)); p += n)
		if ((p == list || p[-1] == ' ') && (p[n] == ' ' || !p[n]))
			return true;
	return false;
}

bool egl_ext(EGLDisplay d, const char *name)
{
	return in_list(eglQueryString(d, EGL_EXTENSIONS), name);
}

bool gl_ext(const char *name)
{
	GLint n = 0;

	glGetIntegerv(GL_NUM_EXTENSIONS, &n);
	for (GLint i = 0; i < n; i++)
		if (!strcmp((const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i), name))
			return true;
	return false;
}

static GLenum reset_status(void)
{
	typedef GLenum (GL_APIENTRY *fn_t)(void);
	static _Atomic(fn_t) fn;
	fn_t f = fn;

	if (!f) {
		f = (fn_t)(void (*)(void))eglGetProcAddress(
			GLES ? "glGetGraphicsResetStatusEXT" : "glGetGraphicsResetStatusARB");
		fn = f;
	}
	return f ? f() : GL_NO_ERROR;
}

static enum result make_context(struct gl *g, EGLContext share)
{
	EGLint a[24];
	int n = 0;

	if (!eglBindAPI(GLES ? EGL_OPENGL_ES_API : EGL_OPENGL_API))
		return fail(g, R_SETUP, "eglBindAPI failed (0x%x)", eglGetError());
	g->has_priority = egl_ext(g->dpy, "EGL_IMG_context_priority");

#define ATTR(k, v) (a[n++] = (k), a[n++] = (v))
	ATTR(EGL_CONTEXT_MAJOR_VERSION, 3);
	ATTR(EGL_CONTEXT_MINOR_VERSION, GLES ? 1 : 3);
	if (g->o->priority && g->has_priority)
		ATTR(EGL_CONTEXT_PRIORITY_LEVEL_IMG,
		     g->o->priority == PRIO_LOW ? EGL_CONTEXT_PRIORITY_LOW_IMG :
		     g->o->priority == PRIO_HIGH ? EGL_CONTEXT_PRIORITY_HIGH_IMG :
		     EGL_CONTEXT_PRIORITY_MEDIUM_IMG);
#if GLES
	if (egl_ext(g->dpy, "EGL_EXT_create_context_robustness")) {
		ATTR(EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT,
		     EGL_LOSE_CONTEXT_ON_RESET_EXT);
		if (g->o->robust)
			ATTR(EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT, EGL_TRUE);
	}
#else
	ATTR(EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT);
	ATTR(EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY, EGL_LOSE_CONTEXT_ON_RESET);
	if (g->o->robust)
		ATTR(EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE);
#endif
	a[n] = EGL_NONE;
#undef ATTR
	g->ctx = eglCreateContext(g->dpy, EGL_NO_CONFIG_KHR, share, a);
	if (g->ctx == EGL_NO_CONTEXT)
		return fail(g, R_SETUP, "eglCreateContext failed (0x%x)", eglGetError());
	if (!eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx))
		return fail(g, R_SETUP, "eglMakeCurrent failed (0x%x)", eglGetError());

	snprintf(g->renderer, sizeof(g->renderer), "%s", (const char *)glGetString(GL_RENDERER));
	g->has_compute = GLES || gl_ext("GL_ARB_compute_shader");

	GLuint vao;

	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glDisable(GL_DITHER);
	if (g->o->verbose > 0)
		fprintf(stderr, PROG ": %s, %s\n", g->renderer,
			(const char *)glGetString(GL_VERSION));
	return gl_check(g, "context");
}

enum result gl_init(struct gl *g, const struct opts *o)
{
	*g = (struct gl){ .o = o, .terminate = true };

	if (o->device < 0) {
		g->dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY,
					       nullptr);
	} else {
		PROC(PFNEGLQUERYDEVICESEXTPROC, eglQueryDevicesEXT);
		EGLDeviceEXT devs[16];
		EGLint n = 0;

		if (!p_eglQueryDevicesEXT || !p_eglQueryDevicesEXT(16, devs, &n) || o->device >= n)
			return fail(g, R_SETUP, "no EGL device %d (%d found)", o->device, n);
		g->dpy = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devs[o->device], nullptr);
	}
	if (g->dpy == EGL_NO_DISPLAY || !eglInitialize(g->dpy, nullptr, nullptr)) {
		g->dpy = EGL_NO_DISPLAY;
		return fail(g, R_SETUP, "no EGL display (0x%x)", eglGetError());
	}
	return make_context(g, EGL_NO_CONTEXT);
}

enum result gl_init_on(struct gl *g, const struct gl *base, bool share)
{
	*g = (struct gl){ .o = base->o, .dpy = base->dpy, .test = base->test };
	return make_context(g, share ? base->ctx : EGL_NO_CONTEXT);
}

enum result gl_init_dpy(struct gl *g)
{
	return make_context(g, EGL_NO_CONTEXT);
}

void gl_fini(struct gl *g)
{
	if (g->dpy == EGL_NO_DISPLAY)
		return;
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (g->ctx != EGL_NO_CONTEXT)
		eglDestroyContext(g->dpy, g->ctx);
	if (g->terminate)
		eglTerminate(g->dpy);
	eglReleaseThread();
	g->dpy = EGL_NO_DISPLAY;
	g->ctx = EGL_NO_CONTEXT;
}

enum result gl_check(struct gl *g, const char *what)
{
	if (!g->lost && reset_status() != GL_NO_ERROR)
		return fail(g, R_LOST, "%s: the context was reset", what);
	for (int i = 0; i < 8; i++) {
		GLenum e = glGetError();

		if (e == GL_NO_ERROR)
			break;
		if (e == GL_CONTEXT_LOST)
			return fail(g, R_LOST, "%s: the context was lost", what);
		fail(g, R_SETUP, "%s: GL error 0x%x", what, e);
	}
	return g->err;
}

enum result sync_wait(struct gl *g, GLsync s, const char *what)
{
	GLuint64 t = (GLuint64)OPT(g->o->timeout_s, 60) * 1000000000ull;
	GLenum r = glClientWaitSync(s, GL_SYNC_FLUSH_COMMANDS_BIT, t);

	glDeleteSync(s);
	if (r == GL_TIMEOUT_EXPIRED)
		return fail(g, R_TIMEOUT, "%s: fence timeout", what);
	return gl_check(g, what);
}

enum result gl_finish(struct gl *g, const char *what)
{
	GLsync s = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

	if (!s)
		return gl_check(g, what);
	return sync_wait(g, s, what);
}

/* ------------------------------------------------------------ programs */
const char VS_FULL[] =
	"void main() {\n"
	"	vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));\n"
	"	gl_Position = vec4(p - 1.0, 0.0, 1.0);\n"
	"}\n";

const char FS_LCG[] =
	"uniform uint seed, iters;\n"
	"layout(location = 0) out vec4 o;\n"
	"void main() {\n"
	"	uvec2 p = uvec2(gl_FragCoord.xy);\n"
	"	uint x = (p.x + p.y * 4096u) ^ seed;\n"
	"	for (uint i = 0u; i < iters; i++) x = x * 1664525u + 1013904223u;\n"
	"	o = vec4(uvec4(x, x >> 8, x >> 16, x >> 24) & 255u) / 255.0;\n"
	"}\n";

const char FS_COLOR[] =
	"uniform vec4 color;\n"
	"layout(location = 0) out vec4 o;\n"
	"void main() { o = color; }\n";

void draw_full(void)
{
	glDrawArrays(GL_TRIANGLES, 0, 3);
}

static GLuint shader(struct gl *g, GLenum type, const char *ext, const char *src)
{
	const char *s[] = { GLSL_VERSION, ext ? ext : "", GLSL_PRECISION, src };
	GLuint sh = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(sh, 4, s, nullptr);
	glCompileShader(sh);
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024] = "";

		glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
		fail(g, R_SETUP, "shader: %s\n%s", log, src);
	}
	return sh;
}

static GLuint link_prog(struct gl *g, GLuint p)
{
	GLint ok = 0;

	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[1024] = "";

		glGetProgramInfoLog(p, sizeof(log), nullptr, log);
		fail(g, R_SETUP, "link: %s", log);
		glDeleteProgram(p);
		return 0;
	}
	glUseProgram(p);
	return p;
}

static void attach(struct gl *g, GLuint p, GLenum type, const char *ext, const char *src)
{
	GLuint s = shader(g, type, ext, src);

	glAttachShader(p, s);
	glDeleteShader(s);
}

GLuint prog_ext(struct gl *g, const char *ext, const char *vs, const char *fs)
{
	GLuint p = glCreateProgram();

	attach(g, p, GL_VERTEX_SHADER, ext, vs);
	attach(g, p, GL_FRAGMENT_SHADER, ext, fs);
	return link_prog(g, p);
}

GLuint prog(struct gl *g, const char *vs, const char *fs)
{
	return prog_ext(g, nullptr, vs, fs);
}

GLuint prog_cs(struct gl *g, const char *ext, const char *cs)
{
	GLuint p = glCreateProgram();
	char e[512];

	snprintf(e, sizeof(e), "%s%s",
		 GLES ? "" : "#extension GL_ARB_compute_shader : require\n"
			     "#extension GL_ARB_shader_storage_buffer_object : require\n"
			     "#extension GL_ARB_shader_image_load_store : require\n"
			     "#extension GL_ARB_shading_language_420pack : require\n",
		 ext ? ext : "");
	attach(g, p, GL_COMPUTE_SHADER, e, cs);
	return link_prog(g, p);
}

GLuint prog_xfb(struct gl *g, const char *vs, const char *const *vars, int n)
{
	GLuint p = glCreateProgram();

	attach(g, p, GL_VERTEX_SHADER, nullptr, vs);
	attach(g, p, GL_FRAGMENT_SHADER, nullptr, FS_COLOR);
	glTransformFeedbackVaryings(p, n, vars, GL_INTERLEAVED_ATTRIBS);
	return link_prog(g, p);
}

GLint uni(GLuint p, const char *name)
{
	return p ? glGetUniformLocation(p, name) : -1;
}

/* ------------------------------------------------------------ targets */
static GLenum ds_attachment(GLenum f)
{
	return f == GL_DEPTH24_STENCIL8 || f == GL_DEPTH32F_STENCIL8 ?
	       GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
}

void tgt_bind(const struct tgt *t)
{
	glBindFramebuffer(GL_FRAMEBUFFER, t->fb);
	glViewport(0, 0, (GLsizei)t->w, (GLsizei)t->h);
}

static enum result tgt_done(struct gl *g, struct tgt *t)
{
	GLenum s = glCheckFramebufferStatus(GL_FRAMEBUFFER);

	if (s != GL_FRAMEBUFFER_COMPLETE)
		return fail(g, R_SETUP, "framebuffer %ux%u 0x%x/0x%x incomplete (0x%x)", t->w,
			    t->h, t->fmt, t->dsfmt, s);
	glViewport(0, 0, (GLsizei)t->w, (GLsizei)t->h);
	return gl_check(g, "target");
}

enum result tgt_create(struct gl *g, struct tgt *t, uint32_t w, uint32_t h, GLenum fmt,
		       GLenum dsfmt)
{
	*t = (struct tgt){ .w = w, .h = h, .layers = 1, .fmt = fmt, .dsfmt = dsfmt };
	glGenFramebuffers(1, &t->fb);
	glBindFramebuffer(GL_FRAMEBUFFER, t->fb);
	glGenTextures(1, &t->tex);
	glBindTexture(GL_TEXTURE_2D, t->tex);
	glTexStorage2D(GL_TEXTURE_2D, 1, fmt, (GLsizei)w, (GLsizei)h);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
	if (dsfmt) {
		glGenTextures(1, &t->ds);
		glBindTexture(GL_TEXTURE_2D, t->ds);
		glTexStorage2D(GL_TEXTURE_2D, 1, dsfmt, (GLsizei)w, (GLsizei)h);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glFramebufferTexture2D(GL_FRAMEBUFFER, ds_attachment(dsfmt), GL_TEXTURE_2D, t->ds, 0);
	}
	return tgt_done(g, t);
}

enum result tgt_create_ms(struct gl *g, struct tgt *t, uint32_t w, uint32_t h, GLenum fmt,
			  GLenum dsfmt, int samples)
{
	GLuint rb[2];

	*t = (struct tgt){ .w = w, .h = h, .layers = 1, .fmt = fmt, .dsfmt = dsfmt };
	glGenFramebuffers(1, &t->fb);
	glBindFramebuffer(GL_FRAMEBUFFER, t->fb);
	glGenRenderbuffers(2, rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
	glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, fmt, (GLsizei)w, (GLsizei)h);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
	if (dsfmt) {
		glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, dsfmt, (GLsizei)w,
						 (GLsizei)h);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, ds_attachment(dsfmt), GL_RENDERBUFFER,
					  rb[1]);
	}
	return tgt_done(g, t);
}

void tgt_free(struct tgt *t)
{
	glDeleteFramebuffers(1, &t->fb);
	glDeleteTextures(1, &t->tex);
	glDeleteTextures(1, &t->ds);
	*t = (struct tgt){ 0 };
}

/* ------------------------------------------------------------ checking */
static void dump_ppm(struct gl *g, const char *what, const char *kind, const uint8_t *px,
		     uint32_t w, uint32_t h, expect_fn fn, const void *ctx)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s-%s-%s.ppm", g->o->dump, g->test ? g->test : "", what,
		 kind);
	for (char *c = path + strlen(g->o->dump) + 1; *c; c++)
		if (*c == '/' || *c == ' ')
			*c = '_';
	f = fopen(path, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (uint32_t y = h; y-- > 0;)
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t *p = px + ((size_t)y * w + x) * 4;
			struct rgba e = fn(x, y, ctx);
			uint8_t v[3] = { p[0], p[1], p[2] };

			if (*kind == 'e') {
				v[0] = e.r, v[1] = e.g, v[2] = e.b;
			} else if (*kind == 'd') {
				bool same = e.r == p[0] && e.g == p[1] && e.b == p[2] && e.a == p[3];

				v[0] = same ? 0 : 255, v[1] = v[2] = 0;
			}
			fwrite(v, 1, 3, f);
		}
	fclose(f);
}

static bool near(uint8_t a, uint8_t b, uint32_t tol)
{
	return (uint32_t)(a > b ? a - b : b - a) <= tol;
}

enum result check_pixels(struct gl *g, struct report *r, const char *what, const uint8_t *px,
			 uint32_t w, uint32_t h, uint32_t tol, expect_fn fn, const void *ctx)
{
	uint64_t bad = 0;

	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t *p = px + ((size_t)y * w + x) * 4;
			struct rgba e = fn(x, y, ctx);

			if (near(p[0], e.r, tol) && near(p[1], e.g, tol) && near(p[2], e.b, tol) &&
			    near(p[3], e.a, tol))
				continue;
			if (bad++ < 3 && g->o->verbose >= 0)
				fprintf(stderr, PROG ": %s: %s: (%u,%u) got %02x%02x%02x%02x "
					"expected %02x%02x%02x%02x\n", g->test ? g->test : "", what, x,
					y, p[0], p[1], p[2], p[3], e.r, e.g, e.b, e.a);
		}
	r->checked += (uint64_t)w * h;
	r->mismatches += bad;
	if (!bad)
		return g->err;
	if (g->o->dump) {
		dump_ppm(g, what, "got", px, w, h, fn, ctx);
		dump_ppm(g, what, "expected", px, w, h, fn, ctx);
		dump_ppm(g, what, "diff", px, w, h, fn, ctx);
	}
	return fail(g, R_MISMATCH, "%s: %llu of %llu pixels differ", what, (unsigned long long)bad,
		    (unsigned long long)w * h);
}

enum result check_fb(struct gl *g, struct report *r, const char *what, uint32_t w, uint32_t h,
		     uint32_t tol, expect_fn fn, const void *ctx)
{
	uint8_t *px;

	CHECK(gl_finish(g, what));
	px = calloc((size_t)w * h, 4);
	if (!px)
		return fail(g, R_SETUP, "%s: no memory", what);
	glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);
	if (gl_check(g, what) == R_PASS)
		check_pixels(g, r, what, px, w, h, tol, fn, ctx);
	free(px);
	return g->err;
}

static struct rgba solid_expect(uint32_t, uint32_t, const void *ctx)
{
	return *(const struct rgba *)ctx;
}

enum result check_solid(struct gl *g, struct report *r, const char *what, uint32_t w, uint32_t h,
			uint32_t tol, struct rgba c)
{
	return check_fb(g, r, what, w, h, tol, solid_expect, &c);
}

enum result check_u32(struct gl *g, struct report *r, const char *what, const uint32_t *got,
		      const uint32_t *want, size_t n)
{
	uint64_t bad = 0;

	for (size_t i = 0; i < n; i++)
		if (got[i] != want[i] && bad++ < 3 && g->o->verbose >= 0)
			fprintf(stderr, PROG ": %s: %s: [%zu] got %08x expected %08x\n",
				g->test ? g->test : "", what, i, got[i], want[i]);
	r->checked += n;
	r->mismatches += bad;
	return bad ? fail(g, R_MISMATCH, "%s: %llu of %zu values differ", what,
			  (unsigned long long)bad, n) : g->err;
}

enum result buf_read(struct gl *g, GLuint buf, size_t off, size_t size, void *out)
{
	const void *p;

	memset(out, 0xEE, size);
	CHECK(gl_finish(g, "buffer read"));
	glBindBuffer(GL_COPY_READ_BUFFER, buf);
	p = glMapBufferRange(GL_COPY_READ_BUFFER, (GLintptr)off, (GLsizeiptr)size, GL_MAP_READ_BIT);
	if (p) {
		memcpy(out, p, size);
		glUnmapBuffer(GL_COPY_READ_BUFFER);
	}
	return gl_check(g, "buffer read");
}

struct rgba lcg_expect(uint32_t x, uint32_t y, const void *ctx)
{
	const struct lcg_ctx *c = ctx;

	return rgba_of(lcg((x + y * 4096u) ^ c->seed, c->iters));
}

void lcg_draw(GLuint p, uint32_t seed, uint32_t iters)
{
	glUseProgram(p);
	glUniform1ui(uni(p, "seed"), seed);
	glUniform1ui(uni(p, "iters"), iters);
	draw_full();
}

/* ------------------------------------------------------------ grid */
void grid_plan(struct grid *g, uint32_t w, uint32_t h, uint64_t tris, uint32_t min_px)
{
	uint32_t cells = 1;

	for (uint32_t c = 1; c <= w && c <= h; c++) {
		if (w % c || h % c || w / c < min_px || h / c < min_px)
			continue;
		if ((uint64_t)c * c * 2 > tris && c > 1)
			break;
		cells = c;
	}
	uint64_t per = (uint64_t)cells * cells * 2, layers = (tris + per - 1) / per;

	*g = (struct grid){ .w = w, .h = h, .cells = cells, .seed = g->seed, .depth = g->depth,
			    .layers = layers ? (uint32_t)layers : 1 };
}

uint64_t grid_tris(const struct grid *g)
{
	return (uint64_t)g->cells * g->cells * 2 * g->layers;
}

GLuint grid_prog(struct gl *g)
{
	return prog(g,
		"uniform uint cells, layers, seed, base;\n"
		"flat out uint hsh;\n"
		"void main() {\n"
		"	uint v = uint(gl_VertexID) + base, q = v / 6u, k = v % 6u;\n"
		"	uint cell = q % (cells * cells), layer = q / (cells * cells);\n"
		"	uvec2 c = uvec2(cell % cells, cell / cells);\n"
		"	uvec2 d = uvec2(k == 1u || k == 2u || k == 4u ? 1u : 0u,\n"
		"			k == 2u || k == 4u || k == 5u ? 1u : 0u);\n"
		"	vec2 p = vec2(c + d) / float(cells) * 2.0 - 1.0;\n"
		"	float z = 1.0 - float(layer + 1u) / float(layers + 1u);\n"
		"	hsh = (cell * 2654435761u) ^ (layer * 40503u + 0x9E3779B9u) ^ seed;\n"
		"	hsh ^= hsh >> 15;\n"
		"	gl_Position = vec4(p, z * 2.0 - 1.0, 1.0);\n"
		"}\n",
		"flat in uint hsh;\n"
		"layout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	o = vec4(vec3(uvec3(hsh, hsh >> 8, hsh >> 16) & 255u) / 255.0, 1.0);\n"
		"}\n");
}

void grid_draw(GLuint p, const struct grid *g)
{
	/* whole layers, at most 3M vertices per draw */
	uint64_t per = (uint64_t)g->cells * g->cells * 6, all = grid_tris(g) * 3;
	uint64_t step = per > 3000000 ? per : 3000000 / per * per;

	glUseProgram(p);
	glUniform1ui(uni(p, "cells"), g->cells);
	glUniform1ui(uni(p, "layers"), g->layers);
	glUniform1ui(uni(p, "seed"), g->seed);
	for (uint64_t first = 0; first < all; first += step) {
		uint64_t n = all - first < step ? all - first : step;

		glUniform1ui(uni(p, "base"), (GLuint)first);
		glDrawArrays(GL_TRIANGLES, 0, (GLsizei)n);
	}
}

struct rgba grid_expect(uint32_t x, uint32_t y, const void *ctx)
{
	const struct grid *g = ctx;
	uint32_t cell = y / (g->h / g->cells) * g->cells + x / (g->w / g->cells);
	uint32_t hsh = (cell * 2654435761u) ^ ((g->layers - 1) * 40503u + 0x9E3779B9u) ^ g->seed;

	hsh ^= hsh >> 15;
	return (struct rgba){ hsh & 0xFF, (hsh >> 8) & 0xFF, (hsh >> 16) & 0xFF, 0xFF };
}

/* ------------------------------------------------------------ child processes */
int child_start(const struct opts *o, const char *test, uint32_t frames, uint32_t iters)
{
	char f[16], i[16], s[16], t[16], d[16];
	int pid;

	snprintf(f, sizeof(f), "%u", frames);
	snprintf(i, sizeof(i), "%u", iters);
	snprintf(s, sizeof(s), "%u", o->seed);
	snprintf(t, sizeof(t), "%u", OPT(o->timeout_s, 60));
	snprintf(d, sizeof(d), "%d", o->device);
	fflush(nullptr);
	pid = fork();
	if (pid)
		return pid;

	const char *argv[] = { o->self, "-f", f, "-i", i, "-S", s, "-T", t, test,
			       o->verbose > 0 ? "-v" : "-q", o->device >= 0 ? "-d" : nullptr, d,
			       nullptr };
	int null = open("/dev/null", O_WRONLY);

	if (null >= 0)
		dup2(null, STDOUT_FILENO);
	execv(o->self, (char *const *)argv);
	_exit(R_SETUP);
}

int child_wait(int pid, uint32_t sec)
{
	double end = now_ms() + sec * 1000.0;
	int st;

	while (waitpid(pid, &st, WNOHANG) == 0) {
		if (now_ms() > end) {
			kill(pid, SIGKILL);
			waitpid(pid, &st, 0);
			return -2;
		}
		sleep_ms(2);
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
