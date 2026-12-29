// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * sync, memory, robust, power, stress, hwr and prio: everything that depends on
 * more than one job, context or process. Tests of the group "child" are run by
 * the others in processes of their own and are not listed.
 */
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <threads.h>
#include <unistd.h>

#include "battery.h"

/* One small render, checked. */
static enum result one_render(struct gl *g, struct report *r, const char *what, uint32_t seed)
{
	struct lcg_ctx c = { seed, 2 };
	GLuint p = prog(g, VS_FULL, FS_LCG);
	struct tgt t;

	CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, GL_DEPTH_COMPONENT24));
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	lcg_draw(p, c.seed, c.iters);
	check_fb(g, r, what, 256, 256, 0, lcg_expect, &c);
	tgt_free(&t);
	glDeleteProgram(p);
	r->frames++;
	return g->err;
}

static const char CS_LCG[] =
	"layout(local_size_x = 64) in;\n"
	"layout(std430, binding = 0) buffer B { uint d[]; };\n"
	"uniform uint seed, iters;\n"
	"void main() {\n"
	"	uint x = gl_GlobalInvocationID.x ^ seed;\n"
	"	for (uint i = 0u; i < iters; i++) x = x * 1664525u + 1013904223u;\n"
	"	d[gl_GlobalInvocationID.x] = x;\n"
	"}\n";

/* One dispatch of 4096 invocations, checked; nothing without compute shaders. */
static enum result one_dispatch(struct gl *g, struct report *r, const char *what, uint32_t seed,
				uint32_t iters)
{
	uint32_t got[4096], want[4096];
	GLuint p, b;

	if (!g->has_compute)
		return g->err;
	p = prog_cs(g, nullptr, CS_LCG);
	glGenBuffers(1, &b);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b);
	glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(got), nullptr, GL_DYNAMIC_COPY);
	glUniform1ui(uni(p, "seed"), seed);
	glUniform1ui(uni(p, "iters"), iters);
	glDispatchCompute(64, 1, 1);
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	for (uint32_t i = 0; i < 4096; i++)
		want[i] = lcg(i ^ seed, iters);
	if (buf_read(g, b, 0, sizeof(got), got) == R_PASS)
		check_u32(g, r, what, got, want, 4096);
	glDeleteBuffers(1, &b);
	glDeleteProgram(p);
	return g->err;
}

/* ------------------------------------------------------------ sync */
static enum result t_flood(struct gl *g, const struct opts *o, struct report *r)
{
	/* one pixel per submission, far more submissions than a client CCB holds */
	uint32_t n = OPT(o->frames, 4096);
	GLuint p = prog(g, VS_FULL, FS_LCG);
	struct tgt t;
	struct lcg_ctx c = { 9, 1 };

	n = n > 65536 ? 65536 : n;
	uint32_t h = (n + 63) / 64;

	CHECK(tgt_create(g, &t, 64, h, GL_RGBA8, 0));
	glClear(GL_COLOR_BUFFER_BIT);
	glUniform1ui(uni(p, "seed"), 9);
	glUniform1ui(uni(p, "iters"), 1);
	glEnable(GL_SCISSOR_TEST);
	for (uint32_t i = 0; i < h * 64; i++) {
		glScissor((GLint)(i % 64), (GLint)(i / 64), 1, 1);
		draw_full();
		glFlush();
	}
	glDisable(GL_SCISSOR_TEST);
	r->frames = h * 64;
	DETAIL(r, "%u submissions without waiting", h * 64);
	return check_fb(g, r, "pixels", 64, h, 0, lcg_expect, &c);
}

static enum result t_fences(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 200);
	GLuint p = prog(g, VS_FULL, FS_LCG);
	GLsync s[64];
	struct tgt t;

	CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
	/* a window of fences, waited oldest first; the GPU waits for them too */
	for (uint32_t i = 0; i < n + 64; i++) {
		if (i >= 64)
			CHECK(sync_wait(g, s[i % 64], "old fence"));
		if (i < n) {
			lcg_draw(p, i, 20);
			s[i % 64] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
			glWaitSync(s[i % 64], 0, GL_TIMEOUT_IGNORED);
			r->frames++;
		} else {
			s[i % 64] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		}
	}
	for (int i = 0; i < 64; i++)
		glDeleteSync(s[i]);
	/* a fence that is waited for with no time must not have passed yet, or have */
	lcg_draw(p, 1, 20);
	GLsync f = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	GLenum e = glClientWaitSync(f, 0, 0);

	if (e == GL_WAIT_FAILED)
		return fail(g, R_SETUP, "glClientWaitSync failed");
	CHECK(sync_wait(g, f, "last fence"));
	DETAIL(r, "%u renders, 64 fences in flight", n);
	struct lcg_ctx c = { 1, 20 };

	return check_fb(g, r, "last", 256, 256, 0, lcg_expect, &c);
}

static enum result t_native_fence(struct gl *g, const struct opts *o, struct report *r)
{
	if (!egl_ext(g->dpy, "EGL_ANDROID_native_fence_sync"))
		return R_SKIP;

