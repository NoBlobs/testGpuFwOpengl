/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Headless OpenGL / OpenGL ES workloads that exercise GPU firmware paths and check
 * every result on the CPU. Written from the public GL, GLES and EGL APIs only.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "api.h"

/* ------------------------------------------------------------ results */
enum result {
	R_PASS = 0,
	R_MISMATCH = 1,         /* output differs from the expected values */
	R_TIMEOUT = 2,          /* a fence did not signal in time */
	R_LOST = 3,             /* the context was reset */
	R_SETUP = 4,            /* EGL / GL error or bad option */
	R_SKIP = 77,            /* not supported on this device */
};

const char *result_name(enum result r);

/* ------------------------------------------------------------ options */
enum priority { PRIO_DEFAULT = 0, PRIO_LOW, PRIO_MEDIUM, PRIO_HIGH };

/* 0 means "the test's default" for every numeric field. */
struct opts {
	uint32_t frames;
	uint32_t width, height;
	uint64_t tris;
	uint32_t iters;
	uint32_t groups;
	uint32_t seed;
	uint32_t timeout_s;
	uint32_t repeat;
	enum priority priority;
	int device;             /* -1: the default surfaceless display, else an EGL device */
	bool keep_going;
	bool json;
	bool require_preempt;   /* prio-*: fail unless the high-priority probes overtake */
	int verbose;            /* -1 quiet, 0 normal, 1+ verbose */
	const char *dump;       /* directory for PPM images of mismatches */
	uint32_t test_timeout_s;        /* whole-test limit (0: none) */
	bool keep_device;       /* run the tests on one context */
	uint32_t idle_ms;       /* idle-resume: idle time (0: autosuspend delay + margin) */
	uint32_t bench;         /* run each test N times and print timings */
	bool robust;            /* ask for robust buffer access (internal) */
	const char *self;       /* path of this program, for the child processes */
};

#define OPT(v, def) ((v) ? (v) : (def))

/* ------------------------------------------------------------ context */
struct gl {
	EGLDisplay dpy;
	EGLContext ctx;
	EGLConfig cfg;
	const struct opts *o;
	const char *test;       /* name of the running test (dump file names) */
	char renderer[128];
	enum result err;        /* first error; every later call is still made */
	bool lost;
	bool has_compute;
	bool has_priority;      /* EGL_IMG_context_priority */
	bool terminate;         /* the display is ours to terminate */
};

/* What a test reports besides its result. */
struct report {
	uint32_t frames;
	uint64_t checked;       /* values compared */
	uint64_t mismatches;
	char detail[192];
};

#define DETAIL(r, ...) snprintf((r)->detail, sizeof((r)->detail), __VA_ARGS__)

[[nodiscard]] enum result gl_init(struct gl *g, const struct opts *o);
/* Another context on the display of `base`, made current on this thread; share: share objects. */
[[nodiscard]] enum result gl_init_on(struct gl *g, const struct gl *base, bool share);
/* A context on g->dpy, which is initialized already; o, test and terminate are set too. */
[[nodiscard]] enum result gl_init_dpy(struct gl *g);
void gl_fini(struct gl *g);
bool gl_ext(const char *name);
bool egl_ext(EGLDisplay d, const char *name);
/* A local pointer p_<name> to an extension function. */
#define PROC(type, name) type p_##name = (type)(void (*)(void))eglGetProcAddress(#name)

