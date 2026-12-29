// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * compute, transfer and texture: dispatches, uploads, copies, blits, mipmaps,
 * buffer copies and the texture unit.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "battery.h"

static GLuint ssbo(GLuint slot, size_t size, const void *data)
{
	GLuint b;

	glGenBuffers(1, &b);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, b);
	glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)size, data, GL_DYNAMIC_COPY);
	return b;
}

static enum result t_precdm(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t n = OPT(o->groups, 1024), it = OPT(o->iters, 1000), f = OPT(o->frames, 4);
	size_t words = (size_t)n * 64;
	uint32_t *got = malloc(words * 4), *want = malloc(words * 4);
	GLint max = 65535;

	if (!g->has_compute) {
		free(got), free(want);
		return R_SKIP;
	}
	glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &max);
	if (n > (uint32_t)max)
		n = (uint32_t)max, words = (size_t)n * 64;

	GLuint p = prog_cs(g, nullptr,
		"layout(local_size_x = 64) in;\n"
		"layout(std430, binding = 0) buffer B { uint d[]; };\n"
		"uniform uint seed, iters;\n"
		"void main() {\n"
		"	uint x = gl_GlobalInvocationID.x ^ seed;\n"
		"	for (uint i = 0u; i < iters; i++) x = x * 1664525u + 1013904223u;\n"
		"	d[gl_GlobalInvocationID.x] = x;\n"
		"}\n");
	GLuint b = ssbo(0, words * 4, nullptr);

	for (uint32_t k = 0; k < f && g->err == R_PASS; k++) {
		uint32_t seed = OPT(o->seed, 1) + k;

		glUniform1ui(uni(p, "seed"), seed);
		glUniform1ui(uni(p, "iters"), it);
		glDispatchCompute(n, 1, 1);
		glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
		for (size_t i = 0; i < words; i++)
			want[i] = lcg((uint32_t)i ^ seed, it);
		if (buf_read(g, b, 0, words * 4, got) == R_PASS)
			check_u32(g, r, "dispatch", got, want, words);
		r->frames++;
	}
	free(got);
	free(want);
	DETAIL(r, "%u dispatches of %u x 64, %u iterations", f, n, it);
	return gl_check(g, "pre-cdm");
}

static enum result t_resources(struct gl *g, const struct opts *, struct report *r)
{
	if (!g->has_compute)
		return R_SKIP;

	GLint align = 256;

	glGetIntegerv(0x90DF /* GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT */, &align);
	uint32_t in[1024], got[1024], want[1024], step = (uint32_t)align / 4;
	GLuint p = prog_cs(g, nullptr,
		"layout(local_size_x = 16) in;\n"
		"layout(std140, binding = 0) uniform U { uvec4 k[4]; };\n"
		"layout(std430, binding = 0) readonly buffer I { uint i[]; };\n"
		"layout(std430, binding = 1) buffer O { uint o[256]; uint sum, mx, orr, cnt; };\n"
		"layout(rgba8, binding = 0) writeonly uniform highp image2D img;\n"
		"shared uint s[16];\n"
		"void main() {\n"
		"	uint n = gl_GlobalInvocationID.x;\n"
		"	s[gl_LocalInvocationIndex] = i[n] + k[n & 3u].y;\n"
		"	memoryBarrierShared(); barrier();\n"
		"	uint v = s[15u - gl_LocalInvocationIndex];\n"
		"	o[n] = v;\n"
		"	atomicAdd(sum, v); atomicMax(mx, v); atomicOr(orr, 1u << (n & 31u)); atomicAdd(cnt, 1u);\n"
		"	imageStore(img, ivec2(n % 16u, n / 16u), vec4(n, 255u - n, 7u, 255u) / 255.0);\n"
		"}\n");
	uint32_t k[16] = { 0, 1000, 0, 0, 0, 2000, 0, 0, 0, 3000, 0, 0, 0, 4000 };
	GLuint u, a, b;
	struct tgt t;

