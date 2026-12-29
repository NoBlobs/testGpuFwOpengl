# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Thalles Campagnani
#
# Two programs from the same sources: testGpuFwOpengl (GLES=0) and
# testGpuFwOpengles (GLES=1).
CC      ?= cc
BUILD   ?= build
CFLAGS  ?= -O2 -g
GL_LIBS ?= -lOpenGL -lEGL -lgbm
ES_LIBS ?= -lGLESv2 -lEGL -lgbm
CFLAGS  += -std=gnu23 -Wall -Wextra -Werror -Wshadow -Wformat=2
SRC     := $(wildcard src/*.c)
PKG_CONFIG ?= pkg-config
SCANNER ?= wayland-scanner

# Wayland and X11 windows (the desktop group) only where their headers are installed
WAYLAND ?= $(shell $(PKG_CONFIG) --exists wayland-client wayland-egl wayland-protocols 2>/dev/null && command -v $(SCANNER) >/dev/null && echo 1)
X11     ?= $(shell $(PKG_CONFIG) --exists x11 2>/dev/null && echo 1)
ifeq ($(WAYLAND),1)
XDG     := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
WIN_DEP := $(BUILD)/xdg-shell.h
WIN_OBJ := $(BUILD)/xdg-shell.o
WIN_CPP += -DHAVE_WAYLAND -I$(BUILD) $(shell $(PKG_CONFIG) --cflags wayland-client wayland-egl)
WIN_LIBS += $(shell $(PKG_CONFIG) --libs wayland-client wayland-egl)
endif
ifeq ($(X11),1)
WIN_CPP += -DHAVE_X11 $(shell $(PKG_CONFIG) --cflags x11)
WIN_LIBS += $(shell $(PKG_CONFIG) --libs x11)
endif

HDR     := $(wildcard src/*.h)
GL      := $(BUILD)/testGpuFwOpengl
ES      := $(BUILD)/testGpuFwOpengles

all: $(GL) $(ES)

$(GL): $(SRC:src/%.c=$(BUILD)/gl/%.o) $(WIN_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(GL_LIBS) $(WIN_LIBS) -lm -pthread

$(ES): $(SRC:src/%.c=$(BUILD)/es/%.o) $(WIN_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(ES_LIBS) $(WIN_LIBS) -lm -pthread

$(BUILD)/gl/%.o: src/%.c $(HDR) $(WIN_DEP) Makefile
	@mkdir -p $(@D)
	$(CC) -DGLES=0 $(WIN_CPP) $(CPPFLAGS) $(CFLAGS) -pthread -c -o $@ $<

$(BUILD)/es/%.o: src/%.c $(HDR) $(WIN_DEP) Makefile
	@mkdir -p $(@D)
	$(CC) -DGLES=1 $(WIN_CPP) $(CPPFLAGS) $(CFLAGS) -pthread -c -o $@ $<

$(BUILD)/xdg-shell.h: $(XDG)
	@mkdir -p $(@D)
	$(SCANNER) client-header $< $@

$(BUILD)/xdg-shell.c: $(XDG)
	@mkdir -p $(@D)
	$(SCANNER) private-code $< $@

$(BUILD)/xdg-shell.o: $(BUILD)/xdg-shell.c
	$(CC) $(WIN_CPP) $(CPPFLAGS) -O2 -c -o $@ $<

clean:
	rm -rf $(BUILD)

.PHONY: all clean
