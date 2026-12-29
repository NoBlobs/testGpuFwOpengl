// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Thalles Campagnani
/*
 * desktop: a window of a Wayland compositor or an X server, full screen or not. The
 * window shows the test card; the program then reads the buffer that the display
 * controller scans out, looks for the card in it and compares every pixel. This
 * covers the whole path: the client, the compositor or server, and the display.
 *
 * Reading another program's screen needs root (CAP_SYS_ADMIN). tools/desktop.sh
 * starts each environment and runs the tests in it.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "present.h"

#ifdef HAVE_WAYLAND
#include <wayland-client.h>
#include <wayland-egl.h>
#include "xdg-shell.h"
#endif
#ifdef HAVE_X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif

/* ------------------------------------------------------------ a window of either system */
struct window {
	struct gl g;            /* its own EGL display and context */
	struct kms k;
	EGLSurface surf;
	EGLConfig cfg;
	bool full;
	uint32_t w, h;
	/*
	 * How far a channel may be off: a compositor that draws the window does it with a
	 * linear filter, whose weights have about 8 bits, so sharp edges leak a little.
	 */
	uint32_t tol;
	bool maximized;         /* the window manager made it fill the screen */
	bool closed;

	/* the window system */
	const char *name;
	void (*pump)(struct window *w);         /* handle the pending events */
	void (*resize)(struct window *w, uint32_t width, uint32_t height);
	void (*close)(struct window *w);
	bool (*where)(struct window *w, int *x, int *y);        /* null: it cannot tell */
#ifdef HAVE_WAYLAND
	struct wl_display *wd;
	struct wl_registry *reg;
	struct wl_compositor *comp;
	struct xdg_wm_base *wm;
	struct wl_seat *seat;
	struct wl_pointer *ptr;
	struct wl_surface *ws;
	struct xdg_surface *xs;
	struct xdg_toplevel *top;
	struct wl_egl_window *wegl;
	bool configured;
	int32_t cw, ch;         /* the size the compositor asked for */
#endif
#ifdef HAVE_X11
	Display *xd;
	Window xw;
#endif
};

/* A window config with 8 bits per colour and no alpha; visual: one X can use. */
static enum result pick_config(struct window *w, bool visual)
{
	struct gl *g = &w->g;
	static EGLConfig c[1024];
	EGLint n = 0;

	(void)visual;
	eglGetConfigs(g->dpy, c, 1024, &n);
	for (EGLint i = 0; i < n; i++) {
		EGLint v[7] = { 0 };
		static const EGLint a[7] = { EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE,
					     EGL_SAMPLES, EGL_SURFACE_TYPE, EGL_RENDERABLE_TYPE };

		for (int j = 0; j < 7; j++)
			eglGetConfigAttrib(g->dpy, c[i], a[j], &v[j]);
		if (v[0] != 8 || v[1] != 8 || v[2] != 8 || v[3] || v[4] > 1 ||
		    !(v[5] & EGL_WINDOW_BIT) || !(v[6] & (GLES ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT)))
			continue;
#ifdef HAVE_X11
		if (visual) {
			XVisualInfo t = { 0 }, *vi;
			EGLint id = 0;
			int nv = 0, depth = 0;

			eglGetConfigAttrib(g->dpy, c[i], EGL_NATIVE_VISUAL_ID, &id);
			t.visualid = (VisualID)id;
			vi = XGetVisualInfo(w->xd, VisualIDMask, &t, &nv);
			if (vi) {
				depth = vi->depth;
				XFree(vi);
			}
			if (depth != 24)
				continue;
		}
#endif
		w->cfg = c[i];
		return R_PASS;
	}
	return fail(g, R_SETUP, "no EGL config for a window");
}

[[maybe_unused]]
static enum result window_egl(struct window *w, EGLenum platform, void *native)
{
	w->g.dpy = eglGetPlatformDisplay(platform, native, nullptr);
	if (w->g.dpy == EGL_NO_DISPLAY || !eglInitialize(w->g.dpy, nullptr, nullptr)) {
		w->g.dpy = EGL_NO_DISPLAY;
		return fail(&w->g, R_SETUP, "no EGL display on %s (0x%x)", w->name, eglGetError());
	}
	CHECK(gl_init_dpy(&w->g));
	return pick_config(w, platform == EGL_PLATFORM_X11_KHR);
}

[[maybe_unused]]
static enum result window_surface(struct window *w, void *native)
{
	struct gl *g = &w->g;