	for (uint32_t i = 0; i < 1024; i++)
		in[i] = i * 3;
	if (step + 256 > 1024)
		step = 0;
	CHECK(tgt_create(g, &t, 16, 16, GL_RGBA8, 0));
	glUseProgram(p);
	glGenBuffers(1, &u);
	glBindBufferBase(GL_UNIFORM_BUFFER, 0, u);
	glBufferData(GL_UNIFORM_BUFFER, sizeof(k), k, GL_STATIC_DRAW);
	a = ssbo(0, sizeof(in), in);
	glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, a, step * 4, 1024);
	memset(got, 0, sizeof(got));
	b = ssbo(1, 260 * 4, got);
	glBindImageTexture(0, t.tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
	glDispatchCompute(16, 1, 1);
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);
	memset(want, 0, sizeof(want));
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t q = (i & ~15u) + 15 - (i & 15);

		want[i] = in[q + step] + 1000 * ((q & 3) + 1);
		want[256] += want[i];
		want[257] = want[i] > want[257] ? want[i] : want[257];
	}
	want[258] = 0xFFFFFFFFu;
	want[259] = 256;
	CHECK(buf_read(g, b, 0, 260 * 4, got));
	CHECK(check_u32(g, r, "buffers", got, want, 260));

	uint8_t px[1024];

	glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t w = i | (255 - i) << 8 | 7u << 16 | 255u << 24;

		CHECK(check_u32(g, r, "image", (uint32_t *)px + i, &w, 1));
	}
	DETAIL(r, "uniform block, buffer at an offset, atomics, shared memory, image store");
	return gl_check(g, "resources");
}

static enum result t_dims(struct gl *g, const struct opts *, struct report *r)
{
	if (!g->has_compute)
		return R_SKIP;

	static uint32_t got[40 * 24 * 20], want[40 * 24 * 20];
	GLuint p = prog_cs(g, nullptr,
		"layout(local_size_x = 8, local_size_y = 4, local_size_z = 2) in;\n"
		"layout(std430, binding = 0) buffer B { uint d[]; };\n"
		"void main() {\n"
		"	uvec3 q = gl_GlobalInvocationID, s = gl_NumWorkGroups * gl_WorkGroupSize;\n"
		"	d[(q.z * s.y + q.y) * s.x + q.x] = q.x | q.y << 8 | q.z << 16 | gl_LocalInvocationIndex << 24;\n"
		"}\n");
	GLuint b = ssbo(0, sizeof(got), nullptr);

	(void)p;
	glDispatchCompute(5, 6, 10);
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	for (uint32_t z = 0, i = 0; z < 20; z++)
		for (uint32_t y = 0; y < 24; y++)
			for (uint32_t x = 0; x < 40; x++)
				want[i++] = x | y << 8 | z << 16 |
					    ((z % 2) * 32 + (y % 4) * 8 + x % 8) << 24;
	CHECK(buf_read(g, b, 0, sizeof(got), got));
	CHECK(check_u32(g, r, "3D dispatch", got, want, 40 * 24 * 20));

	/* the largest workgroup, reduced through shared memory */
	GLint max = 0;
	char src[768];

	glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &max);
	snprintf(src, sizeof(src),
		 "layout(local_size_x = %d) in;\n"
		 "layout(std430, binding = 0) buffer B { uint d[]; };\n"
		 "shared uint s[%d];\n"
		 "void main() {\n"
		 "	uint l = gl_LocalInvocationIndex, n = gl_WorkGroupSize.x;\n"
		 "	s[l] = l + gl_WorkGroupID.x;\n"
		 "	memoryBarrierShared(); barrier();\n"
		 "	for (uint h = n / 2u; h > 0u; h /= 2u) {\n"
		 "		if (l < h) s[l] += s[l + h];\n"
		 "		memoryBarrierShared(); barrier();\n"
		 "	}\n"
		 "	if (l == 0u) d[gl_WorkGroupID.x] = s[0];\n"
		 "}\n", max, max);
	prog_cs(g, nullptr, src);
	glDispatchCompute(100, 1, 1);
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	for (uint32_t i = 0; i < 100; i++)
		want[i] = (uint32_t)max * ((uint32_t)max - 1) / 2 + i * (uint32_t)max;
	CHECK(buf_read(g, b, 0, 400, got));
	DETAIL(r, "40x24x20 invocations; workgroups of %d with shared memory", max);
	return check_u32(g, r, "reduction", got, want, 100);
}

