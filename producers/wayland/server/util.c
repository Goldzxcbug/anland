/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-24. */
#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

void server_log(const char *format, ...) {
  va_list args;
  va_start(args, format);
  fputs("anland-wayland: ", stderr);
  vfprintf(stderr, format, args);
  fputc('\n', stderr);
  va_end(args);
}

int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct rect rect_union(struct rect a, struct rect b) {
  if (rect_empty(a))
    return b;
  if (rect_empty(b))
    return a;
  return (struct rect){a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1,
                       a.x2 > b.x2 ? a.x2 : b.x2, a.y2 > b.y2 ? a.y2 : b.y2};
}

struct rect rect_intersect(struct rect a, struct rect b) {
  struct rect r = {a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1,
                   a.x2 < b.x2 ? a.x2 : b.x2, a.y2 < b.y2 ? a.y2 : b.y2};
  return rect_empty(r) ? (struct rect){0} : r;
}

void destroy_resource(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

void unlink_resource(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}