	w->surf = eglCreatePlatformWindowSurface(g->dpy, w->cfg, native, nullptr);
	if (w->surf == EGL_NO_SURFACE)
		return fail(g, R_SETUP, "eglCreatePlatformWindowSurface failed (0x%x)", eglGetError());
	if (!eglMakeCurrent(g->dpy, w->surf, w->surf, g->ctx))
		return fail(g, R_SETUP, "eglMakeCurrent failed (0x%x)", eglGetError());
	draw_to_window();
	return gl_check(g, "window");
}

/* ------------------------------------------------------------ Wayland */
#ifdef HAVE_WAYLAND
static void on_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener wm_listener = { .ping = on_ping };

/* Hide the pointer: with no hardware cursor it is drawn over the card. */
static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
		      wl_fixed_t x, wl_fixed_t y)
{
	(void)data, (void)s, (void)x, (void)y;
	wl_pointer_set_cursor(p, serial, nullptr, 0, 0);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
	(void)d, (void)p, (void)serial, (void)s;
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
	(void)d, (void)p, (void)t, (void)x, (void)y;
}
static void ptr_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st)
{
	(void)d, (void)p, (void)s, (void)t, (void)b, (void)st;
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v)
{
	(void)d, (void)p, (void)t, (void)a, (void)v;
}
static const struct wl_pointer_listener ptr_listener = {
	.enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button,
	.axis = ptr_axis,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
	struct window *w = data;

	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !w->ptr) {
		w->ptr = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(w->ptr, &ptr_listener, w);
	}
}
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps };

static void on_global(void *data, struct wl_registry *reg, uint32_t id, const char *iface,
		      uint32_t version)
{
	struct window *w = data;

	(void)version;
	if (!strcmp(iface, wl_compositor_interface.name)) {
		w->comp = wl_registry_bind(reg, id, &wl_compositor_interface, 1);
	} else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		w->wm = wl_registry_bind(reg, id, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(w->wm, &wm_listener, w);
	} else if (!strcmp(iface, wl_seat_interface.name) && !w->seat) {
		w->seat = wl_registry_bind(reg, id, &wl_seat_interface, 1);
		wl_seat_add_listener(w->seat, &seat_listener, w);
	}
}
static void on_global_remove(void *data, struct wl_registry *reg, uint32_t id)
{
	(void)data, (void)reg, (void)id;
}
static const struct wl_registry_listener reg_listener = { on_global, on_global_remove };

static void xs_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
	struct window *w = data;

	xdg_surface_ack_configure(xs, serial);
	w->configured = true;
}
static const struct xdg_surface_listener xs_listener = { .configure = xs_configure };

static void top_configure(void *data, struct xdg_toplevel *top, int32_t width, int32_t height,
			  struct wl_array *states)
{
	struct window *w = data;
	const uint32_t *st = states->data;

	(void)top;
	w->cw = width;
	w->ch = height;
	w->maximized = false;
	for (size_t i = 0; i < states->size / 4; i++)
		w->maximized |= st[i] == XDG_TOPLEVEL_STATE_MAXIMIZED ||
				st[i] == XDG_TOPLEVEL_STATE_FULLSCREEN;
}
static void top_close(void *data, struct xdg_toplevel *top)
{
	(void)top;
	((struct window *)data)->closed = true;
}
static const struct xdg_toplevel_listener top_listener = { .configure = top_configure,
							    .close = top_close };

static void way_pump(struct window *w)
{
	if (wl_display_roundtrip(w->wd) < 0)
		w->closed = true;
}

static void way_resize(struct window *w, uint32_t width, uint32_t height)
{
	w->w = width;
	w->h = height;
	wl_egl_window_resize(w->wegl, (int)width, (int)height, 0, 0);
}

static void way_close(struct window *w)
{
	if (w->wegl)
		wl_egl_window_destroy(w->wegl);
	if (w->top)
		xdg_toplevel_destroy(w->top);
	if (w->xs)
		xdg_surface_destroy(w->xs);
	if (w->ws)
		wl_surface_destroy(w->ws);
	if (w->ptr)
		wl_pointer_destroy(w->ptr);
	if (w->seat)
		wl_seat_destroy(w->seat);
	if (w->wm)
		xdg_wm_base_destroy(w->wm);
	if (w->comp)
		wl_compositor_destroy(w->comp);
	if (w->reg)
		wl_registry_destroy(w->reg);
	wl_display_disconnect(w->wd);
}

