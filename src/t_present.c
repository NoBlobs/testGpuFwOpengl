// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * present: frames shown on a real display through KMS and GBM, with no window
 * system. Each frame is a test card that the CPU can compute. After the page
 * flip, the program asks the kernel which buffer the display controller scans
 * out, maps that buffer and compares it with the card.
 *
 * What the display controller does with the buffer afterwards is not checked.
 */
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "present.h"

/* ------------------------------------------------------------ KMS */
static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && (errno == EINTR || errno == EAGAIN));
	return r;
}

/* The connector's modes and the CRTC that can drive it. */
static bool kms_connector(struct kms *k, uint32_t id, const uint32_t *crtcs, uint32_t ncrtc)
{
	struct drm_mode_get_connector c = { .connector_id = id };
	uint32_t enc[16] = { 0 };

	if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1 || !c.count_modes)
		return false;
	k->modes = calloc(c.count_modes, sizeof(*k->modes));
	c = (struct drm_mode_get_connector){
		.connector_id = id, .count_modes = c.count_modes,
		.count_encoders = c.count_encoders < 16 ? c.count_encoders : 16,
		.modes_ptr = (uintptr_t)k->modes, .encoders_ptr = (uintptr_t)enc,
	};
	uint32_t room = c.count_modes;

	if (!k->modes || xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes)
		return false;
	k->conn = id;
	k->nmodes = c.count_modes < room ? c.count_modes : room;
	k->mode = 0;
	for (uint32_t i = 0; i < k->nmodes; i++)
		if (k->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
			k->mode = i;
			break;
		}
	for (uint32_t e = 0; e < c.count_encoders && e < 16; e++) {
		struct drm_mode_get_encoder en = { .encoder_id = enc[e] };

		if (xioctl(k->fd, DRM_IOCTL_MODE_GETENCODER, &en))
			continue;
		for (uint32_t i = 0; i < ncrtc; i++)
			if (en.possible_crtcs & (1u << i)) {
				k->crtc = crtcs[i];
				return true;
			}
	}
	return false;
}

static uint64_t prop_get(int fd, uint32_t obj, uint32_t type, const char *name, uint32_t *id)
{
	uint32_t ids[64];
	uint64_t vals[64];
	struct drm_mode_obj_get_properties p = {
		.props_ptr = (uintptr_t)ids, .prop_values_ptr = (uintptr_t)vals,
		.count_props = 64, .obj_id = obj, .obj_type = type,
	};

	*id = 0;
	if (xioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &p) || p.count_props > 64)
		return 0;
	for (uint32_t i = 0; i < p.count_props; i++) {
		struct drm_mode_get_property q = { .prop_id = ids[i] };

		if (!xioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &q) && !strcmp(q.name, name)) {
			*id = ids[i];
			return vals[i];
		}
	}
	return 0;
}

/* The primary plane of the CRTC (number `index`) and its formats. */
static bool kms_plane(struct kms *k, uint32_t index)
{
	uint32_t ids[64];
	struct drm_mode_get_plane_res r = { .plane_id_ptr = (uintptr_t)ids, .count_planes = 64 };

	if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &r))
		return false;
	for (uint32_t i = 0; i < r.count_planes && i < 64; i++) {
		struct drm_mode_get_plane p = {
			.plane_id = ids[i], .count_format_types = MAX_FMT,
			.format_type_ptr = (uintptr_t)k->fmts,
		};
		uint32_t id;

		if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANE, &p) ||
		    !(p.possible_crtcs & (1u << index)) ||
		    prop_get(k->fd, ids[i], DRM_MODE_OBJECT_PLANE, "type", &id) != 1 || !id)
			continue;
		k->plane = ids[i];
		k->nfmts = p.count_format_types < MAX_FMT ? p.count_format_types : MAX_FMT;
		return true;
	}
	return false;
}

void kms_close(struct kms *k)
{
	free(k->modes);
	k->modes = nullptr;
	if (k->fd >= 0)
		close(k->fd);
	k->fd = -1;
}