static enum result t_subgroups(struct gl *g, const struct opts *, struct report *r)
{
	if (!g->has_compute || !gl_ext("GL_KHR_shader_subgroup"))
		return R_SKIP;

	GLint feat = 0;
	uint32_t got[256], want[256];

	glGetIntegerv(0x9534 /* GL_SUBGROUP_SUPPORTED_FEATURES_KHR */, &feat);
	if (!(feat & 4))        /* arithmetic */
		return R_SKIP;
	prog_cs(g, "#extension GL_KHR_shader_subgroup_basic : require\n"
		   "#extension GL_KHR_shader_subgroup_arithmetic : require\n",
		"layout(local_size_x = 64) in;\n"
		"layout(std430, binding = 0) buffer B { uint d[]; };\n"
		"void main() {\n"
		"	uint n = subgroupAdd(1u), first = subgroupMin(gl_SubgroupInvocationID);\n"
		"	d[gl_GlobalInvocationID.x] = (n >= 1u && n <= gl_SubgroupSize && first == 0u &&\n"
		"		subgroupExclusiveAdd(1u) == gl_SubgroupInvocationID) ? 1u : 0u;\n"
		"}\n");
	GLuint b = ssbo(0, sizeof(got), nullptr);

	glDispatchCompute(4, 1, 1);
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	for (int i = 0; i < 256; i++)
		want[i] = 1;
	CHECK(buf_read(g, b, 0, sizeof(got), got));
	DETAIL(r, "arithmetic over 256 invocations");
	return check_u32(g, r, "subgroups", got, want, 256);
}

/* Compute writes an image, a render samples it, compute reads the render... */
static enum result t_cdm_frag(struct gl *g, const struct opts *o, struct report *r)
{
	if (!g->has_compute)
		return R_SKIP;

	uint32_t n = OPT(o->frames, 32);
	GLuint cs = prog_cs(g, nullptr,
		"layout(local_size_x = 8, local_size_y = 8) in;\n"
		"uniform highp sampler2D tex;\n"
		"layout(rgba8, binding = 0) writeonly uniform highp image2D img;\n"
		"void main() {\n"
		"	ivec2 q = ivec2(gl_GlobalInvocationID.xy);\n"
		"	imageStore(img, q, texelFetch(tex, q, 0) + vec4(1, 0, 0, 0) / 255.0);\n"
		"}\n");
	GLuint p = prog(g, VS_FULL,
		"uniform sampler2D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { o = texelFetch(tex, ivec2(gl_FragCoord.xy), 0) + vec4(0, 1, 0, 0) / 255.0; }\n");
	struct tgt a, b;

	CHECK(tgt_create(g, &b, 128, 128, GL_RGBA8, 0));
	CHECK(tgt_create(g, &a, 128, 128, GL_RGBA8, 0));
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	for (uint32_t i = 0; i < n; i++) {
		glUseProgram(cs);
		glBindTexture(GL_TEXTURE_2D, a.tex);
		glBindImageTexture(0, b.tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
		glDispatchCompute(16, 16, 1);
		glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
		glUseProgram(p);
		glBindTexture(GL_TEXTURE_2D, b.tex);
		tgt_bind(&a);
		draw_full();
		r->frames++;
	}
	DETAIL(r, "%u dispatches and renders, each reading the one before", n);
	return check_solid(g, r, "sum", 128, 128, 0,
			   (struct rgba){ (uint8_t)n, (uint8_t)n, 255, 255 });
}

/* ------------------------------------------------------------ transfer */
static struct rgba up_expect(uint32_t x, uint32_t y, const void *ctx)
{
	return rgba_of(lcg(x + y * 4096u + *(const uint32_t *)ctx, 1));
}

static uint32_t *pattern(uint32_t w, uint32_t h, uint32_t salt)
{
	uint32_t *p = malloc((size_t)w * h * 4);

	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++)
			p[y * w + x] = lcg(x + y * 4096u + salt, 1);
	return p;
}