static enum result way_open(struct window *w, struct report *r)
{
	w->name = "Wayland";
	w->tol = 2;
	w->wd = wl_display_connect(nullptr);
	if (!w->wd) {
		DETAIL(r, "no Wayland compositor (WAYLAND_DISPLAY)");
		return R_SKIP;
	}
	w->pump = way_pump;
	w->resize = way_resize;
	w->close = way_close;
	w->reg = wl_display_get_registry(w->wd);
	wl_registry_add_listener(w->reg, &reg_listener, w);
	wl_display_roundtrip(w->wd);
	wl_display_roundtrip(w->wd);
	if (!w->comp || !w->wm)
		return fail(&w->g, R_SETUP, "the compositor has no xdg_wm_base");
	CHECK(window_egl(w, EGL_PLATFORM_WAYLAND_KHR, w->wd));

	w->ws = wl_compositor_create_surface(w->comp);
	w->xs = xdg_wm_base_get_xdg_surface(w->wm, w->ws);
	xdg_surface_add_listener(w->xs, &xs_listener, w);
	w->top = xdg_surface_get_toplevel(w->xs);
	xdg_toplevel_add_listener(w->top, &top_listener, w);
	xdg_toplevel_set_title(w->top, PROG);
	xdg_toplevel_set_app_id(w->top, PROG);
	if (w->full)
		xdg_toplevel_set_fullscreen(w->top, nullptr);
	wl_surface_commit(w->ws);
	while (!w->configured)
		if (wl_display_dispatch(w->wd) < 0)
			return fail(&w->g, R_SETUP, "the compositor closed the connection");
	if (w->cw > 0 && w->ch > 0 && (w->full || w->maximized)) {
		w->w = (uint32_t)w->cw;
		w->h = (uint32_t)w->ch;
	}
	w->wegl = wl_egl_window_create(w->ws, (int)w->w, (int)w->h);
	return window_surface(w, w->wegl);
}
#endif

/* ------------------------------------------------------------ X11 */
#ifdef HAVE_X11
static int x_error(Display *d, XErrorEvent *e)
{
	(void)d;
	fprintf(stderr, PROG ": X error %d in request %d\n", e->error_code, e->request_code);
	return 0;
}

/* The first items of a property of format 32; how many there are. */
static unsigned long x_prop(Display *d, Window win, const char *name, unsigned long *out,
			    unsigned long max)
{
	Atom type;
	int fmt = 0;
	unsigned long n = 0, left;
	unsigned char *p = nullptr;

	if (XGetWindowProperty(d, win, XInternAtom(d, name, False), 0, (long)max, False,
			       AnyPropertyType, &type, &fmt, &n, &left, &p) != Success)
		return 0;
	if (fmt != 32)
		n = 0;
	for (unsigned long i = 0; i < n; i++)
		out[i] = ((unsigned long *)p)[i];
	if (p)
		XFree(p);
	return n;
}

static void x_pump(struct window *w)
{
	XWindowAttributes a;
	unsigned long st[16], n;
	Atom v = XInternAtom(w->xd, "_NET_WM_STATE_MAXIMIZED_VERT", False);
	Atom f = XInternAtom(w->xd, "_NET_WM_STATE_FULLSCREEN", False);

	XSync(w->xd, False);
	while (XPending(w->xd)) {
		XEvent e;

		XNextEvent(w->xd, &e);
	}
	if (XGetWindowAttributes(w->xd, w->xw, &a)) {
		w->w = (uint32_t)a.width;
		w->h = (uint32_t)a.height;
	}
	w->maximized = false;
	n = x_prop(w->xd, w->xw, "_NET_WM_STATE", st, 16);
	for (unsigned long i = 0; i < n; i++)
		w->maximized |= st[i] == v || st[i] == f;
}

static void x_resize(struct window *w, uint32_t width, uint32_t height)
{
	XResizeWindow(w->xd, w->xw, width, height);
	for (int i = 0; i < 100; i++) {         /* the window manager decides */
		x_pump(w);
		if (w->w == width && w->h == height)
			return;
		sleep_ms(10);
	}
}

static bool x_where(struct window *w, int *x, int *y)
{
	Window child;

	return XTranslateCoordinates(w->xd, w->xw, DefaultRootWindow(w->xd), 0, 0, x, y, &child);
}

static void x_close(struct window *w)
{
	if (w->xw)
		XDestroyWindow(w->xd, w->xw);
	XCloseDisplay(w->xd);
}