	PROC(PFNEGLCREATESYNCKHRPROC, eglCreateSyncKHR);
	PROC(PFNEGLDESTROYSYNCKHRPROC, eglDestroySyncKHR);
	PROC(PFNEGLWAITSYNCKHRPROC, eglWaitSyncKHR);
	PROC(PFNEGLDUPNATIVEFENCEFDANDROIDPROC, eglDupNativeFenceFDANDROID);
	uint32_t n = OPT(o->frames, 32);
	GLuint p = prog(g, VS_FULL, FS_LCG);
	struct lcg_ctx c = { n - 1, 100 };
	struct tgt t;

	CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
	for (uint32_t i = 0; i < n; i++) {
		lcg_draw(p, i, 100);
		EGLSyncKHR s = p_eglCreateSyncKHR(g->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);

		glFlush();
		int fd = p_eglDupNativeFenceFDANDROID(g->dpy, s);

		p_eglDestroySyncKHR(g->dpy, s);
		if (fd < 0)
			return fail(g, R_SETUP, "no fence descriptor");
		/* back in: the GPU waits for it (the import owns the descriptor) */
		const EGLint a[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, dup(fd), EGL_NONE };

		s = p_eglCreateSyncKHR(g->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, a);
		if (s == EGL_NO_SYNC_KHR)
			return fail(g, R_SETUP, "fence import failed (0x%x)", eglGetError());
		p_eglWaitSyncKHR(g->dpy, s, 0);
		p_eglDestroySyncKHR(g->dpy, s);
		if (i % 4 == 3) {
			struct pollfd pf = { .fd = fd, .events = POLLIN };

			if (poll(&pf, 1, (int)OPT(o->timeout_s, 60) * 1000) != 1)
				return fail(g, R_TIMEOUT, "fence descriptor timeout");
		}
		close(fd);
		r->frames++;
	}
	DETAIL(r, "%u fences exported, polled and imported", n);
	return check_fb(g, r, "last", 256, 256, 0, lcg_expect, &c);
}

static enum result t_timestamps(struct gl *g, const struct opts *, struct report *r)
{
#if GLES
	if (!gl_ext("GL_EXT_disjoint_timer_query"))
		return R_SKIP;
	PROC(PFNGLQUERYCOUNTEREXTPROC, glQueryCounterEXT);
	PROC(PFNGLGETQUERYOBJECTUI64VEXTPROC, glGetQueryObjectui64vEXT);
#define GL_TIMESTAMP GL_TIMESTAMP_EXT
#define GL_TIME_ELAPSED GL_TIME_ELAPSED_EXT
#else
#define p_glQueryCounterEXT glQueryCounter
#define p_glGetQueryObjectui64vEXT glGetQueryObjectui64v
#endif
	GLuint p = prog(g, VS_FULL, FS_LCG), q[34];
	GLuint64 v[34];
	struct tgt t;

	CHECK(tgt_create(g, &t, 512, 512, GL_RGBA8, 0));
	glGenQueries(34, q);
	double t0 = now_ms();

	p_glQueryCounterEXT(q[0], GL_TIMESTAMP);
	glBeginQuery(GL_TIME_ELAPSED, q[33]);
	for (uint32_t i = 1; i <= 32; i++) {
		lcg_draw(p, i, 200);
		p_glQueryCounterEXT(q[i], GL_TIMESTAMP);
		if (i % 8 == 0)
			glFlush();
	}
	glEndQuery(GL_TIME_ELAPSED);
	CHECK(gl_finish(g, "timestamps"));
	double wall = (now_ms() - t0) * 1e6;

	for (int i = 0; i < 34; i++)
		p_glGetQueryObjectui64vEXT(q[i], GL_QUERY_RESULT, &v[i]);
	for (int i = 1; i <= 32; i++)
		if (v[i] < v[i - 1])
			return fail(g, R_MISMATCH, "timestamp %d goes back: %llu < %llu", i,
				    (unsigned long long)v[i], (unsigned long long)v[i - 1]);
	r->checked = 34;
	double gpu = (double)(v[32] - v[0]);

	if (gpu <= 0 || gpu > wall * 1.1 || !v[33] || (double)v[33] > wall * 1.1)
		return fail(g, R_MISMATCH, "%.0f ns by timestamps, %llu ns elapsed, %.0f ns by the CPU",
			    gpu, (unsigned long long)v[33], wall);
	DETAIL(r, "33 timestamps in order, %.1f ms of %.1f ms", gpu / 1e6, wall / 1e6);
	return gl_check(g, "timestamps");
}

/* ------------------------------------------------------------ shared contexts, threads */
struct worker {
	const struct gl *base;
	bool share;
	uint32_t id, rounds;
	struct report rep;
	enum result res;
	GLuint tex;
	GLsync sync;
	atomic_int *ready;
};

static int producer(void *arg)
{
	struct worker *w = arg;
	struct gl g;

	w->res = gl_init_on(&g, w->base, true);
	if (w->res == R_PASS) {
		GLuint p = prog(&g, VS_FULL, FS_LCG), fb;

		glGenFramebuffers(1, &fb);
		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, w->tex, 0);
		glViewport(0, 0, 256, 256);
		lcg_draw(p, 4321, 300);
		w->sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		glFlush();
		w->res = gl_check(&g, "producer");
	}
	atomic_store(w->ready, 1);
	while (atomic_load(w->ready) != 2)
		sleep_ms(1);
	gl_fini(&g);
	return 0;
}