/* Record an error (the first one stays) and print it. */
enum result fail(struct gl *g, enum result r, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

#define CHECK(expr)                                                             \
	do {                                                                    \
		enum result e_ = (expr);                                        \
		if (e_ != R_PASS)                                               \
			return e_;                                              \
	} while (0)

typedef enum result (*test_fn)(struct gl *g, const struct opts *o, struct report *r);

/* glGetError and the reset status; returns g->err. */
enum result gl_check(struct gl *g, const char *what);
/* Submit and wait for all the work with a fence, then gl_check. */
enum result gl_finish(struct gl *g, const char *what);
/* Wait for a sync object made earlier (and delete it). */
enum result sync_wait(struct gl *g, GLsync s, const char *what);

double now_ms(void);
void sleep_ms(uint32_t ms);

/* ------------------------------------------------------------ programs */
/*
 * Sources without #version; `ext` (or null) holds the #extension lines.
 * A failure is recorded in g->err and gives program 0.
 */
GLuint prog_ext(struct gl *g, const char *ext, const char *vs, const char *fs);
GLuint prog(struct gl *g, const char *vs, const char *fs);
GLuint prog_cs(struct gl *g, const char *ext, const char *cs);
/* The same, with the outputs of the vertex shader captured by transform feedback. */
GLuint prog_xfb(struct gl *g, const char *vs, const char *const *vars, int n);
GLint uni(GLuint p, const char *name);

extern const char VS_FULL[];    /* a full-screen triangle from gl_VertexID */
extern const char FS_LCG[];     /* unique bytes per pixel: uniforms seed, iters */
extern const char FS_COLOR[];   /* uniform vec4 color */
void draw_full(void);

/* ------------------------------------------------------------ targets */
struct tgt {
	GLuint fb, tex, ds;
	uint32_t w, h, layers;
	GLenum fmt, dsfmt;
};

/* A texture-backed framebuffer; dsfmt 0: no depth. It is bound and the viewport set. */
enum result tgt_create(struct gl *g, struct tgt *t, uint32_t w, uint32_t h, GLenum fmt,
		       GLenum dsfmt);
/* The same with multisampled renderbuffers. */
enum result tgt_create_ms(struct gl *g, struct tgt *t, uint32_t w, uint32_t h, GLenum fmt,
			  GLenum dsfmt, int samples);
void tgt_bind(const struct tgt *t);
void tgt_free(struct tgt *t);

/* ------------------------------------------------------------ checking */
struct rgba { uint8_t r, g, b, a; };

static inline struct rgba rgba_of(uint32_t x)
{
	return (struct rgba){ x & 0xFF, (x >> 8) & 0xFF, (x >> 16) & 0xFF, (x >> 24) & 0xFF };
}

/* Expected colour of pixel (x, y), y upwards like gl_FragCoord; ctx is the test's data. */
typedef struct rgba (*expect_fn)(uint32_t x, uint32_t y, const void *ctx);

/* Compare RGBA8 pixels with the expected function; each channel may differ by `tol`. */
enum result check_pixels(struct gl *g, struct report *r, const char *what, const uint8_t *px,
			 uint32_t w, uint32_t h, uint32_t tol, expect_fn fn, const void *ctx);
/* Read the bound read framebuffer and compare it. */
enum result check_fb(struct gl *g, struct report *r, const char *what, uint32_t w, uint32_t h,
		     uint32_t tol, expect_fn fn, const void *ctx);
/* Every pixel is `c`. */
enum result check_solid(struct gl *g, struct report *r, const char *what, uint32_t w, uint32_t h,
			uint32_t tol, struct rgba c);
enum result check_u32(struct gl *g, struct report *r, const char *what, const uint32_t *got,
		      const uint32_t *want, size_t n);
/* Copy a buffer object back to the CPU. */
enum result buf_read(struct gl *g, GLuint buf, size_t off, size_t size, void *out);

/*
 * The LCG the shaders run: x = x * 1664525 + 1013904223, n times, in O(log n).
 */
static inline uint32_t lcg(uint32_t x, uint32_t n)
{
	uint32_t a = 1664525u, c = 1013904223u;
	uint32_t ra = 1u, rc = 0u;

	while (n) {
		if (n & 1u) {
			rc = a * rc + c;
			ra = a * ra;
		}
		c = a * c + c;
		a = a * a;
		n >>= 1;
	}
	return ra * x + rc;
}

struct lcg_ctx { uint32_t seed, iters; };
struct rgba lcg_expect(uint32_t x, uint32_t y, const void *ctx);
/* Draw FS_LCG over the current target. */
void lcg_draw(GLuint p, uint32_t seed, uint32_t iters);

/* ------------------------------------------------------------ grid of tiny triangles */
struct grid {
	uint32_t w, h, cells, layers, seed;
	bool depth;             /* back to front depths: the last layer wins */
};
void grid_plan(struct grid *g, uint32_t w, uint32_t h, uint64_t tris, uint32_t min_px);
uint64_t grid_tris(const struct grid *g);
GLuint grid_prog(struct gl *g);
void grid_draw(GLuint p, const struct grid *g);
struct rgba grid_expect(uint32_t x, uint32_t y, const void *ctx);

/* ------------------------------------------------------------ child processes */
/* Run "self -q [args] <test>" in another process: its own device, its own firmware contexts. */
int child_start(const struct opts *o, const char *test, uint32_t frames, uint32_t iters);
/* Its exit code; -1 when it was killed by a signal, -2 when it took longer than sec. */
int child_wait(int pid, uint32_t sec);

/* ------------------------------------------------------------ tests */
struct test {
	const char *name;
	const char *group;
	test_fn fn;
	bool in_all;            /* run by `all`; disruptive tests are not */
	const char *desc;
};
extern const struct test tests_render[], tests_compute[], tests_transfer[], tests_texture[],
	tests_sync[], tests_system[], tests_hwr[], tests_present[],
	tests_desktop[];
