// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * render and second: geometry + fragment jobs. Frames, tiny triangles, parameter
 * buffer growth and partial renders, layered targets, multisampling, depth and
 * stencil across passes, vertex input, indirect draws, queries, formats.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "battery.h"

/* Samples a 2D texture texel by texel into the bound target. */
static const char FS_FETCH[] =
	"uniform sampler2D tex;\n"
	"layout(location = 0) out vec4 o;\n"
	"void main() { o = texelFetch(tex, ivec2(gl_FragCoord.xy), 0); }\n";

static void color(GLuint p, float r, float g, float b, float a)
{
	glUseProgram(p);
	glUniform4f(uni(p, "color"), r, g, b, a);
}

/* A full-screen draw limited to a rectangle by the scissor. */
static void rect(int x, int y, int w, int h)
{
	glEnable(GL_SCISSOR_TEST);
	glScissor(x, y, w, h);
	draw_full();
	glDisable(GL_SCISSOR_TEST);
}

static enum result t_multiframe(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 256), h = OPT(o->height, 256), n = OPT(o->frames, 8);
	GLuint p = prog(g, VS_FULL, FS_LCG);
	struct tgt t;

	CHECK(tgt_create(g, &t, w, h, GL_RGBA8, 0));
	for (uint32_t f = 0; f < n; f++) {
		struct lcg_ctx c = { OPT(o->seed, 1) + f, OPT(o->iters, 4) };

		glClear(GL_COLOR_BUFFER_BIT);
		lcg_draw(p, c.seed, c.iters);
		CHECK(check_fb(g, r, "frame", w, h, 0, lcg_expect, &c));
		r->frames++;
	}
	DETAIL(r, "%ux%u, %u frames", w, h, n);
	return g->err;
}

static enum result t_preta(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 512), h = OPT(o->height, 512), n = OPT(o->frames, 2);
	struct grid gr = { .seed = OPT(o->seed, 1) };
	GLuint p = grid_prog(g);
	struct tgt t;

	grid_plan(&gr, w, h, OPT(o->tris, 100000), 2);
	CHECK(tgt_create(g, &t, w, h, GL_RGBA8, 0));
	for (uint32_t f = 0; f < n; f++, gr.seed++) {
		glClear(GL_COLOR_BUFFER_BIT);
		grid_draw(p, &gr);
		CHECK(check_fb(g, r, "grid", w, h, 0, grid_expect, &gr));
		r->frames++;
	}
	DETAIL(r, "%ux%u, %llu triangles, %u frames", w, h, (unsigned long long)grid_tris(&gr), n);
	return g->err;
}

/* The depth left by a grid must be that of its last layer, stored by the partial renders too. */
static enum result check_grid_depth(struct gl *g, struct report *r, const struct tgt *t,
				    const struct grid *gr)
{
	GLuint p = prog(g, VS_FULL,
		"uniform sampler2D tex;\nuniform float want;\n"
		"layout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	float d = texelFetch(tex, ivec2(gl_FragCoord.xy), 0).x;\n"
		"	o = abs(d - want) < 1e-5 ? vec4(0, 1, 0, 1) : vec4(1, d, 0, 1);\n"
		"}\n");
	struct tgt c;

	CHECK(tgt_create(g, &c, t->w, t->h, GL_RGBA8, 0));
	glDisable(GL_DEPTH_TEST);
	glBindTexture(GL_TEXTURE_2D, t->ds);
	glUniform1f(uni(p, "want"), 1.0f - (float)gr->layers / (float)(gr->layers + 1));
	draw_full();
	return check_solid(g, r, "stored depth", t->w, t->h, 0, (struct rgba){ 0, 255, 0, 255 });
}

static enum result t_bigpb(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 1024), h = OPT(o->height, 1024), n = OPT(o->frames, 1);
	struct grid gr = { .seed = OPT(o->seed, 1), .depth = true };
	GLuint p = grid_prog(g);
	struct tgt t;

	grid_plan(&gr, w, h, OPT(o->tris, 4000000), 2);
	CHECK(tgt_create(g, &t, w, h, GL_RGBA8, GL_DEPTH_COMPONENT32F));
	for (uint32_t f = 0; f < n; f++, gr.seed++) {
		tgt_bind(&t);
		glEnable(GL_DEPTH_TEST);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		grid_draw(p, &gr);
		CHECK(check_fb(g, r, "grid", w, h, 0, grid_expect, &gr));
		r->frames++;
	}
	DETAIL(r, "%ux%u + D32F, %llu triangles", w, h, (unsigned long long)grid_tris(&gr));
	return check_grid_depth(g, r, &t, &gr);
}

/* ------------------------------------------------------------ layered targets */
/* A 2D array with a framebuffer of all its layers: layered (GL) or multiview (both). */
static enum result layered(struct gl *g, struct tgt *t, uint32_t w, uint32_t h, uint32_t layers,
			   bool views)
{
	*t = (struct tgt){ .w = w, .h = h, .layers = layers, .fmt = GL_RGBA8 };
	glGenTextures(1, &t->tex);
	glBindTexture(GL_TEXTURE_2D_ARRAY, t->tex);
	glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, (GLsizei)w, (GLsizei)h, (GLsizei)layers);
	glGenFramebuffers(1, &t->fb);
	tgt_bind(t);
	if (views) {
		PROC(PFNGLFRAMEBUFFERTEXTUREMULTIVIEWOVRPROC, glFramebufferTextureMultiviewOVR);

		if (!p_glFramebufferTextureMultiviewOVR)
			return R_SKIP;
		p_glFramebufferTextureMultiviewOVR(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t->tex, 0, 0,
						 (GLsizei)layers);
	} else {
#if GLES
		return R_SKIP;
#else
		glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t->tex, 0);
#endif
	}
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		return fail(g, R_SETUP, "%u-layer framebuffer incomplete", layers);
	return gl_check(g, "layered target");
}

static void read_layer(const struct tgt *t, uint32_t layer)
{
	static _Thread_local GLuint fb;
	GLint cur;

	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &cur);
	if (!fb || !glIsFramebuffer(fb))
		glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
	glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t->tex, 0,
				  (GLint)layer);
}

static bool has_views(void)
{
	return gl_ext("GL_OVR_multiview2") || gl_ext("GL_OVR_multiview");
}

static struct rgba layer_color(uint32_t l)
{
	return (struct rgba){ (uint8_t)(40 * l + 15), (uint8_t)(255 - 30 * l), (uint8_t)(l * 7), 255 };
}

static enum result t_bigpb_layers(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 1024), h = OPT(o->height, 1024);
	struct grid gr = { .seed = OPT(o->seed, 1), .depth = true };
	struct tgt t;
	GLuint p;

#if GLES
	/* no layered framebuffer: the last view draws over a cleared view 0 instead */
	if (!has_views())
		return R_SKIP;