static enum result t_shared(struct gl *g, const struct opts *, struct report *r)
{
	GLuint p = prog(g, VS_FULL,
		"uniform sampler2D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { o = texelFetch(tex, ivec2(gl_FragCoord.xy), 0); }\n");
	struct lcg_ctx c = { 4321, 300 };

	for (int i = 0; i < 8; i++) {
		atomic_int ready = 0;
		struct tgt src, t;
		thrd_t th;

		CHECK(tgt_create(g, &src, 256, 256, GL_RGBA8, 0));
		CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
		glFlush();
		struct worker w = { .base = g, .tex = src.tex, .ready = &ready };

		if (thrd_create(&th, producer, &w) != thrd_success)
			return fail(g, R_SETUP, "no thread");
		while (!atomic_load(&ready))
			sleep_ms(1);
		if (w.res == R_PASS) {
			glWaitSync(w.sync, 0, GL_TIMEOUT_IGNORED);
			glUseProgram(p);
			glBindTexture(GL_TEXTURE_2D, src.tex);
			tgt_bind(&t);
			draw_full();
			check_fb(g, r, "shared texture", 256, 256, 0, lcg_expect, &c);
			glDeleteSync(w.sync);
		} else {
			fail(g, w.res, "the other context failed");
		}
		atomic_store(&ready, 2);
		thrd_join(th, nullptr);
		CHECK(g->err);
		r->frames++;
	}
	DETAIL(r, "8 textures rendered by a sharing context, ordered by glWaitSync");
	return g->err;
}

/* ------------------------------------------------------------ memory, robustness */
static enum result t_memory(struct gl *g, const struct opts *, struct report *r)
{
	GLuint big, small[512], p = prog(g, VS_FULL, FS_LCG);
	size_t size = 256u << 20;
	uint32_t words[1024], got[1024];
	struct tgt t;

	for (uint32_t i = 0; i < 1024; i++)
		words[i] = lcg(i, 3);
	/* a large buffer, written and read at both ends and around 128 MiB */
	glGenBuffers(1, &big);
	glBindBuffer(GL_COPY_WRITE_BUFFER, big);
	glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)size, nullptr, GL_STATIC_COPY);
	for (int i = 0; i < 3; i++) {
		size_t at = i == 0 ? 0 : i == 1 ? size / 2 - 2048 : size - 4096;

		glBindBuffer(GL_COPY_WRITE_BUFFER, big);
		glBufferSubData(GL_COPY_WRITE_BUFFER, (GLintptr)at, 4096, words);
		CHECK(buf_read(g, big, at, 4096, got));
		CHECK(check_u32(g, r, "large buffer", got, words, 1024));
	}
	glDeleteBuffers(1, &big);
	/* many small ones */
	glGenBuffers(512, small);
	for (uint32_t i = 0; i < 512; i++) {
		glBindBuffer(GL_COPY_WRITE_BUFFER, small[i]);
		glBufferData(GL_COPY_WRITE_BUFFER, 4 + i * 64, nullptr, GL_STATIC_COPY);
		glBufferSubData(GL_COPY_WRITE_BUFFER, 0, 4, &words[i]);
	}
	for (uint32_t i = 0; i < 512; i += 37) {
		CHECK(buf_read(g, small[i], 0, 4, got));
		CHECK(check_u32(g, r, "small buffer", got, &words[i], 1));
	}
	glDeleteBuffers(512, small);
	/* targets created and deleted while the jobs that use them still run */
	for (uint32_t i = 0; i < 100; i++) {
		CHECK(tgt_create(g, &t, 256 + i * 4, 256, GL_RGBA8, GL_DEPTH24_STENCIL8));
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		lcg_draw(p, i, 50);
		glFlush();
		tgt_free(&t);
		r->frames++;
	}
	DETAIL(r, "256 MiB buffer, 512 small ones, 100 targets deleted in use");
	return one_render(g, r, "after", 5);
}

static enum result t_sparse(struct gl *g, const struct opts *, struct report *r)
{
#if GLES
	(void)g, (void)r;
	return R_SKIP;
#else
	PROC(PFNGLBUFFERPAGECOMMITMENTARBPROC, glBufferPageCommitmentARB);
	uint32_t w[1024], got[1024];
	GLint page = 0;
	GLuint b;