static enum result x_open(struct window *w, struct report *r)
{
	unsigned long wm[1];
	XVisualInfo t = { 0 }, *vi;
	XSetWindowAttributes a = { 0 };
	EGLint id = 0;
	int nv = 0;
	Window root;
	bool managed;

	w->name = "X11";
	w->xd = XOpenDisplay(nullptr);
	if (!w->xd) {
		DETAIL(r, "no X server (DISPLAY)");
		return R_SKIP;
	}
	XSetErrorHandler(x_error);
	w->pump = x_pump;
	w->resize = x_resize;
	w->close = x_close;
	w->where = x_where;
	root = DefaultRootWindow(w->xd);
	managed = x_prop(w->xd, root, "_NET_SUPPORTING_WM_CHECK", wm, 1) == 1;
	if (!w->full && !managed) {
		DETAIL(r, "no window manager");
		return R_SKIP;
	}
	CHECK(window_egl(w, EGL_PLATFORM_X11_KHR, w->xd));

	eglGetConfigAttrib(w->g.dpy, w->cfg, EGL_NATIVE_VISUAL_ID, &id);
	t.visualid = (VisualID)id;
	vi = XGetVisualInfo(w->xd, VisualIDMask, &t, &nv);
	if (!vi)
		return fail(&w->g, R_SETUP, "no X visual 0x%x", id);
	if (w->full) {
		w->w = (uint32_t)DisplayWidth(w->xd, DefaultScreen(w->xd));
		w->h = (uint32_t)DisplayHeight(w->xd, DefaultScreen(w->xd));
	}

	/* an empty cursor: a software one would be drawn over the card */
	Pixmap none = XCreateBitmapFromData(w->xd, root, (const char[]){ 0 }, 1, 1);
	XColor black = { 0 };

	a.cursor = XCreatePixmapCursor(w->xd, none, none, &black, &black, 0, 0);
	a.colormap = XCreateColormap(w->xd, root, vi->visual, AllocNone);
	a.event_mask = StructureNotifyMask;
	w->xw = XCreateWindow(w->xd, root, 0, 0, w->w, w->h, 0, vi->depth, InputOutput, vi->visual,
			      CWBorderPixel | CWColormap | CWEventMask | CWCursor, &a);
	XFree(vi);
	XFreePixmap(w->xd, none);
	XStoreName(w->xd, w->xw, PROG);
	if (w->full) {
		Atom f = XInternAtom(w->xd, "_NET_WM_STATE_FULLSCREEN", False);

		XChangeProperty(w->xd, w->xw, XInternAtom(w->xd, "_NET_WM_STATE", False), XA_ATOM, 32,
				PropModeReplace, (const unsigned char *)&f, 1);
	}
	XMapWindow(w->xd, w->xw);
	for (int i = 0; i < 300; i++) {
		XWindowAttributes at;

		XSync(w->xd, False);
		if (XGetWindowAttributes(w->xd, w->xw, &at) && at.map_state == IsViewable)
			break;
		sleep_ms(10);
	}
	sleep_ms(100);          /* the window manager may still place it */
	x_pump(w);
	return window_surface(w, &w->xw);
}
#endif

/* ------------------------------------------------------------ the card on the screen */
static bool near(const uint8_t *a, const struct rgba *b, uint32_t n, uint32_t tol)
{
	const uint8_t *q = (const uint8_t *)b;

	for (uint32_t i = 0; i < n * 4; i++)
		if ((uint32_t)abs(a[i] - q[i]) > tol)
			return false;
	return true;
}

/* Look for the card in the screen, from a run of its pixels in three places. */
static bool find_card(const struct screen *s, const struct card *c, uint32_t tol, uint32_t *ox,
		      uint32_t *oy)
{
	constexpr uint32_t RUN = 48;
	const struct rgba white = { 255, 255, 255, 255 };
	struct rgba want[RUN];
	bool some = false;

	if (c->w < 2 * RUN || c->w > s->w || c->h > s->h)
		return false;
	for (uint32_t a = 1; a <= 3; a++) {
		uint32_t ax = (c->w - RUN) * a / 4, ay = c->h * a / 4;

		for (uint32_t i = 0; i < RUN; i++)
			want[i] = card_expect(ax + i, ay, c);
		for (uint32_t y = 0; y + c->h <= s->h; y++)
			for (uint32_t x = 0; x + c->w <= s->w; x++)
				if (near(s->px + ((size_t)(y + ay) * s->w + x + ax) * 4, want, RUN, tol)) {
					const uint8_t *top = s->px + ((size_t)y * s->w + x) * 4;

					/* neighbours are alike within a tolerance: the frame decides */
					if (some && !near(top, &white, 1, tol))
						continue;
					*ox = x;
					*oy = y;
					some = true;
					if (near(top, &white, 1, tol) &&
					    near(top + (size_t)(c->w - 1) * 4, &white, 1, tol))
						return true;
				}
	}
	return some;
}