static enum result t_upload(struct gl *g, const struct opts *, struct report *r)
{
	static const uint32_t sz[][2] = { { 1, 1 }, { 13, 7 }, { 256, 256 }, { 500, 333 }, { 1024, 1024 } };
	GLuint pbo[2];

	glGenBuffers(2, pbo);
	for (uint32_t i = 0; i < 5; i++) {
		uint32_t w = sz[i][0], h = sz[i][1], salt = i * 77;
		uint32_t *px = pattern(w, h, salt), *back = malloc((size_t)w * h * 4);
		struct tgt t;

		if (tgt_create(g, &t, w, h, GL_RGBA8, 0) != R_PASS)
			goto next;
		glBindTexture(GL_TEXTURE_2D, t.tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA,
				GL_UNSIGNED_BYTE, px);
		check_fb(g, r, "from memory", w, h, 0, up_expect, &salt);

		/* the same through pixel buffers, both ways, in 4 rectangles */
		glClear(GL_COLOR_BUFFER_BIT);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo[0]);
		glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)w * h * 4, px, GL_STREAM_DRAW);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)w);
		for (uint32_t q = 0; q < 4; q++) {
			uint32_t x0 = q & 1 ? w / 2 : 0, x1 = q & 1 ? w : w / 2;
			uint32_t y0 = q & 2 ? h / 2 : 0, y1 = q & 2 ? h : h / 2;

			if (x1 > x0 && y1 > y0)
				glTexSubImage2D(GL_TEXTURE_2D, 0, (GLint)x0, (GLint)y0,
						(GLsizei)(x1 - x0), (GLsizei)(y1 - y0), GL_RGBA,
						GL_UNSIGNED_BYTE,
						(void *)(((uintptr_t)y0 * w + x0) * 4));
		}
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[1]);
		glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)w * h * 4, nullptr, GL_STREAM_READ);
		glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		if (buf_read(g, pbo[1], 0, (size_t)w * h * 4, back) == R_PASS)
			check_u32(g, r, "pixel buffers", back, px, (size_t)w * h);
next:
		free(px);
		free(back);
		CHECK(g->err);
	}
	DETAIL(r, "5 sizes from memory and through pixel buffers");
	return gl_check(g, "upload");
}

static struct rgba mirror_expect(uint32_t x, uint32_t y, const void *ctx)
{
	return up_expect(199 - x, y, ctx);
}

struct patch { uint32_t salt; };
static struct rgba patch_expect(uint32_t x, uint32_t y, const void *ctx)
{
	/* source (10,20) 100x50 copied to (37,61); the rest is black */
	if (x >= 37 && x < 137 && y >= 61 && y < 111)
		return up_expect(x - 37 + 10, y - 61 + 20, ctx);
	return (struct rgba){ 0, 0, 0, 255 };
}

static enum result t_xfer(struct gl *g, const struct opts *, struct report *r)
{
	uint32_t salt = 5, *px = pattern(200, 150, salt);
	struct tgt a, b;