	if (!gl_ext("GL_ARB_sparse_buffer") || !gl_ext("GL_ARB_buffer_storage"))
		return R_SKIP;
	glGetIntegerv(0x82F8 /* GL_SPARSE_BUFFER_PAGE_SIZE_ARB */, &page);
	glGenBuffers(1, &b);
	glBindBuffer(GL_COPY_WRITE_BUFFER, b);
	glBufferStorage(GL_COPY_WRITE_BUFFER, (GLsizeiptr)page * 64, nullptr,
			GL_SPARSE_STORAGE_BIT_ARB | GL_DYNAMIC_STORAGE_BIT);
	/* pages come and go; each committed one keeps its own contents */
	for (int round = 0; round < 4; round++)
		for (int i = round; i < 64; i += 7) {
			for (uint32_t k = 0; k < 1024; k++)
				w[k] = lcg(k + (uint32_t)i * 1024, 2);
			glBindBuffer(GL_COPY_WRITE_BUFFER, b);
			p_glBufferPageCommitmentARB(GL_COPY_WRITE_BUFFER, (GLintptr)i * page, page, GL_TRUE);
			glBufferSubData(GL_COPY_WRITE_BUFFER, (GLintptr)i * page, 4096, w);

			GLuint tmp;

			glGenBuffers(1, &tmp);
			glBindBuffer(GL_COPY_READ_BUFFER, b);
			glBindBuffer(GL_COPY_WRITE_BUFFER, tmp);
			glBufferData(GL_COPY_WRITE_BUFFER, 4096, nullptr, GL_STREAM_READ);
			glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
					    (GLintptr)i * page, 0, 4096);
			CHECK(buf_read(g, tmp, 0, 4096, got));
			CHECK(check_u32(g, r, "page", got, w, 1024));
			glDeleteBuffers(1, &tmp);
			glBindBuffer(GL_COPY_WRITE_BUFFER, b);
			p_glBufferPageCommitmentARB(GL_COPY_WRITE_BUFFER, (GLintptr)i * page, page, GL_FALSE);
			r->frames++;
		}
	DETAIL(r, "%u pages of %d KiB committed and released", r->frames, page / 1024);
	return gl_check(g, "sparse");
#endif
}

static enum result robust_body(struct gl *g, const struct opts *, struct report *r)
{
	uint32_t in[64], got[256];
	GLuint p, b[2];

	if (!g->has_compute)
		return R_SKIP;
	for (int i = 0; i < 64; i++)
		in[i] = 0x1000u + (uint32_t)i;
	p = prog_cs(g, nullptr,
		"layout(local_size_x = 64) in;\n"
		"layout(std430, binding = 0) readonly buffer I { uint i[]; };\n"
		"layout(std430, binding = 1) buffer O { uint o[]; };\n"
		"uniform uint step;\n"
		"void main() { uint n = gl_GlobalInvocationID.x; o[n] = i[n * step]; }\n");
	glGenBuffers(2, b);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b[0]);
	glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(in), in, GL_STATIC_DRAW);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b[1]);
	glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(got), nullptr, GL_DYNAMIC_COPY);
	for (uint32_t step = 1; step < 0x08000000u; step *= 31) {
		glUniform1ui(uni(p, "step"), step);
		glDispatchCompute(4, 1, 1);
		glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
		CHECK(buf_read(g, b[1], 0, sizeof(got), got));
		for (uint32_t i = 0; i < 256; i++) {
			uint64_t at = (uint64_t)i * step;

			r->checked++;
			if (at < 64 ? got[i] != in[at] : got[i] && (got[i] < 0x1000 || got[i] >= 0x1040))
				return fail(g, R_MISMATCH, "word %llu read as 0x%x",
					    (unsigned long long)at, got[i]);
		}
		r->frames++;
	}
	DETAIL(r, "%u strides far outside a 256-byte buffer", r->frames);
	return one_render(g, r, "after", 3);
}

static enum result t_robust(struct gl *g, const struct opts *o, struct report *r)
{
	struct opts ro = *o;
	struct gl rg;
	enum result e;

	ro.robust = true;
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	e = gl_init(&rg, &ro);
	rg.terminate = false;
	rg.test = g->test;
	if (e == R_PASS)
		e = robust_body(&rg, &ro, r);
	gl_fini(&rg);
	eglBindAPI(GLES ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx);
	return e;
}

/* ------------------------------------------------------------ power */
/* runtime_status of the first powervr device; false without it. */
static bool power_file(const char *name, char *out, size_t size)
{
	char path[256], link[256];
	DIR *d = opendir("/sys/class/drm");
	bool ok = false;

	for (struct dirent *e; d && !ok && (e = readdir(d));) {
		if (strncmp(e->d_name, "renderD", 7))
			continue;
		snprintf(path, sizeof(path), "/sys/class/drm/%.32s/device/driver", e->d_name);
		ssize_t n = readlink(path, link, sizeof(link) - 1);

		if (n < 0)
			continue;
		link[n] = 0;
		if (!strstr(link, "powervr"))
			continue;
		snprintf(path, sizeof(path), "/sys/class/drm/%.32s/device/power/%s", e->d_name, name);
		FILE *f = fopen(path, "r");

		ok = f && fgets(out, (int)size, f);
		if (f)
			fclose(f);
	}
	if (d)
		closedir(d);
	return ok;
}

static enum result t_idle_resume(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t ms = o->idle_ms, n = OPT(o->frames, 3);
	char s[32];

	if (!ms)
		ms = (power_file("autosuspend_delay_ms", s, sizeof(s)) ? (uint32_t)atoi(s) : 50) + 500;
	for (uint32_t i = 0; i < n; i++) {
		CHECK(one_render(g, r, "render", 11 + i));
		CHECK(one_dispatch(g, r, "dispatch", i, 10));
		sleep_ms(ms);
	}
	DETAIL(r, "%u renders %u ms apart", n + 1, ms);
	return one_render(g, r, "after idle", 99);
}

