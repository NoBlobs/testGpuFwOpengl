/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * What the tests that show something on a display share: the display itself (KMS),
 * the test card, and reading back what is on the screen.
 */
#pragma once

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "battery.h"

constexpr uint32_t MAX_FMT = 64;

struct kms {
	int fd;                 /* the display's card node */
	uint32_t conn, crtc, plane;
	struct drm_mode_modeinfo *modes;
	uint32_t nmodes, mode;  /* mode: the preferred one */
	uint32_t fmts[MAX_FMT], nfmts;
	bool modifiers;
	uint32_t prop_fb, prop_fence;   /* 0: no atomic flips with a fence */
};

/*
 * The first card with a connected display; `why` says why there is none. master:
 * to show frames on it, which needs it to be free; otherwise only to read it.
 */
bool kms_open(struct kms *k, bool master, const char **why);
void kms_close(struct kms *k);

/* The buffer that a framebuffer id stands for, as RGBA8 with the top row first. */
struct screen {
	uint32_t w, h, fmt, fb;
	uint8_t *px;            /* malloc */
};

/*
 * Copy what the primary plane scans out. bo: the GBM buffer on the screen, when the
 * caller owns it (its handle is then kept, and it can be tiled), else null.
 */
struct gbm_bo;
enum result screen_read(struct gl *g, const struct kms *k, struct gbm_bo *bo, bool same_fd,
			struct screen *s);
/* How far a channel of this format may be from the value the shader wrote. */
uint32_t fmt_tol(uint32_t fmt);

/* ------------------------------------------------------------ test card */
extern const char FS_CARD[];

struct card { uint32_t w, h, frame, mul, add; };

struct card card_of(uint32_t w, uint32_t h, uint32_t frame, uint32_t iters);
/* Row 0 is the top row of the card. */
struct rgba card_expect(uint32_t x, uint32_t y, const void *ctx);
/* topdown: the target's first row is the top one (an FBO on a scanout buffer). */
void card_draw(GLuint p, uint32_t w, uint32_t h, uint32_t frame, uint32_t iters, bool topdown);

/* The default framebuffer of a context that was first current without a surface. */
void draw_to_window(void);
