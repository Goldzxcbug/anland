/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#ifndef ZG_PANEL_H
#define ZG_PANEL_H

#include <stdbool.h>
#include <stdint.h>

struct rect {
  int x1, y1, x2, y2; /* x2 and y2 are outside */
};

struct panel {
  int width, height; /* Surface coordinates after applying the zoom. */
  struct {
    int width, height;
  } glass; /* Consumer buffer pixels. */
  int zoom;
  int width_mm, height_mm;
  uint32_t refresh_mhz;
  uint64_t gpu; /* DRM render node device number, zero disables linux-dmabuf. */
  struct gbm_device *ubwc; /* borrowed, only on a compatible Adreno renderer */
};

/* Match each logical edge to a consumer pixel. Rounding the logical size
 * means that the real X and Y ratios may differ slightly from zoom. */
static inline int panel_pixels(int at, int logical, int physical) {
  int64_t value = (int64_t)at * physical;
  return (int)((value + (at < 0 ? -logical / 2 : logical / 2)) / logical);
}
/* All of the picture's pixels that show any of area, which is on the panel. */
struct rect picture_rect(const struct panel *panel, struct rect area);

void panel_view(struct panel *panel, int width, int height, int zoom);

#endif