#endif
	grid_plan(&gr, w, h, OPT(o->tris, 2000000), 2);
	p = grid_prog(g);
	/* GL: without gl_Layer the grid goes to layer 0 and the clear to all of them */
	CHECK(layered(g, &t, w, h, 4, GLES));
	glClearColor(0.2f, 0.4f, 0.6f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
#if GLES
	GLuint q = prog_ext(g, "#extension GL_OVR_multiview2 : require\n",
		"layout(num_views = 4) in;\n"
		"uniform uint cells, layers, seed;\n"
		"flat out uint hsh;\n"
		"void main() {\n"
		"	uint v = uint(gl_VertexID), q = v / 6u, k = v % 6u;\n"
		"	uint cell = q % (cells * cells), layer = q / (cells * cells);\n"
		"	uvec2 c = uvec2(cell % cells, cell / cells);\n"
		"	uvec2 d = uvec2(k == 1u || k == 2u || k == 4u ? 1u : 0u,\n"
		"			k == 2u || k == 4u || k == 5u ? 1u : 0u);\n"
		"	vec2 p = vec2(c + d) / float(cells) * 2.0 - 1.0;\n"
		"	hsh = (cell * 2654435761u) ^ (layer * 40503u + 0x9E3779B9u) ^ seed;\n"
		"	hsh ^= hsh >> 15;\n"
		"	gl_Position = gl_ViewID_OVR == 0u ? vec4(p, 0, 1) : vec4(-2, -2, -2, 1);\n"
		"}\n",
		"flat in uint hsh;\n"
		"layout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	o = vec4(vec3(uvec3(hsh, hsh >> 8, hsh >> 16) & 255u) / 255.0, 1.0);\n"
		"}\n");

	(void)p;
	glUniform1ui(uni(q, "cells"), gr.cells);
	glUniform1ui(uni(q, "layers"), gr.layers);
	glUniform1ui(uni(q, "seed"), gr.seed);
	glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(grid_tris(&gr) * 3));
#else
	grid_draw(p, &gr);
#endif
	read_layer(&t, 0);
	CHECK(check_fb(g, r, "layer 0", w, h, 0, grid_expect, &gr));
	for (uint32_t l = 1; l < 4; l++) {
		read_layer(&t, l);
		CHECK(check_solid(g, r, "cleared layer", w, h, 0, (struct rgba){ 51, 102, 153, 255 }));
	}
	DETAIL(r, "%ux%u, 4 layers, %llu triangles", w, h, (unsigned long long)grid_tris(&gr));
	return g->err;
}

static enum result t_rta(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 128), h = OPT(o->height, 128);
	struct tgt t;

	if (GLES || !gl_ext("GL_ARB_shader_viewport_layer_array"))
		return R_SKIP;
	CHECK(layered(g, &t, w, h, 6, false));
	/* a layered clear alone, then one instance per layer over half of it */
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	for (uint32_t l = 0; l < 6; l++) {
		read_layer(&t, l);
		CHECK(check_solid(g, r, "layered clear", w, h, 0, (struct rgba){ 255, 0, 0, 255 }));
	}
	GLuint p = prog_ext(g, "#extension GL_ARB_shader_viewport_layer_array : require\n",
		"flat out int l;\n"
		"void main() {\n"
		"	vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));\n"
		"	gl_Position = vec4(p - 1.0, 0.0, 1.0);\n"
		"	gl_Layer = l = gl_InstanceID;\n"
		"}\n",
		"flat in int l;\n"
		"layout(location = 0) out vec4 o;\n"
		"void main() { o = vec4(40 * l + 15, 255 - 30 * l, l * 7, 255) / 255.0; }\n");

	(void)p;
	tgt_bind(&t);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 6);
	for (uint32_t l = 0; l < 6; l++) {
		read_layer(&t, l);
		CHECK(check_solid(g, r, "gl_Layer", w, h, 0, layer_color(l)));
	}
	DETAIL(r, "%ux%u, 6 layers, clear and gl_Layer", w, h);
	return g->err;
}

static enum result t_multiview(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 128), h = OPT(o->height, 128);
	GLint max = 0;

	if (!has_views())
		return R_SKIP;
	glGetIntegerv(GL_MAX_VIEWS_OVR, &max);
	for (int n = 2; n <= max && n <= 6; n++) {
		char vs[512];
		struct tgt t;

		snprintf(vs, sizeof(vs),
			 "layout(num_views = %d) in;\nflat out int l;\n"
			 "void main() {\n"
			 "	vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));\n"
			 "	gl_Position = vec4(p - 1.0, 0.0, 1.0);\n"
			 "	l = int(gl_ViewID_OVR);\n"
			 "}\n", n);
		prog_ext(g, "#extension GL_OVR_multiview2 : require\n", vs,
			"flat in int l;\n"
			"layout(location = 0) out vec4 o;\n"
			"void main() { o = vec4(40 * l + 15, 255 - 30 * l, l * 7, 255) / 255.0; }\n");
		CHECK(layered(g, &t, w, h, (uint32_t)n, true));
		glClear(GL_COLOR_BUFFER_BIT);
		draw_full();
		for (uint32_t l = 0; l < (uint32_t)n; l++) {
			read_layer(&t, l);
			CHECK(check_solid(g, r, "view", w, h, 0, layer_color(l)));
		}
		r->frames++;
	}
	DETAIL(r, "%ux%u, 2 to %d views", w, h, max < 6 ? max : 6);
	return g->err;
}

/* ------------------------------------------------------------ depth, stencil, samples */
static struct rgba halves(uint32_t x, uint32_t, const void *ctx)
{
	const struct rgba *c = ctx;     /* left, right */
	uint32_t half = (uint32_t)c[2].r * 64;

	return x < half ? c[0] : c[1];
}

static enum result t_zs_load(struct gl *g, const struct opts *, struct report *r)
{
	static const GLenum fmts[] = { GL_DEPTH24_STENCIL8, GL_DEPTH32F_STENCIL8,
				       GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT32F };
	GLuint p = prog(g,
		"uniform float z;\n"
		"void main() {\n"
		"	vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));\n"
		"	gl_Position = vec4(p - 1.0, z * 2.0 - 1.0, 1.0);\n"
		"}\n", FS_COLOR);

	for (int f = 0; f < 4; f++) {
		bool st = f < 2;
		struct tgt t, other;

		CHECK(tgt_create(g, &other, 32, 32, GL_RGBA8, 0));
		CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, fmts[f]));
		glUseProgram(p);
		glClearColor(0, 0, 0, 1);
		glClearDepthf(1.0f);
		glClearStencil(0);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (st ? GL_STENCIL_BUFFER_BIT : 0));
		glEnable(GL_DEPTH_TEST);
		if (st)
			glEnable(GL_STENCIL_TEST);
		/* pass 1: the left half at 0.25, stencil 1 */
		glStencilFunc(GL_ALWAYS, 1, 0xFF);
		glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
		glUniform1f(uni(p, "z"), 0.25f);
		color(p, 1, 0, 0, 1);
		rect(0, 0, 128, 256);
		/* another target in between ends the pass: depth is stored, then loaded */
		tgt_bind(&other);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_STENCIL_TEST);
		draw_full();
		CHECK(gl_finish(g, "pass 1"));
		/* pass 2: everything at 0.5, visible only on the right */
		tgt_bind(&t);
		glEnable(GL_DEPTH_TEST);
		glUniform1f(uni(p, "z"), 0.5f);
		color(p, 0, 1, 0, 1);
		draw_full();
		CHECK(gl_finish(g, "pass 2"));
		struct rgba c[3] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { .r = 2 } };

		CHECK(check_fb(g, r, "depth load", 256, 256, 0, halves, c));
		if (st) {
			/* pass 3: blue where the stencil of pass 1 is 1 */
			glDisable(GL_DEPTH_TEST);
			glEnable(GL_STENCIL_TEST);
			glStencilFunc(GL_EQUAL, 1, 0xFF);
			glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
			color(p, 0, 0, 1, 1);
			draw_full();
			c[0] = (struct rgba){ 0, 0, 255, 255 };
			CHECK(check_fb(g, r, "stencil load", 256, 256, 0, halves, c));
		}
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_STENCIL_TEST);
		r->frames++;
	}
	DETAIL(r, "D24S8, D32FS8, D16, D32F kept across passes");
	return g->err;
}

