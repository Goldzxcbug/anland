/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "constraints.h"
#include "../input.h"
#include "internal.h"

#include <math.h>
#include <pointer-constraints-unstable-v1-server-protocol.h>
#include <relative-pointer-unstable-v1-server-protocol.h>
#include <stdlib.h>
#include <time.h>

struct constraint_state {
  pixman_region32_t region;
  bool region_set, everywhere, hint_set;
  double x, y;
};

struct constraint {
  struct surface *surface;
  struct wl_resource *resource;
  bool lock, active, persistent;
  struct constraint_state pending, cached, current;
};

/* A synchronized subsurface's committed changes wait for its parent. */
static void merge(struct constraint_state *to, struct constraint_state *from) {
  if (from->region_set) {
    pixman_region32_fini(&to->region);
    to->region = from->region;
    pixman_region32_init(&from->region);
    to->region_set = true;
    to->everywhere = from->everywhere;
    from->region_set = false;
  }
  if (from->hint_set) {
    to->hint_set = true;
    to->x = from->x;
    to->y = from->y;
    from->hint_set = false;
  }
}

void pointer_constraint_cache(struct surface *surface) {
  struct constraint *c = surface->constraint;
  merge(&c->cached, &c->pending);
}

void pointer_constraint_commit(struct surface *surface) {
  struct constraint *c = surface->constraint;
  merge(&c->current, &c->cached);
  if (surface->server->pointer.focus == surface)
    pointer_constraint_changed(surface->server);
}

void pointer_constraint_detach(struct surface *surface) {
  surface->constraint->surface = NULL;
  surface->constraint = NULL;
}

static struct constraint *focused(const struct server *server) {
  return server->pointer.focus ? server->pointer.focus->constraint : NULL;
}

bool pointer_is_locked(const struct server *server) {
  const struct constraint *c = focused(server);
  return c && c->active && c->lock;
}

bool pointer_is_constrained(const struct server *server) {
  const struct constraint *c = focused(server);
  return c && c->active;
}

void pointer_constraint_leave(struct server *server) {
  struct constraint *c = focused(server);
  if (!c || !c->active)
    return;
  c->active = false;
  if (c->lock)
    zwp_locked_pointer_v1_send_unlocked(c->resource);
  else
    zwp_confined_pointer_v1_send_unconfined(c->resource);
  if (!c->persistent)
    pointer_constraint_detach(c->surface);
  aw_capture_mouse(server, false);
}

void pointer_constraint_changed(struct server *server) {
  struct constraint *c = focused(server);
  if (!c)
    return;
  const struct pointer *p = &server->pointer;
  const double x = (p->x - p->focus_x) / p->focus_scale;
  const double y = (p->y - p->focus_y) / p->focus_scale;
  if (!server->shown || !server->keyboard.focus ||
      wl_resource_get_client(server->keyboard.focus->resource) !=
          wl_resource_get_client(c->resource) ||
      !surface_takes_input(c->surface, x, y) ||
      (!c->current.everywhere &&
       !pixman_region32_contains_point(&c->current.region, (int)x, (int)y,
                                       NULL))) {
    pointer_constraint_leave(server);
    return;
  }
  if (c->active)
    return;
  c->active = true;
  if (c->lock)
    zwp_locked_pointer_v1_send_locked(c->resource);
  else
    zwp_confined_pointer_v1_send_confined(c->resource);
  aw_capture_mouse(server, true);
}

/* Clip the two axes separately so the cursor slides along an edge. Stop at
 * the first gap even when the requested position is in another rectangle.
 * The upper edge is excluded even after rounding to a wl_fixed_t. */
static double clip(double value, int low, int high) {
  return fmin(high - 1.0 / 256, fmax(low, value));
}

static double clip_x(const pixman_region32_t *region, double x, double y,
                     double target) {
  pixman_box32_t box;
  if (!pixman_region32_contains_point(region, (int)x, (int)y, &box))
    return x;
  return clip(target, box.x1, box.x2);
}

