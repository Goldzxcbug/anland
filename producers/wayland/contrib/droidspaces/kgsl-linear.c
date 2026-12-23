/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Some KGSL Mesa builds (including 27.0.0-devel 406c855703) replace the
 * LINEAR modifier with 1274 in dri3_alloc_render_buffer(). This is a client
 * workaround for that one DRI3 request. Stock Xwayland and the compositor
 * should never be asked to interpret 1274 as a DRM layout. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <xcb/dri3.h>

xcb_void_cookie_t xcb_dri3_pixmap_from_buffers_checked(
    xcb_connection_t *c, xcb_pixmap_t pixmap, xcb_window_t window,
    uint8_t count, uint16_t width, uint16_t height, uint32_t stride0,
    uint32_t offset0, uint32_t stride1, uint32_t offset1, uint32_t stride2,
    uint32_t offset2, uint32_t stride3, uint32_t offset3, uint8_t depth,
    uint8_t bpp, uint64_t modifier, const int32_t *buffers) {
  /* GLVND may have loaded the Mesa GLX provider with RTLD_LOCAL. Look up
   * XCB on its own handle so this also works outside the global scope. */
  void *lib = dlopen("libxcb-dri3.so.0", RTLD_NOW | RTLD_LOCAL);
  union {
    void *address;
    __typeof__(&xcb_dri3_pixmap_from_buffers_checked) function;
  } real = {.address = lib ? dlsym(lib, "xcb_dri3_pixmap_from_buffers_checked")
                         : NULL};
  if (!real.address || real.function == &xcb_dri3_pixmap_from_buffers_checked) {
    fputs("anland-glx: libxcb-dri3.so.0 lacks the required DRI3 entry point\n",
          stderr);
    exit(EXIT_FAILURE);
  }
  if (modifier == 1274 && count == 1 && bpp == 32)
    modifier = 0;
  xcb_void_cookie_t cookie = real.function(
      c, pixmap, window, count, width, height, stride0, offset0, stride1, offset1,
      stride2, offset2, stride3, offset3, depth, bpp, modifier, buffers);
  dlclose(lib);
  return cookie;
}