/* Left of the edge full, the edge column half covered, black after it. */
static struct rgba edge(uint32_t x, uint32_t, const void *)
{
	return x < 64 ? (struct rgba){ 255, 255, 255, 255 } :
	       x == 64 ? (struct rgba){ 128, 128, 128, 255 } : (struct rgba){ 0, 0, 0, 255 };
}

static enum result t_msaa(struct gl *g, const struct opts *, struct report *r)
{
	GLint max = 0;
	GLuint p = prog(g,
		"void main() {\n"
		"	vec2 p = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
		"	gl_Position = vec4(p.x * 64.5 / 64.0 - 1.0, p.y * 2.0 - 1.0, 0.0, 1.0);\n"
		"}\n", FS_COLOR);

	glGetIntegerv(GL_MAX_SAMPLES, &max);
	for (int s = 2; s <= max && s <= 8; s *= 2) {
		struct tgt ms, t;
		GLuint tex, fb, q;
		char fs[512];

		CHECK(tgt_create(g, &t, 128, 128, GL_RGBA8, 0));
		CHECK(tgt_create_ms(g, &ms, 128, 128, GL_RGBA8, GL_DEPTH24_STENCIL8, s));
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
		glEnable(GL_DEPTH_TEST);
		CHECK(gl_finish(g, "clear"));   /* the samples are stored and loaded again */
		color(p, 1, 1, 1, 1);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glDisable(GL_DEPTH_TEST);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t.fb);
		glBlitFramebuffer(0, 0, 128, 128, 0, 0, 128, 128, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, t.fb);
		CHECK(check_fb(g, r, "resolve", 128, 128, 1, edge, nullptr));

		/* the same resolved in a shader, sample by sample */
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, tex);
#if GLES
		glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, s, GL_RGBA8, 128, 128, GL_TRUE);
#else
		glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, s, GL_RGBA8, 128, 128, GL_TRUE);
#endif
		glGenFramebuffers(1, &fb);
		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE,
				       tex, 0);
		glClear(GL_COLOR_BUFFER_BIT);
		color(p, 1, 1, 1, 1);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		snprintf(fs, sizeof(fs),
			 "uniform sampler2DMS tex;\nlayout(location = 0) out vec4 o;\n"
			 "void main() {\n"
			 "	o = vec4(0);\n"
			 "	for (int i = 0; i < %d; i++) o += texelFetch(tex, ivec2(gl_FragCoord.xy), i);\n"
			 "	o /= %d.0;\n"
			 "}\n", s, s);
		q = prog(g, VS_FULL, fs);
		glUseProgram(q);
		tgt_bind(&t);
		draw_full();
		CHECK(check_fb(g, r, "sample fetch", 128, 128, 1, edge, nullptr));
		r->frames++;
	}
	DETAIL(r, "2 to %d samples, resolved by a blit and by a shader", max < 8 ? max : 8);
	return g->err;
}

static enum result t_mrt(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t w = OPT(o->width, 256), h = OPT(o->height, 256);
	GLint max = 0;
	GLuint fb, tex[8];
	GLenum bufs[8];
	char fs[2048];
	int n = snprintf(fs, sizeof(fs), "uniform uint seed;\n");

	glGetIntegerv(GL_MAX_DRAW_BUFFERS, &max);
	max = max < 8 ? max : 8;
	for (int i = 0; i < max; i++)
		n += snprintf(fs + n, sizeof(fs) - (size_t)n, "layout(location = %d) out vec4 o%d;\n",
			      i, i);
	n += snprintf(fs + n, sizeof(fs) - (size_t)n,
		      "vec4 v(uint k) {\n	uvec2 p = uvec2(gl_FragCoord.xy);\n"
		      "	uint x = ((p.x + p.y * 4096u) ^ (seed + k)) * 1664525u + 1013904223u;\n"
		      "	return vec4(uvec4(x, x >> 8, x >> 16, x >> 24) & 255u) / 255.0;\n}\n"
		      "void main() {\n");
	for (int i = 0; i < max; i++)
		n += snprintf(fs + n, sizeof(fs) - (size_t)n, "	o%d = v(%du);\n", i, i);
	snprintf(fs + n, sizeof(fs) - (size_t)n, "}\n");

	GLuint p = prog(g, VS_FULL, fs);

	glGenTextures(max, tex);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	for (int i = 0; i < max; i++) {
		glBindTexture(GL_TEXTURE_2D, tex[i]);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)w, (GLsizei)h);
		bufs[i] = GL_COLOR_ATTACHMENT0 + (GLenum)i;
		glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[i], GL_TEXTURE_2D, tex[i], 0);
	}
	for (int c = 1; c <= max; c++) {
		/* fewer attachments written first, then all of them */
		if (c != 1 && c != 2 && c != max / 2 && c != max)
			continue;
		glDrawBuffers(c, bufs);
		glViewport(0, 0, (GLsizei)w, (GLsizei)h);
		glUniform1ui(uni(p, "seed"), 77);
		glClear(GL_COLOR_BUFFER_BIT);
		draw_full();
		for (int i = 0; i < c; i++) {
			struct lcg_ctx x = { 77 + (uint32_t)i, 1 };

			glReadBuffer(bufs[i]);
			CHECK(check_fb(g, r, "attachment", w, h, 0, lcg_expect, &x));
		}
	}
	DETAIL(r, "%ux%u, up to %d attachments", w, h, max);
	return g->err;
}

static enum result t_sizes(struct gl *g, const struct opts *, struct report *r)
{
	static const uint32_t sz[][2] = { { 1, 1 }, { 2, 3 }, { 17, 5 }, { 33, 31 }, { 64, 64 },
		{ 127, 129 }, { 640, 480 }, { 1023, 7 }, { 7, 1023 }, { 1366, 768 }, { 1920, 1080 },
		{ 2048, 2048 }, { 4096, 4096 } };
	GLuint p = prog(g, VS_FULL, FS_LCG);
	GLint max = 0;

	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max);
	for (size_t i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
		uint32_t w = sz[i][0], h = sz[i][1];
		struct lcg_ctx c = { 1000 + (uint32_t)i, 0 };
		struct tgt t;

		if (w > (uint32_t)max || h > (uint32_t)max)
			continue;
		CHECK(tgt_create(g, &t, w, h, GL_RGBA8, 0));
		glClear(GL_COLOR_BUFFER_BIT);
		lcg_draw(p, c.seed, 0);
		CHECK(check_fb(g, r, "size", w, h, 0, lcg_expect, &c));
		tgt_free(&t);
		r->frames++;
	}
	DETAIL(r, "%u sizes from 1x1 to %s", r->frames, max >= 4096 ? "4096x4096" : "the limit");
	return g->err;
}