static enum result t_suspend_after(struct gl *g, const struct opts *, struct report *r)
{
	char s[32];

	if (!power_file("runtime_status", s, sizeof(s)) || !strncmp(s, "unsupported", 11))
		return R_SKIP;
	CHECK(one_render(g, r, "before", 1));
	CHECK(one_dispatch(g, r, "dispatch", 1, 1000));
	for (int i = 0; i < 100; i++) {
		sleep_ms(50);
		if (power_file("runtime_status", s, sizeof(s)) && !strncmp(s, "suspended", 9)) {
			DETAIL(r, "suspended after %d ms, then rendered", (i + 1) * 50);
			return one_render(g, r, "after suspend", 2);
		}
	}
	/* another client (a desktop) may keep the GPU awake */
	DETAIL(r, "the GPU stayed awake: is something else using it?");
	return R_SKIP;
}

/* ------------------------------------------------------------ stress */
static int stress_thread(void *arg)
{
	struct worker *w = arg;
	struct gl g;

	w->res = gl_init_on(&g, w->base, w->share);
	for (uint32_t i = 0; i < w->rounds && w->res == R_PASS; i++) {
		w->res = one_render(&g, &w->rep, "thread render", w->id * 1000 + i);
		if (w->res == R_PASS)
			w->res = one_dispatch(&g, &w->rep, "thread dispatch", w->id * 1000 + i, 100);
	}
	gl_fini(&g);
	return 0;
}

static enum result t_stress(struct gl *g, const struct opts *o, struct report *r)
{
	struct worker w[4] = { 0 };
	thrd_t th[4];

	for (uint32_t i = 0; i < 4; i++) {
		w[i] = (struct worker){ .base = g, .share = i & 1, .id = i + 1,
					.rounds = OPT(o->frames, 10) };
		if (thrd_create(&th[i], stress_thread, &w[i]) != thrd_success)
			return fail(g, R_SETUP, "no thread");
	}
	for (int i = 0; i < 4; i++) {
		thrd_join(th[i], nullptr);
		r->checked += w[i].rep.checked;
		r->frames += w[i].rep.frames;
		if (w[i].res != R_PASS)
			fail(g, w[i].res, "thread %d: %s", i, result_name(w[i].res));
	}
	DETAIL(r, "4 threads with a context each, %u renders", r->frames);
	return g->err;
}

static enum result t_soak(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 100);
	struct grid gr = { .seed = 1 };
	GLuint p = grid_prog(g);

	grid_plan(&gr, 256, 256, 30000, 2);
	for (uint32_t i = 0; i < n; i++) {
		struct tgt t;

		CHECK(one_render(g, r, "render", i));
		CHECK(one_dispatch(g, r, "dispatch", i, 50));
		if (i % 4)
			continue;
		CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
		gr.seed = i;
		grid_draw(p, &gr);
		CHECK(check_fb(g, r, "grid", 256, 256, 0, grid_expect, &gr));
		tgt_free(&t);
	}
	DETAIL(r, "%u rounds on one context", n);
	return g->err;
}

/* Children: each has its own device, address space and firmware contexts. */
static enum result children(struct gl *g, const struct opts *o, uint32_t n, uint32_t frames,
			    uint32_t iters)
{
	int pid[64];

	n = n > 64 ? 64 : n;
	for (uint32_t i = 0; i < n; i++)
		pid[i] = child_start(o, "child-work", frames, iters);
	for (uint32_t i = 0; i < n; i++) {
		int c = child_wait(pid[i], 2 * OPT(o->timeout_s, 60));

		if (c)
			fail(g, c == -2 ? R_TIMEOUT : c > 0 ? (enum result)c : R_SETUP,
			     "process %u of %u ended with %d", i, n, c);
	}
	return g->err;
}

static enum result t_churn(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 20);

	for (uint32_t i = 0; i < n; i++)
		CHECK(children(g, o, 1, 1, 0));
	DETAIL(r, "%u processes, one after the other", n);
	return one_render(g, r, "after", 1);
}

static enum result t_ctx_switch(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 40);
	int pid = child_start(o, "child-work", n, 200);

	for (uint32_t i = 0; i < n && g->err == R_PASS; i++)
		if (one_render(g, r, "render", i) == R_PASS)
			one_dispatch(g, r, "dispatch", i, 200);
	int c = child_wait(pid, 2 * OPT(o->timeout_s, 60));

	if (c)
		fail(g, c > 0 ? (enum result)c : R_TIMEOUT, "the other process ended with %d", c);
	DETAIL(r, "2 processes, %u rounds each", n);
	return g->err;
}

static enum result t_many_ctx(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->groups, 12);

	/* more address spaces at once than the MMU has page catalogue slots */
	CHECK(children(g, o, n, OPT(o->frames, 10), 50));
	DETAIL(r, "%u processes at once", n);
	return one_render(g, r, "after", 1);
}