bool kms_open(struct kms *k, bool master, const char **why)
{
	*why = "no connected display";
	for (int n = 0; n < 16; n++) {
		char path[32];
		uint32_t crtcs[32], conns[32];

		snprintf(path, sizeof(path), "/dev/dri/card%d", n);
		*k = (struct kms){ .fd = open(path, O_RDWR | O_CLOEXEC) };
		if (k->fd < 0) {
			if (errno == EACCES)
				*why = "no permission to open the display's /dev/dri/card*";
			continue;
		}

		struct drm_mode_card_res r = {
			.crtc_id_ptr = (uintptr_t)crtcs, .connector_id_ptr = (uintptr_t)conns,
			.count_crtcs = 32, .count_connectors = 32,
		};
		struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
		bool found = false;

		if (!xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &r) &&
		    !xioctl(k->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap)) {
			for (uint32_t i = 0; i < r.count_connectors && i < 32 && !found; i++) {
				free(k->modes);
				k->modes = nullptr;
				found = kms_connector(k, conns[i], crtcs,
						      r.count_crtcs < 32 ? r.count_crtcs : 32);
			}
		}
		for (uint32_t i = 0; found && i < r.count_crtcs; i++)
			if (crtcs[i] == k->crtc)
				found = kms_plane(k, i);
		if (!found) {
			kms_close(k);
			continue;
		}
		if (!master) {
			/* the first to open a card becomes its master: leave that to others */
			ioctl(k->fd, DRM_IOCTL_DROP_MASTER, 0);
			return true;
		}
		if (ioctl(k->fd, DRM_IOCTL_SET_MASTER, 0)) {
			*why = "another program (a desktop?) owns the display";
			kms_close(k);
			continue;
		}

		struct drm_get_cap mods = { .capability = DRM_CAP_ADDFB2_MODIFIERS };

		k->modifiers = !xioctl(k->fd, DRM_IOCTL_GET_CAP, &mods) && mods.value;
		cap = (struct drm_set_client_cap){ DRM_CLIENT_CAP_ATOMIC, 1 };
		if (!xioctl(k->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap)) {
			prop_get(k->fd, k->plane, DRM_MODE_OBJECT_PLANE, "FB_ID", &k->prop_fb);
			prop_get(k->fd, k->plane, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD",
				 &k->prop_fence);
		}
		return true;
	}
	return false;
}

static bool kms_has(const struct kms *k, uint32_t fmt)
{
	for (uint32_t i = 0; i < k->nfmts; i++)
		if (k->fmts[i] == fmt)
			return true;
	return false;
}

/* ------------------------------------------------------------ session: KMS + GBM + EGL */
struct show {
	struct kms k;
	struct gbm_device *gbm;
	int gbm_fd;             /* the display's fd, or the GPU's render node */
	struct gl g;            /* its own EGL display and context, on GBM */
	struct gl *base;        /* the context the program made for the test */

	/* a window surface */
	struct gbm_surface *win;
	EGLSurface surf;
	uint32_t w, h, fmt;
	const struct drm_mode_modeinfo *mode;

	struct gbm_bo *cur;     /* on the screen */
	uint32_t seq;           /* vblank number of the last flip */
	double swap_ms, flip_ms;        /* time in eglSwapBuffers, and from there to the flip */
};

static void show_close(struct show *s)
{
	gl_fini(&s->g);
	if (s->gbm)
		gbm_device_destroy(s->gbm);
	if (s->gbm_fd >= 0 && s->gbm_fd != s->k.fd)
		close(s->gbm_fd);
	kms_close(&s->k);       /* drops the framebuffers: the console comes back */
	eglBindAPI(GLES ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	eglMakeCurrent(s->base->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s->base->ctx);
}

/* GBM on the display itself (Mesa finds the GPU), or else on the GPU's own node. */
static bool show_gbm(struct show *s, int fd)
{
	struct gl *g = &s->g;
	EGLDisplay d;

	s->gbm_fd = fd;
	s->gbm = gbm_create_device(fd);
	if (!s->gbm)
		return false;
	d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, s->gbm, nullptr);
	if (d != EGL_NO_DISPLAY && eglInitialize(d, nullptr, nullptr)) {
		g->dpy = d;
		return true;
	}
	gbm_device_destroy(s->gbm);
	s->gbm = nullptr;
	return false;
}

static int render_node(EGLDisplay dpy)
{
	PROC(PFNEGLQUERYDISPLAYATTRIBEXTPROC, eglQueryDisplayAttribEXT);
	PROC(PFNEGLQUERYDEVICESTRINGEXTPROC, eglQueryDeviceStringEXT);
	EGLAttrib dev = 0;
	const char *p;

	if (!p_eglQueryDisplayAttribEXT || !p_eglQueryDeviceStringEXT ||
	    !p_eglQueryDisplayAttribEXT(dpy, EGL_DEVICE_EXT, &dev) || !dev)
		return -1;
	p = p_eglQueryDeviceStringEXT((EGLDeviceEXT)dev, EGL_DRM_RENDER_NODE_FILE_EXT);
	return p ? open(p, O_RDWR | O_CLOEXEC) : -1;
}

static enum result show_open(struct show *s, struct gl *base, struct report *r)
{
	const char *why;

	*s = (struct show){ .base = base, .gbm_fd = -1, .k.fd = -1 };
	if (!kms_open(&s->k, true, &why)) {
		DETAIL(r, "%s", why);
		return R_SKIP;
	}
	s->g = (struct gl){ .o = base->o, .test = base->test, .terminate = true };
	if (!show_gbm(s, s->k.fd)) {
		int fd = render_node(base->dpy);

		if (fd < 0 || !show_gbm(s, fd)) {
			if (fd >= 0)
				close(fd);
			s->gbm_fd = -1;
			show_close(s);
			return fail(base, R_SETUP, "no EGL display on GBM");
		}
	}

	enum result e = gl_init_dpy(&s->g);

	if (e != R_PASS) {
		show_close(s);
		return e;
	}
	return R_PASS;
}

/* ------------------------------------------------------------ framebuffers */
struct fb {
	const struct show *s;
	uint32_t id;
	uint32_t handles[4];    /* imported on the display (another device than GBM's) */
};