/* ------------------------------------------------------------ vertex input */
/* 16 x 16 cells of 8 x 8 pixels, each with the colour of its number. */
static struct rgba cell_expect(uint32_t x, uint32_t y, const void *ctx)
{
	uint32_t c = y / 8 * 16 + x / 8, salt = *(const uint32_t *)ctx;

	return (struct rgba){ (uint8_t)c, (uint8_t)(c * 7 + salt), (uint8_t)(c ^ 0x55), 255 };
}

static struct rgba pixel_expect(uint32_t x, uint32_t y, const void *)
{
	return (struct rgba){ (uint8_t)x, (uint8_t)y, (uint8_t)(x ^ y), 255 };
}

static const char VS_CELL[] =
	"layout(location = 0) in vec2 pos;\n"
	"layout(location = 1) in vec4 col;\n"
	"layout(location = 2) in vec2 off;\n"
	"flat out vec4 c;\n"
	"void main() {\n"
	"	c = col;\n"
	"	gl_Position = vec4((pos + off) / 64.0 - 1.0, 0.0, 1.0);\n"
	"	gl_PointSize = 1.0;\n"
	"}\n";
static const char FS_CELL[] =
	"flat in vec4 c;\nlayout(location = 0) out vec4 o;\nvoid main() { o = c; }\n";

struct vert { float x, y; struct rgba c; };

static void vert_attribs(void)
{
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDisableVertexAttribArray(2);
	glVertexAttrib4f(2, 0, 0, 0, 0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct vert), (void *)0);
	glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct vert), (void *)8);
}

static enum result t_vertex(struct gl *g, const struct opts *, struct report *r)
{
	static struct vert v[128 * 128];
	static uint32_t i32[256 * 6];
	static uint16_t i16[256 * 6];
	static uint8_t i8[64 * 6];
	GLuint p = prog(g, VS_CELL, FS_CELL), b[4];
	struct tgt t;
	uint32_t salt = 3;

	CHECK(tgt_create(g, &t, 128, 128, GL_RGBA8, 0));
	for (uint32_t c = 0; c < 256; c++) {
		static const uint8_t q[6] = { 0, 1, 2, 2, 1, 3 };

		for (uint32_t k = 0; k < 4; k++)
			v[c * 4 + k] = (struct vert){ (float)(c % 16 * 8 + (k & 1) * 8),
						      (float)(c / 16 * 8 + (k >> 1) * 8),
						      cell_expect(c % 16 * 8, c / 16 * 8, &salt) };
		for (uint32_t k = 0; k < 6; k++) {
			i32[c * 6 + k] = c * 4 + q[k];
			i16[c * 6 + k] = (uint16_t)(c * 4 + q[k]);
			if (c < 64)
				i8[c * 6 + k] = (uint8_t)(c * 4 + q[k]);
		}
	}
	glGenBuffers(4, b);
	glBindBuffer(GL_ARRAY_BUFFER, b[0]);
	glBufferData(GL_ARRAY_BUFFER, 256 * 4 * sizeof(v[0]), v, GL_STATIC_DRAW);
	vert_attribs();
	for (int pass = 0; pass < 3; pass++) {
		glClear(GL_COLOR_BUFFER_BIT);
		glUseProgram(p);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
		if (pass == 0) {
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(i32), i32, GL_STATIC_DRAW);
			glDrawElements(GL_TRIANGLES, 256 * 6, GL_UNSIGNED_INT, nullptr);
		} else if (pass == 1) {
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(i16), i16, GL_STATIC_DRAW);
			glDrawElements(GL_TRIANGLES, 256 * 6, GL_UNSIGNED_SHORT, nullptr);
		} else {
			/* 64 cells at a time: 8-bit indices and a base vertex by the pointer */
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(i8), i8, GL_STATIC_DRAW);
			for (uintptr_t k = 0; k < 4; k++) {
				size_t at = k * 256 * sizeof(struct vert);

				glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct vert),
						      (void *)at);
				glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE,
						      sizeof(struct vert), (void *)(at + 8));
				glDrawElements(GL_TRIANGLES, 64 * 6, GL_UNSIGNED_BYTE, nullptr);
			}
		}
		CHECK(check_fb(g, r, pass == 0 ? "32-bit indices" : pass == 1 ? "16-bit indices" :
			       "8-bit indices", 128, 128, 0, cell_expect, &salt));
	}

	/* instances: one quad, colour and offset per instance */
	struct vert inst[256];

	for (uint32_t c = 0; c < 256; c++)
		inst[c] = (struct vert){ (float)(c % 16 * 8), (float)(c / 16 * 8), v[c * 4].c };
	vert_attribs();
	glBindBuffer(GL_ARRAY_BUFFER, b[2]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(inst), inst, GL_STREAM_DRAW);
	glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct vert), (void *)8);
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(struct vert), (void *)0);
	glEnableVertexAttribArray(2);
	glVertexAttribDivisor(1, 1);
	glVertexAttribDivisor(2, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 256);
	CHECK(check_fb(g, r, "instances", 128, 128, 0, cell_expect, &salt));
	glVertexAttribDivisor(1, 0);
	glVertexAttribDivisor(2, 0);

	/* a point per pixel, then a line per row */
	for (uint32_t i = 0; i < 128 * 128; i++)
		v[i] = (struct vert){ (float)(i % 128) + 0.5f, (float)(i / 128) + 0.5f,
				      pixel_expect(i % 128, i / 128, nullptr) };
	glBindBuffer(GL_ARRAY_BUFFER, b[3]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STREAM_DRAW);
	vert_attribs();
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArrays(GL_POINTS, 0, 128 * 128);
	CHECK(check_fb(g, r, "points", 128, 128, 0, pixel_expect, nullptr));

	for (uint32_t y = 0; y < 128; y++)
		for (uint32_t k = 0; k < 2; k++)
			v[y * 2 + k] = (struct vert){ (float)(k * 128), (float)y + 0.5f,
						      { (uint8_t)(y * 2), 9, 200, 255 } };
	glBufferData(GL_ARRAY_BUFFER, 256 * sizeof(v[0]), v, GL_STREAM_DRAW);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArrays(GL_LINES, 0, 256);
	uint8_t *px = malloc(128 * 128 * 4);

	glReadPixels(0, 0, 128, 128, GL_RGBA, GL_UNSIGNED_BYTE, px);
	uint32_t bad = 0;

	for (uint32_t y = 0; y < 128; y++)
		for (uint32_t x = 1; x < 127; x++)
			bad += px[(y * 128 + x) * 4] != y * 2 || px[(y * 128 + x) * 4 + 2] != 200;
	free(px);
	r->checked += 128 * 126;
	if (bad)
		return fail(g, R_MISMATCH, "lines: %u pixels differ", bad);
	DETAIL(r, "8/16/32-bit indices, 256 instances, 16384 points, 128 lines");
	return gl_check(g, "vertex");
}

/* ------------------------------------------------------------ indirect */
/* Cell number = gl_InstanceID + uniform base; the quad comes from gl_VertexID. */
static const char VS_ICELL[] =
	"uniform int base;\n"
	"flat out vec4 c;\n"
	"void main() {\n"
	"	int k = gl_VertexID % 6, n = base + gl_VertexID / 6 + gl_InstanceID;\n"
	"	ivec2 d = ivec2(k == 1 || k == 2 || k == 4 ? 1 : 0, k == 2 || k == 4 || k == 5 ? 1 : 0);\n"
	"	vec2 p = vec2((ivec2(n % 16, n / 16) + d) * 8);\n"
	"	c = vec4(n & 255, (n * 7 + 3) & 255, (n ^ 0x55) & 255, 255) / 255.0;\n"
	"	gl_Position = vec4(p / 64.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

