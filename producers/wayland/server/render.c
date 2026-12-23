/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define CHUNK 256 /* pixels read from a client's memory at once */

struct rect surface_box(const struct placed *p,
                        const struct panel *panel) {
  const struct surface *s = p->surface;
  const int w = to_panel(surface_width(s), p->scale);
  const int h = to_panel(surface_height(s), p->scale);
  const int pw = panel->glass.width, ph = panel->glass.height;
  if (w <= 0 || h <= 0 || p->x >= panel->width || p->y >= panel->height ||
      p->x + w <= 0 || p->y + h <= 0)
    return (struct rect){0};
  return (struct rect){panel_pixels(p->x, panel->width, pw),
                       panel_pixels(p->y, panel->height, ph),
                       panel_pixels(p->x + w, panel->width, pw),
                       panel_pixels(p->y + h, panel->height, ph)};
}

struct rect picture_rect(const struct panel *panel, struct rect area) {
  const int w = panel->width, h = panel->height;
  const int pw = panel->glass.width, ph = panel->glass.height;
  area = rect_intersect(area, (struct rect){0, 0, w, h});
  if (rect_empty(area))
    return (struct rect){0};
  /* An interior damage edge interpolated between two rounded surface edges
   * may be one physical pixel away from its independently rounded position. */
  const int dx = pw % w != 0, dy = ph % h != 0;
  return rect_intersect((struct rect){panel_pixels(area.x1, w, pw) - dx,
                                      panel_pixels(area.y1, h, ph) - dy,
                                      panel_pixels(area.x2, w, pw) + dx,
                                      panel_pixels(area.y2, h, ph) + dy},
                        (struct rect){0, 0, pw, ph});
}

/* Premultiplied ARGB over black keeps its RGB channels. Nested KWin can
 * place its desktop over a stretched black pixel without an opaque region. */
int black_below(const struct placed *placed, int count) {
  int i = 0;
  for (; i < count; ++i) {
    const struct buffer *b = placed[i].surface->current.buffer;
    if (b->shm || b->snapshot || b->dmabuf || b->pixel != 0xff000000u)
      break;
  }
  return i;
}

/* Use the same rounded edges for writer waits, CPU drawing and GLES. A
 * fractional clip can extend one pixel beyond the logical damage. */
int first_seen(const struct placed *placed, int count, int black,
               const struct panel *panel, struct rect clip) {
  for (int i = count - 1; i >= 0; --i) {
    if (i > black && !placed[i].surface->current.buffer->opaque)
      continue;
    const struct rect box = surface_box(&placed[i], panel);
    if (box.x1 <= clip.x1 && box.y1 <= clip.y1 && box.x2 >= clip.x2 &&
        box.y2 >= clip.y2)
      return i + 1;
  }
  return 0;
}

static inline uint32_t to_rgba(uint32_t argb) {
  return (argb & 0xff00ff00u) | (argb & 0xff) << 16 | (argb >> 16 & 0xff);
}

/* Both premultiplied. Two channels at a time, rounded. */
static inline uint32_t over(uint32_t src, uint32_t dst) {
  const uint32_t keep = 255 - (src >> 24);
  uint32_t rb = (dst & 0xff00ff) * keep + 0x800080,
           ga = (dst >> 8 & 0xff00ff) * keep + 0x800080;
  rb = (rb + (rb >> 8 & 0xff00ff)) >> 8 & 0xff00ff;
  ga = (ga + (ga >> 8 & 0xff00ff)) & 0xff00ff00u;
  return src + (rb | ga);
}

/* Wayland SHM allows unaligned offsets and byte strides. */
static inline uint32_t read_pixel(const uint8_t *from, int64_t x) {
  uint32_t p;
  memcpy(&p, from + x * 4, 4);
  return to_rgba(p);
}

static void copy_row(const uint8_t *from, uint32_t *to, int count) {
  int i = 0;
#ifdef __ARM_NEON
  for (; i + 16 <= count; i += 16) {
    uint8x16x4_t pixels = vld4q_u8(from + i * 4);
    const uint8x16_t blue = pixels.val[0];
    pixels.val[0] = pixels.val[2];
    pixels.val[2] = blue;
    pixels.val[3] = vdupq_n_u8(255);
    vst4q_u8((uint8_t *)(to + i), pixels);
  }
#endif
  for (; i < count; i++)
    to[i] = read_pixel(from, i) | 0xff000000u;
}

/* opaque: its alpha can be left out, as it is in XRGB8888 or over black. clip
 * is in physical pixels. */