static void fb_free(struct gbm_bo *bo, void *data)
{
	struct fb *f = data;
	unsigned id = f->id;

	(void)bo;
	if (f->s->k.fd >= 0) {
		xioctl(f->s->k.fd, DRM_IOCTL_MODE_RMFB, &id);
		for (int i = 0; i < 4; i++) {
			struct drm_gem_close c = { .handle = f->handles[i] };
			bool dup = false;

			for (int j = 0; j < i; j++)
				dup |= f->handles[j] == f->handles[i];
			if (c.handle && !dup)
				xioctl(f->s->k.fd, DRM_IOCTL_GEM_CLOSE, &c);
		}
	}
	free(f);
}

/* The KMS framebuffer of a GBM buffer; made once and kept with the buffer. */
static uint32_t fb_of(struct show *s, struct gbm_bo *bo)
{
	struct fb *f = gbm_bo_get_user_data(bo);
	uint64_t mod = gbm_bo_get_modifier(bo);

	if (f)
		return f->id;
	f = calloc(1, sizeof(*f));
	if (!f)
		return 0;
	f->s = s;

	struct drm_mode_fb_cmd2 c = {
		.width = gbm_bo_get_width(bo), .height = gbm_bo_get_height(bo),
		.pixel_format = gbm_bo_get_format(bo),
	};

	for (int i = 0; i < gbm_bo_get_plane_count(bo) && i < 4; i++) {
		if (s->gbm_fd == s->k.fd) {
			c.handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
		} else {
			struct drm_prime_handle p = { .fd = gbm_bo_get_fd_for_plane(bo, i) };

			if (p.fd >= 0 && !xioctl(s->k.fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p))
				c.handles[i] = f->handles[i] = p.handle;
			if (p.fd >= 0)
				close(p.fd);
		}
		c.pitches[i] = gbm_bo_get_stride_for_plane(bo, i);
		c.offsets[i] = gbm_bo_get_offset(bo, i);
		if (s->k.modifiers && mod != DRM_FORMAT_MOD_INVALID) {
			c.modifier[i] = mod;
			c.flags = DRM_MODE_FB_MODIFIERS;
		}
	}
	if (xioctl(s->k.fd, DRM_IOCTL_MODE_ADDFB2, &c)) {
		fail(&s->g, R_SETUP, "ADDFB2 %ux%u %.4s pitch %u modifier 0x%llx: %s", c.width,
		     c.height, (const char *)&c.pixel_format, c.pitches[0], (unsigned long long)mod,
		     strerror(errno));
		free(f);
		return 0;
	}
	f->id = c.fb_id;
	gbm_bo_set_user_data(bo, f, fb_free);
	return f->id;
}

static enum result set_mode(struct show *s, uint32_t fb)
{
	struct drm_mode_crtc c = {
		.set_connectors_ptr = (uintptr_t)&s->k.conn, .count_connectors = 1,
		.crtc_id = s->k.crtc, .fb_id = fb, .mode_valid = 1, .mode = *s->mode,
	};

	if (xioctl(s->k.fd, DRM_IOCTL_MODE_SETCRTC, &c))
		return fail(&s->g, R_SETUP, "SETCRTC %ux%u: %s", s->mode->hdisplay,
			    s->mode->vdisplay, strerror(errno));
	return R_PASS;
}

/* Queue a page flip; fence >= 0: an atomic one that waits for this sync file. */
static enum result flip(struct show *s, uint32_t fb, int fence)
{
	int r;

	if (fence < 0) {
		struct drm_mode_crtc_page_flip p = {
			.crtc_id = s->k.crtc, .fb_id = fb, .flags = DRM_MODE_PAGE_FLIP_EVENT,
		};

		r = xioctl(s->k.fd, DRM_IOCTL_MODE_PAGE_FLIP, &p);
	} else {
		uint32_t props[2] = { s->k.prop_fb, s->k.prop_fence }, n = 2;
		uint64_t vals[2] = { fb, (uint64_t)fence };
		struct drm_mode_atomic a = {
			.flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK,
			.count_objs = 1, .objs_ptr = (uintptr_t)&s->k.plane,
			.count_props_ptr = (uintptr_t)&n, .props_ptr = (uintptr_t)props,
			.prop_values_ptr = (uintptr_t)vals,
		};

		r = xioctl(s->k.fd, DRM_IOCTL_MODE_ATOMIC, &a);
	}
	if (r)
		return fail(&s->g, R_SETUP, "page flip: %s", strerror(errno));
	return R_PASS;
}

static enum result flip_wait(struct show *s)
{
	int ms = (int)OPT(s->g.o->timeout_s, 60) * 1000;

	for (;;) {
		struct pollfd p = { .fd = s->k.fd, .events = POLLIN };
		alignas(8) char buf[1024];
		ssize_t n;

		if (poll(&p, 1, ms) <= 0)
			return fail(&s->g, R_TIMEOUT, "the page flip did not complete");
		n = read(s->k.fd, buf, sizeof(buf));
		for (ssize_t i = 0; i + (ssize_t)sizeof(struct drm_event) <= n;) {
			struct drm_event_vblank v = { 0 };

			memcpy(&v.base, buf + i, sizeof(v.base));
			if (v.base.length < sizeof(v.base))
				break;
			memcpy(&v, buf + i,
			       v.base.length < sizeof(v) ? v.base.length : sizeof(v));
			i += v.base.length;
			if (v.base.type != DRM_EVENT_FLIP_COMPLETE)
				continue;
			if (s->seq && v.sequence && (int32_t)(v.sequence - s->seq) <= 0)
				return fail(&s->g, R_MISMATCH, "flip at vblank %u after vblank %u",
					    v.sequence, s->seq);
			s->seq = v.sequence;
			return R_PASS;
		}
	}
}

