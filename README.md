<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Thalles Campagnani -->

# testGpuFwOpengl

OpenGL and OpenGL ES workloads, headless except for two groups, that drive GPU firmware paths
through a normal driver. Every result is **checked on the CPU**.

The NoBlobs clean-room GPU firmwares use it together with
[testGpuFwVulkan](https://github.com/NoBlobs/testGpuFwVulkan):
- Imagination BXE-2-32;
- Imagination BXM-4-64.

On their boards it runs through the mainline `powervr` kernel driver and Mesa, where OpenGL
is Zink on top of the `pvr` Vulkan driver. A failure can therefore come from any of them:
the firmware, the kernel driver, the Vulkan driver or Zink.

The same sources build two programs:

| Program | API | Needs at least |
|---|---|---|
| `testGpuFwOpengl` | OpenGL, core profile | 3.3 |
| `testGpuFwOpengles` | OpenGL ES | 3.1 |

What needs a newer version or an extension is skipped where the driver lacks it.

## Build

Requirements: GCC with C23 (`-std=gnu23`, GCC >= 14), and the headers and libraries of EGL,
OpenGL (`libOpenGL`, from libglvnd), OpenGL ES (`libGLESv2`) and GBM (`libgbm`), plus the kernel's
user headers (`drm/`, `linux/`).

Optional, found with `pkg-config`: `wayland-client`, `wayland-egl`, `wayland-protocols` and
`wayland-scanner` for the Wayland tests, and `x11` for the X11 tests. Without them, those tests
are skipped. `WAYLAND=0` and `X11=0` leave them out.

```
make                              # build/testGpuFwOpengl and build/testGpuFwOpengles
make CC=riscv64-linux-gnu-gcc     # cross
```

`BUILD`, `CPPFLAGS`, `CFLAGS`, `LDFLAGS`, `GL_LIBS` and `ES_LIBS` can be overridden too.

## Run

Both programs take the same options and tests. They need no display server, except for the
`desktop` group. Only `present` and `desktop` use a screen.

```
testGpuFwOpengl list                  # the tests, and which ones are not in 'all'
testGpuFwOpengl -v all                # everything except hwr, prio, present and desktop
testGpuFwOpengles -k -j all           # go on after a failure, one JSON line per test
testGpuFwOpengl group:transfer bigpb  # a group and a test
testGpuFwOpengl -h                    # all the options
```

| Exit code | Meaning |
|---|---|
| 0 | every test passed |
| 1 | a result is wrong |
| 2 | a fence or a test timed out |
| 3 | the context was lost |
| 4 | setup error or bad option |
| 77 | every test was skipped |

**Do not run the `hwr` tests on a GPU that drives your display**: they hang it on purpose, and
the screen can freeze until the driver recovers.

To choose the driver with Mesa:

```
MESA_LOADER_DRIVER_OVERRIDE=zink testGpuFwOpengl all   # OpenGL on top of Vulkan
LIBGL_ALWAYS_SOFTWARE=1 testGpuFwOpengl all            # software: checks the tests themselves
```

## Tests

### render

| Test | What it does |
|---|---|
| `multiframe` | geometry + fragment over several frames; --iters for heavy fragments |
| `pre-ta` | geometry-heavy frames: tiny tiled triangles (--tris, default 100K) |
| `bigpb` | parameter-buffer stress: millions of triangles + D32F, stored depth checked (--tris, default 4M) |
| `bigpb-layers` | bigpb in one layer of a 4-layer target, the others only cleared (partial renders x layers) |
| `rta` | 6-layer render target: layered clear and gl_Layer draws (OpenGL) |
| `multiview` | OVR_multiview: one draw into 2 to 6 views |
| `zs-load` | depth and stencil stored and loaded across passes, 4 formats |
| `msaa` | 2x/4x/8x renders, stored and loaded, resolved by a blit and by a shader |
| `mrt` | up to 8 colour attachments written by one draw |
| `sizes` | render targets from 1x1 to 4096x4096 (unique value per pixel) |
| `vertex` | vertex/index buffers (8/16/32-bit), instancing, points, lines |
| `indirect` | indirect, indexed indirect, multi-draw and GPU-written indirect draws |
| `many-draws` | 20000 draws in one pass (--iters): long control streams |
| `queries` | occlusion queries over two passes |
| `xfb` | transform feedback with rasterizer discard, paused and resumed |
| `formats` | 15 normalized, sRGB, float and integer colour formats |
| `blend` | discard, additive and alpha blending, colour mask |
| `raster` | viewport, scissor, strips with restart, culling, fans |
| `no-attach` | a render with no attachments: fragments count themselves |
| `tex-chain` | 64 renders, each sampling the one before |
| `mid-flush` | 200 flushes inside a frame: contents stored and loaded each time |
| `clears` | passes with no geometry; invalidated depth |

### second

| Test | What it does |
|---|---|
| `second-same` | two renders, same framebuffer |
| `second-newfb` | second render into a new texture + framebuffer |
| `second-newall` | second render with a new program and framebuffer |
| `second-compute` | render, compute dispatch, render |
| `second-xfer` | render, texture upload, render |
| `second-split` | second render, then its read-back in a later submission |

### compute

| Test | What it does |
|---|---|
| `pre-cdm` | compute dispatches writing an LCG pattern (--groups, --iters) |
| `resources` | uniform block, storage buffer at an offset, atomics, shared memory, image store |
| `compute-dims` | 3D dispatch; the largest workgroup with a shared-memory reduction |
| `subgroups` | subgroup arithmetic (when supported) |
| `compute-render` | 32 dispatches and renders in turn, each reading the one before |

### transfer

| Test | What it does |
|---|---|
| `upload` | texture uploads and read-backs from memory and through pixel buffers |
| `xfer` | copies, mirrored and scaled blits, 3D slices and array layers |
| `buffers` | buffer copies at odd offsets, updates, overwrite while in use |
| `ds-copy` | depth + stencil written, blitted and sampled |
| `mipmaps` | a mip chain made by glGenerateMipmap |

### texture

| Test | What it does |
|---|---|
| `texture` | wrap modes on POT and NPOT, linear filter, mip levels |
| `texture2` | cube, 3D, array, shadow compare, ETC2 |

### sync

| Test | What it does |
|---|---|
| `flood` | 4096 submissions without waiting: full command buffers |
| `fences` | 64 fences in flight, waited by the CPU and by the GPU |
| `native-fence` | fences exported as descriptors, polled and imported |
| `timestamps` | GPU timestamps in order and inside the CPU's interval |
| `shared` | a texture rendered by one context, sampled by another after glWaitSync |

### memory

| Test | What it does |
|---|---|
| `memory` | a large buffer, many small ones, targets deleted while in use |
| `sparse` | sparse buffer pages committed and released (OpenGL) |

### robust

| Test | What it does |
|---|---|
| `robust` | robust context: reads far out of bounds stay contained |

### power

| Test | What it does |
|---|---|
| `idle-resume` | render, idle past the autosuspend delay, render again |
| `suspend-after` | work, wait for the runtime suspend, render (skip if the GPU stays awake) |

### stress

| Test | What it does |
|---|---|
| `stress` | 4 threads with a context each, rendering and computing |
| `soak` | 100 rounds of render, compute and geometry on one context |
| `churn` | 20 processes one after the other, each with its own device |
| `ctx-switch` | 2 processes (2 sets of firmware contexts) rendering and computing |
| `many-ctx` | 12 processes at once (--groups): more address spaces than MMU slots |
| `kill-busy` | 10 processes killed in the middle of long jobs |

### hwr (not in `all`)

| Test | What it does |
|---|---|
| `hwr-lockup` | endless compute job in another process: reset, this context unharmed |
| `hwr-frag` | the same with an endless fragment shader |
| `hwr-geom` | the same with an endless vertex shader |
| `hwr-fault` | compute writes to unmapped memory (skip if contained) |
| `hwr-3d-fault` | fragment writes to unmapped memory (skip if contained) |

### prio (not in `all`)

| Test | What it does |
|---|---|
| `prio-3d` | long low-priority fragment job vs high-priority probes |
| `prio-ta` | long low-priority geometry job vs high-priority probes |
| `prio-cdm` | long low-priority compute job vs high-priority probes |

### present (not in `all`)

| Test | What it does |
|---|---|
| `present-swap` | eglSwapBuffers and page flips, the buffer on the screen compared with a test card |
| `present-heavy` | frames slower than the refresh: none may be shown before the GPU finishes it |
| `present-fence` | the same with atomic flips that wait for the frame's own fence |
| `present-modes` | up to 5 resolutions (--frames), odd widths first |
| `present-formats` | buffers of each format the display takes, drawn through an EGLImage |

These tests show a test card on a real display through KMS and GBM, with no window system. After
each flip that is checked, they ask the kernel which buffer the display controller scans out, map
it and compare every pixel with the card computed by the CPU.

They need the display for themselves: stop the desktop first. They also need access to
`/dev/dri/card*`, through the `video` group or root. They are skipped without either.

```
sudo testGpuFwOpengl -v group:present            # -v: time in the swap and until the flip
sudo testGpuFwOpengl -s 1280x720 present-swap    # another resolution of the display
```

### desktop (not in `all`)

| Test | What it does |
|---|---|
| `wayland-full` | a full-screen Wayland window |
| `wayland-window` | a Wayland window that is not maximized, resized halfway |
| `x11-full` | a full-screen X11 window, with or without a window manager |
| `x11-window` | an X11 window that is not maximized, resized halfway; its position is checked |

They show the same card in a window, and compare it on the screen in the same way. The window is
800x600, or `--size`. They need root, to read the screen, and no other window may cover theirs.

`tools/desktop.sh` starts four environments in turn, and runs in each the tests that belong to it,
with both programs:

```
sudo tools/desktop.sh                        # cage, labwc, xorg and openbox
sudo tools/desktop.sh -e labwc -- -f 8       # one of them, with test options
```

Wayland windows are compared with a tolerance of 2 in 255, because the compositor draws them with a
linear filter.

## Limits

- `prio` needs `EGL_IMG_context_priority`, which Zink does not have: the tests are skipped
  there, and preemption by priority has to be tested with testGpuFwVulkan.
- Mesa hides compute shaders from desktop OpenGL when the device allows fewer than 1024
  invocations per workgroup. `testGpuFwOpengl` sets
  `MESA_EXTENSION_OVERRIDE=+GL_ARB_compute_shader` to run them anyway, unless the variable is
  already set. OpenGL ES does not need it.
- `present` and `desktop` check the buffer the display controller reads, not the signal it sends: a
  fault in the controller or the cable does not show.
- `suspend-after` is skipped while something else, such as a desktop, keeps the GPU awake.

## Clean-room note

Contributions must be written only from the public OpenGL, OpenGL ES and EGL APIs and the
published clean-room specification. Do not contribute if you have seen the vendor's driver
(DDK) or firmware sources, binaries or disassembly.

## Licence

GPL-3.0-or-later; see [`LICENSE`](LICENSE).