static enum result t_kill_busy(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 10);

	for (uint32_t i = 0; i < n; i++) {
		int pid = child_start(o, "child-busy", 1, 0);

		/* killed at different moments: starting, submitting, in the middle of a job */
		sleep_ms(300 + i * 97);
		kill(pid, SIGKILL);
		CHECK(one_render(g, r, "while it dies", i));
		if (child_wait(pid, 60) == -2)
			return fail(g, R_TIMEOUT, "a killed process did not end");
	}
	DETAIL(r, "%u processes killed while rendering", n);
	return one_render(g, r, "after", 1);
}

/* ------------------------------------------------------------ children */
static enum result t_child_work(struct gl *g, const struct opts *o, struct report *r)
{
	for (uint32_t i = 0; i < OPT(o->frames, 1); i++) {
		CHECK(one_render(g, r, "render", (uint32_t)getpid() + i));
		CHECK(one_dispatch(g, r, "dispatch", (uint32_t)getpid() + i, OPT(o->iters, 10)));
	}
	return g->err;
}

/* Long geometry, fragment and compute jobs until killed (a minute at most). */
static enum result t_child_busy(struct gl *g, const struct opts *, struct report *)
{
	struct grid gr = { .seed = 1 };
	GLuint a = grid_prog(g), b = prog(g, VS_FULL, FS_LCG);
	GLuint c = g->has_compute ? prog_cs(g, nullptr, CS_LCG) : 0, buf;
	struct tgt t;
	double end = now_ms() + 60000;

	grid_plan(&gr, 1024, 1024, 500000, 2);
	CHECK(tgt_create(g, &t, 1024, 1024, GL_RGBA8, GL_DEPTH_COMPONENT24));
	if (c) {
		glGenBuffers(1, &buf);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
		glBufferData(GL_SHADER_STORAGE_BUFFER, 1 << 20, nullptr, GL_DYNAMIC_COPY);
	}
	while (now_ms() < end) {
		GLsync s;

		grid_draw(a, &gr);
		glFlush();
		lcg_draw(b, 1, 500);
		glFlush();
		if (c) {
			glUseProgram(c);
			glUniform1ui(uni(c, "iters"), 20000);
			glDispatchCompute(4096, 1, 1);
		}
		s = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		CHECK(sync_wait(g, s, "busy"));
	}
	return g->err;
}

/*
 * The hwr children run a job that never ends or that touches memory that is not
 * there. PASS: this context was told about the reset. SKIP: the job ended well
 * (the access was contained). Anything else is a failure.
 */
enum bad { HANG_CS, HANG_FS, HANG_VS, FAULT_CS, FAULT_FS };

static enum result bad_job(struct gl *g, const struct opts *o, struct report *r, enum bad kind)
{
	static const char *const ext = GLES ? "" :
		"#extension GL_ARB_shader_storage_buffer_object : require\n"
		"#extension GL_ARB_shading_language_420pack : require\n";
	struct opts quiet = *o;
	uint32_t data[4] = { 0 };
	struct tgt t;
	GLuint b, p = 0;
	GLint blocks = 1;

	if (kind == HANG_CS || kind == FAULT_CS)
		blocks = g->has_compute;
	else
		glGetIntegerv(kind == HANG_VS ? 0x90D6 : 0x90DA, &blocks);
	if (!blocks)
		return R_SKIP;
	CHECK(one_render(g, r, "before", 1));
	CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
	glGenBuffers(1, &b);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b);
	glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(data), data, GL_DYNAMIC_COPY);
	switch (kind) {
	case HANG_CS:
		p = prog_cs(g, nullptr,
			"layout(local_size_x = 32) in;\n"
			"layout(std430, binding = 0) coherent volatile buffer B { uint d[]; };\n"
			"void main() { while (d[0] != 0xDEADu) d[1] += 1u; }\n");
		break;
	case FAULT_CS:
		p = prog_cs(g, nullptr,
			"layout(local_size_x = 32) in;\n"
			"layout(std430, binding = 0) buffer B { uint d[]; };\n"
			"uniform uint at;\n"
			"void main() { d[at + gl_GlobalInvocationID.x * 4096u] = 1u; }\n");
		break;
	case HANG_FS:
		p = prog_ext(g, ext, VS_FULL,
			"layout(std430, binding = 0) coherent volatile buffer B { uint d[]; };\n"
			"layout(location = 0) out vec4 o;\n"
			"void main() { while (d[0] != 0xDEADu) d[1] += 1u; o = vec4(1); }\n");
		break;
	case FAULT_FS:
		p = prog_ext(g, ext, VS_FULL,
			"layout(std430, binding = 0) buffer B { uint d[]; };\n"
			"uniform uint at;\nlayout(location = 0) out vec4 o;\n"
			"void main() { d[at + uint(gl_FragCoord.x) * 4096u] = 1u; o = vec4(1); }\n");
		break;
	case HANG_VS:
		p = prog_ext(g, ext,
			"layout(std430, binding = 0) coherent volatile buffer B { uint d[]; };\n"
			"void main() {\n"
			"	while (d[0] != 0xDEADu) d[1] += 1u;\n"
			"	gl_Position = vec4(float(d[1]), 0, 0, 1);\n"
			"}\n", FS_COLOR);
		break;
	}
	CHECK(gl_check(g, "bad job"));
	glUseProgram(p);
	glUniform1ui(uni(p, "at"), 0x20000000u);
	if (kind == HANG_CS || kind == FAULT_CS)
		glDispatchCompute(4, 1, 1);
	else
		draw_full();
	quiet.verbose = -1;
	g->o = &quiet;
	enum result e = gl_finish(g, "bad job");

	/* the reset may be reported a little after the fence */
	for (int i = 0; i < 100 && e == R_PASS; i++) {
		sleep_ms(20);
		e = gl_check(g, "bad job");
	}
	g->o = o;
	g->err = R_PASS;
	if (e == R_LOST)
		return R_PASS;
	if (e == R_PASS && (kind == FAULT_CS || kind == FAULT_FS))
		return R_SKIP;
	return fail(g, e == R_PASS ? R_MISMATCH : e, "the job ended with %s", result_name(e));
}