	if (tgt_create(g, &a, 200, 150, GL_RGBA8, 0) != R_PASS ||
	    tgt_create(g, &b, 200, 150, GL_RGBA8, 0) != R_PASS) {
		free(px);
		return g->err;
	}
	glBindTexture(GL_TEXTURE_2D, a.tex);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 200, 150, GL_RGBA, GL_UNSIGNED_BYTE, px);
	free(px);
	glClearColor(0, 0, 0, 1);

	/* framebuffer to texture */
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, a.fb);
	glBindTexture(GL_TEXTURE_2D, b.tex);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 37, 61, 10, 20, 100, 50);
	tgt_bind(&b);
	CHECK(check_fb(g, r, "copy", 200, 150, 0, patch_expect, &salt));

	/* image to image */
	if (gl_ext(GLES ? "GL_EXT_copy_image" : "GL_ARB_copy_image")) {
		typedef void (GL_APIENTRY *fn_t)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint,
						 GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei,
						 GLsizei);
		fn_t copy = (fn_t)(void (*)(void))eglGetProcAddress(
			GLES ? "glCopyImageSubDataEXT" : "glCopyImageSubData");

		glClear(GL_COLOR_BUFFER_BIT);
		copy(a.tex, GL_TEXTURE_2D, 0, 10, 20, 0, b.tex, GL_TEXTURE_2D, 0, 37, 61, 0, 100, 50, 1);
		CHECK(check_fb(g, r, "image copy", 200, 150, 0, patch_expect, &salt));
	}

	/* mirrored blit */
	glBindFramebuffer(GL_READ_FRAMEBUFFER, a.fb);
	glBlitFramebuffer(0, 0, 200, 150, 200, 0, 0, 150, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	tgt_bind(&b);
	CHECK(check_fb(g, r, "mirrored blit", 200, 150, 0, mirror_expect, &salt));

	/* scaled linear blit of a flat colour, cut by the scissor */
	glBindFramebuffer(GL_FRAMEBUFFER, a.fb);
	glClearColor(0.2f, 0.4f, 0.6f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, b.fb);
	glBlitFramebuffer(0, 0, 50, 50, 0, 0, 200, 150, GL_COLOR_BUFFER_BIT, GL_LINEAR);
	tgt_bind(&b);
	CHECK(check_solid(g, r, "scaled blit", 200, 150, 1, (struct rgba){ 51, 102, 153, 255 }));

	/* layers of a 3D and of an array texture */
	GLuint tex[2], fb;

	glGenTextures(2, tex);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	for (int i = 0; i < 2; i++) {
		GLenum tg = i ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_3D;

		glBindTexture(tg, tex[i]);
		glTexStorage3D(tg, 1, GL_RGBA8, 40, 30, 8);
		for (uint32_t l = 0; l < 8; l++) {
			uint32_t *q = pattern(40, 30, l * 100);

			glTexSubImage3D(tg, 0, 0, 0, (GLint)l, 40, 30, 1, GL_RGBA, GL_UNSIGNED_BYTE, q);
			free(q);
		}
		for (uint32_t l = 0; l < 8; l++) {
			uint32_t s = l * 100;

			glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex[i], 0, (GLint)l);
			CHECK(check_fb(g, r, i ? "array layer" : "3D slice", 40, 30, 0, up_expect, &s));
		}
	}
	DETAIL(r, "copies, mirrored and scaled blits, 3D and array layers");
	return g->err;
}

static enum result t_buffers(struct gl *g, const struct opts *, struct report *r)
{
	static uint32_t a[65536], b[65536], got[65536];
	GLuint buf[2];

	for (uint32_t i = 0; i < 65536; i++)
		a[i] = lcg(i, 1), b[i] = 0x11111111u;
	glGenBuffers(2, buf);
	glBindBuffer(GL_COPY_READ_BUFFER, buf[0]);
	glBufferData(GL_COPY_READ_BUFFER, sizeof(a), a, GL_STATIC_COPY);
	glBindBuffer(GL_COPY_WRITE_BUFFER, buf[1]);
	glBufferData(GL_COPY_WRITE_BUFFER, sizeof(b), b, GL_STATIC_COPY);
	/* offsets and sizes that are not multiples of 16, then a small update */
	static const uint32_t c[][3] = { { 0, 1, 1 }, { 5, 100, 3 }, { 1000, 200, 4097 }, { 7, 8001, 30000 },
					 { 40000, 50000, 15536 } };

	for (int i = 0; i < 5; i++) {
		glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, (GLintptr)c[i][0] * 4,
				    (GLintptr)c[i][1] * 4, (GLsizeiptr)c[i][2] * 4);
		memcpy(b + c[i][1], a + c[i][0], (size_t)c[i][2] * 4);
	}
	glBufferSubData(GL_COPY_WRITE_BUFFER, 44, 12, a);
	memcpy(b + 11, a, 12);
	CHECK(buf_read(g, buf[1], 0, sizeof(got), got));
	CHECK(check_u32(g, r, "copies", got, b, 65536));
	/* overwritten while the GPU still reads the old contents */
	glBindBuffer(GL_COPY_READ_BUFFER, buf[0]);
	glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(a));
	memset(got, 0xAB, sizeof(got));
	glBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(got), got);
	CHECK(buf_read(g, buf[1], 0, sizeof(got), got));
	CHECK(check_u32(g, r, "copy then overwrite", got, a, 65536));
	DETAIL(r, "6 copies, updates, overwrite while in use");
	return gl_check(g, "buffers");
}