static bool draw_surface(const struct placed *placed, bool opaque,
                         uint32_t *pixels, int stride, struct rect clip,
                         const struct panel *panel) {
  const struct surface *surface = placed->surface;
  struct buffer *buffer = surface->current.buffer;
  /* Pixels of the buffer, for this many of the panel */
  const int64_t from_scale = surface->current.scale;
  const struct rect at = surface_box(placed, panel);
  const int width = at.x2 - at.x1, height = at.y2 - at.y1;
  const struct rect area = rect_intersect(clip, at);
  if (rect_empty(area))
    return true;
  /* With a viewport: the part of the buffer it names, stretched over the
   * surface's place, in 256ths of the buffer's pixels. viewport_check() kept it
   * inside the buffer. */
  const struct view *view = &surface->current.view;
  const bool part = view->width > 0;
  const int64_t part_x = part ? view->x * from_scale : 0,
                part_y = part ? view->y * from_scale : 0,
                part_w = part ? view->width * from_scale
                              : (int64_t)buffer->width * 256,
                part_h = part ? view->height * from_scale
                              : (int64_t)buffer->height * 256;
  /* One of the buffer's pixels for each one drawn. */
  const bool same = part_x % 256 == 0 && part_y % 256 == 0 &&
                    part_w == (int64_t)width * 256 &&
                    part_h == (int64_t)height * 256;
  const int64_t first = part_x / 256;

  const uint8_t *source;
  int source_stride;
  struct dmabuf_view mapped;
  if (buffer->shm) {
    /* A client can shrink its memory under us. libwayland then gives us zeros
     * and ends the client. */
    wl_shm_buffer_begin_access(buffer->shm);
    source = wl_shm_buffer_get_data(buffer->shm);
    source_stride = wl_shm_buffer_get_stride(buffer->shm);
  } else if (buffer->dmabuf) {
    if (!dmabuf_ready(buffer) || !dmabuf_begin_read(buffer->dmabuf, &mapped))
      return false;
    source = mapped.pixels;
    source_stride = mapped.stride;
  } else if (buffer->snapshot) {
    source = buffer->snapshot;
    source_stride = buffer->width * 4;
  } else {
    if (buffer->width != 1 || buffer->height != 1)
      return false;
    source = (const uint8_t *)&buffer->pixel;
    source_stride = 4;
  }
  for (int y = area.y1; y < area.y2; y++) {
    int64_t row = (part_y + (y - at.y1) * part_h / height) / 256;
    if (buffer->dmabuf && buffer->dmabuf->y_invert)
      row = buffer->height - 1 - row;
    const uint8_t *from = source + (size_t)row * (size_t)source_stride;
    uint32_t *to = pixels + (size_t)y * (size_t)stride + area.x1;
    const int count = area.x2 - area.x1;
    if (opaque && same) {
      copy_row(from + (first + area.x1 - at.x1) * 4, to, count);
    } else if (same) {
      /* A GPU's memory may be uncached: read a pixel at a time, KWin's
       * full-screen layer took 130 ms to blend on the A16, a chunk at a time
       * 26. */
      for (int i = 0; i < count; i += CHUNK) {
        uint32_t chunk[CHUNK];
        const int n = count - i < CHUNK ? count - i : CHUNK;
        memcpy(chunk, from + (first + area.x1 - at.x1 + i) * 4, (size_t)n * 4);
        for (int j = 0; j < n; j++) {
          const uint32_t p = to_rgba(chunk[j]);
          to[i + j] = p >> 24 == 255 ? p : over(p, to[i + j]);
        }
      }
    } else {
      /* shortcut: scaled or viewed blends still read the guest's memory a pixel
       * at a time, change it when one shows up in a profile. */
      for (int i = 0; i < count; i++) {
        const int64_t x = area.x1 - at.x1 + i;
        const uint32_t p =
            read_pixel(from, (part_x + x * part_w / width) / 256);
        to[i] = opaque ? p | 0xff000000u : p >> 24 == 255 ? p : over(p, to[i]);
      }
    }
  }
  if (buffer->shm)
    wl_shm_buffer_end_access(buffer->shm);
  return !buffer->dmabuf || dmabuf_end_read(buffer->dmabuf, &mapped);
}

bool render(struct server *server, uint32_t *pixels, int stride,
            struct rect damage) {
  const struct panel *panel = server->panel;
  const int width = panel->glass.width, height = panel->glass.height;
  if (!pixels || width <= 0 || height <= 0 || stride < width)
    return false;
  damage = picture_rect(panel, damage);
  if (rect_empty(damage))
    return true;
  int count;
  const struct placed *placed = scene(server, &count, NULL);
  const int black = black_below(placed, count);
  int first = first_seen(placed, count, black, panel, damage);
  bool blends = false;
  for (int i = first > 0 ? first - 1 : 0; i < count; i++)
    blends |= !placed[i].surface->current.buffer->opaque && i > black;
  /* Blending reads what is under it. The panel's memory can be uncached (the
   * S10's is): a read there goes to DRAM, and a desktop took 400 ms a frame.
   * So a blend is drawn in our own memory, and the panel's is only written. */
  uint32_t *to = pixels;
  int to_stride = stride;
  if (blends) {
    const size_t size = (size_t)width * (size_t)height;
    static bool said;
    if (server->blend_size < size) {
      uint32_t *grown = realloc(server->blend, size * 4);
      if (grown) {
        server->blend = grown;
        server->blend_size = size;
      } else if (!said) {
        server_log("blending in the panel's own memory: no memory for a %dx%d "
                   "picture of ours",
                   width, height);
        said = true;
      }
    }
    if (server->blend_size >= size) {
      to = server->blend;
      to_stride = width;
    }
  }
  if (first == 0) {
    for (int y = damage.y1; y < damage.y2; y++)
      for (int x = damage.x1; x < damage.x2; x++)
        to[(size_t)y * (size_t)to_stride + (size_t)x] = 0xff000000u;
    first = 1;
  }
  for (int i = first - 1; i < count; i++)
    if (!draw_surface(&placed[i],
                      placed[i].surface->current.buffer->opaque || i <= black,
                      to, to_stride, damage, panel))
      return false;
  if (to != pixels)
    for (int y = damage.y1; y < damage.y2; y++)
      memcpy(pixels + (size_t)y * (size_t)stride + damage.x1,
             to + (size_t)y * (size_t)to_stride + damage.x1,
             (size_t)(damage.x2 - damage.x1) * 4);
  return true;
}
