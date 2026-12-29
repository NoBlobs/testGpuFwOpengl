/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * The API the program is built for. Every source is compiled twice: with GLES=0
 * for testGpuFwOpengl and with GLES=1 for testGpuFwOpengles (see the Makefile).
 */
#pragma once

#ifndef GLES
#error "GLES must be 0 (OpenGL) or 1 (OpenGL ES)"
#endif

#if GLES

#define PROG "testGpuFwOpengles"
#define API_NAME "OpenGL ES"

#define GL_GLEXT_PROTOTYPES
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

/* first line of every shader */
#define GLSL_VERSION "#version 310 es\n"
#define GLSL_PRECISION                                                          \
	"precision highp float;\nprecision highp int;\nprecision highp sampler2D;\n" \
	"precision highp usampler2D;\nprecision highp isampler2D;\n"            \
	"precision highp sampler3D;\nprecision highp samplerCube;\n"            \
	"precision highp sampler2DArray;\nprecision highp sampler2DShadow;\n"   \
	"precision highp sampler2DMS;\nprecision highp image2D;\nprecision highp uimage2D;\n"

#else

#define PROG "testGpuFwOpengl"
#define API_NAME "OpenGL"

#define GL_GLEXT_PROTOTYPES
#include <GL/glcorearb.h>
#define GL_APIENTRY APIENTRY
#include <EGL/egl.h>
#include <EGL/eglext.h>

/* first line of every shader */
#define GLSL_VERSION "#version 330 core\n"
#define GLSL_PRECISION ""

#endif