static bool multi_draw(GLsizei n)
{
	typedef void (GL_APIENTRY *fn_t)(GLenum, const void *, GLsizei, GLsizei);

	if (!gl_ext(GLES ? "GL_EXT_multi_draw_indirect" : "GL_ARB_multi_draw_indirect"))
		return false;
	fn_t f = (fn_t)(void (*)(void))eglGetProcAddress(
		GLES ? "glMultiDrawArraysIndirectEXT" : "glMultiDrawArraysIndirect");

	if (f)
		f(GL_TRIANGLES, nullptr, n, 0);
	return f != nullptr;
}

static enum result t_indirect(struct gl *g, const struct opts *, struct report *r)
{
	GLuint p = prog(g, VS_ICELL, FS_CELL), b[3];
	uint32_t salt = 3, idx[256 * 6];
	const char *what[] = { "arrays", "elements", "multi-draw", "GPU-written" };
	struct tgt t;

	CHECK(tgt_create(g, &t, 128, 128, GL_RGBA8, 0));
	for (uint32_t i = 0; i < 256 * 6; i++)
		idx[i] = i;
	glGenBuffers(3, b);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
	for (int m = 0; m < 4; m++) {
		/* count, instances, first, base instance / first, base vertex, 0 */
		const uint32_t arr[4] = { 6, 256, 0, 0 }, el[5] = { 256 * 6, 1, 0, 0, 0 };

		glBindBuffer(GL_DRAW_INDIRECT_BUFFER, b[0]);
		glUseProgram(p);
		glUniform1i(uni(p, "base"), 0);
		glClear(GL_COLOR_BUFFER_BIT);
		if (m == 0) {
			glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(arr), arr, GL_STATIC_DRAW);
			glDrawArraysIndirect(GL_TRIANGLES, nullptr);
		} else if (m == 1) {
			glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(el), el, GL_STATIC_DRAW);
			glDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr);
		} else if (m == 2) {
			uint32_t md[256][4];

			for (uint32_t i = 0; i < 256; i++)
				memcpy(md[i], (uint32_t[]){ 6, 1, i * 6, 0 }, 16);
			glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(md), md, GL_STATIC_DRAW);
			if (!multi_draw(256))
				continue;
		} else {
			if (!g->has_compute)
				continue;
			GLuint c = prog_cs(g, nullptr,
				"layout(local_size_x = 1) in;\n"
				"layout(std430, binding = 0) buffer B { uint d[]; };\n"
				"void main() { d[0] = 6u; d[1] = 256u; d[2] = 0u; d[3] = 0u; }\n");

			glBufferData(GL_DRAW_INDIRECT_BUFFER, 16, nullptr, GL_DYNAMIC_DRAW);
			glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b[0]);
			glDispatchCompute(1, 1, 1);
			glMemoryBarrier(GL_COMMAND_BARRIER_BIT);
			glDeleteProgram(c);
			glUseProgram(p);
			glDrawArraysIndirect(GL_TRIANGLES, nullptr);
		}
		CHECK(check_fb(g, r, what[m], 128, 128, 0, cell_expect, &salt));
		r->frames++;
	}
	DETAIL(r, "%u kinds of indirect draw", r->frames);
	return gl_check(g, "indirect");
}

static enum result t_many_draws(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->iters, 20000), salt = 3;
	GLuint p = prog(g, VS_ICELL, FS_CELL);
	GLint base = uni(p, "base");
	struct tgt t;

	CHECK(tgt_create(g, &t, 128, 128, GL_RGBA8, 0));
	n = (n + 255) & ~255u;
	glClear(GL_COLOR_BUFFER_BIT);
	for (uint32_t i = 0; i < n; i++) {
		glUniform1i(base, (GLint)(i & 255));
		glDrawArrays(GL_TRIANGLES, 0, 6);
	}
	DETAIL(r, "%u draws with a uniform change each", n);
	return check_fb(g, r, "cells", 128, 128, 0, cell_expect, &salt);
}

/* ------------------------------------------------------------ queries, feedback */
static enum result t_queries(struct gl *g, const struct opts *, struct report *r)
{
	GLuint p = prog(g, VS_FULL, FS_COLOR), q[64];
	struct tgt t;

	CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, GL_DEPTH_COMPONENT24));
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glGenQueries(64, q);
	color(p, 1, 1, 1, 1);
	/* rectangles of i x i pixels; number 0 draws nothing */
	for (int i = 0; i < 64; i++) {
		GLenum kind = GLES ? GL_ANY_SAMPLES_PASSED : 0x8914 /* GL_SAMPLES_PASSED */;

		glBeginQuery(kind, q[i]);
		rect(0, 0, i, i);
		glEndQuery(kind);
		if (i == 31)
			CHECK(gl_finish(g, "half of the queries"));
	}
	for (int i = 0; i < 64; i++) {
		GLuint got = 0, want = GLES ? i > 0 : (GLuint)(i * i);

		glGetQueryObjectuiv(q[i], GL_QUERY_RESULT, &got);
		if (GLES)
			got = !!got;
		CHECK(check_u32(g, r, "occlusion", &got, &want, 1));
	}
	DETAIL(r, "64 occlusion queries over 2 passes (%s)", GLES ? "any samples" : "exact counts");
	return gl_check(g, "queries");
}

static enum result t_xfb(struct gl *g, const struct opts *o, struct report *r)
{
	static const char *const vars[] = { "a", "b" };
	uint32_t n = OPT(o->iters, 30000) / 3 * 3;
	GLuint p = prog_xfb(g,
		"flat out uvec2 a;\nflat out uint b;\n"
		"void main() {\n"
		"	uint v = uint(gl_VertexID);\n"
		"	a = uvec2(v, v * 1664525u + 1013904223u);\n"
		"	b = v ^ 0xA5A5A5A5u;\n"
		"	gl_Position = vec4(0, 0, 0, 1);\n"
		"}\n", vars, 2);
	GLuint buf, tf, q, prims = 0, want = n / 3;
	struct tgt t;
	uint32_t *got = malloc(n * 12), *exp = malloc(n * 12);

	if (tgt_create(g, &t, 32, 32, GL_RGBA8, 0) != R_PASS || !got || !exp)
		goto out;
	glGenBuffers(1, &buf);
	glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buf);
	glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, n * 12, nullptr, GL_DYNAMIC_COPY);
	glGenTransformFeedbacks(1, &tf);
	glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tf);
	glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf);
	glUseProgram(p);
	glEnable(GL_RASTERIZER_DISCARD);
	glGenQueries(1, &q);
	glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q);
	glBeginTransformFeedback(GL_TRIANGLES);
	/* paused and resumed in the middle: the offset is kept */
	glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(n / 6 * 3));
	glPauseTransformFeedback();
	glFlush();
	glResumeTransformFeedback();
	glDrawArrays(GL_TRIANGLES, (GLint)(n / 6 * 3), (GLsizei)(n - n / 6 * 3));
	glEndTransformFeedback();
	glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
	glDisable(GL_RASTERIZER_DISCARD);
	for (uint32_t i = 0; i < n; i++) {
		exp[i * 3] = i;
		exp[i * 3 + 1] = lcg(i, 1);
		exp[i * 3 + 2] = i ^ 0xA5A5A5A5u;
	}
	if (buf_read(g, buf, 0, n * 12, got) != R_PASS)
		goto out;
	check_u32(g, r, "captured vertices", got, exp, n * 3);
	glGetQueryObjectuiv(q, GL_QUERY_RESULT, &prims);
	check_u32(g, r, "primitives written", &prims, &want, 1);
	DETAIL(r, "%u vertices captured, no rasterization", n);