static double clip_y(const pixman_region32_t *region, double x, double y,
                     double target) {
  /* Pixman coalesces adjacent boxes within each horizontal band. Find the
   * contiguous span through y in the column under the new x coordinate. */
  int n, low = 0, high = 0;
  const pixman_box32_t *boxes = pixman_region32_rectangles(region, &n);
  for (int i = 0; i < n; ++i) {
    const pixman_box32_t *b = &boxes[i];
    if (x < b->x1 || x >= b->x2)
      continue;
    if (b->y1 != high) {
      if (y < high)
        break;
      low = b->y1;
    }
    high = b->y2;
  }
  return y >= low && y < high ? clip(target, low, high) : y;
}

void pointer_confine(struct server *server, double *x, double *y) {
  const struct constraint *c = focused(server);
  if (!c || !c->active || c->lock)
    return;
  const struct pointer *p = &server->pointer;
  const double sx = (p->x - p->focus_x) / p->focus_scale;
  const double sy = (p->y - p->focus_y) / p->focus_scale;
  double tx =
      clip((*x - p->focus_x) / p->focus_scale, 0, surface_width(c->surface));
  double ty =
      clip((*y - p->focus_y) / p->focus_scale, 0, surface_height(c->surface));
  const struct surface_state *s = &c->surface->current;
  if (!s->input_everywhere)
    tx = clip_x(&s->input, sx, sy, tx);
  if (!c->current.everywhere)
    tx = clip_x(&c->current.region, sx, sy, tx);
  if (!s->input_everywhere)
    ty = clip_y(&s->input, tx, sy, ty);
  if (!c->current.everywhere)
    ty = clip_y(&c->current.region, tx, sy, ty);
  *x = tx * p->focus_scale + p->focus_x;
  *y = ty * p->focus_scale + p->focus_y;
}

static void constraint_free(struct wl_resource *resource) {
  struct constraint *c = wl_resource_get_user_data(resource);
  if (c->surface) {
    struct surface *surface = c->surface;
    struct server *server = surface->server;
    pointer_constraint_detach(surface);
    if (c->active) {
      aw_capture_mouse(server, false);
      const struct pointer *p = &server->pointer;
      if (server->shown && c->lock && c->current.hint_set &&
          p->focus == surface &&
          surface_takes_input(surface, c->current.x, c->current.y)) {
        pointer_warp(server, p->focus_x + c->current.x * p->focus_scale,
                     p->focus_y + c->current.y * p->focus_scale);
        pointer_frame(server);
      }
    }
  }
  pixman_region32_fini(&c->current.region);
  pixman_region32_fini(&c->pending.region);
  pixman_region32_fini(&c->cached.region);
  free(c);
}

static void set_region(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *region) {
  (void)client;
  struct constraint *c = wl_resource_get_user_data(resource);
  c->pending.region_set = true;
  c->pending.everywhere = !region;
  if (region && !pixman_region32_copy(&c->pending.region,
                                      wl_resource_get_user_data(region)))
    wl_resource_post_no_memory(resource);
}

static void set_hint(struct wl_client *client, struct wl_resource *resource,
                     wl_fixed_t x, wl_fixed_t y) {
  (void)client;
  struct constraint *c = wl_resource_get_user_data(resource);
  c->pending.hint_set = true;
  c->pending.x = wl_fixed_to_double(x);
  c->pending.y = wl_fixed_to_double(y);
}

static const struct zwp_locked_pointer_v1_interface locked_impl = {
    .destroy = destroy_resource,
    .set_cursor_position_hint = set_hint,
    .set_region = set_region};
static const struct zwp_confined_pointer_v1_interface confined_impl = {
    .destroy = destroy_resource, .set_region = set_region};