/* ------------------------------------------------------------ test card */
/*
 * Gradients in red and green, blocks and heavy-shader bits in blue, a one-pixel
 * white frame, a diagonal from each top corner and a bar that moves with the frame number.
 * Row 0 is the top row of the screen.
 */
const char FS_CARD[] =
	"uniform uint w, h, frame, iters, topdown, bar;\n"
	"layout(location = 0) out vec4 o;\n"
	"void main() {\n"
	"	uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y);\n"
	"	if (topdown == 0u) y = h - 1u - y;\n"
	"	uint n = (x + y * 4096u) ^ frame;\n"
	"	for (uint i = 0u; i < iters; i++) n = n * 1664525u + 1013904223u;\n"
	"	uvec3 c = uvec3(x & 255u, y & 255u,\n"
	"			((((x >> 6) ^ (y >> 6)) & 1u) << 7) | ((n >> 16) & 63u));\n"
	"	if (x - bar < 16u) c = uvec3(255u, 128u, 0u);\n"
	"	if (x == y || w - 1u - x == y) c = uvec3(0u, 255u, 255u);\n"
	"	if (x == 0u || y == 0u || x == w - 1u || y == h - 1u) c = uvec3(255u);\n"
	"	o = vec4(vec3(c) / 255.0, 1.0);\n"
	"}\n";

struct card card_of(uint32_t w, uint32_t h, uint32_t frame, uint32_t iters)
{
	return (struct card){ w, h, frame, lcg(1, iters) - lcg(0, iters), lcg(0, iters) };
}

struct rgba card_expect(uint32_t x, uint32_t y, const void *ctx)
{
	const struct card *c = ctx;
	uint32_t w = c->w, h = c->h;
	uint32_t n = ((x + y * 4096u) ^ c->frame) * c->mul + c->add;

	if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
		return (struct rgba){ 255, 255, 255, 255 };
	if (x == y || w - 1 - x == y)
		return (struct rgba){ 0, 255, 255, 255 };
	if (x - (c->frame * 8) % w < 16)
		return (struct rgba){ 255, 128, 0, 255 };
	return (struct rgba){ x & 255, y & 255,
			      (uint8_t)((((x >> 6) ^ (y >> 6)) & 1) << 7 | ((n >> 16) & 63)), 255 };
}

void card_draw(GLuint p, uint32_t w, uint32_t h, uint32_t frame, uint32_t iters, bool topdown)
{
	glUseProgram(p);
	glUniform1ui(uni(p, "w"), w);
	glUniform1ui(uni(p, "h"), h);
	glUniform1ui(uni(p, "frame"), frame);
	glUniform1ui(uni(p, "iters"), iters);
	glUniform1ui(uni(p, "topdown"), topdown);
	glUniform1ui(uni(p, "bar"), (frame * 8) % w);
	glViewport(0, 0, (GLsizei)w, (GLsizei)h);
	draw_full();
}