out:
	free(got);
	free(exp);
	return gl_check(g, "xfb");
}

/* ------------------------------------------------------------ formats, blending, raster state */
static enum result t_formats(struct gl *g, const struct opts *, struct report *r)
{
	bool fl = !GLES || gl_ext("GL_EXT_color_buffer_float");
	const struct { GLenum f; const char *name; int bits[4]; bool need_float; } f[] = {
		{ GL_RGBA8, "RGBA8", { 8, 8, 8, 8 }, false },
		{ GL_RGB565, "RGB565", { 5, 6, 5, 0 }, false },
		{ GL_RGB5_A1, "RGB5_A1", { 5, 5, 5, 1 }, false },
		{ GL_RGBA4, "RGBA4", { 4, 4, 4, 4 }, false },
		{ GL_RGB10_A2, "RGB10_A2", { 10, 10, 10, 2 }, false },
		{ GL_SRGB8_ALPHA8, "SRGB8_A8", { 0, 0, 0, 8 }, false },
		{ GL_RG8, "RG8", { 8, 8, -1, 0 }, false },
		{ GL_R8, "R8", { 8, -1, -1, 0 }, false },
		{ GL_RGBA16F, "RGBA16F", { 0, 0, 0, 0 }, true },
		{ GL_RGBA32F, "RGBA32F", { 0, 0, 0, 0 }, true },
		{ GL_R11F_G11F_B10F, "R11G11B10F", { 0, 0, 0, 0 }, true },
		{ GL_R32F, "R32F", { 0, -1, -1, 0 }, true },
	};
	const float c[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
	GLuint p = prog(g, VS_FULL, FS_COLOR), q = prog(g, VS_FULL, FS_FETCH);
	uint32_t n = 0;

	if (!GLES)
		glEnable(0x8DB9 /* GL_FRAMEBUFFER_SRGB */);
	for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		struct tgt t, out;
		uint8_t e[4];

		if (f[i].need_float && !fl)
			continue;
		CHECK(tgt_create(g, &t, 100, 60, f[i].f, 0));
		CHECK(tgt_create(g, &out, 100, 60, GL_RGBA8, 0));
		tgt_bind(&t);
		glClear(GL_COLOR_BUFFER_BIT);
		color(p, c[0], c[1], c[2], c[3]);
		draw_full();
		glUseProgram(q);
		glBindTexture(GL_TEXTURE_2D, t.tex);
		tgt_bind(&out);
		draw_full();
		for (int k = 0; k < 4; k++) {
			float m = (float)((1 << (f[i].bits[k] > 0 ? f[i].bits[k] : 0)) - 1);
			float x = f[i].bits[k] < 0 ? 0 : f[i].bits[k] ? roundf(c[k] * m) / m : c[k];

			e[k] = (uint8_t)lroundf(x * 255);
		}
		/* the blue of R11G11B10F has 5 bits of mantissa */
		CHECK(check_solid(g, r, f[i].name, 100, 60, f[i].f == GL_R11F_G11F_B10F ? 3 : 1,
				  (struct rgba){ e[0], e[1], e[2], e[3] }));
		tgt_free(&t);
		tgt_free(&out);
		n++;
	}
	if (!GLES)
		glDisable(0x8DB9);

	/* integer targets: the exact value */
	const struct { GLenum f; uint32_t mask; } u[] = { { GL_RGBA8UI, 0xFF }, { GL_RGBA16UI, 0xFFFF },
							  { GL_RGBA32UI, 0xFFFFFFFF } };
	GLuint pi = prog(g, VS_FULL,
		"uniform uint mask;\nlayout(location = 0) out uvec4 o;\n"
		"void main() { uvec2 p = uvec2(gl_FragCoord.xy);\n"
		"	o = uvec4(p, p.x * 2654435761u, 0xDEADBEEFu) & mask; }\n");

	for (int i = 0; i < 3; i++) {
		static uint32_t got[100 * 60 * 4], want[100 * 60 * 4];
		struct tgt t;

		CHECK(tgt_create(g, &t, 100, 60, u[i].f, 0));
		glUseProgram(pi);
		glUniform1ui(uni(pi, "mask"), u[i].mask);
		draw_full();
		CHECK(gl_finish(g, "integer target"));
		glReadPixels(0, 0, 100, 60, GL_RGBA_INTEGER, GL_UNSIGNED_INT, got);
		for (uint32_t k = 0; k < 100 * 60; k++) {
			uint32_t x = k % 100;

			want[k * 4] = x & u[i].mask;
			want[k * 4 + 1] = k / 100 & u[i].mask;
			want[k * 4 + 2] = x * 2654435761u & u[i].mask;
			want[k * 4 + 3] = 0xDEADBEEFu & u[i].mask;
		}
		CHECK(check_u32(g, r, "integer target", got, want, 100 * 60 * 4));
		n++;
	}
	DETAIL(r, "%u colour formats", n);
	return g->err;
}

static struct rgba blend_expect(uint32_t x, uint32_t y, const void *)
{
	/* discard on odd squares; 3 additive draws of 40, red masked off */
	bool on = ((x / 4 + y / 4) & 1) == 0;

	return on ? (struct rgba){ 0, 120, 120, 255 } : (struct rgba){ 0, 0, 0, 255 };
}

static enum result t_blend(struct gl *g, const struct opts *, struct report *r)
{
	GLuint p = prog(g, VS_FULL,
		"layout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	ivec2 q = ivec2(gl_FragCoord.xy) / 4;\n"
		"	if (((q.x + q.y) & 1) != 0) discard;\n"
		"	o = vec4(vec3(40.0 / 255.0), 0.0);\n"
		"}\n");
	GLuint s = prog(g, VS_FULL, FS_COLOR);
	struct tgt t;

	CHECK(tgt_create(g, &t, 128, 128, GL_RGBA8, 0));
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(p);
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE);
	glColorMask(GL_FALSE, GL_TRUE, GL_TRUE, GL_TRUE);
	for (int i = 0; i < 3; i++)
		draw_full();
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	CHECK(check_fb(g, r, "discard + add", 128, 128, 0, blend_expect, nullptr));
	/* 200 * 0.5 + 100 * 0.5 */
	glClearColor(200 / 255.0f, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	color(s, 100 / 255.0f, 1, 0, 0.5f);
	draw_full();
	glDisable(GL_BLEND);
	DETAIL(r, "discard, additive and alpha blending, colour mask");
	return check_solid(g, r, "alpha", 128, 128, 1, (struct rgba){ 150, 128, 0, 191 });
}

struct box { uint32_t x0, y0, x1, y1; struct rgba in, out; };
static struct rgba box_expect(uint32_t x, uint32_t y, const void *ctx)
{
	const struct box *b = ctx;