static enum result t_ds_copy(struct gl *g, const struct opts *, struct report *r)
{
	GLuint p = prog(g, VS_FULL,
		"void main() { gl_FragDepth = (floor(gl_FragCoord.x) + 0.5) / 256.0; }\n");
	GLuint q = prog(g, VS_FULL,
		"uniform sampler2D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	float d = texelFetch(tex, ivec2(gl_FragCoord.xy), 0).x;\n"
		"	o = abs(d * 256.0 - gl_FragCoord.x) < 0.01 ? vec4(0, 1, 0, 1) : vec4(1, d, 0, 1);\n"
		"}\n");
	struct tgt a, b, c;

	CHECK(tgt_create(g, &a, 256, 64, GL_RGBA8, GL_DEPTH24_STENCIL8));
	CHECK(tgt_create(g, &b, 256, 64, GL_RGBA8, GL_DEPTH24_STENCIL8));
	CHECK(tgt_create(g, &c, 256, 64, GL_RGBA8, 0));
	tgt_bind(&a);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	glUseProgram(p);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);
	draw_full();
	glDepthFunc(GL_LESS);
	glDisable(GL_DEPTH_TEST);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, b.fb);
	glBlitFramebuffer(0, 0, 256, 64, 0, 0, 256, 64, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT,
			  GL_NEAREST);
	tgt_bind(&c);
	glUseProgram(q);
	glBindTexture(GL_TEXTURE_2D, b.ds);
	draw_full();
	DETAIL(r, "D24S8 written, blitted and sampled");
	return check_solid(g, r, "depth", 256, 64, 0, (struct rgba){ 0, 255, 0, 255 });
}

static enum result t_mips(struct gl *g, const struct opts *, struct report *r)
{
	/* columns of 0 and 200: every level below the first is 100 */
	static uint32_t px[256 * 256];
	GLuint tex, fb;

	for (uint32_t i = 0; i < 256 * 256; i++)
		px[i] = i & 1 ? 0xFF0000C8u : 0xFF000000u;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexStorage2D(GL_TEXTURE_2D, 9, GL_RGBA8, 256, 256);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, px);
	glGenerateMipmap(GL_TEXTURE_2D);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	for (int l = 1; l < 9; l++) {
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, l);
		CHECK(check_solid(g, r, "level", 256u >> l, 256u >> l, 1, (struct rgba){ 100, 0, 0, 255 }));
	}
	DETAIL(r, "8 generated levels");
	return g->err;
}

/* ------------------------------------------------------------ texture */
static int wrap(int x, int n, GLenum m)
{
	int k;

	switch (m) {
	case GL_REPEAT:
		return (x % n + n) % n;
	case GL_MIRRORED_REPEAT:
		k = (x % (2 * n) + 2 * n) % (2 * n);
		return k < n ? k : 2 * n - 1 - k;
	default:
		return x < 0 ? 0 : x >= n ? n - 1 : x;
	}
}

struct wrapped { int w, h; GLenum mode; uint32_t salt; };
static struct rgba wrap_expect(uint32_t x, uint32_t y, const void *ctx)
{
	const struct wrapped *c = ctx;

	return up_expect((uint32_t)wrap((int)x - 64, c->w, c->mode),
			 (uint32_t)wrap((int)y - 64, c->h, c->mode), &c->salt);
}

static struct rgba ramp_expect(uint32_t x, uint32_t, const void *)
{
	/* 0 and 240 at the texel centres 32 and 96 */
	float v = ((float)x + 0.5f - 32) / 64;