static void constrain(struct wl_client *client, struct wl_resource *manager,
                      uint32_t id, struct wl_resource *surface_resource,
                      struct wl_resource *region, uint32_t lifetime,
                      bool lock) {
  struct surface *surface = wl_resource_get_user_data(surface_resource);
  if (surface->constraint) {
    wl_resource_post_error(manager,
                           ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                           "the surface has a lock or confinement");
    return;
  }
  struct constraint *c = calloc(1, sizeof(*c));
  const struct wl_interface *type = lock ? &zwp_locked_pointer_v1_interface
                                         : &zwp_confined_pointer_v1_interface;
  struct wl_resource *r = c ? wl_resource_create(client, type, 1, id) : NULL;
  if (!r) {
    free(c);
    wl_resource_post_no_memory(manager);
    return;
  }
  c->surface = surface;
  c->resource = r;
  c->lock = lock;
  c->persistent = lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT;
  pixman_region32_init(&c->current.region);
  pixman_region32_init(&c->pending.region);
  pixman_region32_init(&c->cached.region);
  surface->constraint = c;
  wl_resource_set_implementation(
      r, lock ? (const void *)&locked_impl : (const void *)&confined_impl, c,
      constraint_free);
  set_region(client, r, region);
  pointer_constraint_cache(surface);
  pointer_constraint_commit(surface);
}

static void lock(struct wl_client *client, struct wl_resource *resource,
                 uint32_t id, struct wl_resource *surface,
                 struct wl_resource *pointer, struct wl_resource *region,
                 uint32_t lifetime) {
  (void)pointer; /* One pointer shared by every wl_pointer of this seat. */
  constrain(client, resource, id, surface, region, lifetime, true);
}

static void confine(struct wl_client *client, struct wl_resource *resource,
                    uint32_t id, struct wl_resource *surface,
                    struct wl_resource *pointer, struct wl_resource *region,
                    uint32_t lifetime) {
  (void)pointer;
  constrain(client, resource, id, surface, region, lifetime, false);
}

static const struct zwp_pointer_constraints_v1_interface constraints_impl = {
    .destroy = destroy_resource,
    .lock_pointer = lock,
    .confine_pointer = confine};

static void constraints_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id) {
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_pointer_constraints_v1_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &constraints_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

/* Relative events are independent of absolute motion, including when locked
 * or when the cursor has reached the edge of the screen. */
void pointer_relative(struct server *server, double dx, double dy, double raw_x,
                      double raw_y) {
  struct pointer *p = &server->pointer;
  if (!p->focus || wl_list_empty(&p->relatives) ||
      (dx == 0 && dy == 0 && raw_x == 0 && raw_y == 0))
    return;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  const uint64_t us = (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
  struct wl_resource *r;
  wl_resource_for_each(r, &p->relatives) {
    if (wl_resource_get_client(r) != wl_resource_get_client(p->focus->resource))
      continue;
    zwp_relative_pointer_v1_send_relative_motion(
        r, (uint32_t)(us >> 32), (uint32_t)us,
        wl_fixed_from_double(dx / p->focus_scale),
        wl_fixed_from_double(dy / p->focus_scale),
        wl_fixed_from_double(raw_x / p->focus_scale),
        wl_fixed_from_double(raw_y / p->focus_scale));
  }
}

static const struct zwp_relative_pointer_v1_interface relative_impl = {
    .destroy = destroy_resource};

static void get_relative(struct wl_client *client, struct wl_resource *manager,
                         uint32_t id, struct wl_resource *pointer) {
  (void)pointer;
  struct server *server = wl_resource_get_user_data(manager);
  struct wl_resource *r =
      wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
  if (!r) {
    wl_resource_post_no_memory(manager);
    return;
  }
  wl_resource_set_implementation(r, &relative_impl, server, unlink_resource);
  wl_list_insert(&server->pointer.relatives, wl_resource_get_link(r));
}

static const struct zwp_relative_pointer_manager_v1_interface
    relative_manager_impl = {.destroy = destroy_resource,
                             .get_relative_pointer = get_relative};

static void relative_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id) {
  struct wl_resource *r = wl_resource_create(
      client, &zwp_relative_pointer_manager_v1_interface, (int)version, id);
  if (r)
    wl_resource_set_implementation(r, &relative_manager_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void constraints_init(struct server *server) {
  wl_list_init(&server->pointer.relatives);
  wl_global_create(server->display, &zwp_pointer_constraints_v1_interface, 1,
                   server, constraints_bind);
  wl_global_create(server->display, &zwp_relative_pointer_manager_v1_interface,
                   1, server, relative_bind);
}