#define CHILD_BAD(name, kind)                                                           \
	static enum result name(struct gl *g, const struct opts *o, struct report *r)   \
	{                                                                               \
		return bad_job(g, o, r, kind);                                          \
	}
CHILD_BAD(t_child_hang_cs, HANG_CS)
CHILD_BAD(t_child_hang_fs, HANG_FS)
CHILD_BAD(t_child_hang_vs, HANG_VS)
CHILD_BAD(t_child_fault_cs, FAULT_CS)
CHILD_BAD(t_child_fault_fs, FAULT_FS)

/* ------------------------------------------------------------ hwr */
static enum result recovery(struct gl *g, const struct opts *o, struct report *r, const char *child)
{
	uint32_t n = OPT(o->frames, 2);
	char what[64];

	CHECK(one_render(g, r, "before", 1));
	for (uint32_t i = 0; i < n; i++) {
		int pid = child_start(o, child, 1, 1);
		uint32_t frames = 0;
		int c;

		/* this context is innocent: it renders during the recovery and stays alive */
		while (!waitid(P_PID, (id_t)pid, &(siginfo_t){ 0 }, WEXITED | WNOHANG | WNOWAIT) &&
		       kill(pid, 0) == 0 && frames < 200 && g->err == R_PASS) {
			one_render(g, r, "innocent context", frames++);
			sleep_ms(20);
			siginfo_t si = { 0 };

			waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT);
			if (si.si_pid == pid)
				break;
		}
		c = child_wait(pid, 2 * OPT(o->timeout_s, 60));
		if (c == R_SKIP)
			return R_SKIP;
		if (c)
			return fail(g, c > 0 ? (enum result)c : R_TIMEOUT, "%s ended with %d (%s)", child, c,
				    c > 0 ? result_name((enum result)c) : "killed");
		CHECK(g->err);
		/* and a new process works */
		c = child_wait(child_start(o, "child-work", 2, 10), OPT(o->timeout_s, 60));
		if (c)
			return fail(g, c > 0 ? (enum result)c : R_TIMEOUT, "a new process ended with %d", c);
	}
	snprintf(what, sizeof(what), "%s x %u", child + 6, n);
	DETAIL(r, "%s: reset reported, %u clean renders around it", what, r->frames);
	return one_render(g, r, "after", 7);
}

#define RECOVERY(name, child)                                                           \
	static enum result name(struct gl *g, const struct opts *o, struct report *r)   \
	{                                                                               \
		return recovery(g, o, r, child);                                        \
	}
RECOVERY(t_hwr_lockup, "child-hang-cs")
RECOVERY(t_hwr_frag, "child-hang-fs")
RECOVERY(t_hwr_geom, "child-hang-vs")
RECOVERY(t_hwr_fault, "child-fault-cs")
RECOVERY(t_hwr_3d_fault, "child-fault-fs")

/* ------------------------------------------------------------ prio */
/*
 * A long low-priority job in this process, short high-priority ones in a context
 * of another display connection. Needs EGL_IMG_context_priority.
 */
enum long_job { LONG_3D, LONG_TA, LONG_CDM };

static enum result prio(struct gl *g, const struct opts *o, struct report *r, enum long_job kind)
{
	if (!g->has_priority || (kind == LONG_CDM && !g->has_compute)) {
		DETAIL(r, "the driver has no EGL_IMG_context_priority");
		return R_SKIP;
	}
	struct opts lo = *o, hi = *o;
	struct gl low, high;
	struct tgt t;
	struct grid gr = { .seed = 1 };
	GLuint buf;
	GLsync s;

	lo.priority = PRIO_LOW;
	hi.priority = PRIO_HIGH;
	struct gl lb = *g, hb = *g;