	v = v < 0 ? 0 : v > 1 ? 1 : v;
	return (struct rgba){ (uint8_t)lroundf(v * 240), 0, 0, 255 };
}

static enum result t_texture(struct gl *g, const struct opts *, struct report *r)
{
	static const GLenum modes[] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE };
	GLuint p = prog(g, VS_FULL,
		"uniform sampler2D tex;\nuniform float lod;\nlayout(location = 0) out vec4 o;\n"
		"void main() { o = textureLod(tex, (gl_FragCoord.xy - 64.0) / vec2(textureSize(tex, 0)), lod); }\n");
	GLuint q = prog(g, VS_FULL,
		"uniform sampler2D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { o = texture(tex, gl_FragCoord.xy / 128.0); }\n");
	struct tgt t;
	GLuint tex;

	CHECK(tgt_create(g, &t, 192, 192, GL_RGBA8, 0));
	glUseProgram(p);
	for (int i = 0; i < 6; i++) {
		struct wrapped c = { i & 1 ? 37 : 32, i & 1 ? 21 : 64, modes[i / 2], 9 };
		uint32_t *px = pattern((uint32_t)c.w, (uint32_t)c.h, 9);

		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, c.w, c.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		free(px);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)c.mode);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)c.mode);
		draw_full();
		CHECK(check_fb(g, r, i & 1 ? "wrap, NPOT" : "wrap", 192, 192, 0, wrap_expect, &c));
	}

	/* linear filter between two texels */
	const uint32_t two[2] = { 0xFF000000u, 0xFF0000F0u };
	struct tgt l;

	CHECK(tgt_create(g, &l, 128, 16, GL_RGBA8, 0));
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, two);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glUseProgram(q);
	draw_full();
	CHECK(check_fb(g, r, "linear", 128, 16, 2, ramp_expect, nullptr));

	/* a colour per mip level */
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexStorage2D(GL_TEXTURE_2D, 7, GL_RGBA8, 64, 64);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	for (int m = 0; m < 7; m++) {
		uint32_t px[64 * 64];

		for (int i = 0; i < 64 * 64; i++)
			px[i] = 0xFF000000u | (uint32_t)(m * 30 + 20);
		glTexSubImage2D(GL_TEXTURE_2D, m, 0, 0, 64 >> m, 64 >> m, GL_RGBA, GL_UNSIGNED_BYTE, px);
	}
	glUseProgram(p);
	for (int m = 0; m < 7; m++) {
		glUniform1f(uni(p, "lod"), (float)m);
		draw_full();
		CHECK(check_solid(g, r, "mip level", 128, 16, 0,
				  (struct rgba){ (uint8_t)(m * 30 + 20), 0, 0, 255 }));
	}
	DETAIL(r, "3 wrap modes on POT and NPOT, linear filter, 7 mip levels");
	return g->err;
}

static enum result t_texture2(struct gl *g, const struct opts *, struct report *r)
{
	static const char *const fs[] = {
		"uniform samplerCube tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"	int f = int(gl_FragCoord.x) / 8 % 6;\n"
		"	vec3 d = vec3(0); d[f / 2] = (f & 1) == 0 ? 1.0 : -1.0;\n"
		"	o = texture(tex, d);\n}\n",
		"uniform sampler3D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { int f = int(gl_FragCoord.x) / 8 % 6;\n"
		"	o = texture(tex, vec3(0.5, 0.5, (float(f) + 0.5) / 6.0)); }\n",
		"uniform sampler2DArray tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { int f = int(gl_FragCoord.x) / 8 % 6; o = texture(tex, vec3(0.5, 0.5, f)); }\n",
	};
	static const GLenum tg[] = { GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY };
	static const char *const what[] = { "cube", "3D", "array" };
	struct tgt t;
	uint8_t px[48 * 8 * 4];
	GLuint tex;