/* ------------------------------------------------------------ what is on the screen */
static void unpack(uint32_t fmt, const uint8_t *src, uint8_t *dst, uint32_t w)
{
	for (uint32_t x = 0; x < w; x++, dst += 4) {
		uint32_t v;

		dst[3] = 255;
		if (fmt == DRM_FORMAT_RGB565) {
			v = (uint32_t)(src[x * 2] | src[x * 2 + 1] << 8);
			dst[0] = (uint8_t)((v >> 11) * 255 / 31);
			dst[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
			dst[2] = (uint8_t)((v & 31) * 255 / 31);
			continue;
		}
		memcpy(&v, src + x * 4, 4);
		switch (fmt) {
		case DRM_FORMAT_XRGB8888:
		case DRM_FORMAT_ARGB8888:
			dst[0] = (uint8_t)(v >> 16), dst[1] = (uint8_t)(v >> 8), dst[2] = (uint8_t)v;
			break;
		case DRM_FORMAT_XBGR8888:
		case DRM_FORMAT_ABGR8888:
			dst[0] = (uint8_t)v, dst[1] = (uint8_t)(v >> 8), dst[2] = (uint8_t)(v >> 16);
			break;
		case DRM_FORMAT_XRGB2101010:
			dst[0] = (uint8_t)(v >> 22), dst[1] = (uint8_t)(v >> 12), dst[2] = (uint8_t)(v >> 2);
			break;
		case DRM_FORMAT_XBGR2101010:
			dst[0] = (uint8_t)(v >> 2), dst[1] = (uint8_t)(v >> 12), dst[2] = (uint8_t)(v >> 22);
			break;
		}
	}
}

/* One step of the narrowest channel: the GPU may round or truncate. */
uint32_t fmt_tol(uint32_t fmt)
{
	return fmt == DRM_FORMAT_RGB565 ? 9 :
	       fmt == DRM_FORMAT_XRGB2101010 || fmt == DRM_FORMAT_XBGR2101010 ? 1 : 0;
}

void draw_to_window(void)
{
	/* made current without a surface, its draw buffer is GL_NONE */
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
#if GLES
	glDrawBuffers(1, &(GLenum){ GL_BACK });
#else
	glDrawBuffer(GL_BACK);
#endif
}

/* Copy a linear framebuffer through a CPU mapping. */
static enum result read_linear(struct gl *g, int fd, const struct drm_mode_fb_cmd2 *f, uint8_t *px)
{
	struct drm_prime_handle ph = { .handle = f->handles[0], .flags = DRM_CLOEXEC, .fd = -1 };
	struct dma_buf_sync sy = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
	size_t size = f->offsets[0] + (size_t)f->pitches[0] * f->height;
	uint8_t *m = MAP_FAILED, *row = malloc(f->pitches[0]);
	enum result e = R_PASS;

	if (row && !xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) {
		m = mmap(nullptr, size, PROT_READ, MAP_SHARED, ph.fd, 0);
		xioctl(ph.fd, DMA_BUF_IOCTL_SYNC, &sy);
	}
	if (m == MAP_FAILED) {
		e = fail(g, R_SETUP, "cannot map the framebuffer: %s", strerror(errno));
	} else {
		for (uint32_t y = 0; y < f->height; y++) {
			memcpy(row, m + f->offsets[0] + (size_t)y * f->pitches[0], f->pitches[0]);
			unpack(f->pixel_format, row, px + (size_t)y * f->width * 4, f->width);
		}
		munmap(m, size);
		sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
		xioctl(ph.fd, DMA_BUF_IOCTL_SYNC, &sy);
	}
	if (ph.fd >= 0)
		close(ph.fd);
	free(row);
	return e;
}

enum result screen_read(struct gl *g, const struct kms *k, struct gbm_bo *bo, bool same_fd,
			struct screen *s)
{
	struct drm_mode_get_plane p = { .plane_id = k->plane };
	struct drm_mode_fb_cmd2 f = { 0 };
	enum result e = R_PASS;

	*s = (struct screen){ 0 };
	/* the buffer can be replaced between the two calls */
	for (int i = 0; i < 20 && !f.handles[0]; i++) {
		p.count_format_types = 0;
		if (xioctl(k->fd, DRM_IOCTL_MODE_GETPLANE, &p))
			return fail(g, R_SETUP, "GETPLANE: %s", strerror(errno));
		f = (struct drm_mode_fb_cmd2){ .fb_id = p.fb_id };
		if (p.fb_id && !xioctl(k->fd, DRM_IOCTL_MODE_GETFB2, &f) && !f.handles[0])
			return R_SKIP;          /* only root gets the handles */
		if (!f.handles[0])
			usleep(5000);
	}
	if (!f.handles[0])
		return fail(g, R_SETUP, "the display shows no framebuffer");
	*s = (struct screen){ f.width, f.height, f.pixel_format, p.fb_id,
			      malloc((size_t)f.width * f.height * 4) };

	if (!s->px) {
		e = fail(g, R_SETUP, "out of memory");
	} else if (!(f.flags & DRM_MODE_FB_MODIFIERS) || f.modifier[0] == DRM_FORMAT_MOD_LINEAR) {
		e = read_linear(g, k->fd, &f, s->px);
	} else if (!bo) {
		e = fail(g, R_SETUP, "the screen's buffer is not linear (modifier 0x%llx)",
			 (unsigned long long)f.modifier[0]);
	} else {
		/* tiled or compressed: the driver converts it */
		uint32_t stride = 0;
		void *data = nullptr;
		const uint8_t *m = gbm_bo_map(bo, 0, 0, f.width, f.height, GBM_BO_TRANSFER_READ,
					      &stride, &data);

		if (!m)
			e = fail(g, R_SETUP, "gbm_bo_map: %s", strerror(errno));
		for (uint32_t y = 0; m && y < f.height; y++)
			unpack(f.pixel_format, m + (size_t)y * stride, s->px + (size_t)y * f.width * 4,
			       f.width);
		if (m)
			gbm_bo_unmap(bo, data);
	}

	/* on GBM's own fd the handle is GBM's, and closing it would take the buffer away */
	struct fb *own = bo ? gbm_bo_get_user_data(bo) : nullptr;

	for (int i = 0; i < 4 && !same_fd; i++) {
		struct drm_gem_close c = { .handle = f.handles[i] };
		bool keep = !c.handle;

		for (int j = 0; j < 4; j++)
			keep |= (own && own->handles[j] == c.handle) || (j < i && f.handles[j] == c.handle);
		if (!keep)
			xioctl(k->fd, DRM_IOCTL_GEM_CLOSE, &c);
	}
	return e;
}

/* Compare the buffer the plane is scanning out with the card. */
static enum result check_screen(struct show *s, struct report *r, const char *what, uint32_t frame,
				uint32_t iters)
{
	struct gl *g = &s->g;
	uint32_t want = fb_of(s, s->cur);
	struct screen sc;
	enum result e = screen_read(g, &s->k, s->cur, s->gbm_fd == s->k.fd, &sc);

	if (e == R_SKIP)
		e = fail(g, R_SETUP, "GETFB2 gives no handle");
	if (e == R_PASS && sc.fb != want)
		e = fail(g, R_MISMATCH, "%s: the display shows framebuffer %u, not %u", what, sc.fb, want);
	if (e == R_PASS) {
		struct card c = card_of(sc.w, sc.h, frame, iters);

		e = check_pixels(g, r, what, sc.px, sc.w, sc.h, fmt_tol(sc.fmt), card_expect, &c);
	}
	free(sc.px);
	return e;
}

/* ------------------------------------------------------------ window surface */
static enum result win_open(struct show *s, const struct drm_mode_modeinfo *mode, uint32_t fmt)
{
	struct gl *g = &s->g;
	static EGLConfig cfgs[1024];
	EGLint n = 0;
	EGLConfig cfg = EGL_NO_CONFIG_KHR;

	s->mode = mode;
	s->w = mode->hdisplay;
	s->h = mode->vdisplay;
	s->fmt = fmt;
	eglGetConfigs(g->dpy, cfgs, 1024, &n);
	for (EGLint i = 0; i < n && cfg == EGL_NO_CONFIG_KHR; i++) {
		EGLint id = 0, type = 0, api = 0, ms = 0;

		eglGetConfigAttrib(g->dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &id);
		eglGetConfigAttrib(g->dpy, cfgs[i], EGL_SURFACE_TYPE, &type);
		eglGetConfigAttrib(g->dpy, cfgs[i], EGL_RENDERABLE_TYPE, &api);
		eglGetConfigAttrib(g->dpy, cfgs[i], EGL_SAMPLES, &ms);
		if ((uint32_t)id == fmt && (type & EGL_WINDOW_BIT) && ms <= 1 &&
		    (api & (GLES ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT)))
			cfg = cfgs[i];
	}
	if (cfg == EGL_NO_CONFIG_KHR)
		return fail(g, R_SETUP, "no EGL config for %.4s windows", (const char *)&fmt);
	s->win = gbm_surface_create(s->gbm, s->w, s->h, fmt,
				    GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!s->win)
		return fail(g, R_SETUP, "gbm_surface_create %ux%u: %s", s->w, s->h, strerror(errno));
	s->surf = eglCreatePlatformWindowSurface(g->dpy, cfg, s->win, nullptr);
	if (s->surf == EGL_NO_SURFACE)
		return fail(g, R_SETUP, "eglCreatePlatformWindowSurface failed (0x%x)", eglGetError());
	if (!eglMakeCurrent(g->dpy, s->surf, s->surf, g->ctx))
		return fail(g, R_SETUP, "eglMakeCurrent failed (0x%x)", eglGetError());
	draw_to_window();
	return gl_check(g, "window");
}

static void win_close(struct show *s)
{
	eglMakeCurrent(s->g.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s->g.ctx);
	if (s->surf != EGL_NO_SURFACE)
		eglDestroySurface(s->g.dpy, s->surf);
	if (s->cur && s->win)
		gbm_surface_release_buffer(s->win, s->cur);
	if (s->win)
		gbm_surface_destroy(s->win);
	s->surf = EGL_NO_SURFACE;
	s->win = nullptr;
	s->cur = nullptr;
	s->seq = 0;
}

/* How the display learns that the frame is ready. */
enum wait { W_IMPLICIT, W_FENCE };

/* Draw one frame, swap, and show it. The first frame of a window sets the mode. */
static enum result win_frame(struct show *s, GLuint p, uint32_t frame, uint32_t iters, enum wait how)
{
	struct gl *g = &s->g;
	PROC(PFNEGLCREATESYNCKHRPROC, eglCreateSyncKHR);
	PROC(PFNEGLDESTROYSYNCKHRPROC, eglDestroySyncKHR);
	PROC(PFNEGLDUPNATIVEFENCEFDANDROIDPROC, eglDupNativeFenceFDANDROID);
	EGLSyncKHR es = EGL_NO_SYNC_KHR;
	struct gbm_bo *bo;
	int fence = -1;
	uint32_t fb;
	GLsync done;
	double t;

	card_draw(p, s->w, s->h, frame, iters, false);
	done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (how == W_FENCE)
		es = p_eglCreateSyncKHR(g->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
	t = now_ms();
	if (!eglSwapBuffers(g->dpy, s->surf))
		fail(g, R_SETUP, "eglSwapBuffers failed (0x%x)", eglGetError());
	s->swap_ms += now_ms() - t;
	t = now_ms();
	if (es != EGL_NO_SYNC_KHR) {
		fence = p_eglDupNativeFenceFDANDROID(g->dpy, es);
		p_eglDestroySyncKHR(g->dpy, es);
	}
	if (how == W_FENCE && fence < 0)
		fail(g, R_SETUP, "no native fence for the frame");
	bo = gbm_surface_lock_front_buffer(s->win);
	fb = bo ? fb_of(s, bo) : 0;
	if (!bo)
		fail(g, R_SETUP, "gbm_surface_lock_front_buffer: %s", strerror(errno));

	if (g->err == R_PASS && !s->cur) {
		glFinish();
		set_mode(s, fb);
	} else if (g->err == R_PASS) {
		if (flip(s, fb, fence) == R_PASS && flip_wait(s) == R_PASS) {
			GLint st = 0;

			/* the new frame is on the screen: the GPU must be done with it */
			glGetSynciv(done, GL_SYNC_STATUS, 1, nullptr, &st);
			if (st != GL_SIGNALED)
				fail(g, R_MISMATCH, "frame %u was shown before the GPU finished it", frame);
		}
	}
	s->flip_ms += now_ms() - t;
	glDeleteSync(done);
	if (fence >= 0)
		close(fence);
	if (bo) {
		if (s->cur)
			gbm_surface_release_buffer(s->win, s->cur);
		s->cur = bo;
	}
	return gl_check(g, "frame");
}

/* The mode to use: --size, or the preferred one. */
static const struct drm_mode_modeinfo *pick_mode(const struct show *s, const struct opts *o)
{
	for (uint32_t i = 0; o->width && i < s->k.nmodes; i++)
		if (s->k.modes[i].hdisplay == o->width && s->k.modes[i].vdisplay == o->height)
			return &s->k.modes[i];
	return &s->k.modes[s->k.mode];
}

static const char *how_gbm(const struct show *s)
{
	return s->gbm_fd == s->k.fd ? "GBM on the display" : "GBM on the GPU";
}

/* ------------------------------------------------------------ tests */
static enum result run_window(struct show *s, const struct opts *o, struct report *r, uint32_t iters,
			      enum wait how)
{
	uint32_t frames = OPT(o->frames, 60), every = frames > 8 ? frames / 8 : 1;
	enum result e = win_open(s, pick_mode(s, o), DRM_FORMAT_XRGB8888);
	GLuint p = e == R_PASS ? prog(&s->g, VS_FULL, FS_CARD) : 0;
	double busy = 0;

	e = s->g.err;
	for (uint32_t f = 0; e == R_PASS && f < frames; f++) {
		char what[32];
		double t = now_ms();

		e = win_frame(s, p, f, iters, how);
		busy += now_ms() - t;
		r->frames++;
		snprintf(what, sizeof(what), "frame %u", f);
		if (e == R_PASS && (f % every == 0 || f + 1 == frames))
			e = check_screen(s, r, what, f, iters);
	}
	DETAIL(r, "%ux%u@%u, %u frames, %.1f frames/s, %s", s->w, s->h, s->mode ? s->mode->vrefresh : 0,
	       r->frames, busy > 0 ? r->frames * 1000.0 / busy : 0.0, how_gbm(s));
	if (o->verbose > 0 && r->frames)
		fprintf(stderr, PROG ": per frame: %.1f ms in eglSwapBuffers, %.1f ms until the flip\n",
			s->swap_ms / r->frames, s->flip_ms / r->frames);
	win_close(s);
	return e;
}

static enum result t_swap(struct gl *g, const struct opts *o, struct report *r)
{
	struct show s;

	CHECK(show_open(&s, g, r));

	enum result e = run_window(&s, o, r, OPT(o->iters, 1), W_IMPLICIT);

	show_close(&s);
	return e;
}

/* Frames that take longer than a refresh: the display has to wait for them. */
static enum result t_heavy(struct gl *g, const struct opts *o, struct report *r)
{
	struct opts oo = *o;
	struct show s;

	CHECK(show_open(&s, g, r));
	oo.frames = OPT(o->frames, 16);

	enum result e = run_window(&s, &oo, r, OPT(o->iters, 50), W_IMPLICIT);

	show_close(&s);
	return e;
}

static enum result t_fence(struct gl *g, const struct opts *o, struct report *r)
{
	struct opts oo = *o;
	struct show s;
	enum result e = R_SKIP;

	CHECK(show_open(&s, g, r));
	oo.frames = OPT(o->frames, 16);
	if (!s.k.prop_fb || !s.k.prop_fence)
		DETAIL(r, "the display has no IN_FENCE_FD");
	else if (!egl_ext(s.g.dpy, "EGL_ANDROID_native_fence_sync"))
		DETAIL(r, "no EGL_ANDROID_native_fence_sync");
	else
		e = run_window(&s, &oo, r, OPT(o->iters, 50), W_FENCE);
	show_close(&s);
	return e;
}

/* Several resolutions: strides that are not the width, and buffers of a new size. */
static enum result t_modes(struct gl *g, const struct opts *o, struct report *r)
{
	uint32_t max = OPT(o->frames, 5), n = 0;
	uint32_t sizes[32][2];
	enum result e = R_PASS;
	struct show s;
	size_t len = 0;

	CHECK(show_open(&s, g, r));

	GLuint p = 0;

	max = max < 32 ? max : 32;
	/* first the widths that are not a multiple of 64, then the others */
	for (int pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; e == R_PASS && i < s.k.nmodes && n < max; i++) {
			const struct drm_mode_modeinfo *m = &s.k.modes[i];
			bool seen = (m->hdisplay % 64 == 0) != (pass == 1) ||
				    (m->flags & DRM_MODE_FLAG_INTERLACE);
			char what[32];

			for (uint32_t j = 0; j < n; j++)
				seen |= sizes[j][0] == m->hdisplay && sizes[j][1] == m->vdisplay;
			if (seen)
				continue;
			sizes[n][0] = m->hdisplay;
			sizes[n++][1] = m->vdisplay;
			snprintf(what, sizeof(what), "%ux%u", m->hdisplay, m->vdisplay);
			e = win_open(&s, m, DRM_FORMAT_XRGB8888);
			if (e == R_PASS && !p)
				p = prog(&s.g, VS_FULL, FS_CARD);
			for (uint32_t f = 0; f < 3 && e == R_PASS; f++) {
				e = win_frame(&s, p, f, 1, W_IMPLICIT);
				if (e == R_PASS)
					e = check_screen(&s, r, what, f, 1);
				r->frames++;
			}
			win_close(&s);
			if (len < sizeof(r->detail))
				len += (size_t)snprintf(r->detail + len, sizeof(r->detail) - len, "%s%s",
							len ? ", " : "", what);
		}
	}
	show_close(&s);
	return e;
}

/* Buffers the program allocates and draws to through an EGLImage, as compositors do. */
static enum result t_formats(struct gl *g, const struct opts *o, struct report *r)
{
	static const uint32_t fmts[] = {
		DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888,
		DRM_FORMAT_RGB565, DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010,
	};
	typedef void (GL_APIENTRY *target_fn)(GLenum, void *);
	enum result e = R_PASS;
	struct show s;
	size_t len = 0;

	CHECK(show_open(&s, g, r));

	PROC(PFNEGLCREATEIMAGEKHRPROC, eglCreateImageKHR);
	PROC(PFNEGLDESTROYIMAGEKHRPROC, eglDestroyImageKHR);
	PROC(target_fn, glEGLImageTargetTexture2DOES);
	GLuint p = prog(&s.g, VS_FULL, FS_CARD);

	s.mode = pick_mode(&s, o);
	e = s.g.err;
	for (uint32_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]) && e == R_PASS; i++) {
		uint32_t w = s.mode->hdisplay, h = s.mode->vdisplay, fb;
		GLuint tex, fbo;
		EGLImageKHR img;
		struct gbm_bo *bo;
		char what[8] = "";

		memcpy(what, &fmts[i], 4);
		if (!kms_has(&s.k, fmts[i]) ||
		    !gbm_device_is_format_supported(s.gbm, fmts[i],
						    GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING))
			continue;
		bo = gbm_bo_create(s.gbm, w, h, fmts[i], GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
		if (!bo) {
			e = fail(&s.g, R_SETUP, "gbm_bo_create %s: %s", what, strerror(errno));
			break;
		}
		img = p_eglCreateImageKHR(s.g.dpy, EGL_NO_CONTEXT, EGL_NATIVE_PIXMAP_KHR,
					  (EGLClientBuffer)bo, nullptr);
		if (img == EGL_NO_IMAGE_KHR)
			fail(&s.g, R_SETUP, "eglCreateImage %s failed (0x%x)", what, eglGetError());
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		if (img != EGL_NO_IMAGE_KHR)
			p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			fail(&s.g, R_SETUP, "%s: incomplete framebuffer", what);
		if (s.g.err == R_PASS)
			card_draw(p, w, h, i, 1, true);
		gl_finish(&s.g, what);
		fb = fb_of(&s, bo);
		if (s.g.err == R_PASS)
			set_mode(&s, fb);

		struct gbm_bo *old = s.cur;

		s.cur = bo;
		e = s.g.err;
		if (e == R_PASS)
			e = check_screen(&s, r, what, i, 1);
		if (old)
			gbm_bo_destroy(old);
		glDeleteFramebuffers(1, &fbo);
		glDeleteTextures(1, &tex);
		if (img != EGL_NO_IMAGE_KHR)
			p_eglDestroyImageKHR(s.g.dpy, img);
		r->frames++;
		if (len < sizeof(r->detail))
			len += (size_t)snprintf(r->detail + len, sizeof(r->detail) - len, "%s%s",
						len ? " " : "", what);
		if (e == R_PASS)
			sleep_ms(200);  /* long enough to be seen */
	}
	if (s.cur)
		gbm_bo_destroy(s.cur);
	show_close(&s);
	if (e == R_PASS && !r->frames) {
		DETAIL(r, "no format in common");
		return R_SKIP;
	}
	return e;
}

const struct test tests_present[] = {
	{ "present-swap", "present", t_swap, false,
	  "[not in all] eglSwapBuffers and page flips, the buffer on the screen compared with a test card" },
	{ "present-heavy", "present", t_heavy, false,
	  "[not in all] frames slower than the refresh: none may be shown before the GPU finishes it" },
	{ "present-fence", "present", t_fence, false,
	  "[not in all] the same with atomic flips that wait for the frame's own fence" },
	{ "present-modes", "present", t_modes, false,
	  "[not in all] up to 5 resolutions (--frames), odd widths first" },
	{ "present-formats", "present", t_formats, false,
	  "[not in all] buffers of each format the display takes, drawn through an EGLImage" },
	{ 0 },
};