	lb.o = &lo;
	hb.o = &hi;
	CHECK(gl_init_on(&high, &hb, false));
	CHECK(one_render(&high, r, "warm up", 1));
	CHECK(gl_init_on(&low, &lb, false));
	CHECK(tgt_create(&low, &t, 1024, 1024, GL_RGBA8, 0));
	if (kind == LONG_3D) {
		lcg_draw(prog(&low, VS_FULL, FS_LCG), 1, OPT(o->iters, 40000));
	} else if (kind == LONG_TA) {
		grid_plan(&gr, 1024, 1024, OPT(o->tris, 20000000), 2);
		grid_draw(grid_prog(&low), &gr);
	} else {
		GLuint p = prog_cs(&low, nullptr, CS_LCG);

		glGenBuffers(1, &buf);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
		glBufferData(GL_SHADER_STORAGE_BUFFER, 1 << 20, nullptr, GL_DYNAMIC_COPY);
		glUniform1ui(uni(p, "iters"), OPT(o->iters, 200000));
		glDispatchCompute(4096, 1, 1);
	}
	s = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();
	sleep_ms(5);

	uint32_t before = 0;

	for (uint32_t i = 0; i < 5; i++) {
		eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, high.ctx);
		CHECK(one_render(&high, r, "probe", i));
		eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, low.ctx);
		GLenum e = glClientWaitSync(s, 0, 0);

		before += e == GL_TIMEOUT_EXPIRED;
	}
	CHECK(sync_wait(&low, s, "long job"));
	gl_fini(&low);
	gl_fini(&high);
	eglBindAPI(GLES ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx);
	DETAIL(r, "%u of 5 probes finished before the long job", before);
	if (!before && o->require_preempt)
		return fail(g, R_MISMATCH, "no probe overtook the long job");
	return g->err;
}

#define PRIO(name, kind)                                                                \
	static enum result name(struct gl *g, const struct opts *o, struct report *r)   \
	{                                                                               \
		return prio(g, o, r, kind);                                             \
	}
PRIO(t_prio_3d, LONG_3D)
PRIO(t_prio_ta, LONG_TA)
PRIO(t_prio_cdm, LONG_CDM)

const struct test tests_sync[] = {
	{ "flood", "sync", t_flood, true, "4096 submissions without waiting: full command buffers" },
	{ "fences", "sync", t_fences, true, "64 fences in flight, waited by the CPU and by the GPU" },
	{ "native-fence", "sync", t_native_fence, true, "fences exported as descriptors, polled and imported" },
	{ "timestamps", "sync", t_timestamps, true, "GPU timestamps in order and inside the CPU's interval" },
	{ "shared", "sync", t_shared, true, "a texture rendered by one context, sampled by another after glWaitSync" },
	{ 0 },
};
const struct test tests_system[] = {
	{ "memory", "memory", t_memory, true, "a large buffer, many small ones, targets deleted while in use" },
	{ "sparse", "memory", t_sparse, true, "sparse buffer pages committed and released (OpenGL)" },
	{ "robust", "robust", t_robust, true, "robust context: reads far out of bounds stay contained" },
	{ "idle-resume", "power", t_idle_resume, true, "render, idle past the autosuspend delay, render again" },
	{ "suspend-after", "power", t_suspend_after, true, "work, wait for the runtime suspend, render (skip if the GPU stays awake)" },
	{ "stress", "stress", t_stress, true, "4 threads with a context each, rendering and computing" },
	{ "soak", "stress", t_soak, true, "100 rounds of render, compute and geometry on one context" },
	{ "churn", "stress", t_churn, true, "20 processes one after the other, each with its own device" },
	{ "ctx-switch", "stress", t_ctx_switch, true, "2 processes (2 sets of firmware contexts) rendering and computing" },
	{ "many-ctx", "stress", t_many_ctx, true, "12 processes at once (--groups): more address spaces than MMU slots" },
	{ "kill-busy", "stress", t_kill_busy, true, "10 processes killed in the middle of long jobs" },
	{ 0 },
};
const struct test tests_hwr[] = {
	{ "hwr-lockup", "hwr", t_hwr_lockup, false, "[not in all] endless compute job in another process: reset, this context unharmed" },
	{ "hwr-frag", "hwr", t_hwr_frag, false, "[not in all] the same with an endless fragment shader" },
	{ "hwr-geom", "hwr", t_hwr_geom, false, "[not in all] the same with an endless vertex shader" },
	{ "hwr-fault", "hwr", t_hwr_fault, false, "[not in all] compute writes to unmapped memory (skip if contained)" },
	{ "hwr-3d-fault", "hwr", t_hwr_3d_fault, false, "[not in all] fragment writes to unmapped memory (skip if contained)" },
	{ "prio-3d", "prio", t_prio_3d, false, "[not in all] long low-priority fragment job vs high-priority probes" },
	{ "prio-ta", "prio", t_prio_ta, false, "[not in all] long low-priority geometry job vs high-priority probes" },
	{ "prio-cdm", "prio", t_prio_cdm, false, "[not in all] long low-priority compute job vs high-priority probes" },
	{ "child-work", "child", t_child_work, false, "" },
	{ "child-busy", "child", t_child_busy, false, "" },
	{ "child-hang-cs", "child", t_child_hang_cs, false, "" },
	{ "child-hang-fs", "child", t_child_hang_fs, false, "" },
	{ "child-hang-vs", "child", t_child_hang_vs, false, "" },
	{ "child-fault-cs", "child", t_child_fault_cs, false, "" },
	{ "child-fault-fs", "child", t_child_fault_fs, false, "" },
	{ 0 },
};