static bool same(const struct screen *s, const struct card *c, uint32_t tol, uint32_t ox,
		 uint32_t oy, uint8_t *out)
{
	bool ok = true;

	for (uint32_t y = 0; y < c->h; y++) {
		uint8_t *row = out + (size_t)y * c->w * 4;

		memcpy(row, s->px + ((size_t)(y + oy) * s->w + ox) * 4, (size_t)c->w * 4);
		for (uint32_t x = 0; x < c->w && ok; x++) {
			struct rgba e = card_expect(x, y, c);

			ok = near(row + (size_t)x * 4, &e, 1, tol);
		}
	}
	return ok;
}

static void save_screen(const struct gl *g, const struct screen *s)
{
	char path[512];
	FILE *f;

	if (!g->o->dump)
		return;
	snprintf(path, sizeof(path), "%s/%s-screen.ppm", g->o->dump, g->test);
	f = fopen(path, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
	for (size_t i = 0; i < (size_t)s->w * s->h; i++)
		fwrite(s->px + i * 4, 1, 3, f);
	fclose(f);
}

/* The frame reaches the screen a few refreshes later: look until it is right, or time is up. */
static enum result check_window(struct window *w, struct report *r, uint32_t frame, uint32_t iters,
				uint32_t pos[2])
{
	struct gl *g = &w->g;
	struct card c = card_of(w->w, w->h, frame, iters);
	uint8_t *got = malloc((size_t)c.w * c.h * 4);
	double t0 = now_ms();
	enum result e = R_PASS;
	char what[40];

	snprintf(what, sizeof(what), "frame %u, %ux%u", frame, c.w, c.h);
	if (!got)
		return fail(g, R_SETUP, "out of memory");
	for (;;) {
		struct screen s = { 0 };
		uint32_t x = 0, y = 0;
		bool found, last = now_ms() - t0 > 2000;

		w->pump(w);
		e = screen_read(g, &w->k, nullptr, false, &s);
		if (e != R_PASS) {
			free(s.px);
			break;
		}
		found = find_card(&s, &c, w->tol, &x, &y);
		if ((found && same(&s, &c, w->tol, x, y, got)) || last) {
			if (last)
				save_screen(g, &s);
			if (!found) {
				e = fail(g, R_MISMATCH, "%s: it is not on the screen (%ux%u)", what,
					 s.w, s.h);
			} else {
				int wx = 0, wy = 0;

				pos[0] = x;
				pos[1] = y;
				e = check_pixels(g, r, what, got, c.w, c.h, w->tol, card_expect, &c);
				if (e == R_PASS && w->full && (x || y || c.w != s.w || c.h != s.h))
					e = fail(g, R_MISMATCH, "%s: at (%u,%u), not the whole %ux%u screen",
						 what, x, y, s.w, s.h);
				if (e == R_PASS && w->where && w->where(w, &wx, &wy) &&
				    (wx != (int)x || wy != (int)y))
					e = fail(g, R_MISMATCH, "%s: at (%u,%u), but the window is at (%d,%d)",
						 what, x, y, wx, wy);
			}
			free(s.px);
			break;
		}
		free(s.px);
		sleep_ms(20);
	}
	free(got);
	return e;
}

/* ------------------------------------------------------------ tests */
static enum result window_run(struct window *w, const struct opts *o, struct report *r)
{
	struct gl *g = &w->g;
	uint32_t frames = OPT(o->frames, 60), iters = OPT(o->iters, 1);
	uint32_t every = frames > 8 ? frames / 8 : 1, pos[2] = { 0 }, first_w = w->w, first_h = w->h;
	GLuint p = prog(g, VS_FULL, FS_CARD);
	enum result e = g->err;
	double busy = 0;

	if (!w->full && w->maximized) {
		DETAIL(r, "%s makes every window fill the screen", w->name);
		return R_SKIP;
	}
	for (uint32_t f = 0; e == R_PASS && f < frames; f++) {
		double t;

		/* halfway, another size: the buffers have to follow */
		if (!w->full && f == frames / 2 && f)
			w->resize(w, w->w * 5 / 4 + 1, w->h * 7 / 8 + 1);
		w->pump(w);
		if (w->closed)
			return fail(g, R_SETUP, "the window was closed");
		t = now_ms();
		card_draw(p, w->w, w->h, f, iters, false);
		if (!eglSwapBuffers(g->dpy, w->surf))
			return fail(g, R_SETUP, "eglSwapBuffers failed (0x%x)", eglGetError());
		busy += now_ms() - t;
		r->frames++;
		e = gl_check(g, "frame");
		if (e == R_PASS && (f % every == 0 || f + 1 == frames))
			e = check_window(w, r, f, iters, pos);
	}
	if (w->full)
		DETAIL(r, "%s, %ux%u, %u frames, %.1f frames/s", w->name, w->w, w->h, r->frames,
		       r->frames * 1000.0 / (busy > 0 ? busy : 1));
	else
		DETAIL(r, "%s, %ux%u then %ux%u at (%u,%u), %u frames, %.1f frames/s", w->name, first_w,
		       first_h, w->w, w->h, pos[0], pos[1], r->frames,
		       r->frames * 1000.0 / (busy > 0 ? busy : 1));
	return e;
}

typedef enum result (*open_fn)(struct window *w, struct report *r);

[[maybe_unused]]
static enum result run(struct gl *base, const struct opts *o, struct report *r, open_fn open, bool full)
{
	struct window w = {
		.g = { .o = o, .test = base->test, .dpy = EGL_NO_DISPLAY, .terminate = true },
		.full = full, .w = OPT(o->width, 800), .h = OPT(o->height, 600), .k.fd = -1,
	};
	const char *why;
	enum result e;

	if (!kms_open(&w.k, false, &why)) {
		DETAIL(r, "%s", why);
		return R_SKIP;
	}
	e = open(&w, r);
	if (e == R_PASS) {
		struct screen s = { 0 };

		e = screen_read(&w.g, &w.k, nullptr, false, &s);
		free(s.px);
		if (e == R_SKIP)
			DETAIL(r, "reading the screen needs root");
	}
	if (e == R_PASS)
		e = window_run(&w, o, r);
	if (w.surf != EGL_NO_SURFACE) {
		eglMakeCurrent(w.g.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, w.g.ctx);
		eglDestroySurface(w.g.dpy, w.surf);
	}
	gl_fini(&w.g);
	if (w.close)
		w.close(&w);
	kms_close(&w.k);
	eglBindAPI(GLES ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	eglMakeCurrent(base->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, base->ctx);
	return e;
}

#if !defined(HAVE_WAYLAND) || !defined(HAVE_X11)
static enum result not_built(struct report *r, const char *what)
{
	DETAIL(r, "built without %s", what);
	return R_SKIP;
}
#endif

#ifdef HAVE_WAYLAND
#define WAY(full) run(g, o, r, way_open, full)
#else
#define WAY(full) ((void)g, (void)o, not_built(r, "Wayland"))
#endif
#ifdef HAVE_X11
#define X11(full) run(g, o, r, x_open, full)
#else
#define X11(full) ((void)g, (void)o, not_built(r, "X11"))
#endif

static enum result t_way_full(struct gl *g, const struct opts *o, struct report *r)
{
	return WAY(true);
}

static enum result t_way_win(struct gl *g, const struct opts *o, struct report *r)
{
	return WAY(false);
}

static enum result t_x11_full(struct gl *g, const struct opts *o, struct report *r)
{
	return X11(true);
}

static enum result t_x11_win(struct gl *g, const struct opts *o, struct report *r)
{
	return X11(false);
}

const struct test tests_desktop[] = {
	{ "wayland-full", "desktop", t_way_full, false,
	  "[not in all] a full-screen Wayland window, compared with a test card on the screen" },
	{ "wayland-window", "desktop", t_way_win, false,
	  "[not in all] a Wayland window that is not maximized, resized halfway" },
	{ "x11-full", "desktop", t_x11_full, false,
	  "[not in all] a full-screen X11 window, with or without a window manager" },
	{ "x11-window", "desktop", t_x11_win, false,
	  "[not in all] an X11 window that is not maximized, resized halfway; its position is checked" },
	{ 0 },
};