	return x >= b->x0 && x < b->x1 && y >= b->y0 && y < b->y1 ? b->in : b->out;
}

static enum result t_raster(struct gl *g, const struct opts *, struct report *r)
{
	const struct rgba black = { 0, 0, 0, 255 }, red = { 255, 0, 0, 255 };
	GLuint p = prog(g, VS_CELL, FS_CELL), f = prog(g, VS_FULL, FS_COLOR), b[2];
	struct vert v[8];
	struct tgt t;

	CHECK(tgt_create(g, &t, 128, 128, GL_RGBA8, 0));
	glClearColor(0, 0, 0, 1);

	/* a viewport and a scissor away from the origin */
	glClear(GL_COLOR_BUFFER_BIT);
	color(f, 1, 0, 0, 1);
	glViewport(24, 40, 64, 32);
	draw_full();
	glViewport(0, 0, 128, 128);
	CHECK(check_fb(g, r, "viewport", 128, 128, 0, box_expect,
		       &(struct box){ 24, 40, 88, 72, red, black }));
	glClear(GL_COLOR_BUFFER_BIT);
	rect(3, 5, 77, 99);
	CHECK(check_fb(g, r, "scissor", 128, 128, 0, box_expect,
		       &(struct box){ 3, 5, 80, 104, red, black }));
	glEnable(GL_SCISSOR_TEST);
	glScissor(10, 20, 30, 40);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0, 0, 0, 1);

	/* two strips joined by a restart index, then a fan; back faces culled */
	for (uint32_t i = 0; i < 8; i++)
		v[i] = (struct vert){ (float)((i & 1) * 32 + i / 4 * 32 + 16),
				      (float)((i >> 1 & 1) * 64 + 16), red };
	glGenBuffers(2, b);
	glBindBuffer(GL_ARRAY_BUFFER, b[0]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STREAM_DRAW);
	vert_attribs();
	glUseProgram(p);
	glClear(GL_COLOR_BUFFER_BIT);
	const uint16_t idx[] = { 0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7 };

	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
#if GLES
	glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
#else
	glEnable(GL_PRIMITIVE_RESTART);
	glPrimitiveRestartIndex(0xFFFF);
#endif
	glEnable(GL_CULL_FACE);
	glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_SHORT, nullptr);
	CHECK(check_fb(g, r, "restart", 128, 128, 0, box_expect,
		       &(struct box){ 16, 16, 80, 80, red, black }));
	glCullFace(GL_FRONT);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_SHORT, nullptr);
	CHECK(check_solid(g, r, "culled", 128, 128, 0, black));
	glDisable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	const float fan[6][2] = { { 64, 64 }, { 32, 32 }, { 96, 32 }, { 96, 96 }, { 32, 96 }, { 32, 32 } };

	for (int i = 0; i < 6; i++)
		v[i] = (struct vert){ fan[i][0], fan[i][1], red };
	glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STREAM_DRAW);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 6);
	DETAIL(r, "viewport, scissor, strips with restart, culling, fan");
	return check_fb(g, r, "fan", 128, 128, 0, box_expect,
			&(struct box){ 32, 32, 96, 96, red, black });
}

/* A render with no attachments at all: the fragments only count themselves. */
static enum result t_no_attach(struct gl *g, const struct opts *, struct report *r)
{
	GLuint fb, b, zero = 0, got = 0, want = 200 * 100;

	if (!GLES && (!gl_ext("GL_ARB_framebuffer_no_attachments") ||
		      !gl_ext("GL_ARB_shader_storage_buffer_object")))
		return R_SKIP;
	GLint blocks = 0;

	glGetIntegerv(0x90DA /* GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS */, &blocks);
	if (!blocks)
		return R_SKIP;
	prog_ext(g, GLES ? "" : "#extension GL_ARB_shader_storage_buffer_object : require\n"
				"#extension GL_ARB_shading_language_420pack : require\n", VS_FULL,
		 "layout(std430, binding = 0) buffer B { uint n; };\n"
		 "void main() { atomicAdd(n, 1u); }\n");
	glGenBuffers(1, &b);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b);
	glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &zero, GL_DYNAMIC_COPY);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_WIDTH, 200);
	glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_HEIGHT, 100);
	glViewport(0, 0, 200, 100);
	draw_full();
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	CHECK(buf_read(g, b, 0, 4, &got));
	DETAIL(r, "200x100, no attachments, %u fragments", got);
	return check_u32(g, r, "fragments", &got, &want, 1);
}

/* ------------------------------------------------------------ chains of renders */
static enum result t_tex_chain(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 64);
	GLuint p = prog(g, VS_FULL,
		"uniform sampler2D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	ivec2 q = ivec2(gl_FragCoord.xy), s = textureSize(tex, 0);\n"
		"	o = texelFetch(tex, (q + ivec2(1, 0)) % s, 0) + vec4(0, 1.0 / 255.0, 0, 0);\n"
		"}\n");
	GLuint l = prog(g, VS_FULL,
		"layout(location = 0) out vec4 o;\n"
		"void main() { uvec2 q = uvec2(gl_FragCoord.xy); o = vec4(q.x, 0u, q.y, 255u) / 255.0; }\n");
	struct tgt t[2];

	CHECK(tgt_create(g, &t[1], 128, 128, GL_RGBA8, 0));
	CHECK(tgt_create(g, &t[0], 128, 128, GL_RGBA8, 0));
	glUseProgram(l);
	draw_full();
	glUseProgram(p);
	/* each render reads the previous one, moved by a pixel */
	for (uint32_t i = 0; i < n; i++) {
		tgt_bind(&t[(i + 1) & 1]);
		glBindTexture(GL_TEXTURE_2D, t[i & 1].tex);
		draw_full();
		r->frames++;
	}
	uint8_t *px = malloc(128 * 128 * 4);
	uint32_t bad = 0;

	glReadPixels(0, 0, 128, 128, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (uint32_t i = 0; i < 128 * 128; i++)
		bad += px[i * 4] != (i % 128 + n) % 128 || px[i * 4 + 1] != (n < 255 ? n : 255) ||
		       px[i * 4 + 2] != i / 128;
	free(px);
	r->checked += 128 * 128;
	DETAIL(r, "%u renders, each reading the one before", n);
	return bad ? fail(g, R_MISMATCH, "%u of 16384 pixels differ", bad) : gl_check(g, "chain");
}

static enum result t_mid_flush(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->frames, 200);
	GLuint p = prog(g, VS_FULL, FS_COLOR);
	struct tgt t;

	n = n < 255 ? n : 255;
	CHECK(tgt_create(g, &t, 320, 200, GL_RGBA8, GL_DEPTH24_STENCIL8));
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE);
	color(p, 1 / 255.0f, 0, 1 / 255.0f, 0);
	/* every flush ends a pass: colour and depth are stored and loaded n times */
	for (uint32_t i = 0; i < n; i++) {
		draw_full();
		glFlush();
		r->frames++;
	}
	glDisable(GL_BLEND);
	DETAIL(r, "%u flushes inside one frame", n);
	return check_solid(g, r, "sum", 320, 200, 0, (struct rgba){ (uint8_t)n, 0, (uint8_t)n, 255 });
}