	CHECK(tgt_create(g, &t, 48, 8, GL_RGBA8, 0));
	for (int i = 0; i < 3; i++) {
		GLuint p = prog(g, VS_FULL, fs[i]);

		(void)p;
		glGenTextures(1, &tex);
		glBindTexture(tg[i], tex);
		glTexParameteri(tg[i], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(tg[i], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		if (i)
			glTexStorage3D(tg[i], 1, GL_RGBA8, 4, 4, 6);
		else
			glTexStorage2D(tg[i], 1, GL_RGBA8, 4, 4);
		for (int f = 0; f < 6; f++) {
			uint32_t c[16];

			for (int k = 0; k < 16; k++)
				c[k] = 0xFF00FF00u | (uint32_t)(f * 40 + 5);
			if (i)
				glTexSubImage3D(tg[i], 0, 0, 0, f, 4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
			else
				glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f, 0, 0, 0, 4, 4,
						GL_RGBA, GL_UNSIGNED_BYTE, c);
		}
		draw_full();
		glReadPixels(0, 0, 48, 8, GL_RGBA, GL_UNSIGNED_BYTE, px);
		for (uint32_t x = 0; x < 48 * 8; x++) {
			uint32_t got = px[x * 4], want = x % 48 / 8 * 40 + 5;

			CHECK(check_u32(g, r, what[i], &got, &want, 1));
		}
	}

	/* shadow compare against 0.5 */
	const float d[2] = { 0.25f, 0.75f };

	prog(g, VS_FULL,
		"uniform sampler2DShadow tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { o = vec4(texture(tex, vec3(gl_FragCoord.x < 24.0 ? 0.25 : 0.75, 0.5, 0.5)), 0, 0, 1); }\n");
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 2, 1, 0, GL_DEPTH_COMPONENT, GL_FLOAT, d);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
	draw_full();
	glReadPixels(0, 0, 48, 8, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (uint32_t x = 0; x < 48; x++) {
		uint32_t got = px[x * 4], want = x < 24 ? 0 : 255;

		CHECK(check_u32(g, r, "shadow", &got, &want, 1));
	}

	/* an ETC2 block of one colour: base 0x88 in each channel, first modifier of table 0 (+2) */
	const uint8_t etc[8] = { 0x88, 0x88, 0x88, 0x00, 0, 0, 0, 0 };

	prog(g, VS_FULL,
		"uniform sampler2D tex;\nlayout(location = 0) out vec4 o;\n"
		"void main() { o = texture(tex, vec2(0.5)); }\n");
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGB8_ETC2, 4, 4, 0, 8, etc);
	draw_full();
	DETAIL(r, "cube, 3D, array, shadow compare, ETC2");
	return check_solid(g, r, "ETC2", 48, 8, 1, (struct rgba){ 138, 138, 138, 255 });
}

const struct test tests_compute[] = {
	{ "pre-cdm", "compute", t_precdm, true, "compute dispatches writing an LCG pattern (--groups, --iters)" },
	{ "resources", "compute", t_resources, true, "uniform block, storage buffer at an offset, atomics, shared memory, image store" },
	{ "compute-dims", "compute", t_dims, true, "3D dispatch; the largest workgroup with a shared-memory reduction" },
	{ "subgroups", "compute", t_subgroups, true, "subgroup arithmetic (when supported)" },
	{ "compute-render", "compute", t_cdm_frag, true, "32 dispatches and renders in turn, each reading the one before" },
	{ 0 },
};
const struct test tests_transfer[] = {
	{ "upload", "transfer", t_upload, true, "texture uploads and read-backs from memory and through pixel buffers" },
	{ "xfer", "transfer", t_xfer, true, "copies, mirrored and scaled blits, 3D slices and array layers" },
	{ "buffers", "transfer", t_buffers, true, "buffer copies at odd offsets, updates, overwrite while in use" },
	{ "ds-copy", "transfer", t_ds_copy, true, "depth + stencil written, blitted and sampled" },
	{ "mipmaps", "transfer", t_mips, true, "a mip chain made by glGenerateMipmap" },
	{ 0 },
};
const struct test tests_texture[] = {
	{ "texture", "texture", t_texture, true, "wrap modes on POT and NPOT, linear filter, mip levels" },
	{ "texture2", "texture", t_texture2, true, "cube, 3D, array, shadow compare, ETC2" },
	{ 0 },
};