static enum result t_clears(struct gl *g, const struct opts *, struct report *r)
{
	const GLenum att[] = { GL_DEPTH_STENCIL_ATTACHMENT };
	GLuint p = prog(g, VS_FULL, FS_COLOR);
	struct tgt t;

	CHECK(tgt_create(g, &t, 300, 170, GL_RGBA8, GL_DEPTH24_STENCIL8));
	/* passes with no geometry, then one whose depth is thrown away */
	for (uint32_t i = 0; i < 32; i++) {
		glClearColor((float)i / 255.0f, 0, 1, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
		CHECK(check_solid(g, r, "clear only", 300, 170, 0, (struct rgba){ (uint8_t)i, 0, 255, 255 }));
		r->frames++;
	}
	glEnable(GL_DEPTH_TEST);
	color(p, 0, 1, 0, 1);
	draw_full();
	glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, att);
	glDisable(GL_DEPTH_TEST);
	DETAIL(r, "32 clear-only passes, invalidated depth");
	return check_solid(g, r, "invalidate", 300, 170, 0, (struct rgba){ 0, 255, 0, 255 });
}

/* ------------------------------------------------------------ second */
enum between { SAME, NEWFB, NEWALL, COMPUTE, XFER, SPLIT };

static enum result second(struct gl *g, const struct opts *o, struct report *r, enum between b)
{
	struct lcg_ctx c = { OPT(o->seed, 1), 2 };
	GLuint p = prog(g, VS_FULL, FS_LCG), cs = 0, buf = 0;
	struct tgt t;

	if (b == COMPUTE) {
		if (!g->has_compute)
			return R_SKIP;
		cs = prog_cs(g, nullptr,
			"layout(local_size_x = 64) in;\n"
			"layout(std430, binding = 0) buffer B { uint d[]; };\n"
			"void main() { d[gl_GlobalInvocationID.x] = gl_GlobalInvocationID.x ^ 0xC3u; }\n");
		glGenBuffers(1, &buf);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
		glBufferData(GL_SHADER_STORAGE_BUFFER, 4096, nullptr, GL_DYNAMIC_COPY);
	}
	CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
	glClear(GL_COLOR_BUFFER_BIT);
	lcg_draw(p, c.seed, c.iters);
	CHECK(check_fb(g, r, "first", 256, 256, 0, lcg_expect, &c));

	if (b == NEWALL)
		p = prog(g, VS_FULL, FS_LCG);
	if (b == NEWFB || b == NEWALL)
		CHECK(tgt_create(g, &t, 256, 256, GL_RGBA8, 0));
	if (b == COMPUTE) {
		uint32_t got[1024], want[1024];

		glUseProgram(cs);
		glDispatchCompute(16, 1, 1);
		glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
		for (uint32_t i = 0; i < 1024; i++)
			want[i] = i ^ 0xC3u;
		CHECK(buf_read(g, buf, 0, 4096, got));
		CHECK(check_u32(g, r, "dispatch", got, want, 1024));
	}
	if (b == XFER) {
		static uint32_t up[64 * 64];
		struct tgt x;

		for (uint32_t i = 0; i < 64 * 64; i++)
			up[i] = 0xFF00FF00u;
		CHECK(tgt_create(g, &x, 64, 64, GL_RGBA8, 0));
		glBindTexture(GL_TEXTURE_2D, x.tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, up);
		CHECK(check_solid(g, r, "upload", 64, 64, 0, (struct rgba){ 0, 255, 0, 255 }));
		tgt_bind(&t);
	}
	c.seed ^= 0x5A5A;
	glClear(GL_COLOR_BUFFER_BIT);
	lcg_draw(p, c.seed, c.iters);
	if (b == SPLIT)
		CHECK(gl_finish(g, "second"));
	r->frames = 2;
	return check_fb(g, r, "second", 256, 256, 0, lcg_expect, &c);
}

#define SECOND(name, what)                                                              \
	static enum result name(struct gl *g, const struct opts *o, struct report *r)   \
	{                                                                               \
		return second(g, o, r, what);                                           \
	}
SECOND(t_second_same, SAME)
SECOND(t_second_newfb, NEWFB)
SECOND(t_second_newall, NEWALL)
SECOND(t_second_compute, COMPUTE)
SECOND(t_second_xfer, XFER)
SECOND(t_second_split, SPLIT)

const struct test tests_render[] = {
	{ "multiframe", "render", t_multiframe, true, "geometry + fragment over several frames; --iters for heavy fragments" },
	{ "pre-ta", "render", t_preta, true, "geometry-heavy frames: tiny tiled triangles (--tris, default 100K)" },
	{ "bigpb", "render", t_bigpb, true, "parameter-buffer stress: millions of triangles + D32F, stored depth checked (--tris, default 4M)" },
	{ "bigpb-layers", "render", t_bigpb_layers, true, "bigpb in one layer of a 4-layer target, the others only cleared (partial renders x layers)" },
	{ "rta", "render", t_rta, true, "6-layer render target: layered clear and gl_Layer draws (OpenGL)" },
	{ "multiview", "render", t_multiview, true, "OVR_multiview: one draw into 2 to 6 views" },
	{ "zs-load", "render", t_zs_load, true, "depth and stencil stored and loaded across passes, 4 formats" },
	{ "msaa", "render", t_msaa, true, "2x/4x/8x renders, stored and loaded, resolved by a blit and by a shader" },
	{ "mrt", "render", t_mrt, true, "up to 8 colour attachments written by one draw" },
	{ "sizes", "render", t_sizes, true, "render targets from 1x1 to 4096x4096 (unique value per pixel)" },
	{ "vertex", "render", t_vertex, true, "vertex/index buffers (8/16/32-bit), instancing, points, lines" },
	{ "indirect", "render", t_indirect, true, "indirect, indexed indirect, multi-draw and GPU-written indirect draws" },
	{ "many-draws", "render", t_many_draws, true, "20000 draws in one pass (--iters): long control streams" },
	{ "queries", "render", t_queries, true, "occlusion queries over two passes" },
	{ "xfb", "render", t_xfb, true, "transform feedback with rasterizer discard, paused and resumed" },
	{ "formats", "render", t_formats, true, "15 normalized, sRGB, float and integer colour formats" },
	{ "blend", "render", t_blend, true, "discard, additive and alpha blending, colour mask" },
	{ "raster", "render", t_raster, true, "viewport, scissor, strips with restart, culling, fans" },
	{ "no-attach", "render", t_no_attach, true, "a render with no attachments: fragments count themselves" },
	{ "tex-chain", "render", t_tex_chain, true, "64 renders, each sampling the one before" },
	{ "mid-flush", "render", t_mid_flush, true, "200 flushes inside a frame: contents stored and loaded each time" },
	{ "clears", "render", t_clears, true, "passes with no geometry; invalidated depth" },
	{ "second-same", "second", t_second_same, true, "two renders, same framebuffer" },
	{ "second-newfb", "second", t_second_newfb, true, "second render into a new texture + framebuffer" },
	{ "second-newall", "second", t_second_newall, true, "second render with a new program and framebuffer" },
	{ "second-compute", "second", t_second_compute, true, "render, compute dispatch, render" },
	{ "second-xfer", "second", t_second_xfer, true, "render, texture upload, render" },
	{ "second-split", "second", t_second_split, true, "second render, then its read-back in a later submission" },
	{ 0 },
};
